// Moonreel iOS — 视频输出原型（R8-IOS-13，新文件；不改任何既有文件）
//
// 评估结论（详见 G:/VGEmuTmp/ios8/SUMMARY_media.md 与 media_eval.md）：
//   路线 A 原生直出：MP4/M4V/MOV + H.264 / HEVC / MPEG-4 Part 2 → AVPlayer + AVPlayerLayer，
//                    底层由系统 VideoToolbox 硬解，音轨/时钟/后台切换由 AVFoundation 负责。
//   路线 B 帧注入  ：Ogg Theora(.ogv / Siglus OMV) 与（关闭原生优先时的）MP4/H.264 由 core 软解
//                    （mp4_video.cpp edge264、ogv_video.cpp libtheora、siglus OMV Theora）输出 BGRA/RGBA 帧，
//                    经 pushFrame / pushPixelBuffer 送入 AVSampleBufferDisplayLayer 覆盖层呈现；
//                    不改 MetalRenderer（归 ios-metal-dev），未来可由桥接/Metal 侧改走 CVMetalTextureCache 合成。
//   路线 C 不支持  ：WMV3/WMV2/VC-1(ASF)、MPEG-1/2(.mpg / PS / TS)、AVI、MKV/WebM、VP9/AV1 →
//                    iOS 原生无解码器、core 无解码器；FFmpeg（LGPL-2.1/GPL-2.0）不引入、不拷贝；
//                    结论 = 外部转码为 MP4(H.264) 后播放（转码产物只存 App 缓存，不写游戏目录）。
//   R10 媒体评估更新（详见 G:/VGEmuTmp/r10/R10-12/IOS_MEDIA_EVAL.md）：
//     - MPEG-1 PS(.mpg)：改走路线 B —— core mpeg_video.cpp（pl_mpeg，MIT，跨平台）软解 → pushFrame。
//       MPEG-2（含 0x1B5 序列扩展）pl_mpeg 不支持，仍走路线 C。
//     - VP9/AV1：VideoToolbox 系统解码器存在（VP9 iOS 14+；AV1 iOS 16+ 解码器/硬件仅部分机型），
//       但 AVFoundation 不解复用 WebM/MKV、core 也无 WebM 解复用 → 仍路线 C（未接入，不虚报）。
//     - AAC-LC：系统 AudioToolbox/AVFoundation 原生可解（.m4a/.aac，无需第三方）；core decode_aac_file
//       在 Apple 平台走 ExtAudioFile（R10 新增），Windows 走 Media Foundation。
//   R11 媒体接线更新（详见 G:/VGEmuTmp/r11/R11-13/SUMMARY.md）：
//     - WebM（VP9/AV1）：core webm_demux.cpp（EBML，自写零第三方）解复用 + VideoToolbox VTDecompressionSession
//       （WebMVideoPlayer.swift）硬解 → CVPixelBuffer → pushPixelBuffer；仅当硬件解码探测可用时走帧注入路线，
//       否则仍 transcodeRequired（不虚报）。
//   R12 媒体接线更新（详见 G:/VGEmuTmp/r12/R12-14/SUMMARY.md）：
//     - WebM A_OPUS 音轨：core webm_decode_opus（third_party/opus，libopus BSD-3-Clause）→ 交错 int16 PCM 48000Hz；
//       CoreBridge VGDecodeWebMAudioAtPath（独立流式 demuxer，可在后台线程）→ GameController.pumpWebMAudio 按
//       player.playbackWall 墙钟节拍喂 AudioOutput（muted 时不解码）；core open_file 改流式按需读（索引驻内存）。
//     - MPEG-1 PS：GameController tick 用 VGSoftwareVideo（core pl_mpeg）逐帧取帧 → GameScreen.pushVideoFrame；
//       可选 MP2 音轨后台解码后按帧节拍喂 AudioOutput。AAC 文件解码经 VGDecodeAudioFileAtPath 暴露给 Swift。
//
// 约束：全中文文案；不写游戏文件；外置设置仅辅助（只选解码/呈现路线，不改变游戏内播放与否）；
//       所有对外方法限主线程调用（CADisplayLink / 引擎桥接都在主线程）。
// 状态：Windows 无 Xcode，本文件为静态可编译设计，未在本地编译、未真机验证。
import AVFoundation
import CoreGraphics
import CoreMedia
import CoreVideo
import Foundation
import QuartzCore
import VideoToolbox

// MARK: - 枚举与探测结果

/// 视频容器（按文件签名识别，扩展名仅作兜底）
enum VGVideoContainer: String {
    case mp4 = "MP4/M4V/MOV"
    case ogv = "Ogg Theora"
    case omv = "OMV 1.1 (Siglus)"
    case asf = "ASF/WMV"
    case mpegPS = "MPEG-PS"
    case mpegTS = "MPEG-TS"
    case avi = "AVI"
    case mkv = "Matroska/WebM"
    case flv = "FLV"
    case unknown = "未知"
}

/// 视频呈现路线
enum VGVideoRoute: String {
    case nativeAVPlayer = "native"      // AVPlayer + AVPlayerLayer（系统硬解）
    case coreSoftwareFrames = "frames"  // core 软解 → pushFrame / pushPixelBuffer 帧注入
    case transcodeRequired = "transcode" // iOS 与 core 均无法解码：需外部转码
}

/// pushFrame 接受的像素排列（每像素 4 字节，行间可有 padding）
enum VGVideoPixelFormat: String {
    case bgra8 = "BGRA8"
    case rgba8 = "RGBA8"
}

/// 单个视频文件的探测结果
struct VGVideoProbeResult {
    let container: VGVideoContainer
    let codec: String          // "H.264" / "HEVC" / "Theora" / "WMV3 (WMV9)" / "未知" ...
    let route: VGVideoRoute
    let nativePlayable: Bool
    let note: String           // 中文结论（写日志 / 诊断页展示）
}

