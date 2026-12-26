// Moonreel iOS — 游戏画面：CADisplayLink 驱动 core 步进 + Metal 渲染 + 触屏手势输入
import Combine
import MetalKit
import SwiftUI
import UIKit

final class GameController: NSObject, ObservableObject {
    let root: String
    let useCn: Bool
    var onExit: (() -> Void)?
    private var session: VGGameSession?
    private let audio = AudioOutput()
    private var displayLink: CADisplayLink?
    private var lastTime: CFTimeInterval = 0
    private var acc: Double = 0
    // 每步引擎固定混音 706 帧 @44100Hz（16.009ms），步进周期与之一致
    private let frameSec: Double = 706.0 / 44100.0
    private var renderer: MetalRenderer?
    private weak var gameView: GameMTKView?
    private var ended = false
    private var tickCount = 0
    private var settingsObservers: [NSObjectProtocol] = []
    private var lifecycleObservers: [NSObjectProtocol] = []
    private var suspended = false        // 切后台 / 失去活跃（控制中心、通知栏、来电）时暂停推进
    private var resumeCount = 0
    private var rightHeld = false
    private var lastInteraction: CFTimeInterval = 0
    private var assistAccum: Double = 0
    private var assistEnvPrepared = false
    private var playSessionStartedAt: Double?
    private var playElapsedSeconds: Double = 0
    private var lastPlayProgressCheckpoint: Double = 0
    var settingsOpen = false   // 游戏内设置 sheet 打开时暂停外置文字速度辅助

    // R9（F-05/VideoOutput）：渲染指标采集、空闲节流、性能浮层数据源与过场视频输出（全部主线程）
    private let metrics = VGRenderMetrics.shared
    let perfOverlay = VGPerfOverlayModel()
    /// 过场视频覆盖层（attach 到 GameMTKView.layer 最上层；由 playVideo/pushVideoFrame 驱动）
    let videos = VGVideoOutput()
    /// CoreBridge 过场 URL 提供者（可选扩展：每 tick 轮询一次，返回非 nil 即在无视频播放时自动播放）；
    /// 默认 nil；主路径使用 VGGameSession.pendingVideoURL 队列（ios-bridge9-dev R9 已提供）。
    var videoURLProvider: (() -> URL?)?
    /// 正在播放的过场请求所属会话（播放结束/失败时回调 videoPlaybackDidFinish）
    private weak var activeVideoSession: VGGameSession?
    // R11（R11-13）：core 软解帧泵（MPEG-1 → VGSoftwareVideo；WebM VP9/AV1 → VGWebMHardwarePlayer → VideoToolbox）
    private var softwareVideo: VGSoftwareVideo?
    private var webmPlayer: VGWebMHardwarePlayer?
    private var framePumpToken = 0
    private var framePumpLoop = false
    private var framePumpDue: CFTimeInterval = 0
    private var mp1AudioData: Data?
    private var mp1AudioRate = 0
    private var mp1AudioChannels = 0
    private var mp1AudioCursor = 0
    // R12（R12-14）：WebM A_OPUS 音轨（core libopus 后台解码 → 按 player.playbackWall 墙钟节拍喂 AudioOutput）
    private var webmAudioData: Data?
    private var webmAudioRate = 0
    private var webmAudioChannels = 0
    private var webmAudioCursor = 0

    @Published var failed = false
    @Published var errorText = ""

    // 当前帧尺寸（session.frameWidth/frameHeight）：触屏坐标映射与虚拟鼠标范围都以它为准
    @Published private(set) var frameWidth: Int = 1280
    @Published private(set) var frameHeight: Int = 720
    // 真实安全区（由全屏 GameMTKView 的 UIKit safeAreaInsets 上报；不依赖 GeometryReader + ignoresSafeArea）
    @Published private(set) var safeInsets = EdgeInsets()

    // 虚拟鼠标（触摸屏没有鼠标：精确操作工具栏、右键、滚轮与「按住→拖动→松开」flick 手势）
    @Published var mouseEnabled = false
    @Published var holdLeft = false
    // 虚拟指针在脚本画面内的归一化位置（0...1，光标浮层用；与 Metal viewportRect 同一映射）
    @Published private(set) var virtualCursorNorm = CGPoint(x: 0.5, y: 0.5)
    private var virtualX: Int32 = 640
    private var virtualY: Int32 = 360
    private var virtualPlaced = false

    init(root: String, useCn: Bool = true) {
        self.root = root
        self.useCn = useCn
        super.init()
        // 外置设置变更（主音量 / 静音 / 画质 / 文字速度辅助）实时同步到当前会话
        let center = NotificationCenter.default
        for name in [VGSettings.settingsDidChange, UserDefaults.didChangeNotification] {
            let token = center.addObserver(forName: name, object: nil, queue: .main) { [weak self] _ in
                self?.applySettings()
            }
            settingsObservers.append(token)
        }
        // 前后台 / 活跃态协调：失活即暂停步进与计时，恢复时重置时钟避免补帧与时长虚增
        let resign = center.addObserver(forName: UIApplication.willResignActiveNotification, object: nil, queue: .main) { [weak self] _ in
            self?.handleWillResignActive()
        }
        let active = center.addObserver(forName: UIApplication.didBecomeActiveNotification, object: nil, queue: .main) { [weak self] _ in
            self?.handleDidBecomeActive()
        }
        let background = center.addObserver(forName: UIApplication.didEnterBackgroundNotification, object: nil, queue: .main) { [weak self] _ in
            self?.handleDidEnterBackground()
        }
        lifecycleObservers.append(contentsOf: [resign, active, background])
    }

    deinit {
        for token in settingsObservers {
            NotificationCenter.default.removeObserver(token)
        }
        for token in lifecycleObservers {
            NotificationCenter.default.removeObserver(token)
        }
    }

    func attach(view: MTKView) {
        VGLog.write("controller.attach")
        if let gv = view as? GameMTKView { gameView = gv }
        if renderer == nil {
            renderer = MetalRenderer(view: view)
        }
        renderer?.bind(view: view)
        renderer?.session = session
        gameView?.applyRenderScale(currentDisplayScale())
        // VideoOutput：挂载到 MTKView.layer 最上层（AVSampleBufferDisplayLayer / AVPlayerLayer 覆盖层）
        if let gv = view as? GameMTKView, gv.bounds.width > 0, gv.bounds.height > 0 {
            _ = videos.attach(to: gv.layer, bounds: gv.bounds)
        }
    }

    // MARK: - 过场视频输出（R9 VideoOutput 接线；CoreBridge 可在 tick 通过 videoURLProvider 喂 URL）

    /// 播放过场视频：按 VGVideoSupport 探测结果自动选路（原生 AVPlayer / core 软解帧注入 / 需转码）。
    @discardableResult
    func playVideo(url: URL, loop: Bool = false, muted: Bool = false) -> VGVideoRoute {
        if !videos.isAttached, let gv = gameView, gv.bounds.width > 0, gv.bounds.height > 0 {
            _ = videos.attach(to: gv.layer, bounds: gv.bounds)
        }
        metrics.throttle.noteVisualActivity()
        let route = videos.play(url: url, loop: loop, muted: muted)
        VGLog.write("video.play route=" + route.rawValue + " name=" + url.lastPathComponent)
        // R11：帧注入路线按容器/编码启动帧泵（MPEG-1 软解 / WebM VP9·AV1 硬解）；其他编码保持原状
        if route == .coreSoftwareFrames {
            startFramePump(url: url, loop: loop, muted: muted)
        } else {
            stopFramePump()
        }
        return route
    }

    /// 帧注入：core 软解（Mp4VideoFile / OgvVideoFile / OMV Theora）得到 BGRA/RGBA 帧后逐帧推入
    @discardableResult
    func pushVideoFrame(_ pixels: UnsafeRawPointer, width: Int, height: Int, bytesPerRow: Int,
                        pixelFormat: VGVideoPixelFormat = .bgra8) -> Bool {
        videos.pushFrame(pixels, width: width, height: height, bytesPerRow: bytesPerRow, pixelFormat: pixelFormat)
    }

    func stopVideo() {
        stopFramePump()
        videos.stop()
    }

    /// 每 tick 轮询过场视频请求：无视频在播时取队首（pendingVideoURL 读后出队）并按探测路线播放
    private func pollSessionVideo(_ s: VGGameSession) {
        guard videos.mode == .idle, softwareVideo == nil, webmPlayer == nil else { return }
        if let provider = videoURLProvider, let url = provider() {
            _ = playVideo(url: url)
            return
        }
        guard let path = s.pendingVideoURL, !path.isEmpty else { return }
        activeVideoSession = s
        let route = playVideo(url: URL(fileURLWithPath: path), loop: s.pendingVideoLoop, muted: s.pendingVideoMuted)
        VGLog.write("video.request path=\(path) route=\(route.rawValue) loop=\(s.pendingVideoLoop ? 1 : 0) muted=\(s.pendingVideoMuted ? 1 : 0)")
        // route == .transcodeRequired 时 playVideo 内已同步回调 onError → finishActiveVideo 通知桥接
    }

    /// 过场播放结束/失败：通知桥接会话（videoPlaybackDidFinish），允许引擎继续
    private func finishActiveVideo() {
        guard let s = activeVideoSession else { return }
        activeVideoSession = nil
        s.videoPlaybackDidFinish()
        VGLog.write("video.finish root=\(root) finished=\(s.videoFinishedCount)")
    }

    // MARK: - R11 帧泵：MPEG-1 软解（VGSoftwareVideo → pushVideoFrame）/ WebM 硬解（VGWebMHardwarePlayer）

