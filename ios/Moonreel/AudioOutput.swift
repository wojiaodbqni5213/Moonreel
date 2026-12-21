// Moonreel iOS — 音频输出（R8-IOS-9）：AVAudioEngine + AVAudioSourceNode + 环形缓冲
// 数据流：core(int16 交错 PCM，任意声道/采样率) → AudioPCMConverter(float32 立体声@输出采样率)
//         → 环形缓冲（吸收渲染/解码尖峰，限制积压 ≤0.25s 保证音画同步）→ 渲染回调（增益平滑、欠载补零）。
// 兼容既有主线程 API：init() / start(sampleRate:) / stop() / setGain(_:) / push(pcm:count:sampleRate:channels:)，
// 以及不销毁节点的 pause() / resume()（可重复调用）。
// 会话：R8 音频类别 .playback、低延迟 IO 缓冲；中断（来电等）、路由变化（耳机/蓝牙）、
//       媒体服务重置、前后台切换均自动处理，全部写入 vgemu.log（audio.* 前缀，全中文说明）。
import AVFoundation
import UIKit

final class AudioOutput {
    // MARK: - 常量

    /// 增益平滑时间（秒）：目标增益变化在渲染回调内逐帧线性逼近，避免突变爆音
    private static let gainRampSeconds = 0.012
    /// 环形缓冲最大积压（秒）：超过即丢弃最旧帧，压低延迟并保持音画同步
    private static let maxBacklogSeconds = 0.25
    /// 环形缓冲总容量（秒，按输出采样率计）
    private static let ringSeconds = 2.0
    /// 首选低延迟 IO 缓冲（秒）：约 256 帧 @44.1kHz，系统可给更大值（蓝牙等）
    private static let preferredIOBufferDuration = 0.0058

    // MARK: - 引擎与缓冲

    private var engine = AVAudioEngine()
    private var sourceNode: AVAudioSourceNode?
    private let lock = NSLock()
    private var ring: [Float]
    private var capacity: Int          // 交错样本数（立体声 2 个一组），偶数
    private var readIndex = 0          // 始终为偶数（声道对齐）
    private var writeIndex = 0         // 始终为偶数（声道对齐）
    private var available = 0          // 交错样本数（立体声 2 个一组）
    private var started = false        // 自 start() 起是否已有 PCM 入队
    private var starving = false       // 上一次回调是否欠载（用于事件计数去抖）
    private var outputRate: Int = 44100
    private var outputFormat: AVAudioFormat?
    private var pcmConverter: AudioPCMConverter
    private var lastSourceKey = ""

    // 增益：targetGain 由 setGain 修改；currentGain 仅在渲染回调（持锁）内平滑逼近
    private var targetGain: Float = 1.0
    private var currentGain: Float = 1.0
    private var gainRampStep: Float = Float(1.0 / (AudioOutput.gainRampSeconds * 44100.0))
    private var globalGain: Float = 1.0
    private var perGameRoot: String?

    // 生命周期（只在主线程修改）
    private var wantRunning = false
    private var interrupted = false
    private var inBackground = false
    private var pausedByCaller = false
    private var observers: [NSObjectProtocol] = []

    // 统计（渲染回调内持锁累加；经 diagnostics() 读取）
    private var underrunEvents = 0
    private var underrunFrames = 0
    private var renderedFrames = 0
    private var pushedFrames = 0
    private var overrunDroppedFrames = 0
    private var trimmedFrames = 0
    private var conversionErrors = 0
    private var sourceRate = 0
    private var sourceChannels = 0
    private var lastUnderrunLogTime: Double = 0
    private var loggedUnderrunEvents = 0
    private var engineStartCount = 0
    private var lastEngineError = ""
    private var ioBufferSeconds: Double = 0
    private var hardwareRate: Double = 0

    // MARK: - 诊断数据

