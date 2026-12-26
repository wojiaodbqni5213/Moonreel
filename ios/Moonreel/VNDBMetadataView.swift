// Moonreel iOS — F-03 VNDB 元数据（每游戏手动关联编号 / 备注 / 标签 + 可选联网搜索 api.vndb.org + 搜索页链接）
// 纯外置资料：只保存在本机 UserDefaults（vgemu.meta.vndb.*），不改游戏目录、不改封面、不自动联网。
import SwiftUI
import UIKit

struct VGVNDBResult: Identifiable, Hashable {
    let id: String
    let title: String
    let alttitle: String
    let released: String
    let rating: Double?
    let votecount: Int
    let imageURL: String
    let developers: [String]
    let tags: [String]
    let lengthMinutes: Int?
    let description: String
}

struct VGMetaRecord: Codable, Equatable {
    var vndbId: String = ""
    var title: String = ""
    var alttitle: String = ""
    var released: String = ""
    var rating: Double? = nil
    var votecount: Int = 0
    var imageURL: String = ""
    var developers: [String] = []
    var tags: [String] = []
    var summary: String = ""            // VNDB 简介（用户手动关联时为空）
    var lengthMinutes: Int? = nil       // VNDB 平均时长（分钟）
    var note: String = ""
    var updatedAt: Double = 0
    var source: String = "manual"      // manual / vndb

    var isEmpty: Bool {
        return vndbId.isEmpty && title.isEmpty && note.isEmpty && tags.isEmpty
    }
}

/// 每游戏 VNDB 元数据本地存储（UserDefaults；键前缀 vgemu.meta.vndb.）
enum VGMetaStore {
    static let prefix = "vgemu.meta.vndb."

    private static var defaults: UserDefaults { UserDefaults.standard }

    static func record(for root: String) -> VGMetaRecord {
        guard !root.isEmpty, let data = defaults.data(forKey: prefix + root),
              let rec = try? JSONDecoder().decode(VGMetaRecord.self, from: data) else {
            return VGMetaRecord()
        }
        return rec
    }

    static func save(_ rec: VGMetaRecord, for root: String) {
        guard !root.isEmpty else { return }
        if rec.isEmpty {
            defaults.removeObject(forKey: prefix + root)
            VGLog.write("meta.vndb.clear root=\(root)")
            return
        }
        var copy = rec
        copy.updatedAt = Date().timeIntervalSince1970
        if let data = try? JSONEncoder().encode(copy) {
            defaults.set(data, forKey: prefix + root)
            VGLog.write("meta.vndb.save root=\(root) id=\(copy.vndbId.isEmpty ? "none" : copy.vndbId) source=\(copy.source) tags=\(copy.tags.count)")
        }
    }

    static func clear(for root: String) {
        guard !root.isEmpty else { return }
        defaults.removeObject(forKey: prefix + root)
        VGLog.write("meta.vndb.clear root=\(root)")
    }

    /// 把用户输入的作品编号规范为 "v12345" 形式；非法输入返回 nil
    static func normalizeVNDBId(_ raw: String) -> String? {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        if trimmed.isEmpty { return nil }
        var digits = ""
        var seenV = false
        for ch in trimmed {
            if ch == "v" {
                if seenV || !digits.isEmpty { return nil }
                seenV = true
                continue
            }
            if ch.isNumber { digits.append(ch) } else { return nil }
        }
        if digits.isEmpty || digits.count > 9 { return nil }
        return "v" + digits
    }

    static func workURL(for id: String) -> URL? {
        guard let normalized = normalizeVNDBId(id) else { return nil }
        return URL(string: "https://vndb.org/" + normalized)
    }
}

/// VNDB Kana API 极简客户端（HTTPS POST JSON；仅发送用户输入的搜索词，无需账号）
struct VGVNDBError: Error {
    let message: String
}

enum VGVNDBClient {
    static let endpoint = "https://api.vndb.org/kana/vn"
    static let fields = "title,alttitle,released,rating,votecount,description,image.url,developers.name,tags.name,length_minutes"

    static func searchURL(for query: String) -> URL? {
        let trimmed = query.trimmingCharacters(in: .whitespacesAndNewlines)
        if trimmed.isEmpty { return nil }
        let allowed = CharacterSet.urlQueryAllowed.subtracting(CharacterSet(charactersIn: "&+=?#"))
        guard let encoded = trimmed.addingPercentEncoding(withAllowedCharacters: allowed) else { return nil }
        return URL(string: "https://vndb.org/v?sq=" + encoded)
    }