    /// 启动帧泵：MPEG-1 PS → core pl_mpeg 逐帧取帧；WebM VP9/AV1 → core 解复用 + VideoToolbox 硬解。
    /// 其他帧注入路线（OGV/OMV/MP4 软解）保持既有行为（不在此接帧，仅记录日志）。
    private func startFramePump(url: URL, loop: Bool, muted: Bool) {
        stopFramePump()
        framePumpLoop = loop
        framePumpDue = 0
        framePumpToken += 1
        let token = framePumpToken
        let probe = VGVideoSupport.probe(url: url)
        if probe.container == .mkv && (probe.codec.hasPrefix("VP9") || probe.codec.hasPrefix("AV1")) {
            guard let player = VGWebMHardwarePlayer(url: url) else {
                VGLog.write("video.frames: WebM 硬解初始化失败（VideoToolbox 解码器/格式描述） name=" + url.lastPathComponent)
                videos.stop()
                finishActiveVideo()
                return
            }
            player.onPixelBuffer = { [weak self] pb in
                _ = self?.videos.pushPixelBuffer(pb)
            }
            player.onEnded = { [weak self] in self?.handleFrameVideoEnded() }
            player.onError = { [weak self] reason in
                VGLog.write("video.frames: webm error " + reason)
                self?.stopFramePump()
                self?.videos.stop()
                self?.finishActiveVideo()
            }
            webmPlayer = player
            webmAudioData = nil
            webmAudioRate = 0
            webmAudioChannels = 0
            webmAudioCursor = 0
            VGLog.write("video.frames: webm/vt codec=\(player.codecName) \(player.width)x\(player.height) fps=\(player.frameRate) audio=\(player.audioCodec)/\(player.audioSampleRate) name=\(url.lastPathComponent)")
            // R12：A_OPUS 音轨 → 后台用独立 demuxer 整段 libopus 解码（静音请求或非 A_OPUS 轨跳过）
            if !muted && player.hasOpusAudio {
                let audioPath = url.path
                let playerRef = player
                DispatchQueue.global(qos: .utility).async { [weak self] in
                    var rate: Int32 = 0
                    var ch: Int32 = 0
                    var aerr: NSString?
                    let data = VGDecodeWebMAudioAtPath(audioPath, &rate, &ch, &aerr)
                    DispatchQueue.main.async {
                        guard let self = self, self.framePumpToken == token, self.webmPlayer === playerRef else { return }
                        if let d = data, rate > 0, ch > 0 {
                            self.webmAudioData = d as Data
                            self.webmAudioRate = Int(rate)
                            self.webmAudioChannels = Int(ch)
                            self.webmAudioCursor = 0
                            VGLog.write("video.audio: webm opus ready sr=\(rate) ch=\(ch) bytes=\(d.count)")
                        } else {
                            VGLog.write("video.audio: webm opus decode failed: " + ((aerr as String?) ?? ""))
                        }
                    }
                }
            }
            return
        }
        if probe.container == .mpegPS && probe.codec == "MPEG-1" {
            var errOut: NSString?
            guard let sv = VGSoftwareVideo(path: url.path, error: &errOut) else {
                VGLog.write("video.frames: mpeg1 open failed: " + ((errOut as String?) ?? ""))
                videos.stop()
                finishActiveVideo()
                return
            }
            softwareVideo = sv
            VGLog.write("video.frames: mpeg1 \(sv.width)x\(sv.height) fps=\(sv.frameRate) durMs=\(Int(sv.durationMs)) audio=\(sv.audioSampleRate) name=\(url.lastPathComponent)")
            // 可选 MP2 音轨：后台整段解码（pl_mpeg 一次性解 MP2），完成后再按视频帧节拍喂 AudioOutput；静音请求跳过
            if !muted && sv.audioSampleRate > 0 {
                DispatchQueue.global(qos: .utility).async { [weak self] in
                    var rate: Int32 = 0
                    var ch: Int32 = 0
                    var aerr: NSString?
                    let data = sv.decodeAllAudioPCM(&rate, channels: &ch, error: &aerr)
                    DispatchQueue.main.async {
                        guard let self = self, self.framePumpToken == token, self.softwareVideo === sv else { return }
                        if let d = data, rate > 0, ch > 0 {
                            self.mp1AudioData = d as Data
                            self.mp1AudioRate = Int(rate)
                            self.mp1AudioChannels = Int(ch)
                            self.mp1AudioCursor = 0
                            VGLog.write("video.audio: mpeg1 mp2 ready sr=\(rate) ch=\(ch) bytes=\(d.count)")
                        } else {
                            VGLog.write("video.audio: mpeg1 mp2 decode failed: " + ((aerr as String?) ?? ""))
                        }
                    }
                }
            }
            return
        }
        VGLog.write("video.frames: no frame pump for container=\(probe.container.rawValue) codec=\(probe.codec) name=\(url.lastPathComponent)")
    }

    /// 停止帧泵并释放一切帧源（可重复调用）
    private func stopFramePump() {
        framePumpToken += 1
        if let wp = webmPlayer {
            wp.onPixelBuffer = nil
            wp.onEnded = nil
            wp.onError = nil
            wp.stop()
        }
        webmPlayer = nil
        softwareVideo = nil
        mp1AudioData = nil
        mp1AudioRate = 0
        mp1AudioChannels = 0
        mp1AudioCursor = 0
        webmAudioData = nil
        webmAudioRate = 0
        webmAudioChannels = 0
        webmAudioCursor = 0
        framePumpDue = 0
    }

    /// 帧视频自然结束：循环模式回卷重播；否则停止并通知桥接
    private func handleFrameVideoEnded() {
        if framePumpLoop {
            if let wp = webmPlayer {
                wp.rewind()
                webmAudioCursor = 0
                VGLog.write("video.frames: webm loop")
                return
            }
            if let sv = softwareVideo {
                sv.rewind()
                mp1AudioCursor = 0
                framePumpDue = 0
                VGLog.write("video.frames: mpeg1 loop")
                return
            }
        }
        stopFramePump()
        videos.stop()
        finishActiveVideo()
    }

    /// 每 tick 推进帧泵（主线程）
    private func pumpFrameVideo(now: CFTimeInterval) {
        if let wp = webmPlayer {
            metrics.throttle.noteVisualActivity()
            wp.pump(now: now, maxSubmits: 2)
            pumpWebMAudio(now: now, startWall: wp.playbackWall)
            return
        }
        guard let sv = softwareVideo else { return }
        metrics.throttle.noteVisualActivity()
        let fps = sv.frameRate > 1.0 ? sv.frameRate : 25.0
        let period = 1.0 / fps
        if framePumpDue == 0 { framePumpDue = now }
        var budget = 2
        while now >= framePumpDue && budget > 0 {
            var errOut: NSString?
            guard let p = sv.decodeNextFrameWithError(&errOut) else {
                if let e = errOut as String?, !e.isEmpty {
                    VGLog.write("video.frames: mpeg1 decode error: " + e)
                    stopFramePump()
                    videos.stop()
                    finishActiveVideo()
                    return
                }
                handleFrameVideoEnded()
                return
            }
            let w = Int(sv.width)
            let h = Int(sv.height)
            _ = pushVideoFrame(p, width: w, height: h, bytesPerRow: w * 4)
            framePumpDue += period
            budget -= 1
            pushMpeg1AudioForFrame(fps: fps)
        }
        // 落后超过 0.5s（丢帧/切后台）则重置节拍基准，避免一 tick 内突发追帧
        if now - framePumpDue > 0.5 { framePumpDue = now }
    }

    /// MPEG-1 音轨：按视频帧节拍把 1/fps 秒的 MP2 PCM 推入 AudioOutput（后台解码尚未就绪时跳过）
    private func pushMpeg1AudioForFrame(fps: Double) {
        guard let data = mp1AudioData, mp1AudioRate > 0, mp1AudioChannels > 0 else { return }
        let totalSamples = data.count / 2
        guard mp1AudioCursor < totalSamples else { return }
        let framesPerTick = max(1, Int(Double(mp1AudioRate) / (fps > 1.0 ? fps : 25.0)))
        var count = min(framesPerTick * mp1AudioChannels, totalSamples - mp1AudioCursor)
        count = (count / mp1AudioChannels) * mp1AudioChannels
        if count <= 0 { return }
        let cursor = mp1AudioCursor
        let rate = mp1AudioRate
        let ch = mp1AudioChannels
        data.withUnsafeBytes { (raw: UnsafeRawBufferPointer) in
            guard let base = raw.bindMemory(to: Int16.self).baseAddress else { return }
            audio.push(pcm: base + cursor, count: count, sampleRate: rate, channels: ch)
        }
        mp1AudioCursor += count
    }

    /// R12：WebM A_OPUS 音轨按播放墙钟对拍：每 tick 把已到时间的 PCM 推入 AudioOutput（后台解码未就绪时跳过）。
    /// 单 tick 最多补 0.25s（解码晚到/切回前台不瞬间灌满环形缓冲；AudioOutput 自身也按积压上限裁旧帧保同步）。
    private func pumpWebMAudio(now: CFTimeInterval, startWall: CFTimeInterval) {
        guard startWall > 0, let data = webmAudioData, webmAudioRate > 0, webmAudioChannels > 0 else { return }
        let ch = webmAudioChannels
        let totalSamples = data.count / 2
        guard webmAudioCursor < totalSamples else { return }
        let elapsed = now - startWall
        guard elapsed > 0 else { return }
        let target = min(totalSamples, (Int(elapsed * Double(webmAudioRate)) * ch / ch) * ch)
        var count = target - webmAudioCursor
        if count <= 0 { return }
        let maxChunk = max(ch, (webmAudioRate / 4) * ch)
        if count > maxChunk { count = maxChunk }
        count = (count / ch) * ch
        guard count > 0 else { return }
        let cursor = webmAudioCursor
        let rate = webmAudioRate
        data.withUnsafeBytes { (raw: UnsafeRawBufferPointer) in
            guard let base = raw.bindMemory(to: Int16.self).baseAddress else { return }
            audio.push(pcm: base + cursor, count: count, sampleRate: rate, channels: ch)
        }
        webmAudioCursor += count
    }

