// Moonreel iOS — F-06 存档管理模型（只读定位游戏存档目录 / 本地存档集备份 / zip 导出导入 / 恢复 / 独立存档目录存档集）
// 约定：备份与导出只写 App 自己的 Documents/SaveBackups 与 Documents/SaveData；恢复需用户确认，写回前自动备份当前存档。
import Foundation

struct VGSaveFile: Identifiable, Hashable {
    let relativePath: String
    let url: URL
    let byteCount: Int
    let modified: Date?

    var id: String { relativePath }
}

struct VGSaveLocation: Identifiable, Hashable {
    let relativeDir: String
    let url: URL
    let files: [VGSaveFile]

    var id: String { relativeDir }
    var totalBytes: Int { files.reduce(0) { $0 + $1.byteCount } }
    var latestModified: Date? { files.compactMap { $0.modified }.max() }
}

struct VGSaveManifest: Codable {
    struct Entry: Codable {
        let path: String
        let bytes: Int
        let modified: Double?
    }

    var version: Int
    var gameTitle: String
    var engine: String
    var gameRoot: String
    var setName: String
    var createdAt: Double
    var createdAtText: String
    var files: [Entry]
    var note: String?
    var pinned: Bool?
}

struct VGSaveSet: Identifiable, Hashable {
    let name: String
    let url: URL
    let createdAt: Date?
    let createdAtText: String
    let fileCount: Int
    let byteCount: Int
    let hasManifest: Bool
    /// R10-15：固定备份。固定的存档集不会被「自动清理旧备份」删除，需手动取消固定或删除。
    var pinned: Bool = false

    var id: String { url.path }
}

struct VGSaveRestoreOutcome {
    let restored: Int
    let skipped: [String]
    let autoBackupName: String?
    let error: String?
}

struct VGSaveImportOutcome {
    let setName: String?
    let fileCount: Int
    let error: String?
}

/// 只读扫描游戏目录里常见的存档目录 / 存档文件（不写游戏目录）
enum VGSaveScanner {
    /// 常见存档目录名（小写比较；也接受名字里含 save / 存档 / セーブ 的目录）
    static let saveDirNames: Set<String> = [
        "save", "saves", "savedata", "save_data", "saved", "savefiles", "save_files", "savefile", "save_file",
        "saveslot", "saveslots", "savedata1", "savedata2", "userdata", "user_data", "syssave", "system_save",
        "game_save", "gamesave", "datasave", "data_save", "savdata", "savegames", "vgemu_save", "vgemu_savedir",
        "存档", "存档数据", "存档目录", "系统存档", "セーブ", "セーブデータ"
    ]

    /// 常见存档文件扩展名（只用于游戏根目录的直接子文件；存档目录内所有文件都会列出）
    static let saveExtensions: Set<String> = [
        "sav", "save", "sgd", "sld", "ysd", "ysm", "ys0", "ys1", "ys2", "ys3", "ksd", "gdb", "xdb", "asd", "bgi", "sdz", "vn"
    ]

    static func isSaveDirName(_ raw: String) -> Bool {
        let lower = raw.lowercased()
        if saveDirNames.contains(lower) { return true }
        if lower.contains("save") && !lower.contains("saveshot") { return true }
        if raw.contains("存档") || raw.contains("セーブ") { return true }
        return false
    }

    static func relativePath(_ url: URL, under root: URL) -> String {
        let rootPath = root.standardizedFileURL.path
        let path = url.standardizedFileURL.path
        let prefix = rootPath.hasSuffix("/") ? rootPath : rootPath + "/"
        if path.hasPrefix(prefix) { return String(path.dropFirst(prefix.count)) }
        return url.lastPathComponent
    }

    /// 递归收集目录内文件（作为相对 base 的相对路径；上限 3000 个，跳过隐藏文件）
    static func collectFiles(in dir: URL, root base: URL, limit: Int = 3000) -> [VGSaveFile] {
        let fm = FileManager.default
        let keys: [URLResourceKey] = [.isRegularFileKey, .fileSizeKey, .contentModificationDateKey]
        guard let en = fm.enumerator(at: dir, includingPropertiesForKeys: keys, options: [.skipsHiddenFiles, .skipsPackageDescendants]) else {
            return []
        }
        var out: [VGSaveFile] = []
        for case let item as URL in en {
            if out.count >= limit { break }
            guard let values = try? item.resourceValues(forKeys: Set(keys)), values.isRegularFile == true else { continue }
            let rel = relativePath(item, under: base)
            if rel.isEmpty { continue }
            out.append(VGSaveFile(relativePath: rel, url: item, byteCount: values.fileSize ?? 0,
                                  modified: values.contentModificationDate))
        }
        out.sort { $0.relativePath.localizedStandardCompare($1.relativePath) == .orderedAscending }
        return out
    }

