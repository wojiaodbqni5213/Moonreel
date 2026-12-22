// Moonreel iOS — 极简 ZIP 读写（仅存储模式 method 0；用于存档集导出/导入与问题报告打包）
// 纯 Foundation：不引入第三方库、不做压缩（存档集与文本报告体积小）；文件名使用 UTF-8（通用标志位 bit 11）。
import Foundation

struct VGZipEntry {
    let path: String
    let isDirectory: Bool
    let data: Data
    let modified: Date?
}

enum VGZipError: LocalizedError {
    case tooManyEntries(Int)
    case tooLarge(Int)
    case fileTooLarge(String)
    case createFailed(String)
    case writeFailed(String)
    case notZip
    case invalidArchive(String)
    case unsupportedMethod(String, Int)
    case badEntryName(String)
    case crcMismatch(String)

    var errorDescription: String? {
        switch self {
        case .tooManyEntries(let n):
            return "压缩包条目过多（" + String(n) + " 个，上限 " + String(VGZipWriter.maxEntries) + "）"
        case .tooLarge(let n):
            return "内容过大（约 " + VGToolbox.bytesText(n) + "），已超过 ZIP 打包上限"
        case .fileTooLarge(let name):
            return "单个文件过大：" + name
        case .createFailed(let name):
            return "无法创建压缩包文件：" + name
        case .writeFailed(let reason):
            return "写入压缩包失败：" + reason
        case .notZip:
            return "不是有效的 ZIP 文件"
        case .invalidArchive(let reason):
            return "ZIP 结构损坏：" + reason
        case .unsupportedMethod(let name, let method):
            return "不支持的压缩方式（条目 " + name + "，方法 " + String(method) + "）；仅支持 Moonreel 导出的存储模式 ZIP"
        case .badEntryName(let name):
            return "压缩包内条目名称无效：" + name
        case .crcMismatch(let name):
            return "压缩包校验失败（CRC 不匹配）：" + name
        }
    }
}

/// IEEE 802.3 CRC-32（ZIP 使用的多项式 0xEDB88320）
enum VGCRC32 {
    private static let table: [UInt32] = {
        var t = [UInt32](repeating: 0, count: 256)
        for i in 0..<256 {
            var c = UInt32(i)
            for _ in 0..<8 {
                if (c & 1) != 0 {
                    c = 0xEDB88320 ^ (c >> 1)
                } else {
                    c = c >> 1
                }
            }
            t[i] = c
        }
        return t
    }()

    static func checksum(_ data: Data) -> UInt32 {
        var c: UInt32 = 0xFFFFFFFF
        let t = table
        data.withUnsafeBytes { (raw: UnsafeRawBufferPointer) in
            for b in raw {
                c = t[Int((c ^ UInt32(b)) & 0xFF)] ^ (c >> 8)
            }
        }
        return c ^ 0xFFFFFFFF
    }
}

/// 把 Date 转成 ZIP 的 DOS 时间/日期（本地时区；1980 年起）
private func vgDosDateTime(_ date: Date) -> (time: UInt16, date: UInt16) {
    let comps = Calendar(identifier: .gregorian).dateComponents([.year, .month, .day, .hour, .minute, .second], from: date)
    let year = min(max(comps.year ?? 1980, 1980), 2107)
    let month = min(max(comps.month ?? 1, 1), 12)
    let day = min(max(comps.day ?? 1, 1), 31)
    let hour = min(max(comps.hour ?? 0, 0), 23)
    let minute = min(max(comps.minute ?? 0, 0), 59)
    let second = min(max(comps.second ?? 0, 0), 59)
    let d = UInt16(((year - 1980) << 9) | (month << 5) | day)
    let t = UInt16((hour << 11) | (minute << 5) | (second / 2))
    return (t, d)
}

private extension Data {
    mutating func vgAppendU16(_ v: UInt16) {
        append(UInt8(v & 0xFF))
        append(UInt8((v >> 8) & 0xFF))
    }

    mutating func vgAppendU32(_ v: UInt32) {
        append(UInt8(v & 0xFF))
        append(UInt8((v >> 8) & 0xFF))
        append(UInt8((v >> 16) & 0xFF))
        append(UInt8((v >> 24) & 0xFF))
    }
}

/// 存储模式 ZIP 写入器（顺序写本地文件头 + 数据，最后写中央目录与 EOCD）
enum VGZipWriter {
    static let maxEntries = 4096
    static let maxTotalBytes = 1_000_000_000

