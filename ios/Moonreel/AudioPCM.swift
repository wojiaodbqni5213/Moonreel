// Moonreel iOS — PCM 转换（R8-IOS-9）
// core 各引擎输出：int16 交错 PCM，声道数 1/2（及少数 >2），采样率随解码资源变化（22050/44100/48000 等）。
// 本文件把它们统一成「float32 立体声交错，输出采样率」：
//   - 声道整理：单声道复制到左右声道；>2 声道取前两声道；2 声道直达。
//   - 采样率相同：直接 int16 → float32（/32768），零额外延迟。
//   - 采样率不同：AVAudioConverter 流式重采样（Int16 交错立体声 → Float32 非交错立体声，高质量、无预卷延迟）。
// 线程：只由主线程在 AudioOutput.push() 中串行调用；音频渲染回调不触碰本类。
import AVFoundation

final class AudioPCMConverter {
    private let outputRate: Double
    private var converter: AVAudioConverter?
    private var converterKey: String = ""
    private var inputFormat: AVAudioFormat?
    private var outputFormat: AVAudioFormat?
    private var staging: [Int16] = []   // 声道整理后的立体声交错 int16（重采样输入暂存）

    // 统计（主线程读写；诊断用）
    private(set) var directBlocks = 0
    private(set) var resampledBlocks = 0
    private(set) var emptyOutputBlocks = 0
    private(set) var failures = 0
    private(set) var lastFailure: String = ""

    init(outputRate: Double) {
        self.outputRate = max(8000.0, min(192000.0, outputRate))
    }

    /// 转换一块 PCM。返回交错立体声 float（L,R,L,R...）；失败返回 nil，重采样暂时无输出返回空数组。
    func convert(pcm: UnsafePointer<Int16>, frames: Int, channels: Int, sampleRate: Int) -> [Float]? {
        guard frames > 0, channels > 0, sampleRate > 0 else { return nil }
        if abs(Double(sampleRate) - outputRate) < 0.5 {
            return convertDirect(pcm: pcm, frames: frames, channels: channels)
        }
        return convertResampled(pcm: pcm, frames: frames, channels: channels, sampleRate: sampleRate)
    }

    // MARK: - 等采样率：直接转换

    private func convertDirect(pcm: UnsafePointer<Int16>, frames: Int, channels: Int) -> [Float] {
        directBlocks += 1
        var out = [Float]()
        out.reserveCapacity(frames * 2)
        let scale: Float = 1.0 / 32768.0
        if channels == 1 {
            for f in 0..<frames {
                let v = Float(pcm[f]) * scale
                out.append(v)
                out.append(v)
            }
        } else {
            for f in 0..<frames {
                let base = f * channels
                out.append(Float(pcm[base]) * scale)
                out.append(Float(pcm[base + 1]) * scale)
            }
        }
        return out
    }

    // MARK: - 变采样率：AVAudioConverter 流式重采样