    /// 在游戏目录中定位常见存档目录与根目录存档文件（广度优先，最多检查约 160 个目录）
    static func locate(gameRoot: URL) -> [VGSaveLocation] {
        let fm = FileManager.default
        var locations: [VGSaveLocation] = []
        var used = Set<String>()
        var queue: [(url: URL, depth: Int)] = [(gameRoot, 0)]
        var visited = 0
        while !queue.isEmpty {
            let (dir, depth) = queue.removeFirst()
            visited += 1
            if visited > 160 { break }
            let kids = (try? fm.contentsOfDirectory(at: dir, includingPropertiesForKeys: [.isDirectoryKey], options: [.skipsHiddenFiles])) ?? []
            for kid in kids.sorted(by: { $0.lastPathComponent.localizedStandardCompare($1.lastPathComponent) == .orderedAscending }) {
                guard let vals = try? kid.resourceValues(forKeys: [.isDirectoryKey]), vals.isDirectory == true else { continue }
                let name = kid.lastPathComponent
                let rel = relativePath(kid, under: gameRoot)
                if isSaveDirName(name) {
                    let files = collectFiles(in: kid, root: gameRoot)
                    if !files.isEmpty, used.insert(rel).inserted {
                        locations.append(VGSaveLocation(relativeDir: rel, url: kid, files: files))
                    }
                    continue
                }
                if depth < 2 { queue.append((kid, depth + 1)) }
            }
        }
        // 游戏根目录下的直接存档文件（例如 *.sav / *.sgd）
        var rootFiles: [VGSaveFile] = []
        let keys: [URLResourceKey] = [.isRegularFileKey, .fileSizeKey, .contentModificationDateKey]
        let rootKids = (try? fm.contentsOfDirectory(at: gameRoot, includingPropertiesForKeys: Array(keys), options: [.skipsHiddenFiles])) ?? []
        for kid in rootKids {
            guard let values = try? kid.resourceValues(forKeys: Set(keys)), values.isRegularFile == true else { continue }
            if saveExtensions.contains(kid.pathExtension.lowercased()) {
                let rel = relativePath(kid, under: gameRoot)
                if !rel.isEmpty {
                    rootFiles.append(VGSaveFile(relativePath: rel, url: kid, byteCount: values.fileSize ?? 0,
                                                modified: values.contentModificationDate))
                }
            }
        }
        if !rootFiles.isEmpty, used.insert(".").inserted {
            rootFiles.sort { $0.relativePath.localizedStandardCompare($1.relativePath) == .orderedAscending }
            locations.append(VGSaveLocation(relativeDir: ".", url: gameRoot, files: rootFiles))
        }
        return locations
    }
}

/// 每游戏「独立存档目录（存档集）」管理：Documents/SaveData/<游戏键>/<存档集名>/
/// 启用后，启动游戏前把该目录写入进程环境变量 VGEMU_SAVEDIR；核心中读取该变量的引擎（Artemis、Yu-Ris）据此读写存档，
/// 其他引擎忽略该变量（仍使用游戏目录内存档，可用下方的备份/恢复管理）。
enum VGSaveSetManager {
    static let enabledPrefix = "vgemu.save.sets.enabled."
    static let activeKeyPrefix = "vgemu.save.sets.active."
    static let savedirEnvKey = "VGEMU_SAVEDIR"
    static let defaultSetName = "默认"
    /// 备份清单中代表「独立存档目录」文件的相对路径前缀（恢复时写回当前启用存档集目录）
    static let savedirMarker = "vgemu-savedir/"

    private static var defaults: UserDefaults { UserDefaults.standard }

    static var saveDataRoot: URL {
        return VGToolbox.docs.appendingPathComponent("SaveData", isDirectory: true)
    }

    static func gameSaveDataRoot(for root: String) -> URL {
        return saveDataRoot.appendingPathComponent(VGToolbox.gameKey(for: root), isDirectory: true)
    }

    static func isEnabled(for root: String) -> Bool {
        guard !root.isEmpty else { return false }
        return defaults.bool(forKey: enabledPrefix + root)
    }