    static func search(query: String, completion: @escaping (Result<[VGVNDBResult], VGVNDBError>) -> Void) {
        let q = query.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !q.isEmpty, q.count <= 120 else {
            completion(.failure(VGVNDBError(message: "请输入 1~120 个字符的搜索词")))
            return
        }
        guard let url = URL(string: endpoint) else {
            completion(.failure(VGVNDBError(message: "VNDB 接口地址无效")))
            return
        }
        var request = URLRequest(url: url, timeoutInterval: 15)
        request.httpMethod = "POST"
        request.setValue("application/json", forHTTPHeaderField: "Content-Type")
        request.setValue("application/json", forHTTPHeaderField: "Accept")
        let body: [String: Any] = ["filters": ["search", "=", q], "fields": fields, "results": 8, "sort": "searchrank"]
        guard let bodyData = try? JSONSerialization.data(withJSONObject: body, options: []) else {
            completion(.failure(VGVNDBError(message: "无法构造查询请求")))
            return
        }
        request.httpBody = bodyData
        URLSession.shared.dataTask(with: request) { data, response, error in
            if let error {
                let text = "联网查询失败：" + error.localizedDescription + "（可检查网络，或改用「在 vndb.org 打开搜索页」）"
                DispatchQueue.main.async { completion(.failure(VGVNDBError(message: text))) }
                return
            }
            if let http = response as? HTTPURLResponse, http.statusCode != 200 {
                let code = http.statusCode
                let text = (code == 429)
                    ? "VNDB 限流（HTTP 429）：官方限制约 200 次/5 分钟，请稍等几分钟再试，或改用搜索页链接。"
                    : "VNDB 返回状态码 " + String(code) + "；稍后再试或改用搜索页链接"
                DispatchQueue.main.async { completion(.failure(VGVNDBError(message: text))) }
                return
            }
            guard let data else {
                DispatchQueue.main.async { completion(.failure(VGVNDBError(message: "VNDB 没有返回数据"))) }
                return
            }
            let parsed = parse(data: data)
            DispatchQueue.main.async { completion(parsed) }
        }.resume()
    }

    private static func stringValue(_ value: Any?) -> String {
        if let s = value as? String { return s }
        if let n = value as? NSNumber { return n.stringValue }
        return ""
    }

    static func parse(data: Data) -> Result<[VGVNDBResult], VGVNDBError> {
        guard let obj = try? JSONSerialization.jsonObject(with: data, options: []), let dict = obj as? [String: Any] else {
            return .failure(VGVNDBError(message: "VNDB 返回内容不是合法 JSON"))
        }
        if let errObj = dict["error"] as? [String: Any] {
            let msg = (errObj["msg"] as? String) ?? (errObj["message"] as? String) ?? "VNDB 接口返回错误"
            return .failure(VGVNDBError(message: "VNDB 接口错误：" + msg))
        }
        let raw = (dict["results"] as? [[String: Any]]) ?? []
        var out: [VGVNDBResult] = []
        for item in raw {
            let title = stringValue(item["title"])
            if title.isEmpty { continue }
            let idText = stringValue(item["id"])
            let imageURL = ((item["image"] as? [String: Any])?["url"] as? String) ?? ""
            var devs: [String] = []
            if let arr = item["developers"] as? [[String: Any]] {
                for d in arr {
                    let n = stringValue(d["name"])
                    if !n.isEmpty { devs.append(n) }
                }
            }
            var tags: [String] = []
            if let arr = item["tags"] as? [[String: Any]] {
                for t in arr {
                    let n = stringValue(t["name"])
                    if !n.isEmpty { tags.append(n) }
                }
            }
            out.append(VGVNDBResult(id: idText.isEmpty ? title : idText,
                                    title: title,
                                    alttitle: stringValue(item["alttitle"]),
                                    released: stringValue(item["released"]),
                                    rating: (item["rating"] as? NSNumber)?.doubleValue,
                                    votecount: (item["votecount"] as? NSNumber)?.intValue ?? 0,
                                    imageURL: imageURL,
                                    developers: devs,
                                    tags: Array(tags.prefix(12)),
                                    lengthMinutes: (item["length_minutes"] as? NSNumber)?.intValue,
                                    description: stringValue(item["description"])))
        }
        if out.isEmpty {
            return .failure(VGVNDBError(message: "没有找到匹配的作品；可以换个关键词，或点「在 vndb.org 打开搜索页」用浏览器查找后，把作品编号（如 v12345）填到下方手动关联。"))
        }
        return .success(out)
    }
}

