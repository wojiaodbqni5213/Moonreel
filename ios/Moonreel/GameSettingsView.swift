// Moonreel iOS — 每游戏设置（参考 Hitode 的「此游戏的设置…」）与长按菜单辅助视图
// 说明：全部为外置辅助（游戏内/游戏自带设置优先，不写游戏目录）。只改游戏库显示与启动辅助。
import SwiftUI
import UIKit
import UniformTypeIdentifiers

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
    private var selectedFilter: VGScaleFilter { VGScaleFilter(rawValue: scaleFilter) ?? .auto }

    var body: some View {
        NavigationStack {
            Form {
                Section {
                    VStack(alignment: .leading, spacing: 8) {
                        Text("字体预览").font(.caption.weight(.semibold)).foregroundStyle(.secondary)
                        sampleRow("MS Gothic", "「……また、夏が来るね」")
                        sampleRow("MS 明朝", "「……夏が来るね、きっと。」")
                        sampleRow("中文字体", "「……夏天又要来了。」")
                    }
                    .padding(.vertical, 4)
                } header: {
                    Text("预览")
                } footer: {
                    Text("预览仅为示意；实际字形由引擎文本与下方外置字体方案润色（游戏内显式字体始终优先）。")
                }

                Section {
                    if let name = fontFileName {
                        LabeledContent("当前字体文件", value: name)
                    } else {
                        LabeledContent("当前字体文件", value: "未设置")
                    }
                    Button {
                        showFontImporter = true
                    } label: {
                        Label("导入字体文件…", systemImage: "folder.badge.plus")
                    }
                    if fontFile != nil {
                        Button(role: .destructive) {
                            VGPerGameAssist.setFontFilePath(nil, for: game.root)
                            fontFile = nil
                            fontMessage = nil
                        } label: {
                            Label("移除字体文件", systemImage: "trash")
                        }
                    }
                    if let message = fontMessage {
                        Text(message).font(.caption).foregroundStyle(.red)
                    }
                    Picker("字体方案", selection: $fontAssist) {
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
                    Text("字体文件")
                } footer: {
                    Text("导入的 TTF / OTF / TTC 只复制到 App 文档目录 FontAssist/，不写入游戏目录；作为 iOS 字形回退与启动前辅助，游戏内/游戏自带字体优先。")
                }

                Section {
                    LabeledContent("引擎", value: game.engineName)
                    LabeledContent("主程序", value: "原生引擎（不运行 Windows exe）")
                    Picker("文本编码", selection: $encodingAssist) {
                        ForEach(VGTextEncodingAssist.allCases) { item in
                            Text(item.title).tag(item)
                        }
                    }
                    .onChange(of: encodingAssist) { value in
                        VGPerGameAssist.setEncoding(value, for: game.root)
                    }
                    Toggle("汉化优先（关闭则原版）", isOn: $useCn)
                        .onChange(of: useCn) { value in
                            GameLaunchMode.setUseCn(value, for: game.root)
                            VGSettings.notifyChange()
                        }
                    LabeledContent("存档", value: "由引擎管理（通常位于游戏目录 savedata）")
                    Text("在线编码/字体仅作为外置兜底；游戏自带的汉化补丁与字体总是优先。光盘镜像、运行其他 exe 等 Windows 兼容层能力 Moonreel 原生引擎不适用。")
                        .font(.caption2).foregroundStyle(.secondary)
                } header: {
                    Text("运行")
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
                    Text("这些为全局外置画面设置（与「设置 → 画面」共用）；修改后实时生效，不改变游戏内设置。")
                        .font(.caption2).foregroundStyle(.secondary)
                } header: {
                    Text("画面")
                }

                Section {
                    Button(role: .destructive) {
                        resetGameDefaults()
                    } label: {
                        Label("恢复此游戏的默认设置", systemImage: "arrow.counterclockwise")
                    }
                    Button {
                        dismiss()
                    } label: {
                        Label("完成", systemImage: "checkmark")
                    }
                } footer: {
                    Text("游戏目录：\(game.root)\n「恢复默认」只清除此游戏的编码、字体、标题/封面显示与启动模式覆盖，不改动游戏目录与全局画面设置。")
                }
            }
            .navigationTitle("此游戏的设置")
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

    private func sampleRow(_ label: String, _ sample: String) -> some View {
        HStack(alignment: .firstTextBaseline, spacing: 12) {
            Text(label).font(.caption2).foregroundStyle(.secondary).frame(width: 72, alignment: .leading)
            Text(sample).font(.body).lineLimit(1).minimumScaleFactor(0.7)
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
                    Text("编辑标题")
                } footer: {
                    Text("仅修改游戏库中显示的标题，不改游戏文件名或游戏目录。")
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
            .navigationTitle("编辑标题")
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
            VStack(alignment: .leading, spacing: 14) {
                Label("选择游戏文件夹", systemImage: "folder.badge.plus")
                    .font(.title3.weight(.semibold))
                Text("在「文件」里进入游戏文件夹（能看到 data.xp3 / script.bin 等文件），点右上角「打开」；也可以直接选择上层文件夹（如 galgame），Moonreel 会自动递归查找其中可识别的游戏目录（类似批量导入）。")
                    .font(.footnote)
                Text("LiveContainer 用户请先返回 LiveContainer，长按 Moonreel → 设置，打开「使用 LiveContainer 的包名」，再重新启动 Moonreel，否则可能在「文件」里点「打开」后没有反应。")
                    .font(.footnote.weight(.semibold))
                    .foregroundStyle(Color(red: 0.62, green: 0.28, blue: 0.20))
                Text("导入只会把游戏文件夹复制进 Moonreel 的 Documents/Library，不会修改原文件夹；选中的目录若本身不是游戏，会在最多 3 层内查找游戏目录。")
                    .font(.caption2).foregroundStyle(.secondary)
                Spacer()
                Button {
                    dismiss()
                    onContinue()
                } label: {
                    Label("打开「文件」选择文件夹", systemImage: "folder")
                        .frame(maxWidth: .infinity, minHeight: 44)
                }
                .buttonStyle(.borderedProminent)
                Button("取消") {
                    dismiss()
                    onCancel()
                }
                .frame(maxWidth: .infinity, minHeight: 44)
            }
            .padding(22)
            .navigationTitle("导入文件夹")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button("关闭") { dismiss(); onCancel() }
                }
            }
        }
    }
}
