// Moonreel iOS — R10-18 外部元数据源评估与 CC0 数据集导入（VNDB 之外的补充源；纯本地）
// 评估结论（2026-12-23）：shinki-metadata 的元数据条目为 CC0-1.0（许可证原文已核对），但它提供的是
// 兼容性报告 / 核心目录 / 预设 / 补丁目录，不是书名封面类书目元数据；书目元数据仍以 VNDB 为主源。
// 本文件只做数据模型、导入解析与标题匹配；不联网、不改游戏目录。
import Foundation

// MARK: - 数据源目录（评估摘要）

struct VGMetaSourceInfo: Identifiable, Hashable {
    let id: String
    let name: String
    let license: String
    let licenseKind: String      // "CC0" / "非 CC0" / "条件"
    let coverage: String
    let access: String
    let verdict: String
    let urlString: String

    var isCC0: Bool { licenseKind == "CC0" }
}

enum VGMetaSourceCatalog {
    /// 评估日期 2026-12-23。shinki-metadata 的 README/LICENSE 经 GitHub API 拉取核对。
    /// 2026-12-26 复核 VNDB：d14 数据库条款 / d17 数据许可 / api.vndb.org/kana API 文档——数据库 ODbL-1.0 + DbCL-1.0（非 CC0）；
    /// 图片与作品/角色简介可能有单独条件（图片集合 ODbL、单图 fair use；动画数据 CC BY-NC-SA）；API 数据受 Data License 约束，
    /// 免费非商业使用，限流 200 次/5 分钟、单请求 >3 秒中止。详见 G:/VGEmuTmp/r11/R11-19/vndb_terms_review.md。
    static let all: [VGMetaSourceInfo] = [
        VGMetaSourceInfo(id: "vndb", name: "VNDB（现有基线）",
                         license: "ODbL-1.0 + DbCL-1.0（数据库/内容，非 CC0）；图片与简介可能有单独条件；API 数据受 Data License 约束（2026-12-26 核对）",
                         licenseKind: "条件",
                         coverage: "作品 / 发行 / 标签 / 评分 / 简介 / 开发商；galgame 覆盖最广，社区维护",
                         access: "HTTPS API api.vndb.org/kana（公开只读、无需账号；仅在用户点按搜索时发送搜索词；官方限流 200 次/5 分钟；免费非商业使用）",
                         verdict: "继续作为书目元数据主源；不打包、不转存其数据库；只做手动联网查询与本机个人记录，界面标注来源 VNDB（ODbL/DbCL）。若未来打包 dumps 需遵守 ODbL 署名与相同方式共享；商业发布需另行评估 API 非商业前提。",
                         urlString: "https://vndb.org"),
        VGMetaSourceInfo(id: "shinki-metadata", name: "shinki-metadata（Project-Shinkirou）",
                         license: "元数据条目 CC0-1.0；Luau 补丁配方 MIT OR Apache-2.0（LICENSE 原文已核对）",
                         licenseKind: "CC0",
                         coverage: "兼容性报告、原生核心目录、预设、按 VNDB vn/release id 绑定的补丁目录；不提供书名/封面等书目字段，不托管游戏或汉化文件",
                         access: "GitHub 源仓库 + 公开 JSON 快照 /data/shinkiemu/v1/、/v2/（静态文件）",
                         verdict: "唯一确认 CC0 的 galgame 相关源，但定位是兼容性/补丁目录：适合做补丁发现与兼容性提示的参考，不能替代 VNDB 书目元数据。",
                         urlString: "https://github.com/Project-Shinkirou/shinki-metadata"),
        VGMetaSourceInfo(id: "wikidata", name: "Wikidata",
                         license: "CC0-1.0（结构化数据）",
                         licenseKind: "CC0",
                         coverage: "少量视觉小说作品条目；缺 galgame 专门字段（标签、长度、分级等）",
                         access: "SPARQL / 实体 JSON API",
                         verdict: "许可最干净但覆盖稀疏，只适合补充官方站、发售日等零散字段，不能当主源。",
                         urlString: "https://www.wikidata.org"),
        VGMetaSourceInfo(id: "bangumi", name: "Bangumi 番组计划",
                         license: "用户贡献内容；数据条款非 CC0，再分发需获授权",
                         licenseKind: "非 CC0",
                         coverage: "动画 / 游戏 / 书籍条目丰富，中文条目维护活跃",
                         access: "网页 / 非官方 API",
                         verdict: "覆盖较好但许可不允许内置打包；只做浏览器外链或用户手动抄录。",
                         urlString: "https://bgm.tv"),
        VGMetaSourceInfo(id: "erogamescape", name: "ErogameScape",
                         license: "站内数据条款非 CC0，未见开放再分发许可",
                         licenseKind: "非 CC0",
                         coverage: "eroge 评分 / 发售 / 品牌数据老牌且细（含中央值、玩过人数）",
                         access: "网页查询（社区有非官方接口）",
                         verdict: "统计价值高但不满足 CC0 约束；只做外链，不抓取、不内置。",
                         urlString: "https://erogamescape.dyndns.org"),
        VGMetaSourceInfo(id: "anilist", name: "AniList",
                         license: "服务条款限制再分发（非 CC0）",
                         licenseKind: "非 CC0",
                         coverage: "有 Visual Novel 条目但侧重动画；字段偏通用",
                         access: "GraphQL API（限流，OAuth 可选）",
                         verdict: "许可不适合内置，覆盖也无优势；不采用。",
                         urlString: "https://anilist.co"),
        VGMetaSourceInfo(id: "igdb", name: "IGDB（Twitch）",
                         license: "专有商业条款；需注册 Client ID / Secret",
                         licenseKind: "非 CC0",
                         coverage: "综合游戏库，galgame 覆盖一般",
                         access: "HTTPS API（需凭据、限流）",
                         verdict: "许可与凭据成本高；不采用。",
                         urlString: "https://www.igdb.com")
    ]