    /// 磁盘上已存在的存档集目录名（按名称排序；默认集排最前）
    static func sets(for root: String) -> [String] {
        let fm = FileManager.default
        let dir = gameSaveDataRoot(for: root)
        let names = ((try? fm.contentsOfDirectory(atPath: dir.path)) ?? []).filter { name in
            if name.hasPrefix(".") { return false }
            var isDir: ObjCBool = false
            return fm.fileExists(atPath: dir.appendingPathComponent(name).path, isDirectory: &isDir) && isDir.boolValue
        }
        return names.sorted { lhs, rhs in
            if lhs == defaultSetName { return true }
            if rhs == defaultSetName { return false }
            return lhs.localizedStandardCompare(rhs) == .orderedAscending
        }
    }

    /// 当前生效的存档集名（保存值不存在时回退到第一个集或默认集）
    static func activeSet(for root: String) -> String {
        let stored = defaults.string(forKey: activeKeyPrefix + root) ?? ""
        let existing = sets(for: root)
        if !stored.isEmpty && existing.contains(stored) { return stored }
        if let first = existing.first { return first }
        return defaultSetName
    }

    static func setDirectory(for root: String, set: String) -> URL {
        return gameSaveDataRoot(for: root).appendingPathComponent(set, isDirectory: true)
    }

    /// 启用 / 关闭独立存档目录；启用时确保默认存档集目录存在
    static func setEnabled(_ on: Bool, for root: String) {
        guard !root.isEmpty else { return }
        if on {
            defaults.set(true, forKey: enabledPrefix + root)
            let dir = setDirectory(for: root, set: activeSet(for: root))
            try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        } else {
            defaults.removeObject(forKey: enabledPrefix + root)
        }
        VGLog.write("save.sets.toggle root=\(root) enabled=\(on ? 1 : 0) active=\(activeSet(for: root))")
    }

    /// 新建空存档集（重名或非法名称返回错误）；返回 (集合名, 错误)
    static func addSet(named raw: String, for root: String) -> (name: String?, error: String?) {
        let safe = VGToolbox.sanitizeComponent(raw, maxLength: 36, fallback: "")
        if safe.isEmpty { return (nil, "请输入存档集名称") }
        let dir = setDirectory(for: root, set: safe)
        if FileManager.default.fileExists(atPath: dir.path) { return (nil, "同名存档集已存在") }
        do {
            try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        } catch {
            return (nil, "创建存档集失败：" + error.localizedDescription)
        }
        VGLog.write("save.sets.add root=\(root) set=\(safe)")
        return (safe, nil)
    }

    static func switchActive(to name: String, for root: String) {
        guard sets(for: root).contains(name) else { return }
        let old = activeSet(for: root)
        defaults.set(name, forKey: activeKeyPrefix + root)
        VGLog.write("save.sets.switch root=\(root) from=\(old) to=\(name)")
    }

    /// 删除存档集目录（仅限 Documents/SaveData/<游戏键>/ 之内）；若删的是当前集则自动切到剩余集
    static func deleteSet(named name: String, for root: String) -> String? {
        let fm = FileManager.default
        let existing = sets(for: root)
        if existing.count <= 1 { return "至少保留一个存档集" }
        let dir = setDirectory(for: root, set: name)
        let base = gameSaveDataRoot(for: root).standardizedFileURL.path + "/"
        guard dir.standardizedFileURL.path.hasPrefix(base), fm.fileExists(atPath: dir.path) else {
            return "找不到该存档集"
        }
        let wasActive = activeSet(for: root) == name
        do {
            try fm.removeItem(at: dir)
        } catch {
            return "删除失败：" + error.localizedDescription
        }
        if wasActive {
            defaults.removeObject(forKey: activeKeyPrefix + root)
            _ = activeSet(for: root)
        }
        VGLog.write("save.sets.delete root=\(root) set=\(name)")
        return nil
    }

    /// 启动游戏前写入 VGEMU_SAVEDIR（GameController.start 在创建会话前调用）；未启用时确保 unset
    static func prepareEnvironment(for root: String) {
        guard isEnabled(for: root), !root.isEmpty else {
            _ = unsetenv(savedirEnvKey)
            return
        }
        let name = activeSet(for: root)
        let dir = setDirectory(for: root, set: name)
        try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        _ = setenv(savedirEnvKey, dir.path, 1)
        VGLog.write("save.sets.env root=\(root) set=\(name) enabled=1")
    }

    /// 游戏结束后清理，避免影响其他游戏或其他逻辑
    static func clearEnvironment() {
        _ = unsetenv(savedirEnvKey)
    }