/// 单游戏 VNDB 元数据页
struct VNDBMetadataView: View {
    let game: VGToolGame

    @State private var record: VGMetaRecord
    @State private var query: String
    @State private var results: [VGVNDBResult] = []
    @State private var searching = false
    @State private var message: String?
    @State private var errorText: String?
    @State private var manualId: String
    @State private var manualTags: String
    @State private var manualNote: String

    init(game: VGToolGame) {
        self.game = game
        let rec = VGMetaStore.record(for: game.root)
        _record = State(initialValue: rec)
        _query = State(initialValue: rec.title.isEmpty ? game.displayTitle : rec.title)
        _manualId = State(initialValue: rec.vndbId)
        _manualTags = State(initialValue: rec.tags.joined(separator: ", "))
        _manualNote = State(initialValue: rec.note)
    }

    var body: some View {
        Form {
            linkedSection
            searchSection
            if !results.isEmpty || searching || errorText != nil {
                resultsSection
            }
            manualSection
            aboutSection
        }
        .tint(VGToolPalette.accent)
        .navigationTitle("VNDB 元数据")
        .navigationBarTitleDisplayMode(.inline)
    }

    // MARK: - 当前关联

    @ViewBuilder
    private var linkedSection: some View {
        Section {
            if record.isEmpty {
                Text("还没有为这部游戏关联 VNDB 资料。可以在下方联网搜索（只发送搜索词），也可以直接填写 VNDB 编号（如 v12345）、标签和私人备注。")
                    .font(.footnote)
                    .foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            } else {
                if !record.imageURL.isEmpty, let url = URL(string: record.imageURL) {
                    AsyncImage(url: url) { phase in
                        switch phase {
                        case .success(let image):
                            image.resizable().scaledToFit().clipShape(RoundedRectangle(cornerRadius: 10))
                        case .failure:
                            EmptyView()
                        default:
                            ProgressView().frame(maxWidth: .infinity, minHeight: 80)
                        }
                    }
                    .frame(maxWidth: 180, maxHeight: 220)
                }
                if !record.title.isEmpty {
                    VStack(alignment: .leading, spacing: 3) {
                        Text(record.title)
                            .font(.subheadline.weight(.semibold))
                            .foregroundStyle(VGToolPalette.ink)
                            .fixedSize(horizontal: false, vertical: true)
                        if !record.alttitle.isEmpty {
                            Text(record.alttitle)
                                .font(.caption)
                                .foregroundStyle(.secondary)
                                .fixedSize(horizontal: false, vertical: true)
                        }
                    }
                }
                if !record.vndbId.isEmpty { LabeledContent("VNDB 编号", value: record.vndbId) }
                if !record.released.isEmpty { LabeledContent("发售日", value: record.released) }
                if let rating = record.rating {
                    LabeledContent("VNDB 评分", value: String(format: "%.2f", rating) + "（" + String(record.votecount) + " 人评分）")
                }
                if let minutes = record.lengthMinutes {
                    LabeledContent("平均时长", value: String(format: "%.1f", Double(minutes) / 60.0) + " 小时")
                }
                if !record.developers.isEmpty { LabeledContent("开发商", value: record.developers.joined(separator: "、")) }
                if !record.tags.isEmpty {
                    VStack(alignment: .leading, spacing: 5) {
                        Text("标签").font(.caption).foregroundStyle(.secondary)
                        Text(record.tags.joined(separator: " · "))
                            .font(.caption)
                            .foregroundStyle(VGToolPalette.ink)
                            .fixedSize(horizontal: false, vertical: true)
                    }
                }
                if !record.summary.isEmpty {
                    VStack(alignment: .leading, spacing: 4) {
                        Text("简介").font(.caption).foregroundStyle(.secondary)
                        Text(record.summary)
                            .font(.caption)
                            .foregroundStyle(VGToolPalette.ink)
                            .fixedSize(horizontal: false, vertical: true)
                            .textSelection(.enabled)
                    }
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
                if let workURL = VGMetaStore.workURL(for: record.vndbId) {
                    Link(destination: workURL) {
                        Label("在 vndb.org 打开作品页（" + record.vndbId + "）", systemImage: "safari")
                            .font(.footnote.weight(.semibold))
                            .frame(minHeight: 40)
                    }
                    .accessibilityLabel("在 vndb.org 打开作品页")
                }
                if record.updatedAt > 0 {
                    Text("更新于 " + VGToolbox.dateTimeText(Date(timeIntervalSince1970: record.updatedAt)) + " · 来源 " + (record.source == "vndb" ? "VNDB 联网查询" : "手动填写"))
                        .font(.caption2)
                        .foregroundStyle(.secondary)
                }
                Button(role: .destructive) {
                    VGMetaStore.clear(for: game.root)
                    record = VGMetaRecord()
                    manualId = ""
                    manualTags = ""
                    manualNote = ""
                    message = "已清除该游戏的 VNDB 元数据。"
                    errorText = nil
                } label: {
                    Label("清除关联与备注", systemImage: "xmark.circle")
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
        } header: {
            Text("当前关联 · " + game.displayTitle)
        } footer: {
            Text("元数据只保存在本机 UserDefaults，用于查看资料与记录备注；不会改动游戏封面、标题或游戏目录，也不会上传到任何服务器。")
        }
    }

    // MARK: - 搜索

    @ViewBuilder
    private var searchSection: some View {
        Section {
            TextField("作品名（日文 / 英文 / 中文均可）", text: $query)
                .textInputAutocapitalization(.never)
                .autocorrectionDisabled()
                .accessibilityLabel("VNDB 搜索词")
            Button {
                runSearch()
            } label: {
                HStack(spacing: 8) {
                    if searching { ProgressView() }
                    Label(searching ? "正在查询 VNDB…" : "联网搜索 VNDB（仅发送搜索词）", systemImage: "magnifyingglass")
                        .font(.footnote.weight(.semibold))
                        .frame(minHeight: 40)
                }
            }
            .buttonStyle(.bordered)
            .disabled(searching)
            .accessibilityLabel("联网搜索 VNDB")

            if let openURL = VGVNDBClient.searchURL(for: query) {
                Button {
                    UIApplication.shared.open(openURL, options: [:], completionHandler: nil)
                } label: {
                    Label("在 vndb.org 打开搜索页（浏览器）", systemImage: "safari")
                        .font(.footnote.weight(.semibold))
                        .frame(minHeight: 40)
                }
                .buttonStyle(.bordered)
                .accessibilityLabel("在 vndb.org 打开搜索页")
            }
        } header: {
            Text("搜索 VNDB（可选联网）")
        } footer: {
            Text("只有你点「联网搜索 VNDB」时才会通过 HTTPS 向 api.vndb.org 发送上面的搜索词（公开只读接口，无需账号；每次点按只发 1 次请求）；不会发送本机文件、日志或游戏目录。数据来自 VNDB，受其 Data License（ODbL / DbCL）约束；图片与简介可能有单独条件；仅显示本次查询结果，不缓存、不打包、不批量抓取；官方限流约 200 次/5 分钟。不联网时可直接用浏览器搜索页查找，再把作品编号填到下方手动关联。")
        }
    }

    @ViewBuilder
    private var resultsSection: some View {
        Section {
            if searching {
                HStack(spacing: 10) {
                    ProgressView()
                    Text("正在向 api.vndb.org 查询…").font(.footnote).foregroundStyle(VGToolPalette.ink)
                }
            }
            if let errorText {
                Label(errorText, systemImage: "exclamationmark.triangle.fill")
                    .font(.footnote)
                    .foregroundStyle(Color.red.opacity(0.85))
                    .fixedSize(horizontal: false, vertical: true)
            }
            ForEach(results) { item in
                Button {
                    apply(item)
                } label: {
                    HStack(alignment: .top, spacing: 10) {
                        if !item.imageURL.isEmpty, let url = URL(string: item.imageURL) {
                            AsyncImage(url: url) { phase in
                                if case .success(let image) = phase {
                                    image.resizable().scaledToFill()
                                } else {
                                    Color.black.opacity(0.05)
                                }
                            }
                            .frame(width: 50, height: 70)
                            .clipShape(RoundedRectangle(cornerRadius: 6))
                        }
                        VStack(alignment: .leading, spacing: 3) {
                            Text(item.title)
                                .font(.footnote.weight(.semibold))
                                .foregroundStyle(VGToolPalette.ink)
                                .lineLimit(2)
                                .multilineTextAlignment(.leading)
                            if !item.alttitle.isEmpty {
                                Text(item.alttitle + " · " + item.id)
                                    .font(.caption2)
                                    .foregroundStyle(.secondary)
                                    .lineLimit(2)
                                    .multilineTextAlignment(.leading)
                            } else {
                                Text(item.id)
                                    .font(.caption2)
                                    .foregroundStyle(.secondary)
                            }
                            let meta = metaLine(for: item)
                            if !meta.isEmpty {
                                Text(meta)
                                    .font(.caption2)
                                    .foregroundStyle(.secondary)
                                    .lineLimit(2)
                                    .multilineTextAlignment(.leading)
                            }
                            Text("点按关联到本游戏").font(.caption2.weight(.semibold)).foregroundStyle(VGToolPalette.accent)
                        }
                        Spacer(minLength: 0)
                    }
                    .padding(6)
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .background(VGToolPalette.warm.opacity(0.55), in: RoundedRectangle(cornerRadius: 10))
                }
                .buttonStyle(.plain)
                .accessibilityLabel("关联搜索结果 " + item.title)
            }
        } header: {
            Text("搜索结果")
        } footer: {
            Text("点按一条结果会把它的编号、标题、评分、开发商、标签和简介保存为本游戏的本地元数据；私人备注会保留。")
        }
    }

    // MARK: - 手动

    private var manualSection: some View {
        Section {
            TextField("VNDB 编号（如 v12345 或 12345）", text: $manualId)
                .textInputAutocapitalization(.never)
                .autocorrectionDisabled()
                .keyboardType(.asciiCapable)
                .accessibilityLabel("手动填写 VNDB 编号")
            TextField("标签（逗号分隔，如 纯爱, 学园, 悬疑）", text: $manualTags)
                .textInputAutocapitalization(.never)
                .autocorrectionDisabled()
                .accessibilityLabel("手动填写标签")
            TextField("私人备注（只保存在本机）", text: $manualNote)
                .textInputAutocapitalization(.never)
                .autocorrectionDisabled()
                .accessibilityLabel("私人备注")
            Button {
                saveManual()
            } label: {
                Label("保存手动信息", systemImage: "square.and.arrow.down")
                    .font(.footnote.weight(.semibold))
                    .frame(minHeight: 40)
            }
            .buttonStyle(.bordered)
            .accessibilityLabel("保存手动元数据")
        } header: {
            Text("手动关联 / 备注 / 标签")
        } footer: {
            Text("编号可留空（只记备注）。填写编号后会显示「在 vndb.org 打开作品页」链接；编号做过格式校验（v + 数字）。标签与备注只保存在本机，不参与联网查询。")
        }
    }

    private var aboutSection: some View {
        Section {
            Text("VNDB（The Visual Novel Database）是第三方公开资料站，Moonreel 与其没有隶属关系。联网搜索仅使用其公开只读 Kana API，搜索词与结果不做任何本地缓存之外的用途；资料版权归 VNDB 及其贡献者所有。")
                .font(.caption)
                .foregroundStyle(.secondary)
                .fixedSize(horizontal: false, vertical: true)
        } header: {
            Text("说明")
        }
    }

    // MARK: - 操作

    /// 搜索结果一行摘要：发售日 · 评分 · 开发商
    private func metaLine(for item: VGVNDBResult) -> String {
        var parts: [String] = []
        if !item.released.isEmpty { parts.append(item.released) }
        if let rating = item.rating { parts.append(String(format: "%.2f", rating)) }
        if !item.developers.isEmpty { parts.append(item.developers.joined(separator: "、")) }
        return parts.joined(separator: " · ")
    }

    private func runSearch() {
        let q = query.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !q.isEmpty else {
            errorText = "请先输入要搜索的作品名。"
            return
        }
        message = nil
        errorText = nil
        results = []
        searching = true
        VGLog.write("meta.vndb.search length=\(q.count)")
        VGVNDBClient.search(query: q) { result in
            searching = false
            switch result {
            case .success(let items):
                results = items
                errorText = nil
            case .failure(let error):
                errorText = error.message
            }
        }
    }

    private func apply(_ item: VGVNDBResult) {
        var next = record
        next.vndbId = item.id
        next.title = item.title
        next.alttitle = item.alttitle
        next.released = item.released
        next.rating = item.rating
        next.votecount = item.votecount
        next.imageURL = item.imageURL
        next.developers = item.developers
        next.tags = item.tags
        next.summary = item.description
        next.lengthMinutes = item.lengthMinutes
        next.note = manualNote.trimmingCharacters(in: .whitespacesAndNewlines)
        next.source = "vndb"
        VGMetaStore.save(next, for: game.root)
        record = VGMetaStore.record(for: game.root)
        manualId = next.vndbId
        manualTags = next.tags.joined(separator: ", ")
        results = []
        errorText = nil
        message = "已关联 " + next.vndbId + "：" + next.title
    }

    private func saveManual() {
        message = nil
        errorText = nil
        var next = record
        let rawId = manualId.trimmingCharacters(in: .whitespacesAndNewlines)
        if rawId.isEmpty {
            next.vndbId = ""
            next.source = "manual"
        } else if let normalized = VGMetaStore.normalizeVNDBId(rawId) {
            next.vndbId = normalized
            if next.source != "vndb" { next.source = "manual" }
        } else {
            errorText = "VNDB 编号格式无效：应为 v 加数字（例如 v12345）或纯数字。"
            return
        }
        let tags = manualTags.split(whereSeparator: { $0 == "," || $0 == "，" || $0 == "、" || $0 == "・" })
            .map { $0.trimmingCharacters(in: .whitespacesAndNewlines) }
            .filter { !$0.isEmpty }
        next.tags = Array(tags.prefix(24))
        next.note = manualNote.trimmingCharacters(in: .whitespacesAndNewlines)
        VGMetaStore.save(next, for: game.root)
        record = VGMetaStore.record(for: game.root)
        manualId = next.vndbId
        message = next.vndbId.isEmpty ? "已保存标签与备注。" : "已保存；编号 " + next.vndbId + "。"
    }
}

extension VGMetaRecord {
    /// 列表用一行摘要（标题 + 编号；未关联显示「未关联」）
    var linkSummary: String {
        if !title.isEmpty {
            return vndbId.isEmpty ? title : title + "（" + vndbId + "）"
        }
        if !vndbId.isEmpty { return vndbId }
        return "未关联"
    }
}

/// 全局设置入口：选择游戏 → VNDB 元数据页
struct MetadataGameListView: View {
    @State private var games: [VGToolGame] = []

    var body: some View {
        List {
            Section {
                Text("选择要查看或关联 VNDB 资料的游戏；也可以在游戏卡片长按 →「游戏设置…」→「工具与资料」里进入。")
                    .font(.footnote)
                    .foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            }
            Section {
                if games.isEmpty {
                    Text("游戏库还是空的：导入游戏后再来关联元数据。")
                        .font(.footnote)
                        .foregroundStyle(.secondary)
                } else {
                    ForEach(games) { game in
                        NavigationLink {
                            VNDBMetadataView(game: game)
                        } label: {
                            VStack(alignment: .leading, spacing: 3) {
                                Text(game.displayTitle)
                                    .font(.subheadline.weight(.semibold))
                                    .foregroundStyle(VGToolPalette.ink)
                                    .lineLimit(1)
                                Text(game.engineName + " · " + VGMetaStore.record(for: game.root).linkSummary)
                                    .font(.caption)
                                    .foregroundStyle(.secondary)
                                    .lineLimit(1)
                                    .truncationMode(.middle)
                            }
                            .frame(minHeight: 44, alignment: .leading)
                        }
                    }
                }
            } footer: {
                Text("元数据只保存在本机 UserDefaults；联网搜索只在游戏元数据页里由你手动触发。")
            }
        }
        .tint(VGToolPalette.accent)
        .navigationTitle("VNDB 元数据")
        .navigationBarTitleDisplayMode(.inline)
        .onAppear { games = VGToolbox.games() }
    }
}
