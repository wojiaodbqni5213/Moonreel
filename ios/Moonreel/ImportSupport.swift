// Moonreel iOS — R8-10 导入支撑库（新增文件，归 ios-import-dev）
// 内容：
//   1. ImportHash / ImportDisk      — 轻量哈希与磁盘容量工具（只用 App 自己的沙盒路径）
//   2. ImportAccess / ImportSource  — security-scoped 访问、iCloud 云盘 / 文件 App 来源识别
//   3. ImportBookmarks              — 外部目录/文件的 security-scoped bookmark 持久化与失效重建
//   4. ImportStaging                — 把用户选择的压缩包（含 iCloud 占位文件）分块拷入本地临时目录并回报进度
//   5. GameOverlay                  — 外部补丁/字体数据层 overlay：只写 App 文档目录 OverlayAssist/，
//                                      绝不写入游戏目录或原游戏目录；按优先级解析覆盖文件
//   6. VGOverlayLookup              — 供 ObjC++（CoreBridge）调用的 @objc 查询入口
// 说明：全部为纯 Foundation；无第三方源码。未在 Windows 上编译或真机运行，静态检查见 ios8/import_checks.log。
import Foundation

// MARK: - 哈希 / 磁盘

enum ImportHash {
    /// FNV-1a 64 位，输出小写十六进制；只用于目录名/键名，不做安全用途
    static func fnv1a(_ text: String) -> String {
        var value: UInt64 = 0xcbf29ce484222325
        for byte in text.utf8 {
            value ^= UInt64(byte)
            value = value &* 0x100000001b3
        }
        return String(value, radix: 16)
    }
}

enum ImportDisk {
    /// 可用空间：优先 volumeAvailableCapacityForImportantUsage（含可回收空间），与旧值取较大者；取不到返回 0
    static func availableBytes(at url: URL) -> UInt64 {
        let keys: Set<URLResourceKey> = [.volumeAvailableCapacityForImportantUsageKey, .volumeAvailableCapacityKey]
        guard let values = try? url.resourceValues(forKeys: keys) else { return 0 }
        let important = UInt64(max(0, values.volumeAvailableCapacityForImportantUsage ?? 0))
        let plain = UInt64(max(0, values.volumeAvailableCapacity ?? 0))
        return max(important, plain)
    }

    static func format(_ bytes: UInt64) -> String {
        let gb = Double(bytes) / 1_073_741_824.0
        if gb >= 1.0 { return String(format: "%.1f GB", gb) }
        let mb = Double(bytes) / 1_048_576.0
        if mb >= 1.0 { return String(format: "%.0f MB", mb) }
        return String(format: "%.0f KB", Double(bytes) / 1024.0)
    }

    /// 空间不足时抛出中文提示；容量取不到（返回 0）时不阻断，由实际写入错误兜底
    static func ensureAvailable(_ needed: UInt64, reserve: UInt64, at url: URL, purpose: String) throws {
        let available = availableBytes(at: url)
        guard available > 0 else { return }
        let (total, overflow) = needed.addingReportingOverflow(reserve)
        if overflow || available < total {
            let needText = format(needed)
            let availText = format(available)
            throw LayeredImport.Failure.invalid("存储空间不足：" + purpose + "需要约 " + needText + "，当前可用 " + availText + "，请清理设备空间后重试")
        }
    }
}

// MARK: - 安全作用域 / 来源识别

enum ImportAccess {
    /// 仅在 startAccessing 成功时才 stop，避免误释放调用方已持有的作用域
    static func withAccess<T>(to url: URL, _ body: (URL) throws -> T) rethrows -> T {
        let scoped = url.startAccessingSecurityScopedResource()
        defer { if scoped { url.stopAccessingSecurityScopedResource() } }
        return try body(url)
    }

    /// 是否已在 App 自己的沙盒（Documents / tmp）内，无需安全作用域
    static func isSandboxLocal(_ url: URL) -> Bool {
        let path = url.standardizedFileURL.path
        let fm = FileManager.default
        let docs = fm.urls(for: .documentDirectory, in: .userDomainMask)[0].standardizedFileURL.path
        let tmp = fm.temporaryDirectory.standardizedFileURL.path
        return path.hasPrefix(docs) || path.hasPrefix(tmp)
    }
}

enum ImportSourceKind: String {
    case sandbox
    case iCloud
    case fileProvider
    case external

    var title: String {
        switch self {
        case .sandbox: return "App 沙盒内"
        case .iCloud: return "iCloud 云盘"
        case .fileProvider: return "文件 App / 其他 App 提供的位置"
        case .external: return "外部位置（文件 App 选择）"
        }
    }

