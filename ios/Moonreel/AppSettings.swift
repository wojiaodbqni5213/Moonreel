// Moonreel iOS — 外置辅助设置（全局默认值 / 辅助，仅作兜底；一切以游戏内设置为准）
// 约束：外置设置不能与游戏内设置冲突，一切以游戏为主、外置为辅。
//   - 音量只做总输出增益（0~100%，默认 100%，只能衰减/静音，不放大）
//   - 文字速度/自动推进只在用户显式开启「外置辅助」时生效（默认关闭，跟随游戏）
//   - 默认启动模式只是 GameLaunchMode.useCn 的默认值，可被单游戏菜单切换覆盖
//   - 画质/滤镜只做辅助显示选项（分辨率缩放 / 帧率上限 / 缩放滤镜与后处理），默认保持旧行为
//   - 文本编码与字体文件只经启动前 env（VGEMU_TEXT_ENCODING / VGEMU_FONT_FILE）作为最低优先级兜底；
//     单游戏设置 > 全局兜底 > 跟随游戏（自动检测）；vgemu_config.json 与游戏内显式设置始终优先
//   - 外置字体只复制到 App 文档目录 Documents/FontAssist/，绝不写入游戏目录
//   - 触屏手势不抢占游戏内点击/拖动/按键，仅在游戏未消费或不冲突时生效
import CoreGraphics
import Foundation
import SwiftUI

/// UserDefaults 键（SettingsView 用 @AppStorage 持久化，非 SwiftUI 代码通过 VGSettings 读取）
enum VGSettingsKey {
    static let volumePercent = "vgemu.setting.volumePercent"           // 0...100，默认 100
    static let muted = "vgemu.setting.muted"                           // 默认 false
    static let textAssistEnabled = "vgemu.setting.textAssist.enabled"  // 默认 false（跟随游戏）
    static let textSpeed = "vgemu.setting.textAssist.speed"            // 0 慢 / 1 中 / 2 快
    static let defaultUseCn = "vgemu.setting.defaultUseCn"             // 默认 true = 汉化优先
    static let renderQuality = "vgemu.setting.renderQuality"           // 0 高 / 1 标准 / 2 低（兼容旧版本）
    static let displayScaleMode = "vgemu.setting.displayScaleMode"     // 0 适应 / 1 整数倍 / 2 拉伸 / 3 自定义
    static let customScalePercent = "vgemu.setting.customScalePercent" // 50...200，默认 100
    static let superResolution = "vgemu.setting.superResolution"       // 超分辨率辅助，默认 false
    static let fontPreset = "vgemu.setting.fontPreset"                 // 0 跟随游戏 / 1 MS Gothic / 2 MS Mincho / 3 中文字体
    static let chineseFont = "vgemu.setting.chineseFont"               // 中文映射字体名称
    static let glyphSmoothing = "vgemu.setting.glyphSmoothing"         // 0 跟随游戏 / 1 开 / 2 关
    static let dragHoldsLeft = "vgemu.setting.dragHoldsLeft"           // 可选按住拖动，默认 false
    static let hapticFeedback = "vgemu.setting.hapticFeedback"         // 长按触觉反馈，默认 true
    static let lastPlayedRoot = "vgemu.library.lastPlayedRoot"
    static let lastPlayedAt = "vgemu.library.lastPlayedAt"
    static let favoritePrefix = "vgemu.library.favorite."
    // 每游戏外置辅助（默认跟随游戏；启动前 env / 字形回退兜底，不覆盖游戏内编码/字体设置）
    static let gameEncodingPrefix = "vgemu.game.textEncoding."
    static let gameFontPrefix = "vgemu.game.fontAssist."
    static let gameFontFilePrefix = "vgemu.game.fontFile."
    // 每游戏外观覆盖（长按菜单「编辑标题 / 隐藏封面」，仅影响游戏库显示，不改游戏目录）
    static let gameTitlePrefix = "vgemu.game.title."
    static let gameHideCoverPrefix = "vgemu.game.hideCover."
    // R8 全局兜底外置辅助（仅单游戏未显式设置时生效；SettingsView「文本编码与字体」绑定）
    static let defaultEncoding = "vgemu.setting.defaultEncoding"       // VGTextEncodingAssist 原始值，0=不干预
    static let defaultFontFile = "vgemu.setting.defaultFontFile"       // 全局外置字体绝对路径（FontAssist 目录）
    // R8 显示层滤镜/后处理（键名与取值由 ios-metal-dev 约定；MetalRenderer 直接读取 UserDefaults，此处仅登记）
    static let scaleFilter = "vgemu.setting.scaleFilter"               // 0 自动 / 1 最近邻 / 2 双线性 / 3 双三次 / 4 Lanczos3 / 5 锐利双线性 / 6 FSR1
    static let fsrSharpness = "vgemu.setting.fsrSharpness"             // 0...200（百分之一），默认 20
    static let sharpen = "vgemu.setting.sharpen"                       // 0...100（%），默认 0 关
    static let scanline = "vgemu.setting.scanline"                     // 0...100（%），默认 0 关
    static let vignette = "vgemu.setting.vignette"                     // 0...100（%），默认 0 关
    static let gamma = "vgemu.setting.gamma"                           // 0.5...2.5，默认 1.0 关
    static let dither = "vgemu.setting.dither"                         // 默认 false（4×4 Bayer 有序抖动）
    // R9 显示层扩展（ios-metal9-dev F-04 / VideoOutput；MetalRenderer / VGFilterSettings 直接读取，此处仅登记供 UI @AppStorage）
    static let deband = "vgemu.setting.deband"                         // 0...100（%），默认 0 关
    static let xbrzLevel = "vgemu.setting.xbrzLevel"                   // 2 或 4，默认 2
    static let animeStrength = "vgemu.setting.animeStrength"           // 0...100（%），默认 50
    static let videoNativePlayback = "vgemu.setting.videoNativePlayback" // 默认 true：MP4 优先 AVPlayer 原生硬解
    // R11-18 神经超分性能保护（MetalNeuralGuard 读取；此处仅登记供 UI @AppStorage）
    static let neuralDegradeMode = "vgemu.setting.neuralDegradeMode"   // 0 自动(60 帧预算) / 1 宽松(30 帧预算) / 2 关闭按帧时回落
}

/// 外置文字速度（仅用于外置自动推进辅助的点击节奏）
enum VGTextAssistSpeed: Int, CaseIterable, Identifiable {
    case slow = 0
    case medium = 1
    case fast = 2

    var id: Int { rawValue }

    var title: String {
        switch self {
        case .slow: return "慢"
        case .medium: return "中"
        case .fast: return "快"
        }
    }

    /// 两次辅助点击之间的间隔（秒）
    var interval: TimeInterval {
        switch self {
        case .slow: return 3.2
        case .medium: return 2.0
        case .fast: return 1.1
        }
    }
}