    struct Diagnostics {
        let running: Bool
        let engineRunning: Bool
        let interrupted: Bool
        let inBackground: Bool
        let pausedByCaller: Bool
        let outputRate: Int
        let hardwareRate: Double
        let ioBufferMs: Double
        let sourceRate: Int
        let sourceChannels: Int
        let ringFillFrames: Int
        let ringCapacityFrames: Int
        let gain: Float
        let underruns: Int
        let underrunFrames: Int
        let pushedFrames: Int
        let renderedFrames: Int
        let overrunDroppedFrames: Int
        let trimmedFrames: Int
        let conversionErrors: Int
        let route: String
        let engineStarts: Int
        let lastError: String
    }

    // MARK: - 生命周期

    init() {
        let frames = Int(AudioOutput.ringSeconds * 44100.0)
        capacity = frames * 2
        ring = [Float](repeating: 0, count: frames * 2)
        pcmConverter = AudioPCMConverter(outputRate: 44100.0)
    }

    deinit {
        removeObservers()
        if engine.isRunning { engine.stop() }
    }

    /// 启动音频输出。可重复调用（已在运行则忽略，不重复 attach 节点）。
    /// sampleRate 仅作为首选输出采样率建议，实际跟随会话硬件采样率。
    func start(sampleRate: Double = 44100) {
        if wantRunning {
            VGLog.write("audio.start ignored reason=already-running out=\(outputRate)")
            return
        }
        let preferred = sampleRate > 0 ? sampleRate : 44100
        VGLog.write("audio.configure session preferred=\(Int(preferred))Hz")
        let result = VGAudioSessionSupport.activate(preferredSampleRate: preferred,
                                                    preferredIOBufferDuration: AudioOutput.preferredIOBufferDuration)
        hardwareRate = result.hardwareSampleRate
        ioBufferSeconds = result.ioBufferDuration
        let hwText = String(format: "%.2f", result.ioBufferDuration * 1000.0)
        let msgPart = result.message.isEmpty ? "" : " msg=" + result.message
        VGLog.write("audio.session category=playback ok=\(result.ok ? 1 : 0) hardwareRate=\(Int(result.hardwareSampleRate.rounded())) ioBufferMs=\(hwText)" + msgPart)
        // 输出采样率跟随已激活会话的硬件采样率（异常时回退到请求值）
        let actual = (result.hardwareSampleRate >= 8000 && result.hardwareSampleRate <= 192000) ? result.hardwareSampleRate : preferred
        configureOutput(rate: actual)
        buildGraph()
        registerObservers()
        wantRunning = true
        interrupted = false
        inBackground = false
        pausedByCaller = false
        resumeEngineIfAllowed(tag: "start")
        let gText = String(format: "%.2f", effectiveGain())
        VGLog.write("audio.start out=\(outputRate)Hz ch=2 engineRunning=\(engine.isRunning ? 1 : 0) route=\(VGAudioSessionSupport.currentOutputSummary()) gain=\(gText)")
    }

    /// 停止音频输出并释放引擎节点、停用会话。之后可再次 start()。
    func stop() {
        let wasRunning = wantRunning
        wantRunning = false
        removeObservers()
        if engine.isRunning { engine.stop() }
        if let node = sourceNode {
            engine.detach(node)
            sourceNode = nil
        }
        outputFormat = nil
        lock.lock()
        let ur = underrunEvents
        let uf = underrunFrames
        let pf = pushedFrames
        let rf = renderedFrames
        let od = overrunDroppedFrames
        let tf = trimmedFrames
        let ce = conversionErrors
        available = 0
        readIndex = 0
        writeIndex = 0
        started = false
        starving = false
        underrunEvents = 0
        underrunFrames = 0
        renderedFrames = 0
        pushedFrames = 0
        overrunDroppedFrames = 0
        trimmedFrames = 0
        conversionErrors = 0
        lock.unlock()
        loggedUnderrunEvents = 0
        lastSourceKey = ""
        VGAudioSessionSupport.deactivate()
        interrupted = false
        inBackground = false
        pausedByCaller = false
        if wasRunning {
            VGLog.write("audio.stop pushedFrames=\(pf) renderedFrames=\(rf) underruns=\(ur) underrunFrames=\(uf) overrunDropped=\(od) trimmed=\(tf) convErrors=\(ce)")
        }
    }

