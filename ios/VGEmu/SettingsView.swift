// VGEmu iOS — 中文设置界面（外置辅助设置：仅作全局默认 / 辅助，游戏内设置优先）
import Foundation
import SwiftUI

struct SettingsView: View {
    @Environment(\.dismiss) private var dismiss

    // 持久化：@AppStorage → UserDefaults（键与 VGSettingsKey 一致，非 SwiftUI 代码由 VGSettings 读取）
    @AppStorage(VGSettingsKey.volumePercent) private var volumePercent: Double = 100
    @AppStorage(VGSettingsKey.muted) private var muted: Bool = false
    @AppStorage(VGSettingsKey.textAssistEnabled) private var textAssistEnabled: Bool = false
    @AppStorage(VGSettingsKey.textSpeed) private var textSpeed: Int = 1
    @AppStorage(VGSettingsKey.defaultUseCn) private var defaultUseCn: Bool = true
    @AppStorage(VGSettingsKey.renderQuality) private var renderQuality: Int = 1
    @AppStorage(VGSettingsKey.dragHoldsLeft) private var dragHoldsLeft: Bool = false

    private var volumeText: String {
        if muted { return "已静音" }
        return "\(Int(volumePercent.rounded()))%"
    }

    private var speed: VGTextAssistSpeed {
        VGTextAssistSpeed(rawValue: textSpeed) ?? .medium
    }

    private var quality: VGRenderQuality {
        VGRenderQuality(rawValue: renderQuality) ?? .standard
    }