    /// 写入 zip 并返回文件字节数；失败时删除半成品并抛出 VGZipError
    @discardableResult
    static func write(entries: [VGZipEntry], to url: URL) throws -> Int {
        if entries.count > maxEntries { throw VGZipError.tooManyEntries(entries.count) }
        let fm = FileManager.default
        do {
            try fm.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
        } catch {
            throw VGZipError.createFailed(url.lastPathComponent)
        }
        if fm.fileExists(atPath: url.path) { try? fm.removeItem(at: url) }
        guard fm.createFile(atPath: url.path, contents: nil) else { throw VGZipError.createFailed(url.lastPathComponent) }
        let handle: FileHandle
        do {
            handle = try FileHandle(forWritingTo: url)
        } catch {
            throw VGZipError.createFailed(url.lastPathComponent)
        }
        var closed = false
        var offset: UInt64 = 0
        var total: UInt64 = 0
        var central = Data()
        var count: UInt16 = 0
        do {
            for entry in entries {
                let name = entry.isDirectory ? (entry.path.hasSuffix("/") ? entry.path : entry.path + "/") : entry.path
                guard let nameData = name.data(using: .utf8), !nameData.isEmpty, nameData.count <= 60000 else {
                    throw VGZipError.badEntryName(entry.path)
                }
                let payload = entry.isDirectory ? Data() : entry.data
                let crc = VGCRC32.checksum(payload)
                let size = payload.count
                total += UInt64(size)
                if total > UInt64(maxTotalBytes) { throw VGZipError.tooLarge(Int(total)) }
                if offset + UInt64(size) + 1024 > 4_000_000_000 { throw VGZipError.tooLarge(Int(total)) }
                let dt = vgDosDateTime(entry.modified ?? Date())
                let flags: UInt16 = 0x0800
                var local = Data()
                local.vgAppendU32(0x04034b50)
                local.vgAppendU16(20)
                local.vgAppendU16(flags)
                local.vgAppendU16(0)
                local.vgAppendU16(dt.time)
                local.vgAppendU16(dt.date)
                local.vgAppendU32(crc)
                local.vgAppendU32(UInt32(size))
                local.vgAppendU32(UInt32(size))
                local.vgAppendU16(UInt16(nameData.count))
                local.vgAppendU16(0)
                local.append(nameData)
                let localOffset = UInt32(offset)
                try handle.write(contentsOf: local)
                if !payload.isEmpty { try handle.write(contentsOf: payload) }
                offset += UInt64(local.count) + UInt64(payload.count)

                var cd = Data()
                cd.vgAppendU32(0x02014b50)
                cd.vgAppendU16(20)
                cd.vgAppendU16(20)
                cd.vgAppendU16(flags)
                cd.vgAppendU16(0)
                cd.vgAppendU16(dt.time)
                cd.vgAppendU16(dt.date)
                cd.vgAppendU32(crc)
                cd.vgAppendU32(UInt32(size))
                cd.vgAppendU32(UInt32(size))
                cd.vgAppendU16(UInt16(nameData.count))
                cd.vgAppendU16(0)
                cd.vgAppendU16(0)
                cd.vgAppendU16(0)
                cd.vgAppendU16(0)
                cd.vgAppendU32(entry.isDirectory ? 0x10 : 0)
                cd.vgAppendU32(localOffset)
                cd.append(nameData)
                central.append(cd)
                count += 1
            }
            let cdOffset = UInt32(offset)
            try handle.write(contentsOf: central)
            offset += UInt64(central.count)
            var eocd = Data()
            eocd.vgAppendU32(0x06054b50)
            eocd.vgAppendU16(0)
            eocd.vgAppendU16(0)
            eocd.vgAppendU16(count)
            eocd.vgAppendU16(count)
            eocd.vgAppendU32(UInt32(central.count))
            eocd.vgAppendU32(cdOffset)
            eocd.vgAppendU16(0)
            try handle.write(contentsOf: eocd)
            offset += UInt64(eocd.count)
            try? handle.close()
            closed = true
        } catch let e as VGZipError {
            if !closed { try? handle.close() }
            try? fm.removeItem(at: url)
            throw e
        } catch {
            if !closed { try? handle.close() }
            try? fm.removeItem(at: url)
            throw VGZipError.writeFailed(error.localizedDescription)
        }
        return Int(offset)
    }
}

/// 存储模式 ZIP 读取器（仅 method 0；method 8 等其他方式会抛出明确的中文错误）
enum VGZipReader {
    static let maxEntries = 4096
    static let maxTotalBytes = 1_000_000_000
    static let maxArchiveBytes = 600_000_000