// MARK: - 外置辅助键（路由选择，默认原生优先）

enum VGVideoSettings {
    /// 外置辅助键（UserDefaults，默认 true）：MP4(H.264/HEVC/MPEG-4 Part 2) 优先 AVPlayer 原生硬解；
    /// false = 改走 core 软解后 pushFrame 帧注入。只切换解码/呈现路线，不改变游戏内是否播放视频。
    /// 供 ios-assist-dev / SettingsView 集成时使用（本文件不改他人文件）。
    static let nativePlaybackKey = "vgemu.setting.videoNativePlayback"

    static var prefersNativePlayback: Bool {
        let d = UserDefaults.standard
        if d.object(forKey: nativePlaybackKey) == nil { return true }
        return d.bool(forKey: nativePlaybackKey)
    }
}

// MARK: - F-14：E-mote / Live2D 运行时评估（仅评估与占位，不提供解码）

/// R9（F-14）结论：core 无 E-mote（.moe / M2 动画序列）与 Live2D Cubism（.moc3 / .model3.json）运行时；
/// Live2D Cubism SDK 为专有许可（需向 Live2D 单独申请授权），不随 App 分发，也不链接；
/// E-mote 运行时为商用 SDK。两者均不内置，立绘/短动画统一走 core 的 OMV/Theora 或静态差分呈现。
/// 本类型只提供能力位与中文说明（诊断/设置页可读），真实支持待后续（PARTIAL）。
enum VGAnimeRuntimeSupport {
    /// E-mote 运行时：未内置
    static let emoteSupported = false
    /// Live2D Cubism 运行时：未内置（专有 SDK 不链接）
    static let live2DSupported = false
    /// 兼容占位：识别到 E-mote / Live2D 资产时不崩溃，按静态立绘 / 跳过动画处理
    static let placeholderOnly = true

    static var summaryText: String {
        return "E-mote/Live2D（F-14 评估）：E-mote=" + (emoteSupported ? "支持" : "未内置") + " Live2D=" + (live2DSupported ? "支持" : "未内置")
            + "；仅评估占位（遇到对应资产按静态立绘/跳过动画处理，不崩溃）；Live2D Cubism SDK 为专有许可不链接。状态：PARTIAL（仅评估）"
    }
}

// MARK: - 视频能力探测（静态，无副作用）

enum VGVideoSupport {
    /// H.264 硬件解码（arm64 iOS 设备均为 true；模拟器可能为 false）
    static var hardwareH264: Bool { VTIsHardwareDecodeSupported(kCMVideoCodecType_H264) }

    /// HEVC 硬件解码
    static var hardwareHEVC: Bool { VTIsHardwareDecodeSupported(kCMVideoCodecType_HEVC) }

    /// VP9 硬件解码探测（VideoToolbox kCMVideoCodecType_VP9 = 'vp09'，iOS 14+；按 FourCC 探测，不依赖 SDK 符号）
    static var hardwareVP9: Bool { VTIsHardwareDecodeSupported(CMVideoCodecType(0x76703039)) }

    /// AV1 硬件解码探测（VideoToolbox kCMVideoCodecType_AV1 = 'av01'，iOS 16+ SDK；硬解仅 A17 Pro/M3 等新机型）
    static var hardwareAV1: Bool { VTIsHardwareDecodeSupported(CMVideoCodecType(0x61763031)) }

    /// AAC-LC 系统解码（AudioToolbox/AVFoundation 自带，所有 iOS 设备可用；不引第三方）
    static var systemAACDecode: Bool { true }

    /// 读取文件前 64KB 做签名 / 编码 fourcc 探测（不读取整文件，不修改文件）
    static func probe(url: URL) -> VGVideoProbeResult {
        var head = Data()
        if let fh = try? FileHandle(forReadingFrom: url) {
            head = (try? fh.read(upToCount: 65536)) ?? Data()
            try? fh.close()
        }
        return probe(head: head, fileExtension: url.pathExtension)
    }

