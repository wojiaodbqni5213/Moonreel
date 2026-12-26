// Moonreel iOS — R11：WebM（VP9 / AV1）解复用 + VideoToolbox 硬解 → CVPixelBuffer 帧注入
//
// 管线：core webm_demux.cpp（EBML，零第三方）→ VGWebMDemuxer（CoreBridge.mm）→ 本类 VTDecompressionSession
//       → 解码回调 CVPixelBuffer → VGVideoOutput.pushPixelBuffer（AVSampleBufferDisplayLayer 覆盖层）。
// 约束：不引 FFmpeg / 任何 GPL；仅系统 VideoToolbox + core 自写解复用。
// R12（R12-14）：解复用流式（core open_file 按需读）；A_OPUS 音轨由 core webm_decode_opus（libopus，BSD）解码为
//       PCM，GameController 在后台调 VGDecodeWebMAudioAtPath（独立 demuxer）后按 playbackWall 墙钟节拍喂 AudioOutput。
// 状态：Windows 环境无 Xcode / swiftc，本文件仅过 static_check.py 静态句式审查，未实编、未真机验证。
import CoreMedia
import CoreVideo
import Foundation
import VideoToolbox

/// WebM 硬件解码播放器（VP9 / AV1）。demuxer 有视频轨且 VideoToolbox 能创建解码会话时初始化成功。
/// 所有方法与回调均在主线程（由 GameController.tick 驱动 pump）。
final class VGWebMHardwarePlayer {
    private let demuxer: VGWebMDemuxer
    private var session: VTDecompressionSession?
    private var formatDesc: CMVideoFormatDescription?
    let width: Int
    let height: Int
    let codecName: String
    let frameRate: Double
    // R12：音轨信息（A_OPUS → core libopus 解码后由 GameController 按 playbackWall 节拍喂 AudioOutput）
    let audioTrackNumber: Int
    let audioCodec: String
    let audioSampleRate: Int
    let audioChannels: Int
    var onPixelBuffer: ((CVPixelBuffer) -> Void)?
    var onEnded: (() -> Void)?
    var onError: ((String) -> Void)?
    private(set) var decodedFrames = 0
    private(set) var submittedFrames = 0
    private var pendingFrames = 0
    private var prefetched: (data: Data, pts: Int64, key: Bool)?
    private var hasBase = false
    private var basePts: Int64 = 0
    private var startWall: CFTimeInterval = 0
    private var ended = false
    private var reportedError = false
    private let defaultDurNs: Int64

    init?(url: URL) {
        var errOut: NSString?
        guard let dm = VGWebMDemuxer(path: url.path, error: &errOut) else {
            VGLog.write("webm: demux open failed: " + ((errOut as String?) ?? ""))
            return nil
        }
        let codec = dm.videoCodec
        guard dm.videoTrackNumber != 0, dm.videoWidth > 0, dm.videoHeight > 0 else {
            VGLog.write("webm: no video track name=" + url.lastPathComponent)
            return nil
        }
        guard codec == "V_VP9" || codec == "V_AV1" else {
            VGLog.write("webm: unsupported video codec=" + codec)
            return nil
        }
        guard let config = dm.videoCodecConfig,
              let fd = VGWebMHardwarePlayer.makeFormatDescription(demuxer: dm, config: config) else {
            VGLog.write("webm: format description failed codec=" + codec)
            return nil
        }
        guard let sess = VGWebMHardwarePlayer.makeSession(fd: fd) else {
            VGLog.write("webm: VTDecompressionSessionCreate failed codec=" + codec)
            return nil
        }
        self.demuxer = dm
        self.formatDesc = fd
        self.session = sess
        self.width = Int(dm.videoWidth)
        self.height = Int(dm.videoHeight)
        self.codecName = codec
        self.audioTrackNumber = Int(dm.audioTrackNumber)
        self.audioCodec = dm.audioCodec
        self.audioSampleRate = Int(dm.audioSampleRate)
        self.audioChannels = Int(dm.audioChannels)
        let dms = dm.videoDefaultDurationMs
        self.defaultDurNs = dms > 0.5 ? Int64(dms * 1_000_000.0) : 33_333_333
        self.frameRate = dms > 0.5 ? (1000.0 / dms) : 30.0
        // R12：流式解复用诊断（真机 checklist W8 观测行）
        VGLog.write("video.frames: demux open name=" + url.lastPathComponent + " vpkts=\(dm.videoPacketCount) keys=\(dm.videoKeyframeCount) audio=" + dm.audioCodec + "/\(dm.audioSampleRate) stream=\(dm.isStreaming ? 1 : 0) buffered=\(dm.bufferedBytes)B index=\(dm.indexBytes)B")
    }