    /// @internal GameMTKView.layoutSubviews / didMoveToWindow 回传：同步覆盖层尺寸（全屏视图 bounds）
    func videoViewDidLayout(_ bounds: CGRect) {
        guard bounds.width > 0, bounds.height > 0 else { return }
        if videos.isAttached {
            videos.layout(bounds)
        } else if let gv = gameView {
            _ = videos.attach(to: gv.layer, bounds: bounds)
        }
    }

    func start() {
        guard session == nil, !ended else { return }
        // R12-23：核心引擎日志（QLIE/BlackCyc/Tanuki/Leaf/Silky's PLUS/Moonstone/Krkr/Krkrz 等）内部 log_text()
        // 的增量完整行 → VGLog.write（vgemu.log）；行前缀为引擎自身行首（[chara] / voice / [save] slot / [load] VGQL2 /
        // scenario: … overlay= / [vgemu_config] patch-plan: …），供 R12-18 清单 H1/H2/H6 真机日志核对。
        VGSetEngineLogSink { line in VGLog.write(line) }
        VGLog.write("game.start.begin root=\(root) useCn=\(useCn)")
        VGLog.write("controller.start root=\(root)")
        // R6-10：启动前应用每游戏外置辅助——env 通道（R6-01 约定）与 iOS 字形回退字体；游戏内/配置显式优先
        _ = VGPerGameAssist.prepareEnvironment(for: root)
        assistEnvPrepared = true
        // R9（F-06 / F-08）：独立存档目录（VGEMU_SAVEDIR，未启用时 unset）与手柄映射回调，均在创建会话前准备好
        VGSaveSetManager.prepareEnvironment(for: root)
        // R11-19：每游戏补丁清单（VGEMU_PATCH_PLAN，无清单文件时 unset）；核心 KrkrEngine 读取，其余引擎忽略
        VGPatchManager.prepareEnvironment(for: root)
        attachGamepad()
        guard let s = VGGameSession(root: root, useCnPatch: useCn) else {
            VGLog.write("controller.start: session init failed")
            VGLog.write("game.error phase=session root=\(root) reason=无法创建游戏引擎（未识别的游戏目录）")
            VGLog.write("game.start.fail root=\(root) stage=session")
            failed = true
            errorText = "无法创建游戏引擎（未识别的游戏目录？）"
            clearAssistEnvironmentIfNeeded()
            return
        }
        // VGGameSession init 内部会先应用全局 VGApplyFontSettings()；在 startGame 前按当前游戏重新应用有效字形字体
        VGApplyFontSettingsForRoot(root)
        var err: NSString?
        VGLog.write("controller.start: calling startGame")
        let started = s.startGame(&err)
        let rawErr = (err as String?) ?? ""
        VGLog.write("controller.start: startGame returned \(started) err=\(rawErr)")
        guard started else {
            let mapped = ChineseError.map(rawErr.isEmpty ? "游戏启动失败" : rawErr)
            VGLog.write("game.error phase=start root=\(root) reason=\(mapped)")
            VGLog.write("game.start.fail root=\(root) stage=start")
            failed = true
            errorText = mapped
            clearAssistEnvironmentIfNeeded()
            return
        }
        VGLog.write("game.start.ok root=\(root) useCn=\(useCn)")
        let playRecord = VGPlayStats.beginSession(root: root)
        playSessionStartedAt = playRecord.startedAt
        playElapsedSeconds = 0
        lastPlayProgressCheckpoint = 0
        VGLog.write("stats.session.begin root=\(root)")
        session = s
        renderer?.session = s
        // 外置总输出增益（只衰减 / 静音，默认 100%）：在音频渲染回调内实时生效；每游戏音量键（若设置）由 AudioOutput 内部叠加
        audio.setPerGameRoot(root)
        audio.setGain(VGSettings.outputGain)
        audio.start(sampleRate: 44100)
        VGLog.write("controller.start: audio started")
        // 外置画质辅助：CADisplayLink 刷新率上限（核心仍按固定 16ms 步进，仅限制画面刷新）
        let quality = VGSettings.renderQuality
        let fps = quality.maxFramesPerSecond
        // R9（F-05）：每局开始重置渲染指标/节流状态机/帧差基线/性能浮层，并读取外置节流与浮层开关
        metrics.reset(now: CACurrentMediaTime(), baseFPS: fps)
        perfOverlay.reloadVisibility()
        // 过场视频结束/失败回调：通知桥接会话出队并允许引擎继续
        videos.onEnded = { [weak self] in self?.finishActiveVideo() }
        videos.onError = { [weak self] reason in
            VGLog.write("video.error " + reason)
            // 失败后复位覆盖层（mode → idle），避免后续过场请求被卡住
            self?.stopFramePump()
            self?.videos.stop()
            self?.finishActiveVideo()
        }
        activeVideoSession = nil
        let link = CADisplayLink(target: self, selector: #selector(tick(_:)))
        let initialRate = metrics.recommendedPresentRate()
        link.preferredFrameRateRange = initialRate.caRange
        link.add(to: .main, forMode: .common)
        displayLink = link
        lastTime = CACurrentMediaTime()
        lastInteraction = lastTime
        suspended = false
        resumeCount = 0
        gameView?.applyRenderScale(currentDisplayScale())
        renderer?.setDisplayMode(VGSettings.displayScaleMode, scale: VGSettings.displayScale)
        gameView?.resumeKeyboardFocus()
        applySettings()
        VGLog.write("controller.start: displaylink added quality=\(quality.title) fps=\(fps) gain=\(VGSettings.outputGain)")
        VGLog.write("controller.start: metrics " + filterSettingsSummaryForLog())
    }

    /// 当前外置滤镜一行摘要（日志用；与 MetalRenderer 读取同一组 UserDefaults 键）
    private func filterSettingsSummaryForLog() -> String {
        VGFilterSettings.load().summary(superResolution: VGSettings.superResolution)
    }

    func stop() {
        gameView?.cancelActiveGestures()
        if holdLeft {
            holdLeft = false
            session?.pressAction(0, down: false)
        }
        if rightHeld {
            rightHeld = false
            session?.pressAction(1, down: false)
            session?.pressAction(6, down: false)
        }
        displayLink?.isPaused = false
        displayLink?.invalidate()
        displayLink = nil
        suspended = false
        metrics.maybeWritePeriodicLog(force: true)
        activeVideoSession = nil
        stopFramePump()
        videos.detach()
        audio.stop()
        session = nil
        checkpointPlayDuration()
        playSessionStartedAt = nil
        playElapsedSeconds = 0
        lastPlayProgressCheckpoint = 0
        assistAccum = 0
        clearAssistEnvironmentIfNeeded()
    }

    // MARK: - 前后台 / 活跃态协调

    /// 失去活跃（切后台 / 控制中心 / 通知栏 / 来电 / 分屏切换）：暂停步进与计时，释放按住的虚拟按键，取消进行中的手势
    private func handleWillResignActive() {
        guard session != nil, !suspended else { return }
        suspended = true
        displayLink?.isPaused = true
        gameView?.cancelActiveGestures()
        if holdLeft { setHoldLeft(false) }
        if rightHeld { endRightHold() }
        audio.pause()
        videos.pause()
        checkpointPlayDuration()
        VGLog.write("game.lifecycle event=resign-active root=\(root) ticks=\(tickCount) paused=1")
    }

    /// 进入后台：DisplayLink 已被系统挂起，补写一次时长检查点；音频输出同步暂停（AudioOutput.pause 可重复调用）
    private func handleDidEnterBackground() {
        guard session != nil else { return }
        if !suspended {
            suspended = true
            displayLink?.isPaused = true
            gameView?.cancelActiveGestures()
            if holdLeft { setHoldLeft(false) }
            if rightHeld { endRightHold() }
            VGLog.write("game.lifecycle event=background root=\(root) ticks=\(tickCount) paused=1")
        }
        audio.pause()
        videos.pause()
        checkpointPlayDuration()
    }

    /// 回到前台且活跃：丢弃后台期间的时间差（不补帧、不计游玩时长），恢复时钟、音频与键盘焦点
    private func handleDidBecomeActive() {
        guard suspended, session != nil, let link = displayLink else { return }
        suspended = false
        resumeCount += 1
        acc = 0
        assistAccum = 0
        lastTime = CACurrentMediaTime()
        lastInteraction = lastTime
        link.isPaused = false
        audio.resume()
        videos.resume()
        gameView?.resumeKeyboardFocus()
        VGLog.write("game.lifecycle event=resume root=\(root) ticks=\(tickCount) resumes=\(resumeCount) catchup=0")
    }

    /// R9（F-05）：按 VGIdleThrottler 建议把节流档位写入 CADisplayLink（画面/触摸/音频静默后降刷新率；任何活动立即恢复）
    private func applyThrottle(_ link: CADisplayLink, now: Double) {
        let rate = metrics.recommendedPresentRate(now: now)
        if rate.differs(from: link.preferredFrameRateRange) {
            link.preferredFrameRateRange = rate.caRange
            VGLog.write("perf.throttle activeFPS=" + String(Int(rate.preferred.rounded())) + " idle=" + (rate.isIdle ? "1" : "0"))
        }
        metrics.maybeWritePeriodicLog(now: now)
    }

    @objc private func tick(_ link: CADisplayLink) {
        guard let s = session, !suspended else { return }
        let now = CACurrentMediaTime()
        // R9（F-05）：显示节拍统计 + 节流写入 + 浮层刷新（均主线程、O(1)）
        let activeFPS = link.preferredFrameRateRange.preferred ?? Float(VGSettings.renderQuality.maxFramesPerSecond)
        metrics.recordDisplayTick(now: now, activeFPS: activeFPS)
        applyThrottle(link, now: now)
        perfOverlay.refresh(now: now)
        // 过场视频请求：轮询 CoreBridge 队列（VGGameSession.pendingVideoURL，读后出队）
        pollSessionVideo(s)
        // R11：帧泵推进（MPEG-1 软解 / WebM VideoToolbox 硬解）
        pumpFrameVideo(now: now)
        var dt = now - lastTime
        lastTime = now
        if dt > 0.25 { dt = 0.25 }
        // 异常卡顿 / 系统挂起后的迟到时间不补帧：单次最多推进 4 步（与下方 ran<4 一致），丢弃多余迟到时间，
        // 避免「4 步→仍欠 4 步→再 4 步」的连续补帧雪崩；正常 15~120Hz 刷新（dt ≤ 67ms）不受影响
        if dt > 0.10 { dt = frameSec * 4.0 }
        // 游玩时长只累计 App 前台运行时间（DisplayLink 暂停时不计入），每 15 秒写一次检查点
        if playSessionStartedAt != nil {
            playElapsedSeconds += dt
            if playElapsedSeconds - lastPlayProgressCheckpoint >= 15.0 {
                lastPlayProgressCheckpoint = playElapsedSeconds
                checkpointPlayDuration()
            }
        }
        acc += dt
        if acc > frameSec * 4.2 { acc = frameSec * 4.0 }
        var ran = 0
        while acc >= frameSec && ran < 4 {
            acc -= frameSec
            ran += 1
            var rate: Int32 = 44100
            var ch: Int32 = 2
            metrics.beginStep(now: CACurrentMediaTime())
            if !s.stepFrame(&rate, channels: &ch) {
                let raw = s.lastError
                let mapped = ChineseError.map(raw)
                VGLog.write("tick: stepFrame failed err=\(raw)")
                VGLog.write("game.error phase=step root=\(root) ticks=\(tickCount) reason=\(mapped)")
                VGLog.write("game.exit root=\(root) reason=step-failed ticks=\(tickCount)")
                failed = true
                errorText = mapped
                stop()
                return
            }
            if let pcm = s.audioPcm, s.audioSamples > 0 {
                audio.push(pcm: pcm.assumingMemoryBound(to: Int16.self), count: Int(s.audioSamples),
                           sampleRate: Int(rate), channels: Int(ch))
                if VGRenderMetrics.pcmIsAudible(pcm.assumingMemoryBound(to: Int16.self), count: Int(s.audioSamples)) {
                    metrics.noteAudioActive()
                }
            }
            metrics.endStep(now: CACurrentMediaTime(), serial: s.frameSerial, width: Int(s.frameWidth), height: Int(s.frameHeight))
            tickCount += 1
            // 帧尺寸更新（用于触屏 letterbox 坐标映射与虚拟鼠标范围）
            let fw = Int(s.frameWidth)
            let fh = Int(s.frameHeight)
            if fw > 0, fh > 0, fw != frameWidth || fh != frameHeight {
                frameWidth = fw
                frameHeight = fh
                clampVirtualPointer()
            }
            if tickCount == 1 {
                let firstSize = String(fw) + "x" + String(fh)
                VGLog.write("game.firstframe root=\(root) size=\(firstSize) audio=\(s.audioSamples)")
            }
            if tickCount <= 5 || tickCount % 120 == 0 {
                VGLog.write("tick #\(tickCount) serial=\(s.frameSerial) size=\(s.frameWidth)x\(s.frameHeight) audio=\(s.audioSamples)")
            }
            if s.exited {
                VGLog.write("tick: engine exited -> back to library")
                VGLog.write("game.exit root=\(root) reason=engine-exited ticks=\(tickCount)")
                ended = true
                stop()
                DispatchQueue.main.async { [weak self] in self?.onExit?() }
                return
            }
        }
        if ran > 0 {
            updateTextAssist(dt: dt)
            renderer?.requestDraw()
        }
    }

    // MARK: - 外置设置同步（外置仅作辅助，游戏内设置优先）

    private func currentDisplayScale() -> CGFloat {
        VGSettings.renderQuality.renderScale
    }

    private func applySettings() {
        VGApplyFontSettingsForRoot(root)
        audio.setGain(VGSettings.outputGain)
        let quality = VGSettings.renderQuality
        gameView?.applyRenderScale(currentDisplayScale())
        gameView?.applyDisplayMode(VGSettings.displayScaleMode, scale: VGSettings.displayScale)
        renderer?.setDisplayMode(VGSettings.displayScaleMode, scale: VGSettings.displayScale)
        metrics.baseFPS = quality.maxFramesPerSecond
        metrics.reloadSettings()
        perfOverlay.reloadVisibility()
        if let link = displayLink {
            let fps = quality.maxFramesPerSecond
            link.preferredFrameRateRange = CAFrameRateRange(minimum: max(Float(15), fps / 2), maximum: fps, preferred: fps)
        }
    }

    private func checkpointPlayDuration() {
        guard let startedAt = playSessionStartedAt else { return }
        VGPlayStats.updateSessionDuration(root: root, startedAt: startedAt, seconds: playElapsedSeconds)
    }

    private func clearAssistEnvironmentIfNeeded() {
        // R9（F-06 / F-08）：同时清理独立存档目录 env 并卸载手柄回调（可重复调用）
        VGSaveSetManager.clearEnvironment()
        VGPatchManager.clearEnvironment()
        detachGamepad()
        guard assistEnvPrepared else { return }
        assistEnvPrepared = false
        VGPerGameAssist.clearEnvironment(for: root)
    }

    /// 外置文字速度 / 自动推进辅助（默认关闭，跟随游戏）：
    /// 仅在用户显式开启且近期没有手动操作时，按所选节奏在画面中性位置发送一次左键点按；
    /// 不修改游戏内文字速度 / 自动播放 / 快进状态，游戏内设置优先（游戏内已开启时请关闭本辅助）。
    private func updateTextAssist(dt: Double) {
        guard VGSettings.textAssistEnabled, let s = session else {
            assistAccum = 0
            return
        }
        let now = CACurrentMediaTime()
        if holdLeft || rightHeld || mouseEnabled || settingsOpen || now - lastInteraction < 1.5 {
            assistAccum = 0
            return
        }
        assistAccum += dt
        let interval = VGSettings.textSpeed.interval
        if assistAccum >= interval {
            assistAccum = 0
            let w = max(frameWidth, 1)
            let h = max(frameHeight, 1)
            // 画面中下方（对白区）为中性落点，避免误触顶部 / 侧边按钮
            let px = Int32(min(max(w / 2, 0), w - 1))
            let py = Int32(min(max(h * 3 / 4, 0), h - 1))
            s.setPointerX(px, y: py)
            s.pressAction(0, down: true)
            s.pressAction(0, down: false)
        }
    }

    func noteUserInteraction() {
        lastInteraction = CACurrentMediaTime()
        assistAccum = 0
        metrics.noteInteraction()
    }

    /// 由 GameScreen 在设置面板关闭后调用：让游戏视图重新成为第一响应者以接收外接键盘
    func resumeKeyboardFocus() {
        gameView?.resumeKeyboardFocus()
    }

    /// 由 GameMTKView.layoutSubviews / didMoveToWindow 上报全屏视图的真实安全区
    func updateSafeInsets(_ insets: UIEdgeInsets) {
        let next = EdgeInsets(top: insets.top, leading: insets.left, bottom: insets.bottom, trailing: insets.right)
        if abs(next.top - safeInsets.top) < 0.5 &&
            abs(next.leading - safeInsets.leading) < 0.5 &&
            abs(next.bottom - safeInsets.bottom) < 0.5 &&
            abs(next.trailing - safeInsets.trailing) < 0.5 {
            return
        }
        safeInsets = next
    }

    // MARK: - 输入（主线程）

    func setPointer(_ x: Int32, _ y: Int32) {
        lastInteraction = CACurrentMediaTime()
        assistAccum = 0
        metrics.noteInteraction()
        session?.setPointerX(x, y: y)
    }

    func press(_ action: Int32, down: Bool) {
        lastInteraction = CACurrentMediaTime()
        assistAccum = 0
        metrics.noteInteraction()
        session?.pressAction(action, down: down)
    }

    func pressKey(_ key: Int32) {
        lastInteraction = CACurrentMediaTime()
        assistAccum = 0
        metrics.noteInteraction()
        session?.pressFunctionKey(key)
    }

    /// 右键点按：key.cfg 绑定 action 1（取消/返回）与 action 6（手势/菜单）
    func rightClick() {
        guard let s = session else { return }
        lastInteraction = CACurrentMediaTime()
        assistAccum = 0
        s.pressAction(1, down: true)
        s.pressAction(6, down: true)
        s.pressAction(1, down: false)
        s.pressAction(6, down: false)
    }

    /// 双指右键：按住期间保持 action 1 / 6 按下，全部抬起时释放
    func beginRightHold() {
        guard let s = session, !rightHeld else { return }
        rightHeld = true
        lastInteraction = CACurrentMediaTime()
        assistAccum = 0
        s.pressAction(1, down: true)
        s.pressAction(6, down: true)
    }

    func endRightHold() {
        guard rightHeld else { return }
        rightHeld = false
        lastInteraction = CACurrentMediaTime()
        session?.pressAction(1, down: false)
        session?.pressAction(6, down: false)
    }

    /// 长按触发时的轻震动反馈
    func hapticLongPress() {
        guard VGSettings.hapticFeedback else { return }
        let generator = UIImpactFeedbackGenerator(style: .medium)
        generator.prepare()
        generator.impactOccurred()
    }

    /// 双指按住触发「保持右键」时的轻震动反馈
    func hapticTwoFingerHold() {
        guard VGSettings.hapticFeedback else { return }
        let generator = UIImpactFeedbackGenerator(style: .light)
        generator.prepare()
        generator.impactOccurred()
    }

    // MARK: - R9（F-08 / F-15）：手柄映射、快捷存读档与截图

    /// 游戏会话开始时挂载手柄回调（VGGamepadHub 主线程调用 closure；与设置页共用同一中枢）
    private func attachGamepad() {
        let hub = VGGamepadHub.shared
        hub.onAction = { [weak self] action in
            self?.handleGamepad(action)
        }
        hub.onPointer = { [weak self] dx, dy in
            self?.gamepadMovePointer(dx: dx, dy: dy)
        }
        hub.onHoldLeft = { [weak self] down in
            guard let self else { return }
            self.noteUserInteraction()
            self.setHoldLeft(down)
        }
        hub.activate()
        VGLog.write("input.gamepad.session root=\(root) connected=" + String(hub.connectedNames.count) + " enabled=" + (VGPadSettings.enabled ? "1" : "0"))
    }

    private func detachGamepad() {
        VGGamepadHub.shared.deactivate()
    }

    /// 手柄动作 → 与触屏 / 虚拟鼠标 / 外接键盘等价的输入（不修改游戏内设置）
    private func handleGamepad(_ action: VGPadAction) {
        guard session != nil, !suspended else { return }
        noteUserInteraction()
        switch action {
        case .confirm:
            leftClick()
        case .cancel:
            rightClick()
        case .wheelUp:
            wheel(true)
        case .wheelDown:
            wheel(false)
        case .toggleMouse:
            toggleMouse()
        case .holdLeft:
            break   // 由 onHoldLeft 直接驱动按下 / 松开
        case .screenshot:
            saveScreenshot(nil)
        case .quickSave:
            quickSave()
        case .quickLoad:
            quickLoad()
        case .none:
            break
        }
    }

    /// 左摇杆 → 相对移动虚拟鼠标指针（首次使用时自动打开虚拟鼠标面板并显示光标）
    private func gamepadMovePointer(dx: Double, dy: Double) {
        guard session != nil, !suspended else { return }
        noteUserInteraction()
        if !mouseEnabled {
            mouseEnabled = true
            VGLog.write("input.gamepad mouse=on root=\(root)")
        }
        let step = Double(max(8, frameWidth / 40)) * VGPadSettings.stickSpeed
        moveVirtualPointer(dx: dx * step, dy: dy * step)
    }

    /// 快捷存档：向核心发送设置里选定的功能键（等效外接键盘 F5；仅对绑定该功能键的引擎 / 游戏生效）
    func quickSave() {
        let key = Int32(VGPadSettings.quickSaveKey)
        let fw = frameWidth
        let fh = frameHeight
        VGLog.write("input.quick action=save key=\(key) root=\(root) frame=\(fw)x\(fh)")
        session?.pressFunctionKey(key)
        noteUserInteraction()
    }

    /// 快捷读档：向核心发送设置里选定的功能键（等效外接键盘 F9；仅对绑定该功能键的引擎 / 游戏生效）
    func quickLoad() {
        let key = Int32(VGPadSettings.quickLoadKey)
        let fw = frameWidth
        let fh = frameHeight
        VGLog.write("input.quick action=load key=\(key) root=\(root) frame=\(fw)x\(fh)")
        session?.pressFunctionKey(key)
        noteUserInteraction()
    }

    /// 取当前核心软件帧（RGBA8，原始分辨率）的拷贝；未启动或尚无帧时返回 nil。仅主线程调用。
    func currentFrameSnapshot() -> (data: Data, width: Int, height: Int)? {
        guard let s = session, let pixels = s.framePixels else { return nil }
        let w = Int(s.frameWidth)
        let h = Int(s.frameHeight)
        guard w > 0, h > 0 else { return nil }
        return (Data(bytes: pixels, count: w * h * 4), w, h)
    }

    /// 保存当前画面到 Documents/Screenshots/（PNG 编码与写盘在后台队列，完成后回主线程回调）
    func saveScreenshot(_ completion: ((VGScreenshotRecord?) -> Void)?) {
        guard let shot = currentFrameSnapshot() else {
            VGLog.write("shot.save.fail reason=no-frame root=\(root)")
            completion?(nil)
            return
        }
        let rootPath = root
        let title = VGToolbox.games().first(where: { $0.root == root })?.displayTitle ?? URL(fileURLWithPath: root).lastPathComponent
        DispatchQueue.global(qos: .userInitiated).async {
            let record = VGScreenshotStore.save(rgba: shot.data, width: shot.width, height: shot.height, gameRoot: rootPath, gameTitle: title)
            DispatchQueue.main.async {
                if let record {
                    VGLog.write("shot.save.done root=\(rootPath) file=\(record.name) bytes=\(record.byteCount)")
                }
                completion?(record)
            }
        }
    }

    // ---- 虚拟鼠标（坐标范围按当前 frame 尺寸）----
    func setVirtualPointer(_ x: Int32, _ y: Int32) {
        lastInteraction = CACurrentMediaTime()
        assistAccum = 0
        let maxX = Int32(max(frameWidth - 1, 0))
        let maxY = Int32(max(frameHeight - 1, 0))
        virtualX = max(0, min(maxX, x))
        virtualY = max(0, min(maxY, y))
        virtualPlaced = true
        publishVirtualCursor()
        session?.setPointerX(virtualX, y: virtualY)
    }

    private func publishVirtualCursor() {
        let fw = CGFloat(max(frameWidth, 1))
        let fh = CGFloat(max(frameHeight, 1))
        let nx = min(max((CGFloat(virtualX) + 0.5) / fw, 0), 1)
        let ny = min(max((CGFloat(virtualY) + 0.5) / fh, 0), 1)
        if abs(nx - virtualCursorNorm.x) > 0.0005 || abs(ny - virtualCursorNorm.y) > 0.0005 {
            virtualCursorNorm = CGPoint(x: nx, y: ny)
        }
    }

    /// 外接键盘方向键：按画面宽度自适应步长（Shift 加速 3x，Option 精调 0.45x）；首次使用自动打开虚拟鼠标以显示光标
    func keyboardMovePointer(dx: Double, dy: Double, fine: Bool, fast: Bool) {
        guard session != nil else { return }
        if !mouseEnabled {
            mouseEnabled = true
            VGLog.write("input.keyboard mouse=on root=\(root)")
        }
        let base = Double(max(8, frameWidth / 40))
        let step = base * (fine ? 0.45 : (fast ? 3.0 : 1.0))
        moveVirtualPointer(dx: dx * step, dy: dy * step)
    }

    func moveVirtualPointer(dx: Double, dy: Double) {
        let maxX = Double(max(frameWidth - 1, 0))
        let maxY = Double(max(frameHeight - 1, 0))
        let nx = max(0.0, min(maxX, Double(virtualX) + dx))
        let ny = max(0.0, min(maxY, Double(virtualY) + dy))
        setVirtualPointer(Int32(nx.rounded()), Int32(ny.rounded()))
    }

    private func clampVirtualPointer() {
        if !virtualPlaced {
            // 尚未使用虚拟鼠标：默认居中（按真实 frame 尺寸）
            virtualX = Int32(max(frameWidth / 2 - 1, 0))
            virtualY = Int32(max(frameHeight / 2 - 1, 0))
            publishVirtualCursor()
            return
        }
        let maxX = Int32(max(frameWidth - 1, 0))
        let maxY = Int32(max(frameHeight - 1, 0))
        virtualX = max(0, min(maxX, virtualX))
        virtualY = max(0, min(maxY, virtualY))
        publishVirtualCursor()
        if mouseEnabled {
            session?.setPointerX(virtualX, y: virtualY)
        }
    }

    func toggleMouse() {
        mouseEnabled.toggle()
        lastInteraction = CACurrentMediaTime()
        assistAccum = 0
        VGLog.write("input.mouse.toggle enabled=\(mouseEnabled ? 1 : 0)")
        if mouseEnabled {
            if !virtualPlaced {
                virtualX = Int32(max(frameWidth / 2 - 1, 0))
                virtualY = Int32(max(frameHeight / 2 - 1, 0))
            }
            setVirtualPointer(virtualX, virtualY)
        } else if holdLeft {
            setHoldLeft(false)
        }
    }

    /// 点按左键（按下 + 抬起一次）
    func leftClick() {
        guard let s = session else { return }
        lastInteraction = CACurrentMediaTime()
        assistAccum = 0
        s.pressAction(0, down: true)
        s.pressAction(0, down: false)
    }

    /// 左键按住/松开（切换式）：按住后在触控板拖动再松开，可触发按住拖动类手势（flick 等）
    func setHoldLeft(_ on: Bool) {
        guard holdLeft != on else { return }
        holdLeft = on
        lastInteraction = CACurrentMediaTime()
        assistAccum = 0
        session?.pressAction(0, down: on)
    }

    /// 滚轮：up = true → action 2（上一页 / 向上），up = false → action 3（下一页 / 向下）
    func wheel(_ up: Bool) {
        guard let s = session else { return }
        lastInteraction = CACurrentMediaTime()
        assistAccum = 0
        let a: Int32 = up ? 2 : 3
        s.pressAction(a, down: true)
        s.pressAction(a, down: false)
    }
}

final class GameMTKView: MTKView {
    weak var controller: GameController?