/// 外置渲染画质（只做辅助渲染选项，不改变游戏内画质选项语义）
enum VGRenderQuality: Int, CaseIterable, Identifiable {
    case high = 0
    case standard = 1
    case low = 2

    var id: Int { rawValue }

    var title: String {
        switch self {
        case .high: return "高"
        case .standard: return "标准"
        case .low: return "低"
        }
    }

    var detail: String {
        switch self {
        case .high: return "原始分辨率 · 最高 120 帧（高刷屏；核心仍按固定 16ms 步进）"
        case .standard: return "跟随游戏：原始分辨率 · 60 帧（默认）"
        case .low: return "分辨率缩放 65% · 30 帧（省电 / 降低发热）"
        }
    }

    /// MTKView drawable 的真实分辨率缩放（Metal 渲染到更小纹理后由系统放大到全屏）
    var renderScale: CGFloat {
        switch self {
        case .high, .standard: return 1.0
        case .low: return 0.65
        }
    }

    /// CADisplayLink 的 preferredFrameRateRange 上限（核心仍按固定 16ms 步进，仅限制画面刷新）
    var maxFramesPerSecond: Float {
        switch self {
        case .high: return 120
        case .standard: return 60
        case .low: return 30
        }
    }
}

/// 外置显示层缩放滤镜（R8 约定：键 vgemu.setting.scaleFilter，Int 0...11；由 MetalRenderer 直接读取）
/// R9 追加 7 xBRZ 风格像素平滑、8 Anime4K 风格边缘增强（均为自写 MSL 实现，未拷贝 GPL 代码）。
/// R10 追加 9 CuNNy 风格（自训练 3x8 CNN，非 LGPL 上游权重）、10 ArtCNN C4F16（MIT 真移植）、11 k7_modernAnime FHD x2（MIT 真移植）；
///     神经网络超分为 2x 多 pass CNN（MetalNeuralShaders.swift），需源帧 ≤ 1280×720 且放大倍率 > 1.2，否则回落双三次。
enum VGScaleFilter: Int, CaseIterable, Identifiable {
    case auto = 0
    case nearest = 1
    case bilinear = 2
    case bicubic = 3
    case lanczos3 = 4
    case sharpBilinear = 5
    case fsr1 = 6
    case xbrz = 7
    case anime4k = 8
    case cunny = 9
    case artcnn = 10
    case k7 = 11

    var id: Int { rawValue }

    /// R10：是否为神经网络超分（独立 MSL 库 + 多 pass 中间纹理）
    var isNeural: Bool {
        switch self {
        case .cunny, .artcnn, .k7: return true
        default: return false
        }
    }

    var title: String {
        switch self {
        case .auto: return "自动（跟随超分开关）"
        case .nearest: return "最近邻（像素锐利）"
        case .bilinear: return "双线性（柔和快速）"
        case .bicubic: return "双三次（Catmull-Rom，通用清晰）"
        case .lanczos3: return "Lanczos3（高锐度 CG）"
        case .sharpBilinear: return "锐利双线性（低开销锐化）"
        case .fsr1: return "FSR1 超分（EASU+RCAS）"
        case .xbrz: return "xBRZ 风格像素平滑"
        case .anime4k: return "Anime4K 风格边缘增强"
        case .cunny: return "CuNNy 风格（自训练 CNN 2x）"
        case .artcnn: return "ArtCNN C4F16（2x 亮度 CNN）"
        case .k7: return "k7_modernAnime（2x RGB CNN）"
        }
    }

    var detail: String {
        switch self {
        case .auto: return "超分开关打开时使用 FSR1（EASU+RCAS）；关闭时使用最近邻放大（与旧版本行为一致）。"
        case .nearest: return "不插值，像素边缘最硬；适合像素风或原始分辨率较小的老游戏。"
        case .bilinear: return "双线性插值，柔和且开销低；适合大多数文字冒险游戏。"
        case .bicubic: return "Catmull-Rom 双三次插值，通用清晰度较好，文字边缘较锐且不过冲。"
        case .lanczos3: return "Lanczos3 插值，锐度最高，适合高分辨率 CG；低分辨率文字可能出现轻微振铃。"
        case .sharpBilinear: return "双线性后轻度锐化，低开销，适合希望在 A 系列芯片上省电时使用。"
        case .fsr1: return "FSR1 风格超分（EASU 边缘自适应放大 + RCAS 锐化），细节与边缘更清晰；开销高于双线性。"
        case .xbrz: return "简化 xBRZ 风格：按对角边角混合做 2x（或 4x 两次迭代）像素平滑，减少像素画/低清立绘的锯齿；自写实现，不拷贝 GPL 的 xBRZ 源码。"
        case .anime4k: return "简化 Anime4K 风格：先按亮度梯度推采样放大，再用 RCAS 做边缘对比增强，适合动画风立绘与文字；非完整 CNN 版，自写实现。"
        case .cunny: return "CuNNy 风格 2x 残差 CNN（8 特征、4 层 3x3 卷积 + 像素重排）。上游 CuNNy 为 LGPL-3.0 未拷贝，权重为本项目自训练；计算量约为 ArtCNN 的 1/5，共 5 个 GPU pass。"
        case .artcnn: return "ArtCNN C4F16 真移植（MIT）：6 层卷积 + 长跳连 + Depth-To-Space，仅重建亮度（Rec.709），色度取双线性；适合动画立绘/线稿。8 个 GPU pass，首次选择时编译，720p 约 11.3 GMAC/帧，中低端机型可能掉帧。"
        case .k7: return "k7_modernAnime FHD x2 真移植（MIT）：8 层 16 通道卷积（PReLU）+ PixelShuffle 残差，直接处理 RGB；锐度最高。9 个 GPU pass，720p 约 14.9 GMAC/帧，最重，建议 A/M 系列芯片或画面少变的场景。"
        }
    }

    /// 当前选择下是否走 FSR1 路径（自动模式下由超分开关决定）
    func usesFSR1(superResolution: Bool) -> Bool {
        if self == .fsr1 { return true }
        return self == .auto && superResolution
    }
}

/// 供非 SwiftUI 代码读取的外置设置（全部为全局默认 / 辅助，不覆盖游戏内设置）
enum VGDisplayScaleMode: Int, CaseIterable, Identifiable {
    case fit = 0
    case integer = 1
    case stretch = 2
    case custom = 3

    var id: Int { rawValue }
    var title: String {
        switch self {
        case .fit: return "适应"
        case .integer: return "整数倍"
        case .stretch: return "拉伸"
        case .custom: return "自定义"
        }
    }
    var detail: String {
        switch self {
        case .fit: return "保持比例，完整显示画面"
        case .integer: return "按整数倍放大，减少像素抖动"
        case .stretch: return "铺满屏幕，可能改变画面比例"
        case .custom: return "使用下方自定义缩放比例"
        }
    }
}