    /// 把独立存档目录（当前存档集）的现有文件映射成带前缀的只读位置，便于一起备份
    static func currentSetLocation(for root: String) -> VGSaveLocation? {
        guard isEnabled(for: root) else { return nil }
        let name = activeSet(for: root)
        let dir = setDirectory(for: root, set: name)
        let files = VGSaveScanner.collectFiles(in: dir, root: dir).map { file in
            VGSaveFile(relativePath: savedirMarker + file.relativePath, url: file.url, byteCount: file.byteCount, modified: file.modified)
        }
        if files.isEmpty { return nil }
        return VGSaveLocation(relativeDir: "独立存档目录 · " + name, url: dir, files: files)
    }
}

/// 存档集备份 / 导出 / 导入 / 恢复（Documents/SaveBackups/<游戏键>/<存档集名>/ 与 .../Exports/*.zip）
enum VGSaveManager {
    static var backupsRoot: URL {
        return VGToolbox.docs.appendingPathComponent("SaveBackups", isDirectory: true)
    }

    static func gameBackupRoot(for root: String) -> URL {
        return backupsRoot.appendingPathComponent(VGToolbox.gameKey(for: root), isDirectory: true)
    }

    static var exportsRoot: URL {
        return backupsRoot.appendingPathComponent("Exports", isDirectory: true)
    }

    /// 定位某游戏当前的全部存档位置：游戏目录内的常见存档目录 + （启用时）独立存档目录的当前存档集
    static func locateAll(for game: VGToolGame) -> [VGSaveLocation] {
        var out: [VGSaveLocation] = []
        if let setLoc = VGSaveSetManager.currentSetLocation(for: game.root) {
            out.append(setLoc)
        }
        out.append(contentsOf: VGSaveScanner.locate(gameRoot: URL(fileURLWithPath: game.root, isDirectory: true)))
        return out
    }

    /// 列出某游戏的全部备份存档集（按创建时间倒序）
    static func listBackupSets(for root: String) -> [VGSaveSet] {
        let fm = FileManager.default
        let dir = gameBackupRoot(for: root)
        let items = (try? fm.contentsOfDirectory(at: dir, includingPropertiesForKeys: [.isDirectoryKey], options: [.skipsHiddenFiles])) ?? []
        var sets: [VGSaveSet] = []
        for item in items {
            let name = item.lastPathComponent
            if name.hasPrefix(".") { continue }
            guard let vals = try? item.resourceValues(forKeys: [.isDirectoryKey]), vals.isDirectory == true else { continue }
            let manifestURL = item.appendingPathComponent("manifest.json")
            if let data = try? Data(contentsOf: manifestURL), let m = try? JSONDecoder().decode(VGSaveManifest.self, from: data) {
                let created = VGToolbox.date(fromISO: m.createdAtText) ?? Date(timeIntervalSince1970: m.createdAt)
                sets.append(VGSaveSet(name: name, url: item, createdAt: created, createdAtText: VGToolbox.dateTimeText(created),
                                      fileCount: m.files.count, byteCount: m.files.reduce(0) { $0 + $1.bytes }, hasManifest: true,
                                      pinned: m.pinned ?? false))
            } else {
                let stats = VGToolbox.directoryStats(item.appendingPathComponent("files", isDirectory: true))
                let attrs = try? fm.attributesOfItem(atPath: item.path)
                let created = attrs?[.creationDate] as? Date
                sets.append(VGSaveSet(name: name, url: item, createdAt: created, createdAtText: VGToolbox.dateTimeText(created),
                                      fileCount: stats.files, byteCount: stats.bytes, hasManifest: false))
            }
        }
        sets.sort { ($0.createdAt ?? Date.distantPast) > ($1.createdAt ?? Date.distantPast) }
        return sets
    }

