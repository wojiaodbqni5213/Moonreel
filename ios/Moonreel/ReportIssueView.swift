// Moonreel iOS — F-09 一键问题报告（打包诊断 + 最近日志 + 设备/游戏信息为 txt / zip，用 ShareLink 分享）
// 复用 DiagnosticsView 的 VGDiagnosticsSnapshot 与 VGLog 导出能力；只写 App 自己的 Documents/IssueReports/。
import SwiftUI
import UIKit

enum VGIssueCategory: Int, CaseIterable, Identifiable {
    case start = 0
    case blackScreen
    case crash
    case text
    case audio
    case performance
    case other

    var id: Int { rawValue }

    var title: String {
        switch self {
        case .start: return "启动失败 / 提示错误"
        case .blackScreen: return "黑屏 / 画面异常"
        case .crash: return "闪退 / 卡死"
        case .text: return "文本乱码 / 缺字 / 字体"
        case .audio: return "没有声音 / 爆音"
        case .performance: return "卡顿 / 发热 / 耗电"
        case .other: return "其他问题或建议"
        }
    }

    var logName: String {
        switch self {
        case .start: return "start"
        case .blackScreen: return "display"
        case .crash: return "crash"
        case .text: return "text"
        case .audio: return "audio"
        case .performance: return "perf"
        case .other: return "other"
        }
    }
}

struct VGIssueReportFile: Identifiable, Hashable {
    let name: String
    let url: URL
    let byteCount: Int
    let createdAt: Date
    let isZip: Bool

    var id: String { name }
    var createdText: String { VGToolbox.dateTimeText(createdAt) }
}

private struct VGIssueManifest: Codable {
    var version: Int
    var createdAtText: String
    var category: String
    var title: String
    var appVersion: String
    var appBuild: String
    var iosVersion: String
    var deviceModel: String
    var gameTitle: String
    var gameEngine: String
    var gameRoot: String
    var hasGame: Bool
    var logBytes: Int
    var logLines: Int
}

/// 问题报告生成器：同步重活（调用方放后台队列），输出 txt 与 zip 到 Documents/IssueReports/
enum VGIssueReportBuilder {
    static var reportsRoot: URL {
        return VGToolbox.docs.appendingPathComponent("IssueReports", isDirectory: true)
    }

    private static func configLines(for root: String) -> [String] {
        let info = VGInspectGameConfig(root)
        func flag(_ key: String) -> Bool {
            if let n = info[key] as? NSNumber { return n.boolValue }
            if let b = info[key] as? Bool { return b }
            return false
        }
        func text(_ key: String) -> String {
            return (info[key] as? String) ?? ""
        }
        var lines: [String] = []
        lines.append("关联游戏目录：" + root)
        lines.append("vgemu_config.json：present=" + (flag("present") ? "yes" : "no") + " loaded=" + (flag("loaded") ? "yes" : "no") + " valid=" + (flag("valid") ? "yes" : "no"))
        let cfgError = text("error")
        if !cfgError.isEmpty { lines.append("配置错误：" + cfgError) }
        lines.append("文本编码：" + text("encodingName") + "（来源 " + text("encodingSource") + "）· 进程 env 编码：" + text("envEncoding"))
        lines.append("字体文件：" + text("fontFile") + "（来源 " + text("fontSource") + "）· 已解析=" + (flag("fontResolved") ? "yes" : "no") + " · 路径：" + text("fontPath"))
        let fontError = text("fontError")
        if !fontError.isEmpty { lines.append("字体错误：" + fontError) }
        lines.append("进程 env 字体：" + text("envFontFile"))
        if let notes = info["notes"] as? [String], !notes.isEmpty {
            lines.append("配置备注：" + notes.joined(separator: "；"))
        }
        return lines
    }