    /// 暂停输出（切后台/失焦时由 GameScreen 调用；主线程、可重复调用、不销毁节点、不清空转换器配置）。
    /// 暂停期间引擎不拉取数据，环形缓冲保留最近 ≤0.25s 音频；与系统后台通知处理幂等共存。
    func pause() {
        guard wantRunning else { return }
        pausedByCaller = true
        if engine.isRunning { engine.pause() }
        VGLog.write("audio.pause engineRunning=\(engine.isRunning ? 1 : 0)")
    }

    /// 恢复输出（回前台/重新聚焦时由 GameScreen 调用；主线程、可重复调用）。
    /// 若仍处于系统中断或后台状态则只记录，等对应通知结束后自动恢复。
    func resume() {
        guard wantRunning else { return }
        pausedByCaller = false
        _ = VGAudioSessionSupport.reactivate()
        resumeEngineIfAllowed(tag: "resume")
        VGLog.write("audio.resume engineRunning=\(engine.isRunning ? 1 : 0) interrupted=\(interrupted ? 1 : 0) background=\(inBackground ? 1 : 0)")
    }

    /// 外部主动恢复（例如来电/其他 App 抢占后系统未给 shouldResume 选项、用户回到游戏时）
    func resumePlayback() {
        guard wantRunning else { return }
        interrupted = false
        pausedByCaller = false
        _ = VGAudioSessionSupport.reactivate()
        resumeEngineIfAllowed(tag: "manual")
    }

    /// 是否正在运行（start 之后、stop 之前）
    var isRunning: Bool { return wantRunning }

    // MARK: - 增益 / 音量

    /// 外置总输出增益：0...1（由设置界面的主音量 / 静音计算，只能衰减不放大），修改后下一次渲染立即平滑生效。
    /// 若已通过 setPerGameRoot 指定当前游戏且存在每游戏键，则叠加每游戏衰减/静音。
    func setGain(_ g: Float) {
        let clamped = max(0.0, min(1.0, g))
        let effective = AudioVolumePolicy.effectiveGain(global: clamped, root: perGameRoot)
        lock.lock()
        globalGain = clamped
        targetGain = effective
        lock.unlock()
    }

    var gain: Float {
        lock.lock()
        defer { lock.unlock() }
        return targetGain
    }

    /// 可选：设置当前游戏 root，使每游戏音量键（vgemu.game.audio.*）生效；传 nil 恢复纯全局增益。
    func setPerGameRoot(_ root: String?) {
        perGameRoot = root
        setGain(globalGain)
    }

    private func effectiveGain() -> Float {
        lock.lock()
        defer { lock.unlock() }
        return targetGain
    }

    /// 当前欠载事件数（兼容旧属性）
    var underruns: Int {
        lock.lock()
        defer { lock.unlock() }
        return underrunEvents
    }

    // MARK: - 图构建 / 引擎控制（主线程）

    private func configureOutput(rate: Double) {
        let newRate = max(8000, min(192000, Int(rate.rounded())))
        lock.lock()
        outputRate = newRate
        let frames = max(1, Int(AudioOutput.ringSeconds * Double(newRate)))
        capacity = frames * 2
        ring = [Float](repeating: 0, count: frames * 2)
        readIndex = 0
        writeIndex = 0
        available = 0
        started = false
        starving = false
        currentGain = targetGain
        gainRampStep = Float(1.0 / (AudioOutput.gainRampSeconds * Double(newRate)))
        lock.unlock()
        pcmConverter = AudioPCMConverter(outputRate: Double(newRate))
        lastSourceKey = ""
    }

