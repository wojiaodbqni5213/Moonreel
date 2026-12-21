import Foundation
import PLzmaSDK

// Own only the scratch directory. File-provider URLs stay scoped until streams close.
// R8-10：先经 ImportStaging 分块拷入本地临时目录（覆盖 iCloud 占位文件与安全作用域），
// 再按层解压 7z / zip / rar / tar / gz / xz；只在临时目录内整理目录结构，最后整体移入游戏库，不写源目录。
enum LayeredImport {
    enum Failure: LocalizedError {
        case invalid(String)
        case password(Int)
        case iCloud(String)
        case access(String)
        var errorDescription: String? {
            switch self {
            case .invalid(let message): return message
            case .password(let depth): return "第 \(depth) 层需要密码，或密码有误、数据损坏"
            case .iCloud(let message): return message
            case .access(let message): return message
            }
        }
    }
    static let magic: [UInt8] = [0x37, 0x7a, 0xbc, 0xaf, 0x27, 0x1c]
    static let maxLayers = 8
    static let maxParts = 999
    static let diskReserveBytes: UInt64 = 64 * 1024 * 1024
    // 单层顶层只有一个文件夹时允许去掉这层多余外壳；这些名字属于引擎布局，保留不动
    static let layoutProtectedNames: Set<String> = ["game", "renpy", "saves", "save", "data", "resources", "www", "audio", "movie", "fonts", "script", "scripts"]

