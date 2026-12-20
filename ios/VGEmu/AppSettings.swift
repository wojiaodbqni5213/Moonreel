// VGEmu iOS — 外置辅助设置（全局默认值 / 辅助，仅作兜底；一切以游戏内设置为准）
// 约束：外置设置不能与游戏内设置冲突，一切以游戏为主、外置为辅。
//   - 音量只做总输出增益（0~100%，默认 100%，只能衰减/静音，不放大）
//   - 文字速度/自动推进只在用户显式开启「外置辅助」时生效（默认关闭，跟随游戏）
//   - 默认启动模式只是 GameLaunchMode.useCn 的默认值，可被单游戏菜单切换覆盖
//   - 画质只做辅助渲染选项（分辨率缩放 / 帧率上限），默认「标准（跟随游戏）」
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
    // 每游戏外置辅助（仅记录偏好，默认跟随游戏；不覆盖游戏内编码/字体设置）
    static let gameEncodingPrefix = "vgemu.game.textEncoding."
    static let gameFontPrefix = "vgemu.game.fontAssist."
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

/// 每游戏文本编码外置辅助（默认跟随游戏；当前仅记录偏好，供后续 core 接入）
enum VGTextEncodingAssist: Int, CaseIterable, Identifiable, Hashable {
    case followGame = 0
    case utf8 = 1
    case gbk = 2
    case cp932 = 3
    case big5 = 4
    case utf16le = 5

    var id: Int { rawValue }

    var title: String {
        switch self {
        case .followGame: return "跟随游戏（默认）"
        case .utf8: return "UTF-8"
        case .gbk: return "GBK（简体中文）"
        case .cp932: return "CP932（日文 Shift_JIS）"
        case .big5: return "Big5（繁体中文）"
        case .utf16le: return "UTF-16LE"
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
        }
    }

    var detail: String {
        if self == .followGame {
            return "由引擎按游戏自身规则自动检测编码，外置辅助不干预。"
        }
        return "已记录为外置偏好；当前版本仅用于诊断记录，引擎自动检测与游戏内编码设置仍然优先。"
    }
}

/// 每游戏字体外置辅助（默认跟随游戏；当前仅记录偏好，供后续 core 接入）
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
            return "不干预字形，使用游戏自身指定或默认的字体。"
        case .followGlobal:
            return "参考「设置 → 字体 → 字体方案」的外置辅助；游戏内显式字体仍优先。"
        case .msGothic:
            return "记录为日文黑体辅助偏好；当前版本仅用于诊断记录，不覆盖游戏内字体。"
        case .msMincho:
            return "记录为日文明朝辅助偏好；当前版本仅用于诊断记录，不覆盖游戏内字体。"
        case .chinese:
            return "记录为中文映射辅助偏好；当前版本仅用于诊断记录，不覆盖游戏内字体。"
        }
    }
}

/// 每游戏外置辅助的持久化（UserDefaults）与日志记录
enum VGPerGameAssist {
    private static var defaults: UserDefaults { UserDefaults.standard }

    static func encoding(for root: String) -> VGTextEncodingAssist {
        let key = VGSettingsKey.gameEncodingPrefix + root
        guard defaults.object(forKey: key) != nil else { return .followGame }
        return VGTextEncodingAssist(rawValue: defaults.integer(forKey: key)) ?? .followGame
    }

    static func setEncoding(_ value: VGTextEncodingAssist, for root: String) {
        let key = VGSettingsKey.gameEncodingPrefix + root
        if value == .followGame {
            defaults.removeObject(forKey: key)
        } else {
            defaults.set(value.rawValue, forKey: key)
        }
    }

    static func font(for root: String) -> VGFontAssist {
        let key = VGSettingsKey.gameFontPrefix + root
        guard defaults.object(forKey: key) != nil else { return .followGame }
        return VGFontAssist(rawValue: defaults.integer(forKey: key)) ?? .followGame
    }