    var hint: String {
        switch self {
        case .sandbox: return "直接读取，无需额外授权。"
        case .iCloud: return "若文件尚未下载到本机，导入时会先请求下载再拷贝到临时目录。"
        case .fileProvider: return "需要保持文件 App 授权；导入时先拷贝到临时目录，原目录保持只读。"
        case .external: return "导入时会先拷贝到临时目录，不会修改原文件或原目录。"
        }
    }
}

enum ImportSource {
    static func kind(of url: URL) -> ImportSourceKind {
        if ImportAccess.isSandboxLocal(url) { return .sandbox }
        if let values = try? url.resourceValues(forKeys: [.isUbiquitousItemKey]), values.isUbiquitousItem == true {
            return .iCloud
        }
        let path = url.standardizedFileURL.path
        if path.contains("/File Provider/") || path.contains("/FileProvider/") { return .fileProvider }
        return .external
    }

    /// iCloud 文件是否尚未下载到本机
    static func isNotDownloaded(_ url: URL) -> Bool {
        let keys: Set<URLResourceKey> = [.isUbiquitousItemKey, .ubiquitousItemDownloadingStatusKey]
        guard let values = try? url.resourceValues(forKeys: keys), values.isUbiquitousItem == true else { return false }
        if let status = values.ubiquitousItemDownloadingStatus { return status == .notDownloaded }
        return false
    }

    /// 请求 iCloud 下载（不阻塞）；非 iCloud 文件静默忽略
    static func requestDownloadIfNeeded(_ url: URL) {
        guard isNotDownloaded(url) else { return }
        try? FileManager.default.startDownloadingUbiquitousItem(at: url)
    }
}

// MARK: - Security-scoped bookmark 持久化

/// 记住用户通过「文件」App 授权过的外部文件/目录（如 iCloud 云盘里的压缩包目录）。
/// iOS 上使用普通 bookmark（[]），macOS 上附带 security scope 选项；解析到失效书签时会自动刷新。
enum ImportBookmarks {
    static let listKey = "vgemu.import.bookmarks.v1"
    static let maxEntries = 32

    private static var defaults: UserDefaults { UserDefaults.standard }

    private static var creationOptions: URL.BookmarkCreationOptions {
        #if os(macOS)
        return [.withSecurityScope]
        #else
        return []
        #endif
    }

    private static var resolutionOptions: URL.BookmarkResolutionOptions {
        #if os(macOS)
        return [.withSecurityScope, .withoutUI]
        #else
        return [.withoutUI]
        #endif
    }

    static func remember(_ url: URL) -> Bool {
        let target = url.standardizedFileURL
        guard let data = try? target.bookmarkData(options: creationOptions, includingResourceValuesForKeys: nil, relativeTo: nil) else {
            VGLog.write("import.bookmark.fail name=\(target.lastPathComponent)")
            return false
        }
        var list = rawList()
        list.removeAll { ($0["path"] as? String) == target.path }
        let isDir = (try? target.resourceValues(forKeys: [.isDirectoryKey]).isDirectory) ?? false
        list.insert([
            "path": target.path,
            "name": target.lastPathComponent,
            "dir": isDir,
            "at": Date().timeIntervalSince1970,
            "data": data,
        ], at: 0)
        if list.count > maxEntries { list = Array(list.prefix(maxEntries)) }
        defaults.set(list, forKey: listKey)
        return true
    }

    /// 解析所有已保存书签；失效（stale）时重建并写回；不存在的目录跳过但不删除记录
    static func resolveAll() -> [URL] {
        var list = rawList()
        var changed = false
        var out: [URL] = []
        for index in 0..<list.count {
            guard let data = list[index]["data"] as? Data else { continue }
            var stale = false
            guard let url = try? URL(resolvingBookmarkData: data, options: resolutionOptions, relativeTo: nil, bookmarkDataIsStale: &stale) else { continue }
            if stale, let fresh = try? url.bookmarkData(options: creationOptions, includingResourceValuesForKeys: nil, relativeTo: nil) {
                list[index]["data"] = fresh
                list[index]["path"] = url.standardizedFileURL.path
                changed = true
            }
            out.append(url)
        }
        if changed { defaults.set(list, forKey: listKey) }
        return out
    }

    static func resolve(path: String) -> URL? {
        let target = URL(fileURLWithPath: path).standardizedFileURL.path
        for url in resolveAll() where url.standardizedFileURL.path == target { return url }
        return nil
    }

    static func forget(path: String) {
        let target = URL(fileURLWithPath: path).standardizedFileURL.path
        var list = rawList()
        let before = list.count
        list.removeAll { ($0["path"] as? String) == target }
        if list.count != before { defaults.set(list, forKey: listKey) }
    }