    static func part(_ url: URL) -> Int? {
        let ext = url.pathExtension
        guard ext.count >= 3, ext.allSatisfy({ $0.isNumber }),
              url.deletingPathExtension().pathExtension.lowercased() == "7z" else { return nil }
        return Int(ext)
    }
    static func header(_ url: URL) throws -> [UInt8] {
        let file = try FileHandle(forReadingFrom: url)
        defer { try? file.close() }
        return Array(try file.read(upToCount: 32) ?? Data())
    }
    /// 读文件头 512 字节用于识别嵌套归档（7z 自有解码；zip/rar/tar/gz/xz/bz2 交给 core VGImportArchiveEx）
    enum Format { case sevenZ, zip, rar, gzip, xz, bzip2, tar, unknown }
    static func sniff(_ url: URL) throws -> [UInt8] {
        let file = try FileHandle(forReadingFrom: url)
        defer { try? file.close() }
        return Array(try file.read(upToCount: 512) ?? Data())
    }
    static func format(of head: [UInt8]) -> Format {
        if head.starts(with: magic) { return .sevenZ }
        if head.starts(with: [0x50, 0x4b, 3, 4]) || head.starts(with: [0x50, 0x4b, 5, 6]) || head.starts(with: [0x50, 0x4b, 7, 8]) { return .zip }
        if head.starts(with: [0x52, 0x61, 0x72, 0x21, 0x1a, 0x07]) { return .rar }
        if head.starts(with: [0x1f, 0x8b]) { return .gzip }
        if head.starts(with: [0xfd, 0x37, 0x7a, 0x58, 0x5a, 0x00]) { return .xz }
        if head.starts(with: Array("BZh".utf8)) { return .bzip2 }
        if head.count >= 262, Array(head[257..<262]) == Array("ustar".utf8) { return .tar }
        return .unknown
    }
    static func isNestedArchive(_ head: [UInt8]) -> Bool {
        switch format(of: head) {
        case .sevenZ, .zip, .rar, .gzip, .xz, .tar: return true
        case .bzip2, .unknown: return false
        }
    }
    static func validate(_ urls: [URL], _ bytes: [UInt8]) throws {
        guard bytes.count == 32, bytes.starts(with: magic) else { throw Failure.invalid("7z 首卷文件头无效") }
        guard urls.count <= maxParts else { throw Failure.invalid("分卷数量过多（超过 \(maxParts) 卷）") }
        func number(_ start: Int) -> UInt64 {
            bytes[start..<(start+8)].reversed().reduce(UInt64(0)) { ($0 << 8) | UInt64($1) }
        }
        var size: UInt64 = 0
        for url in urls {
            let file = try FileHandle(forReadingFrom: url)
            defer { try? file.close() }
            let n = try file.seekToEnd()
            guard n > 0, n <= UInt64.max - size else { throw Failure.invalid("分卷大小异常") }
            size += n
        }
        guard size >= 32, number(12) <= size - 32, number(20) == size - 32 - number(12) else {
            throw Failure.invalid("7z 长度不符，请检查尾卷是否缺失，选中同组全部分卷")
        }
    }
    static func unpack(_ urls: [URL], into folder: URL, depth: Int, password: String, progress: ((String) -> Void)? = nil) throws {
        let streams = try urls.map { try InStream(path: PLzmaSDK.Path($0.path)) }
        let input = streams.count == 1 ? streams[0] : try InStream(streams: streams)
        let decoder = try PLzmaSDK.Decoder(stream: input, fileType: .sevenZ)
        if !password.isEmpty { try decoder.setPassword(password) }
        guard (try? decoder.open()) == true else { throw Failure.password(depth) }
        let count = try decoder.count()
        guard count > 0, count <= 200000 else { throw Failure.invalid("7z 条目数量异常") }
        let outputs = try ItemOutStreamArray(capacity: count)
        let fm = FileManager.default
        let available = ImportDisk.availableBytes(at: folder)
        let reserve = min(diskReserveBytes, available / 16)
        var remaining: UInt64 = available > reserve ? available - reserve : 0
        let basePath = folder.standardizedFileURL.path
        var encrypted = false
        var names = Set<String>()
        var lastBucket = -1
        for index in 0..<count {
            let item = try decoder.item(at: index)
            let name = try item.path().description.replacingOccurrences(of: "\\", with: "/")
            let components = name.split(separator: "/")
            guard !name.hasPrefix("/"), !name.contains(":"), !components.isEmpty,
                  !components.contains(".."), !components.contains("."),
                  !name.unicodeScalars.contains(where: { $0.value < 0x20 }) else { throw Failure.invalid("7z 路径无效") }
            let relative = components.joined(separator: "/")
            let dst = folder.appendingPathComponent(relative).standardizedFileURL
            guard dst.path.hasPrefix(basePath + "/") else { throw Failure.invalid("7z 路径越界") }
            let parent = item.isDir ? dst : dst.deletingLastPathComponent()
            guard parent.path == basePath || parent.path.hasPrefix(basePath + "/") else { throw Failure.invalid("7z 路径越界") }
            try fm.createDirectory(at: parent, withIntermediateDirectories: true)
            if item.isDir { continue }
            guard names.insert(relative.lowercased()).inserted else { throw Failure.invalid("7z 文件名重复") }
            guard item.size <= remaining else {
                let need = ImportDisk.format(item.size)
                let avail = ImportDisk.format(available)
                throw Failure.invalid("第 \(depth) 层解压空间不足：需要约 " + need + "，可用 " + avail + "（已为系统预留余量），请清理设备空间后重试")
            }
            remaining -= item.size
            encrypted = encrypted || item.encrypted
            if encrypted && password.isEmpty { throw Failure.password(depth) }
            try outputs.add(item: item, stream: OutStream(path: PLzmaSDK.Path(dst.path)))
            let percent = Int((index + 1) * 100 / count)
            let bucket = percent / 5
            if bucket != lastBucket {
                lastBucket = bucket
                progress?("正在校验第 \(depth) 层 · \(percent)% · " + urls[0].lastPathComponent)
            }
        }
        guard !names.isEmpty else { throw Failure.invalid("7z 中没有文件") }
        progress?("正在解压第 \(depth) 层 · " + urls[0].lastPathComponent + " · " + String(count) + " 个条目")
        guard (try? decoder.extract(itemsToStreams: outputs)) == true else {
            if encrypted { throw Failure.password(depth) }
            let avail = ImportDisk.format(ImportDisk.availableBytes(at: folder))
            throw Failure.invalid("第 \(depth) 层解压失败，请检查文件和磁盘空间（当前可用 " + avail + "）")
        }
    }
    /// 删除解压产生的系统杂项（__MACOSX、.DS_Store、AppleDouble 等），避免干扰目录结构判断
    static func pruneJunk(in folder: URL) {
        let fm = FileManager.default
        guard let children = try? fm.contentsOfDirectory(at: folder, includingPropertiesForKeys: nil, options: []) else { return }
        for child in children where GameOverlay.isJunkName(child.lastPathComponent) {
            try? fm.removeItem(at: child)
        }
    }
    private static func soleChild(_ folder: URL) throws -> URL? {
        let children = try FileManager.default.contentsOfDirectory(at: folder, includingPropertiesForKeys: nil)
            .filter { !GameOverlay.isJunkName($0.lastPathComponent) }
        return children.count == 1 ? children[0] : nil
    }
    static func soleFile(_ folder: URL) throws -> URL? {
        guard var current = try soleChild(folder) else { return nil }
        for _ in 0..<16 {
            let info = try current.resourceValues(forKeys: [.isSymbolicLinkKey, .isDirectoryKey, .isRegularFileKey])
            guard info.isSymbolicLink != true else { throw Failure.invalid("不支持符号链接") }
            if info.isDirectory != true { return info.isRegularFile == true ? current : nil }
            guard let next = try soleChild(current) else { return nil }
            current = next
        }
        return nil
    }
    /// 顶层只有一个文件夹（且不是 game/data 等引擎布局目录名）时返回该文件夹，用于去掉多余的外层包装
    static func soleDirectory(_ folder: URL, maxDepth: Int = 1) -> URL? {
        var current = folder
        var found: URL?
        for _ in 0..<maxDepth {
            guard let child = try? soleChild(current) else { break }
            guard let info = try? child.resourceValues(forKeys: [.isSymbolicLinkKey, .isDirectoryKey]),
                  info.isSymbolicLink != true, info.isDirectory == true else { break }
            if layoutProtectedNames.contains(child.lastPathComponent.lowercased()) { break }
            found = child
            current = child
        }
        return found
    }
    /// 分层解压：7z 走 PLzmaSDK，其余格式交给 core VGImportArchiveEx；遇到唯一嵌套归档继续下一层。返回最终载荷目录（在 scratch 内）。
    static func extractLayers(urls initialURLs: [URL], scratch: URL, passwords: [Int: String], progress: @escaping (String) -> Void) throws -> URL {
        let fm = FileManager.default
        var urls = initialURLs
        guard let first = urls.first else { throw Failure.invalid("没有可导入的文件") }
        var probe = try sniff(first)
        var previous: URL?
        for depth in 1...maxLayers {
            let folder = scratch.appendingPathComponent("layer-\(depth)")
            try fm.createDirectory(at: folder, withIntermediateDirectories: false)
            let name = urls[0].lastPathComponent
            let pwd = passwords.filter { $0.key <= depth }.max { $0.key < $1.key }?.value ?? ""
            progress("正在解压第 \(depth) 层 · " + name)
            if probe.starts(with: magic) {
                try validate(urls, Array(probe.prefix(32)))
                try unpack(urls, into: folder, depth: depth, password: pwd, progress: progress)
            } else {
                var error: NSString?
                let status = VGImportArchiveEx(urls[0].path, folder.path, pwd.isEmpty ? nil : pwd, &error)
                if status == .needPassword || status == .badPassword { throw Failure.password(depth) }
                guard status == .ok else {
                    let raw = (error as String?) ?? ""
                    throw Failure.invalid(raw.isEmpty ? "第 \(depth) 层解压失败" : raw)
                }
            }
            if let old = previous { try? fm.removeItem(at: old) }
            previous = nil
            pruneJunk(in: folder)
            if let file = try soleFile(folder) {
                let next = try sniff(file)
                if isNestedArchive(next) {
                    progress("第 \(depth) 层内发现嵌套压缩包 " + file.lastPathComponent + "，继续解压")
                    VGLog.write("import: nested depth=\(depth) file=\(file.lastPathComponent)")
                    previous = folder
                    urls = [file]
                    probe = next
                    continue
                }
            }
            if let inner = soleDirectory(folder) {
                progress("正在整理目录结构 · 去除多余的外层文件夹")
                return inner
            }
            return folder
        }
        throw Failure.invalid("超过 \(maxLayers) 层压缩，已停止导入")
    }
    // Return false for existing non-7z importers (including multipart RAR).
    static func run(_ selection: [URL], root: URL, passwords: [Int: String], progress: @escaping (String) -> Void) throws -> Bool {
        if selection.isEmpty { return false }
        VGLog.write("import: layered enter count=\(selection.count) names=\(selection.prefix(4).map { $0.lastPathComponent }.joined(separator: ","))")
        let split = selection.contains { part($0) != nil }
        if !split && selection.count != 1 { return false }
        let scoped = selection.filter { $0.startAccessingSecurityScopedResource() }
        defer { scoped.forEach { $0.stopAccessingSecurityScopedResource() } }
        let started = Date().timeIntervalSince1970
        let selectionName = selection[0].lastPathComponent
        do {
            var urls = selection.sorted { (part($0) ?? 0) < (part($1) ?? 0) }
            let first = urls[0]
            if let values = try? first.resourceValues(forKeys: [.isDirectoryKey]), values.isDirectory == true {
                throw Failure.invalid("请选择压缩包文件；文件夹请先打包为 zip 或 7z 再导入")
            }
            let base = split ? first.deletingPathExtension() : first
            if split {
                guard urls.count <= maxParts else { throw Failure.invalid("分卷数量过多（超过 \(maxParts) 卷）") }
                for (i, url) in urls.enumerated() {
                    guard url.deletingPathExtension().lastPathComponent.lowercased() == base.lastPathComponent.lowercased(), part(url) == i + 1 else {
                        throw Failure.invalid(String(format: "请选择同一组分卷，检查 .%03d 是否缺失或重复", i + 1))
                    }
                }
            }
            let sourceKind = ImportSource.kind(of: first)
            if sourceKind == .iCloud {
                ImportSource.requestDownloadIfNeeded(first)
                if ImportSource.isNotDownloaded(first) { progress("正在从 iCloud 下载 " + first.lastPathComponent + "…") }
            }
            let head: [UInt8]
            do {
                head = try sniff(first)
            } catch {
                throw ImportStaging.mapCopyError(error, source: first, name: first.lastPathComponent)
            }
            if head.isEmpty && ImportSource.isNotDownloaded(first) {
                throw Failure.iCloud("「" + first.lastPathComponent + "」尚未从 iCloud 下载到本机，请先在「文件」App 中打开/下载该文件后重试")
            }
            if !split && !head.starts(with: magic) {
                VGLog.write("import: layered skip non-7z name=\(first.lastPathComponent) head=\(head.prefix(4).map { String(format: "%02x", $0) }.joined())")
                return false
            }
            VGLog.write("import: layered start name=\(selectionName) parts=\(urls.count) split=\(split ? "yes" : "no") source=\(sourceKind.rawValue)")
            progress("正在准备导入 · " + selectionName + "（" + sourceKind.title + "）")
            let fm = FileManager.default
            let scratch = fm.temporaryDirectory.appendingPathComponent("VG7-\(UUID().uuidString)")
            try fm.createDirectory(at: scratch, withIntermediateDirectories: false)
            defer { try? fm.removeItem(at: scratch) }
            var totalBytes: UInt64 = 0
            for url in urls { totalBytes += UInt64(max(0, (try? url.resourceValues(forKeys: [.fileSizeKey]).fileSize) ?? 0)) }
            try ImportDisk.ensureAvailable(totalBytes, reserve: 8 * 1024 * 1024, at: scratch, purpose: "读取压缩包到临时目录")
            urls = try ImportStaging.stage(urls, into: scratch.appendingPathComponent("staged"), progress: progress)
            let payload = try extractLayers(urls: urls, scratch: scratch, passwords: passwords, progress: progress)
            try fm.createDirectory(at: root, withIntermediateDirectories: true)
            let raw = base.deletingPathExtension().lastPathComponent
            let cleaned = raw.trimmingCharacters(in: .whitespacesAndNewlines)
            let stem = (cleaned.isEmpty || cleaned.hasPrefix(".")) ? "未命名游戏" : String(cleaned.prefix(120))
            var target = root.appendingPathComponent(stem)
            var i = 2
            while fm.fileExists(atPath: target.path) {
                target = root.appendingPathComponent("\(stem)_\(i)")
                i += 1
            }
            progress("正在移入游戏库 · " + target.lastPathComponent + "…")
            try fm.moveItem(at: payload, to: target)
            let elapsed = String(format: "%.1f", Date().timeIntervalSince1970 - started)
            VGLog.write("import: layered done name=\(selectionName) -> \(target.lastPathComponent) elapsed=\(elapsed)s")
            progress("导入完成 · " + target.lastPathComponent)
            return true
        } catch {
            let mapped = ChineseError.map(error)
            VGLog.write("import-fail layered name=\(selectionName) reason=\(mapped)")
            throw error
        }
    }
}