    private static func gameLines(for game: VGToolGame) -> [String] {
        var lines: [String] = []
        lines.append("游戏标题：" + game.displayTitle)
        lines.append("引擎标识：" + game.engine + "（" + game.engineName + "）")
        lines.append("目录名：" + game.dirName)
        let stats = VGPlayStats.stats(for: game.root)
        lines.append("游玩统计：累计 " + VGPlayStats.formattedDuration(stats.totalSeconds) + " · " + String(stats.playCount) + " 次 · 最近游玩 " + VGPlayStats.formattedDateTime(stats.lastPlayedAt))
        lines.append("外置辅助：" + VGPerGameAssist.summary(for: game.root) + " · " + VGPerGameAssist.assistReport(for: game.root))
        lines.append("生效状态：" + VGPerGameAssist.statusLine(for: game.root))
        lines.append(contentsOf: configLines(for: game.root))
        return lines
    }

    private static func summaryText(_ s: VGDiagnosticsSnapshot) -> String {
        var lines: [String] = []
        lines.append("Moonreel iOS 诊断摘要")
        lines.append("应用版本：" + s.version + "（构建 " + s.build + "）· " + s.bundleID)
        lines.append("")
        lines.append("【设备与运行环境】")
        lines.append(contentsOf: s.deviceLines)
        lines.append("")
        lines.append("【引擎与渲染后端】")
        lines.append(contentsOf: s.environmentLines)
        lines.append("")
        lines.append("【外置设置摘要】")
        lines.append(contentsOf: s.settingsLines)
        if !s.extraSettingKeys.isEmpty {
            lines.append("")
            lines.append("【其他外置设置键】")
            lines.append(contentsOf: s.extraSettingKeys)
        }
        lines.append("")
        lines.append("【游玩统计】")
        lines.append(contentsOf: s.statsLines)
        lines.append("")
        lines.append("【每游戏外置辅助偏好】")
        lines.append(contentsOf: s.assistLines)
        lines.append("")
        lines.append("【每游戏外置配置只读诊断（vgemu_config.json + 启动前 env）】")
        lines.append(contentsOf: s.configLines)
        return lines.joined(separator: "\n")
    }

