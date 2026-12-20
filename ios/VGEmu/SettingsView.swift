// VGEmu iOS — 分组设置（外置辅助；游戏内设置优先）
import Foundation
import SwiftUI

struct SettingsView: View {
    @Environment(\.dismiss) private var dismiss

    @AppStorage(VGSettingsKey.volumePercent) private var volumePercent: Double = 100
    @AppStorage(VGSettingsKey.muted) private var muted: Bool = false
    @AppStorage(VGSettingsKey.textAssistEnabled) private var textAssistEnabled: Bool = false
    @AppStorage(VGSettingsKey.textSpeed) private var textSpeed: Int = VGTextAssistSpeed.medium.rawValue
    @AppStorage(VGSettingsKey.defaultUseCn) private var defaultUseCn: Bool = true
    @AppStorage(VGSettingsKey.renderQuality) private var renderQuality: Int = VGRenderQuality.standard.rawValue
    @AppStorage(VGSettingsKey.displayScaleMode) private var displayScaleMode: Int = VGDisplayScaleMode.fit.rawValue
    @AppStorage(VGSettingsKey.customScalePercent) private var customScalePercent: Double = 100
    @AppStorage(VGSettingsKey.superResolution) private var superResolution: Bool = false
    @AppStorage(VGSettingsKey.fontPreset) private var fontPreset: Int = VGFontPreset.followGame.rawValue
    @AppStorage(VGSettingsKey.chineseFont) private var chineseFont: String = "苹方-简"
    @AppStorage(VGSettingsKey.glyphSmoothing) private var glyphSmoothing: Int = VGGlyphSmoothing.followGame.rawValue
    @AppStorage(VGSettingsKey.dragHoldsLeft) private var dragHoldsLeft: Bool = false
    @AppStorage(VGSettingsKey.hapticFeedback) private var hapticFeedback: Bool = true

    private var speed: VGTextAssistSpeed { VGTextAssistSpeed(rawValue: textSpeed) ?? .medium }
    private var quality: VGRenderQuality { VGRenderQuality(rawValue: renderQuality) ?? .standard }
    private var scaleMode: VGDisplayScaleMode { VGDisplayScaleMode(rawValue: displayScaleMode) ?? .fit }
    private var selectedFont: VGFontPreset { VGFontPreset(rawValue: fontPreset) ?? .followGame }
    private var smoothing: VGGlyphSmoothing { VGGlyphSmoothing(rawValue: glyphSmoothing) ?? .followGame }

