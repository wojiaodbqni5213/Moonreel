// Moonreel iOS — 工具箱公共支持（F-03/F-06/F-08/F-09/F-15：存档管理 / 手柄映射 / 截图管理 / 问题报告 / VNDB 元数据）
// 纯 Foundation / SwiftUI / UIKit；仅读写 App 自己的 Documents 目录，外置辅助、不覆盖游戏内设置。
import Foundation
import SwiftUI
import UIKit

/// Moonreel 暖色面板配色（与 GameSettingsView / DiagnosticsView 保持一致）
enum VGToolPalette {
    static let accent = Color(red: 0.74, green: 0.34, blue: 0.25)
    static let accentDeep = Color(red: 0.52, green: 0.25, blue: 0.18)
    static let ink = Color(red: 0.27, green: 0.17, blue: 0.12)
    static let head = Color(red: 0.42, green: 0.21, blue: 0.15)
    static let paper = Color(red: 0.99, green: 0.96, blue: 0.91)
    static let warm = Color(red: 1.0, green: 0.90, blue: 0.78)
    static let soft = Color(red: 0.98, green: 0.91, blue: 0.83)
}

/// 工具箱用的游戏条目（来自库扫描 VGScanLibrary；标题已应用自定义显示标题）
struct VGToolGame: Identifiable, Hashable {
    let title: String
    let root: String
    let engine: String

    var id: String { root }
    var engineName: String { LibraryItem.displayName(forEngine: engine) }
    var displayTitle: String { VGPerGameAssist.customTitle(for: root) ?? title }
    var dirName: String { URL(fileURLWithPath: root).lastPathComponent }
}

/// 工具箱公共工具：目录、文件大小文案、时间戳、稳定哈希键、安全相对路径、游戏列表
enum VGToolbox {
    static let fm = FileManager.default

    static var docs: URL {
        return fm.urls(for: .documentDirectory, in: .userDomainMask)[0]
    }

    static var libraryDir: URL {
        return docs.appendingPathComponent("Library", isDirectory: true)
    }

    /// FNV-1a 64 位哈希的十六进制串（与 AppSettings 字体存储同一算法；用于生成稳定的每游戏目录键）
    static func fnv1a(_ text: String) -> String {
        var value: UInt64 = 0xcbf29ce484222325
        for byte in text.utf8 {
            value ^= UInt64(byte)
            value = value &* 0x100000001b3
        }
        return String(value, radix: 16)
    }

    /// 稳定的每游戏键：路径哈希 + 安全目录名（同一 root 始终得到同一键）
    static func gameKey(for root: String) -> String {
        let normalized = URL(fileURLWithPath: root).standardizedFileURL.path
        let name = sanitizeComponent(URL(fileURLWithPath: normalized).lastPathComponent, maxLength: 24, fallback: "game")
        return fnv1a(normalized) + "-" + name
    }

    /// 清理用于文件夹名的片段：去掉路径分隔符 / 控制字符 / 首尾点号，限制长度；不改变扩展名用途
    static func sanitizeComponent(_ raw: String, maxLength: Int = 40, fallback: String = "未命名") -> String {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        if trimmed.isEmpty { return fallback }
        var out = ""
        for scalar in trimmed.unicodeScalars {
            if scalar.value < 0x20 || scalar.value == 0x7F {
                out.append(" ")
                continue
            }
            let isForbidden = scalar.value == 0x2F || scalar.value == 0x5C || scalar.value == 0x3A || scalar.value == 0x2A ||
                scalar.value == 0x3F || scalar.value == 0x22 || scalar.value == 0x3C || scalar.value == 0x3E || scalar.value == 0x7C
            if isForbidden {
                out.append("_")
            } else {
                out.unicodeScalars.append(scalar)
            }
        }
        let collapsed = out.split(whereSeparator: { $0 == " " || $0 == "\t" }).joined(separator: " ")
        var name = String(collapsed.prefix(max(1, maxLength))).trimmingCharacters(in: .whitespaces)
        while name.hasPrefix(".") { name.removeFirst() }
        name = name.trimmingCharacters(in: .whitespaces)
        if name.isEmpty || name == "." || name == ".." { return fallback }
        return name
    }