    private func buildGraph() {
        guard let fmt = AVAudioFormat(commonFormat: .pcmFormatFloat32, sampleRate: Double(outputRate),
                                      channels: 2, interleaved: false) else {
            lastEngineError = "format create failed"
            VGLog.write("audio: format create failed out=\(outputRate)")
            NSLog("Moonreel: AVAudioFormat create failed")
            return
        }
        outputFormat = fmt
        VGLog.write("audio: format ok sr=\(fmt.sampleRate) ch=\(fmt.channelCount) interleaved=\(fmt.isInterleaved)")
        var nsErr: NSString?
        let ok = VGRunCatchingExceptions({
            if let old = self.sourceNode {
                self.engine.detach(old)
                self.sourceNode = nil
            }
            let node = AVAudioSourceNode(format: fmt) { [weak self] _, _, frameCount, abl -> OSStatus in
                guard let self else { return noErr }
                return self.render(frameCount: Int(frameCount), abl: abl)
            }
            self.engine.attach(node)
            self.engine.connect(node, to: self.engine.mainMixerNode, format: fmt)
            // 增益统一在环形回放回调内处理（只衰减 + 平滑），混音器保持 1.0
            self.engine.mainMixerNode.outputVolume = 1.0
            self.sourceNode = node
            self.engine.prepare()
        }, &nsErr)
        if !ok {
            lastEngineError = (nsErr as String?) ?? "exception"
            VGLog.write("audio: graph exception \(lastEngineError)")
        }
    }

    private func resumeEngineIfAllowed(tag: String) {
        guard wantRunning, !interrupted, !inBackground, !pausedByCaller else { return }
        guard sourceNode != nil else { return }
        if engine.isRunning { return }
        do {
            try engine.start()
            engineStartCount += 1
            VGLog.write("audio.engine.start tag=\(tag) ok=1 count=\(engineStartCount)")
        } catch {
            lastEngineError = "engine start error: \(error)"
            VGLog.write("audio.engine.start tag=\(tag) ok=0 error=\(error)")
        }
    }

    // MARK: - 系统通知

    private func registerObservers() {
        removeObservers()
        let center = NotificationCenter.default
        observers.append(center.addObserver(forName: AVAudioSession.interruptionNotification, object: nil, queue: .main) { [weak self] note in
            self?.handleInterruption(note)
        })
        observers.append(center.addObserver(forName: AVAudioSession.routeChangeNotification, object: nil, queue: .main) { [weak self] note in
            self?.handleRouteChange(note)
        })
        observers.append(center.addObserver(forName: AVAudioSession.mediaServicesWereResetNotification, object: nil, queue: .main) { [weak self] _ in
            self?.handleMediaServicesReset()
        })
        observers.append(center.addObserver(forName: .AVAudioEngineConfigurationChange, object: nil, queue: .main) { [weak self] _ in
            self?.handleConfigurationChange()
        })
        observers.append(center.addObserver(forName: UIApplication.didEnterBackgroundNotification, object: nil, queue: .main) { [weak self] _ in
            self?.handleBackground()
        })
        observers.append(center.addObserver(forName: UIApplication.willEnterForegroundNotification, object: nil, queue: .main) { [weak self] _ in
            self?.handleForeground()
        })
    }

    private func removeObservers() {
        let center = NotificationCenter.default
        for token in observers {
            center.removeObserver(token)
        }
        observers.removeAll()
    }

    private func handleInterruption(_ note: Notification) {
        guard wantRunning else { return }
        guard let event = VGAudioSessionSupport.parseInterruption(note) else {
            VGLog.write("audio.interrupt unknown")
            return
        }
        switch event {
        case .began:
            interrupted = true
            if engine.isRunning { engine.pause() }
            VGLog.write("audio.interrupt begin paused=1 route=\(VGAudioSessionSupport.currentOutputSummary())")
        case .ended(let shouldResume):
            interrupted = false
            VGLog.write("audio.interrupt end shouldResume=\(shouldResume ? 1 : 0) background=\(inBackground ? 1 : 0) callerPaused=\(pausedByCaller ? 1 : 0)")
            if shouldResume && !inBackground && !pausedByCaller {
                _ = VGAudioSessionSupport.reactivate()
                resumeEngineIfAllowed(tag: "interrupt-end")
            }
        }
    }

    private func handleRouteChange(_ note: Notification) {
        guard wantRunning else { return }
        guard let info = VGAudioSessionSupport.parseRouteChange(note) else {
            VGLog.write("audio.route unknown")
            return
        }
        VGLog.write("audio.route reason=\(info.reasonText) from=\(info.previousOutputText) to=\(info.outputText) engineRunning=\(engine.isRunning ? 1 : 0)")
        if info.reason == .oldDeviceUnavailable {
            // 耳机拔出：继续走当前输出（游戏不中断）；若系统因此停了引擎，下面统一恢复
            VGLog.write("audio.route oldDeviceUnavailable continue-to=\(info.outputText)")
        }
        if wantRunning && !interrupted && !inBackground && !pausedByCaller && !engine.isRunning {
            resumeEngineIfAllowed(tag: "route-change")
        }
    }