    static func probe(head: Data, fileExtension: String) -> VGVideoProbeResult {
        let b = [UInt8](head)
        let ext = fileExtension.lowercased()
        // 1) 容器签名
        if b.count >= 12 && ascii(b, 4, "ftyp") {
            return probeMP4(b)
        }
        if b.count >= 4 && ascii(b, 0, "OggS") {
            return probeOgg(b)
        }
        if b.count >= 8 && matchBytes(b, 0, [0xA8, 0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00]) {
            // Siglus OMV 1.1 容器（0xA8 字节头 + 内部 Ogg Theora 流，可为透明视频/特效动画）
            return VGVideoProbeResult(container: .omv, codec: "OMV Theora", route: .coreSoftwareFrames, nativePlayable: false,
                                      note: "Siglus OMV 1.1（mov/*.omv，Ogg Theora 变体）：iOS 原生不支持；由 core siglus_engine 的 OMV 解码（自带 Theora）输出 BGRA 帧，现直接合成进帧缓冲经 MetalRenderer 显示，也可改走 pushFrame 帧注入")
        }
        if b.count >= 16 && matchBytes(b, 0, [0x30, 0x26, 0xB2, 0x75, 0x8E, 0x66, 0xCF, 0x11, 0xA6, 0xD9, 0x00, 0xAA, 0x00, 0x62, 0xCE, 0x6C]) {
            return probeASF(b)
        }
        if b.count >= 4 && matchBytes(b, 0, [0x00, 0x00, 0x01, 0xBA]) {
            return mpegPSResult(b, hint: "MPEG-PS")
        }
        if b.count >= 4 && containsBytes(b, [0x00, 0x00, 0x01, 0xB3]) {
            return mpegPSResult(b, hint: "MPEG 视频序列头")
        }
        if b.count >= 189 && b[0] == 0x47 && b[188] == 0x47 {
            return VGVideoProbeResult(container: .mpegTS, codec: "MPEG-TS", route: .transcodeRequired, nativePlayable: false,
                                      note: "MPEG-TS：iOS 原生不支持、core 无解码器；FFmpeg(LGPL) 不引入，需外部转 MP4(H.264)")
        }
        if b.count >= 12 && ascii(b, 0, "RIFF") && ascii(b, 8, "AVI ") {
            return VGVideoProbeResult(container: .avi, codec: "AVI", route: .transcodeRequired, nativePlayable: false,
                                      note: "AVI：iOS 原生不支持该容器、core 无解码器；FFmpeg(LGPL) 不引入，需外部转 MP4(H.264)")
        }
        if b.count >= 4 && matchBytes(b, 0, [0x1A, 0x45, 0xDF, 0xA3]) {
            return matroskaResult(b)
        }
        if b.count >= 4 && ascii(b, 0, "FLV") && b[3] == 0x01 {
            return VGVideoProbeResult(container: .flv, codec: "FLV", route: .transcodeRequired, nativePlayable: false,
                                      note: "FLV：iOS 原生不支持、core 无解码器；FFmpeg(LGPL) 不引入，需外部转 MP4(H.264)")
        }
        // 2) 扩展名兜底（签名不在探测窗内或文件为空时）
        switch ext {
        case "mp4", "m4v", "mov":
            return probeMP4(b)
        case "ogv":
            // 扩展名兜底：.ogv 在本项目语义即 Ogg Theora（签名未入探测窗时仍按 Theora 帧注入处理）
            return theoraResult()
        case "ogg":
            return probeOgg(b)
        case "omv":
            return VGVideoProbeResult(container: .omv, codec: "OMV Theora", route: .coreSoftwareFrames, nativePlayable: false,
                                      note: "Siglus OMV 1.1（mov/*.omv，Ogg Theora 变体）：iOS 原生不支持；由 core siglus_engine 的 OMV 解码（自带 Theora）输出 BGRA 帧")
        case "wmv", "asf", "wma":
            return probeASF(b)
        case "mpg", "mpeg", "mpe", "mpv":
            return mpegPSResult(b, hint: "MPEG-PS")
        case "avi":
            return VGVideoProbeResult(container: .avi, codec: "AVI", route: .transcodeRequired, nativePlayable: false,
                                      note: "AVI：iOS 原生不支持该容器、core 无解码器；FFmpeg(LGPL) 不引入，需外部转 MP4(H.264)")
        case "mkv", "webm":
            return matroskaResult(b)
        default:
            return VGVideoProbeResult(container: .unknown, codec: "未知", route: .transcodeRequired, nativePlayable: false,
                                      note: "未识别的视频格式：iOS 原生与 core 均无法保证解码；需外部转 MP4(H.264) 或 OGV(Theora)")
        }
    }

    /// 结合外置路由偏好给出最终路线（默认原生优先；关闭原生优先后 MP4 改走 core 软解帧注入）
    static func preferredRoute(for url: URL) -> (route: VGVideoRoute, probe: VGVideoProbeResult) {
        let r = probe(url: url)
        if r.route == .nativeAVPlayer && !VGVideoSettings.prefersNativePlayback {
            return (.coreSoftwareFrames, r)
        }
        return (r.route, r)
    }

    /// 中文支持矩阵（诊断页导出 / 日志用）
    static func supportMatrixText() -> String {
        var lines: [String] = []
        lines.append("iOS 视频/媒体支持评估（R8-IOS-13 原型 + R9 接入 + R10 评估，静态探测，未真机验证）")
        lines.append("硬解能力: H.264=" + (hardwareH264 ? "支持" : "未探测到") + " HEVC=" + (hardwareHEVC ? "支持" : "未探测到")
                     + " VP9(硬解)=" + (hardwareVP9 ? "有" : "未探测到") + " AV1(硬解)=" + (hardwareAV1 ? "有" : "未探测到"))
        lines.append("H.264/HEVC/MPEG-4 Part 2 + MP4/MOV/M4V: 原生 AVPlayer（VideoToolbox 硬解）可直出；关闭外置原生优先后改走 core edge264 软解帧注入")
        lines.append("Ogg Theora(.ogv / Siglus OMV): iOS 原生不支持；core 软解（ogv_video.cpp / OMV Theora）帧注入可播")
        lines.append("MPEG-1 PS(.mpg，R10/R11): core mpeg_video.cpp（pl_mpeg，MIT，跨平台）软解 -> GameController tick 经 VGSoftwareVideo 逐帧取帧 -> GameScreen.pushVideoFrame（可选 MP2 音轨喂 AudioOutput）；MPEG-2/TS pl_mpeg 不支持，仍外部转码 MP4(H.264)")
        lines.append("WMV3/WMV2/VC-1(ASF): iOS 原生不支持、core 仅 Windows MF（iOS 无）-> 外部转码 MP4(H.264)")
        lines.append("MKV/WebM(VP9/AV1，R11/R12): core webm_demux.cpp（EBML，自写，流式按需读）解复用 + WebMVideoPlayer（VideoToolbox VTDecompressionSession 硬解）-> CVPixelBuffer -> pushPixelBuffer；VP9 硬解=" + (hardwareVP9 ? "可用" : "未探测到") + " AV1 硬解=" + (hardwareAV1 ? "可用" : "未探测到") + "；A_OPUS 音轨（R12）: core libopus 解码 -> VGDecodeWebMAudioAtPath -> 按播放墙钟节拍喂 AudioOutput；不可用/其他编码仍外部转码；不引 FFmpeg")
        lines.append("AAC(.m4a/.aac，R11): VGDecodeAudioFileAtPath（core decode_audio_file_auto；Apple=ExtAudioFile）→ Swift 可直接取交错 PCM16；generic 引擎 BGM 回退同样支持 .wav/.mid/.m4a")
        lines.append("AVI/FLV/MPEG-TS: iOS 原生与 core 均无解码器 -> 外部转码 MP4(H.264)")
        lines.append("AAC-LC(.m4a/.aac，R10): 系统 AudioToolbox/AVFoundation 原生可解（systemAACDecode=" + (systemAACDecode ? "true" : "false") + "）；core decode_aac_file 在 Apple 走 ExtAudioFile、Windows 走 MF；WMA 仅 Windows MF，iOS 无")
        lines.append("R9 接入: VGVideoOutput 覆盖层挂到 GameMTKView.layer（attach/layout/detach 随控制器与视图布局）；GameController.playVideo/pushVideoFrame/stopVideo 对外；视频请求由 videoURLProvider 每 tick 轮询（CoreBridge 过场 URL 接口片段见 SUMMARY）")
        lines.append("许可(R10 评估): FFmpeg 本体 LGPL-2.1+（--enable-gpl 则 GPL-2.0），iOS 静态链接 LGPL 不满足可重链接义务；所需解码均有更宽松/系统替代（edge264 BSD / libtheora BSD / opus BSD / pl_mpeg MIT / 系统 VideoToolbox+AudioToolbox / libvpx BSD / dav1d BSD-2）-> 不引 FFmpeg、不引任何 GPL 代码；系统框架仅链接调用")
        lines.append(VGAnimeRuntimeSupport.summaryText)
        return lines.joined(separator: "\n")
    }

