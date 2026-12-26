// Moonreel iOS — Metal 显示滤镜 / 缩放 / 超分外置设置
// 约束：仅影响「显示放大与后处理」，不改游戏帧数据、不写游戏目录、不覆盖游戏内画质设置；
//       全部键缺省时等同旧行为（最近邻 / 超分开=FSR1）。键名与 ios-assist-dev 的 SettingsView 约定一致。
// 读取方式：UserDefaults.standard；越界值一律钳制，非法类型回落默认值。
import Foundation
import CoreGraphics

// 注：`VGScaleFilter`（0 自动 / 1 最近邻 / 2 双线性 / 3 双三次 / 4 Lanczos3 / 5 锐利双线性 / 6 FSR1 /
//     7 xBRZ 风格 / 8 Anime4K 风格）由 ios-assist-dev 在 AppSettings.swift（R8 约定）中定义，本文件直接复用同模块类型，不重复声明。
// R9（F-04）：新增 Deband 去色带、xBRZ 风格 2x/4x 像素平滑等级、Anime4K 风格边缘推采样强度；缺省值保持旧行为。
// R11-18：新增神经超分性能保护档位 neuralDegradeMode（帧时/过热/内存超限 → 回落双三次；见 MetalNeuralGuard.swift）；缺省 = 自动。

/// 滤镜 / 缩放 / 外置后处理设置快照（纯值类型；与 MSL uniform 一一对应）
struct VGFilterSettings: Equatable {
    var scaleFilter: VGScaleFilter = .auto
    /// FSR1 RCAS 锐度：0...200（= 0.00...2.00 stops），默认 20（= 0.20，FSR1 标准）；越小越锐
    var fsrSharpness: Double = 20.0
    /// 后处理锐化强度 0...100（%，默认 0 关；非 FSR1 模式：源域 4 邻域非锐化掩蔽）
    var sharpen: Double = 0.0
    /// 扫描线强度 0...100（%，默认 0 关；100 = 隔行压暗 15%，与 R7 原型一致）
    var scanline: Double = 0.0
    /// 暗角强度 0...100（%，默认 0 关；100 = 四角压暗至 87.5%，与 R7 原型一致）
    var vignette: Double = 0.0
    /// 输出 gamma 0.5...2.5，默认 1.0（= 关闭）；>1 提亮暗部，<1 加深对比
    var gamma: Double = 1.0
    /// 4×4 有序抖动去色带，默认 false
    var dither: Bool = false
    /// R9：Deband 去色带强度 0...100（%，默认 0 关；低幅度阶梯向 4 邻域均值混合，保留文字硬边）
    var deband: Double = 0.0
    /// R9：xBRZ 风格像素平滑倍率：2 = 2x（默认），4 = 4x（两次 2x 迭代）
    var xbrzLevel: Int = 2
    /// R9：Anime4K 风格梯度推采样强度 0...100（%，默认 50；0 = 仅双线性，100 = 最强边缘推挤）
    var animeStrength: Double = 50.0
    /// R11-18：神经超分性能保护档位（默认 .auto：帧时/过热/内存超限 → 回落双三次，冷却后探测恢复）
    var neuralDegradeMode: VGNeuralDegradeMode = .auto

    // MARK: - UserDefaults 键（与 SettingsView / ios-assist-dev 约定；全部 vgemu.setting.*）
    enum Key {
        static let scaleFilter = "vgemu.setting.scaleFilter"
        static let fsrSharpness = "vgemu.setting.fsrSharpness"
        static let sharpen = "vgemu.setting.sharpen"
        static let scanline = "vgemu.setting.scanline"
        static let vignette = "vgemu.setting.vignette"
        static let gamma = "vgemu.setting.gamma"
        static let dither = "vgemu.setting.dither"
        static let deband = "vgemu.setting.deband"
        static let xbrzLevel = "vgemu.setting.xbrzLevel"
        static let animeStrength = "vgemu.setting.animeStrength"
        static let neuralDegradeMode = "vgemu.setting.neuralDegradeMode"
    }

    static let fsrSharpnessRange: ClosedRange<Double> = 0.0...200.0
    static let percentRange: ClosedRange<Double> = 0.0...100.0
    static let gammaRange: ClosedRange<Double> = 0.5...2.5