    private func convertResampled(pcm: UnsafePointer<Int16>, frames: Int, channels: Int, sampleRate: Int) -> [Float]? {
        let key = String(sampleRate) + "->" + String(Int(outputRate.rounded()))
        if converter == nil || converterKey != key {
            if !buildConverter(sampleRate: sampleRate, key: key) { return nil }
        }
        guard let conv = converter, let inFmt = inputFormat, let outFmt = outputFormat else { return nil }

        // 1) 声道整理为交错立体声 int16
        let stereoCount = frames * 2
        if staging.count < stereoCount {
            staging = [Int16](repeating: 0, count: stereoCount)
        }
        staging.withUnsafeMutableBufferPointer { dst in
            guard let d = dst.baseAddress else { return }
            if channels == 1 {
                for f in 0..<frames {
                    let v = pcm[f]
                    d[f * 2] = v
                    d[f * 2 + 1] = v
                }
            } else {
                for f in 0..<frames {
                    let base = f * channels
                    d[f * 2] = pcm[base]
                    d[f * 2 + 1] = pcm[base + 1]
                }
            }
        }

        // 2) 装入 AVAudioPCMBuffer（交错 int16：channelData[0] 即全部样本）
        guard let inBuf = AVAudioPCMBuffer(pcmFormat: inFmt, frameCapacity: AVAudioFrameCount(frames)) else {
            failures += 1
            lastFailure = "inBuf alloc failed"
            return nil
        }
        inBuf.frameLength = AVAudioFrameCount(frames)
        guard let inDst = inBuf.int16ChannelData?[0] else {
            failures += 1
            lastFailure = "inBuf channelData nil"
            return nil
        }
        staging.withUnsafeBufferPointer { src in
            if let base = src.baseAddress {
                memcpy(inDst, base, stereoCount * MemoryLayout<Int16>.size)
            }
        }

        // 3) 输出缓冲：按比例预估帧数 + 余量
        let ratio = outputRate / Double(sampleRate)
        let outCap = max(64, Int((Double(frames) * ratio).rounded(.up)) + 64)
        guard let outBuf = AVAudioPCMBuffer(pcmFormat: outFmt, frameCapacity: AVAudioFrameCount(outCap)) else {
            failures += 1
            lastFailure = "outBuf alloc failed"
            return nil
        }

        // 4) 一次给足输入，第二次报告 noDataNow 结束本次转换（流式：转换器保留内部滤波状态）
        var supplied = false
        var convErr: NSError?
        let status = conv.convert(to: outBuf, error: &convErr) { _, outStatus in
            if supplied {
                outStatus.pointee = .noDataNow
                return nil
            }
            supplied = true
            outStatus.pointee = .haveData
            return inBuf
        }
        if let e = convErr {
            failures += 1
            lastFailure = e.localizedDescription
            return nil
        }
        if status == .error {
            failures += 1
            lastFailure = "convert status=error"
            return nil
        }
        let produced = Int(outBuf.frameLength)
        if produced <= 0 {
            emptyOutputBlocks += 1
            return []
        }
        guard let planes = outBuf.floatChannelData else {
            failures += 1
            lastFailure = "outBuf floatChannelData nil"
            return nil
        }
        let l = planes[0]
        let r = planes[1]
        var out = [Float]()
        out.reserveCapacity(produced * 2)
        for i in 0..<produced {
            out.append(l[i])
            out.append(r[i])
        }
        resampledBlocks += 1
        return out
    }

    private func buildConverter(sampleRate: Int, key: String) -> Bool {
        converter = nil
        inputFormat = nil
        outputFormat = nil
        converterKey = ""
        guard let inFmt = AVAudioFormat(commonFormat: .pcmFormatInt16, sampleRate: Double(sampleRate),
                                        channels: 2, interleaved: true),
              let outFmt = AVAudioFormat(commonFormat: .pcmFormatFloat32, sampleRate: outputRate,
                                         channels: 2, interleaved: false) else {
            failures += 1
            lastFailure = "AVAudioFormat create failed"
            return false
        }
        guard let conv = AVAudioConverter(from: inFmt, to: outFmt) else {
            failures += 1
            lastFailure = "AVAudioConverter create failed"
            return false
        }
        // 高质量重采样；none = 不做预卷（首块无额外延迟，切歌/暂停恢复不拖尾）
        conv.sampleRateConverterQuality = AVAudioQuality.high.rawValue
        conv.primeMethod = .none
        inputFormat = inFmt
        outputFormat = outFmt
        converter = conv
        converterKey = key
        return true
    }

    /// 诊断摘要（中文）
    func diagnosticsText() -> String {
        return "直通块 " + String(directBlocks) + "，重采样块 " + String(resampledBlocks)
            + "，空输出块 " + String(emptyOutputBlocks) + "，失败 " + String(failures)
            + (lastFailure.isEmpty ? "" : "（" + lastFailure + "）")
    }
}
