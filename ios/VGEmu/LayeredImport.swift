import Foundation
import PLzmaSDK

// Own only the scratch directory. File-provider URLs stay scoped until streams close.
enum LayeredImport {
    enum Failure: LocalizedError {
        case invalid(String), password(Int)
        var errorDescription: String? {
            switch self {
            case .invalid(let message): return message
            case .password(let depth): return "第 \(depth) 层需要密码，或密码有误、数据损坏"
            }
        }
    }
    static let magic: [UInt8] = [0x37, 0x7a, 0xbc, 0xaf, 0x27, 0x1c]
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
    static func validate(_ urls: [URL], _ bytes: [UInt8]) throws {
        guard bytes.count == 32, bytes.starts(with: magic) else { throw Failure.invalid("7z 首卷文件头无效") }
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
    static func unpack(_ urls: [URL], into folder: URL, depth: Int, password: String) throws {
        let streams = try urls.map { try InStream(path: PLzmaSDK.Path($0.path)) }
        let input = streams.count == 1 ? streams[0] : try InStream(streams: streams)
        let decoder = try PLzmaSDK.Decoder(stream: input, fileType: .sevenZ)
        if !password.isEmpty { try decoder.setPassword(password) }
        guard (try? decoder.open()) == true else { throw Failure.password(depth) }
        let count = try decoder.count()
        guard count > 0, count <= 200000 else { throw Failure.invalid("7z 条目数量异常") }
        let outputs = try ItemOutStreamArray(capacity: count)
        let fm = FileManager.default
        var remaining = UInt64(try folder.resourceValues(forKeys: [.volumeAvailableCapacityKey]).volumeAvailableCapacity ?? Int.max)
        var encrypted = false
        var names = Set<String>()
        for index in 0..<count {
            let item = try decoder.item(at: index)
            let name = try item.path().description.replacingOccurrences(of: "\\", with: "/")
            let components = name.split(separator: "/")
            guard !name.hasPrefix("/"), !name.contains(":"), !components.isEmpty,
                  !components.contains(".."), !components.contains(".") else { throw Failure.invalid("7z 路径无效") }
            let relative = components.joined(separator: "/")
            let dst = folder.appendingPathComponent(relative)
            try fm.createDirectory(at: item.isDir ? dst : dst.deletingLastPathComponent(), withIntermediateDirectories: true)
            if item.isDir { continue }
            guard names.insert(relative.lowercased()).inserted else { throw Failure.invalid("7z 文件名重复") }
            guard item.size <= remaining else { throw Failure.invalid("第 \(depth) 层解压空间不足") }
            remaining -= item.size
            encrypted = encrypted || item.encrypted
            if encrypted && password.isEmpty { throw Failure.password(depth) }
            try outputs.add(item: item, stream: OutStream(path: PLzmaSDK.Path(dst.path)))
        }
        guard !names.isEmpty else { throw Failure.invalid("7z 中没有文件") }
        guard (try? decoder.extract(itemsToStreams: outputs)) == true else {
            if encrypted { throw Failure.password(depth) }
            throw Failure.invalid("第 \(depth) 层解压失败，请检查文件和磁盘空间")
        }
    }
    static func soleFile(_ folder: URL) throws -> URL? {
        var current = folder
        while true {
            let children = try FileManager.default.contentsOfDirectory(at: current, includingPropertiesForKeys: nil)
            guard children.count == 1 else { return nil }
            current = children[0]
            let info = try current.resourceValues(forKeys: [.isSymbolicLinkKey, .isDirectoryKey, .isRegularFileKey])
            guard info.isSymbolicLink != true else { throw Failure.invalid("不支持符号链接") }
            if info.isDirectory != true { return info.isRegularFile == true ? current : nil }
        }
    }
    // Return false for existing non-7z importers (including multipart RAR).
    static func run(_ selection: [URL], root: URL, passwords: [Int: String], progress: (String) -> Void) throws -> Bool {
        let split = selection.contains { part($0) != nil }
        if !split && selection.count != 1 { return false }
        let scoped = selection.filter { $0.startAccessingSecurityScopedResource() }
        defer { scoped.forEach { $0.stopAccessingSecurityScopedResource() } }
        var urls = selection.sorted { (part($0) ?? 0) < (part($1) ?? 0) }
        let first = urls[0]
        let base = split ? first.deletingPathExtension() : first
        if split {
            for (i, url) in urls.enumerated() {
                guard url.deletingPathExtension().lastPathComponent.lowercased() == base.lastPathComponent.lowercased(), part(url) == i+1 else {
                    throw Failure.invalid(String(format: "请选择同一组分卷，检查 .%03d 是否缺失或重复", i+1))
                }
            }
        }
        var bytes = try header(first)
        if !split && !bytes.starts(with: magic) { return false }
        let fm = FileManager.default
        let scratch = fm.temporaryDirectory.appendingPathComponent("VG7-\(UUID().uuidString)")
        try fm.createDirectory(at: scratch, withIntermediateDirectories: false)
        defer { try? fm.removeItem(at: scratch) }
        var previous: URL?
        for depth in 1...8 {
            let folder = scratch.appendingPathComponent("layer-\(depth)")
            try fm.createDirectory(at: folder, withIntermediateDirectories: false)
            progress("正在解压第 \(depth) 层 · \(urls[0].lastPathComponent)")
            let pwd = passwords.filter { $0.key <= depth }.max { $0.key < $1.key }?.value ?? ""
            if bytes.starts(with: magic) {
                try validate(urls, bytes)
                try unpack(urls, into: folder, depth: depth, password: pwd)
            } else {
                var error: NSString?
                let status = VGImportArchiveEx(urls[0].path, folder.path, pwd.isEmpty ? nil : pwd, &error)
                if status == .needPassword || status == .badPassword { throw Failure.password(depth) }
                guard status == .ok else { throw Failure.invalid((error as String?) ?? "内层解压失败") }
            }
            if let old = previous { try fm.removeItem(at: old) }
            if let file = try soleFile(folder) {
                bytes = try header(file)
                if bytes.starts(with: magic) || bytes.starts(with: [0x50,0x4b,3,4]) || bytes.starts(with: [0x52,0x61,0x72,0x21,0x1a,7]) {
                    previous = folder
                    urls = [file]
                    continue
                }
            }
            try fm.createDirectory(at: root, withIntermediateDirectories: true)
            let raw = base.deletingPathExtension().lastPathComponent
            let stem = raw.isEmpty || raw.hasPrefix(".") ? "未命名游戏" : raw
            var target = root.appendingPathComponent(stem)
            var i = 2
            while fm.fileExists(atPath: target.path) {
                target = root.appendingPathComponent("\(stem)_\(i)")
                i += 1
            }
            try fm.moveItem(at: folder, to: target)
            return true
        }
        throw Failure.invalid("超过 8 层压缩，已停止导入")
    }
}
