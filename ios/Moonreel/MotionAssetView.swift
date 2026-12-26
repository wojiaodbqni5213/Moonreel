// Moonreel iOS — R10-17 E-mote / Live2D 动态立绘资产识别（只读占位；不渲染、不链接任何专有 SDK）
// 只做只读扫描与分类提示：识别到动态立绘资产 ≠ 可以播放。Live2D Cubism SDK 与 E-mote SDK 均为专有软件，Moonreel 未链接、未引入。
import SwiftUI

// MARK: - 分类模型

enum VGMotionFormat: String, Hashable {
    case live2dCubism3 = "Live2D Cubism 3+"
    case live2dCubism2 = "Live2D Cubism 2"
    case emote = "E-mote"
    case m2Container = "M2 PSB 容器"

    var isLive2D: Bool { self == .live2dCubism3 || self == .live2dCubism2 }
    var isEmoteRelated: Bool { self == .emote || self == .m2Container }
    var badge: String { rawValue }
}

enum VGMotionConfidence: String, Hashable {
    case high = "高"
    case medium = "中"
    case low = "低"
}

struct VGMotionClassification {
    let format: VGMotionFormat
    let confidence: VGMotionConfidence
    let evidence: String
}

struct VGMotionHit: Identifiable, Hashable {
    let relativePath: String
    let fileName: String
    let formatRaw: String
    let formatLabel: String
    let confidenceRaw: String
    let evidence: String
    let byteCount: Int

    var id: String { relativePath }
}

struct VGMotionScanResult {
    let gameTitle: String
    let hits: [VGMotionHit]
    let scannedFiles: Int
    let truncated: Bool
    let elapsed: Double

    var live2dCount: Int { hits.filter { $0.formatRaw == VGMotionFormat.live2dCubism3.rawValue || $0.formatRaw == VGMotionFormat.live2dCubism2.rawValue }.count }
    var emoteCount: Int { hits.filter { $0.formatRaw == VGMotionFormat.emote.rawValue || $0.formatRaw == VGMotionFormat.m2Container.rawValue }.count }
    var highConfidenceCount: Int { hits.filter { $0.confidenceRaw == VGMotionConfidence.high.rawValue }.count }

    var summary: String {
        if hits.isEmpty {
            return scannedFiles >= VGMotionDetector.maxScannedFiles
                ? "已扫描前 " + String(scannedFiles) + " 个文件（达到上限），未发现动态立绘特征文件。"
                : "未发现 Live2D / E-mote 特征文件（已扫描 " + String(scannedFiles) + " 个文件）。"
        }
        return "发现 " + String(hits.count) + " 个特征文件：Live2D " + String(live2dCount) + " 个 · E-mote/PSB " + String(emoteCount) + " 个 · 高置信 " + String(highConfidenceCount) + " 个（扫描 " + String(scannedFiles) + " 个文件）"
    }
}

// MARK: - 只读识别器

enum VGMotionDetector {
    /// 单次扫描的文件数上限，避免超大目录卡住界面
    static let maxScannedFiles = 8000

    static let statusLine = "仅资产识别（占位）：不渲染动态立绘"
    static let honestyNote = "识别到这些文件只说明游戏可能使用动态立绘。Moonreel 目前不解析、不渲染 Live2D / E-mote 模型，也没有链接 Live2D Cubism SDK 或引入 E-mote SDK；游戏画面仍以引擎现有能力为准，不会因为这里列出文件而变成可播放。"
    /// R11-20 评估结论（详见 G:/VGEmuTmp/r11/R11-20/emote_live2d_r11_addendum.md）：宽松许可社区替代存在但尚未集成
    static let alternativesNote = "R11 评估：社区出现了宽松许可（MIT）的 Live2D Cubism 兼容运行时——PurismCore（C99，仅 Core 层：加载/求值，不含渲染与动作框架）、Mochi2D-Native（C++，含 Metal 后端，仍为开发中），但都是 2026 年的新项目：尚未接入 Moonreel，未在真机验证，Mochi2D-Native 的 README 还提示部分模型技术可能涉及第三方专利。本轮不引入、不链接任何运行时；E-mote 未找到宽松许可的开源渲染实现（FreeMote 为 CC BY-NC-SA 非商业许可）。识别结果仅供参考。"