enum VGFontPreset: Int, CaseIterable, Identifiable {
    case followGame = 0
    case msGothic = 1
    case msMincho = 2
    case chinese = 3

    var id: Int { rawValue }
    var title: String {
        switch self {
        case .followGame: return "跟随游戏"
        case .msGothic: return "MS Gothic"
        case .msMincho: return "MS Mincho"
        case .chinese: return "中文字体"
        }
    }
}

enum VGGlyphSmoothing: Int, CaseIterable, Identifiable {
    case followGame = 0
    case on = 1
    case off = 2

    var id: Int { rawValue }
    var title: String {
        switch self {
        case .followGame: return "跟随游戏"
        case .on: return "开"
        case .off: return "关"
        }
    }
}

/// 每游戏文本编码外置辅助（默认跟随游戏；启动前经 VGEMU_TEXT_ENCODING 作为最低优先级兜底）
/// 原始值与 AssistBridge.mm 的 VGEncodingRawNameForValue 一一对应，不可改动已有值。
enum VGTextEncodingAssist: Int, CaseIterable, Identifiable, Hashable {
    case followGame = 0
    case utf8 = 1
    case gbk = 2
    case cp932 = 3
    case big5 = 4
    case utf16le = 5
    case gb18030 = 6
    case utf16be = 7

    var id: Int { rawValue }

    var title: String {
        switch self {
        case .followGame: return "跟随游戏（自动检测）"
        case .utf8: return "UTF-8"
        case .gbk: return "GBK（简体中文）"
        case .cp932: return "CP932（日文 Shift_JIS）"
        case .big5: return "Big5（繁体中文）"
        case .utf16le: return "UTF-16LE"
        case .gb18030: return "GB18030（简体中文扩展）"
        case .utf16be: return "UTF-16BE"
        }
    }

    /// 状态行用的短名称
    var compactTitle: String {
        switch self {
        case .followGame: return "自动检测"
        case .utf8: return "UTF-8"
        case .gbk: return "GBK"
        case .cp932: return "CP932"
        case .big5: return "Big5"
        case .utf16le: return "UTF-16LE"
        case .gb18030: return "GB18030"
        case .utf16be: return "UTF-16BE"
        }
    }

    /// 写入 VGLog 的 ASCII 标识（便于真机日志复核）
    var logName: String {
        switch self {
        case .followGame: return "follow-game"
        case .utf8: return "utf-8"
        case .gbk: return "gbk"
        case .cp932: return "cp932"
        case .big5: return "big5"
        case .utf16le: return "utf-16le"
        case .gb18030: return "gb18030"
        case .utf16be: return "utf-16be"
        }
    }

    /// 启动前写入 VGEMU_TEXT_ENCODING 的规范编码名；跟随游戏返回 nil（unset，由核心严格自动检测）
    var envValue: String? {
        switch self {
        case .followGame: return nil
        case .utf8: return "UTF-8"
        case .gbk: return "GBK"
        case .cp932: return "CP932"
        case .big5: return "BIG5"
        case .utf16le: return "UTF-16LE"
        case .gb18030: return "GB18030"
        case .utf16be: return "UTF-16BE"
        }
    }

    var detail: String {
        if self == .followGame {
            return "不设置 VGEMU_TEXT_ENCODING：由引擎按游戏自身规则自动检测编码（严格检测，不输出替换符），外置辅助不干预。"
        }
        return "启动前经 VGEMU_TEXT_ENCODING 交给核心作为最低优先级兜底；核心在启动时严格按该编码解码，失败不回退并记录诊断；游戏内/配置显式编码（vgemu_config.json）始终优先。"
    }
}

/// 每游戏字体外置辅助（默认跟随游戏；作为 iOS 字形回退映射，游戏内显式字体仍优先）
enum VGFontAssist: Int, CaseIterable, Identifiable, Hashable {
    case followGame = 0
    case followGlobal = 1
    case msGothic = 2
    case msMincho = 3
    case chinese = 4

    var id: Int { rawValue }

    var title: String {
        switch self {
        case .followGame: return "跟随游戏（默认）"
        case .followGlobal: return "跟随全局字体方案"
        case .msGothic: return "MS Gothic（日文）"
        case .msMincho: return "MS Mincho（日文明朝）"
        case .chinese: return "中文字体映射"
        }
    }

    var logName: String {
        switch self {
        case .followGame: return "follow-game"
        case .followGlobal: return "follow-global"
        case .msGothic: return "ms-gothic"
        case .msMincho: return "ms-mincho"
        case .chinese: return "chinese"
        }
    }

    var detail: String {
        switch self {
        case .followGame:
            return "不设置单游戏覆盖：使用游戏自身指定或默认字体；全局字体方案若已启用则作为外置回退。"
        case .followGlobal:
            return "跟随「设置 → 字体 → 字体方案」的全局外置回退；游戏内显式字体仍优先。"
        case .msGothic:
            return "作为 iOS 字形回退映射为日文黑体；游戏内显式字体仍优先，不修改游戏文件。"
        case .msMincho:
            return "作为 iOS 字形回退映射为日文明朝；游戏内显式字体仍优先，不修改游戏文件。"
        case .chinese:
            return "作为 iOS 字形回退映射为中文字体；游戏内显式字体仍优先，不修改游戏文件。"
        }
    }
}

/// 启动前外置辅助应用结果（供日志与诊断）
struct VGAssistApplyInfo {
    let encoding: VGTextEncodingAssist
    let font: VGFontAssist
    let encodingEnv: String?
    let fontFilePath: String?
    let envSetCount: Int
    let encodingSource: String   // "game" | "global" | "follow"
    let fontFileSource: String   // "game" | "global" | "none"
}

struct VGFontImportOutcome {
    let path: String?
    let error: String?
}

/// Documents/FontAssist/ 中的一个字体副本（设置页列出/清理用）
struct VGFontStoredFile: Identifiable, Hashable {
    let path: String
    let name: String
    let byteCount: Int
    let isValid: Bool

    var id: String { path }
    var sizeText: String { VGFontFileStore.bytesText(byteCount) }
}

/// 外置字体文件存储：复制到 App 文档目录 FontAssist/，不写入游戏目录；供 VGEMU_FONT_FILE 兜底使用
enum VGFontFileStore {
    static let maxBytes = 32 * 1024 * 1024
    static let maxNameLength = 80
    /// 全局兜底字体文件在 FontAssist/ 中的哈希键（与游戏 root 区分）
    static let globalRootKey = "vgemu.global.font"
    private static let supportedExtensions: Set<String> = ["ttf", "otf", "ttc", "otc", "true", "typ1"]