    static func forgetAll() {
        defaults.removeObject(forKey: listKey)
    }

    /// 诊断/设置页展示用：名称 + 是否仍可访问
    static func summaryLines() -> [String] {
        let list = rawList()
        if list.isEmpty { return ["尚未记住任何外部目录（从「文件」App 导入后会自动记住授权位置）。"] }
        let fm = FileManager.default
        return list.map { item in
            let name = (item["name"] as? String) ?? "?"
            let path = (item["path"] as? String) ?? ""
            let isDir = (item["dir"] as? Bool) ?? false
            let exists = fm.fileExists(atPath: path)
            if exists { return (isDir ? "目录：" : "文件：") + name + (isDir ? "（可重新导入该目录内压缩包）" : "") }
            return (isDir ? "目录：" : "文件：") + name + "（原位置已不可访问，仅保留记录）"
        }
    }

    private static func rawList() -> [[String: Any]] {
        return (defaults.array(forKey: listKey) as? [[String: Any]]) ?? []
    }
}

// MARK: - 暂存（分块拷贝 + 进度 + iCloud / 错误中文化）

enum ImportStaging {
    static let chunkBytes = 4 * 1024 * 1024

    /// 把选中的外部文件逐个拷入本地临时目录（保持文件名，供分卷 7z/rar 顺序读取）。
    /// 目录、符号链接会被拒绝并给出中文原因；iCloud 未下载文件先请求下载再拷贝。
    static func stage(_ urls: [URL], into dir: URL, progress: ((String) -> Void)? = nil) throws -> [URL] {
        let fm = FileManager.default
        try fm.createDirectory(at: dir, withIntermediateDirectories: true)
        var totalSize: UInt64 = 0
        var out: [URL] = []
        var used = Set<String>()
        for (index, url) in urls.enumerated() {
            let keys: Set<URLResourceKey> = [.isDirectoryKey, .isSymbolicLinkKey, .fileSizeKey]
            let values = try? url.resourceValues(forKeys: keys)
            let name = url.lastPathComponent.isEmpty ? "part-\(index + 1)" : url.lastPathComponent
            if values?.isSymbolicLink == true {
                throw LayeredImport.Failure.invalid("不支持符号链接：" + name)
            }
            if values?.isDirectory == true {
                throw LayeredImport.Failure.invalid("请选择压缩包文件；文件夹请先打包为 zip 或 7z 再导入")
            }
            var dst = dir.appendingPathComponent(name)
            var suffix = 2
            while used.contains(dst.lastPathComponent.lowercased()) || fm.fileExists(atPath: dst.path) {
                dst = dir.appendingPathComponent("\(suffix)-" + name)
                suffix += 1
            }
            used.insert(dst.lastPathComponent.lowercased())
            totalSize += UInt64(max(0, values?.fileSize ?? 0))
            try copyFile(from: url, to: dst, index: index + 1, total: urls.count, progress: progress)
            out.append(dst)
        }
        let firstKind = urls.first.map { ImportSource.kind(of: $0).rawValue } ?? "none"
        VGLog.write("import: staged files=\(out.count) bytes=\(totalSize) source=\(firstKind)")
        return out
    }

    /// 分块拷贝单个文件到本地；每 10% 回报一次进度；权限/iCloud/空间错误映射为中文 Failure
    static func copyFile(from src: URL, to dst: URL, index: Int, total: Int, progress: ((String) -> Void)? = nil) throws {
        let fm = FileManager.default
        let name = src.lastPathComponent
        ImportSource.requestDownloadIfNeeded(src)
        let size = (try? src.resourceValues(forKeys: [.fileSizeKey]).fileSize) ?? 0
        let totalBytes = UInt64(max(0, size))
        try? fm.removeItem(at: dst)
        guard fm.createFile(atPath: dst.path, contents: nil) else {
            throw LayeredImport.Failure.invalid("无法在临时目录创建文件：" + name)
        }
        var input: FileHandle?
        var output: FileHandle?
        do {
            input = try FileHandle(forReadingFrom: src)
            output = try FileHandle(forWritingTo: dst)
            let label = "正在读取到临时目录（\(index)/\(total)）· " + name
            progress?(label)
            var written: UInt64 = 0
            var lastBucket = -1
            while true {
                let data = try input?.read(upToCount: ImportStaging.chunkBytes) ?? Data()
                if data.isEmpty { break }
                try output?.write(contentsOf: data)
                written += UInt64(data.count)
                if totalBytes > 0 {
                    let percent = Int(min(UInt64(100), written * 100 / totalBytes))
                    let bucket = percent / 10
                    if bucket != lastBucket {
                        lastBucket = bucket
                        progress?(label + " · \(percent)%")
                    }
                }
            }
            try? output?.synchronize()
            try? output?.close()
            try? input?.close()
        } catch {
            try? output?.close()
            try? input?.close()
            try? fm.removeItem(at: dst)
            throw ImportStaging.mapCopyError(error, source: src, name: name)
        }
    }