    /// 从 UserDefaults 读取（缺键/类型不符回落默认值；越界钳制）
    static func load(from defaults: UserDefaults = .standard) -> VGFilterSettings {
        var s = VGFilterSettings()
        let rawFilter = defaults.object(forKey: Key.scaleFilter) == nil
            ? VGScaleFilter.auto.rawValue
            : defaults.integer(forKey: Key.scaleFilter)
        s.scaleFilter = VGScaleFilter(rawValue: rawFilter) ?? .auto
        s.fsrSharpness = clampDouble(defaults, Key.fsrSharpness, fallback: 20.0, range: fsrSharpnessRange)
        s.sharpen = clampDouble(defaults, Key.sharpen, fallback: 0.0, range: percentRange)
        s.scanline = clampDouble(defaults, Key.scanline, fallback: 0.0, range: percentRange)
        s.vignette = clampDouble(defaults, Key.vignette, fallback: 0.0, range: percentRange)
        s.gamma = clampDouble(defaults, Key.gamma, fallback: 1.0, range: gammaRange)
        s.dither = defaults.bool(forKey: Key.dither)
        s.deband = clampDouble(defaults, Key.deband, fallback: 0.0, range: percentRange)
        // xBRZ 等级仅接受 2 / 4，其他值（含缺键）回落 2
        let rawLevel = defaults.object(forKey: Key.xbrzLevel) == nil ? 2 : defaults.integer(forKey: Key.xbrzLevel)
        s.xbrzLevel = rawLevel == 4 ? 4 : 2
        s.animeStrength = clampDouble(defaults, Key.animeStrength, fallback: 50.0, range: percentRange)
        // R11-18：神经超分性能保护档位仅接受 0/1/2，其他值（含缺键）回落 0 = 自动
        let rawDegrade = defaults.object(forKey: Key.neuralDegradeMode) == nil ? 0 : defaults.integer(forKey: Key.neuralDegradeMode)
        s.neuralDegradeMode = VGNeuralDegradeMode(rawValue: rawDegrade) ?? .auto
        return s
    }

    private static func clampDouble(_ defaults: UserDefaults, _ key: String, fallback: Double,
                                    range: ClosedRange<Double>) -> Double {
        guard let num = defaults.object(forKey: key) as? NSNumber else { return fallback }
        let v = num.doubleValue
        guard v.isFinite else { return fallback }
        return min(range.upperBound, max(range.lowerBound, v))
    }

    /// 解析实际滤镜：auto 时跟随超分开关（开→FSR1，关→最近邻·旧行为）
    func resolvedFilter(superResolution: Bool) -> VGScaleFilter {
        if scaleFilter == .auto { return superResolution ? .fsr1 : .nearest }
        return scaleFilter
    }

    /// 是否需要后处理（扫描线 / 暗角 / gamma / 抖动 / deband / 非 FSR 锐化）
    func needsPostProcess(for resolved: VGScaleFilter) -> Bool {
        if scanline > 0.001 || vignette > 0.001 || dither { return true }
        if deband > 0.001 { return true }
        if abs(gamma - 1.0) > 0.0005 { return true }
        if resolved != .fsr1 && resolved != .anime4k && sharpen > 0.001 { return true }
        return false
    }

    /// 是否启用独立中间纹理多 pass 路径（FSR1 / Anime4K 风格 / xBRZ 风格 / R10 神经网络超分）
    var usesMultiPass: Bool {
        switch scaleFilter {
        case .fsr1, .anime4k, .xbrz: return true
        case .cunny, .artcnn, .k7: return true
        default: return false
        }
    }

    /// 调试/日志用一行摘要
    func summary(superResolution: Bool) -> String {
        let r = resolvedFilter(superResolution: superResolution)
        let fmt = { (v: Double) -> String in String(format: "%.2f", v) }
        return "filter=\(r.title) raw=\(scaleFilter.rawValue) sr=\(superResolution ? 1 : 0)"
            + " fsrSharp=\(fmt(fsrSharpness)) sharpen=\(fmt(sharpen)) scanline=\(fmt(scanline))"
            + " vignette=\(fmt(vignette)) gamma=\(fmt(gamma)) dither=\(dither ? 1 : 0)"
            + " deband=\(fmt(deband)) xbrz=\(xbrzLevel)x anime=\(fmt(animeStrength))"
            + " neuralDegrade=\(neuralDegradeMode.rawValue)"
    }
}