    static func setFont(_ value: VGFontAssist, for root: String) {
        let key = VGSettingsKey.gameFontPrefix + root
        if value == .followGame {
            defaults.removeObject(forKey: key)
        } else {
            defaults.set(value.rawValue, forKey: key)
        }
    }

    /// 供 game.launch / 诊断日志使用的单行摘要
    static func summary(for root: String) -> String {
        let enc = encoding(for: root)
        let fnt = font(for: root)
        return "assistEncoding=" + enc.logName + " assistFont=" + fnt.logName
    }

    static func clear(root: String) {
        defaults.removeObject(forKey: VGSettingsKey.gameEncodingPrefix + root)
        defaults.removeObject(forKey: VGSettingsKey.gameFontPrefix + root)
    }

    /// 诊断导出：列出当前已保存的每游戏外置偏好（仅记录，不影响引擎）
    static func overrideSummaryLines() -> [String] {
        let dict = defaults.dictionaryRepresentation()
        var roots = Set<String>()
        for key in dict.keys {
            if key.hasPrefix(VGSettingsKey.gameEncodingPrefix) {
                roots.insert(String(key.dropFirst(VGSettingsKey.gameEncodingPrefix.count)))
            } else if key.hasPrefix(VGSettingsKey.gameFontPrefix) {
                roots.insert(String(key.dropFirst(VGSettingsKey.gameFontPrefix.count)))
            }
        }
        if roots.isEmpty { return ["未保存任何每游戏外置偏好，全部跟随游戏。"] }
        return roots.sorted().map { root -> String in
            let enc = encoding(for: root)
            let fnt = font(for: root)
            let name = URL(fileURLWithPath: root).lastPathComponent
            let e = enc.title
            let f = fnt.title
            return name + "：编码 " + e + "，字体 " + f + "（仅记录，游戏内优先）"
        }
    }
}

/// 外置设置只提供渲染与输入辅助；游戏内设置仍然优先。
enum VGSettings {
    static var defaults: UserDefaults { UserDefaults.standard }

    /// 设置变更通知（SettingsView 修改后发出；GameController / AudioOutput 据此实时同步）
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

    static var fontPreset: VGFontPreset {
        let raw = defaults.object(forKey: VGSettingsKey.fontPreset) == nil
            ? VGFontPreset.followGame.rawValue
            : defaults.integer(forKey: VGSettingsKey.fontPreset)
        return VGFontPreset(rawValue: raw) ?? .followGame
    }

    static var chineseFont: String {
        let value = defaults.string(forKey: VGSettingsKey.chineseFont) ?? "苹方-简"
        return value.isEmpty ? "苹方-简" : value
    }

    static var glyphSmoothing: VGGlyphSmoothing {
        let raw = defaults.object(forKey: VGSettingsKey.glyphSmoothing) == nil
            ? VGGlyphSmoothing.followGame.rawValue
            : defaults.integer(forKey: VGSettingsKey.glyphSmoothing)
        return VGGlyphSmoothing(rawValue: raw) ?? .followGame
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
    static var recentPlayedRoots: [String] { defaults.stringArray(forKey: "vgemu.library.recentRoots") ?? [] }

    /// 删除游戏时清理收藏、最近游玩与每游戏外置偏好，避免残留失效路径
    static func forget(root: String) {
        defaults.removeObject(forKey: VGSettingsKey.favoritePrefix + root)
        if lastPlayedRoot == root {
            defaults.removeObject(forKey: VGSettingsKey.lastPlayedRoot)
            defaults.removeObject(forKey: VGSettingsKey.lastPlayedAt)
        }
        let roots = recentPlayedRoots.filter { $0 != root }
        defaults.set(roots, forKey: "vgemu.library.recentRoots")
        VGPerGameAssist.clear(root: root)
    }

    /// 可选按住拖动（默认关闭：拖动只移动指针，不抢游戏内点击/手势）
    static var dragHoldsLeft: Bool {
        defaults.bool(forKey: VGSettingsKey.dragHoldsLeft)
    }
}