    var body: some View {
        NavigationStack {
            Form {
                noteSection
                volumeSection
                textAssistSection
                launchSection
                qualitySection
                touchSection
            }
            .navigationTitle("设置")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .navigationBarTrailing) {
                    Button("完成") { dismiss() }
                        .accessibilityLabel("完成并关闭设置")
                }
            }
        }
        .onChange(of: volumePercent) { _ in VGSettings.notifyChange() }
        .onChange(of: muted) { _ in VGSettings.notifyChange() }
        .onChange(of: textAssistEnabled) { _ in VGSettings.notifyChange() }
        .onChange(of: textSpeed) { _ in VGSettings.notifyChange() }
        .onChange(of: defaultUseCn) { _ in VGSettings.notifyChange() }
        .onChange(of: renderQuality) { _ in VGSettings.notifyChange() }
        .onChange(of: dragHoldsLeft) { _ in VGSettings.notifyChange() }
    }

    // MARK: - 顶部提示：一切以游戏内设置为准

    private var noteSection: some View {
        Section {
            HStack(spacing: 8) {
                Image(systemName: "info.circle.fill")
                    .foregroundStyle(.orange)
                Text("外置设置仅作辅助，游戏内设置优先。")
                    .font(.footnote.weight(.semibold))
                    .foregroundStyle(.primary)
            }
            .accessibilityElement(children: .combine)
            .accessibilityLabel("提示：外置设置仅作辅助，游戏内设置优先")
        }
    }

    // MARK: - 主音量（外置总增益）

    private var volumeSection: some View {
        Section {
            HStack {
                Text("总输出音量")
                Spacer()
                Text(volumeText)
                    .foregroundStyle(muted ? Color.secondary : Color.primary)
                    .monospacedDigit()
            }
            Slider(value: $volumePercent, in: 0...100, step: 1)
                .disabled(muted)
                .accessibilityLabel("总输出音量")
                .accessibilityValue(volumeText)
            Toggle("静音", isOn: $muted)
                .accessibilityLabel("静音")
        } header: {
            Text("主音量（外置总增益）")
        } footer: {
            Text("只作为 App 总输出增益（0–100%，默认 100%）：只能衰减或静音，不会放大音量，也不会修改游戏内音量平衡。游戏内有自己的音量或静音设置时，请以游戏内设置为准，本项只作上限 / 兜底。修改后立即作用于当前音频输出。")
        }
    }

    // MARK: - 文字速度 / 自动推进（外置辅助，默认关闭）

    private var textAssistSection: some View {
        Section {
            Toggle("启用外置自动推进辅助", isOn: $textAssistEnabled)
                .accessibilityLabel("启用外置自动推进辅助")
            Picker("推进节奏", selection: $textSpeed) {
                ForEach(VGTextAssistSpeed.allCases) { item in
                    Text(item.title).tag(item.rawValue)
                }
            }
            .pickerStyle(.segmented)
            .disabled(!textAssistEnabled)
            .accessibilityLabel("推进节奏")
            Text(assistStatusText)
                .font(.footnote)
                .foregroundStyle(.secondary)
        } header: {
            Text("文字速度 / 自动推进（外置辅助，默认关闭）")
        } footer: {
            Text("默认关闭，跟随游戏。仅在显式开启后作为兜底辅助，按所选节奏代替手指点按推进对白；不会修改游戏内的文字速度 / 自动播放 / 快进逻辑，游戏内设置优先。本辅助无法识别场景，若游戏内已开启自动播放 / 快进，或遇到选择支、菜单、过场时，请关闭本项（或打开虚拟鼠标，此时辅助自动暂停）。")
        }
    }

    private var assistStatusText: String {
        if textAssistEnabled {
            return "已开启外置自动推进辅助：每 \(String(format: "%.1f", speed.interval)) 秒自动点按一次推进对白；打开虚拟鼠标、打开设置或手指操作时自动暂停。"
        }
        return "当前关闭：文字速度与自动播放完全跟随游戏内设置。"
    }

    // MARK: - 默认启动模式（仅默认值）

    private var launchSection: some View {
        Section {
            Picker("新游戏默认启动", selection: $defaultUseCn) {
                Text("汉化优先").tag(true)
                Text("原版（日文）").tag(false)
            }
            .pickerStyle(.segmented)
            .accessibilityLabel("默认启动模式")
            Text(launchStatusText)
                .font(.footnote)
                .foregroundStyle(.secondary)
        } header: {
            Text("默认启动模式（仅默认值）")
        } footer: {
            Text("仅作为尚未单独设置过的游戏的默认启动方式，下次启动游戏时生效；每张游戏卡片菜单里的「运行汉化版 / 运行原版（日文）」切换会为单个游戏保存选择并覆盖本默认值。")
        }
    }

    private var launchStatusText: String {
        if defaultUseCn { return "当前默认：汉化优先（优先加载汉化补丁）" }
        return "当前默认：原版（日文）"
    }

    // MARK: - 画质（外置辅助渲染，默认标准）

    private var qualitySection: some View {
        Section {
            Picker("渲染画质", selection: $renderQuality) {
                ForEach(VGRenderQuality.allCases) { item in
                    Text(item.title).tag(item.rawValue)
                }
            }
            .pickerStyle(.segmented)
            .accessibilityLabel("渲染画质")
            Text(quality.detail)
                .font(.footnote)
                .foregroundStyle(.secondary)
        } header: {
            Text("画质（外置辅助渲染，默认标准）")
        } footer: {
            Text("默认「标准」= 跟随游戏原始分辨率与 60 帧。仅调整 App 渲染层的分辨率缩放与帧率上限（Metal 画布尺寸 / CADisplayLink 刷新率），不改变游戏内画质选项语义；下次进入游戏或立即生效。")
        }
    }

    // MARK: - 触屏手势（辅助）

    private var touchSection: some View {
        Section {
            Toggle("拖动时按住左键", isOn: $dragHoldsLeft)
                .accessibilityLabel("拖动时按住左键")
        } header: {
            Text("触屏手势（辅助）")
        } footer: {
            Text("默认仅作辅助，不抢占游戏内点击 / 拖动 / 按键。手势：点按 = 左键（12pt 位移容错）；长按约 0.5 秒不动 = 右键 / 取消菜单；拖动 = 移动指针（默认不按键）；垂直滑动 = 滚轮（翻页 / 推进）；水平滑动 = 菜单 / 取消；双指按住 = 保持右键。开启「拖动时按住左键」后，拖动会同时按住左键，仅在游戏需要按住拖动时使用。")
        }
    }
}