    /// 备份当前存档到新存档集（重名自动追加序号）；返回 (存档集, 错误)
    static func createBackup(game: VGToolGame, locations: [VGSaveLocation], setName rawName: String) -> (set: VGSaveSet?, error: String?) {
        let fm = FileManager.default
        let fallback = "存档集-" + VGToolbox.stampText()
        let safeName = VGToolbox.sanitizeComponent(rawName, maxLength: 40, fallback: fallback)
        let gameDir = gameBackupRoot(for: game.root)
        var finalName = safeName
        var dest = gameDir.appendingPathComponent(finalName, isDirectory: true)
        var suffix = 2
        while fm.fileExists(atPath: dest.path) {
            finalName = safeName + "-" + String(suffix)
            dest = gameDir.appendingPathComponent(finalName, isDirectory: true)
            suffix += 1
            if suffix > 500 { return (nil, "同名存档集过多，请换一个名称") }
        }
        let filesDir = dest.appendingPathComponent("files", isDirectory: true)
        do {
            try fm.createDirectory(at: filesDir, withIntermediateDirectories: true)
            var entries: [VGSaveManifest.Entry] = []
            for loc in locations {
                for file in loc.files {
                    guard VGToolbox.isSafeRelativePath(file.relativePath) else { continue }
                    let target = filesDir.appendingPathComponent(file.relativePath)
                    try fm.createDirectory(at: target.deletingLastPathComponent(), withIntermediateDirectories: true)
                    if fm.fileExists(atPath: target.path) { try fm.removeItem(at: target) }
                    try fm.copyItem(at: file.url, to: target)
                    let bytes = ((try? fm.attributesOfItem(atPath: file.url.path))?[.size] as? NSNumber)?.intValue ?? file.byteCount
                    entries.append(VGSaveManifest.Entry(path: file.relativePath, bytes: bytes, modified: file.modified?.timeIntervalSince1970))
                }
            }
            let now = Date()
            let manifest = VGSaveManifest(version: 1, gameTitle: game.displayTitle, engine: game.engine, gameRoot: game.root,
                                          setName: finalName, createdAt: now.timeIntervalSince1970, createdAtText: VGToolbox.isoText(now),
                                          files: entries, note: "Moonreel 存档集备份", pinned: false)
            let enc = JSONEncoder()
            enc.outputFormatting = [.prettyPrinted, .sortedKeys]
            try enc.encode(manifest).write(to: dest.appendingPathComponent("manifest.json"), options: .atomic)
            let byteTotal = entries.reduce(0) { $0 + $1.bytes }
            let set = VGSaveSet(name: finalName, url: dest, createdAt: now, createdAtText: VGToolbox.dateTimeText(now),
                                fileCount: entries.count, byteCount: byteTotal, hasManifest: true)
            VGLog.write("save.backup.create root=\(game.root) set=\(finalName) files=\(entries.count) bytes=\(byteTotal)")
            // R10-15：新建备份后按保留策略清理旧备份（只清未固定的，新备份与固定备份永不在此被删）
            let pruned = VGSaveRetention.apply(for: game.root, protecting: finalName)
            if !pruned.isEmpty {
                VGLog.write("save.retention.pruned root=\(game.root) removed=\(pruned.joined(separator: ","))")
            }
            return (set, nil)
        } catch {
            try? fm.removeItem(at: dest)
            VGLog.write("save.backup.create.fail root=\(game.root) reason=\(error.localizedDescription)")
            return (nil, "备份失败：" + error.localizedDescription)
        }
    }

    /// 删除备份存档集（仅限 SaveBackups/<游戏键>/ 之内的目录）
    static func deleteBackupSet(for root: String, set: VGSaveSet) -> String? {
        let fm = FileManager.default
        let base = gameBackupRoot(for: root).standardizedFileURL.path + "/"
        let target = set.url.standardizedFileURL
        guard target.path.hasPrefix(base), fm.fileExists(atPath: target.path) else { return "找不到该存档集" }
        do {
            try fm.removeItem(at: target)
        } catch {
            return "删除失败：" + error.localizedDescription
        }
        VGLog.write("save.backup.delete root=\(root) set=\(set.name)")
        return nil
    }

    /// R10-15：固定 / 取消固定备份存档集（写回 manifest.json 的 pinned 字段；只改 Moonreel 自己的备份目录）
    static func setPinned(_ pinned: Bool, for root: String, set: VGSaveSet) -> String? {
        let fm = FileManager.default
        let base = gameBackupRoot(for: root).standardizedFileURL.path + "/"
        let target = set.url.standardizedFileURL
        guard target.path.hasPrefix(base), fm.fileExists(atPath: target.path) else { return "找不到该存档集" }
        let manifestURL = target.appendingPathComponent("manifest.json")
        guard let data = try? Data(contentsOf: manifestURL), var manifest = try? JSONDecoder().decode(VGSaveManifest.self, from: data) else {
            return "存档集缺少可读的 manifest.json，无法固定"
        }
        manifest.pinned = pinned
        do {
            let enc = JSONEncoder()
            enc.outputFormatting = [.prettyPrinted, .sortedKeys]
            try enc.encode(manifest).write(to: manifestURL, options: .atomic)
        } catch {
            return "保存固定标记失败：" + error.localizedDescription
        }
        VGLog.write("save.backup.pin root=\(root) set=\(set.name) pinned=\(pinned ? 1 : 0)")
        return nil
    }