    static var fontDirectory: URL {
        let docs = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
        return docs.appendingPathComponent("FontAssist", isDirectory: true)
    }

    private static func fnv1a(_ text: String) -> String {
        var value: UInt64 = 0xcbf29ce484222325
        for byte in text.utf8 {
            value ^= UInt64(byte)
            value = value &* 0x100000001b3
        }
        return String(value, radix: 16)
    }

    static func bytesText(_ bytes: Int) -> String {
        if bytes < 1024 { return String(bytes) + " 字节" }
        let kb = Double(bytes) / 1024.0
        if kb < 1024.0 { return String(format: "%.1f", kb) + " KB（" + String(bytes) + " 字节）" }
        return String(format: "%.2f", kb / 1024.0) + " MB（" + String(bytes) + " 字节）"
    }

    /// 校验字体文件：普通文件、1 B..32 MiB、TTF/OTF/TTC/true/typ1 魔数（与 core game_config 一致）
    static func isValidFontFile(path: String) -> Bool {
        return isValidFontFile(url: URL(fileURLWithPath: path))
    }

    static func isValidFontFile(url: URL) -> Bool {
        let fm = FileManager.default
        var isDirectory: ObjCBool = false
        guard fm.fileExists(atPath: url.path, isDirectory: &isDirectory), !isDirectory.boolValue else { return false }
        guard let attrs = try? fm.attributesOfItem(atPath: url.path),
              let size = (attrs[.size] as? NSNumber)?.intValue,
              size >= 1, size <= maxBytes else { return false }
        guard let handle = try? FileHandle(forReadingFrom: url) else { return false }
        defer { try? handle.close() }
        let head = handle.readData(ofLength: 4)
        guard head.count == 4 else { return false }
        let bytes = [UInt8](head)
        if bytes == [0x00, 0x01, 0x00, 0x00] { return true } // TTF
        if bytes == [0x4F, 0x54, 0x54, 0x4F] { return true } // OTTO
        if bytes == [0x74, 0x74, 0x63, 0x66] { return true } // ttcf
        if bytes == [0x74, 0x72, 0x75, 0x65] { return true } // true
        if bytes == [0x74, 0x79, 0x70, 0x31] { return true } // typ1
        return false
    }

    /// 去掉 "哈希-" 前缀后的显示名（如 SourceHanSansCN.otf）；未设置返回 "none"
    static func displayName(forPath path: String?) -> String {
        guard let path, !path.isEmpty else { return "none" }
        let last = URL(fileURLWithPath: path).lastPathComponent
        if let dash = last.firstIndex(of: "-") {
            let stripped = String(last[last.index(after: dash)...])
            if !stripped.isEmpty { return stripped }
        }
        return last
    }

    /// 仅允许删除 App 自己 FontAssist 目录中的文件（防止误删游戏目录或其它文档）
    static func removeFile(at path: String?) {
        guard let path, !path.isEmpty else { return }
        let fm = FileManager.default
        let dirPath = fontDirectory.standardizedFileURL.path
        let prefix = dirPath.hasSuffix("/") ? dirPath : dirPath + "/"
        let target = URL(fileURLWithPath: path).standardizedFileURL
        guard target.path.hasPrefix(prefix) else { return }
        try? fm.removeItem(at: target)
    }

    /// 列出 FontAssist/ 中已保存的字体副本（按显示名排序）
    static func storedFiles() -> [VGFontStoredFile] {
        let fm = FileManager.default
        let dir = fontDirectory
        guard let names = try? fm.contentsOfDirectory(atPath: dir.path) else { return [] }
        var result: [VGFontStoredFile] = []
        for name in names {
            if name.hasPrefix(".") { continue }
            let url = dir.appendingPathComponent(name)
            var isDirectory: ObjCBool = false
            guard fm.fileExists(atPath: url.path, isDirectory: &isDirectory), !isDirectory.boolValue else { continue }
            let size = ((try? fm.attributesOfItem(atPath: url.path))?[.size] as? NSNumber)?.intValue ?? 0
            result.append(VGFontStoredFile(path: url.path,
                                           name: displayName(forPath: url.path),
                                           byteCount: size,
                                           isValid: isValidFontFile(url: url)))
        }
        result.sort { $0.name.localizedStandardCompare($1.name) == .orderedAscending }
        return result
    }

    /// 选择并复制字体文件到 App 文档目录（不写游戏根目录）。
    /// root 为空时使用 globalRootKey（全局兜底字体文件）；同名副本覆盖旧文件。
    static func importFont(from source: URL, forRoot root: String) -> VGFontImportOutcome {
        let scoped = source.startAccessingSecurityScopedResource()
        defer { if scoped { source.stopAccessingSecurityScopedResource() } }
        guard isValidFontFile(url: source) else {
            return VGFontImportOutcome(path: nil, error: "不是受支持的字体文件（需 TTF / OTF / TTC，1 字节至 32 MB）")
        }
        let fm = FileManager.default
        let dir = fontDirectory
        do {
            try fm.createDirectory(at: dir, withIntermediateDirectories: true)
        } catch {
            return VGFontImportOutcome(path: nil, error: "无法创建字体目录：" + ChineseError.map(error))
        }
        let key = root.isEmpty ? globalRootKey : root
        let rawName = source.lastPathComponent
        let pieces = rawName.components(separatedBy: CharacterSet.alphanumerics.inverted).filter { !$0.isEmpty }
        let joined = pieces.isEmpty ? "font" : pieces.joined(separator: "_")
        let safeName = String(joined.prefix(maxNameLength))
        let rawExt = source.pathExtension.lowercased()
        let ext = supportedExtensions.contains(rawExt) ? "." + rawExt : ""
        let dest = dir.appendingPathComponent(fnv1a(key) + "-" + safeName + ext)
        if source.standardizedFileURL.path == dest.standardizedFileURL.path {
            return isValidFontFile(path: dest.path)
                ? VGFontImportOutcome(path: dest.path, error: nil)
                : VGFontImportOutcome(path: nil, error: "复制后的字体文件校验失败")
        }
        do {
            if fm.fileExists(atPath: dest.path) { try fm.removeItem(at: dest) }
            do {
                try fm.copyItem(at: source, to: dest)
            } catch {
                // 某些 iCloud/第三方文件提供方只支持读取数据：回退为受限读取后写入（仍受 32 MB 上限约束）
                let data = try Data(contentsOf: source, options: .mappedIfSafe)
                guard data.count >= 1, data.count <= maxBytes else {
                    if fm.fileExists(atPath: dest.path) { try? fm.removeItem(at: dest) }
                    return VGFontImportOutcome(path: nil, error: "字体文件大小超出范围（需 1 字节至 32 MB）")
                }
                try data.write(to: dest, options: .atomic)
            }
        } catch {
            if fm.fileExists(atPath: dest.path) { try? fm.removeItem(at: dest) }
            return VGFontImportOutcome(path: nil, error: "复制字体文件失败：" + ChineseError.map(error))
        }
        guard isValidFontFile(path: dest.path) else {
            try? fm.removeItem(at: dest)
            return VGFontImportOutcome(path: nil, error: "复制后的字体文件校验失败")
        }
        return VGFontImportOutcome(path: dest.path, error: nil)
    }
}