    static func mapCopyError(_ error: Error, source: URL, name: String) -> Error {
        if error is LayeredImport.Failure { return error }
        if ImportSource.isNotDownloaded(source) {
            return LayeredImport.Failure.iCloud("「" + name + "」尚未从 iCloud 下载到本机，请先在「文件」App 中打开/下载该文件后重试")
        }
        let ns = error as NSError
        if ns.domain == NSCocoaErrorDomain {
            switch ns.code {
            case NSFileReadNoPermissionError, NSFileWriteNoPermissionError:
                return LayeredImport.Failure.access("没有权限读取「" + name + "」，请重新从「文件」App 选择该压缩包")
            case NSFileWriteOutOfSpaceError:
                return LayeredImport.Failure.invalid("存储空间不足，无法导入「" + name + "」，请清理设备空间后重试")
            case NSFileReadNoSuchFileError:
                return LayeredImport.Failure.invalid("找不到文件「" + name + "」，可能已被移动或删除")
            default: break
            }
        }
        if ns.domain == NSPOSIXErrorDomain, ns.code == Int(ENOSPC) {
            return LayeredImport.Failure.invalid("存储空间不足，无法导入「" + name + "」，请清理设备空间后重试")
        }
        return error
    }
}

// MARK: - 外部补丁 / 字体数据层 overlay（只写 App 文档目录）

enum OverlayLayerKind: String, CaseIterable, Codable {
    case translation
    case font
    case patch
    case data

    var title: String {
        switch self {
        case .translation: return "汉化补丁"
        case .font: return "字体补丁"
        case .patch: return "修正/升级补丁"
        case .data: return "覆盖数据"
        }
    }

    /// 优先级：汉化 > 字体 > 修正/升级 > 覆盖数据（数值越大越优先）
    var priority: Int {
        switch self {
        case .translation: return 300
        case .font: return 280
        case .patch: return 260
        case .data: return 200
        }
    }

    static func infer(from name: String) -> OverlayLayerKind {
        let lower = name.lowercased()
        if lower.contains("chs") || lower.contains("汉化") || lower.contains("translation") || lower.contains("chinese") {
            return .translation
        }
        if lower.contains("font") || lower.contains("字库") || lower.contains("字体") {
            return .font
        }
        if lower.contains("fix") || lower.contains("修正") || lower.contains("hotfix") || lower.contains("patch") || lower.contains("升级") || lower.contains("update") {
            return .patch
        }
        return .data
    }
}

/// overlay 层元数据（写入 OverlayAssist/<hash>/manifest.json）
struct OverlayLayerInfo: Codable, Hashable, Identifiable {
    let id: String
    let name: String
    let kind: String
    let priority: Int
    let createdAt: Double
    let fileCount: Int
    let totalBytes: Int64
    var files: [String]
    var filesTruncated: Bool

    var kindTitle: String { OverlayLayerKind(rawValue: kind)?.title ?? "覆盖数据" }
}

struct OverlayManifest: Codable {
    var version: Int = 1
    var gameRoot: String = ""
    var layers: [OverlayLayerInfo] = []
}

/// 外部补丁/字体数据层：解压或拷贝到 App 文档目录 OverlayAssist/<gameHash>/layers/<id>/payload/，不写游戏目录。
/// 引擎/桥接按相对路径查询：GameOverlay.resolve(gameRoot:relativePath:)（或 ObjC：VGOverlayLookup）。
enum GameOverlay {
    static let dirName = "OverlayAssist"
    static let maxLayersPerGame = 16
    static let maxLayerFiles = 50000
    static let maxLayerBytes: Int64 = 8 * 1024 * 1024 * 1024
    static let maxManifestFiles = 256

    // MARK: 路径

    static var storeRoot: URL {
        let docs = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
        return docs.appendingPathComponent(dirName, isDirectory: true)
    }

    static func gameDir(forGameRoot root: String) -> URL {
        let normalized = URL(fileURLWithPath: root).standardizedFileURL.path
        return storeRoot.appendingPathComponent(ImportHash.fnv1a(normalized), isDirectory: true)
    }

    static func layersDir(forGameRoot root: String) -> URL {
        return gameDir(forGameRoot: root).appendingPathComponent("layers", isDirectory: true)
    }

