// Moonreel iOS — 音量策略（R8-IOS-9）
// 全局主音量/静音仍由 AppSettings 的 VGSettings.outputGain 提供（本文件不写 AppSettings）。
// 另提供可选的「每游戏附加衰减」只读键（未设置时完全跟随全局，仅衰减不放大，不与游戏内音量冲突）：
//   vgemu.game.audio.volumePercent.<root>   Double 0...100，作为全局增益的附加衰减倍数（缺省 100）
//   vgemu.game.audio.muted.<root>           Bool，true 时该游戏静音（缺省 false）
// 由 AudioOutput.setPerGameRoot(_:) 启用；UI 入口（SettingsView/LibraryView）由 ios-assist-dev / ios-ui-dev 按需接入。
import Foundation

enum AudioVolumePolicy {
    static let perGameVolumePrefix = "vgemu.game.audio.volumePercent."
    static let perGameMutedPrefix = "vgemu.game.audio.muted."

    struct Override: Equatable {
        let volumePercent: Double?   // 0...100；nil = 跟随全局
        let muted: Bool?             // nil = 跟随全局
        var isActive: Bool { volumePercent != nil || muted != nil }
    }

    static func override(for root: String?, defaults: UserDefaults = .standard) -> Override {
        guard let root, !root.isEmpty else { return Override(volumePercent: nil, muted: nil) }
        let volKey = perGameVolumePrefix + root
        let muteKey = perGameMutedPrefix + root
        var vol: Double?
        if defaults.object(forKey: volKey) != nil {
            vol = min(100.0, max(0.0, defaults.double(forKey: volKey)))
        }
        var mute: Bool?
        if defaults.object(forKey: muteKey) != nil {
            mute = defaults.bool(forKey: muteKey)
        }
        return Override(volumePercent: vol, muted: mute)
    }

    /// 有效增益 0...1：每游戏静音 → 0；否则 全局增益 × 每游戏音量（附加衰减）；全局为 0 时结果必为 0。
    static func effectiveGain(global: Float, root: String?, defaults: UserDefaults = .standard) -> Float {
        let g = max(0.0, min(1.0, global))
        let ov = override(for: root, defaults: defaults)
        guard ov.isActive else { return g }
        if ov.muted == true { return 0 }
        if let vol = ov.volumePercent { return g * Float(vol / 100.0) }
        return g
    }
}