/// 每游戏 / 全局外置辅助的持久化（UserDefaults）、启动前环境变量通道与日志记录
enum VGPerGameAssist {
    private static var defaults: UserDefaults { UserDefaults.standard }

    // MARK: - 每游戏原始值

    static func encoding(for root: String) -> VGTextEncodingAssist {
        guard !root.isEmpty else { return .followGame }
        let key = VGSettingsKey.gameEncodingPrefix + root
        guard defaults.object(forKey: key) != nil else { return .followGame }
        return VGTextEncodingAssist(rawValue: defaults.integer(forKey: key)) ?? .followGame
    }

    static func setEncoding(_ value: VGTextEncodingAssist, for root: String) {
        guard !root.isEmpty else {
            VGLog.write("game.assist.set scope=game ignored=empty-root field=encoding value=\(value.logName)")
            return
        }
        let key = VGSettingsKey.gameEncodingPrefix + root
        let old = encoding(for: root)
        if value == .followGame {
            defaults.removeObject(forKey: key)
        } else {
            defaults.set(value.rawValue, forKey: key)
        }
        VGLog.write("game.assist.set scope=game root=\(root) field=encoding value=\(value.logName) previous=\(old.logName) mode=assist-only game-first")
    }

    static func font(for root: String) -> VGFontAssist {
        guard !root.isEmpty else { return .followGame }
        let key = VGSettingsKey.gameFontPrefix + root
        guard defaults.object(forKey: key) != nil else { return .followGame }
        return VGFontAssist(rawValue: defaults.integer(forKey: key)) ?? .followGame
    }

    static func setFont(_ value: VGFontAssist, for root: String) {
        guard !root.isEmpty else {
            VGLog.write("game.assist.set scope=game ignored=empty-root field=font value=\(value.logName)")
            return
        }
        let key = VGSettingsKey.gameFontPrefix + root
        let old = font(for: root)
        if value == .followGame {
            defaults.removeObject(forKey: key)
        } else {
            defaults.set(value.rawValue, forKey: key)
        }
        VGLog.write("game.assist.set scope=game root=\(root) field=font value=\(value.logName) previous=\(old.logName) mode=assist-only game-first")
    }

    static func fontFilePath(for root: String) -> String? {
        guard !root.isEmpty else { return nil }
        let key = VGSettingsKey.gameFontFilePrefix + root
        guard let value = defaults.string(forKey: key), !value.isEmpty else { return nil }
        return value
    }

    /// 仅返回仍然通过校验的字体文件路径（缺失/损坏时当作未设置，不阻塞启动）
    static func validFontFilePath(for root: String) -> String? {
        guard let path = fontFilePath(for: root) else { return nil }
        return VGFontFileStore.isValidFontFile(path: path) ? path : nil
    }

    static func setFontFilePath(_ path: String?, for root: String) {
        guard !root.isEmpty else {
            VGLog.write("game.assist.set scope=game ignored=empty-root field=fontFile")
            return
        }
        let key = VGSettingsKey.gameFontFilePrefix + root
        let old = defaults.string(forKey: key)
        let oldName = VGFontFileStore.displayName(forPath: old)
        if let path, !path.isEmpty {
            defaults.set(path, forKey: key)
            if old != path { VGFontFileStore.removeFile(at: old) }
            let newName = VGFontFileStore.displayName(forPath: path)
            VGLog.write("game.assist.set scope=game root=\(root) field=fontFile value=\(newName) previous=\(oldName) mode=assist-only game-first")
        } else {
            defaults.removeObject(forKey: key)
            VGFontFileStore.removeFile(at: old)
            VGLog.write("game.assist.set scope=game root=\(root) field=fontFile value=none previous=\(oldName) mode=assist-only game-first")
        }
    }

    static func fontFileDisplayName(for root: String) -> String {
        return VGFontFileStore.displayName(forPath: validFontFilePath(for: root))
    }

    // MARK: - 每游戏外观覆盖（编辑标题 / 隐藏封面）

    static func customTitle(for root: String) -> String? {
        guard !root.isEmpty else { return nil }
        guard let raw = defaults.string(forKey: VGSettingsKey.gameTitlePrefix + root) else { return nil }
        let t = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        return t.isEmpty ? nil : t
    }