    // 外置画质辅助：渲染分辨率缩放（真实 Metal drawable 尺寸缩放；1.0 = 原始分辨率）
    private var renderScale: CGFloat = 1.0
    private var displayMode: VGDisplayScaleMode = .fit
    private var displayScale: CGFloat = 1.0

    // 互斥触屏手势状态机（单指与双指互斥；每一时刻只有一个手势生效）
    private enum TouchMode {
        case idle        // 空闲
        case pressing    // 单指按下，尚未超过位移阈值 / 未触发长按
        case dragging    // 拖动：移动指针（可选按住左键）
        case longPressed // 已触发长按右键，抬手不再点按
        case twoPending  // 双指刚落：抬起=右键点按；不动到延时=保持右键；移动=滚轮/右键滑动
        case twoWheel    // 双指滑动：垂直=滚轮多格，水平=一次右键
        case twoHold     // 双指按住不动：保持右键（action 1/6 按下）
        case twoLift     // 双指手势收尾：等待剩余手指全部抬起
    }
    private var mode: TouchMode = .idle
    private var trackingTouch: UITouch?
    private var startPoint: CGPoint = .zero
    private var startTime: CFTimeInterval = 0
    private var dragPressedLeft = false
    private var longPressWork: DispatchWorkItem?
    // 双指手势状态
    private var twoHoldWork: DispatchWorkItem?
    private var twoHolding = false
    private var twoStartCentroid: CGPoint = .zero
    private var twoLastCentroid: CGPoint = .zero
    private var twoStartTime: CFTimeInterval = 0
    private var twoMoved: CGFloat = 0
    private var twoWheelAccum: CGFloat = 0
    private var twoHorizontalFired = false
    private var twoTapCandidate = false
    // 键盘连发去抖（Tab / F 键）
    private var lastGuardKey: Int = -1
    private var lastGuardTime: CFTimeInterval = 0
    private var loggedKeyboardInput = false

