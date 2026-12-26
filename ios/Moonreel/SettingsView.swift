// Moonreel iOS — 分组设置（外置辅助；游戏内设置优先）
// R8-IOS-6：新增全局兜底「外置编码与字体文件」（单游戏未设置时生效；游戏内 / vgemu_config.json 始终优先）
// 与显示层滤镜/后处理（键名与取值与 ios-metal-dev 约定一致，MetalRenderer 直接读取 UserDefaults）。
import Foundation
import SwiftUI
import UniformTypeIdentifiers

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

    // R8 全局兜底外置编码/字体文件
    @AppStorage(VGSettingsKey.defaultEncoding) private var defaultEncoding: Int = VGTextEncodingAssist.followGame.rawValue
    @AppStorage(VGSettingsKey.defaultFontFile) private var defaultFontFile: String = ""

    // R8 显示层滤镜/后处理（键名与取值见 AppSettings.swift VGSettingsKey；MetalRenderer 直接读取）
    @AppStorage(VGSettingsKey.scaleFilter) private var scaleFilter: Int = VGScaleFilter.auto.rawValue
    @AppStorage(VGSettingsKey.fsrSharpness) private var fsrSharpness: Double = 20
    @AppStorage(VGSettingsKey.sharpen) private var sharpen: Double = 0
    @AppStorage(VGSettingsKey.scanline) private var scanline: Double = 0
    @AppStorage(VGSettingsKey.vignette) private var vignette: Double = 0
    @AppStorage(VGSettingsKey.gamma) private var gamma: Double = 1.0
    @AppStorage(VGSettingsKey.dither) private var dither: Bool = false
    // R9 显示层扩展（F-04 / VideoOutput）：Deband 去色带、xBRZ 倍率、Anime4K 强度、原生视频硬解优先
    @AppStorage(VGSettingsKey.deband) private var deband: Double = 0
    @AppStorage(VGSettingsKey.xbrzLevel) private var xbrzLevel: Int = 2
    @AppStorage(VGSettingsKey.animeStrength) private var animeStrength: Double = 50
    @AppStorage(VGSettingsKey.videoNativePlayback) private var videoNativePlayback: Bool = true
    // R11-18 神经超分性能保护（0 自动 / 1 宽松 / 2 关闭按帧时回落；MetalNeuralGuard 读取）
    @AppStorage(VGSettingsKey.neuralDegradeMode) private var neuralDegradeMode: Int = VGNeuralDegradeMode.auto.rawValue

    @State private var showGlobalFontImporter = false
    @State private var globalFontError: String?
    @State private var fontStoreFiles: [VGFontStoredFile] = []
    @State private var cleanupMessage: String?

    private var speed: VGTextAssistSpeed { VGTextAssistSpeed(rawValue: textSpeed) ?? .medium }
    private var quality: VGRenderQuality { VGRenderQuality(rawValue: renderQuality) ?? .standard }
    private var scaleMode: VGDisplayScaleMode { VGDisplayScaleMode(rawValue: displayScaleMode) ?? .fit }
    private var selectedFont: VGFontPreset { VGFontPreset(rawValue: fontPreset) ?? .followGame }
    private var smoothing: VGGlyphSmoothing { VGGlyphSmoothing(rawValue: glyphSmoothing) ?? .followGame }
    private var selectedFilter: VGScaleFilter { VGScaleFilter(rawValue: scaleFilter) ?? .auto }
    private var selectedDefaultEncoding: VGTextEncodingAssist { VGTextEncodingAssist(rawValue: defaultEncoding) ?? .followGame }
    private var filterUsesFSR1: Bool { selectedFilter.usesFSR1(superResolution: superResolution) }

    private var globalFontDisplayName: String? {
        let path = defaultFontFile
        guard !path.isEmpty, VGFontFileStore.isValidFontFile(path: path) else { return nil }
        return VGFontFileStore.displayName(forPath: path)
    }

    private var globalFontStale: Bool {
        let path = defaultFontFile
        return !path.isEmpty && !VGFontFileStore.isValidFontFile(path: path)
    }

    private var globalStatusText: String {
        let encText = selectedDefaultEncoding == .followGame ? "跟随游戏（自动检测）" : selectedDefaultEncoding.title
        let fileText = globalFontDisplayName ?? (globalFontStale ? "原文件缺失或无效（已忽略）" : "未设置")
        return "默认编码 " + encText + "；默认字体文件 " + fileText + "。"
    }

    var body: some View {
        NavigationStack {
            Form {
                noticeSection
                pictureSection
                fontSection
                assistSection
                volumeSection
                textAssistSection
                launchSection
                inputSection
                compatRuntimeSection
                diagnosticsSection
                toolsSection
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
        .onAppear {
            refreshFontStore()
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
        .onChange(of: defaultEncoding) { value in
            let enc = VGTextEncodingAssist(rawValue: value) ?? .followGame
            VGPerGameAssist.setDefaultEncoding(enc)
            cleanupMessage = nil
            VGSettings.notifyChange()
        }
        .onChange(of: defaultFontFile) { _ in
            refreshFontStore()
            VGSettings.notifyChange()
        }
        .onChange(of: scaleFilter) { value in
            if value < VGScaleFilter.auto.rawValue || value > VGScaleFilter.k7.rawValue {
                scaleFilter = VGScaleFilter.auto.rawValue
            }
            VGSettings.notifyChange()
        }
        .onChange(of: fsrSharpness) { value in
            let fixed = min(200, max(0, value))
            if fixed != value { fsrSharpness = fixed }
            VGSettings.notifyChange()
        }
        .onChange(of: sharpen) { value in
            let fixed = min(100, max(0, value))
            if fixed != value { sharpen = fixed }
            VGSettings.notifyChange()
        }
        .onChange(of: scanline) { value in
            let fixed = min(100, max(0, value))
            if fixed != value { scanline = fixed }
            VGSettings.notifyChange()
        }
        .onChange(of: vignette) { value in
            let fixed = min(100, max(0, value))
            if fixed != value { vignette = fixed }
            VGSettings.notifyChange()
        }
        .onChange(of: gamma) { value in
            let fixed = min(2.5, max(0.5, value))
            if fixed != value { gamma = fixed }
            VGSettings.notifyChange()
        }
        .onChange(of: dither) { _ in VGSettings.notifyChange() }
        .onChange(of: deband) { value in
            let fixed = min(100, max(0, value))
            if fixed != value { deband = fixed }
            VGSettings.notifyChange()
        }
        .onChange(of: xbrzLevel) { value in
            if value != 2 && value != 4 { xbrzLevel = 2 }
            VGSettings.notifyChange()
        }
        .onChange(of: animeStrength) { value in
            let fixed = min(100, max(0, value))
            if fixed != value { animeStrength = fixed }
            VGSettings.notifyChange()
        }
        .onChange(of: videoNativePlayback) { _ in VGSettings.notifyChange() }
        .onChange(of: neuralDegradeMode) { value in
            if VGNeuralDegradeMode(rawValue: value) == nil {
                neuralDegradeMode = VGNeuralDegradeMode.auto.rawValue
            }
            VGSettings.notifyChange()
        }
        .fileImporter(isPresented: $showGlobalFontImporter, allowedContentTypes: [.data], allowsMultipleSelection: false) { result in
            handleGlobalFontImport(result)
        }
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

    // MARK: - 画面 / 显示层滤镜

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

            Toggle("原生视频硬解优先", isOn: $videoNativePlayback)
                .accessibilityLabel("原生视频硬解优先")
            Text("开启时 MP4/MOV（H.264/HEVC）由系统 AVPlayer 硬解直出；关闭时改走 core 软解逐帧注入。Ogg Theora / OMV 始终走 core 软解。只切换解码路线，不改变游戏内是否播放过场视频。")
                .font(.footnote).foregroundStyle(.secondary)

            Divider()

            filterOptionsRows
        } header: {
            Text("画面")
        } footer: {
            Text("缩放、滤镜与后处理均为显示层外置辅助，实时生效；游戏自己的分辨率、宽高比和画质设置优先，不会修改游戏文件或帧数据。")
        }
    }

    // R8 显示层滤镜/后处理（键名与取值与 ios-metal-dev 约定一致；缺键时 MetalRenderer 取默认=保持旧行为）
    @ViewBuilder
    private var filterOptionsRows: some View {
        Picker("缩放滤镜", selection: $scaleFilter) {
            ForEach(VGScaleFilter.allCases) { item in
                Text(item.title).tag(item.rawValue)
            }
        }
        .pickerStyle(.menu)
        .frame(minHeight: 36)
        .accessibilityLabel("缩放滤镜")
        Text(selectedFilter.detail).font(.footnote).foregroundStyle(.secondary)

        if filterUsesFSR1 {
            sliderRow(title: "FSR1 锐度", value: $fsrSharpness, range: 0...200, step: 5,
                      valueText: String(Int(fsrSharpness.rounded())), accessibility: "FSR1 锐度")
            Text("默认 20；数值越高画面越柔和，越低边缘越锐利。仅 FSR1 路径（含「自动」且开启超分）生效。")
                .font(.footnote).foregroundStyle(.secondary)
        } else {
            sliderRow(title: "后处理锐化", value: $sharpen, range: 0...100, step: 1,
                      valueText: String(Int(sharpen.rounded())) + "%", accessibility: "后处理锐化")
            Text("0 为关闭；非 FSR1 模式下使用图案自适应锐化（CAS 风格），只作用于 App 显示层。")
                .font(.footnote).foregroundStyle(.secondary)
        }

        sliderRow(title: "扫描线", value: $scanline, range: 0...100, step: 1,
                  valueText: String(Int(scanline.rounded())) + "%", accessibility: "扫描线强度")
        Text("0 关闭；100 为隔行行压暗 15%。仅作用于 App 显示层，类似 CRT 扫描线效果。")
            .font(.footnote).foregroundStyle(.secondary)

        sliderRow(title: "暗角", value: $vignette, range: 0...100, step: 1,
                  valueText: String(Int(vignette.rounded())) + "%", accessibility: "暗角强度")
        Text("0 关闭；100 为四角压暗至 87.5%。仅作用于 App 显示层，中间画面保持原亮度。")
            .font(.footnote).foregroundStyle(.secondary)

        sliderRow(title: "输出 Gamma", value: $gamma, range: 0.5...2.5, step: 0.05,
                  valueText: String(format: "%.2f", gamma), accessibility: "输出 Gamma")
        Text("1.00 为关闭；大于 1 提亮暗部，小于 1 加深对比。只影响显示输出，不改游戏内亮度设置与帧数据。")
            .font(.footnote).foregroundStyle(.secondary)

        Toggle("有序抖动（去色带）", isOn: $dither)
            .accessibilityLabel("有序抖动去色带")
        Text("4×4 Bayer 有序抖动，减轻天空与渐变 CG 的色带；默认关闭。")
            .font(.footnote).foregroundStyle(.secondary)

        Divider()

        sliderRow(title: "去色带（Deband）", value: $deband, range: 0...100, step: 1,
                  valueText: String(Int(deband.rounded())) + "%", accessibility: "去色带强度")
        Text("0 关闭；只把与邻域差很小的量化阶梯向邻域均值混合，保留文字硬边与真实轮廓。所有滤镜与 FSR/Anime4K 路径均生效。")
            .font(.footnote).foregroundStyle(.secondary)

        if selectedFilter == .xbrz {
            Picker("xBRZ 平滑倍率", selection: $xbrzLevel) {
                Text("2x").tag(2)
                Text("4x（两次 2x 迭代）").tag(4)
            }
            .pickerStyle(.segmented)
            .accessibilityLabel("xBRZ 平滑倍率")
            Text("xBRZ 风格：按对角边角混合平滑像素画/低清立绘的锯齿；4x 对 2x 结果再迭代一次（大尺寸源会自动回落 2x 省显存）。")
                .font(.footnote).foregroundStyle(.secondary)
        }

        if selectedFilter == .anime4k {
            sliderRow(title: "Anime4K 边缘强度", value: $animeStrength, range: 0...100, step: 5,
                      valueText: String(Int(animeStrength.rounded())) + "%", accessibility: "Anime4K 边缘强度")
            Text("50 为默认；0 近似普通双线性，越高沿亮度梯度推采样越强（再经 RCAS 锐化）。非完整 CNN 版，适合动画风立绘与文字。")
                .font(.footnote).foregroundStyle(.secondary)
        }

        if selectedFilter.isNeural {
            Picker("神经超分性能保护", selection: $neuralDegradeMode) {
                ForEach(VGNeuralDegradeMode.allCases) { item in
                    Text(item.title).tag(item.rawValue)
                }
            }
            .pickerStyle(.menu)
            .frame(minHeight: 36)
            .accessibilityLabel("神经超分性能保护")
            Text((VGNeuralDegradeMode(rawValue: neuralDegradeMode) ?? .auto).detail)
                .font(.footnote).foregroundStyle(.secondary)
            Text("仅对 ArtCNN / k7 / CuNNy 风格生效：画面未变化时不重算 CNN；变化帧的 GPU 耗时超过预算、系统过热或可用内存不足时临时回落双三次并释放中间纹理，冷却后自动探测恢复。来源：ArtCNN 与 k7_modernAnime 为 MIT 移植并保留声明；CuNNy 风格为自写网络与自训练权重（上游 CuNNy 为 LGPL-3.0，未拷贝）。")
                .font(.footnote).foregroundStyle(.secondary)
        }
    }

    private func sliderRow(title: String, value: Binding<Double>, range: ClosedRange<Double>, step: Double,
                           valueText: String, accessibility: String) -> some View {
        VStack(alignment: .leading, spacing: 4) {
            HStack {
                Text(title)
                Spacer()
                Text(valueText).monospacedDigit().foregroundStyle(.secondary)
            }
            Slider(value: value, in: range, step: step)
                .accessibilityLabel(accessibility)
        }
    }

    // MARK: - 字体（字形回退方案）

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
            Text("MS Gothic 与 MS Mincho 会映射到 iOS 日文字体；中文字体映射只影响外置字形光栅，游戏内字体选择优先。每游戏可在游戏详情页单独覆盖字体方案。")
        }
    }

    // MARK: - 外置编码与字体文件（全局兜底）

    private var assistSection: some View {
        Section {
            assistEncodingBox
            Divider()
            assistFontFileBox
            Divider()
            Text("当前全局兜底：" + globalStatusText)
                .font(.footnote)
                .foregroundStyle(.secondary)
                .fixedSize(horizontal: false, vertical: true)
            Divider()
            fontStoreBox
        } header: {
            Text("外置编码与字体文件")
        } footer: {
            Text("全局兜底只对没有单独设置编码/字体文件的游戏生效；每游戏设置（游戏详情页 → 每游戏外置辅助）优先于这里。全部为启动前外置辅助，不修改游戏文件。")
        }
    }

    @ViewBuilder
    private var assistEncodingBox: some View {
        Picker("默认外置编码", selection: $defaultEncoding) {
            ForEach(VGTextEncodingAssist.allCases) { item in
                Text(item.title).tag(item.rawValue)
            }
        }
        .pickerStyle(.menu)
        .frame(minHeight: 36)
        .accessibilityLabel("默认外置文本编码（全局兜底）")
        Text(selectedDefaultEncoding.detail).font(.footnote).foregroundStyle(.secondary)
    }

    @ViewBuilder
    private var assistFontFileBox: some View {
        VStack(alignment: .leading, spacing: 8) {
            Text("默认外置字体文件（可选）")
                .font(.footnote.weight(.semibold))
            if let name = globalFontDisplayName {
                Text("已选择：" + name)
                    .font(.footnote.weight(.semibold))
                    .lineLimit(2)
                    .truncationMode(.middle)
            } else if globalFontStale {
                Text("原字体文件缺失或无效，已忽略；请重新选择。")
                    .font(.footnote).foregroundStyle(.orange)
            } else {
                Text("未选择：不向引擎传递 VGEMU_FONT_FILE。")
                    .font(.footnote).foregroundStyle(.secondary)
            }
            HStack(spacing: 10) {
                Button {
                    showGlobalFontImporter = true
                } label: {
                    Label(globalFontDisplayName == nil ? "选择字体文件" : "更换字体文件", systemImage: "folder")
                        .frame(minHeight: 44)
                }
                .buttonStyle(.bordered)
                .accessibilityLabel("选择全局外置字体文件")
                if globalFontDisplayName != nil || globalFontStale {
                    Button(role: .destructive) {
                        clearGlobalFontFile()
                    } label: {
                        Label("清除", systemImage: "trash")
                            .frame(minHeight: 44)
                    }
                    .buttonStyle(.bordered)
                    .accessibilityLabel("清除全局外置字体文件")
                }
            }
            if let error = globalFontError {
                Text(error)
                    .font(.footnote).foregroundStyle(.red)
                    .fixedSize(horizontal: false, vertical: true)
            }
            Text("支持 TTF / OTF / TTC，1 字节至 32 MB；只复制到 App 文档目录 FontAssist/，不写入游戏目录。启动前经 VGEMU_FONT_FILE 作为最低优先级兜底；单游戏设置优先于全局兜底，游戏内显式字体与 vgemu_config.json 始终优先。")
                .font(.footnote).foregroundStyle(.secondary)
                .fixedSize(horizontal: false, vertical: true)
        }
    }

    @ViewBuilder
    private var fontStoreBox: some View {
        VStack(alignment: .leading, spacing: 6) {
            Text("外置字体副本")
                .font(.footnote.weight(.semibold))
            if fontStoreFiles.isEmpty {
                Text("Documents/FontAssist/ 中暂无字体副本。")
                    .font(.footnote).foregroundStyle(.secondary)
            } else {
                ForEach(fontStoreFiles) { file in
                    HStack(spacing: 8) {
                        Text(file.name)
                            .font(.footnote)
                            .lineLimit(1)
                            .truncationMode(.middle)
                        Spacer()
                        Text(file.isValid ? file.sizeText : "无效文件")
                            .font(.caption)
                            .foregroundStyle(file.isValid ? Color.secondary : Color.red)
                            .monospacedDigit()
                    }
                    .accessibilityElement(children: .combine)
                    .accessibilityLabel("字体副本 " + file.name + "，" + (file.isValid ? file.sizeText : "无效文件"))
                }
                let totalBytes = fontStoreFiles.reduce(0) { $0 + $1.byteCount }
                Text("共 " + String(fontStoreFiles.count) + " 个副本，占用 " + VGFontFileStore.bytesText(totalBytes) + "；仅保存在 App 文档目录，不写入游戏目录。")
                    .font(.footnote).foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
                Button {
                    cleanupUnreferencedFonts()
                } label: {
                    Label("清理未使用的副本", systemImage: "trash")
                        .frame(minHeight: 44)
                }
                .buttonStyle(.bordered)
                .accessibilityLabel("清理未使用的字体副本")
            }
            if let message = cleanupMessage {
                Text(message)
                    .font(.footnote).foregroundStyle(.secondary)
            }
        }
    }

    // MARK: - Audio / text / launch / input / diagnostics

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
            Text("仅作为没有单独选择过的游戏的默认启动方式。详情页可以为单个游戏选择汉化补丁或原版资源，并设置每游戏的文本编码/字体外置辅助（启动前经环境变量交给核心，或由 iOS 字形层作回退兜底）；游戏内补丁、编码与字体设置始终优先。")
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

    // R9 兼容运行时（J-01）：JIT 状态探测 + 启用指引 + 样本列表；原生引擎优先，兼容运行时备用
    private var compatRuntimeSection: some View {
        Section {
            NavigationLink {
                CompatRuntimeView()
            } label: {
                Label("兼容运行时（JIT 状态与指引）", systemImage: "cpu")
            }
            .accessibilityLabel("打开兼容运行时状态与指引")
            Text("原生引擎优先，兼容运行时备用。查看本机 JIT 状态探测、各路线启用指引与样本兼容列表；启用开关默认关闭，只保存偏好，不启动 JIT。")
                .font(.footnote).foregroundStyle(.secondary)
        } header: {
            Text("兼容运行时")
        } footer: {
            Text("Moonreel 的日常游戏由原生引擎完成，不需要 JIT；兼容运行时目前仍为原型与评估阶段，尚未接入启动流程。")
        }
    }

    // R9 工具箱（F-03/F-06/F-08/F-09/F-15）：存档管理 / 手柄与快捷存读档 / 截图管理 / 问题报告 / VNDB 元数据
    private var toolsSection: some View {
        Section {
            NavigationLink {
                SaveManagerHomeView()
            } label: {
                Label("存档管理（备份 / 存档集 / 导出导入）", systemImage: "archivebox")
            }
            .accessibilityLabel("打开存档管理")

            NavigationLink {
                GamepadSettingsView()
            } label: {
                Label("手柄与快捷存读档", systemImage: "gamecontroller")
            }
            .accessibilityLabel("打开手柄与快捷存读档设置")

            NavigationLink {
                ScreenshotGalleryView()
            } label: {
                Label("截图管理", systemImage: "photo.stack")
            }
            .accessibilityLabel("打开截图管理")

            NavigationLink {
                ReportIssueView()
            } label: {
                Label("问题报告（诊断打包）", systemImage: "exclamationmark.bubble")
            }
            .accessibilityLabel("打开问题报告")

            NavigationLink {
                MetadataGameListView()
            } label: {
                Label("VNDB 元数据（按游戏）", systemImage: "book.closed")
            }
            .accessibilityLabel("打开 VNDB 元数据")

            // R10-18：VNDB 之外的元数据源评估、CC0 数据集导入与汉化补丁管理（纯本机）
            NavigationLink {
                MetadataSourcesHomeView()
            } label: {
                Label("元数据源与外部资料（CC0 评估）", systemImage: "books.vertical")
            }
            .accessibilityLabel("打开元数据源与外部资料")

            NavigationLink {
                PatchManagerHomeView()
            } label: {
                Label("汉化补丁管理（发现 / 启用 / 顺序）", systemImage: "puzzlepiece.extension")
            }
            .accessibilityLabel("打开汉化补丁管理")

            // R10-17：E-mote / Live2D 动态立绘资产只读识别（不渲染、不链接专有 SDK）
            NavigationLink {
                MotionAssetHomeView()
            } label: {
                Label("动态立绘识别（E-mote / Live2D）", systemImage: "theatermasks")
            }
            .accessibilityLabel("打开动态立绘识别")
        } header: {
            Text("工具箱")
        } footer: {
            Text("全部为本机外置辅助工具：备份与报告只写 Moonreel 自己的 Documents 目录，游戏内与游戏自带设置始终优先；VNDB 联网查询只在你手动点按搜索时发送搜索词。元数据源评估、补丁管理清单、动态立绘识别均只读或只写本机。")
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
            Text("查看 App 版本与构建、最近启动和引擎面包屑、每游戏与全局外置辅助记录、字体副本占用，并可导出 VGLog 文本。")
                .font(.footnote).foregroundStyle(.secondary)
        } header: {
            Text("诊断")
        } footer: {
            Text("日志只保存在本机 Documents/vgemu.log；导出与分享由你主动发起。")
        }
    }

    // MARK: - 外置字体文件操作

    private func refreshFontStore() {
        fontStoreFiles = VGFontFileStore.storedFiles()
    }

    private func handleGlobalFontImport(_ result: Result<[URL], Error>) {
        switch result {
        case .success(let urls):
            guard let url = urls.first else { return }
            let outcome = VGFontFileStore.importFont(from: url, forRoot: VGFontFileStore.globalRootKey)
            if let path = outcome.path {
                VGPerGameAssist.setDefaultFontFilePath(path)
                defaultFontFile = path
                globalFontError = nil
                cleanupMessage = nil
                refreshFontStore()
            } else {
                let message = outcome.error ?? "字体文件导入失败"
                globalFontError = message
                VGLog.write("game.assist.fontfile.fail scope=global reason=\(message)")
            }
        case .failure(let error):
            let message = ChineseError.map(error)
            globalFontError = "选择字体文件失败：" + message
            VGLog.write("game.assist.fontfile.fail scope=global reason=\(message)")
        }
    }

    private func clearGlobalFontFile() {
        VGPerGameAssist.setDefaultFontFilePath(nil)
        defaultFontFile = ""
        globalFontError = nil
        cleanupMessage = nil
        refreshFontStore()
    }

    private func cleanupUnreferencedFonts() {
        let removed = VGPerGameAssist.cleanupUnreferencedFontFiles()
        cleanupMessage = removed > 0 ? "已清理 " + String(removed) + " 个未使用的字体副本。" : "没有未使用的字体副本。"
        refreshFontStore()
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
