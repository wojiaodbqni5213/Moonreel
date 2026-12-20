// VGEmu iOS — 轻量日志 + 启动面包屑 + 诊断导出（写到 Documents/vgemu.log，方便真机排查）
// 纯 Swift / Foundation + UIKit，不涉及 core 与 ObjC++ 接口。
import Foundation
import UIKit

/// 解析后的一行日志（时间戳为 Unix 秒）
struct VGLogEntry: Identifiable, Hashable {
    let id = UUID()
    let time: Double
    let message: String

    var timeText: String {
        if time <= 0 { return "--:--:--" }
        let date = Date(timeIntervalSince1970: time)
        return VGLog.clockFormatter.string(from: date)
    }
}

enum VGLog {
    private static let lock = NSLock()
    // 单个日志上限 2 MB；超过后轮转为 vgemu.log.1（只保留 1 个备份）
    private static let maxBytes = 2_000_000
    private static let maxExportLogBytes = 400_000

    // 诊断页「最近启动与引擎」只展示这些面包屑前缀
    static let breadcrumbMarkers: [String] = [
        "app.launch", "game.launch", "game.start", "game.firstframe",
        "game.error", "game.exit", "game.close", "game.assist",
        "import:", "import-fail", "diag.export"
    ]

    private static let url: URL = {
        let docs = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
        return docs.appendingPathComponent("vgemu.log")
    }()

    private static let rotatedURL: URL = {
        let docs = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
        return docs.appendingPathComponent("vgemu.log.1")
    }()

    static let clockFormatter: DateFormatter = {
        let formatter = DateFormatter()
        formatter.locale = Locale(identifier: "en_US_POSIX")
        formatter.dateFormat = "HH:mm:ss"
        return formatter
    }()

    static var fileURL: URL { url }
    static var rotatedFileURL: URL { rotatedURL }

    private static func normalized(_ msg: String) -> String {
        return msg.replacingOccurrences(of: "\r", with: " ")
            .replacingOccurrences(of: "\n", with: " | ")
    }

    static func write(_ msg: String) {
        lock.lock()
        defer { lock.unlock() }
        let line = String(format: "%.3f ", Date().timeIntervalSince1970) + normalized(msg) + "\n"
        guard let data = line.data(using: .utf8) else { return }
        rotateIfNeededLocked(incoming: data.count)
        if let handle = try? FileHandle(forWritingTo: url) {
            _ = try? handle.seekToEnd()
            handle.write(data)
            try? handle.close()
        } else {
            try? data.write(to: url, options: .atomic)
        }
    }

    /// 调用方持有 lock。超过上限时把当前文件改名为 vgemu.log.1，再开新文件。
    private static func rotateIfNeededLocked(incoming: Int) {
        let fm = FileManager.default
        guard let attrs = try? fm.attributesOfItem(atPath: url.path),
              let size = (attrs[.size] as? NSNumber)?.intValue,
              size + incoming > maxBytes else { return }
        try? fm.removeItem(at: rotatedURL)
        try? fm.moveItem(at: url, to: rotatedURL)
    }

    /// 读取日志尾部（最多 maxBytes 字节，按字节截断后丢弃首行残片再按 UTF-8 解码）
    static func readTail(maxBytes: Int = 400_000) -> String {
        lock.lock()
        defer { lock.unlock() }
        guard let handle = try? FileHandle(forReadingFrom: url) else { return "" }
        defer { try? handle.close() }
        let size = (try? handle.seekToEnd()) ?? 0
        if size == 0 { return "" }
        let limit = UInt64(max(1024, maxBytes))
        let start = size > limit ? size - limit : 0
        try? handle.seek(toOffset: start)
        let count = Int(min(limit, size - start))
        var data = handle.readData(ofLength: count)
        if start > 0, let nl = data.firstIndex(of: 0x0A) {
            data = Data(data[data.index(after: nl)...])
        }
        return String(data: data, encoding: .utf8) ?? ""
    }

    static func entries(from text: String, limit: Int? = nil) -> [VGLogEntry] {
        let lines = text.split(separator: "\n", omittingEmptySubsequences: true).map(String.init)
        let selected: [String]
        if let limit {
            let n = max(limit, 0)
            selected = n == 0 ? [] : Array(lines.suffix(n))
        } else {
            selected = lines
        }
        return selected.map { line -> VGLogEntry in
            if let space = line.firstIndex(of: " "), let stamp = Double(String(line[..<space])) {
                let rest = String(line[line.index(after: space)...])
                return VGLogEntry(time: stamp, message: rest)
            }
            return VGLogEntry(time: 0, message: line)
        }
    }

    static func recentEntries(limit: Int = 120) -> [VGLogEntry] {
        let tail = readTail(maxBytes: 200_000)
        return entries(from: tail, limit: limit)
    }

    /// 从解析后的日志中筛出启动/出错/设置等面包屑，保留时间顺序
    static func breadcrumbs(from entries: [VGLogEntry], limit: Int = 16) -> [VGLogEntry] {
        let matched = entries.filter { entry in
            breadcrumbMarkers.contains { marker in entry.message.hasPrefix(marker) }
        }
        let n = max(limit, 0)
        if n == 0 { return [] }
        return Array(matched.suffix(n))
    }

