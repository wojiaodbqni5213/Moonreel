// Moonreel iOS — R10-18 元数据源评估与 CC0 数据集界面（VNDB 之外的补充源；纯本地，不联网）
// 暖色 Moonreel 风格；导入的数据集复制到 Documents/Metadata/Imported/，关联记录存 UserDefaults，不改游戏目录。
import SwiftUI
import UniformTypeIdentifiers

/// 全局入口：数据源评估摘要 → 导入 CC0 数据集 → 选择游戏查看候选匹配 / 手动关联
struct MetadataSourcesHomeView: View {
    @State private var games: [VGToolGame] = []
    @State private var loaded: [VGExternalDatasetStore.Loaded] = []
    @State private var showImporter = false
    @State private var busyText: String?
    @State private var notice: String?
    @State private var errorText: String?

    private static let importTypes: [UTType] = {
        var types: [UTType] = [.data]
        types.insert(.json, at: 0)
        return types
    }()

    var body: some View {
        List {
            catalogSection
            datasetSection
            gamesSection
        }
        .tint(VGToolPalette.accent)
        .navigationTitle("元数据源与补丁参考")
        .navigationBarTitleDisplayMode(.inline)
        .onAppear { reload() }
        .sheet(isPresented: $showImporter) {
            ImportDocumentPicker(contentTypes: Self.importTypes, allowsMultipleSelection: false, asCopy: true,
                                 onPick: { urls in
                                     showImporter = false
                                     if let url = urls.first { startImport(url) }
                                 },
                                 onCancel: { showImporter = false })
        }
    }

    // MARK: - 分区