    /// 生成问题报告 txt + zip；失败返回 nil。可在任意后台队列调用。
    static func build(category: VGIssueCategory, title rawTitle: String, detail: String, expected: String, game: VGToolGame?) -> VGIssueReportFile? {
        let fm = FileManager.default
        let now = Date()
        // 复用诊断页快照：同时会在 Documents/Diagnostics/ 下生成一份完整诊断报告
        let snapshot = VGDiagnosticsSnapshot.load()
        let title = rawTitle.trimmingCharacters(in: .whitespacesAndNewlines)
        let detailText = detail.trimmingCharacters(in: .whitespacesAndNewlines)
        let expectedText = expected.trimmingCharacters(in: .whitespacesAndNewlines)
        let logTail = VGLog.readTail(maxBytes: 150_000)
        let logLines = logTail.split(separator: "\n", omittingEmptySubsequences: true).count

        var lines: [String] = []
        lines.append("Moonreel iOS 问题报告")
        lines.append("生成时间：" + VGToolbox.isoText(now) + "（" + VGToolbox.dateTimeText(now) + "）")
        lines.append("")
        lines.append("=== 用户填写 ===")
        lines.append("问题分类：" + category.title)
        lines.append("标题：" + (title.isEmpty ? "（未填写）" : title))
        lines.append("详细描述：")
        lines.append(detailText.isEmpty ? "（未填写）" : detailText)
        lines.append("期望表现：")
        lines.append(expectedText.isEmpty ? "（未填写）" : expectedText)
        lines.append("")
        lines.append("=== 应用与设备 ===")
        lines.append("应用版本：" + snapshot.version + "（构建 " + snapshot.build + "）· " + snapshot.bundleID)
        lines.append("系统与设备：iOS " + snapshot.system + " · " + snapshot.model + "（" + VGLog.deviceIdiomText + "）")
        lines.append("启动次数：第 " + String(max(1, snapshot.launchCount)) + " 次")
        lines.append("日志文件：Documents/vgemu.log · 当前 " + String(snapshot.logBytes) + " 字节 · 最近写入 " + VGToolbox.dateTimeText(snapshot.logModified))
        lines.append("")
        lines.append("=== 设备与运行环境 ===")
        lines.append(contentsOf: snapshot.deviceLines)
        lines.append("")
        if let game {
            lines.append("=== 关联游戏 ===")
            lines.append(contentsOf: gameLines(for: game))
            lines.append("")
        } else {
            lines.append("=== 关联游戏 ===")
            lines.append("（未选择具体游戏）")
            lines.append("")
        }
        lines.append("=== 引擎与渲染后端 ===")
        lines.append(contentsOf: snapshot.environmentLines)
        lines.append("")
        lines.append("=== 外置设置摘要（仅辅助，游戏内优先） ===")
        lines.append(contentsOf: snapshot.settingsLines)
        if !snapshot.extraSettingKeys.isEmpty {
            lines.append("")
            lines.append("-- 其他外置设置键 --")
            lines.append(contentsOf: snapshot.extraSettingKeys)
        }
        lines.append("")
        lines.append("=== 游玩统计 ===")
        lines.append(contentsOf: snapshot.statsLines)
        lines.append("")
        lines.append("=== 每游戏外置辅助偏好 ===")
        lines.append(contentsOf: snapshot.assistLines)
        lines.append("")
        lines.append("=== 每游戏外置配置只读诊断 ===")
        lines.append(contentsOf: snapshot.configLines)
        lines.append("")
        lines.append("=== 最近启动与引擎（面包屑） ===")
        if snapshot.breadcrumbs.isEmpty {
            lines.append("（暂无启动面包屑）")
        } else {
            for entry in snapshot.breadcrumbs {
                lines.append(entry.timeText + "  " + entry.message)
            }
        }
        lines.append("")
        lines.append("=== 最近日志原文（最多 150 KB，共 " + String(logLines) + " 行） ===")
        lines.append(logTail.isEmpty ? "（暂无日志）" : logTail)
        let reportText = lines.joined(separator: "\n") + "\n"

        do {
            try fm.createDirectory(at: reportsRoot, withIntermediateDirectories: true)
        } catch {
            VGLog.write("diag.report.fail reason=create-dir")
            return nil
        }
        let stamp = VGToolbox.stampText(now)
        let baseName = "moonreel-issue-" + stamp
        let txtURL = reportsRoot.appendingPathComponent(baseName + ".txt")
        let zipURL = reportsRoot.appendingPathComponent(baseName + ".zip")
        do {
            try reportText.write(to: txtURL, atomically: true, encoding: .utf8)
        } catch {
            VGLog.write("diag.report.fail reason=write-txt")
            return nil
        }

        // 打包 zip：报告 + 诊断摘要 + 日志原文 + 机器可读清单
        let manifest = VGIssueManifest(version: 1, createdAtText: VGToolbox.isoText(now), category: category.logName,
                                       title: title, appVersion: snapshot.version, appBuild: snapshot.build,
                                       iosVersion: snapshot.system, deviceModel: snapshot.model,
                                       gameTitle: game?.displayTitle ?? "", gameEngine: game?.engine ?? "",
                                       gameRoot: game?.root ?? "", hasGame: game != nil,
                                       logBytes: reportText.utf8.count, logLines: logLines)
        let enc = JSONEncoder()
        enc.outputFormatting = [.prettyPrinted, .sortedKeys]
        let manifestData = (try? enc.encode(manifest)) ?? Data("{}".utf8)
        let entries: [VGZipEntry] = [
            VGZipEntry(path: "issue-report.txt", isDirectory: false, data: Data(reportText.utf8), modified: now),
            VGZipEntry(path: "diagnostics-summary.txt", isDirectory: false, data: Data(summaryText(snapshot).utf8), modified: now),
            VGZipEntry(path: "vgemu.log", isDirectory: false, data: Data(logTail.utf8), modified: snapshot.logModified ?? now),
            VGZipEntry(path: "manifest.json", isDirectory: false, data: manifestData, modified: now)
        ]
        var zipBytes = 0
        do {
            zipBytes = try VGZipWriter.write(entries: entries, to: zipURL)
        } catch {
            VGLog.write("diag.report.zip.fail reason=\(error.localizedDescription)")
            try? fm.removeItem(at: zipURL)
        }
        pruneReports(keeping: 6)
        let txtBytes = reportText.utf8.count
        VGLog.write("diag.report file=" + baseName + ".txt bytes=" + String(txtBytes) + " zipBytes=" + String(zipBytes) + " category=" + category.logName + " hasGame=" + (game != nil ? "yes" : "no"))
        return VGIssueReportFile(name: baseName + ".txt", url: txtURL, byteCount: txtBytes, createdAt: now, isZip: false)
    }