    var body: some View {
        NavigationStack {
            Form {
                noticeSection
                pictureSection
                fontSection
                volumeSection
                textAssistSection
                launchSection
                inputSection
                diagnosticsSection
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
        .onChange(of: displayScaleMode) { _ in VGSettings.notifyChange() }
        .onChange(of: customScalePercent) { value in
            customScalePercent = min(200, max(50, value))
            VGSettings.notifyChange()
        }
        .onChange(of: superResolution) { _ in VGSettings.notifyChange() }
        .onChange(of: fontPreset) { _ in VGSettings.notifyChange() }
        .onChange(of: chineseFont) { _ in VGSettings.notifyChange() }
        .onChange(of: glyphSmoothing) { _ in VGSettings.notifyChange() }
        .onChange(of: dragHoldsLeft) { _ in VGSettings.notifyChange() }
        .onChange(of: hapticFeedback) { _ in VGSettings.notifyChange() }
    }

    private var noticeSection: some View {
        Section {
            HStack(spacing: 10) {
                Image(systemName: "info.circle.fill").foregroundStyle(Color.orange)
                Text("外置设置仅作辅助，游戏内设置优先。")
                    .font(.footnote.weight(.semibold))
            }
            .accessibilityElement(children: .combine)
            .accessibilityLabel("提示：外置设置仅作辅助，游戏内设置优先")
        }
    }

    private var pictureSection: some View {
        Section {
            Picker("缩放方式", selection: $displayScaleMode) {
                ForEach(VGDisplayScaleMode.allCases) { item in
                    Text(item.title).tag(item.rawValue)
                }
            }
            .pickerStyle(.segmented)
            .accessibilityLabel("画面缩放方式")
            Text(scaleMode.detail).font(.footnote).foregroundStyle(.secondary)

            if scaleMode == .custom {
                HStack {
                    Text("自定义比例")
                    Slider(value: $customScalePercent, in: 50...200, step: 5)
                    Text("\(Int(customScalePercent.rounded()))%")
                        .monospacedDigit().frame(width: 50, alignment: .trailing)
                }
                .accessibilityElement(children: .combine)
                .accessibilityLabel("自定义画面缩放比例")
            }

            Toggle("超分辨率放大", isOn: $superResolution)
                .accessibilityLabel("超分辨率放大")
            Text("适应、整数倍和自定义会保持游戏画面中心对齐；拉伸会铺满屏幕。超分辨率只作用于 App 渲染层，不修改游戏内画质选项。")
                .font(.footnote).foregroundStyle(.secondary)

            Picker("渲染性能", selection: $renderQuality) {
                ForEach(VGRenderQuality.allCases) { item in
                    Text(item.title).tag(item.rawValue)
                }
            }
            .pickerStyle(.segmented)
            Text(quality.detail).font(.footnote).foregroundStyle(.secondary)
        } header: {
            Text("画面")
        } footer: {
            Text("缩放与超分辨率是外置辅助；游戏自己的分辨率、宽高比和画质设置优先。")
        }
    }

    private var fontSection: some View {
        Section {
            Picker("字体方案", selection: $fontPreset) {
                ForEach(VGFontPreset.allCases) { item in
                    Text(item.title).tag(item.rawValue)
                }
            }
            .pickerStyle(.menu)
            .accessibilityLabel("字体方案")

            if selectedFont == .chinese {
                HStack(spacing: 8) {
                    TextField("中文字体映射", text: $chineseFont)
                        .textInputAutocapitalization(.never)
                        .autocorrectionDisabled(true)
                    Button("恢复") {
                        chineseFont = "苹方-简"
                        fontPreset = VGFontPreset.chinese.rawValue
                    }
                    .buttonStyle(.bordered)
                    .accessibilityLabel("恢复默认中文字体映射")
                }
                Text("可填系统字体名称，例如“苹方-简”或 PingFangSC-Regular。找不到字体时会回退到系统中文字体。")
                    .font(.footnote).foregroundStyle(.secondary)
            }

            FontPreviewCard(preset: selectedFont, chineseFont: chineseFont)

            Picker("字形平滑", selection: $glyphSmoothing) {
                ForEach(VGGlyphSmoothing.allCases) { item in
                    Text(item.title).tag(item.rawValue)
                }
            }
            .pickerStyle(.segmented)
            .accessibilityLabel("字形平滑")
            Text(smoothing == .followGame ? "跟随游戏自己的抗锯齿设置。" : (smoothing == .on ? "强制开启 CoreText 字形平滑。" : "关闭 CoreText 字形平滑，保留清晰像素边缘。"))
                .font(.footnote).foregroundStyle(.secondary)
        } header: {
            Text("字体")
        } footer: {
            Text("MS Gothic 与 MS Mincho 会映射到 iOS 日文字体；中文字体映射只影响外置字形光栅，游戏内字体选择优先。")
        }
    }

    private var volumeSection: some View {
        Section {
            HStack {
                Text("总输出音量")
                Spacer()
                Text(muted ? "已静音" : "\(Int(volumePercent.rounded()))%")
                    .foregroundStyle(muted ? .secondary : .primary).monospacedDigit()
            }
            Slider(value: $volumePercent, in: 0...100, step: 1)
                .disabled(muted)
                .accessibilityLabel("总输出音量")
            Toggle("静音", isOn: $muted).accessibilityLabel("静音")
        } header: {
            Text("音频")
        } footer: {
            Text("只作 App 总输出增益（0–100%），只能衰减或静音，不会放大音量，也不会改写游戏内音量平衡。")
        }
    }

    private var textAssistSection: some View {
        Section {
            Toggle("启用外置自动推进辅助", isOn: $textAssistEnabled)
                .accessibilityLabel("启用外置自动推进辅助")
            Picker("推进节奏", selection: $textSpeed) {
                ForEach(VGTextAssistSpeed.allCases) { item in Text(item.title).tag(item.rawValue) }
            }
            .pickerStyle(.segmented).disabled(!textAssistEnabled)
            Text(textAssistEnabled ? "已开启：每 \(String(format: "%.1f", speed.interval)) 秒辅助点按一次。" : "当前关闭，文字速度与自动播放完全跟随游戏。")
                .font(.footnote).foregroundStyle(.secondary)
        } header: {
            Text("文字")
        } footer: {
            Text("仅在显式开启后推进对白，不修改游戏内文字速度、自动播放或快进。遇到选择支、菜单、过场时请关闭；打开虚拟鼠标或进行手势时会自动暂停。")
        }
    }

    private var launchSection: some View {
        Section {
            Picker("新游戏默认启动", selection: $defaultUseCn) {
                Text("汉化优先").tag(true)
                Text("原版（日文）").tag(false)
            }
            .pickerStyle(.segmented)
            Text(defaultUseCn ? "当前默认：汉化优先（优先加载汉化补丁）" : "当前默认：原版（日文）")
                .font(.footnote).foregroundStyle(.secondary)
        } header: {
            Text("补丁与启动")
        } footer: {
            Text("仅作为没有单独选择过的游戏的默认启动方式。详情页可以为单个游戏选择汉化补丁或原版资源，并设置每游戏的文本编码/字体外置辅助（启动前经环境变量或 iOS 字形回退作为兜底；未接入通道的引擎仅记录）；游戏内补丁与字体设置优先。")
        }
    }

    private var inputSection: some View {
        Section {
            Toggle("拖动时按住左键", isOn: $dragHoldsLeft)
                .accessibilityLabel("拖动时按住左键")
            Toggle("长按触觉反馈", isOn: $hapticFeedback)
                .accessibilityLabel("长按触觉反馈")
        } header: {
            Text("输入")
        } footer: {
            Text("点按、长按、拖动、滑动和双指手势仍由游戏画面处理。默认拖动只移动指针，不抢占游戏内点击。")
        }
    }

    private var diagnosticsSection: some View {
        Section {
            NavigationLink {
                DiagnosticsView()
            } label: {
                Label("诊断与日志", systemImage: "doc.text.magnifyingglass")
            }
            .accessibilityLabel("打开诊断与日志")
            Text("查看 App 版本与构建、最近启动和引擎面包屑、每游戏外置辅助记录，并可导出 VGLog 文本。")
                .font(.footnote).foregroundStyle(.secondary)
        } header: {
            Text("诊断")
        } footer: {
            Text("日志只保存在本机 Documents/vgemu.log；导出与分享由你主动发起。")
        }
    }
}

private struct FontPreviewCard: View {
    let preset: VGFontPreset
    let chineseFont: String

    private var fontName: String {
        switch preset {
        case .followGame: return "系统默认"
        case .msGothic: return "HiraginoSans-W3"
        case .msMincho: return "HiraginoMinchoProN-W3"
        case .chinese: return chineseFont.isEmpty ? "苹方-简" : chineseFont
        }
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 7) {
            HStack {
                Label("字体预览", systemImage: "textformat.size")
                    .font(.caption.weight(.semibold))
                Spacer()
                Text(fontName).font(.caption2).foregroundStyle(.secondary).lineLimit(1)
            }
            Text("明日、また会いましょう。\n中文补丁已经准备好了。")
                .font(preset == .followGame ? .body : .custom(fontName, size: 18))
                .foregroundStyle(Color(red: 0.24, green: 0.16, blue: 0.12))
                .frame(maxWidth: .infinity, alignment: .leading)
                .padding(12)
                .background(Color(red: 1.0, green: 0.93, blue: 0.84), in: RoundedRectangle(cornerRadius: 10))
        }
        .padding(12)
        .background(Color(red: 0.98, green: 0.91, blue: 0.82), in: RoundedRectangle(cornerRadius: 13))
        .accessibilityElement(children: .combine)
        .accessibilityLabel("字体预览卡：\(fontName)")
    }
}