    // MARK: 内部探测实现

    /// MPEG 视频探测（R10）：MPEG-2 含序列扩展起始码 0x000001B5 → pl_mpeg 不支持（外部转码）；
    /// 否则按 MPEG-1 PS → core pl_mpeg 软解帧注入（路线 B）。
    private static func mpegPSResult(_ b: [UInt8], hint: String) -> VGVideoProbeResult {
        let isMpeg2 = containsBytes(b, [0x00, 0x00, 0x01, 0xB5])
        if isMpeg2 {
            return VGVideoProbeResult(container: .mpegPS, codec: "MPEG-2", route: .transcodeRequired, nativePlayable: false,
                                      note: "MPEG-2/TS Program Stream（" + hint + "）：pl_mpeg 仅支持 MPEG-1；Windows 可走 MF，iOS 需外部转 MP4(H.264)；不引 FFmpeg")
        }
        return VGVideoProbeResult(container: .mpegPS, codec: "MPEG-1", route: .coreSoftwareFrames, nativePlayable: false,
                                  note: "MPEG-1 Program Stream（" + hint + "）：iOS 原生不支持；core mpeg_video.cpp（pl_mpeg，MIT，跨平台）软解 -> pushFrame 帧注入（需桥接层喂帧）；不引 FFmpeg")
    }

    /// Matroska/WebM（R11）：VP9/AV1 且系统硬解可用 → core WebM 解复用 + VideoToolbox 硬解帧注入（路线 B）；
    /// 其余（硬解不可用 / H.264@MKV / VP8）仍外部转码（路线 C）。
    private static func matroskaResult(_ b: [UInt8]) -> VGVideoProbeResult {
        if containsASCII(b, "V_VP9") {
            if hardwareVP9 {
                return VGVideoProbeResult(container: .mkv, codec: "VP9 (WebM/MKV)", route: .coreSoftwareFrames, nativePlayable: false,
                                          note: "WebM/MKV(VP9)：AVPlayer 不解复用 WebM/MKV；R11/R12 走 core webm_demux 解复用（流式按需读）+ VideoToolbox VTDecompressionSession VP9 硬解 -> CVPixelBuffer 帧注入（pushPixelBuffer）；A_OPUS 音轨经 core libopus 解码后按播放墙钟喂 AudioOutput（R12）；不引 FFmpeg")
            }
            return VGVideoProbeResult(container: .mkv, codec: "VP9 (WebM/MKV)", route: .transcodeRequired, nativePlayable: false,
                                      note: "WebM/MKV(VP9)：AVPlayer 不解复用 WebM/MKV；本机未探测到 VideoToolbox VP9 硬解 -> 外部转 MP4(H.264)；不引 FFmpeg")
        }
        if containsASCII(b, "V_AV1") {
            if hardwareAV1 {
                return VGVideoProbeResult(container: .mkv, codec: "AV1 (WebM/MKV)", route: .coreSoftwareFrames, nativePlayable: false,
                                          note: "WebM/MKV(AV1)：AVPlayer 不解复用 WebM/MKV；R11/R12 走 core webm_demux 解复用（流式按需读）+ VideoToolbox VTDecompressionSession AV1 硬解 -> CVPixelBuffer 帧注入（pushPixelBuffer）；A_OPUS 音轨经 core libopus 解码后按播放墙钟喂 AudioOutput（R12）；不引 FFmpeg")
            }
            return VGVideoProbeResult(container: .mkv, codec: "AV1 (WebM/MKV)", route: .transcodeRequired, nativePlayable: false,
                                      note: "WebM/MKV(AV1)：AVPlayer 不解复用 WebM/MKV；本机未探测到 VideoToolbox AV1 硬解（仅新机型）-> 外部转 MP4(H.264)；不引 FFmpeg")
        }
        if containsASCII(b, "V_MPEG4/ISO/AVC") {
            return VGVideoProbeResult(container: .mkv, codec: "H.264 (MKV)", route: .transcodeRequired, nativePlayable: false,
                                      note: "MKV(H.264)：AVPlayer 不解复用 MKV；core 无 MKV 解复用 -> 外部重封装/转 MP4(H.264)")
        }
        if containsASCII(b, "V_VP8") {
            return VGVideoProbeResult(container: .mkv, codec: "VP8 (WebM/MKV)", route: .transcodeRequired, nativePlayable: false,
                                      note: "WebM/MKV(VP8)：VideoToolbox 无 VP8 解码器，core 无解码器 -> 外部转 MP4(H.264)")
        }
        return VGVideoProbeResult(container: .mkv, codec: "Matroska/WebM", route: .transcodeRequired, nativePlayable: false,
                                  note: "MKV/WebM：iOS 原生不支持该容器、core 无解码器；FFmpeg(LGPL) 不引入，需外部转 MP4(H.264)")
    }