    private static func pruneReports(keeping: Int) {
        let fm = FileManager.default
        let keys: [URLResourceKey] = [.contentModificationDateKey]
        guard let files = try? fm.contentsOfDirectory(at: reportsRoot, includingPropertiesForKeys: keys, options: [.skipsHiddenFiles]) else { return }
        let issued = files.filter { $0.lastPathComponent.hasPrefix("moonreel-issue-") }.sorted { lhs, rhs in
            let ld = (try? lhs.resourceValues(forKeys: Set(keys)))?.contentModificationDate ?? Date.distantPast
            let rd = (try? rhs.resourceValues(forKeys: Set(keys)))?.contentModificationDate ?? Date.distantPast
            return ld > rd
        }
        // 每次生成同时产生一份 txt 与一份 zip：按时间保留最近 keeping 组
        let txts = issued.filter { $0.pathExtension.lowercased() == "txt" }
        let zips = issued.filter { $0.pathExtension.lowercased() == "zip" }
        for old in txts.dropFirst(keeping) { try? fm.removeItem(at: old) }
        for old in zips.dropFirst(keeping) { try? fm.removeItem(at: old) }
    }

    /// 最近生成的问题报告文件（txt 与 zip 分列，按时间倒序）
    static func recentReports(limit: Int = 6) -> (txt: [VGIssueReportFile], zip: [VGIssueReportFile]) {
        let fm = FileManager.default
        let keys: [URLResourceKey] = [.contentModificationDateKey, .fileSizeKey]
        let files = (try? fm.contentsOfDirectory(at: reportsRoot, includingPropertiesForKeys: keys, options: [.skipsHiddenFiles])) ?? []
        var txt: [VGIssueReportFile] = []
        var zip: [VGIssueReportFile] = []
        for f in files where f.lastPathComponent.hasPrefix("moonreel-issue-") {
            let values = try? f.resourceValues(forKeys: Set(keys))
            let created = values?.contentModificationDate ?? Date.distantPast
            let bytes = values?.fileSize ?? 0
            let ext = f.pathExtension.lowercased()
            if ext == "txt" {
                txt.append(VGIssueReportFile(name: f.lastPathComponent, url: f, byteCount: bytes, createdAt: created, isZip: false))
            } else if ext == "zip" {
                zip.append(VGIssueReportFile(name: f.lastPathComponent, url: f, byteCount: bytes, createdAt: created, isZip: true))
            }
        }
        txt.sort { $0.createdAt > $1.createdAt }
        zip.sort { $0.createdAt > $1.createdAt }
        return (Array(txt.prefix(limit)), Array(zip.prefix(limit)))
    }
}

struct ReportIssueView: View {
    @State private var category: VGIssueCategory = .other
    @State private var title = ""
    @State private var detail = ""
    @State private var expected = ""
    @State private var games: [VGToolGame] = []
    @State private var gameIndex: Int = 0          // 0 = 不关联游戏；其余为 games[index - 1]
    @State private var report: VGIssueReportFile?
    @State private var zips: [VGIssueReportFile] = []
    @State private var historyTXT: [VGIssueReportFile] = []
    @State private var historyZIP: [VGIssueReportFile] = []
    @State private var busy = false
    @State private var errorText: String?
    @State private var notice: String?

    private var selectedGame: VGToolGame? {
        if gameIndex >= 1 && gameIndex <= games.count { return games[gameIndex - 1] }
        return nil
    }