    static func info(id: String) -> VGMetaSourceInfo? {
        return all.first(where: { $0.id == id })
    }
}

// MARK: - CC0 数据集模型与解析

struct VGExternalMetaError: LocalizedError {
    let message: String
    var errorDescription: String? { message }
}

struct VGExternalMetaEntry: Codable, Hashable {
    var id: String
    var title: String
    var altTitles: [String]?
    var fields: [String: String]?
}

struct VGExternalMetaDataset: Codable, Equatable {
    var format: String          // 约定 "moonreel.meta.bundle.v1"；同时容忍纯数组或 {entries|items|data}
    var sourceId: String
    var version: String
    var license: String
    var entries: [VGExternalMetaEntry]

    /// 内置合成样例（Moonreel 自写、CC0，仅演示候选匹配；不对应任何真实作品）
    static let builtinSample: VGExternalMetaDataset = {
        let entry = VGExternalMetaEntry(id: "sample-0001", title: "Moonreel 样例学园",
                                        altTitles: ["Moonreel Sample Academy", "ムーンの学園サンプル"],
                                        fields: ["developer": "Moonreel Sample Works（合成）", "released": "2026", "tags": "sample · cc0 · demo",
                                                 "note": "合成样例，仅用于演示候选匹配；不对应任何真实作品。"])
        return VGExternalMetaDataset(format: "moonreel.meta.bundle.v1", sourceId: "moonreel-sample-cc0", version: "2026.12",
                                     license: "CC0-1.0（Moonreel 自写演示数据）", entries: [entry])
    }()

    private static func plainString(_ value: Any?) -> String {
        if let s = value as? String { return s }
        if let n = value as? NSNumber { return n.stringValue }
        return ""
    }

    /// 标题/字段可能是多语言字典（如 shinki 的 {"zh-CN": "...", "en": "..."}）
    private static func localizedString(_ value: Any?) -> String {
        if let s = value as? String { return s }
        if let n = value as? NSNumber { return n.stringValue }
        if let dict = value as? [String: Any] {
            for key in ["zh-CN", "zh-Hans", "zh", "zh-TW", "en", "ja"] {
                if let s = dict[key] as? String, !s.isEmpty { return s }
            }
            for (_, v) in dict {
                if let s = v as? String, !s.isEmpty { return s }
            }
        }
        if let arr = value as? [Any] {
            let parts = arr.prefix(8).map { plainString($0) }.filter { !$0.isEmpty }
            return parts.joined(separator: " · ")
        }
        return ""
    }