    private static func probeMP4(_ b: [UInt8]) -> VGVideoProbeResult {
        // 编码 fourcc 位于 moov/stsd；moov 后置且超出 64KB 探测窗时按未知处理，交 AVPlayer 实际尝试
        if containsASCII(b, "avc1") || containsASCII(b, "avc3") {
            return VGVideoProbeResult(container: .mp4, codec: "H.264", route: .nativeAVPlayer, nativePlayable: true,
                                      note: hardwareH264 ? "H.264/MP4：iOS 原生硬解（AVPlayer，底层 VideoToolbox）可直出" : "H.264/MP4：原生可播（AVPlayer，未探测到硬解时系统走软解）")
        }
        if containsASCII(b, "hvc1") || containsASCII(b, "hev1") {
            return VGVideoProbeResult(container: .mp4, codec: "HEVC", route: .nativeAVPlayer, nativePlayable: true,
                                      note: "HEVC/MP4：iOS 原生硬解（AVPlayer，底层 VideoToolbox）可直出")
        }
        if containsASCII(b, "mp4v") {
            return VGVideoProbeResult(container: .mp4, codec: "MPEG-4 Part 2", route: .nativeAVPlayer, nativePlayable: true,
                                      note: "MPEG-4 Part 2/MP4：iOS 原生可播（AVPlayer）")
        }
        if containsASCII(b, "vp09") || containsASCII(b, "av01") {
            let isAv1 = containsASCII(b, "av01")
            let sysOk = isAv1 ? hardwareAV1 : hardwareVP9
            return VGVideoProbeResult(container: .mp4, codec: isAv1 ? "AV1 (MP4)" : "VP9 (MP4)", route: .transcodeRequired, nativePlayable: false,
                                      note: (isAv1 ? "AV1（MP4 内）" : "VP9（MP4 内）") + "：硬解探测=" + (sysOk ? "有" : "未探测到") + "，但 AVPlayer 对通用机型不保证可播（AV1 仅新机型/新系统；VP9 在 MP4 内未开放）-> 保守按需外部转 H.264 MP4")
        }
        return VGVideoProbeResult(container: .mp4, codec: "未知", route: .nativeAVPlayer, nativePlayable: true,
                                  note: "MP4 容器：编码未在探测窗内识别，交 AVPlayer 实际尝试；失败则外部转码或关外置原生优先走 core 软解")
    }

    private static func probeOgg(_ b: [UInt8]) -> VGVideoProbeResult {
        // Theora 识别头：0x80 't' 'h' 'e' 'o' 'r' 'a'
        let theora = containsBytes(b, [0x80, 0x74, 0x68, 0x65, 0x6F, 0x72, 0x61]) || containsASCII(b, "theora")
        if theora {
            return theoraResult()
        }
        return VGVideoProbeResult(container: .ogv, codec: "Ogg(非 Theora)", route: .transcodeRequired, nativePlayable: false,
                                  note: "Ogg 内非 Theora 视频：iOS 原生不支持、core 无对应解码器；需外部转码")
    }

    private static func theoraResult() -> VGVideoProbeResult {
        return VGVideoProbeResult(container: .ogv, codec: "Theora", route: .coreSoftwareFrames, nativePlayable: false,
                                  note: "Ogg Theora(.ogv)：iOS 原生不支持；走 core 软解（ogv_video.cpp / Siglus OMV）-> pushFrame 帧注入呈现")
    }

    private static func probeASF(_ b: [UInt8]) -> VGVideoProbeResult {
        var codec = "WMV/VC-1"
        if containsASCII(b, "WMV3") {
            codec = "WMV3 (WMV9)"
        } else if containsASCII(b, "WMV2") {
            codec = "WMV2 (WMV8)"
        } else if containsASCII(b, "WVC1") {
            codec = "VC-1 (WVC1)"
        } else if containsASCII(b, "MP43") || containsASCII(b, "MP4S") {
            codec = "MPEG-4 v3 (MSMPEG4)"
        }
        return VGVideoProbeResult(container: .asf, codec: codec, route: .transcodeRequired, nativePlayable: false,
                                  note: "ASF/WMV(" + codec + ")：iOS 原生不支持、core 无解码器；FFmpeg(LGPL) 不引入；需外部转 MP4(H.264) 后播放（转码产物存 App 缓存，不写游戏目录）")
    }

    private static func ascii(_ b: [UInt8], _ off: Int, _ s: String) -> Bool {
        return matchBytes(b, off, [UInt8](s.utf8))
    }

    private static func matchBytes(_ b: [UInt8], _ off: Int, _ pat: [UInt8]) -> Bool {
        guard off >= 0, off + pat.count <= b.count else { return false }
        var i = 0
        while i < pat.count {
            if b[off + i] != pat[i] { return false }
            i += 1
        }
        return true
    }

    private static func containsBytes(_ b: [UInt8], _ pat: [UInt8]) -> Bool {
        guard !pat.isEmpty, b.count >= pat.count else { return false }
        let last = b.count - pat.count
        var i = 0
        while i <= last {
            var hit = true
            var j = 0
            while j < pat.count {
                if b[i + j] != pat[j] {
                    hit = false
                    break
                }
                j += 1
            }
            if hit { return true }
            i += 1
        }
        return false
    }

    private static func containsASCII(_ b: [UInt8], _ s: String) -> Bool {
        return containsBytes(b, [UInt8](s.utf8))
    }
}