    var body: some View {
        Form {
            Section {
                Picker("问题分类", selection: $category) {
                    ForEach(VGIssueCategory.allCases) { item in
                        Text(item.title).tag(item)
                    }
                }
                .pickerStyle(.menu)
                .frame(minHeight: 36)
                .accessibilityLabel("问题分类")

                TextField("一句话标题（可选）", text: $title)
                    .textInputAutocapitalization(.never)
                    .autocorrectionDisabled()
                    .accessibilityLabel("问题标题")

                VStack(alignment: .leading, spacing: 4) {
                    Text("详细描述（现象、操作步骤、出现位置）")
                        .font(.caption)
                        .foregroundStyle(.secondary)
                    TextEditor(text: $detail)
                        .frame(minHeight: 110)
                        .font(.footnote)
                        .accessibilityLabel("问题详细描述")
                }

                TextField("期望表现（可选）", text: $expected)
                    .textInputAutocapitalization(.never)
                    .autocorrectionDisabled()
                    .accessibilityLabel("期望表现")
            } header: {
                Text("问题描述")
            } footer: {
                Text("描述越具体越好：在哪部游戏、做了什么操作、看到什么提示或画面。描述只写进本机报告文件，不会自动发送到任何服务器。")
            }

            Section {
                Picker("关联游戏", selection: $gameIndex) {
                    Text("不关联具体游戏").tag(0)
                    ForEach(games.indices, id: \.self) { index in
                        Text(games[index].displayTitle + "（" + games[index].engineName + "）").tag(index + 1)
                    }
                }
                .pickerStyle(.navigationLink)
                .frame(minHeight: 36)
                .accessibilityLabel("关联游戏")
                if let game = selectedGame {
                    VStack(alignment: .leading, spacing: 3) {
                        Text("将附带：" + game.displayTitle)
                            .font(.footnote.weight(.semibold))
                            .foregroundStyle(VGToolPalette.ink)
                            .lineLimit(2)
                        Text("引擎 " + game.engineName + " · 目录 " + game.dirName + " · 每游戏外置辅助 / game_config 只读诊断 / 游玩统计")
                            .font(.caption2)
                            .foregroundStyle(.secondary)
                            .fixedSize(horizontal: false, vertical: true)
                    }
                    .padding(.vertical, 2)
                }
            } header: {
                Text("关联游戏（可选）")
            }

            Section {
                if busy {
                    HStack(spacing: 10) {
                        ProgressView()
                        Text("正在生成问题报告…").font(.footnote).foregroundStyle(VGToolPalette.ink)
                    }
                } else {
                    Button {
                        generate()
                    } label: {
                        Label("生成问题报告（txt + zip）", systemImage: "exclamationmark.bubble.fill")
                            .font(.subheadline.weight(.semibold))
                            .foregroundStyle(.white)
                            .frame(maxWidth: .infinity, minHeight: 44)
                            .background(VGToolPalette.accent, in: RoundedRectangle(cornerRadius: 12))
                    }
                    .buttonStyle(.plain)
                    .accessibilityLabel("生成问题报告")
                }
                if let errorText {
                    Label(errorText, systemImage: "exclamationmark.triangle.fill")
                        .font(.footnote)
                        .foregroundStyle(Color.red.opacity(0.85))
                        .fixedSize(horizontal: false, vertical: true)
                }
                if let notice {
                    Label(notice, systemImage: "checkmark.circle.fill")
                        .font(.footnote)
                        .foregroundStyle(Color(red: 0.22, green: 0.48, blue: 0.26))
                        .fixedSize(horizontal: false, vertical: true)
                }
                if let report {
                    VStack(alignment: .leading, spacing: 8) {
                        Text("已生成：" + report.name)
                            .font(.footnote.weight(.semibold))
                            .foregroundStyle(VGToolPalette.ink)
                            .lineLimit(2)
                            .truncationMode(.middle)
                        Text(VGToolbox.dateTimeText(report.createdAt) + " · 文本 " + VGToolbox.bytesText(report.byteCount) + (zips.isEmpty ? "" : " · zip " + VGToolbox.bytesText(zips.reduce(0) { $0 + $1.byteCount })))
                            .font(.caption2)
                            .foregroundStyle(.secondary)
                        HStack(spacing: 10) {
                            ShareLink(item: report.url) {
                                Label("分享文本报告", systemImage: "square.and.arrow.up")
                                    .font(.footnote.weight(.semibold))
                                    .foregroundStyle(.white)
                                    .frame(maxWidth: .infinity, minHeight: 44)
                                    .background(VGToolPalette.accent, in: RoundedRectangle(cornerRadius: 12))
                            }
                            .buttonStyle(.plain)
                            .accessibilityLabel("分享问题报告文本")
                            if let zip = zips.first {
                                ShareLink(item: zip.url) {
                                    Label("分享 zip 包", systemImage: "doc.zipper")
                                        .font(.footnote.weight(.semibold))
                                        .foregroundStyle(VGToolPalette.accentDeep)
                                        .frame(maxWidth: .infinity, minHeight: 44)
                                        .background(VGToolPalette.soft, in: RoundedRectangle(cornerRadius: 12))
                                }
                                .buttonStyle(.plain)
                                .accessibilityLabel("分享问题报告 zip 包")
                            }
                        }
                    }
                    .padding(10)
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .background(VGToolPalette.warm, in: RoundedRectangle(cornerRadius: 12))
                }
            } header: {
                Text("生成与分享")
            } footer: {
                Text("报告包含：你填写的描述、App 版本与设备环境、引擎与渲染后端、外置设置摘要、游玩统计、每游戏外置辅助与只读配置诊断、最近启动面包屑、最近日志原文（最多 150 KB，可能含游戏目录路径与文件名，不含游戏素材）。文件保存在 Documents/IssueReports/，最多保留最近 6 组；只有你点「分享」时才会交给其他 App。")
            }

            if !historyTXT.isEmpty {
                Section {
                    ForEach(historyTXT) { item in
                        HStack(spacing: 8) {
                            VStack(alignment: .leading, spacing: 2) {
                                Text(item.name)
                                    .font(.caption)
                                    .foregroundStyle(VGToolPalette.ink)
                                    .lineLimit(1)
                                    .truncationMode(.middle)
                                Text(item.createdText + " · " + VGToolbox.bytesText(item.byteCount))
                                    .font(.caption2)
                                    .foregroundStyle(.secondary)
                            }
                            Spacer(minLength: 4)
                            let zipMatch = historyZIP.first { $0.name == String(item.name.dropLast(4)) + ".zip" }
                            if let zipMatch {
                                ShareLink(item: zipMatch.url) {
                                    Image(systemName: "doc.zipper")
                                        .frame(width: 36, height: 36)
                                }
                                .accessibilityLabel("分享 " + zipMatch.name)
                            }
                            ShareLink(item: item.url) {
                                Image(systemName: "square.and.arrow.up")
                                    .frame(width: 36, height: 36)
                            }
                            .accessibilityLabel("分享 " + item.name)
                        }
                    }
                } header: {
                    Text("最近生成的问题报告")
                }
            }
        }
        .tint(VGToolPalette.accent)
        .navigationTitle("问题报告")
        .navigationBarTitleDisplayMode(.inline)
        .onAppear { reload() }
    }