    /// 是否有可解码的 A_OPUS 音轨（GameController 据此决定是否后台解码并喂 AudioOutput）
    var hasOpusAudio: Bool {
        audioTrackNumber != 0 && audioCodec == "A_OPUS" && audioSampleRate > 0 && audioChannels > 0
    }

    /// 播放墙钟起点（首次 pump 时设定；0=尚未开始；rewind() 复位）。A_OPUS 音轨以它为零点对拍。
    var playbackWall: CFTimeInterval { startWall }

    deinit {
        if let s = session {
            VTDecompressionSessionInvalidate(s)
        }
    }

    /// 停止并释放解码会话（主线程；之后对象不再可用）
    func stop() {
        ended = true
        prefetched = nil
        onPixelBuffer = nil
        onEnded = nil
        onError = nil
        if let s = session {
            VTDecompressionSessionInvalidate(s)
            VTDecompressionSessionWaitForAsynchronousFrames(s)
            session = nil
        }
    }

    /// 循环播放：回到视频轨首个关键帧，重置节拍基准（在飞帧的 pendingFrames 由回调自然平衡）
    func rewind() {
        demuxer.rewindVideo()
        prefetched = nil
        hasBase = false
        basePts = 0
        startWall = 0
        ended = false
        reportedError = false
        decodedFrames = 0
        submittedFrames = 0
    }

    /// 节拍驱动（主线程，由 GameController.tick 调用）：按 PTS 到点提交解码，最多 maxSubmits 帧 / 至多 3 帧在飞。
    func pump(now: CFTimeInterval, maxSubmits: Int = 2) {
        guard !ended, let sess = session, let fd = formatDesc else { return }
        if startWall == 0 { startWall = now }
        var budget = maxSubmits
        while budget > 0 && pendingFrames < 3 {
            if prefetched == nil {
                var pts: Int64 = 0
                var size: Int = 0
                var key: ObjCBool = false
                var perr: NSString?
                let ptr = demuxer.readNextVideoPacket(&pts, keyframe: &key, size: &size, error: &perr)
                guard let p = ptr, size > 0 else {
                    if let e = perr as String?, !e.isEmpty {
                        fail("WebM 解复用失败：" + e)
                        return
                    }
                    ended = true
                    onEnded?()
                    return
                }
                let d = Data(bytes: p, count: size)
                prefetched = (d, pts, key.boolValue)
            }
            guard let pkt = prefetched else { return }
            if !hasBase {
                hasBase = true
                basePts = pkt.pts
            }
            let due = startWall + Double(pkt.pts - basePts) / 1e9
            if now + 0.004 < due { break }
            prefetched = nil
            guard let sb = makeSampleBuffer(data: pkt.data, pts: pkt.pts, keyframe: pkt.key, format: fd, durNs: defaultDurNs) else {
                fail("CMSampleBuffer 创建失败")
                return
            }
            pendingFrames += 1
            var infoFlags = VTDecodeInfoFlags()
            let status = VTDecompressionSessionDecodeFrame(sess, sampleBuffer: sb, flags: [], infoFlagsOut: &infoFlags) {
                [weak self] status, _, imageBuffer, _, _ in
                DispatchQueue.main.async {
                    guard let self = self else { return }
                    self.pendingFrames = max(0, self.pendingFrames - 1)
                    if status != noErr || imageBuffer == nil {
                        self.fail("VideoToolbox 解码失败 status=" + String(status))
                        return
                    }
                    self.decodedFrames += 1
                    self.onPixelBuffer?(imageBuffer!)
                }
            }
            if status != noErr {
                pendingFrames = max(0, pendingFrames - 1)
                fail("VideoToolbox 提交解码失败 status=" + String(status))
                return
            }
            submittedFrames += 1
            budget -= 1
        }
    }

    // MARK: 内部实现

    private func fail(_ reason: String) {
        if reportedError { return }
        reportedError = true
        ended = true
        prefetched = nil
        VGLog.write("webm: " + reason)
        onError?(reason)
    }