// MARK: - 视频输出（覆盖层呈现；主线程调用）

/// 引擎桥接用的视频输出接口（原型）：
///   attach(to:bounds:) → play(url:) / playNative(url:) / pushFrame(...) / pushPixelBuffer(...) → pause/resume/stop → detach()
/// 覆盖层挂在宿主 CALayer（GameMTKView.layer）最上层，按 bounds 全屏等比（resizeAspect）呈现。
final class VGVideoOutput: NSObject {
    enum Mode: String {
        case idle = "idle"
        case native = "native"
        case frames = "frames"
    }

    struct Stats {
        var framesSubmitted = 0
        var framesPresented = 0
        var framesDropped = 0
        var nativePlayCount = 0
        var lastError = ""
    }

    // MARK: 对外回调与状态（主线程）

    /// 非循环原生播放结束回调（主线程）
    var onEnded: (() -> Void)?
    /// 播放/呈现失败回调，参数为中文原因（主线程）
    var onError: ((String) -> Void)?
    private(set) var mode: Mode = .idle
    private(set) var stats = Stats()
    private(set) var isAttached = false
    var videoGravity: AVLayerVideoGravity = .resizeAspect

    // MARK: 内部状态

    private weak var hostLayer: CALayer?
    private var bounds: CGRect = .zero
    private var displayLayer: AVSampleBufferDisplayLayer?
    private var playerLayer: AVPlayerLayer?
    private var player: AVPlayer?
    private var endToken: NSObjectProtocol?
    private var failToken: NSObjectProtocol?
    private var statusObservation: NSKeyValueObservation?
    private var framesPaused = false
    private var pixelPool: CVPixelBufferPool?
    private var poolW = 0
    private var poolH = 0

    deinit {
        if let t = endToken { NotificationCenter.default.removeObserver(t) }
        if let t = failToken { NotificationCenter.default.removeObserver(t) }
    }

    // MARK: 挂载 / 布局 / 卸载

    /// 挂到宿主层（GameMTKView.layer）；可重复调用，bounds 变化时同步更新覆盖层尺寸
    @discardableResult
    func attach(to host: CALayer, bounds: CGRect) -> Bool {
        guard Thread.isMainThread else {
            VGLog.write("media: attach rejected off-main")
            return false
        }
        if isAttached && hostLayer === host {
            layout(bounds)
            return true
        }
        if isAttached { detach() }
        hostLayer = host
        host.masksToBounds = true
        stats = Stats()
        let layer = AVSampleBufferDisplayLayer()
        layer.videoGravity = videoGravity
        layer.backgroundColor = CGColor(gray: 0, alpha: 1)
        layer.frame = CGRect(origin: .zero, size: bounds.size)
        layer.isHidden = true
        host.addSublayer(layer)
        displayLayer = layer
        // 不设 controlTimebase：显示层默认按宿主时钟解释 PTS（与 enqueue 时取的 CMClockGetHostTimeClock 一致）
        self.bounds = bounds
        isAttached = true
        VGLog.write("media: attach size=" + sizeText(bounds.size))
        return true
    }

    /// 更新覆盖层尺寸（与宿主 bounds 保持一致；旋转 / 安全区变化时由桥接层调用）
    func layout(_ bounds: CGRect) {
        self.bounds = bounds
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        displayLayer?.frame = CGRect(origin: .zero, size: bounds.size)
        playerLayer?.frame = CGRect(origin: .zero, size: bounds.size)
        CATransaction.commit()
    }

    /// 停止播放并移除覆盖层；之后可再次 attach
    func detach() {
        if Thread.isMainThread { stop() }
        displayLayer?.removeFromSuperlayer()
        displayLayer = nil
        hostLayer = nil
        pixelPool = nil
        poolW = 0
        poolH = 0
        isAttached = false
        VGLog.write("media: detach")
    }

    // MARK: 路线选择（便利入口）

    /// 按探测结果 + 外置路由偏好自动选路。返回实际路线：
    ///   .nativeAVPlayer     已开始 AVPlayer 原生播放（含音轨，loop/muted 由调用方决定）
    ///   .coreSoftwareFrames 需桥接层用 core 软解（Mp4VideoFile / OgvVideoFile / OMV Theora）逐帧 pushFrame
    ///   .transcodeRequired  无法播放：已写日志并回调 onError（中文原因），不产生任何文件
    @discardableResult
    func play(url: URL, loop: Bool = false, muted: Bool = false) -> VGVideoRoute {
        let r = VGVideoSupport.probe(url: url)
        if r.route == .nativeAVPlayer && VGVideoSettings.prefersNativePlayback {
            if playNative(url: url, loop: loop, muted: muted) { return .nativeAVPlayer }
        }
        if r.route == .nativeAVPlayer || r.route == .coreSoftwareFrames {
            VGLog.write("media: route=frames codec=" + r.codec + " name=" + url.lastPathComponent)
            return .coreSoftwareFrames
        }
        reportError("该视频格式 iOS 无法直接播放：" + r.codec + "（" + r.container.rawValue + "）。" + r.note)
        return .transcodeRequired
    }

    // MARK: 路线 A：原生 AVPlayer（MP4/MOV/M4V + H.264/HEVC/MPEG-4 Part 2）