    private func handleConfigurationChange() {
        guard wantRunning else { return }
        let hw = AVAudioSession.sharedInstance().sampleRate
        VGLog.write("audio.configChange engineRunning=\(engine.isRunning ? 1 : 0) out=\(outputRate) hw=\(Int(hw.rounded()))")
        resumeEngineIfAllowed(tag: "config-change")
    }

    private func handleMediaServicesReset() {
        VGLog.write("audio.mediaReset rebuild=1 wantRunning=\(wantRunning ? 1 : 0)")
        guard wantRunning else { return }
        engine.stop()
        sourceNode = nil
        outputFormat = nil
        // 媒体服务重置后旧引擎/节点全部失效：换新引擎实例并按当前会话重建整张图
        engine = AVAudioEngine()
        let r = VGAudioSessionSupport.activate(preferredSampleRate: Double(outputRate),
                                               preferredIOBufferDuration: AudioOutput.preferredIOBufferDuration)
        hardwareRate = r.hardwareSampleRate
        ioBufferSeconds = r.ioBufferDuration
        VGLog.write("audio.mediaReset session ok=\(r.ok ? 1 : 0) hardwareRate=\(Int(r.hardwareSampleRate.rounded()))")
        let fallback = Double(outputRate)
        let actual = (r.hardwareSampleRate >= 8000 && r.hardwareSampleRate <= 192000) ? r.hardwareSampleRate : fallback
        configureOutput(rate: actual)
        buildGraph()
        registerObservers()   // 新引擎需重新绑定（引擎配置变化通知等）
        resumeEngineIfAllowed(tag: "media-reset")
    }

    private func handleBackground() {
        guard wantRunning else { return }
        inBackground = true
        if engine.isRunning { engine.pause() }
        lock.lock()
        readIndex = 0
        writeIndex = 0
        available = 0
        starving = false
        lock.unlock()
        VGLog.write("audio.background engineRunning=\(engine.isRunning ? 1 : 0)")
    }

    private func handleForeground() {
        guard wantRunning else { return }
        inBackground = false
        VGLog.write("audio.foreground interrupted=\(interrupted ? 1 : 0) callerPaused=\(pausedByCaller ? 1 : 0) engineRunning=\(engine.isRunning ? 1 : 0)")
        _ = VGAudioSessionSupport.reactivate()
        resumeEngineIfAllowed(tag: "foreground")
    }

    // MARK: - 渲染回调（实时线程：只持 lock 读环形缓冲，不做分配/IO/日志）