    /// 判据表（界面与评估文档共用；高/中/低表示证据强度，不是支持程度）
    static let rules: [(ext: String, format: VGMotionFormat, confidence: VGMotionConfidence, evidence: String)] = [
        ("moc3", .live2dCubism3, .high, "文件头 MOC3（Cubism 3/4/5 模型二进制）"),
        ("model3.json", .live2dCubism3, .high, "Cubism 3+ 模型清单 .model3.json"),
        ("motion3.json", .live2dCubism3, .medium, "Cubism 3+ 动作数据 .motion3.json"),
        ("physics3.json", .live2dCubism3, .medium, "Cubism 3+ 物理设定 .physics3.json"),
        ("cdi3.json", .live2dCubism3, .medium, "Cubism 3+ 参数显示设定 .cdi3.json"),
        ("exp3.json", .live2dCubism3, .medium, "Cubism 3+ 表情数据 .exp3.json"),
        ("pose3.json", .live2dCubism3, .medium, "Cubism 3+ 姿势数据 .pose3.json"),
        ("userdata3.json", .live2dCubism3, .low, "Cubism 3+ 用户数据 .userdata3.json"),
        ("moc", .live2dCubism2, .high, "文件头 moc（Cubism 2.1 模型二进制）"),
        ("model.json", .live2dCubism2, .medium, "Cubism 2 模型设定常见文件名 .model.json"),
        ("physics.json", .live2dCubism2, .low, "通用名 .physics.json，可能属于 Live2D 2 或其他引擎"),
        ("pose.json", .live2dCubism2, .low, "通用名 .pose.json，可能属于 Live2D 2 或其他引擎"),
        ("mtn", .live2dCubism2, .low, "扩展名 .mtn：Live2D 2 动作文本常见，也有其他引擎使用"),
        ("emo", .emote, .medium, "扩展名 .emo：E-mote 模型/动作数据常见（未做二进制结构校验）"),
        ("psb", .m2Container, .low, "M2 PSB 容器（E-mote 纹理/资源常见，也被 KrkrZ 使用；按文件头 PSB\\0 佐证）")
    ]

    static func headerMatches(_ header: Data, _ bytes: [UInt8]) -> Bool {
        if header.count < bytes.count { return false }
        return Array(header.prefix(bytes.count)) == bytes
    }

    static func headerPrefix(of url: URL, count: Int = 16) -> Data {
        guard let fh = try? FileHandle(forReadingFrom: url) else { return Data() }
        defer { try? fh.close() }
        return (try? fh.read(upToCount: count)) ?? Data()
    }

    static func classify(fileName: String, header: Data) -> VGMotionClassification? {
        let lower = fileName.lowercased()
        let ext = (lower as NSString).pathExtension
        // 复合扩展名先判断（如 .model3.json / .motion3.json）
        if lower.hasSuffix(".model3.json") {
            return VGMotionClassification(format: .live2dCubism3, confidence: .high, evidence: "Cubism 3+ 模型清单 .model3.json")
        }
        if lower.hasSuffix(".motion3.json") || lower.hasSuffix(".physics3.json") || lower.hasSuffix(".cdi3.json") ||
            lower.hasSuffix(".exp3.json") || lower.hasSuffix(".pose3.json") || lower.hasSuffix(".userdata3.json") {
            let conf: VGMotionConfidence = lower.hasSuffix(".userdata3.json") ? .low : .medium
            return VGMotionClassification(format: .live2dCubism3, confidence: conf, evidence: "Cubism 3+ 附属 JSON：" + ext)
        }
        if ext == "moc3" {
            if headerMatches(header, [0x4D, 0x4F, 0x43, 0x33]) {
                return VGMotionClassification(format: .live2dCubism3, confidence: .high, evidence: "文件头 MOC3")
            }
            return VGMotionClassification(format: .live2dCubism3, confidence: .medium, evidence: "扩展名 .moc3（文件头不是 MOC3）")
        }
        if ext == "moc" {
            if headerMatches(header, [0x6D, 0x6F, 0x63]) {
                return VGMotionClassification(format: .live2dCubism2, confidence: .high, evidence: "文件头 moc")
            }
            return VGMotionClassification(format: .live2dCubism2, confidence: .medium, evidence: "扩展名 .moc（文件头不是 moc）")
        }
        if lower == "model.json" || lower.hasSuffix(".model.json") {
            return VGMotionClassification(format: .live2dCubism2, confidence: .medium, evidence: "Cubism 2 模型设定常见文件名 .model.json")
        }
        if lower == "physics.json" || lower.hasSuffix(".physics.json") || lower == "pose.json" || lower.hasSuffix(".pose.json") {
            return VGMotionClassification(format: .live2dCubism2, confidence: .low, evidence: "通用名 ." + ext + "（可能属于 Live2D 2 或其他引擎）")
        }
        if ext == "mtn" {
            return VGMotionClassification(format: .live2dCubism2, confidence: .low, evidence: "扩展名 .mtn（有歧义）")
        }
        if ext == "emo" {
            return VGMotionClassification(format: .emote, confidence: .medium, evidence: "扩展名 .emo（E-mote 常见；未做结构校验）")
        }
        if ext == "psb" {
            if headerMatches(header, [0x50, 0x53, 0x42, 0x00]) {
                return VGMotionClassification(format: .m2Container, confidence: .low, evidence: "文件头 PSB\\0：M2 PSB 容器（E-mote 纹理常见，KrkrZ 也使用）")
            }
            return VGMotionClassification(format: .m2Container, confidence: .low, evidence: "扩展名 .psb（文件头不是 PSB\\0）")
        }
        return nil
    }

