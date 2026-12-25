// Moonreel iOS — 游戏设置（暖色卡片/胶囊风格，长按游戏卡片进入）与「修改显示标题」「导入游戏文件夹」引导
// 全部为外置辅助：游戏内/游戏自带设置优先，不写游戏目录；仅影响 Moonreel 的显示与启动辅助。
import SwiftUI
import UIKit
import UniformTypeIdentifiers

private let moonreelAccent = Color(red: 0.74, green: 0.34, blue: 0.25)
private let moonreelInk = Color(red: 0.27, green: 0.17, blue: 0.12)
private let moonreelPaper = Color(red: 0.99, green: 0.96, blue: 0.91)
private let moonreelWarm = Color(red: 1.0, green: 0.90, blue: 0.78)

struct GameSettingsView: View {
    let game: LibraryItem
    @Environment(\.dismiss) private var dismiss

    @State private var encodingAssist: VGTextEncodingAssist
    @State private var fontAssist: VGFontAssist
    @State private var fontFile: String?
    @State private var fontMessage: String?
    @State private var showFontImporter = false
    @State private var useCn: Bool

    @AppStorage(VGSettingsKey.glyphSmoothing) private var glyphSmoothing: Int = VGGlyphSmoothing.followGame.rawValue
    @AppStorage(VGSettingsKey.displayScaleMode) private var displayScaleMode: Int = VGDisplayScaleMode.fit.rawValue
    @AppStorage(VGSettingsKey.customScalePercent) private var customScalePercent: Double = 100
    @AppStorage(VGSettingsKey.superResolution) private var superResolution: Bool = false
    @AppStorage(VGSettingsKey.scaleFilter) private var scaleFilter: Int = VGScaleFilter.auto.rawValue

    init(game: LibraryItem) {
        self.game = game
        _encodingAssist = State(initialValue: VGPerGameAssist.encoding(for: game.root))
        _fontAssist = State(initialValue: VGPerGameAssist.font(for: game.root))
        _fontFile = State(initialValue: VGPerGameAssist.validFontFilePath(for: game.root))
        _useCn = State(initialValue: GameLaunchMode.useCn(for: game.root))
    }

    private var fontFileName: String? {
        guard let path = fontFile, !path.isEmpty else { return nil }
        return VGFontFileStore.displayName(forPath: path)
    }

    private var selectedScaleMode: VGDisplayScaleMode { VGDisplayScaleMode(rawValue: displayScaleMode) ?? .fit }