    private func reload() {
        games = VGToolbox.games()
        if gameIndex > games.count { gameIndex = 0 }
        let recent = VGIssueReportBuilder.recentReports()
        historyTXT = recent.txt
        historyZIP = recent.zip
    }

    private func generate() {
        let cleanTitle = title.trimmingCharacters(in: .whitespacesAndNewlines)
        let cleanDetail = detail.trimmingCharacters(in: .whitespacesAndNewlines)
        let cleanExpected = expected.trimmingCharacters(in: .whitespacesAndNewlines)
        if cleanTitle.isEmpty && cleanDetail.isEmpty && cleanExpected.isEmpty {
            errorText = "请至少填写一句话标题或详细描述，方便定位问题。"
            notice = nil
            return
        }
        errorText = nil
        notice = nil
        busy = true
        let chosenCategory = category
        let chosenGame = selectedGame
        DispatchQueue.global(qos: .userInitiated).async {
            let file = VGIssueReportBuilder.build(category: chosenCategory, title: cleanTitle, detail: cleanDetail, expected: cleanExpected, game: chosenGame)
            let recent = VGIssueReportBuilder.recentReports()
            DispatchQueue.main.async {
                busy = false
                if let file {
                    report = file
                    zips = recent.zip.filter { $0.name == String(file.name.dropLast(4)) + ".zip" }
                    historyTXT = recent.txt
                    historyZIP = recent.zip
                    notice = "报告已生成到 Documents/IssueReports/；点下方按钮分享。"
                } else {
                    errorText = "生成报告失败，请确认设备存储空间后重试。"
                }
            }
        }
    }
}