    private var catalogSection: some View {
        Section {
            ForEach(VGMetaSourceCatalog.all) { src in
                VStack(alignment: .leading, spacing: 4) {
                    HStack(spacing: 6) {
                        Text(src.name)
                            .font(.footnote.weight(.semibold))
                            .foregroundStyle(VGToolPalette.ink)
                        Spacer(minLength: 4)
                        VGMetaLicenseBadge(kind: src.licenseKind)
                    }
                    Text("覆盖：" + src.coverage)
                        .font(.caption)
                        .foregroundStyle(VGToolPalette.ink)
                        .fixedSize(horizontal: false, vertical: true)
                    Text("许可：" + src.license)
                        .font(.caption2)
                        .foregroundStyle(.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                    Text("访问：" + src.access)
                        .font(.caption2)
                        .foregroundStyle(.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                    Text("结论：" + src.verdict)
                        .font(.caption2.weight(.semibold))
                        .foregroundStyle(VGToolPalette.accentDeep)
                        .fixedSize(horizontal: false, vertical: true)
                    if let url = URL(string: src.urlString) {
                        Link(destination: url) {
                            Label("打开来源页面（浏览器）", systemImage: "safari")
                                .font(.caption.weight(.semibold))
                                .frame(minHeight: 32)
                        }
                    }
                }
                .padding(.vertical, 2)
            }
        } header: {
            Text("数据源评估（2026-12-23；VNDB 条款 2026-12-26 复核）")
        } footer: {
            Text("结论摘要：VNDB 继续做书目元数据主源；shinki-metadata 是唯一确认 CC0 的 galgame 相关源，但内容是兼容性报告 / 核心目录 / 预设 / 补丁目录（按 VNDB 编号绑定），不是书名封面类元数据；其余源许可均非 CC0。本页只展示评估结论，不会自动抓取任何站点。")
        }
    }

    private var datasetSection: some View {
        Section {
            if busyText != nil || notice != nil || errorText != nil {
                if let text = busyText {
                    HStack(spacing: 10) {
                        ProgressView()
                        Text(text).font(.footnote).foregroundStyle(VGToolPalette.ink)
                    }
                }
                if let text = notice {
                    Label(text, systemImage: "checkmark.circle.fill")
                        .font(.footnote)
                        .foregroundStyle(Color(red: 0.22, green: 0.48, blue: 0.26))
                        .fixedSize(horizontal: false, vertical: true)
                }
                if let text = errorText {
                    Label(text, systemImage: "exclamationmark.triangle.fill")
                        .font(.footnote)
                        .foregroundStyle(Color.red.opacity(0.85))
                        .fixedSize(horizontal: false, vertical: true)
                }
            }
            Button {
                showImporter = true
            } label: {
                Label("导入 CC0 数据集（.json）…", systemImage: "square.and.arrow.down")
                    .font(.footnote.weight(.semibold))
                    .frame(minHeight: 44)
            }
            .buttonStyle(.bordered)
            .disabled(busyText != nil)
            .accessibilityLabel("导入 CC0 元数据集")

            ForEach(Array(loaded.enumerated()), id: \.offset) { pair in
                HStack(alignment: .top, spacing: 8) {
                    VStack(alignment: .leading, spacing: 3) {
                        Text(pair.element.dataset.sourceId + " · " + pair.element.dataset.version)
                            .font(.footnote.weight(.semibold))
                            .foregroundStyle(VGToolPalette.ink)
                            .lineLimit(1)
                        Text(String(pair.element.dataset.entries.count) + " 条 · " + pair.element.dataset.license)
                            .font(.caption2)
                            .foregroundStyle(.secondary)
                            .fixedSize(horizontal: false, vertical: true)
                        Text(pair.element.url.lastPathComponent)
                            .font(.caption2.monospaced())
                            .foregroundStyle(.secondary)
                            .lineLimit(1)
                            .truncationMode(.middle)
                    }
                    Spacer(minLength: 4)
                    Button(role: .destructive) {
                        removeDataset(pair.element)
                    } label: {
                        Image(systemName: "trash")
                            .font(.caption.weight(.semibold))
                            .frame(minWidth: 36, minHeight: 36)
                    }
                    .buttonStyle(.bordered)
                    .disabled(busyText != nil)
                    .accessibilityLabel("删除数据集 " + pair.element.label)
                }
            }

            HStack(alignment: .top, spacing: 8) {
                Image(systemName: "shippingbox.fill").font(.caption).foregroundStyle(VGToolPalette.accent)
                VStack(alignment: .leading, spacing: 2) {
                    Text("内置合成样例（" + String(VGExternalMetaDataset.builtinSample.entries.count) + " 条）")
                        .font(.caption.weight(.semibold))
                        .foregroundStyle(VGToolPalette.ink)
                    Text("Moonreel 自写 CC0 演示条目「" + (VGExternalMetaDataset.builtinSample.entries.first?.title ?? "") + "」，只用于验证候选匹配流程，不对应任何真实作品。")
                        .font(.caption2)
                        .foregroundStyle(.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                }
            }
        } header: {
            Text("已导入的 CC0 数据集")
        } footer: {
            Text("支持三种 JSON 外形：顶层条目数组；或对象内 entries / items / data 数组。每条至少含 title 或 id；可选 altTitles（或 alttitle / aliases）与任意其他字段（会作为补充字段展示）。根对象可带 sourceId / version / license / format 说明（约定 format = moonreel.meta.bundle.v1）。导入文件只复制到 Documents/Metadata/Imported/，不联网、不改游戏目录。")
        }
    }

    private var gamesSection: some View {
        Section {
            if games.isEmpty {
                Text("游戏库还是空的：导入游戏后再来查看候选匹配。")
                    .font(.footnote)
                    .foregroundStyle(.secondary)
            } else {
                ForEach(games) { game in
                    NavigationLink {
                        ExternalMetadataGameView(game: game)
                    } label: {
                        VStack(alignment: .leading, spacing: 3) {
                            Text(game.displayTitle)
                                .font(.subheadline.weight(.semibold))
                                .foregroundStyle(VGToolPalette.ink)
                                .lineLimit(1)
                            Text(game.engineName + " · " + VGExternalMetaStore.record(for: game.root).linkSummary)
                                .font(.caption)
                                .foregroundStyle(.secondary)
                                .lineLimit(1)
                                .truncationMode(.middle)
                        }
                        .frame(minHeight: 44, alignment: .leading)
                    }
                }
            }
        } header: {
            Text("按游戏查看候选匹配 / 手动关联")
        } footer: {
            Text("候选匹配只做保守判断：去掉括号标注、兼容字形折叠与小写后，标题完全相同（100 分）或其中一方包含另一方且长度不少于 4 个字符（70 分）。匹配不等于正确，关联前请自己核对。")
        }
    }

    // MARK: - 数据与操作

    private func reload() {
        games = VGToolbox.games()
        loaded = VGExternalDatasetStore.loaded()
    }

    private func startImport(_ url: URL) {
        notice = nil
        errorText = nil
        let displayName = url.lastPathComponent
        busyText = "正在导入 " + displayName + "…"
        DispatchQueue.global(qos: .userInitiated).async {
            let out = VGExternalDatasetStore.importFile(from: url)
            DispatchQueue.main.async {
                busyText = nil
                if let item = out.loaded {
                    notice = "已导入数据集「" + item.dataset.sourceId + "」：共 " + String(item.dataset.entries.count) + " 条，许可标注：" + item.dataset.license + "。"
                } else {
                    errorText = out.error ?? "导入失败"
                }
                reload()
            }
        }
    }

    private func removeDataset(_ item: VGExternalDatasetStore.Loaded) {
        notice = nil
        errorText = nil
        if let err = VGExternalDatasetStore.remove(item) {
            errorText = err
        } else {
            notice = "已删除数据集文件 " + item.url.lastPathComponent + "（已关联到游戏的记录不受影响）。"
        }
        reload()
    }
}

extension VGExternalMetaRecord {
    var linkSummary: String {
        if !title.isEmpty { return title + (externalId.isEmpty ? "" : "（" + externalId + "）") }
        if !externalId.isEmpty { return externalId }
        return "未关联"
    }
}

/// 单游戏外部元数据：候选匹配 / 手动关联 / 当前记录
struct ExternalMetadataGameView: View {
    let game: VGToolGame

    @State private var record: VGExternalMetaRecord
    @State private var datasets: [VGExternalMetaDataset] = []
    @State private var matches: [VGExternalMetaMatch] = []
    @State private var message: String?
    @State private var errorText: String?
    @State private var manualSource: String
    @State private var manualId: String
    @State private var manualTitle: String
    @State private var manualNote: String

    init(game: VGToolGame) {
        self.game = game
        let rec = VGExternalMetaStore.record(for: game.root)
        _record = State(initialValue: rec)
        _manualSource = State(initialValue: rec.sourceId)
        _manualId = State(initialValue: rec.externalId)
        _manualTitle = State(initialValue: rec.title)
        _manualNote = State(initialValue: rec.note)
    }

    var body: some View {
        Form {
            linkedSection
            candidatesSection
            manualSection
        }
        .tint(VGToolPalette.accent)
        .navigationTitle("外部元数据")
        .navigationBarTitleDisplayMode(.inline)
        .onAppear { reloadMatches() }
    }

    // MARK: - 分区

    @ViewBuilder
    private var linkedSection: some View {
        Section {
            if record.isEmpty {
                Text("还没有为这部游戏关联 VNDB 之外的外部资料。可以从下方候选里选一条，或手动填写来源与编号。")
                    .font(.footnote)
                    .foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            } else {
                if !record.title.isEmpty { LabeledContent("标题", value: record.title) }
                if !record.sourceId.isEmpty { LabeledContent("来源", value: record.sourceId) }
                if !record.externalId.isEmpty { LabeledContent("条目编号", value: record.externalId) }
                if !record.license.isEmpty {
                    Text("许可标注：" + record.license)
                        .font(.caption)
                        .foregroundStyle(.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                }
                ForEach(record.fields, id: \.key) { field in
                    LabeledContent(field.key, value: field.value)
                        .font(.caption)
                }
                if !record.note.isEmpty {
                    VStack(alignment: .leading, spacing: 4) {
                        Text("私人备注").font(.caption).foregroundStyle(.secondary)
                        Text(record.note)
                            .font(.caption)
                            .foregroundStyle(VGToolPalette.ink)
                            .fixedSize(horizontal: false, vertical: true)
                    }
                }
                if record.updatedAt > 0 {
                    Text("更新于 " + VGToolbox.dateTimeText(Date(timeIntervalSince1970: record.updatedAt)))
                        .font(.caption2)
                        .foregroundStyle(.secondary)
                }
                Button(role: .destructive) {
                    clearRecord()
                } label: {
                    Label("清除外部元数据关联", systemImage: "xmark.circle")
                        .font(.footnote.weight(.semibold))
                        .frame(minHeight: 40)
                }
                .buttonStyle(.bordered)
            }
            if let message {
                Text(message)
                    .font(.caption)
                    .foregroundStyle(VGToolPalette.accentDeep)
                    .fixedSize(horizontal: false, vertical: true)
            }
            if let errorText {
                Label(errorText, systemImage: "exclamationmark.triangle.fill")
                    .font(.footnote)
                    .foregroundStyle(Color.red.opacity(0.85))
                    .fixedSize(horizontal: false, vertical: true)
            }
        } header: {
            Text("当前关联 · " + game.displayTitle)
        } footer: {
            Text("外部元数据只是 Moonreel 本机的参考记录（UserDefaults），不会改动游戏标题、封面或游戏目录，也不会上传到任何服务器。")
        }
    }

    private var candidatesSection: some View {
        Section {
            if matches.isEmpty {
                Text("没有候选匹配。可以到上一页导入 CC0 数据集（例如 shinki-metadata 的兼容性/补丁目录或自制 JSON），或在下方手动填写。")
                    .font(.footnote)
                    .foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            } else {
                ForEach(matches) { match in
                    VStack(alignment: .leading, spacing: 4) {
                        HStack(spacing: 6) {
                            Text(match.entry.title)
                                .font(.footnote.weight(.semibold))
                                .foregroundStyle(VGToolPalette.ink)
                                .lineLimit(2)
                            Spacer(minLength: 4)
                            Text(match.score >= 100 ? "标题全等" : "标题包含")
                                .font(.caption2.weight(.semibold))
                                .foregroundStyle(VGToolPalette.accentDeep)
                                .padding(.horizontal, 6)
                                .padding(.vertical, 2)
                                .background(VGToolPalette.warm, in: Capsule())
                        }
                        Text(match.datasetLabel + " · 编号 " + match.entry.id)
                            .font(.caption2)
                            .foregroundStyle(.secondary)
                            .lineLimit(1)
                            .truncationMode(.middle)
                        if let fields = match.entry.fields {
                            let keys = fields.keys.sorted().prefix(4)
                            ForEach(Array(keys), id: \.self) { key in
                                Text(key + "：" + (fields[key] ?? ""))
                                    .font(.caption2)
                                    .foregroundStyle(VGToolPalette.ink)
                                    .lineLimit(2)
                            }
                        }
                        Button {
                            link(match)
                        } label: {
                            Label("关联此条", systemImage: "link")
                                .font(.caption.weight(.semibold))
                                .frame(minHeight: 36)
                        }
                        .buttonStyle(.bordered)
                        .accessibilityLabel("关联 " + match.entry.title)
                    }
                    .padding(.vertical, 2)
                }
            }
        } header: {
            Text("候选匹配（只做保守标题匹配）")
        } footer: {
            Text("候选来自已导入的 CC0 数据集与内置合成样例；分数只代表标题字面接近程度，不代表内容正确。shinki-metadata 类数据集的条目多为兼容性/补丁元数据，字段会原样展示。")
        }
    }

    private var manualSection: some View {
        Section {
            TextField("来源标识（如 shinki-metadata / wikidata / 自制）", text: $manualSource)
                .textInputAutocapitalization(.never)
                .autocorrectionDisabled()
            TextField("条目编号（如 v10680 / Q12345）", text: $manualId)
                .textInputAutocapitalization(.never)
                .autocorrectionDisabled()
            TextField("标题（可留空）", text: $manualTitle)
            TextField("私人备注（可留空）", text: $manualNote)
            Button {
                saveManual()
            } label: {
                Label("保存手动关联", systemImage: "square.and.arrow.down")
                    .font(.footnote.weight(.semibold))
                    .frame(minHeight: 40)
            }
            .buttonStyle(.bordered)
            .accessibilityLabel("保存手动关联")
        } header: {
            Text("手动关联")
        } footer: {
            Text("只保存你填写的来源、编号、标题与备注；不联网校验编号是否存在。从候选关联会同时保存该条目的补充字段与许可标注。")
        }
    }

    // MARK: - 数据与操作

    private func reloadMatches() {
        var all: [VGExternalMetaDataset] = VGExternalDatasetStore.loaded().map { $0.dataset }
        all.append(VGExternalMetaDataset.builtinSample)
        datasets = all
        matches = VGExternalMetaMatcher.bestMatches(gameTitle: game.displayTitle, datasets: all)
        VGLog.write("meta.external.match root=\(game.root) datasets=\(all.count) matches=\(matches.count)")
    }

    private func link(_ match: VGExternalMetaMatch) {
        message = nil
        errorText = nil
        let license = datasets.first(where: { $0.sourceId == match.sourceId })?.license ?? ""
        var next = VGExternalMetaStore.record(from: match, license: license)
        next.note = manualNote.trimmingCharacters(in: .whitespacesAndNewlines)
        VGExternalMetaStore.save(next, for: game.root)
        record = VGExternalMetaStore.record(for: game.root)
        manualSource = next.sourceId
        manualId = next.externalId
        manualTitle = next.title
        message = "已关联 " + match.sourceId + " 的条目 " + match.entry.id + "：" + match.entry.title
    }

    private func saveManual() {
        message = nil
        errorText = nil
        let source = manualSource.trimmingCharacters(in: .whitespacesAndNewlines)
        let extId = manualId.trimmingCharacters(in: .whitespacesAndNewlines)
        let title = manualTitle.trimmingCharacters(in: .whitespacesAndNewlines)
        let note = manualNote.trimmingCharacters(in: .whitespacesAndNewlines)
        if source.isEmpty && extId.isEmpty && title.isEmpty && note.isEmpty {
            errorText = "请至少填写来源、编号、标题或备注中的一项。"
            return
        }
        var next = VGExternalMetaStore.record(for: game.root)
        next.sourceId = source
        next.externalId = extId
        next.title = title
        next.note = note
        if next.sourceId != record.sourceId && !source.isEmpty {
            let info = VGMetaSourceCatalog.info(id: source)
            next.license = info?.license ?? ""
            if next.sourceId != record.sourceId { next.fields = [] }
        }
        VGExternalMetaStore.save(next, for: game.root)
        record = VGExternalMetaStore.record(for: game.root)
        message = "已保存手动关联。"
    }

    private func clearRecord() {
        message = nil
        errorText = nil
        VGExternalMetaStore.clear(for: game.root)
        record = VGExternalMetaRecord()
        manualSource = ""
        manualId = ""
        manualTitle = ""
        manualNote = ""
        message = "已清除该游戏的外部元数据关联。"
    }
}

/// 许可类型小徽章：CC0 绿 / 非 CC0 红 / 条件 橙
struct VGMetaLicenseBadge: View {
    let kind: String

    private var color: Color {
        if kind == "CC0" { return Color(red: 0.22, green: 0.48, blue: 0.26) }
        if kind == "非 CC0" { return Color.red.opacity(0.85) }
        return Color.orange
    }

    var body: some View {
        Text(kind == "CC0" ? "CC0 可用" : (kind == "非 CC0" ? "非 CC0" : "条件受限"))
            .font(.caption2.weight(.semibold))
            .foregroundStyle(color)
            .padding(.horizontal, 6)
            .padding(.vertical, 2)
            .background(VGToolPalette.soft, in: Capsule())
    }
}