    /// 把备份存档集打包成存储模式 zip（Documents/SaveBackups/Exports/），供分享 / 备份到「文件」
    static func exportZip(root: String, set: VGSaveSet) -> (url: URL?, error: String?) {
        let fm = FileManager.default
        let setDir = set.url.standardizedFileURL
        let keys: [URLResourceKey] = [.isRegularFileKey, .isDirectoryKey, .contentModificationDateKey]
        guard let en = fm.enumerator(at: setDir, includingPropertiesForKeys: keys, options: [.skipsHiddenFiles, .skipsPackageDescendants]) else {
            return (nil, "无法读取存档集目录")
        }
        var entries: [VGZipEntry] = []
        for case let item as URL in en {
            let vals = try? item.resourceValues(forKeys: Set(keys))
            let rel = VGSaveScanner.relativePath(item, under: setDir)
            if vals?.isDirectory == true {
                if !rel.isEmpty { entries.append(VGZipEntry(path: rel, isDirectory: true, data: Data(), modified: vals?.contentModificationDate)) }
            } else if vals?.isRegularFile == true {
                if entries.count > VGZipWriter.maxEntries - 2 { return (nil, "存档集文件过多，无法打包") }
                guard let data = try? Data(contentsOf: item) else { return (nil, "无法读取文件：" + rel) }
                entries.append(VGZipEntry(path: rel, isDirectory: false, data: data, modified: vals?.contentModificationDate))
            }
        }
        entries.sort { $0.path.localizedStandardCompare($1.path) == .orderedAscending }
        let baseName = VGToolbox.gameKey(for: root) + "-" + set.name
        let fileName = VGToolbox.sanitizeComponent(baseName, maxLength: 90, fallback: "save-set") + ".zip"
        let out = exportsRoot.appendingPathComponent(fileName)
        do {
            let bytes = try VGZipWriter.write(entries: entries, to: out)
            VGLog.write("save.export root=\(root) set=\(set.name) file=\(fileName) bytes=\(bytes)")
            return (out, nil)
        } catch {
            VGLog.write("save.export.fail root=\(root) set=\(set.name) reason=\(error.localizedDescription)")
            return (nil, error.localizedDescription)
        }
    }

    /// 导入 Moonreel 导出的存档集 zip，写入 Documents/SaveBackups/<当前游戏键>/ 作为新存档集（不改游戏目录）
    static func importZip(from url: URL, game: VGToolGame) -> VGSaveImportOutcome {
        let fm = FileManager.default
        let scoped = url.startAccessingSecurityScopedResource()
        defer { if scoped { url.stopAccessingSecurityScopedResource() } }
        let entries: [VGZipEntry]
        do {
            entries = try VGZipReader.read(url: url)
        } catch {
            VGLog.write("save.import.fail root=\(game.root) reason=\(error.localizedDescription)")
            return VGSaveImportOutcome(setName: nil, fileCount: 0, error: "读取存档集失败：" + error.localizedDescription)
        }
        guard let manifestEntry = entries.first(where: { !$0.isDirectory && $0.path == "manifest.json" }) else {
            VGLog.write("save.import.fail root=\(game.root) reason=no-manifest")
            return VGSaveImportOutcome(setName: nil, fileCount: 0, error: "压缩包里没有 manifest.json，不是 Moonreel 导出的存档集")
        }
        guard let manifest = try? JSONDecoder().decode(VGSaveManifest.self, from: manifestEntry.data), manifest.version == 1 else {
            return VGSaveImportOutcome(setName: nil, fileCount: 0, error: "存档集清单格式不受支持")
        }
        var payload: [(rel: String, data: Data)] = []
        var total = 0
        for e in entries where !e.isDirectory {
            if e.path == "manifest.json" { continue }
            guard e.path.hasPrefix("files/") else {
                return VGSaveImportOutcome(setName: nil, fileCount: 0, error: "存档集包含未知条目：" + e.path)
            }
            let rel = String(e.path.dropFirst("files/".count))
            guard VGToolbox.isSafeRelativePath(rel) else {
                return VGSaveImportOutcome(setName: nil, fileCount: 0, error: "存档集条目路径无效：" + e.path)
            }
            total += e.data.count
            payload.append((rel, e.data))
        }
        let rawName = manifest.setName.isEmpty ? "导入存档集" : manifest.setName
        let baseName = VGToolbox.sanitizeComponent(rawName, maxLength: 32, fallback: "导入存档集")
        let gameDir = gameBackupRoot(for: game.root)
        var finalName = baseName + "-导入"
        var dest = gameDir.appendingPathComponent(finalName, isDirectory: true)
        var idx = 2
        while fm.fileExists(atPath: dest.path) {
            finalName = baseName + "-导入" + String(idx)
            dest = gameDir.appendingPathComponent(finalName, isDirectory: true)
            idx += 1
            if idx > 500 { return VGSaveImportOutcome(setName: nil, fileCount: 0, error: "同名存档集过多") }
        }
        let filesDir = dest.appendingPathComponent("files", isDirectory: true)
        do {
            try fm.createDirectory(at: filesDir, withIntermediateDirectories: true)
            for item in payload {
                let target = filesDir.appendingPathComponent(item.rel)
                try fm.createDirectory(at: target.deletingLastPathComponent(), withIntermediateDirectories: true)
                try item.data.write(to: target, options: .atomic)
            }
            let now = Date()
            var updated = manifest
            updated.setName = finalName
            updated.gameRoot = game.root
            updated.gameTitle = game.displayTitle
            updated.engine = game.engine
            updated.createdAt = now.timeIntervalSince1970
            updated.createdAtText = VGToolbox.isoText(now)
            updated.note = "从 " + url.lastPathComponent + " 导入（原集合：" + manifest.setName + "）"
            updated.pinned = false
            let enc = JSONEncoder()
            enc.outputFormatting = [.prettyPrinted, .sortedKeys]
            try enc.encode(updated).write(to: dest.appendingPathComponent("manifest.json"), options: .atomic)
            VGLog.write("save.import.ok root=\(game.root) set=\(finalName) files=\(payload.count) bytes=\(total)")
            return VGSaveImportOutcome(setName: finalName, fileCount: payload.count, error: nil)
        } catch {
            try? fm.removeItem(at: dest)
            VGLog.write("save.import.fail root=\(game.root) reason=\(error.localizedDescription)")
            return VGSaveImportOutcome(setName: nil, fileCount: 0, error: "写入存档集失败：" + error.localizedDescription)
        }
    }