    static func setCustomTitle(_ title: String?, for root: String) {
        guard !root.isEmpty else { return }
        let key = VGSettingsKey.gameTitlePrefix + root
        let old = customTitle(for: root) ?? ""
        let trimmed = (title ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
        if trimmed.isEmpty {
            defaults.removeObject(forKey: key)
            VGLog.write("game.title.set root=\(root) value=default previous=\(old)")
        } else {
            let v = String(trimmed.prefix(80))
            defaults.set(v, forKey: key)
            VGLog.write("game.title.set root=\(root) value=\(v) previous=\(old)")
        }
    }

    static func isCoverHidden(for root: String) -> Bool {
        guard !root.isEmpty else { return false }
        return defaults.bool(forKey: VGSettingsKey.gameHideCoverPrefix + root)
    }

    static func setCoverHidden(_ hidden: Bool, for root: String) {
        guard !root.isEmpty else { return }
        let key = VGSettingsKey.gameHideCoverPrefix + root
        if hidden { defaults.set(true, forKey: key) } else { defaults.removeObject(forKey: key) }
        VGLog.write("game.cover.set root=\(root) hidden=\(hidden)")
    }

    // MARK: - 全局兜底（设置页「外置编码与字体」；仅单游戏未显式设置时生效）

    static func defaultEncoding() -> VGTextEncodingAssist {
        guard defaults.object(forKey: VGSettingsKey.defaultEncoding) != nil else { return .followGame }
        return VGTextEncodingAssist(rawValue: defaults.integer(forKey: VGSettingsKey.defaultEncoding)) ?? .followGame
    }

    static func setDefaultEncoding(_ value: VGTextEncodingAssist) {
        let old = defaultEncoding()
        if value == .followGame {
            defaults.removeObject(forKey: VGSettingsKey.defaultEncoding)
        } else {
            defaults.set(value.rawValue, forKey: VGSettingsKey.defaultEncoding)
        }
        VGLog.write("game.assist.set scope=global field=encoding value=\(value.logName) previous=\(old.logName) mode=assist-only game-first")
    }

    static func defaultFontFilePath() -> String? {
        guard let value = defaults.string(forKey: VGSettingsKey.defaultFontFile), !value.isEmpty else { return nil }
        return value
    }

    /// 仅返回仍然通过校验的全局字体文件路径（缺失/损坏时当作未设置）
    static func validDefaultFontFilePath() -> String? {
        guard let path = defaultFontFilePath() else { return nil }
        return VGFontFileStore.isValidFontFile(path: path) ? path : nil
    }

    /// 设置/清除全局外置字体文件（应已位于 Documents/FontAssist/；旧副本自动清理）
    static func setDefaultFontFilePath(_ path: String?) {
        let old = defaults.string(forKey: VGSettingsKey.defaultFontFile)
        let oldName = VGFontFileStore.displayName(forPath: old)
        if let path, !path.isEmpty {
            defaults.set(path, forKey: VGSettingsKey.defaultFontFile)
            if old != path { VGFontFileStore.removeFile(at: old) }
            let newName = VGFontFileStore.displayName(forPath: path)
            VGLog.write("game.assist.set scope=global field=fontFile value=\(newName) previous=\(oldName) mode=assist-only game-first")
        } else {
            defaults.removeObject(forKey: VGSettingsKey.defaultFontFile)
            VGFontFileStore.removeFile(at: old)
            VGLog.write("game.assist.set scope=global field=fontFile value=none previous=\(oldName) mode=assist-only game-first")
        }
    }

    static func defaultFontFileDisplayName() -> String {
        return VGFontFileStore.displayName(forPath: validDefaultFontFilePath())
    }

    // MARK: - 生效值（单游戏显式 > 全局兜底 > 跟随游戏）

    /// 解析某游戏当前生效的外置辅助：编码（单游戏/全局/跟随）与字体文件（单游戏/全局/无）。
    /// 游戏内优先：这里的结果只用于启动前 env / iOS 字形回退；vgemu_config.json 与游戏显式设置不被覆盖。
    static func effective(for root: String) -> VGAssistApplyInfo {
        let gameEnc = encoding(for: root)
        let globalEnc = defaultEncoding()
        let enc: VGTextEncodingAssist
        let encSource: String
        if gameEnc != .followGame {
            enc = gameEnc
            encSource = "game"
        } else if globalEnc != .followGame {
            enc = globalEnc
            encSource = "global"
        } else {
            enc = .followGame
            encSource = "follow"
        }
        var file: String?
        var fileSource = "none"
        if let perGame = validFontFilePath(for: root) {
            file = perGame
            fileSource = "game"
        } else if let global = validDefaultFontFilePath() {
            file = global
            fileSource = "global"
        }
        return VGAssistApplyInfo(encoding: enc,
                                 font: font(for: root),
                                 encodingEnv: enc.envValue,
                                 fontFilePath: file,
                                 envSetCount: 0,
                                 encodingSource: encSource,
                                 fontFileSource: fileSource)
    }

    /// 某游戏生效的外置编码规范名（如 "GBK"）；nil 表示跟随游戏（自动检测）。供桥接/诊断读取。
    static func effectiveEncodingName(for root: String) -> String? {
        return effective(for: root).encodingEnv
    }

    /// 某游戏生效的外置字体文件绝对路径（已校验）；nil 表示未设置。供桥接/字体层读取。
    static func effectiveFontFilePath(for root: String) -> String? {
        return effective(for: root).fontFilePath
    }

    /// 中文生效状态行（设置页/详情/诊断用）：外置辅助，启动前生效，游戏内优先。
    static func statusLine(for root: String) -> String {
        let info = effective(for: root)
        let encText: String
        switch info.encodingSource {
        case "game": encText = "编码 " + info.encoding.compactTitle + "（单游戏设置）"
        case "global": encText = "编码 " + info.encoding.compactTitle + "（全局兜底）"
        default: encText = "编码跟随游戏（自动检测）"
        }
        let fontText: String
        switch info.font {
        case .msGothic: fontText = "字形回退 MS Gothic（单游戏）"
        case .msMincho: fontText = "字形回退 MS Mincho（单游戏）"
        case .chinese: fontText = "字形回退中文字体映射（单游戏）"
        default: fontText = "字形回退 " + VGSettings.fontPreset.title + "（全局）"
        }
        let fileText: String
        if let path = info.fontFilePath {
            let sourceText = info.fontFileSource == "global" ? "全局兜底" : "单游戏设置"
            fileText = "字体文件 " + VGFontFileStore.displayName(forPath: path) + "（" + sourceText + "）"
        } else {
            fileText = "未选择字体文件"
        }
        return encText + "；" + fontText + "；" + fileText + "。"
    }

    /// 诊断导出用的单行英文键值报告（来源 + 规则）
    static func assistReport(for root: String) -> String {
        let info = effective(for: root)
        let fileText = VGFontFileStore.displayName(forPath: info.fontFilePath)
        return "encoding=" + info.encoding.logName + " (" + info.encodingSource + ")"
            + " font=" + info.font.logName
            + " fontFile=" + fileText + " (" + info.fontFileSource + ")"
            + " rule=env-lowest-priority game-first"
    }

    /// 供 game.launch / 诊断日志使用的单行摘要
    static func summary(for root: String) -> String {
        let enc = encoding(for: root)
        let fnt = font(for: root)
        let file = fontFileDisplayName(for: root)
        return "assistEncoding=" + enc.logName + " assistFont=" + fnt.logName + " assistFontFile=" + file
    }

    // MARK: - 启动前 env 通道

    /// 启动前设置/清理 R6-01 环境变量通道（VGEMU_TEXT_ENCODING / VGEMU_FONT_FILE）并记录 game.assist.apply。
    /// 生效顺序：单游戏显式 > 全局兜底 > 跟随游戏（一律 unset，由核心严格自动检测）。
    /// 返回实际写入结果供日志与诊断；不覆盖游戏内 / vgemu_config.json 显式设置。
    static func prepareEnvironment(for root: String) -> VGAssistApplyInfo {
        let info = effective(for: root)
        let enc = info.encoding
        let fnt = info.font
        let encEnv = info.encodingEnv
        let rawFontFile = fontFilePath(for: root)
        if let rawFontFile, !rawFontFile.isEmpty, !VGFontFileStore.isValidFontFile(path: rawFontFile) {
            VGLog.write("game.assist.apply root=\(root) fontFile=invalid ignored=yes")
        }
        let rawGlobalFontFile = defaultFontFilePath()
        if info.fontFileSource != "global", let rawGlobalFontFile, !rawGlobalFontFile.isEmpty,
           !VGFontFileStore.isValidFontFile(path: rawGlobalFontFile), info.fontFilePath == nil {
            VGLog.write("game.assist.apply root=\(root) defaultFontFile=invalid ignored=yes")
        }
        let validFontFile = info.fontFilePath
        let count = VGApplyGameAssistEnvironment(encEnv, validFontFile)
        let envSetCount = Int(count)
        let encEnvText = encEnv ?? "none"
        let encLog = enc.logName
        let fontLog = fnt.logName
        let fileText = VGFontFileStore.displayName(forPath: validFontFile)
        VGLog.write("game.assist.apply root=\(root) encoding=\(encLog) encodingEnv=\(encEnvText) encodingSource=\(info.encodingSource) font=\(fontLog) fontFile=\(fileText) fontFileSource=\(info.fontFileSource) envSet=\(envSetCount) mode=assist-only game-first")
        return VGAssistApplyInfo(encoding: enc,
                                 font: fnt,
                                 encodingEnv: encEnv,
                                 fontFilePath: validFontFile,
                                 envSetCount: envSetCount,
                                 encodingSource: info.encodingSource,
                                 fontFileSource: info.fontFileSource)
    }

    /// 清理启动前设置的两个 env，避免影响下一个游戏或其他逻辑
    static func clearEnvironment(for root: String) {
        _ = VGApplyGameAssistEnvironment(nil, nil)
        VGLog.write("game.assist.clear root=\(root) scope=env")
    }

    // MARK: - 清理

    /// 删除某游戏的全部外置偏好（含其字体副本）；不改动全局兜底与其它游戏
    static func clear(root: String) {
        guard !root.isEmpty else { return }
        if let old = defaults.string(forKey: VGSettingsKey.gameFontFilePrefix + root) {
            VGFontFileStore.removeFile(at: old)
        }
        defaults.removeObject(forKey: VGSettingsKey.gameEncodingPrefix + root)
        defaults.removeObject(forKey: VGSettingsKey.gameFontPrefix + root)
        defaults.removeObject(forKey: VGSettingsKey.gameFontFilePrefix + root)
        defaults.removeObject(forKey: VGSettingsKey.gameTitlePrefix + root)
        defaults.removeObject(forKey: VGSettingsKey.gameHideCoverPrefix + root)
        VGLog.write("game.assist.clear root=\(root) scope=game")
    }

    /// 当前仍被引用的字体副本路径集合（每游戏 + 全局兜底）
    static func referencedFontPaths() -> Set<String> {
        var paths = Set<String>()
        let dict = defaults.dictionaryRepresentation()
        for (key, value) in dict {
            if key.hasPrefix(VGSettingsKey.gameFontFilePrefix), let path = value as? String, !path.isEmpty {
                paths.insert(URL(fileURLWithPath: path).standardizedFileURL.path)
            }
        }
        if let global = defaultFontFilePath() {
            paths.insert(URL(fileURLWithPath: global).standardizedFileURL.path)
        }
        return paths
    }

    /// 清理 FontAssist/ 中未被任何设置引用的字体副本（例如旧版本残留）；返回删除个数
    @discardableResult
    static func cleanupUnreferencedFontFiles() -> Int {
        let keep = referencedFontPaths()
        var removed = 0
        for file in VGFontFileStore.storedFiles() {
            let normalized = URL(fileURLWithPath: file.path).standardizedFileURL.path
            if !keep.contains(normalized) {
                VGFontFileStore.removeFile(at: file.path)
                removed += 1
            }
        }
        VGLog.write("game.assist.cleanup scope=fontstore removed=\(removed)")
        return removed
    }

    /// 诊断导出：全局兜底 + 已保存的每游戏外置偏好 + 字体副本占用（启动前辅助，游戏内优先）
    static func overrideSummaryLines() -> [String] {
        var lines: [String] = []
        let gEnc = defaultEncoding()
        let gEncText = gEnc == .followGame ? "跟随游戏（不干预）" : gEnc.title
        let gFile = validDefaultFontFilePath()
        var gFileText = "未设置"
        if let gFile {
            gFileText = VGFontFileStore.displayName(forPath: gFile)
        } else if defaultFontFilePath() != nil {
            gFileText = "原文件缺失或无效（已忽略）"
        }
        lines.append("全局兜底：默认外置编码 " + gEncText + "；默认外置字体文件 " + gFileText + "（仅单游戏未设置时生效，游戏内优先）")
        lines.append("全局字体方案：" + VGSettings.fontPreset.title + "；字形平滑：" + VGSettings.glyphSmoothing.title + "；中文字体映射：" + VGSettings.chineseFont)

        let dict = defaults.dictionaryRepresentation()
        var roots = Set<String>()
        for key in dict.keys {
            if key.hasPrefix(VGSettingsKey.gameEncodingPrefix) {
                roots.insert(String(key.dropFirst(VGSettingsKey.gameEncodingPrefix.count)))
            } else if key.hasPrefix(VGSettingsKey.gameFontPrefix) {
                roots.insert(String(key.dropFirst(VGSettingsKey.gameFontPrefix.count)))
            } else if key.hasPrefix(VGSettingsKey.gameFontFilePrefix) {
                roots.insert(String(key.dropFirst(VGSettingsKey.gameFontFilePrefix.count)))
            }
        }
        roots.remove("")
        if roots.isEmpty {
            lines.append("未保存任何每游戏外置偏好，全部跟随游戏。")
        } else {
            for root in roots.sorted() {
                let enc = encoding(for: root)
                let fnt = font(for: root)
                let name = URL(fileURLWithPath: root).lastPathComponent
                let e = enc.title
                let f = fnt.title
                let file = fontFileDisplayName(for: root)
                let filePart = file == "none" ? "" : "，字体文件 " + file
                lines.append(name + "：编码 " + e + "，字体 " + f + filePart + "（启动前外置辅助；游戏内优先）")
            }
        }
        let stored = VGFontFileStore.storedFiles()
        if stored.isEmpty {
            lines.append("Documents/FontAssist/：暂无字体副本。")
        } else {
            let total = stored.reduce(0) { $0 + $1.byteCount }
            let invalidCount = stored.filter { !$0.isValid }.count
            let invalidPart = invalidCount > 0 ? "，其中无效 " + String(invalidCount) + " 个" : ""
            lines.append("Documents/FontAssist/：" + String(stored.count) + " 个字体副本，共 " + VGFontFileStore.bytesText(total) + invalidPart + "（仅保存在 App 文档目录，不写入游戏目录）。")
        }
        return lines
    }
}

/// 外置设置只提供渲染与输入辅助；游戏内设置仍然优先。
enum VGSettings {
    static var defaults: UserDefaults { UserDefaults.standard }