    static func parse(data: Data, fileName: String) -> Result<VGExternalMetaDataset, VGExternalMetaError> {
        guard let obj = try? JSONSerialization.jsonObject(with: data, options: []) else {
            return .failure(VGExternalMetaError(message: "所选文件不是合法 JSON"))
        }
        var root: [String: Any] = [:]
        var rawEntries: [Any] = []
        if let arr = obj as? [Any] {
            rawEntries = arr
        } else if let dict = obj as? [String: Any] {
            root = dict
            if let arr = dict["entries"] as? [Any] { rawEntries = arr }
            else if let arr = dict["items"] as? [Any] { rawEntries = arr }
            else if let arr = dict["data"] as? [Any] { rawEntries = arr }
        } else {
            return .failure(VGExternalMetaError(message: "JSON 顶层应为对象或条目数组"))
        }
        if rawEntries.isEmpty {
            return .failure(VGExternalMetaError(message: "没有找到条目数组（需要顶层数组，或对象里的 entries / items / data）"))
        }
        if rawEntries.count > 20000 {
            return .failure(VGExternalMetaError(message: "条目过多（" + String(rawEntries.count) + "），请拆分后再导入"))
        }
        let skipKeys: Set<String> = ["id", "title", "altTitles", "alttitle", "aliases", "fields"]
        var entries: [VGExternalMetaEntry] = []
        for (index, raw) in rawEntries.enumerated() {
            guard let item = raw as? [String: Any] else { continue }
            let title = localizedString(item["title"])
            let rawId = plainString(item["id"])
            let entryId = rawId.isEmpty ? ("entry-" + String(index + 1)) : rawId
            if title.isEmpty && item["title"] == nil && rawId.isEmpty { continue }
            var alts: [String] = []
            for key in ["altTitles", "alttitle", "aliases"] {
                if let arr = item[key] as? [Any] {
                    for v in arr {
                        let s = localizedString(v)
                        if !s.isEmpty && !alts.contains(s) { alts.append(s) }
                    }
                } else {
                    let s = localizedString(item[key])
                    if !s.isEmpty && !alts.contains(s) { alts.append(s) }
                }
            }
            var fields: [String: String] = [:]
            var fieldCount = 0
            for key in item.keys.sorted() where !skipKeys.contains(key) {
                if fieldCount >= 24 { break }
                let value = localizedString(item[key])
                if value.isEmpty { continue }
                let clipped = value.count > 400 ? String(value.prefix(400)) + "…" : value
                fields[key] = clipped
                fieldCount += 1
            }
            // 嵌套写法：{"id": "...", "title": "...", "fields": {"developer": "...", ...}}（与内置样例结构一致）
            if let nested = item["fields"] as? [String: Any] {
                for key in nested.keys.sorted() where !skipKeys.contains(key) {
                    if fieldCount >= 24 { break }
                    let value = localizedString(nested[key])
                    if value.isEmpty { continue }
                    let clipped = value.count > 400 ? String(value.prefix(400)) + "…" : value
                    fields[key] = clipped
                    fieldCount += 1
                }
            }
            entries.append(VGExternalMetaEntry(id: entryId, title: title.isEmpty ? entryId : title,
                                               altTitles: alts.isEmpty ? nil : Array(alts.prefix(8)),
                                               fields: fields.isEmpty ? nil : fields))
        }
        if entries.isEmpty {
            return .failure(VGExternalMetaError(message: "文件里没有可用条目（每条至少需要 title 或 id）"))
        }
        let sourceId = plainString(root["sourceId"])
        let version = plainString(root["version"])
        let license = plainString(root["license"])
        let format = plainString(root["format"])
        return .success(VGExternalMetaDataset(format: format.isEmpty ? "moonreel.meta.bundle.v1" : format,
                                              sourceId: sourceId.isEmpty ? "custom-cc0" : sourceId,
                                              version: version.isEmpty ? "未标注" : version,
                                              license: license.isEmpty ? "未声明（导入者需自行确认 CC0 或等效许可）" : license,
                                              entries: entries))
    }
}

// MARK: - 导入数据集存储（Documents/Metadata/Imported/）

enum VGExternalDatasetStore {
    struct Loaded {
        let url: URL
        let dataset: VGExternalMetaDataset
        var label: String { url.deletingPathExtension().lastPathComponent }
    }

    static var root: URL {
        return VGToolbox.docs.appendingPathComponent("Metadata", isDirectory: true).appendingPathComponent("Imported", isDirectory: true)
    }