    /// 字节数 → 中文可读文案
    static func bytesText(_ bytes: Int) -> String {
        if bytes < 1024 { return String(bytes) + " 字节" }
        let kb = Double(bytes) / 1024.0
        if kb < 1024.0 { return String(format: "%.1f", kb) + " KB" }
        return String(format: "%.2f", kb / 1024.0) + " MB"
    }

    static func dateTimeText(_ date: Date?) -> String {
        guard let date else { return "未知时间" }
        return textFormatter.string(from: date)
    }

    static func stampText(_ date: Date = Date()) -> String {
        return stampFormatter.string(from: date)
    }

    static func fileStampText(_ date: Date = Date()) -> String {
        return fileStampFormatter.string(from: date)
    }

    private static let textFormatter: DateFormatter = {
        let f = DateFormatter()
        f.locale = Locale(identifier: "en_US_POSIX")
        f.dateFormat = "yyyy-MM-dd HH:mm"
        return f
    }()

    private static let stampFormatter: DateFormatter = {
        let f = DateFormatter()
        f.locale = Locale(identifier: "en_US_POSIX")
        f.dateFormat = "yyyyMMdd-HHmmss"
        return f
    }()

    private static let fileStampFormatter: DateFormatter = {
        let f = DateFormatter()
        f.locale = Locale(identifier: "en_US_POSIX")
        f.dateFormat = "yyyyMMdd-HHmmss-SSS"
        return f
    }()

    static func isoText(_ date: Date = Date()) -> String {
        return ISO8601DateFormatter().string(from: date)
    }

    static func date(fromISO text: String) -> Date? {
        return ISO8601DateFormatter().date(from: text)
    }

    /// 仅接受干净的相对路径（相对游戏目录或存档集目录）；拒绝绝对路径、反斜杠、空段、"." 与 ".."
    static func isSafeRelativePath(_ path: String) -> Bool {
        if path.isEmpty || path.hasPrefix("/") || path.contains("\\") { return false }
        if path.contains("\0") { return false }
        let parts = path.split(separator: "/", omittingEmptySubsequences: false)
        if parts.isEmpty { return false }
        for part in parts {
            if part.isEmpty || part == "." || part == ".." { return false }
        }
        return true
    }

    /// 把目标 URL 限制在给定根目录之内（防止越界写入）；返回标准化后的目标 URL（不安全时返回 nil）
    static func confinedURL(root: URL, relativePath: String) -> URL? {
        guard isSafeRelativePath(relativePath) else { return nil }
        let rootPath = root.standardizedFileURL.path
        let prefix = rootPath.hasSuffix("/") ? rootPath : rootPath + "/"
        let target = root.appendingPathComponent(relativePath).standardizedFileURL
        guard target.path.hasPrefix(prefix) else { return nil }
        return target
    }

    /// 游戏库列表（与 LibraryView 同一数据源 VGScanLibrary；应用每游戏自定义标题）
    static func games() -> [VGToolGame] {
        try? fm.createDirectory(at: libraryDir, withIntermediateDirectories: true)
        let raw = VGScanLibrary(libraryDir.path)
        var out: [VGToolGame] = []
        for d in raw {
            guard let rawTitle = d["title"] as? String, let path = d["path"] as? String, !path.isEmpty else { continue }
            let engine = d["engine"] as? String ?? ""
            out.append(VGToolGame(title: rawTitle, root: path, engine: engine))
        }
        out.sort { $0.displayTitle.localizedStandardCompare($1.displayTitle) == .orderedAscending }
        return out
    }

    /// 递归统计目录的文件数与总字节（跳过隐藏文件；限制数量防止异常目录卡住界面）
    static func directoryStats(_ dir: URL, limit: Int = 4000) -> (files: Int, bytes: Int) {
        var files = 0
        var bytes = 0
        var seen = 0
        let keys: [URLResourceKey] = [.isRegularFileKey, .fileSizeKey]
        guard let en = fm.enumerator(at: dir, includingPropertiesForKeys: keys, options: [.skipsHiddenFiles, .skipsPackageDescendants]) else {
            return (0, 0)
        }
        for case let item as URL in en {
            seen += 1
            if seen > limit { break }
            guard let values = try? item.resourceValues(forKeys: Set(keys)), values.isRegularFile == true else { continue }
            files += 1
            bytes += values.fileSize ?? 0
        }
        return (files, bytes)
    }
}