    /// 设置变更通知（SettingsView 修改后发出；GameController / AudioOutput / MetalRenderer 据此实时同步）
    static let settingsDidChange = Notification.Name("vgemu.settings.didChange")

    static func notifyChange() {
        NotificationCenter.default.post(name: settingsDidChange, object: nil)
    }

    /// 主音量 0...100（默认 100）
    static var volumePercent: Double {
        guard defaults.object(forKey: VGSettingsKey.volumePercent) != nil else { return 100.0 }
        return min(100.0, max(0.0, defaults.double(forKey: VGSettingsKey.volumePercent)))
    }

    static var muted: Bool {
        defaults.bool(forKey: VGSettingsKey.muted)
    }

    /// AudioOutput 用的总输出增益：0...1，只衰减 / 静音，不放大
    static var outputGain: Float {
        if muted { return 0 }
        return Float(volumePercent / 100.0)
    }

    static var textAssistEnabled: Bool {
        defaults.bool(forKey: VGSettingsKey.textAssistEnabled)
    }

    static var textSpeed: VGTextAssistSpeed {
        let raw = defaults.object(forKey: VGSettingsKey.textSpeed) == nil
            ? VGTextAssistSpeed.medium.rawValue
            : defaults.integer(forKey: VGSettingsKey.textSpeed)
        return VGTextAssistSpeed(rawValue: raw) ?? .medium
    }