    private let dragThreshold: CGFloat = 12       // 点按位移容错（pt）
    private let longPressDelay: CFTimeInterval = 0.5
    private let swipeMinDistance: CGFloat = 56
    private let swipeMaxDuration: CFTimeInterval = 0.45

    deinit {
        longPressWork?.cancel()
        twoHoldWork?.cancel()
    }

    // MARK: - 画质辅助（分辨率缩放）

    func applyRenderScale(_ scale: CGFloat) {
        let s = max(0.35, min(1.0, scale))
        if abs(s - renderScale) > 0.001 {
            renderScale = s
            setNeedsLayout()
        }
        updateDrawableSize()
    }

    func applyDisplayMode(_ mode: VGDisplayScaleMode, scale: CGFloat) {
        displayMode = mode
        displayScale = min(2, max(0.5, scale))
        setNeedsDisplay()
    }

    override func layoutSubviews() {
        super.layoutSubviews()
        updateDrawableSize()
        reportSafeAreaIfNeeded()
        // R9 VideoOutput：覆盖层（视频）与全屏视图 bounds 同步
        controller?.videoViewDidLayout(bounds)
    }

    override func didMoveToWindow() {
        super.didMoveToWindow()
        updateDrawableSize()
        reportSafeAreaIfNeeded()
        controller?.videoViewDidLayout(bounds)
        // 视图进入窗口后异步取回第一响应者（窗口尚未就绪时同步调用会失败）
        if window != nil {
            DispatchQueue.main.async { [weak self] in
                self?.resumeKeyboardFocus()
            }
        }
    }