    var body: some View {
        NavigationStack {
            Form {
                Section {
                    VStack(alignment: .leading, spacing: 10) {
                        HStack(spacing: 8) {
                            Image(systemName: "textformat").foregroundStyle(moonreelAccent)
                            Text(game.title).font(.subheadline.weight(.semibold)).foregroundStyle(moonreelInk).lineLimit(1)
                            Spacer()
                            Text(game.engineName).font(.caption2.weight(.semibold)).foregroundStyle(moonreelAccent)
                        }
                        Text("「……また、次の夏に会おう。」").font(.body).foregroundStyle(moonreelInk)
                        Text("「……下一个夏天，我们再见面吧。」").font(.body).foregroundStyle(moonreelInk)
                    }
                    .padding(14)
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .background(
                        LinearGradient(colors: [moonreelWarm, Color(red: 0.98, green: 0.86, blue: 0.76)],
                                       startPoint: .topLeading, endPoint: .bottomTrailing),
                        in: RoundedRectangle(cornerRadius: 14)
                    )
                } header: {
                    Text("字形预览")
                } footer: {
                    Text("仅作字形示意；实际显示由引擎文本与外置字体方案共同决定，游戏内显式字体始终优先。")
                }

                Section {
                    LabeledContent("已选字体", value: fontFileName ?? "跟随游戏")
                    Button {
                        showFontImporter = true
                    } label: {
                        Label("选择字体文件…", systemImage: "folder.badge.plus")
                    }
                    if fontFile != nil {
                        Button(role: .destructive) {
                            VGPerGameAssist.setFontFilePath(nil, for: game.root)
                            fontFile = nil
                            fontMessage = nil
                        } label: {
                            Label("清除已选字体", systemImage: "xmark.circle")
                        }
                    }
                    if let message = fontMessage {
                        Text(message).font(.caption).foregroundStyle(moonreelAccent)
                    }
                    Picker("字体映射", selection: $fontAssist) {
                        ForEach(VGFontAssist.allCases) { item in
                            Text(item.title).tag(item)
                        }
                    }
                    .onChange(of: fontAssist) { value in
                        VGPerGameAssist.setFont(value, for: game.root)
                    }
                    Picker("字形平滑", selection: $glyphSmoothing) {
                        ForEach(VGGlyphSmoothing.allCases) { item in
                            Text(item.title).tag(item.rawValue)
                        }
                    }
                    .onChange(of: glyphSmoothing) { _ in VGSettings.notifyChange() }
                } header: {
                    Text("字体与字形")
                } footer: {
                    Text("TTF / OTF / TTC 只复制到 Moonreel 的 Documents/FontAssist/，不会写入游戏目录；作为字形回退与启动前外置辅助，游戏内或补丁自带字体优先。")
                }

                Section {
                    LabeledContent("引擎", value: game.engineName)
                    LabeledContent("主程序", value: "Moonreel 原生引擎")
                    Picker("文本编码", selection: $encodingAssist) {
                        ForEach(VGTextEncodingAssist.allCases) { item in
                            Text(item.title).tag(item)
                        }
                    }
                    .onChange(of: encodingAssist) { value in
                        VGPerGameAssist.setEncoding(value, for: game.root)
                    }
                    Toggle("优先使用汉化脚本", isOn: $useCn)
                        .onChange(of: useCn) { value in
                            GameLaunchMode.setUseCn(value, for: game.root)
                            VGSettings.notifyChange()
                        }
                    LabeledContent("存档", value: "由引擎管理（通常在游戏目录内）")
                    Text("编码/字体只是外置兜底，游戏自带汉化与字体始终优先。Moonreel 使用原生引擎重写，不运行 Windows exe，因此没有光盘镜像或「运行其他程序」入口。")
                        .font(.caption2).foregroundStyle(.secondary)
                } header: {
                    Text("启动与运行")
                }

                Section {
                    Picker("缩放", selection: $displayScaleMode) {
                        ForEach(VGDisplayScaleMode.allCases) { item in
                            Text(item.title).tag(item.rawValue)
                        }
                    }
                    .onChange(of: displayScaleMode) { _ in VGSettings.notifyChange() }
                    if selectedScaleMode == .custom {
                        VStack(alignment: .leading, spacing: 4) {
                            Text("自定义缩放：\(Int(customScalePercent))%").font(.caption).foregroundStyle(.secondary)
                            Slider(value: $customScalePercent, in: 50...200, step: 5) { Text("自定义缩放") }
                                .onChange(of: customScalePercent) { _ in VGSettings.notifyChange() }
                        }
                    }
                    Picker("缩放滤镜", selection: $scaleFilter) {
                        ForEach(VGScaleFilter.allCases) { item in
                            Text(item.title).tag(item.rawValue)
                        }
                    }
                    .onChange(of: scaleFilter) { _ in VGSettings.notifyChange() }
                    Toggle("超分辨率辅助", isOn: $superResolution)
                        .onChange(of: superResolution) { _ in VGSettings.notifyChange() }
                    Text("缩放/滤镜为全局外置画面设置（与「设置 → 画面」共用），调整后即时生效，不改游戏内设置。")
                        .font(.caption2).foregroundStyle(.secondary)
                } header: {
                    Text("画面与滤镜")
                }

                // R9 工具箱（F-03/F-06/F-15）：本游戏的存档管理、VNDB 元数据与截图画廊（外置辅助，不写游戏目录）
                Section {
                    NavigationLink {
                        GameSaveView(game: VGToolGame(title: game.title, root: game.root, engine: game.engine))
                    } label: {
                        Label("存档管理…", systemImage: "archivebox")
                    }
                    .accessibilityLabel("打开本游戏的存档管理")

                    NavigationLink {
                        VNDBMetadataView(game: VGToolGame(title: game.title, root: game.root, engine: game.engine))
                    } label: {
                        Label("VNDB 元数据…", systemImage: "book.closed")
                    }
                    .accessibilityLabel("打开本游戏的 VNDB 元数据")

                    // R10-17 / R10-18：外部元数据（CC0 数据集）、汉化补丁管理、动态立绘只读识别
                    NavigationLink {
                        ExternalMetadataGameView(game: VGToolGame(title: game.title, root: game.root, engine: game.engine))
                    } label: {
                        Label("外部元数据（CC0 数据集）…", systemImage: "books.vertical")
                    }
                    .accessibilityLabel("打开本游戏的外部元数据")

                    NavigationLink {
                        PatchManagerGameView(game: VGToolGame(title: game.title, root: game.root, engine: game.engine))
                    } label: {
                        Label("汉化补丁管理…", systemImage: "puzzlepiece.extension")
                    }
                    .accessibilityLabel("打开本游戏的汉化补丁管理")

                    NavigationLink {
                        MotionAssetGameView(game: VGToolGame(title: game.title, root: game.root, engine: game.engine))
                    } label: {
                        Label("动态立绘识别（只读）…", systemImage: "theatermasks")
                    }
                    .accessibilityLabel("打开本游戏的动态立绘识别")

                    NavigationLink {
                        ScreenshotGalleryView()
                    } label: {
                        Label("截图管理…", systemImage: "photo.stack")
                    }
                    .accessibilityLabel("打开截图管理")

                    NavigationLink {
                        GamepadSettingsView()
                    } label: {
                        Label("手柄与快捷存读档…", systemImage: "gamecontroller")
                    }
                    .accessibilityLabel("打开手柄与快捷存读档设置")
                } header: {
                    Text("工具与资料")
                } footer: {
                    Text("存档管理与元数据只是外置辅助：备份写到 Documents/SaveBackups/，元数据保存在本机 UserDefaults，都不会写入游戏目录；恢复存档时才会写回并先自动备份当前存档。")
                }

                Section {
                    Button(role: .destructive) {
                        resetGameDefaults()
                    } label: {
                        Label("重置本游戏外置设置", systemImage: "arrow.counterclockwise")
                    }
                    Button {
                        dismiss()
                    } label: {
                        Label("完成", systemImage: "checkmark")
                    }
                } footer: {
                    Text("游戏目录：\(game.root)\n「重置」只清除此游戏的编码、字体、显示标题/封面与启动方式覆盖，不影响游戏目录与全局画面设置。")
                }
            }
            .tint(moonreelAccent)
            .navigationTitle("游戏设置")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) { Button("关闭") { dismiss() } }
            }
            .sheet(isPresented: $showFontImporter) {
                ImportDocumentPicker(contentTypes: [.data], allowsMultipleSelection: false, asCopy: true,
                                     onPick: { urls in
                                         showFontImporter = false
                                         guard let url = urls.first else { return }
                                         let outcome = VGFontFileStore.importFont(from: url, forRoot: game.root)
                                         if let path = outcome.path {
                                             VGPerGameAssist.setFontFilePath(path, for: game.root)
                                             fontFile = path
                                             fontMessage = nil
                                         } else {
                                             fontMessage = outcome.error ?? "字体文件导入失败"
                                         }
                                     },
                                     onCancel: { showFontImporter = false })
            }
        }
    }

    private func resetGameDefaults() {
        VGPerGameAssist.setEncoding(.followGame, for: game.root)
        VGPerGameAssist.setFont(.followGame, for: game.root)
        VGPerGameAssist.setFontFilePath(nil, for: game.root)
        VGPerGameAssist.setCustomTitle(nil, for: game.root)
        VGPerGameAssist.setCoverHidden(false, for: game.root)
        GameLaunchMode.clearOverride(for: game.root)
        encodingAssist = .followGame
        fontAssist = .followGame
        fontFile = nil
        fontMessage = nil
        useCn = GameLaunchMode.useCn(for: game.root)
        VGSettings.notifyChange()
    }
}

