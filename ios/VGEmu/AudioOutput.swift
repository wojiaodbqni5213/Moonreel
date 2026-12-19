// VGEmu iOS — 音频输出：AVAudioEngine + AVAudioSourceNode，环形缓冲吸收渲染/解码尖峰
import AVFoundation

final class AudioOutput {
    private let engine = AVAudioEngine()
    private var sourceNode: AVAudioSourceNode?
    private let lock = NSLock()
    private var ring: [Float]
    private let capacity: Int
    private var readIndex = 0
    private var writeIndex = 0
    private var available = 0  // 交错样本数（立体声 2 个一组）
    private var started = false
    private(set) var underruns = 0
    private var format: AVAudioFormat?
    // 外置总输出增益（0...1，只衰减 / 静音，不放大）：在音频渲染回调内实时应用
    private var gainValue: Float = 1.0

    init() {
        capacity = 44100 * 2 * 2  // 2 秒立体声（交错 float 样本）
        ring = [Float](repeating: 0, count: capacity)
    }

    func start(sampleRate: Double = 44100) {
        VGLog.write("audio: configure session")
        let session = AVAudioSession.sharedInstance()
        do {
            try session.setCategory(.playback, mode: .default, options: [])
            try session.setActive(true)
            VGLog.write("audio: session active")
        } catch {
            VGLog.write("audio: session error \(error)")
        }
        guard let fmt = AVAudioFormat(commonFormat: .pcmFormatFloat32, sampleRate: sampleRate,
                                      channels: 2, interleaved: false) else {
            VGLog.write("audio: format create failed")
            NSLog("VGEmu: AVAudioFormat create failed")
            return
        }
        format = fmt
        VGLog.write("audio: format ok sr=\(fmt.sampleRate) ch=\(fmt.channelCount) interleaved=\(fmt.isInterleaved)")
        var nsErr: NSString?
        let ok = VGRunCatchingExceptions({
            let node = AVAudioSourceNode(format: fmt) { [weak self] _, _, frameCount, abl -> OSStatus in
                guard let self else { return noErr }
                return self.render(frameCount: Int(frameCount), abl: abl)
            }
            self.engine.attach(node)
            self.engine.connect(node, to: self.engine.mainMixerNode, format: fmt)
            self.sourceNode = node
            self.engine.prepare()
            do {
                try self.engine.start()
                VGLog.write("audio: engine started")
            } catch {
                VGLog.write("audio: engine start error \(error)")
            }
        }, &nsErr)
        if !ok {
            VGLog.write("audio: exception \((nsErr as String?) ?? "")")
        }
    }

    /// 外置总输出增益：0...1（由设置界面的主音量 / 静音计算，只能衰减不放大），修改后下一次渲染立即生效
    func setGain(_ g: Float) {
        lock.lock()
        gainValue = max(0.0, min(1.0, g))
        lock.unlock()
    }

    var gain: Float {
        lock.lock()
        defer { lock.unlock() }
        return gainValue
    }

    func stop() {
        engine.stop()
        lock.lock()
        available = 0
        readIndex = 0
        writeIndex = 0
        started = false
        lock.unlock()
    }

    private func render(frameCount: Int, abl: UnsafeMutablePointer<AudioBufferList>) -> OSStatus {
        let list = UnsafeMutableAudioBufferListPointer(abl)
        if list.isEmpty || frameCount <= 0 { return noErr }
        var starved = false
        if list.count >= 2 {
            // 非交错：两个平面
            let n0 = min(frameCount, Int(list[0].mDataByteSize) / MemoryLayout<Float>.size)
            let n1 = min(frameCount, Int(list[1].mDataByteSize) / MemoryLayout<Float>.size)
            let l = list[0].mData?.assumingMemoryBound(to: Float.self)
            let r = list[1].mData?.assumingMemoryBound(to: Float.self)
            lock.lock()
            let g = gainValue
            for i in 0..<frameCount {
                if available >= 2 {
                    if i < n0 { l?[i] = ring[readIndex] * g }
                    readIndex = (readIndex + 1) % capacity
                    if i < n1 { r?[i] = ring[readIndex] * g }
                    readIndex = (readIndex + 1) % capacity
                    available -= 2
                } else {
                    if i < n0 { l?[i] = 0 }
                    if i < n1 { r?[i] = 0 }
                    starved = true
                }
            }
            if starved && started { underruns += 1 }
            lock.unlock()
        } else {
            // 交错：单缓冲，mNumberChannels 个声道交错
            let ch = max(1, Int(list[0].mNumberChannels))
            let total = min(frameCount * ch, Int(list[0].mDataByteSize) / MemoryLayout<Float>.size)
            guard let p = list[0].mData?.assumingMemoryBound(to: Float.self) else { return noErr }
            lock.lock()
            let g = gainValue
            for i in 0..<total {
                if available > 0 {
                    p[i] = ring[readIndex] * g
                    readIndex = (readIndex + 1) % capacity
                    available -= 1
                } else {
                    p[i] = 0
                    starved = true
                }
            }
            if starved && started { underruns += 1 }
            lock.unlock()
        }
        return noErr
    }

    // 主线程每步调用：把 core 的 int16 交错 PCM 转 float 追加进环形缓冲
    func push(pcm: UnsafePointer<Int16>, count: Int, sampleRate: Int, channels: Int) {
        guard count > 0, channels > 0 else { return }
        let frames = count / channels
        let outSamples = frames * 2
        if outSamples <= 0 { return }
        lock.lock()
        if outSamples > capacity {
            lock.unlock()
            return
        }
        if available + outSamples > capacity {
            let drop = available + outSamples - capacity
            readIndex = (readIndex + drop) % capacity
            available -= drop
        }
        if channels == 1 {
            for f in 0..<frames {
                let v = Float(pcm[f]) / 32768.0
                ring[writeIndex] = v
                writeIndex = (writeIndex + 1) % capacity
                ring[writeIndex] = v
                writeIndex = (writeIndex + 1) % capacity
            }
        } else {
            for f in 0..<frames {
                let l = Float(pcm[f * channels]) / 32768.0
                let r = Float(pcm[f * channels + 1]) / 32768.0
                ring[writeIndex] = l
                writeIndex = (writeIndex + 1) % capacity
                ring[writeIndex] = r
                writeIndex = (writeIndex + 1) % capacity
            }
        }
        available += outSamples
        started = true
        lock.unlock()
    }
}