    override func safeAreaInsetsDidChange() {
        super.safeAreaInsetsDidChange()
        reportSafeAreaIfNeeded()
    }

    // 上报真实安全区（刘海 / 灵动岛 / Home 指示条）：UIKit 的 safeAreaInsets 是权威值，
    // 比 SwiftUI GeometryReader 在 ignoresSafeArea 组合下的读数可靠。
    private var lastReportedInsets: UIEdgeInsets = UIEdgeInsets(top: -1, left: -1, bottom: -1, right: -1)

    private func reportSafeAreaIfNeeded() {
        let raw = window?.safeAreaInsets ?? safeAreaInsets
        if abs(raw.top - lastReportedInsets.top) < 0.5 &&
            abs(raw.left - lastReportedInsets.left) < 0.5 &&
            abs(raw.bottom - lastReportedInsets.bottom) < 0.5 &&
            abs(raw.right - lastReportedInsets.right) < 0.5 {
            return
        }
        lastReportedInsets = raw
        DispatchQueue.main.async { [weak self] in
            self?.controller?.updateSafeInsets(raw)
        }
    }

    private func updateDrawableSize() {
        guard bounds.width > 1, bounds.height > 1 else { return }
        let native = max(contentScaleFactor, 1.0)
        let w = max(1, Int((bounds.width * native * renderScale).rounded()))
        let h = max(1, Int((bounds.height * native * renderScale).rounded()))
        if Int(drawableSize.width) != w || Int(drawableSize.height) != h {
            drawableSize = CGSize(width: w, height: h)
        }
    }

    // MARK: - 坐标映射

    /// 视图坐标 → 脚本坐标：按 session.frameWidth/frameHeight 与 Metal 实际等比 letterbox 区域换算
    /// （bounds 为全屏视图坐标，含被忽略的安全区；Metal 视口用同一 viewportRect 公式）
    private func scriptPoint(_ p: CGPoint) -> (x: Int32, y: Int32, inside: Bool) {
        let fw = CGFloat(max(controller?.frameWidth ?? 1280, 1))
        let fh = CGFloat(max(controller?.frameHeight ?? 720, 1))
        let rect = MetalRenderer.viewportRect(in: bounds.size, frameAspect: Double(fw / fh), mode: displayMode, scale: displayScale, frameWidth: fw)
        let nx = (p.x - rect.minX) / max(rect.width, 1)
        let ny = (p.y - rect.minY) / max(rect.height, 1)
        // 2% 容差：屏幕边缘 / 安全区附近的点按不会被误判为黑边（防漏触）；明显在黑边内则不触发点击
        let inside = nx >= -0.02 && nx <= 1.02 && ny >= -0.02 && ny <= 1.02
        let cx = min(max(nx, 0), 1)
        let cy = min(max(ny, 0), 1)
        let maxX = max(Int32(fw) - 1, 0)
        let maxY = max(Int32(fh) - 1, 0)
        let x = min(max(Int32((cx * fw).rounded(.down)), 0), maxX)
        let y = min(max(Int32((cy * fh).rounded(.down)), 0), maxY)
        return (x, y, inside)
    }

    // MARK: - 手势辅助

    /// 本视图自身上的活动手指（过滤掉落在 SwiftUI 浮层按钮上的触摸）
    private func activeTouches(_ event: UIEvent?, excluding: Set<UITouch> = []) -> [UITouch] {
        let all = event?.allTouches ?? []
        return all.filter { t in
            guard t.view === self else { return false }
            guard t.phase != .ended && t.phase != .cancelled else { return false }
            return !excluding.contains(where: { $0 === t })
        }
    }

    private func centroid(of touches: [UITouch]) -> CGPoint {
        guard !touches.isEmpty else { return .zero }
        var sx: CGFloat = 0
        var sy: CGFloat = 0
        for t in touches {
            let p = t.location(in: self)
            sx += p.x
            sy += p.y
        }
        let n = CGFloat(touches.count)
        return CGPoint(x: sx / n, y: sy / n)
    }

    private func scheduleLongPress() {
        longPressWork?.cancel()
        let work = DispatchWorkItem { [weak self] in
            self?.longPressFired()
        }
        longPressWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + longPressDelay, execute: work)
    }

    private func cancelLongPress() {
        longPressWork?.cancel()
        longPressWork = nil
    }

    private func longPressFired() {
        // 只有仍处于「按下未动」状态才触发：长按约 0.5s 不动 = 右键 / 取消菜单
        guard mode == .pressing, trackingTouch != nil else { return }
        longPressWork = nil
        mode = .longPressed
        controller?.hapticLongPress()
        controller?.rightClick()
    }

    private func releaseDragLeftIfNeeded() {
        if dragPressedLeft {
            dragPressedLeft = false
            controller?.setHoldLeft(false)
        }
    }