    private func render(frameCount: Int, abl: UnsafeMutablePointer<AudioBufferList>) -> OSStatus {
        let list = UnsafeMutableAudioBufferListPointer(abl)
        if list.isEmpty || frameCount <= 0 { return noErr }
        lock.lock()
        let target = targetGain
        let step = gainRampStep
        var g = currentGain
        var starved = false
        let cap = capacity
        let buf = ring
        if list.count >= 2 {
            // 非交错：两个平面（L / R）
            let n0 = min(frameCount, Int(list[0].mDataByteSize) / MemoryLayout<Float>.size)
            let n1 = min(frameCount, Int(list[1].mDataByteSize) / MemoryLayout<Float>.size)
            let l = list[0].mData?.assumingMemoryBound(to: Float.self)
            let r = list[1].mData?.assumingMemoryBound(to: Float.self)
            let framesReady = available / 2
            let n = min(frameCount, framesReady)
            var idx = readIndex
            for i in 0..<frameCount {
                if g < target { g = min(target, g + step) } else if g > target { g = max(target, g - step) }
                if i < n {
                    let lv = buf[idx] * g
                    let rv = buf[idx + 1] * g
                    if i < n0 { l?[i] = lv }
                    if i < n1 { r?[i] = rv }
                    idx += 2
                    if idx >= cap { idx -= cap }
                } else {
                    if i < n0 { l?[i] = 0 }
                    if i < n1 { r?[i] = 0 }
                    starved = true
                }
            }
            readIndex = idx
            available -= n * 2
            renderedFrames += n
            if starved && started {
                if !starving { underrunEvents += 1 }
                underrunFrames += (frameCount - n)
                starving = true
            } else if !starved {
                starving = false
            }
        } else if let base = list[0].mData?.assumingMemoryBound(to: Float.self) {
            // 交错单缓冲（防御分支）：按 mNumberChannels 交错写出
            let ch = max(1, Int(list[0].mNumberChannels))
            let total = min(frameCount * ch, Int(list[0].mDataByteSize) / MemoryLayout<Float>.size)
            let framesCap = total / ch
            let framesReady = available / 2
            let n = min(framesCap, framesReady)
            var idx = readIndex
            for f in 0..<framesCap {
                if g < target { g = min(target, g + step) } else if g > target { g = max(target, g - step) }
                if f < n {
                    let lv = buf[idx] * g
                    let rv = buf[idx + 1] * g
                    idx += 2
                    if idx >= cap { idx -= cap }
                    if ch == 1 {
                        base[f] = (lv + rv) * 0.5
                    } else {
                        base[f * ch] = lv
                        base[f * ch + 1] = rv
                        if ch > 2 {
                            for c in 2..<ch { base[f * ch + c] = 0 }
                        }
                    }
                } else {
                    for c in 0..<ch { base[f * ch + c] = 0 }
                    starved = true
                }
            }
            readIndex = idx
            available -= n * 2
            renderedFrames += n
            if starved && started {
                if !starving { underrunEvents += 1 }
                underrunFrames += (framesCap - n)
                starving = true
            } else if !starved {
                starving = false
            }
        }
        currentGain = g
        lock.unlock()
        return noErr
    }

    // MARK: - 入队（主线程）

    /// 主线程每步调用：把 core 的 int16 交错 PCM 经声道整理/重采样转成 float 立体声后追加进环形缓冲。
    func push(pcm: UnsafePointer<Int16>, count: Int, sampleRate: Int, channels: Int) {
        guard count > 0, channels > 0 else { return }
        let frames = count / channels
        guard frames > 0 else { return }
        let srcRate = sampleRate > 0 ? sampleRate : 44100
        let srcKey = String(srcRate) + "/" + String(channels)
        if srcKey != lastSourceKey {
            lastSourceKey = srcKey
            lock.lock()
            sourceRate = srcRate
            sourceChannels = channels
            let out = outputRate
            lock.unlock()
            VGLog.write("audio.pcm src=\(srcRate)Hz/\(channels)ch out=\(out)Hz/2ch frames=\(frames) resample=\(srcRate != out ? 1 : 0)")
        }
        guard let stereo = pcmConverter.convert(pcm: pcm, frames: frames, channels: channels, sampleRate: srcRate) else {
            lock.lock()
            conversionErrors += 1
            lock.unlock()
            logUnderrunsIfNeeded()
            return
        }
        appendStereo(stereo)
        logUnderrunsIfNeeded()
    }

    private func appendStereo(_ stereo: [Float]) {
        let outFramesAll = stereo.count / 2
        guard outFramesAll > 0 else { return }
        lock.lock()
        let cap = capacity
        let maxFrames = cap / 2
        let backlogLimit = max(1, Int(AudioOutput.maxBacklogSeconds * Double(outputRate)))
        var startFrame = 0
        var n = outFramesAll
        if n > maxFrames {
            // 单块超过整个环形容量：只保留最新的 maxFrames 帧
            startFrame = outFramesAll - maxFrames
            n = maxFrames
            overrunDroppedFrames += outFramesAll - maxFrames
        }
        let availFrames = available / 2
        if availFrames + n > maxFrames {
            let drop = availFrames + n - maxFrames
            readIndex = (readIndex + drop * 2) % cap
            available -= drop * 2
            overrunDroppedFrames += drop
        }
        var w = writeIndex
        stereo.withUnsafeBufferPointer { sp in
            guard let base = sp.baseAddress else { return }
            let src = base + startFrame * 2
            for i in 0..<(n * 2) {
                ring[w] = src[i]
                w += 1
                if w >= cap { w = 0 }
            }
        }
        writeIndex = w
        available += n * 2
        pushedFrames += n
        started = true
        // 积压超过上限：丢最旧帧，压低输出延迟并保持音画同步
        let availNow = available / 2
        if availNow > backlogLimit {
            let drop = availNow - backlogLimit
            readIndex = (readIndex + drop * 2) % cap
            available -= drop * 2
            trimmedFrames += drop
        }
        lock.unlock()
    }