    /// 把备份存档集恢复到游戏（会写回游戏目录 / 当前独立存档目录；写回前自动备份当前存档）
    static func restore(set: VGSaveSet, game: VGToolGame, currentLocations: [VGSaveLocation]) -> VGSaveRestoreOutcome {
        let fm = FileManager.default
        let manifestURL = set.url.appendingPathComponent("manifest.json")
        guard let data = try? Data(contentsOf: manifestURL), let manifest = try? JSONDecoder().decode(VGSaveManifest.self, from: data) else {
            return VGSaveRestoreOutcome(restored: 0, skipped: [], autoBackupName: nil, error: "存档集缺少可读的 manifest.json")
        }
        var autoName: String?
        if currentLocations.contains(where: { !$0.files.isEmpty }) {
            let result = createBackup(game: game, locations: currentLocations, setName: "恢复前自动备份-" + VGToolbox.stampText())
            if let created = result.set {
                autoName = created.name
            } else {
                return VGSaveRestoreOutcome(restored: 0, skipped: [], autoBackupName: nil,
                                            error: result.error ?? "恢复前自动备份失败，已取消恢复")
            }
        }
        let gameRootURL = URL(fileURLWithPath: game.root, isDirectory: true)
        let filesDir = set.url.appendingPathComponent("files", isDirectory: true)
        let activeSetDir = VGSaveSetManager.setDirectory(for: game.root, set: VGSaveSetManager.activeSet(for: game.root))
        let setEnabled = VGSaveSetManager.isEnabled(for: game.root)
        var restored = 0
        var skipped: [String] = []
        var firstError: String?
        for entry in manifest.files {
            let rel = entry.path
            guard VGToolbox.isSafeRelativePath(rel) else { skipped.append(rel); continue }
            let src = filesDir.appendingPathComponent(rel)
            guard fm.fileExists(atPath: src.path) else { skipped.append(rel); continue }
            var target: URL?
            if rel.hasPrefix(VGSaveSetManager.savedirMarker) {
                if !setEnabled { skipped.append(rel); continue }
                let rest = String(rel.dropFirst(VGSaveSetManager.savedirMarker.count))
                target = VGToolbox.confinedURL(root: activeSetDir, relativePath: rest)
            } else {
                target = VGToolbox.confinedURL(root: gameRootURL, relativePath: rel)
            }
            guard let dest = target else { skipped.append(rel); continue }
            do {
                try fm.createDirectory(at: dest.deletingLastPathComponent(), withIntermediateDirectories: true)
                if fm.fileExists(atPath: dest.path) { try fm.removeItem(at: dest) }
                try fm.copyItem(at: src, to: dest)
                restored += 1
            } catch {
                skipped.append(rel)
                if firstError == nil { firstError = error.localizedDescription }
            }
        }
        VGLog.write("save.restore root=\(game.root) set=\(set.name) restored=\(restored) skipped=\(skipped.count) autobackup=\(autoName ?? "none")")
        return VGSaveRestoreOutcome(restored: restored, skipped: skipped, autoBackupName: autoName,
                                    error: restored == 0 ? (firstError ?? "没有可恢复的文件") : nil)
    }