struct EditTitleView: View {
    let game: LibraryItem
    let onSaved: (String?) -> Void
    @Environment(\.dismiss) private var dismiss
    @State private var text: String

    init(game: LibraryItem, onSaved: @escaping (String?) -> Void) {
        self.game = game
        self.onSaved = onSaved
        _text = State(initialValue: VGPerGameAssist.customTitle(for: game.root) ?? game.title)
    }

    var body: some View {
        NavigationStack {
            Form {
                Section {
                    TextField("游戏标题", text: $text)
                        .textInputAutocapitalization(.never)
                        .autocorrectionDisabled()
                } header: {
                    Text("显示标题")
                } footer: {
                    Text("只改变 Moonreel 游戏库里显示的名字，不会重命名游戏文件或文件夹。")
                }
                Section {
                    Button(role: .destructive) {
                        onSaved(nil)
                        dismiss()
                    } label: {
                        Label("恢复默认标题", systemImage: "arrow.counterclockwise")
                    }
                }
            }
            .tint(moonreelAccent)
            .navigationTitle("修改显示标题")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) { Button("取消") { dismiss() } }
                ToolbarItem(placement: .confirmationAction) {
                    Button("保存") {
                        let trimmed = text.trimmingCharacters(in: .whitespacesAndNewlines)
                        onSaved(trimmed.isEmpty ? nil : trimmed)
                        dismiss()
                    }
                }
            }
        }
    }
}