    /// 欠载日志限频（≥2 秒一条，由主线程在 push 时检查，渲染回调内不写日志）
    private func logUnderrunsIfNeeded() {
        let now = CFAbsoluteTimeGetCurrent()
        lock.lock()
        let events = underrunEvents
        let missing = underrunFrames
        let fill = available / 2
        let logged = loggedUnderrunEvents
        let out = outputRate
        lock.unlock()
        guard events > logged, now - lastUnderrunLogTime >= 2.0 else { return }
        lastUnderrunLogTime = now
        loggedUnderrunEvents = events
        VGLog.write("audio.underrun events=\(events) missingFrames=\(missing) fillFrames=\(fill) out=\(out)")
    }

    // MARK: - 诊断

    func diagnostics() -> Diagnostics {
        lock.lock()
        let d = Diagnostics(running: wantRunning,
                            engineRunning: engine.isRunning,
                            interrupted: interrupted,
                            inBackground: inBackground,
                            pausedByCaller: pausedByCaller,
                            outputRate: outputRate,
                            hardwareRate: hardwareRate,
                            ioBufferMs: ioBufferSeconds * 1000.0,
                            sourceRate: sourceRate,
                            sourceChannels: sourceChannels,
                            ringFillFrames: available / 2,
                            ringCapacityFrames: capacity / 2,
                            gain: targetGain,
                            underruns: underrunEvents,
                            underrunFrames: underrunFrames,
                            pushedFrames: pushedFrames,
                            renderedFrames: renderedFrames,
                            overrunDroppedFrames: overrunDroppedFrames,
                            trimmedFrames: trimmedFrames,
                            conversionErrors: conversionErrors,
                            route: VGAudioSessionSupport.currentOutputSummary(),
                            engineStarts: engineStartCount,
                            lastError: lastEngineError)
        lock.unlock()
        return d
    }

    /// 诊断页/日志用中文状态行
    func diagnosticsLine() -> String {
        let d = diagnostics()
        let stateText: String
        if !d.running {
            stateText = "已停止"
        } else if d.interrupted {
            stateText = "被系统中断"
        } else if d.inBackground {
            stateText = "后台暂停"
        } else if d.pausedByCaller {
            stateText = "已暂停"
        } else if d.engineRunning {
            stateText = "播放中"
        } else {
            stateText = "引擎未运行"
        }
        let hw = Int(d.hardwareRate.rounded())
        let io = String(format: "%.1f", d.ioBufferMs)
        let gPct = Int((d.gain * 100.0).rounded())
        let resample = (d.sourceRate > 0 && d.sourceRate != d.outputRate) ? "（重采样）" : ""
        let src = d.sourceRate > 0 ? "源 \(d.sourceRate)Hz/\(d.sourceChannels)ch\(resample)" : "源 未收到PCM"
        return "音频：\(stateText)，输出 \(d.outputRate)Hz 立体声，硬件 \(hw)Hz，IO缓冲 \(io)ms，\(src)，环形缓冲 \(d.ringFillFrames)/\(d.ringCapacityFrames) 帧，增益 \(gPct)%，欠载 \(d.underruns) 次/\(d.underrunFrames) 帧，溢出丢弃 \(d.overrunDroppedFrames) 帧，延迟修剪 \(d.trimmedFrames) 帧，转换失败 \(d.conversionErrors) 次，路由 \(d.route)"
    }
}