    @discardableResult
    func playNative(url: URL, loop: Bool = false, muted: Bool = false) -> Bool {
        guard Thread.isMainThread else {
            VGLog.write("media: playNative rejected off-main")
            return false
        }
        guard isAttached, let host = hostLayer else {
            VGLog.write("media: playNative rejected not-attached")
            return false
        }
        stop()
        let item = AVPlayerItem(url: url)
        // 循环播放：收到播放结束通知后 seek 回 0 再播（不依赖 AVPlayerLooper，避免模板项 duration 未就绪时抛异常）
        self.looping = loop
        let avPlayer = AVPlayer(playerItem: item)
        avPlayer.isMuted = muted
        avPlayer.actionAtItemEnd = .pause
        endToken = NotificationCenter.default.addObserver(forName: .AVPlayerItemDidPlayToEndTime, object: item, queue: .main) { [weak self] _ in
            self?.nativeItemDidEnd()
        }
        failToken = NotificationCenter.default.addObserver(forName: .AVPlayerItemFailedToPlayToEndTime, object: item, queue: .main) { [weak self] note in
            let err = note.userInfo?[AVPlayerItemFailedToPlayToEndTimeErrorKey] as? NSError
            self?.reportError("原生视频播放中断：" + (err?.localizedDescription ?? "未知错误"))
        }
        statusObservation = item.observe(\.status, options: [.new]) { [weak self] observed, _ in
            if observed.status == .failed {
                let reason = observed.error?.localizedDescription ?? "未知错误"
                DispatchQueue.main.async {
                    self?.reportError("原生视频加载失败：" + reason)
                }
            }
        }
        let layer = AVPlayerLayer(player: avPlayer)
        layer.videoGravity = videoGravity
        layer.backgroundColor = CGColor(gray: 0, alpha: 1)
        layer.frame = CGRect(origin: .zero, size: bounds.size)
        host.addSublayer(layer)   // 后加 -> 盖在帧注入层之上
        playerLayer = layer
        player = avPlayer
        mode = .native
        stats.nativePlayCount += 1
        avPlayer.play()
        VGLog.write("media: native.play name=" + url.lastPathComponent + " loop=" + (loop ? "1" : "0") + " muted=" + (muted ? "1" : "0") + " size=" + sizeText(bounds.size))
        return true
    }

    // MARK: 路线 B：core 软解帧注入 → AVSampleBufferDisplayLayer

    /// 帧注入：把 core 软解得到的 BGRA8 / RGBA8 紧凑帧（行跨度 bytesPerRow 字节）送入显示层。
    /// 返回 true = 已入队；false = 未挂载 / 暂停 / 背压丢帧 / 参数非法（均计入 stats.framesDropped）。
    @discardableResult
    func pushFrame(_ pixels: UnsafeRawPointer, width: Int, height: Int, bytesPerRow: Int, pixelFormat: VGVideoPixelFormat = .bgra8) -> Bool {
        guard Thread.isMainThread else { return false }
        guard isAttached, displayLayer != nil else { return false }
        guard width > 0, height > 0, bytesPerRow >= width * 4 else {
            stats.lastError = "pushFrame 参数非法"
            stats.framesDropped += 1
            return false
        }
        stats.framesSubmitted += 1
        if framesPaused { stats.framesDropped += 1; return false }
        if !canEnqueue() { stats.framesDropped += 1; return false }
        guard let pb = makePixelBuffer(width: width, height: height) else {
            stats.lastError = "CVPixelBuffer 分配失败"
            stats.framesDropped += 1
            return false
        }
        CVPixelBufferLockBaseAddress(pb, [])
        defer { CVPixelBufferUnlockBaseAddress(pb, []) }
        guard let dstBase = CVPixelBufferGetBaseAddress(pb) else {
            stats.framesDropped += 1
            return false
        }
        let dstStride = CVPixelBufferGetBytesPerRow(pb)
        let rowBytes = width * 4
        let dst = dstBase.assumingMemoryBound(to: UInt8.self)
        if pixelFormat == .bgra8 {
            // 核心解码器（mp4_video / ogv_video / OMV）输出 BGRA，直接按行拷贝（目标行可能有对齐 padding）
            var y = 0
            while y < height {
                memcpy(dst + y * dstStride, pixels + y * bytesPerRow, rowBytes)
                y += 1
            }
        } else {
            // RGBA -> BGRA：交换 R/B 通道，保留 A
            let src = pixels.assumingMemoryBound(to: UInt8.self)
            var y = 0
            while y < height {
                let srow = src + y * bytesPerRow
                let drow = dst + y * dstStride
                var x = 0
                while x + 3 < rowBytes {
                    drow[x] = srow[x + 2]
                    drow[x + 1] = srow[x + 1]
                    drow[x + 2] = srow[x]
                    drow[x + 3] = srow[x + 3]
                    x += 4
                }
                y += 1
            }
        }
        let ok = enqueue(pb)
        if ok { mode = .frames }
        return ok
    }

    /// 帧注入：直接呈现已解码的 CVPixelBuffer（VideoToolbox / AVAssetReaderOutput / AVPlayerItemVideoOutput 产物）
    @discardableResult
    func pushPixelBuffer(_ pixelBuffer: CVPixelBuffer) -> Bool {
        guard Thread.isMainThread else { return false }
        guard isAttached, displayLayer != nil else { return false }
        stats.framesSubmitted += 1
        if framesPaused { stats.framesDropped += 1; return false }
        if !canEnqueue() { stats.framesDropped += 1; return false }
        let ok = enqueue(pixelBuffer)
        if ok { mode = .frames }
        return ok
    }

    // MARK: 传输控制

    /// 暂停：原生路线暂停播放；帧注入路线丢弃新帧（保留最后一帧画面）
    func pause() {
        if mode == .native { player?.pause() }
        framesPaused = true
    }

    /// 恢复：原生路线继续播放；帧注入路线重新接受 pushFrame
    func resume() {
        framesPaused = false
        if mode == .native { player?.play() }
    }

    /// 停止并释放播放资源；帧层 / 播放层保留但隐藏，可再次 playNative / pushFrame
    func stop() {
        if let t = endToken {
            NotificationCenter.default.removeObserver(t)
            endToken = nil
        }
        if let t = failToken {
            NotificationCenter.default.removeObserver(t)
            failToken = nil
        }
        statusObservation?.invalidate()
        statusObservation = nil
        looping = false
        player?.pause()
        player = nil
        if let pl = playerLayer {
            pl.player = nil
            pl.removeFromSuperlayer()
        }
        playerLayer = nil
        displayLayer?.flush()
        displayLayer?.isHidden = true
        framesPaused = false
        mode = .idle
    }