    /// 清理导出目录里的旧 zip（只保留最近若干份）
    static func pruneExports(keeping: Int = 12) {
        let fm = FileManager.default
        let dir = exportsRoot
        guard let items = try? fm.contentsOfDirectory(at: dir, includingPropertiesForKeys: [.contentModificationDateKey], options: [.skipsHiddenFiles]) else { return }
        let zips = items.filter { $0.pathExtension.lowercased() == "zip" }.sorted { lhs, rhs in
            let ld = (try? lhs.resourceValues(forKeys: [.contentModificationDateKey]))?.contentModificationDate ?? Date.distantPast
            let rd = (try? rhs.resourceValues(forKeys: [.contentModificationDateKey]))?.contentModificationDate ?? Date.distantPast
            return ld > rd
        }
        if zips.count > keeping {
            for old in zips.dropFirst(keeping) { try? fm.removeItem(at: old) }
        }
    }

    /// 工具箱首页统计：全部备份存档集数量与占用
    static func totalBackupStats() -> (sets: Int, bytes: Int) {
        let fm = FileManager.default
        var sets = 0
        var bytes = 0
        guard let items = try? fm.contentsOfDirectory(at: backupsRoot, includingPropertiesForKeys: [.isDirectoryKey], options: [.skipsHiddenFiles]) else {
            return (0, 0)
        }
        for item in items where item.lastPathComponent != "Exports" {
            let children = (try? fm.contentsOfDirectory(at: item, includingPropertiesForKeys: [.isDirectoryKey], options: [.skipsHiddenFiles])) ?? []
            for child in children {
                if fm.fileExists(atPath: child.appendingPathComponent("manifest.json").path) {
                    sets += 1
                    bytes += VGToolbox.directoryStats(child).bytes
                }
            }
        }
        return (sets, bytes)
    }
}

/// R10-15：固定备份与自动清理策略。默认关闭；开启后每个游戏只保留最近 N 套「未固定」备份，
/// 固定备份（pinned）永不自动删除，只能手动取消固定或手动删除。
enum VGSaveRetention {
    static let enabledKey = "vgemu.save.retention.enabled"
    static let limitKey = "vgemu.save.retention.limit"
    static let defaultLimit = 8
    static let minLimit = 2
    static let maxLimit = 50

    private static var defaults: UserDefaults { UserDefaults.standard }

    static var isEnabled: Bool { defaults.bool(forKey: enabledKey) }

    static var limit: Int {
        let v = defaults.integer(forKey: limitKey)
        if v < minLimit || v > maxLimit { return defaultLimit }
        return v
    }

    static func setEnabled(_ on: Bool) {
        defaults.set(on, forKey: enabledKey)
        VGLog.write("save.retention.config enabled=\(on ? 1 : 0) limit=\(limit)")
    }

    static func setLimit(_ value: Int) {
        let clamped = min(maxLimit, max(minLimit, value))
        defaults.set(clamped, forKey: limitKey)
        VGLog.write("save.retention.config enabled=\(isEnabled ? 1 : 0) limit=\(clamped)")
    }

    /// 按保留策略清理某游戏最旧的未固定备份；返回被删除的存档集名。
    /// protecting 为刚创建/恢复使用的存档集名（计入名额且永不删除）。
    @discardableResult
    static func apply(for root: String, protecting: String? = nil) -> [String] {
        guard isEnabled else { return [] }
        let keep = limit
        let sets = VGSaveManager.listBackupSets(for: root)   // 按创建时间倒序
        var unpinnedKept = 0
        var removed: [String] = []
        for set in sets {
            if set.pinned { continue }                        // 固定备份：不占名额，永不自动删除
            if let protecting, set.name == protecting {
                unpinnedKept += 1
                continue
            }
            if unpinnedKept < keep {
                unpinnedKept += 1
                continue
            }
            if VGSaveManager.deleteBackupSet(for: root, set: set) == nil {
                removed.append(set.name)
            }
        }
        return removed
    }
}