    static func fileSizeBytes() -> Int {
        lock.lock()
        defer { lock.unlock() }
        let attrs = try? FileManager.default.attributesOfItem(atPath: url.path)
        return (attrs?[.size] as? NSNumber)?.intValue ?? 0
    }

    static func modifiedDate() -> Date? {
        lock.lock()
        defer { lock.unlock() }
        let attrs = try? FileManager.default.attributesOfItem(atPath: url.path)
        return attrs?[.modificationDate] as? Date
    }

    static var hasRotatedLog: Bool {
        FileManager.default.fileExists(atPath: rotatedURL.path)
    }

    // MARK: - App / 构建信息（启动与导出共用）

    static var appVersion: String {
        let raw = Bundle.main.object(forInfoDictionaryKey: "CFBundleShortVersionString") as? String
        let value = raw?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
        return value.isEmpty ? "0.1.0" : value
    }

    static var appBuild: String {
        let raw = Bundle.main.object(forInfoDictionaryKey: "CFBundleVersion") as? String
        let value = raw?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
        return value.isEmpty ? "1" : value
    }

    static func appInfoLine() -> String {
        let version = appVersion
        let build = appBuild
        let system = UIDevice.current.systemVersion
        let model = UIDevice.current.model
        return "app.launch version=\(version) build=\(build) ios=\(system) model=\(model)"
    }

    /// 在 VGEmuApp 启动时写入一条精简面包屑
    static func writeAppLaunch() {
        write(appInfoLine())
    }

    // MARK: - 诊断报告导出

    private static func pruneExports(dir: URL, keeping: Int) {
        let fm = FileManager.default
        let keys: [URLResourceKey] = [.contentModificationDateKey]
        guard let files = try? fm.contentsOfDirectory(at: dir, includingPropertiesForKeys: keys, options: [.skipsHiddenFiles]) else { return }
        let exports = files.filter { item in
            item.lastPathComponent.hasPrefix("vgemu-diagnostics-") && item.pathExtension == "txt"
        }.sorted { lhs, rhs in
            let lv = try? lhs.resourceValues(forKeys: Set(keys))
            let rv = try? rhs.resourceValues(forKeys: Set(keys))
            let ld: Date = lv?.contentModificationDate ?? Date.distantPast
            let rd: Date = rv?.contentModificationDate ?? Date.distantPast
            return ld > rd
        }
        if exports.count > keeping {
            for old in exports.dropFirst(keeping) {
                try? fm.removeItem(at: old)
            }
        }
    }

    /// 生成一份纯文本诊断报告（App/构建信息 + 外置偏好摘要 + VGLog 最近原文）。
    /// 写到 Documents/Diagnostics/vgemu-diagnostics-<时间>.txt，供 ShareLink / 文件 App 取用。
    static func exportDiagnostics(extraLines: [String] = []) -> URL? {
        let fm = FileManager.default
        let docs = fm.urls(for: .documentDirectory, in: .userDomainMask)[0]
        let dir = docs.appendingPathComponent("Diagnostics", isDirectory: true)
        do {
            try fm.createDirectory(at: dir, withIntermediateDirectories: true)
        } catch {
            return nil
        }
        let now = Date()
        let stampFormatter = DateFormatter()
        stampFormatter.locale = Locale(identifier: "en_US_POSIX")
        stampFormatter.dateFormat = "yyyyMMdd-HHmmss"
        let stamp = stampFormatter.string(from: now)
        let file = dir.appendingPathComponent("vgemu-diagnostics-" + stamp + ".txt")

        let tail = readTail(maxBytes: maxExportLogBytes)
        let exportedLines = tail.split(separator: "\n", omittingEmptySubsequences: true).count
        let system = UIDevice.current.systemVersion
        let model = UIDevice.current.model
        let version = appVersion
        let build = appBuild
        let logBytes = fileSizeBytes()

        var parts: [String] = []
        parts.append("VGEmu iOS 诊断报告")
        parts.append("生成时间：" + ISO8601DateFormatter().string(from: now))
        parts.append("")
        parts.append("=== 应用与构建 ===")
        parts.append("应用版本：" + version + "（构建 " + build + "）")
        parts.append("系统：iOS " + system)
        parts.append("设备：" + model)
        parts.append("日志文件：Documents/vgemu.log")
        parts.append("日志统计：当前 " + String(logBytes) + " 字节；本次导出最近 " + String(exportedLines) + " 行（字节上限 " + String(maxExportLogBytes) + "）")
        if hasRotatedLog {
            parts.append("另有轮转日志：Documents/vgemu.log.1（旧日志，不含在本报告内）")
        }
        if !extraLines.isEmpty {
            parts.append("")
            parts.append("=== 外置辅助与最近设置（仅记录，不覆盖游戏内设置） ===")
            parts.append(contentsOf: extraLines)
        }
        parts.append("")
        parts.append("=== VGLog（最近日志原文） ===")
        parts.append(tail.isEmpty ? "（暂无日志）" : tail)
        let text = parts.joined(separator: "\n") + "\n"

        do {
            try text.write(to: file, atomically: true, encoding: .utf8)
        } catch {
            return nil
        }
        pruneExports(dir: dir, keeping: 6)
        let name = file.lastPathComponent
        let bytes = text.utf8.count
        write("diag.export file=\(name) bytes=\(bytes)")
        return file
    }
}