    // MARK: 状态查询

    var isPlaying: Bool {
        if mode == .native { return player?.timeControlStatus == .playing }
        if mode == .frames { return !framesPaused }
        return false
    }

    /// 原生播放当前时间（秒）；帧注入路线始终为 0（由桥接层自行计时）
    var currentTime: Double {
        guard let p = player else { return 0 }
        let t = p.currentTime()
        return t.isNumeric ? CMTimeGetSeconds(t) : 0
    }

    /// 原生播放总时长（秒，未就绪时为 0）
    var duration: Double {
        guard let item = player?.currentItem else { return 0 }
        let d = item.duration
        return d.isNumeric ? CMTimeGetSeconds(d) : 0
    }

    // MARK: 内部实现

    private func sizeText(_ size: CGSize) -> String {
        return String(Int(size.width)) + "x" + String(Int(size.height))
    }

    private var looping = false

    /// 原生播放到达结尾：循环模式 seek 回 0 继续；否则停到首帧暂停并回调 onEnded
    private func nativeItemDidEnd() {
        guard mode == .native else { return }
        if looping {
            player?.seek(to: CMTime.zero)
            player?.play()
            VGLog.write("media: native.loop")
            return
        }
        VGLog.write("media: native.ended")
        mode = .idle
        if let cb = onEnded { cb() }
    }

    private func reportError(_ reason: String) {
        stats.lastError = reason
        VGLog.write("media: error " + reason)
        onError?(reason)
    }

    /// 显示层是否可继续入队；失败/需 flush 时先 flush 再报告背压
    private func canEnqueue() -> Bool {
        guard let layer = displayLayer else { return false }
        if layer.status == .failed || layer.requiresFlushToResumeDecoding {
            VGLog.write("media: display layer flush")
            layer.flush()
        }
        return layer.isReadyForMoreMediaData
    }

    /// 从池中取 BGRA8（IOSurface 支撑、Metal 兼容）像素缓冲；尺寸变化时重建池
    private func makePixelBuffer(width: Int, height: Int) -> CVPixelBuffer? {
        if pixelPool == nil || poolW != width || poolH != height {
            let attrs: [CFString: Any] = [
                kCVPixelBufferPixelFormatTypeKey: kCVPixelFormatType_32BGRA,
                kCVPixelBufferWidthKey: width,
                kCVPixelBufferHeightKey: height,
                kCVPixelBufferIOSurfacePropertiesKey: [CFString: Any](),
                kCVPixelBufferMetalCompatibilityKey: true,
            ]
            var newPool: CVPixelBufferPool?
            let createStatus = CVPixelBufferPoolCreate(kCFAllocatorDefault, nil, attrs as CFDictionary, &newPool)
            guard createStatus == kCVReturnSuccess, let created = newPool else {
                VGLog.write("media: pixel pool create failed status=" + String(createStatus))
                return nil
            }
            pixelPool = created
            poolW = width
            poolH = height
            VGLog.write("media: pixel pool " + String(width) + "x" + String(height))
        }
        guard let p = pixelPool else { return nil }
        var pb: CVPixelBuffer?
        let st = CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, p, &pb)
        guard st == kCVReturnSuccess else { return nil }
        return pb
    }

    /// CVPixelBuffer -> CMSampleBuffer -> 显示层（PTS 取宿主时钟当前时间 + DisplayImmediately：推入即显示）
    private func enqueue(_ pixelBuffer: CVPixelBuffer) -> Bool {
        guard let layer = displayLayer else { return false }
        var formatDesc: CMVideoFormatDescription?
        var st = CMVideoFormatDescriptionCreateForImageBuffer(allocator: kCFAllocatorDefault, imageBuffer: pixelBuffer, formatDescriptionOut: &formatDesc)
        guard st == noErr, let fmt = formatDesc else {
            stats.lastError = "CMVideoFormatDescription 创建失败 status=" + String(st)
            stats.framesDropped += 1
            return false
        }
        var timing = CMSampleTimingInfo(duration: CMTime.invalid,
                                        presentationTimeStamp: CMClockGetTime(CMClockGetHostTimeClock()),
                                        decodeTimeStamp: CMTime.invalid)
        var sampleBuffer: CMSampleBuffer?
        st = CMSampleBufferCreateReadyWithImageBuffer(allocator: kCFAllocatorDefault, imageBuffer: pixelBuffer, formatDescription: fmt, sampleTiming: &timing, sampleBufferOut: &sampleBuffer)
        guard st == noErr, let sb = sampleBuffer else {
            stats.lastError = "CMSampleBuffer 创建失败 status=" + String(st)
            stats.framesDropped += 1
            return false
        }
        if let attachments = CMSampleBufferGetSampleAttachmentsArray(sb, createIfNecessary: true), CFArrayGetCount(attachments) > 0 {
            if let raw = CFArrayGetValueAtIndex(attachments, 0) {
                let dict = unsafeBitCast(raw, to: CFMutableDictionary.self)
                CFDictionarySetValue(dict, Unmanaged.passUnretained(kCMSampleAttachmentKey_DisplayImmediately).toOpaque(), Unmanaged.passUnretained(kCFBooleanTrue).toOpaque())
            }
        }
        if layer.status == .failed || layer.requiresFlushToResumeDecoding {
            layer.flush()
        }
        guard layer.isReadyForMoreMediaData else {
            stats.framesDropped += 1
            return false
        }
        layer.enqueue(sb)
        layer.isHidden = false
        stats.framesPresented += 1
        return true
    }
}