    /// 递归只读扫描游戏目录；不写任何文件、不执行任何内容
    static func scan(gameTitle: String, gameRoot: URL, limit: Int = maxScannedFiles) -> VGMotionScanResult {
        let started = Date()
        let fm = FileManager.default
        let keys: [URLResourceKey] = [.isRegularFileKey, .fileSizeKey]
        var hits: [VGMotionHit] = []
        var scanned = 0
        var truncated = false
        guard let en = fm.enumerator(at: gameRoot, includingPropertiesForKeys: keys, options: [.skipsHiddenFiles, .skipsPackageDescendants]) else {
            return VGMotionScanResult(gameTitle: gameTitle, hits: [], scannedFiles: 0, truncated: false, elapsed: Date().timeIntervalSince(started))
        }
        let rootPath = gameRoot.standardizedFileURL.path
        let prefix = rootPath.hasSuffix("/") ? rootPath : rootPath + "/"
        for case let url as URL in en {
            guard let vals = try? url.resourceValues(forKeys: Set(keys)), vals.isRegularFile == true else { continue }
            if scanned >= limit {
                truncated = true
                break
            }
            scanned += 1
            let name = url.lastPathComponent
            let ext = url.pathExtension.lowercased()
            var header = Data()
            if ext == "moc" || ext == "moc3" || ext == "psb" {
                header = headerPrefix(of: url, count: 16)
            }
            guard let cls = classify(fileName: name, header: header) else { continue }
            let full = url.standardizedFileURL.path
            let rel = full.hasPrefix(prefix) ? String(full.dropFirst(prefix.count)) : name
            hits.append(VGMotionHit(relativePath: rel, fileName: name, formatRaw: cls.format.rawValue, formatLabel: cls.format.badge,
                                    confidenceRaw: cls.confidence.rawValue, evidence: cls.evidence, byteCount: vals.fileSize ?? 0))
        }
        let order: [String: Int] = [VGMotionFormat.live2dCubism3.rawValue: 0, VGMotionFormat.live2dCubism2.rawValue: 1,
                                     VGMotionFormat.emote.rawValue: 2, VGMotionFormat.m2Container.rawValue: 3]
        hits.sort { lhs, rhs in
            let lo = order[lhs.formatRaw] ?? 9
            let ro = order[rhs.formatRaw] ?? 9
            if lo != ro { return lo < ro }
            return lhs.relativePath.localizedStandardCompare(rhs.relativePath) == .orderedAscending
        }
        let elapsed = Date().timeIntervalSince(started)
        let live2dTotal = hits.filter { $0.formatRaw == VGMotionFormat.live2dCubism3.rawValue || $0.formatRaw == VGMotionFormat.live2dCubism2.rawValue }.count
        let emoteTotal = hits.filter { $0.formatRaw == VGMotionFormat.emote.rawValue || $0.formatRaw == VGMotionFormat.m2Container.rawValue }.count
        let truncFlag = truncated ? 1 : 0
        VGLog.write("motion.asset.scan root=\(gameRoot.path) hits=\(hits.count) live2d=\(live2dTotal) emote=\(emoteTotal) scanned=\(scanned) truncated=\(truncFlag)")
        return VGMotionScanResult(gameTitle: gameTitle, hits: hits, scannedFiles: scanned, truncated: truncated, elapsed: elapsed)
    }
}