    private func scheduleTwoHold() {
        twoHoldWork?.cancel()
        let work = DispatchWorkItem { [weak self] in
            self?.twoHoldFired()
        }
        twoHoldWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + VGInputTuning.twoFingerHoldDelay, execute: work)
    }

    private func cancelTwoHold() {
        twoHoldWork?.cancel()
        twoHoldWork = nil
    }

    private func twoHoldFired() {
        // 双指按住不动达到延时：保持右键（兼容需要按住右键的引擎/游戏）
        guard mode == .twoPending, !twoHolding else { return }
        twoHoldWork = nil
        twoTapCandidate = false
        mode = .twoHold
        twoHolding = true
        controller?.hapticTwoFingerHold()
        controller?.beginRightHold()
    }

    private func endTwoHoldIfNeeded() {
        if twoHolding {
            twoHolding = false
            controller?.endRightHold()
        }
    }

    /// 第二根手指落下（或手势进行中又来一根）：取消单指手势，进入双指待定状态
    private func beginTwoFinger(_ active: [UITouch]) {
        cancelLongPress()
        cancelTwoHold()
        releaseDragLeftIfNeeded()
        endTwoHoldIfNeeded()
        trackingTouch = nil
        twoHolding = false
        let c = centroid(of: active)
        twoStartCentroid = c
        twoLastCentroid = c
        twoStartTime = CACurrentMediaTime()
        twoMoved = 0
        twoWheelAccum = 0
        twoHorizontalFired = false
        twoTapCandidate = true
        mode = .twoPending
        scheduleTwoHold()
    }

    private func handleTwoFingerMove(_ event: UIEvent?) {
        let active = activeTouches(event)
        guard active.count >= 2 else { return }
        let c = centroid(of: active)
        let dy = c.y - twoLastCentroid.y
        twoLastCentroid = c
        let totalDx = c.x - twoStartCentroid.x
        let totalDy = c.y - twoStartCentroid.y
        let totalDist = hypot(totalDx, totalDy)
        if totalDist > twoMoved { twoMoved = totalDist }
        if mode == .twoPending {
            guard totalDist > VGInputTuning.twoFingerMoveThreshold else { return }
            cancelTwoHold()
            mode = .twoWheel
            twoTapCandidate = false
        }
        guard mode == .twoWheel else { return }
        // 垂直双指滑动 = 滚轮多格（方向与单指上/下滑一致：下滑=上一页，上滑=下一页）
        let notch = VGInputTuning.twoFingerNotch
        twoWheelAccum += dy
        var guardCount = 0
        while abs(twoWheelAccum) >= notch && guardCount < 8 {
            let down = twoWheelAccum > 0
            controller?.wheel(down)
            twoWheelAccum += down ? -notch : notch
            guardCount += 1
        }
        // 水平双指滑动 = 一次右键（菜单 / 取消）
        if !twoHorizontalFired && abs(totalDx) > abs(totalDy) * 1.4 && abs(totalDx) >= VGInputTuning.twoFingerHorizontalMin {
            twoHorizontalFired = true
            controller?.rightClick()
        }
    }

    private func finishTwoFinger(_ touches: Set<UITouch>, event: UIEvent?, cancelled: Bool) {
        let remaining = activeTouches(event, excluding: touches)
        switch mode {
        case .twoPending:
            cancelTwoHold()
            let duration = CACurrentMediaTime() - twoStartTime
            let quickTap = twoTapCandidate && twoMoved <= VGInputTuning.twoFingerMoveThreshold &&
                duration <= VGInputTuning.twoFingerTapMaxDuration
            if !cancelled && quickTap {
                // 双指快速点按 = 右键点按（两指先后抬起也算一次）
                twoTapCandidate = false
                controller?.rightClick()
                mode = remaining.isEmpty ? .idle : .twoLift
            } else if remaining.isEmpty {
                mode = .idle
            } else {
                // 仍有一根手指未抬起：忽略它直到全部抬起（不误触发单指点按）
                twoTapCandidate = false
                mode = .twoLift
            }
        case .twoWheel:
            cancelTwoHold()
            mode = remaining.isEmpty ? .idle : .twoLift
        case .twoHold:
            cancelTwoHold()
            endTwoHoldIfNeeded()
            mode = remaining.isEmpty ? .idle : .twoLift
        case .twoLift:
            if remaining.isEmpty { mode = .idle }
        default:
            break
        }
    }

    /// 切后台 / 关闭 / 来电等场景：立即取消一切进行中的手势并释放按住状态（由 GameController 主线程调用）
    func cancelActiveGestures() {
        cancelLongPress()
        cancelTwoHold()
        releaseDragLeftIfNeeded()
        endTwoHoldIfNeeded()
        trackingTouch = nil
        twoHolding = false
        if mode != .idle {
            mode = .idle
        }
    }

    // MARK: - 硬件键盘（外接键盘 / iPad 键盘 / Mac 键盘）

    override var canBecomeFirstResponder: Bool { true }

    /// 恢复键盘焦点（进入前台、控制器 start 时调用）
    func resumeKeyboardFocus() {
        guard window != nil, !isFirstResponder else { return }
        _ = becomeFirstResponder()
    }

    private func handlePresses(_ presses: Set<UIPress>, with event: UIPressesEvent?, down: Bool) -> Bool {
        var handled = false
        for press in presses {
            guard let key = press.key else { continue }
            // Command / Control 组合键留给系统（Cmd+H、Cmd+Space 等），不拦截
            if key.modifierFlags.contains(.command) || key.modifierFlags.contains(.control) { continue }
            let action = VGKeyboardMap.action(for: key.keyCode)
            if action == .unhandled { continue }
            handled = true
            if !loggedKeyboardInput {
                loggedKeyboardInput = true
                VGLog.write("input.keyboard first=\(VGKeyboardMap.logName(for: key.keyCode))")
            }
            performKeyAction(action, key: key, usage: key.keyCode, down: down)
        }
        return handled
    }

    private func performKeyAction(_ action: VGKeyAction, key: UIKey, usage: UIKeyboardHIDUsage, down: Bool) {
        switch action {
        case .leftClick:
            if down { controller?.leftClick() }
        case .rightClick:
            if down { controller?.rightClick() }
        case .wheel(let up):
            if down { controller?.wheel(up) }
        case .pointer(let dx, let dy):
            if down {
                let mods = key.modifierFlags
                controller?.keyboardMovePointer(dx: dx, dy: dy,
                                                fine: mods.contains(.alternate),
                                                fast: mods.contains(.shift))
            }
        case .toggleMouse:
            // Tab 在按下沿触发；连发去抖，避免按住 Tab 反复开关
            if down, allowGuardedKey(usage.rawValue) {
                controller?.toggleMouse()
            }
        case .functionKey(let n):
            if down, allowGuardedKey(1000 + Int(n)) {
                controller?.pressKey(n)
            }
        case .unhandled:
            break
        }
    }

    private func allowGuardedKey(_ code: Int) -> Bool {
        let now = CACurrentMediaTime()
        if code == lastGuardKey && now - lastGuardTime < VGInputTuning.keyboardRepeatGuard {
            return false
        }
        lastGuardKey = code
        lastGuardTime = now
        return true
    }

    override func pressesBegan(_ presses: Set<UIPress>, with event: UIPressesEvent?) {
        controller?.noteUserInteraction()
        if !handlePresses(presses, with: event, down: true) {
            super.pressesBegan(presses, with: event)
        }
    }

    override func pressesEnded(_ presses: Set<UIPress>, with event: UIPressesEvent?) {
        if !handlePresses(presses, with: event, down: false) {
            super.pressesEnded(presses, with: event)
        }
    }

    override func pressesCancelled(_ presses: Set<UIPress>, with event: UIPressesEvent?) {
        if !handlePresses(presses, with: event, down: false) {
            super.pressesCancelled(presses, with: event)
        }
    }

    // MARK: - 触摸事件（单指：点按=左键 / 拖动=移动指针 / 长按=右键 / 滑动=滚轮或右键；双指：点按=右键 / 按住=保持右键 / 滑动=滚轮多格或右键）

    override func touchesBegan(_ touches: Set<UITouch>, with event: UIEvent?) {
        super.touchesBegan(touches, with: event)
        controller?.noteUserInteraction()
        // 触摸游戏画面时顺便取回键盘焦点（设置面板关闭后也能继续用外接键盘）
        resumeKeyboardFocus()
        let active = activeTouches(event)
        if active.count >= 2 {
            beginTwoFinger(active)
            return
        }
        // 单指：仅在空闲时开始（双指收尾期间忽略多余手指，避免误触）
        guard mode == .idle, let t = touches.first(where: { $0.view === self }) ?? touches.first else { return }
        trackingTouch = t
        startPoint = t.location(in: self)
        startTime = CACurrentMediaTime()
        dragPressedLeft = false
        twoHolding = false
        mode = .pressing
        let m = scriptPoint(startPoint)
        controller?.setPointer(m.x, m.y)
        scheduleLongPress()
    }

    override func touchesMoved(_ touches: Set<UITouch>, with event: UIEvent?) {
        super.touchesMoved(touches, with: event)
        controller?.noteUserInteraction()
        switch mode {
        case .twoPending, .twoWheel:
            handleTwoFingerMove(event)
            return
        case .pressing, .dragging:
            break
        default:
            return
        }
        guard let t = trackingTouch else { return }
        if !touches.contains(where: { $0 === t }) { return }
        let p = t.location(in: self)
        let dist = hypot(p.x - startPoint.x, p.y - startPoint.y)
        if mode == .pressing {
            if dist <= dragThreshold {
                // 点按容错：阈值内的小抖动仍算点按，并跟随更新指针提高精度
                let m = scriptPoint(p)
                controller?.setPointer(m.x, m.y)
                return
            }
            // 超过阈值 → 拖动：取消长按计时，之后抬手不再触发点按
            cancelLongPress()
            mode = .dragging
            if VGSettings.dragHoldsLeft {
                dragPressedLeft = true
                controller?.setHoldLeft(true)
            }
        }
        let m = scriptPoint(p)
        controller?.setPointer(m.x, m.y)
    }

    override func touchesEnded(_ touches: Set<UITouch>, with event: UIEvent?) {
        super.touchesEnded(touches, with: event)
        finishTouches(touches, event: event, cancelled: false)
    }

    override func touchesCancelled(_ touches: Set<UITouch>, with event: UIEvent?) {
        super.touchesCancelled(touches, with: event)
        finishTouches(touches, event: event, cancelled: true)
    }

    private func finishTouches(_ touches: Set<UITouch>, event: UIEvent?, cancelled: Bool) {
        controller?.noteUserInteraction()
        switch mode {
        case .twoPending, .twoWheel, .twoHold, .twoLift:
            finishTwoFinger(touches, event: event, cancelled: cancelled)
            return
        case .pressing, .dragging, .longPressed:
            break
        case .idle:
            return
        }
        let current = mode
        let tracked = trackingTouch
        cancelLongPress()
        trackingTouch = nil
        mode = .idle
        if current == .longPressed {
            // 长按已触发右键，抬手不再产生点按
            return
        }
        if current == .pressing {
            // 点按 = 左键（位移容错、防漏触）：抬手处再更新一次指针；黑边外不触发点击
            guard !cancelled, let t = tracked ?? touches.first else { return }
            let p = t.location(in: self)
            let m = scriptPoint(p)
            if m.inside {
                controller?.setPointer(m.x, m.y)
                controller?.leftClick()
            }
            return
        }
        // 拖动结束：释放可选按住左键，不触发点按；按速度 + 方向识别「滑动」
        releaseDragLeftIfNeeded()
        guard !cancelled, let t = tracked ?? touches.first else { return }
        let p = t.location(in: self)
        let dx = p.x - startPoint.x
        let dy = p.y - startPoint.y
        let dist = hypot(dx, dy)
        let duration = CACurrentMediaTime() - startTime
        guard dist >= swipeMinDistance, duration > 0, duration <= swipeMaxDuration else { return }
        let adx = abs(dx), ady = abs(dy)
        if ady > adx * 1.25 {
            // 垂直滑动 = 滚轮（翻页 / 推进）：上滑（dy<0）= 向下滚（下一页）；下滑 = 向上滚（上一页）
            let notches = max(1, min(5, Int(dist / 70)))
            for _ in 0..<notches {
                controller?.wheel(dy > 0)
            }
        } else if adx > ady * 1.25 {
            // 水平滑动 = 菜单 / 取消（右键）
            controller?.rightClick()
        }
    }
}