    static func payloadDir(forGameRoot root: String, layerID: String) -> URL {
        return layersDir(forGameRoot: root).appendingPathComponent(layerID, isDirectory: true).appendingPathComponent("payload", isDirectory: true)
    }

    static func manifestURL(forGameRoot root: String) -> URL {
        return gameDir(forGameRoot: root).appendingPathComponent("manifest.json")
    }

    // MARK: 读取

    static func layers(forGameRoot root: String) -> [OverlayLayerInfo] {
        let fm = FileManager.default
        let list = loadManifest(root).layers.filter { fm.fileExists(atPath: payloadDir(forGameRoot: root, layerID: $0.id).path) }
        return list.sorted { lhs, rhs in
            if lhs.priority != rhs.priority { return lhs.priority > rhs.priority }
            if lhs.createdAt != rhs.createdAt { return lhs.createdAt > rhs.createdAt }
            return lhs.id < rhs.id
        }
    }

    static func manifestSummary(forGameRoot root: String) -> String {
        let list = layers(forGameRoot: root)
        if list.isEmpty { return "未安装外部数据层（游戏按原目录运行）" }
        let files = list.reduce(0) { $0 + $1.fileCount }
        let bytes = list.reduce(Int64(0)) { $0 + $1.totalBytes }
        let kinds = list.map { $0.kindTitle }.joined(separator: "、")
        return "外部数据层 " + String(list.count) + " 层（" + kinds + "），共 " + String(files) + " 个文件，" + ImportDisk.format(UInt64(max(0, bytes)))
    }

    /// 解析覆盖文件：按优先级从高到低查找，命中返回 overlay 内的文件 URL（只读），否则 nil（调用方回退原游戏目录）
    static func resolve(gameRoot root: String, relativePath: String) -> URL? {
        guard let rel = normalizeRelative(relativePath) else { return nil }
        let fm = FileManager.default
        for layer in layers(forGameRoot: root) {
            let base = payloadDir(forGameRoot: root, layerID: layer.id).standardizedFileURL
            let candidate = base.appendingPathComponent(rel).standardizedFileURL
            guard candidate.path.hasPrefix(base.path + "/") else { continue }
            var isDir: ObjCBool = false
            guard fm.fileExists(atPath: candidate.path, isDirectory: &isDir), !isDir.boolValue else { continue }
            let values = try? candidate.resourceValues(forKeys: [.isSymbolicLinkKey, .isRegularFileKey])
            guard values?.isSymbolicLink != true, values?.isRegularFile == true else { continue }
            return candidate
        }
        return nil
    }

    // MARK: 安装