    /// 导入用户选择的 JSON（复制到 Documents/Metadata/Imported/）；不改原文件、不联网
    static func importFile(from url: URL) -> (loaded: Loaded?, error: String?) {
        let scoped = url.startAccessingSecurityScopedResource()
        defer { if scoped { url.stopAccessingSecurityScopedResource() } }
        guard let data = try? Data(contentsOf: url) else {
            return (nil, "无法读取所选文件")
        }
        switch VGExternalMetaDataset.parse(data: data, fileName: url.lastPathComponent) {
        case .failure(let err):
            VGLog.write("meta.external.import.fail reason=\(err.message)")
            return (nil, err.message)
        case .success(let ds):
            let fm = FileManager.default
            do {
                try fm.createDirectory(at: root, withIntermediateDirectories: true)
            } catch {
                return (nil, "无法创建数据集目录：" + error.localizedDescription)
            }
            let base = VGToolbox.sanitizeComponent((ds.sourceId.isEmpty ? "cc0" : ds.sourceId) + "-" + VGToolbox.stampText(), maxLength: 56, fallback: "dataset")
            var dest = root.appendingPathComponent(base + ".json")
            var suffix = 2
            while fm.fileExists(atPath: dest.path) && suffix < 500 {
                dest = root.appendingPathComponent(base + "-" + String(suffix) + ".json")
                suffix += 1
            }
            do {
                try data.write(to: dest, options: .atomic)
            } catch {
                return (nil, "保存数据集失败：" + error.localizedDescription)
            }
            VGLog.write("meta.external.import source=\(ds.sourceId) entries=\(ds.entries.count) file=\(dest.lastPathComponent)")
            return (Loaded(url: dest, dataset: ds), nil)
        }
    }

    static func loaded() -> [Loaded] {
        let fm = FileManager.default
        let items = (try? fm.contentsOfDirectory(at: root, includingPropertiesForKeys: nil, options: [.skipsHiddenFiles])) ?? []
        var out: [Loaded] = []
        for item in items.sorted(by: { $0.lastPathComponent.localizedStandardCompare($1.lastPathComponent) == .orderedAscending }) {
            guard item.pathExtension.lowercased() == "json", let data = try? Data(contentsOf: item) else { continue }
            if case .success(let ds) = VGExternalMetaDataset.parse(data: data, fileName: item.lastPathComponent) {
                out.append(Loaded(url: item, dataset: ds))
            }
        }
        return out
    }

    static func remove(_ loaded: Loaded) -> String? {
        let fm = FileManager.default
        let base = root.standardizedFileURL.path + "/"
        let target = loaded.url.standardizedFileURL
        guard target.path.hasPrefix(base), fm.fileExists(atPath: target.path) else { return "找不到该数据集文件" }
        do {
            try fm.removeItem(at: target)
        } catch {
            return "删除失败：" + error.localizedDescription
        }
        VGLog.write("meta.external.remove file=\(target.lastPathComponent)")
        return nil
    }
}

// MARK: - 标题匹配（保守：只做规范化后的全等/包含，不猜）

struct VGExternalMetaMatch: Identifiable, Hashable {
    let datasetLabel: String
    let sourceId: String
    let entry: VGExternalMetaEntry
    let score: Int

    var id: String { datasetLabel + "::" + sourceId + "::" + entry.id }
}

enum VGExternalMetaMatcher {
    /// 去掉【】[]（）()「」『』等成对括号及其内容（汉化/版本标注常写在括号里）
    static func stripBrackets(_ text: String) -> String {
        var out = ""
        var depth = 0
        let openSet: Set<Character> = ["【", "[", "(", "（", "［", "「", "『"]
        let closeSet: Set<Character> = ["】", "]", ")", "）", "］", "」", "』"]
        for ch in text {
            if openSet.contains(ch) { depth += 1; continue }
            if closeSet.contains(ch) { if depth > 0 { depth -= 1 }; continue }
            if depth == 0 { out.append(ch) }
        }
        return out
    }

    /// 兼容字形折叠 + 小写 + 仅保留字母数字（含 CJK 与全角折叠后的字符）
    static func normalize(_ text: String) -> String {
        let folded = text.precomposedStringWithCompatibilityMapping.lowercased()
        var out = ""
        for scalar in folded.unicodeScalars {
            if CharacterSet.alphanumerics.contains(scalar) { out.unicodeScalars.append(scalar) }
        }
        return out
    }