struct FolderImportGuideView: View {
    let onContinue: () -> Void
    let onCancel: () -> Void
    @Environment(\.dismiss) private var dismiss

    var body: some View {
        NavigationStack {
            ScrollView {
                VStack(alignment: .leading, spacing: 16) {
                    HStack(spacing: 12) {
                        Image(systemName: "folder.badge.plus")
                            .font(.title2)
                            .foregroundStyle(moonreelAccent)
                        Text("从「文件」添加游戏文件夹")
                            .font(.title3.weight(.bold))
                            .foregroundStyle(moonreelInk)
                    }
                    .padding(.top, 6)

                    VStack(alignment: .leading, spacing: 8) {
                        Text("怎么选").font(.subheadline.weight(.semibold)).foregroundStyle(moonreelInk)
                        Text("· 进入游戏文件夹（能看到 data.xp3、script.bin 等文件）后点右上角「打开」；\n· 也可以直接选择上层文件夹（例如 galgame），Moonreel 会在最多 3 层内自动查找可识别的游戏目录并批量加入。")
                            .font(.footnote)
                            .foregroundStyle(.secondary)
                            .fixedSize(horizontal: false, vertical: true)
                    }
                    .padding(14)
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .background(Color.white.opacity(0.75), in: RoundedRectangle(cornerRadius: 14))

                    VStack(alignment: .leading, spacing: 8) {
                        Label("LiveContainer 用户请看这里", systemImage: "exclamationmark.triangle.fill")
                            .font(.subheadline.weight(.semibold))
                            .foregroundStyle(moonreelAccent)
                        Text("请先回到 LiveContainer，长按 Moonreel 图标并进入它的设置，启用「使用 LiveContainer 的包名」，然后再重新打开 Moonreel。未启用时，系统文件选择器里的「打开」可能没有任何反应。")
                            .font(.footnote)
                            .foregroundStyle(moonreelInk)
                            .fixedSize(horizontal: false, vertical: true)
                    }
                    .padding(14)
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .background(moonreelWarm, in: RoundedRectangle(cornerRadius: 14))

                    Text("Moonreel 只会把选中的游戏文件夹复制到自己的 Documents/Library，不会修改原文件夹。")
                        .font(.caption2).foregroundStyle(.secondary)

                    Button {
                        dismiss()
                        onContinue()
                    } label: {
                        Label("选择游戏文件夹", systemImage: "folder")
                            .font(.subheadline.weight(.semibold))
                            .foregroundStyle(.white)
                            .frame(maxWidth: .infinity, minHeight: 48)
                            .background(moonreelAccent, in: Capsule())
                    }
                    .buttonStyle(.plain)
                    .padding(.top, 6)

                    Button("取消") {
                        dismiss()
                        onCancel()
                    }
                    .font(.subheadline)
                    .foregroundStyle(.secondary)
                    .frame(maxWidth: .infinity, minHeight: 44)
                }
                .padding(22)
            }
            .background(moonreelPaper.ignoresSafeArea())
            .navigationTitle("添加游戏文件夹")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button("关闭") { dismiss(); onCancel() }
                }
            }
        }
    }
}