    static func read(url: URL) throws -> [VGZipEntry] {
        let attrs = try? FileManager.default.attributesOfItem(atPath: url.path)
        let size = (attrs?[.size] as? NSNumber)?.intValue ?? 0
        if size > maxArchiveBytes { throw VGZipError.tooLarge(size) }
        let data: Data
        do {
            data = try Data(contentsOf: url, options: .mappedIfSafe)
        } catch {
            throw VGZipError.invalidArchive("无法读取压缩包文件")
        }
        return try read(data: data)
    }

    static func read(data: Data) throws -> [VGZipEntry] {
        let n = data.count
        if n < 22 { throw VGZipError.notZip }
        if n > maxArchiveBytes { throw VGZipError.tooLarge(n) }
        let bytes = [UInt8](data)

        func u16(_ i: Int) -> UInt16 {
            return UInt16(bytes[i]) | (UInt16(bytes[i + 1]) << 8)
        }
        func u32(_ i: Int) -> UInt32 {
            return UInt32(bytes[i]) | (UInt32(bytes[i + 1]) << 8) | (UInt32(bytes[i + 2]) << 16) | (UInt32(bytes[i + 3]) << 24)
        }

        // 从尾部向前查找 EOCD 签名（最多回看 65535 字节注释）
        var eocd = -1
        let minPos = max(0, n - 22 - 65535)
        var p = n - 22
        while p >= minPos {
            if bytes[p] == 0x50 && bytes[p + 1] == 0x4B && bytes[p + 2] == 0x05 && bytes[p + 3] == 0x06 {
                eocd = p
                break
            }
            p -= 1
        }
        if eocd < 0 { throw VGZipError.notZip }
        let total = Int(u16(eocd + 10))
        let cdSize = Int(u32(eocd + 12))
        let cdOffset = Int(u32(eocd + 16))
        if total > maxEntries { throw VGZipError.tooManyEntries(total) }
        if cdOffset < 0 || cdOffset + cdSize > n || cdOffset + cdSize < cdOffset { throw VGZipError.invalidArchive("目录区越界") }

        var entries: [VGZipEntry] = []
        var pos = cdOffset
        var sum: UInt64 = 0
        for _ in 0..<total {
            if pos + 46 > cdOffset + cdSize { throw VGZipError.invalidArchive("目录项不完整") }
            if u32(pos) != 0x02014b50 { throw VGZipError.invalidArchive("目录项签名错误") }
            let method = Int(u16(pos + 10))
            let crc = u32(pos + 16)
            let compSize = Int(u32(pos + 20))
            let nameLen = Int(u16(pos + 28))
            let extraLen = Int(u16(pos + 30))
            let commentLen = Int(u16(pos + 32))
            let localOffset = Int(u32(pos + 42))
            if pos + 46 + nameLen + extraLen + commentLen > n { throw VGZipError.invalidArchive("目录项名称越界") }
            let nameData = Data(bytes[(pos + 46)..<(pos + 46 + nameLen)])
            let name = String(data: nameData, encoding: .utf8) ?? ""
            pos += 46 + nameLen + extraLen + commentLen
            if name.isEmpty { throw VGZipError.badEntryName("(空名称)") }
            if localOffset < 0 || localOffset + 30 > n || u32(localOffset) != 0x04034b50 {
                throw VGZipError.invalidArchive("本地文件头错误：" + name)
            }
            let lNameLen = Int(u16(localOffset + 26))
            let lExtraLen = Int(u16(localOffset + 28))
            let dataStart = localOffset + 30 + lNameLen + lExtraLen
            if dataStart < 0 || dataStart + compSize > n { throw VGZipError.invalidArchive("数据区越界：" + name) }
            let isDir = name.hasSuffix("/")
            if isDir {
                let stripped = String(name.dropLast())
                if !stripped.isEmpty { entries.append(VGZipEntry(path: stripped, isDirectory: true, data: Data(), modified: nil)) }
                continue
            }
            if method != 0 { throw VGZipError.unsupportedMethod(name, method) }
            let payload = Data(bytes[dataStart..<(dataStart + compSize)])
            if VGCRC32.checksum(payload) != crc { throw VGZipError.crcMismatch(name) }
            sum += UInt64(payload.count)
            if sum > UInt64(maxTotalBytes) { throw VGZipError.tooLarge(Int(sum)) }
            entries.append(VGZipEntry(path: name, isDirectory: false, data: payload, modified: nil))
        }
        return entries
    }
}