/// 画面浮层圆形图标按钮：点击区固定 44×44pt（满足 ≥44pt），位置由外层按 safeAreaInsets 避让
private struct OverlayIconButton: View {
    let systemName: String
    let size: CGFloat
    let tint: Color
    let label: String
    let action: () -> Void

    var body: some View {
        Button(action: action) {
            Image(systemName: systemName)
                .font(.system(size: size, weight: .semibold))
                .foregroundStyle(tint)
                .frame(width: 44, height: 44)
                .background(Circle().fill(Color.black.opacity(0.30)))
                .contentShape(Rectangle())
        }
        .buttonStyle(.plain)
        .accessibilityLabel(label)
    }
}

struct MetalGameView: UIViewRepresentable {
    @ObservedObject var controller: GameController

    func makeUIView(context: Context) -> GameMTKView {
        let v = GameMTKView(frame: .zero, device: MTLCreateSystemDefaultDevice())
        v.controller = controller
        v.isMultipleTouchEnabled = true
        v.autoResizeDrawable = false   // 画质辅助：drawableSize 由 renderScale 控制
        controller.attach(view: v)
        v.applyRenderScale(VGSettings.renderQuality.renderScale)
        v.applyDisplayMode(VGSettings.displayScaleMode, scale: VGSettings.displayScale)
        return v
    }

    func updateUIView(_ uiView: GameMTKView, context: Context) {
        uiView.controller = controller
    }
}

struct GameScreen: View {
    let game: LibraryItem
    let useCn: Bool
    @StateObject private var controller: GameController
    @Environment(\.dismiss) private var dismiss
    @State private var showSettings = false
    // R9（F-15）：截图完成提示（短暂显示后自动消失）
    @State private var shotNotice: String?
    @State private var shotNoticeToken = 0

    init(game: LibraryItem, useCn: Bool = true) {
        self.game = game
        self.useCn = useCn
        _controller = StateObject(wrappedValue: GameController(root: game.root, useCn: useCn))
    }

    private var insets: EdgeInsets { controller.safeInsets }

    /// 虚拟光标在整屏坐标中的位置：与 MetalRenderer.viewportRect 同一视口公式（含拉伸/整数倍/自定义缩放）
    private func virtualCursorPosition(in size: CGSize) -> CGPoint {
        let fw = CGFloat(max(controller.frameWidth, 1))
        let fh = CGFloat(max(controller.frameHeight, 1))
        let rect = MetalRenderer.viewportRect(in: size, frameAspect: Double(fw / fh),
                                             mode: VGSettings.displayScaleMode,
                                             scale: VGSettings.displayScale,
                                             frameWidth: fw)
        let nx = min(max(controller.virtualCursorNorm.x, 0), 1)
        let ny = min(max(controller.virtualCursorNorm.y, 0), 1)
        return CGPoint(x: rect.minX + rect.width * nx, y: rect.minY + rect.height * ny)
    }

    var body: some View {
        // 画面层与浮层都放在全屏 ZStack 内（.ignoresSafeArea 固定在根上，边界确定为整屏）；
        // 浮层再用全屏 GameMTKView 上报的 UIKit safeAreaInsets 内缩，避免 GeometryReader+ignoresSafeArea
        // 读出 0 inset 导致按钮压到刘海 / Home 指示条。
        ZStack {
            Color.black
            GeometryReader { geo in
                ZStack {
                    MetalGameView(controller: controller)
                    if controller.failed {
                        failureView
                    }
                    // 虚拟鼠标开启时显示光标（位置与 Metal viewportRect 同一映射；不拦截触摸）
                    if controller.mouseEnabled && !controller.failed {
                        VirtualCursorMark()
                            .position(virtualCursorPosition(in: geo.size))
                            .animation(.linear(duration: 0.04), value: controller.virtualCursorNorm)
                    }
                    // R9（F-05）：性能调试浮层（外置键 vgemu.setting.perfOverlay 开启时显示；不拦截触摸）
                    VGPerfOverlayView(model: controller.perfOverlay)
                        .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .topLeading)
                        .padding(.leading, insets.leading + 58)
                        .padding(.top, insets.top + 8)
                }
                .frame(width: geo.size.width, height: geo.size.height)
            }
            // 右下角：右键菜单按钮（≥44×44pt，按真实安全区内缩）
            if !controller.failed {
                OverlayIconButton(systemName: "ellipsis.circle.fill", size: 26,
                                  tint: .white.opacity(0.72), label: "菜单（右键）") {
                    controller.rightClick()
                }
                .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .bottomTrailing)
                .padding(.trailing, insets.trailing + 12)
                .padding(.bottom, insets.bottom + 12)
            }
            // 右上角：设置 + 虚拟鼠标开关（各 ≥44×44pt，按真实安全区内缩）
            if !controller.failed {
                HStack(spacing: 4) {
                    // R9（F-15）：保存当前画面到 Documents/Screenshots/（与手柄「截图」键、设置 → 截图管理同一存储）
                    OverlayIconButton(systemName: "camera.viewfinder", size: 22,
                                      tint: .white.opacity(0.72), label: "保存当前画面到截图画廊") {
                        controller.saveScreenshot { record in
                            shotNoticeToken += 1
                            let token = shotNoticeToken
                            if let record {
                                shotNotice = "已保存截图：" + record.name
                            } else {
                                shotNotice = "截图失败：当前没有可用画面"
                            }
                            DispatchQueue.main.asyncAfter(deadline: .now() + 1.8) {
                                if shotNoticeToken == token { shotNotice = nil }
                            }
                        }
                    }
                    OverlayIconButton(systemName: "gearshape.fill", size: 22,
                                      tint: .white.opacity(0.72), label: "设置") {
                        showSettings = true
                    }
                    OverlayIconButton(systemName: controller.mouseEnabled ? "cursorarrow.rays" : "cursorarrow",
                                      size: 24,
                                      tint: controller.mouseEnabled ? Color.orange : Color.white.opacity(0.72),
                                      label: controller.mouseEnabled ? "关闭虚拟鼠标" : "打开虚拟鼠标") {
                        withAnimation(.easeOut(duration: 0.18)) { controller.toggleMouse() }
                    }
                }
                .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .topTrailing)
                .padding(.trailing, insets.trailing + 12)
                .padding(.top, insets.top + 8)
            }
            // 左上角：关闭并返回游戏库（≥44×44pt，按真实安全区内缩）
            OverlayIconButton(systemName: "xmark.circle.fill", size: 26,
                              tint: .white.opacity(0.72), label: "关闭游戏并返回游戏库") {
                VGLog.write("game.close root=\(controller.root) useCn=\(controller.useCn)")
                controller.stop()
                dismiss()
            }
            .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .topLeading)
            .padding(.leading, insets.leading + 12)
            .padding(.top, insets.top + 8)
            // 底部：虚拟鼠标面板（按真实安全区内缩；顶部额外保留 ≥44pt 触控余量由面板内按钮保证）
            if controller.mouseEnabled && !controller.failed {
                VirtualMousePanel(controller: controller)
                    .padding(.leading, insets.leading + 8)
                    .padding(.trailing, insets.trailing + 8)
                    .padding(.bottom, max(insets.bottom, 8) + 6)
                    .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .bottom)
                    .transition(.move(edge: .bottom).combined(with: .opacity))
            }
            // R9（F-15）：截图完成提示（顶部居中，短暂显示，不拦截触摸）
            if let shotNotice {
                Text(shotNotice)
                    .font(.footnote.weight(.semibold))
                    .foregroundStyle(.white)
                    .padding(.horizontal, 14)
                    .padding(.vertical, 8)
                    .background(Color.black.opacity(0.66), in: Capsule())
                    .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .top)
                    .padding(.top, insets.top + 54)
                    .allowsHitTesting(false)
                    .accessibilityLabel(shotNotice)
            }
        }
        .ignoresSafeArea()
        .background(Color.black)
        .statusBarHidden(true)
        .persistentSystemOverlays(.hidden)
        .onAppear {
            controller.onExit = { dismiss() }
            controller.start()
        }
        .onDisappear { controller.stop() }
        .sheet(isPresented: $showSettings) {
            SettingsView()
        }
        .onChange(of: showSettings) { open in
            controller.settingsOpen = open
            controller.noteUserInteraction()
            if !open { controller.resumeKeyboardFocus() }
        }
    }

    private var failureView: some View {
        VStack(spacing: 12) {
            Image(systemName: "exclamationmark.triangle.fill")
                .font(.system(size: 30))
                .foregroundStyle(.orange)
            Text("启动失败")
                .font(.title2)
                .bold()
            Text(controller.errorText)
                .font(.footnote)
                .multilineTextAlignment(.center)
            Button("返回游戏库") {
                controller.stop()
                dismiss()
            }
            .buttonStyle(.borderedProminent)
            .frame(minHeight: 44)
            .accessibilityLabel("返回游戏库")
        }
        .padding(24)
        .frame(maxWidth: 420)
        .background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: 16))
        .padding()
        .frame(maxWidth: .infinity, maxHeight: .infinity)
    }
}