    /// 默认启动模式（仅作为 GameLaunchMode.useCn 的默认值；单游戏菜单可覆盖）
    static var defaultUseCn: Bool {
        guard defaults.object(forKey: VGSettingsKey.defaultUseCn) != nil else { return true }
        return defaults.bool(forKey: VGSettingsKey.defaultUseCn)
    }

    static var renderQuality: VGRenderQuality {
        let raw = defaults.object(forKey: VGSettingsKey.renderQuality) == nil
            ? VGRenderQuality.standard.rawValue
            : defaults.integer(forKey: VGSettingsKey.renderQuality)
        return VGRenderQuality(rawValue: raw) ?? .standard
    }

    static var displayScaleMode: VGDisplayScaleMode {
        let raw = defaults.object(forKey: VGSettingsKey.displayScaleMode) == nil
            ? VGDisplayScaleMode.fit.rawValue
            : defaults.integer(forKey: VGSettingsKey.displayScaleMode)
        return VGDisplayScaleMode(rawValue: raw) ?? .fit
    }

    static var customScalePercent: Double {
        guard defaults.object(forKey: VGSettingsKey.customScalePercent) != nil else { return 100 }
        return min(200, max(50, defaults.double(forKey: VGSettingsKey.customScalePercent)))
    }

    static var displayScale: CGFloat {
        switch displayScaleMode {
        case .fit, .integer, .stretch: return 1
        case .custom: return CGFloat(customScalePercent / 100)
        }
    }

    static var superResolution: Bool { defaults.bool(forKey: VGSettingsKey.superResolution) }

    /// R8 显示层滤镜（只读；MetalRenderer 直接读 UserDefaults，这里供诊断/设置页一致性使用）
    static var scaleFilter: VGScaleFilter {
        let raw = defaults.object(forKey: VGSettingsKey.scaleFilter) == nil
            ? VGScaleFilter.auto.rawValue
            : defaults.integer(forKey: VGSettingsKey.scaleFilter)
        return VGScaleFilter(rawValue: raw) ?? .auto
    }

    static var fontPreset: VGFontPreset {
        let raw = defaults.object(forKey: VGSettingsKey.fontPreset) == nil
            ? VGFontPreset.followGame.rawValue
            : defaults.integer(forKey: VGSettingsKey.fontPreset)
        return VGFontPreset(rawValue: raw) ?? .followGame
    }

    static var chineseFont: String {
        let raw = defaults.string(forKey: VGSettingsKey.chineseFont) ?? "苹方-简"
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        if trimmed.isEmpty { return "苹方-简" }
        return String(trimmed.prefix(64))
    }

    static var glyphSmoothing: VGGlyphSmoothing {
        let raw = defaults.object(forKey: VGSettingsKey.glyphSmoothing) == nil
            ? VGGlyphSmoothing.followGame.rawValue
            : defaults.integer(forKey: VGSettingsKey.glyphSmoothing)
        return VGGlyphSmoothing(rawValue: raw) ?? .followGame
    }

    /// 全局兜底外置编码（VGTextEncodingAssist 原始值，默认 0 跟随游戏）
    static var defaultEncodingAssist: VGTextEncodingAssist {
        VGPerGameAssist.defaultEncoding()
    }

    /// 全局兜底外置字体文件绝对路径（已校验；nil=未设置）
    static var defaultFontFile: String? {
        VGPerGameAssist.validDefaultFontFilePath()
    }

    static var hapticFeedback: Bool {
        guard defaults.object(forKey: VGSettingsKey.hapticFeedback) != nil else { return true }
        return defaults.bool(forKey: VGSettingsKey.hapticFeedback)
    }

    static func isFavorite(_ root: String) -> Bool {
        defaults.bool(forKey: VGSettingsKey.favoritePrefix + root)
    }

    static func setFavorite(_ value: Bool, root: String) {
        defaults.set(value, forKey: VGSettingsKey.favoritePrefix + root)
        notifyChange()
    }

    static func recordLaunch(root: String) {
        defaults.set(root, forKey: VGSettingsKey.lastPlayedRoot)
        defaults.set(Date().timeIntervalSince1970, forKey: VGSettingsKey.lastPlayedAt)
        var roots = defaults.stringArray(forKey: "vgemu.library.recentRoots") ?? []
        roots.removeAll { $0 == root }
        roots.insert(root, at: 0)
        defaults.set(Array(roots.prefix(30)), forKey: "vgemu.library.recentRoots")
    }

    static var lastPlayedRoot: String? { defaults.string(forKey: VGSettingsKey.lastPlayedRoot) }
    static var lastPlayedAt: Double? {
        guard defaults.object(forKey: VGSettingsKey.lastPlayedAt) != nil else { return nil }
        return defaults.double(forKey: VGSettingsKey.lastPlayedAt)
    }
    static var recentPlayedRoots: [String] { defaults.stringArray(forKey: "vgemu.library.recentRoots") ?? [] }

    /// 删除游戏时清理收藏、最近游玩、游玩统计与每游戏外置偏好，避免残留失效路径
    static func forget(root: String) {
        defaults.removeObject(forKey: VGSettingsKey.favoritePrefix + root)
        if lastPlayedRoot == root {
            defaults.removeObject(forKey: VGSettingsKey.lastPlayedRoot)
            defaults.removeObject(forKey: VGSettingsKey.lastPlayedAt)
        }
        let roots = recentPlayedRoots.filter { $0 != root }
        defaults.set(roots, forKey: "vgemu.library.recentRoots")
        VGPerGameAssist.clear(root: root)
        VGPlayStats.remove(root: root)
    }

    /// 可选按住拖动（默认关闭：拖动只移动指针，不抢游戏内点击/手势）
    static var dragHoldsLeft: Bool {
        defaults.bool(forKey: VGSettingsKey.dragHoldsLeft)
    }
}