    private func makeSampleBuffer(data: Data, pts: Int64, keyframe: Bool, format: CMVideoFormatDescription,
                                  durNs: Int64) -> CMSampleBuffer? {
        let size = data.count
        var bb: CMBlockBuffer?
        let st1 = CMBlockBufferCreateWithMemoryBlock(allocator: kCFAllocatorDefault, memoryBlock: nil, blockLength: size,
                                                     blockAllocator: kCFAllocatorDefault, customBlockSource: nil,
                                                     offsetToData: 0, dataLength: size, flags: 0, blockBufferOut: &bb)
        guard st1 == kCMBlockBufferNoErr, let block = bb else { return nil }
        let st2: OSStatus = data.withUnsafeBytes { (raw: UnsafeRawBufferPointer) -> OSStatus in
            guard let base = raw.baseAddress else { return -1 }
            return CMBlockBufferReplaceDataBytes(with: base, blockBuffer: block, offsetIntoDestination: 0, dataLength: size)
        }
        guard st2 == kCMBlockBufferNoErr else { return nil }
        var timing = CMSampleTimingInfo(duration: CMTime(value: CMTimeValue(durNs), timescale: 1_000_000_000),
                                        presentationTimeStamp: CMTime(value: CMTimeValue(pts), timescale: 1_000_000_000),
                                        decodeTimeStamp: CMTime.invalid)
        var sampleSize = size
        var sb: CMSampleBuffer?
        let st3 = CMSampleBufferCreateReady(allocator: kCFAllocatorDefault, dataBuffer: block, formatDescription: format,
                                            sampleCount: 1, sampleTimingEntryCount: 1, sampleTimingArray: &timing,
                                            sampleSizeEntryCount: 1, sampleSizeArray: &sampleSize, sampleBufferOut: &sb)
        guard st3 == noErr, let s = sb else { return nil }
        if !keyframe {
            CMSetAttachment(s, key: kCMSampleAttachmentKey_NotSync as CFString, value: kCFBooleanTrue,
                            attachmentMode: kCMAttachmentMode_ShouldPropagate)
        }
        return s
    }

    private static func fourCC(_ s: String) -> FourCharCode {
        var v: FourCharCode = 0
        for b in s.utf8 { v = (v << 8) | FourCharCode(b) }
        return v
    }

    /// CMVideoFormatDescription：FormatName = "vp09"/"av01"，SampleDescriptionExtensionAtoms[fourcc] = vpcC/av1C 记录。
    private static func makeFormatDescription(demuxer: VGWebMDemuxer, config: Data) -> CMVideoFormatDescription? {
        let fourcc = demuxer.videoFourcc
        guard !fourcc.isEmpty else { return nil }
        let atoms: [String: Any] = [fourcc: config]
        let extensions: [CFString: Any] = [
            kCMFormatDescriptionExtension_FormatName: fourcc as CFString,
            kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms: atoms as CFDictionary,
        ]
        var fd: CMVideoFormatDescription?
        let st = CMVideoFormatDescriptionCreate(allocator: kCFAllocatorDefault, codecType: CMVideoCodecType(fourCC(fourcc)),
                                                width: Int32(demuxer.videoWidth), height: Int32(demuxer.videoHeight),
                                                extensions: extensions as CFDictionary, formatDescriptionOut: &fd)
        if st != noErr {
            VGLog.write("webm: CMVideoFormatDescriptionCreate status=" + String(st) + " fourcc=" + fourcc)
            return nil
        }
        return fd
    }

    private static func makeSession(fd: CMVideoFormatDescription) -> VTDecompressionSession? {
        // kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder 仅 iOS 17+；低版本用默认解码器选择。
        var decoderSpec: [CFString: Any] = [:]
        if #available(iOS 17.0, *) {
            decoderSpec[kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder] = true
        }
        let imageAttrs: [CFString: Any] = [
            kCVPixelBufferPixelFormatTypeKey: kCVPixelFormatType_32BGRA,
            kCVPixelBufferIOSurfacePropertiesKey: [CFString: Any](),
            kCVPixelBufferMetalCompatibilityKey: true,
        ]
        var sess: VTDecompressionSession?
        let st = VTDecompressionSessionCreate(allocator: kCFAllocatorDefault, formatDescription: fd,
                                              decoderSpecification: decoderSpec as CFDictionary,
                                              imageBufferAttributes: imageAttrs as CFDictionary,
                                              outputCallback: nil, decompressionSessionOut: &sess)
        if st != noErr {
            VGLog.write("webm: VTDecompressionSessionCreate status=" + String(st))
            return nil
        }
        return sess
    }
}