// MARK: - 界面

/// 全局入口：选择游戏 → 查看该游戏的动态立绘资产识别结果
struct MotionAssetHomeView: View {
    @State private var games: [VGToolGame] = []

    var body: some View {
        List {
            Section {
                HStack(alignment: .top, spacing: 10) {
                    Image(systemName: "theatermasks").foregroundStyle(VGToolPalette.accent)
                    VStack(alignment: .leading, spacing: 4) {
                        Text(VGMotionDetector.statusLine)
                            .font(.footnote.weight(.semibold))
                            .foregroundStyle(VGToolPalette.ink)
                        Text("Live2D Cubism SDK 为专有 SDK，Moonreel 不链接；E-mote SDK 未引入。这里只读扫描游戏目录，列出可能的 Live2D / E-mote 资产文件与判据，供评估与排障参考。")
                            .font(.caption)
                            .foregroundStyle(VGToolPalette.ink)
                            .fixedSize(horizontal: false, vertical: true)
                    }
                }
                .padding(10)
                .frame(maxWidth: .infinity, alignment: .leading)
                .background(VGToolPalette.warm, in: RoundedRectangle(cornerRadius: 12))
            } header: {
                Text("动态立绘（只识别，不渲染）")
            }

            Section {
                if games.isEmpty {
                    Text("游戏库还是空的：导入游戏后再来扫描。")
                        .font(.footnote)
                        .foregroundStyle(.secondary)
                } else {
                    ForEach(games) { game in
                        NavigationLink {
                            MotionAssetGameView(game: game)
                        } label: {
                            VStack(alignment: .leading, spacing: 3) {
                                Text(game.displayTitle)
                                    .font(.subheadline.weight(.semibold))
                                    .foregroundStyle(VGToolPalette.ink)
                                    .lineLimit(1)
                                Text(game.engineName + " · " + game.dirName)
                                    .font(.caption)
                                    .foregroundStyle(.secondary)
                                    .lineLimit(1)
                            }
                            .frame(minHeight: 44, alignment: .leading)
                        }
                    }
                }
            } header: {
                Text("选择游戏扫描")
            } footer: {
                Text("扫描只读、最多检查 " + String(VGMotionDetector.maxScannedFiles) + " 个文件；不修改游戏目录，不联网。")
            }
        }
        .tint(VGToolPalette.accent)
        .navigationTitle("动态立绘识别")
        .navigationBarTitleDisplayMode(.inline)
        .onAppear { games = VGToolbox.games() }
    }
}

/// 单游戏动态立绘资产识别结果
struct MotionAssetGameView: View {
    let game: VGToolGame

    @State private var result: VGMotionScanResult?
    @State private var scanning = false

    private var grouped: [(format: String, hits: [VGMotionHit])] {
        guard let result else { return [] }
        var order: [String] = []
        var map: [String: [VGMotionHit]] = [:]
        for hit in result.hits {
            if map[hit.formatRaw] == nil {
                order.append(hit.formatRaw)
                map[hit.formatRaw] = []
            }
            map[hit.formatRaw]?.append(hit)
        }
        return order.map { ($0, map[$0] ?? []) }
    }