    /// 从压缩包安装一层外部数据层（zip / rar / 7z / tar / gz / xz，支持多层嵌套；仅解压到 OverlayAssist，不动游戏目录）
    @discardableResult
    static func install(archive: URL, forGameRoot root: String, kind: OverlayLayerKind? = nil, password: String = "", progress: ((String) -> Void)? = nil) throws -> OverlayLayerInfo {
        let fm = FileManager.default
        let layerKind = kind ?? OverlayLayerKind.infer(from: archive.lastPathComponent)
        let existing = loadManifest(root).layers
        guard existing.count < maxLayersPerGame else {
            throw LayeredImport.Failure.invalid("该游戏的外部数据层已达上限（" + String(maxLayersPerGame) + " 层），请先移除旧层")
        }
        let scoped = archive.startAccessingSecurityScopedResource()
        defer { if scoped { archive.stopAccessingSecurityScopedResource() } }
        var isDir: ObjCBool = false
        guard fm.fileExists(atPath: archive.path, isDirectory: &isDir) else {
            throw LayeredImport.Failure.invalid("找不到补丁压缩包：" + archive.lastPathComponent)
        }
        if isDir.boolValue { return try install(directory: archive, forGameRoot: root, kind: layerKind, progress: progress, alreadyScoped: true, reservedLayers: existing) }

        let scratch = fm.temporaryDirectory.appendingPathComponent("VGO-\(UUID().uuidString)")
        try fm.createDirectory(at: scratch, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: scratch) }
        progress?("正在读取外部数据层 · " + archive.lastPathComponent)
        let report: (String) -> Void = { message in progress?(message) }
        let staged = try ImportStaging.stage([archive], into: scratch.appendingPathComponent("staged", isDirectory: true), progress: report)
        let payload: URL
        do {
            payload = try LayeredImport.extractLayers(urls: staged, scratch: scratch, passwords: password.isEmpty ? [:] : [1: password], progress: report)
        } catch LayeredImport.Failure.password(_) {
            throw LayeredImport.Failure.invalid("补丁压缩包需要密码或密码不正确，请提供正确密码后重试（多层不同密码的补丁请先在「导入游戏」中解压后再以外置文件夹方式加入）")
        }
        let stats = try validateTree(payload)
        let id = makeLayerID()
        let layerDir = layersDir(forGameRoot: root).appendingPathComponent(id, isDirectory: true)
        let finalPayload = layerDir.appendingPathComponent("payload", isDirectory: true)
        try fm.createDirectory(at: layerDir, withIntermediateDirectories: true)
        do {
            try fm.moveItem(at: payload, to: finalPayload)
            let info = OverlayLayerInfo(id: id, name: archive.lastPathComponent, kind: layerKind.rawValue, priority: layerKind.priority,
                                        createdAt: Date().timeIntervalSince1970, fileCount: stats.count, totalBytes: stats.bytes,
                                        files: stats.names, filesTruncated: stats.truncated)
            try commitLayer(info, forGameRoot: root)
            VGLog.write("overlay.install root=\(root) id=\(id) kind=\(layerKind.rawValue) name=\(archive.lastPathComponent) files=\(stats.count) bytes=\(stats.bytes) mode=app-documents-only")
            return info
        } catch {
            try? fm.removeItem(at: layerDir)
            throw error
        }
    }

    /// 从外置文件夹安装一层外部数据层（只读源目录；跳过 __MACOSX/.DS_Store 等杂项；拒绝符号链接）
    @discardableResult
    static func install(directory: URL, forGameRoot root: String, kind: OverlayLayerKind? = nil, progress: ((String) -> Void)? = nil) throws -> OverlayLayerInfo {
        return try install(directory: directory, forGameRoot: root, kind: kind, progress: progress, alreadyScoped: false, reservedLayers: nil)
    }

    private static func install(directory: URL, forGameRoot root: String, kind: OverlayLayerKind?, progress: ((String) -> Void)?, alreadyScoped: Bool, reservedLayers: [OverlayLayerInfo]?) throws -> OverlayLayerInfo {
        let fm = FileManager.default
        let layerKind = kind ?? OverlayLayerKind.infer(from: directory.lastPathComponent)
        let existing = reservedLayers ?? loadManifest(root).layers
        guard existing.count < maxLayersPerGame else {
            throw LayeredImport.Failure.invalid("该游戏的外部数据层已达上限（" + String(maxLayersPerGame) + " 层），请先移除旧层")
        }
        let id = makeLayerID()
        let layerDir = layersDir(forGameRoot: root).appendingPathComponent(id, isDirectory: true)
        let staging = layerDir.appendingPathComponent("payload", isDirectory: true)
        var scoped = false
        if !alreadyScoped { scoped = directory.startAccessingSecurityScopedResource() }
        defer { if scoped { directory.stopAccessingSecurityScopedResource() } }
        do {
            try fm.createDirectory(at: staging, withIntermediateDirectories: true)
            try copyTree(from: directory, to: staging, progress: progress)
            let stats = try validateTree(staging)
            guard stats.count > 0 else {
                throw LayeredImport.Failure.invalid("所选文件夹为空或只包含系统杂项文件：" + directory.lastPathComponent)
            }
            let info = OverlayLayerInfo(id: id, name: directory.lastPathComponent, kind: layerKind.rawValue, priority: layerKind.priority,
                                        createdAt: Date().timeIntervalSince1970, fileCount: stats.count, totalBytes: stats.bytes,
                                        files: stats.names, filesTruncated: stats.truncated)
            try commitLayer(info, forGameRoot: root)
            VGLog.write("overlay.install root=\(root) id=\(id) kind=\(layerKind.rawValue) name=\(directory.lastPathComponent) files=\(stats.count) bytes=\(stats.bytes) mode=app-documents-only")
            return info
        } catch {
            try? fm.removeItem(at: layerDir)
            throw error
        }
    }

    // MARK: 移除

    @discardableResult
    static func removeLayer(id: String, forGameRoot root: String) -> Bool {
        guard !id.isEmpty, id.allSatisfy({ $0.isHexDigit || $0 == "-" }) else { return false }
        let fm = FileManager.default
        let dir = layersDir(forGameRoot: root).appendingPathComponent(id, isDirectory: true)
        try? fm.removeItem(at: dir)
        var m = loadManifest(root)
        let before = m.layers.count
        m.layers.removeAll { $0.id == id }
        try? saveManifest(m, forGameRoot: root)
        VGLog.write("overlay.remove root=\(root) id=\(id) removed=\(before != m.layers.count ? "yes" : "no")")
        return before != m.layers.count
    }

    /// 删除该游戏全部外部数据层（只删 OverlayAssist/<hash>/，绝不触碰游戏目录）
    static func removeAll(forGameRoot root: String) {
        let fm = FileManager.default
        let dir = gameDir(forGameRoot: root)
        let rootPath = storeRoot.standardizedFileURL.path + "/"
        guard dir.standardizedFileURL.path.hasPrefix(rootPath) else { return }
        try? fm.removeItem(at: dir)
        VGLog.write("overlay.removeAll root=\(root)")
    }

    // MARK: 内部工具

    private static func makeLayerID() -> String {
        return String(ImportHash.fnv1a(UUID().uuidString).prefix(12))
    }

    private static func loadManifest(_ root: String) -> OverlayManifest {
        guard let data = try? Data(contentsOf: manifestURL(forGameRoot: root)) else { return OverlayManifest() }
        return (try? JSONDecoder().decode(OverlayManifest.self, from: data)) ?? OverlayManifest()
    }

    @discardableResult
    private static func saveManifest(_ manifest: OverlayManifest, forGameRoot root: String) throws -> Bool {
        let fm = FileManager.default
        let dir = gameDir(forGameRoot: root)
        try fm.createDirectory(at: dir, withIntermediateDirectories: true)
        var m = manifest
        m.version = 1
        m.gameRoot = URL(fileURLWithPath: root).standardizedFileURL.path
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
        let data = try encoder.encode(m)
        try data.write(to: manifestURL(forGameRoot: root), options: .atomic)
        return true
    }

    private static func commitLayer(_ info: OverlayLayerInfo, forGameRoot root: String) throws {
        var m = loadManifest(root)
        m.layers.removeAll { $0.id == info.id }
        m.layers.append(info)
        try saveManifest(m, forGameRoot: root)
    }

    struct TreeStats {
        let count: Int
        let bytes: Int64
        let names: [String]
        let truncated: Bool
    }

    static func isJunkName(_ name: String) -> Bool {
        let lower = name.lowercased()
        if lower.hasPrefix("._") { return true }
        switch lower {
        case "__macosx", ".ds_store", "thumbs.db", "desktop.ini", ".spotlight-v100", ".trashes", ".fseventsd", "$recycle.bin":
            return true
        default:
            return false
        }
    }

    /// 校验 overlay 目录树：拒绝符号链接与越界路径；限制文件数与总体积；返回统计（供诊断展示）
    static func validateTree(_ root: URL) throws -> TreeStats {
        let fm = FileManager.default
        let basePath = root.standardizedFileURL.path
        guard let enumerator = fm.enumerator(at: root,
                                             includingPropertiesForKeys: [.isRegularFileKey, .isSymbolicLinkKey, .isDirectoryKey, .fileSizeKey],
                                             options: [], errorHandler: { _, _ in false }) else {
            throw LayeredImport.Failure.invalid("无法读取外部数据层内容")
        }
        var count = 0
        var total: Int64 = 0
        var names: [String] = []
        var truncated = false
        for case let url as URL in enumerator {
            let values = try? url.resourceValues(forKeys: [.isRegularFileKey, .isSymbolicLinkKey, .isDirectoryKey, .fileSizeKey])
            if values?.isSymbolicLink == true {
                throw LayeredImport.Failure.invalid("外部数据层中不允许符号链接：" + url.lastPathComponent)
            }
            guard values?.isRegularFile == true else { continue }
            let path = url.standardizedFileURL.path
            guard path.hasPrefix(basePath + "/") else {
                throw LayeredImport.Failure.invalid("外部数据层路径无效")
            }
            count += 1
            total += Int64(max(0, values?.fileSize ?? 0))
            if count > maxLayerFiles {
                throw LayeredImport.Failure.invalid("外部数据层文件数量过多（超过 " + String(maxLayerFiles) + " 个）")
            }
            if total > maxLayerBytes {
                throw LayeredImport.Failure.invalid("外部数据层体积过大（超过 8 GB）")
            }
            let rel = String(path.dropFirst(basePath.count + 1))
            if names.count < maxManifestFiles {
                if !rel.split(separator: "/").contains(where: { isJunkName(String($0)) }) {
                    names.append(rel)
                }
            } else {
                truncated = true
            }
        }
        names.sort()
        return TreeStats(count: count, bytes: total, names: names, truncated: truncated)
    }

    /// 把外部文件夹内容拷到 payload 目录（跳过杂项，拒绝符号链接，超限即停止并清理由调用方负责）
    private static func copyTree(from source: URL, to destination: URL, progress: ((String) -> Void)?) throws {
        let fm = FileManager.default
        let basePath = source.standardizedFileURL.path
        guard let enumerator = fm.enumerator(at: source,
                                             includingPropertiesForKeys: [.isRegularFileKey, .isSymbolicLinkKey, .isDirectoryKey, .fileSizeKey],
                                             options: [], errorHandler: { _, _ in false }) else {
            throw LayeredImport.Failure.invalid("无法读取所选文件夹：" + source.lastPathComponent)
        }
        var count = 0
        var total: Int64 = 0
        var createdDirs = Set<String>()
        var lastReported = 0
        for case let url as URL in enumerator {
            let path = url.standardizedFileURL.path
            guard path.hasPrefix(basePath + "/") else { continue }
            let rel = String(path.dropFirst(basePath.count + 1))
            let parts = rel.split(separator: "/").map(String.init)
            if parts.contains(where: { isJunkName($0) }) {
                let values = try? url.resourceValues(forKeys: [.isDirectoryKey, .isSymbolicLinkKey])
                if values?.isSymbolicLink != true, values?.isDirectory == true { enumerator.skipDescendants() }
                continue
            }
            let values = try? url.resourceValues(forKeys: [.isRegularFileKey, .isSymbolicLinkKey, .isDirectoryKey, .fileSizeKey])
            if values?.isSymbolicLink == true {
                throw LayeredImport.Failure.invalid("不允许导入包含符号链接的文件夹：" + rel)
            }
            let dst = destination.appendingPathComponent(rel)
            if values?.isDirectory == true {
                try fm.createDirectory(at: dst, withIntermediateDirectories: true)
                createdDirs.insert(rel)
                continue
            }
            guard values?.isRegularFile == true else { continue }
            count += 1
            total += Int64(max(0, values?.fileSize ?? 0))
            if count > maxLayerFiles {
                throw LayeredImport.Failure.invalid("外部数据层文件数量过多（超过 " + String(maxLayerFiles) + " 个）")
            }
            if total > maxLayerBytes {
                throw LayeredImport.Failure.invalid("外部数据层体积过大（超过 8 GB）")
            }
            let parentRel = parts.dropLast().joined(separator: "/")
            if !parentRel.isEmpty, !createdDirs.contains(parentRel) {
                try fm.createDirectory(at: dst.deletingLastPathComponent(), withIntermediateDirectories: true)
                createdDirs.insert(parentRel)
            }
            if fm.fileExists(atPath: dst.path) { try fm.removeItem(at: dst) }
            do {
                try fm.copyItem(at: url, to: dst)
            } catch {
                throw ImportStaging.mapCopyError(error, source: url, name: url.lastPathComponent)
            }
            if count - lastReported >= 200 {
                lastReported = count
                progress?("正在复制外部数据层 · 已复制 \(count) 个文件")
            }
        }
        progress?("外部数据层复制完成 · \(count) 个文件")
    }

    /// 规范化 overlay 相对路径：拒绝绝对路径、盘符、`..`、控制字符；统一用 `/`
    static func normalizeRelative(_ raw: String) -> String? {
        let unified = raw.replacingOccurrences(of: "\\", with: "/")
        if unified.hasPrefix("/") { return nil }
        var parts: [String] = []
        for piece in unified.split(separator: "/", omittingEmptySubsequences: true) {
            let part = String(piece)
            if part == "." { continue }
            if part == ".." { return nil }
            if part.contains(":") { return nil }
            if part.unicodeScalars.contains(where: { $0.value < 0x20 }) { return nil }
            parts.append(part)
        }
        if parts.isEmpty { return nil }
        return parts.joined(separator: "/")
    }
}

// MARK: - ObjC 查询入口（供 CoreBridge.mm 读取外部数据层；只读）

@objc(VGOverlayLookup)
final class VGOverlayLookup: NSObject {
    /// 该游戏是否安装了至少一层外部数据层
    @objc(hasOverlayForGameRoot:)
    static func hasOverlay(gameRoot: String) -> Bool {
        return !GameOverlay.layers(forGameRoot: gameRoot).isEmpty
    }

    /// 解析相对路径对应的 overlay 只读文件绝对路径；未命中返回 nil（调用方回退原游戏目录）
    @objc(resolvePathForGameRoot:relativePath:)
    static func resolvePath(gameRoot: String, relativePath: String) -> String? {
        return GameOverlay.resolve(gameRoot: gameRoot, relativePath: relativePath)?.path
    }

    @objc(layerCountForGameRoot:)
    static func layerCount(gameRoot: String) -> Int {
        return GameOverlay.layers(forGameRoot: gameRoot).count
    }

    @objc(overlaySummaryForGameRoot:)
    static func overlaySummary(gameRoot: String) -> String {
        return GameOverlay.manifestSummary(forGameRoot: gameRoot)
    }
}