    static func normalizedTitle(_ text: String) -> String {
        return normalize(stripBrackets(text))
    }

    static func score(gameTitle: String, entry: VGExternalMetaEntry) -> Int {
        let target = normalizedTitle(gameTitle)
        if target.isEmpty { return 0 }
        var best = 0
        var titles: [String] = [entry.title]
        if let alts = entry.altTitles { titles.append(contentsOf: alts) }
        for raw in titles {
            let cand = normalizedTitle(raw)
            if cand.isEmpty { continue }
            if cand == target { return 100 }
            let shorter = cand.count <= target.count ? cand : target
            let longer = cand.count <= target.count ? target : cand
            if shorter.count >= 4 && longer.contains(shorter) { best = max(best, 70) }
        }
        return best
    }

    static func bestMatches(gameTitle: String, datasets: [VGExternalMetaDataset], limit: Int = 6) -> [VGExternalMetaMatch] {
        var out: [VGExternalMetaMatch] = []
        for ds in datasets {
            let label = ds.sourceId + " " + ds.version
            for entry in ds.entries {
                let s = score(gameTitle: gameTitle, entry: entry)
                if s > 0 {
                    out.append(VGExternalMetaMatch(datasetLabel: label, sourceId: ds.sourceId, entry: entry, score: s))
                    if out.count > 2000 { break }
                }
            }
        }
        out.sort { lhs, rhs in
            if lhs.score != rhs.score { return lhs.score > rhs.score }
            return lhs.entry.title.localizedStandardCompare(rhs.entry.title) == .orderedAscending
        }
        return Array(out.prefix(limit))
    }
}

// MARK: - 每游戏外部元数据关联记录（UserDefaults；前缀 vgemu.meta.external.）

struct VGExternalMetaField: Codable, Hashable {
    var key: String
    var value: String
}

struct VGExternalMetaRecord: Codable, Equatable {
    var sourceId: String = ""
    var externalId: String = ""
    var title: String = ""
    var license: String = ""
    var fields: [VGExternalMetaField] = []
    var note: String = ""
    var updatedAt: Double = 0

    var isEmpty: Bool {
        return sourceId.isEmpty && externalId.isEmpty && title.isEmpty && note.isEmpty && fields.isEmpty
    }
}

enum VGExternalMetaStore {
    static let prefix = "vgemu.meta.external."

    private static var defaults: UserDefaults { UserDefaults.standard }

    static func record(for root: String) -> VGExternalMetaRecord {
        guard !root.isEmpty, let data = defaults.data(forKey: prefix + root),
              let rec = try? JSONDecoder().decode(VGExternalMetaRecord.self, from: data) else {
            return VGExternalMetaRecord()
        }
        return rec
    }

    static func save(_ rec: VGExternalMetaRecord, for root: String) {
        guard !root.isEmpty else { return }
        if rec.isEmpty {
            defaults.removeObject(forKey: prefix + root)
            VGLog.write("meta.external.clear root=\(root)")
            return
        }
        var copy = rec
        copy.updatedAt = Date().timeIntervalSince1970
        if let data = try? JSONEncoder().encode(copy) {
            defaults.set(data, forKey: prefix + root)
            VGLog.write("meta.external.save root=\(root) source=\(copy.sourceId.isEmpty ? "none" : copy.sourceId) id=\(copy.externalId.isEmpty ? "none" : copy.externalId) fields=\(copy.fields.count)")
        }
    }

    static func clear(for root: String) {
        guard !root.isEmpty else { return }
        defaults.removeObject(forKey: prefix + root)
        VGLog.write("meta.external.clear root=\(root)")
    }

    /// 由候选条目生成记录（字段排好序，便于展示）
    static func record(from match: VGExternalMetaMatch, license: String) -> VGExternalMetaRecord {
        var fields: [VGExternalMetaField] = []
        if let raw = match.entry.fields {
            for key in raw.keys.sorted() {
                if let value = raw[key], !value.isEmpty {
                    fields.append(VGExternalMetaField(key: key, value: value))
                }
            }
        }
        return VGExternalMetaRecord(sourceId: match.sourceId, externalId: match.entry.id, title: match.entry.title,
                                    license: license, fields: fields, note: "", updatedAt: 0)
    }
}