    var body: some View {
        List {
            Section {
                VStack(alignment: .leading, spacing: 4) {
                    Text(game.displayTitle)
                        .font(.subheadline.weight(.semibold))
                        .foregroundStyle(VGToolPalette.ink)
                        .lineLimit(2)
                    Text(game.engineName + " · " + game.dirName)
                        .font(.caption)
                        .foregroundStyle(.secondary)
                    Label(VGMotionDetector.statusLine, systemImage: "eye.trianglebadge.exclamationmark")
                        .font(.caption.weight(.semibold))
                        .foregroundStyle(VGToolPalette.accentDeep)
                }
                .padding(.vertical, 2)

                Button {
                    runScan()
                } label: {
                    HStack(spacing: 8) {
                        if scanning { ProgressView() }
                        Label(scanning ? "正在只读扫描…" : "重新扫描", systemImage: "magnifyingglass")
                            .font(.footnote.weight(.semibold))
                            .frame(minHeight: 40)
                    }
                }
                .buttonStyle(.bordered)
                .disabled(scanning)
                .accessibilityLabel("重新扫描动态立绘资产")

                if let result {
                    Text(result.summary)
                        .font(.caption.weight(.semibold))
                        .foregroundStyle(VGToolPalette.ink)
                        .fixedSize(horizontal: false, vertical: true)
                    if result.truncated {
                        Text("已达到扫描上限，结果只覆盖前 " + String(result.scannedFiles) + " 个文件，可能不完整。")
                            .font(.caption2)
                            .foregroundStyle(.orange)
                    }
                }
            } header: {
                Text("扫描结果")
            } footer: {
                Text(VGMotionDetector.honestyNote + "\n" + VGMotionDetector.alternativesNote)
            }

            if let result, result.hits.isEmpty {
                Section {
                    Text("没有发现带动态立绘特征的扩展名或文件头。也可能游戏使用引擎自定义的立绘格式，或资产打包在加密/压缩包内，未在本扫描范围内。")
                        .font(.footnote)
                        .foregroundStyle(.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                }
            }

            ForEach(Array(grouped.enumerated()), id: \.offset) { pair in
                Section {
                    ForEach(pair.element.hits.prefix(80)) { hit in
                        VStack(alignment: .leading, spacing: 3) {
                            HStack(spacing: 6) {
                                Text(hit.confidenceRaw)
                                    .font(.caption2.weight(.semibold))
                                    .foregroundStyle(hit.confidenceRaw == "高" ? VGToolPalette.accentDeep : VGToolPalette.head)
                                    .padding(.horizontal, 5)
                                    .padding(.vertical, 1)
                                    .background(VGToolPalette.soft, in: Capsule())
                                Text(hit.relativePath)
                                    .font(.caption)
                                    .foregroundStyle(VGToolPalette.ink)
                                    .lineLimit(1)
                                    .truncationMode(.middle)
                                Spacer(minLength: 4)
                                Text(VGToolbox.bytesText(hit.byteCount))
                                    .font(.caption2.monospacedDigit())
                                    .foregroundStyle(.secondary)
                            }
                            Text(hit.evidence)
                                .font(.caption2)
                                .foregroundStyle(.secondary)
                                .fixedSize(horizontal: false, vertical: true)
                        }
                        .accessibilityElement(children: .combine)
                    }
                    if pair.element.hits.count > 80 {
                        Text("……另有 " + String(pair.element.hits.count - 80) + " 个同类文件未列出。")
                            .font(.caption2)
                            .foregroundStyle(.secondary)
                    }
                } header: {
                    Text(pair.element.format + "（" + String(pair.element.hits.count) + "）")
                }
            }

            Section {
                ForEach(Array(VGMotionDetector.rules.enumerated()), id: \.offset) { pair in
                    HStack(alignment: .top, spacing: 6) {
                        Text("." + pair.element.ext)
                            .font(.caption2.monospaced())
                            .foregroundStyle(VGToolPalette.accentDeep)
                            .frame(width: 104, alignment: .leading)
                        VStack(alignment: .leading, spacing: 2) {
                            Text(pair.element.format.badge + " · 置信" + pair.element.confidence.rawValue)
                                .font(.caption2.weight(.semibold))
                                .foregroundStyle(VGToolPalette.ink)
                            Text(pair.element.evidence)
                                .font(.caption2)
                                .foregroundStyle(.secondary)
                                .fixedSize(horizontal: false, vertical: true)
                        }
                    }
                }
            } header: {
                Text("识别判据（置信度=证据强度）")
            }
        }
        .tint(VGToolPalette.accent)
        .navigationTitle("动态立绘识别")
        .navigationBarTitleDisplayMode(.inline)
        .onAppear {
            if result == nil && !scanning { runScan() }
        }
    }

    private func runScan() {
        guard !scanning else { return }
        scanning = true
        let title = game.displayTitle
        let rootURL = URL(fileURLWithPath: game.root, isDirectory: true)
        DispatchQueue.global(qos: .userInitiated).async {
            let out = VGMotionDetector.scan(gameTitle: title, gameRoot: rootURL)
            DispatchQueue.main.async {
                result = out
                scanning = false
            }
        }
    }
}
