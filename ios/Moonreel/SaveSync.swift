// Moonreel iOS — 存档跨设备同步（端到端加密）：加密信封（.mrsync）+ 传输后端
// 本文件：口令派生密钥（PBKDF2-HMAC-SHA256）+ AES-256-GCM 加密信封 + 配置/钥匙串 + 引擎编排 + 镜像文件夹提供方 + 自检。
// R11-17 起 WebDAV 与 S3 兼容存储的真实网络实现位于 SaveSyncBackends.swift（URLSession + 系统 TLS，无第三方库、无 GPL）；
// R12-19 起局域网直连（VGLANProvider：Bonjour/UDP 发现 + TCP 分块 + 同步口令会话确认）也在 SaveSyncBackends.swift。
// 设计原则：上传前在本机加密，服务器 / 网盘 / 对端只看到密文；口令与云密钥只存钥匙串（可选），不上传、不写日志。
import Foundation
import CryptoKit
import Security

// MARK: - 错误

enum VGSyncError: LocalizedError {
    case message(String)

    var errorDescription: String? {
        switch self {
        case .message(let text): return text
        }
    }
}

// MARK: - 密码学派生与加解密

enum VGSyncCrypto {
    static let defaultIterations = 210_000
    static let minIterations = 1_000
    static let maxIterations = 2_000_000
    static let saltBytes = 16
    static let keyBytes = 32

    static func normalizePassword(_ raw: String) -> Data {
        let nfc = raw.precomposedStringWithCanonicalMapping
        return Data(nfc.utf8)
    }

    static func randomBytes(_ count: Int) -> Data {
        var bytes = [UInt8](repeating: 0, count: count)
        let status = SecRandomCopyBytes(kSecRandomDefault, count, &bytes)
        if status == errSecSuccess { return Data(bytes) }
        // 系统随机源不可用时退回更少见的兜底（仍走 CryptoKit 随机数）
        var generator = SystemRandomNumberGenerator()
        return Data((0..<count).map { _ in UInt8.random(in: 0...255, using: &generator) })
    }

    static func hex(_ data: Data) -> String {
        return data.map { String(format: "%02x", $0) }.joined()
    }

    static func sha256Hex(_ data: Data) -> String {
        let digest = SHA256.hash(data: data)
        let bytes: [UInt8] = digest.withUnsafeBytes { Array($0) }
        return hex(Data(bytes))
    }

    private static func hmacSHA256(_ message: Data, key: SymmetricKey) -> [UInt8] {
        let mac = HMAC<SHA256>.authenticationCode(for: message, using: key)
        return mac.withUnsafeBytes { Array($0) }
    }

    /// PBKDF2-HMAC-SHA256（RFC 8018 第 5.2 节），用 CryptoKit 的 HMAC<SHA256> 实现
    static func pbkdf2(password: Data, salt: Data, iterations: Int, keyLength: Int = keyBytes) -> Data {
        let rounds = max(1, iterations)
        let key = SymmetricKey(data: password)
        var output = Data()
        var block: UInt32 = 1
        while output.count < keyLength {
            var index = block.bigEndian
            var msg = Data(salt)
            withUnsafeBytes(of: &index) { msg.append(contentsOf: $0) }
            var u = hmacSHA256(msg, key: key)
            var t = u
            if rounds > 1 {
                for _ in 1..<rounds {
                    u = hmacSHA256(Data(u), key: key)
                    for i in 0..<t.count { t[i] ^= u[i] }
                }
            }
            output.append(contentsOf: t)
            block += 1
        }
        return Data(output.prefix(keyLength))
    }

    /// 固定顺序拼接附加认证数据（AAD）：格式、版本、KDF、迭代次数、盐、算法、游戏键、存档集名、明文摘要
    static func associatedData(format: String, version: Int, kdf: String, iterations: Int, saltBase64: String,
                               cipher: String, gameKey: String, setName: String, setDigest: String) -> Data {
        let parts: [String] = [format, String(version), kdf, String(iterations), saltBase64, cipher, gameKey, setName, setDigest]
        return Data(parts.joined(separator: "\n").utf8)
    }

    static func open(combined: Data, password: String, salt: Data, iterations: Int, aad: Data) throws -> Data {
        guard !password.isEmpty else { throw VGSyncError.message("同步口令不能为空") }
        guard iterations >= minIterations && iterations <= maxIterations else {
            throw VGSyncError.message("信封的迭代次数超出允许范围（" + String(minIterations) + "~" + String(maxIterations) + "）")
        }
        let keyData = pbkdf2(password: normalizePassword(password), salt: salt, iterations: iterations)
        let key = SymmetricKey(data: keyData)
        do {
            let box = try AES.GCM.SealedBox(combined: combined)
            return try AES.GCM.open(box, using: key, authenticating: aad)
        } catch {
            throw VGSyncError.message("解密失败：口令不对，或密文被改动/截断")
        }
    }
}

// MARK: - 加密信封（.mrsync 文件内容）

struct VGSyncEnvelope: Codable {
    static let formatName = "moonreel.save.sync"
    static let currentVersion = 1
    static let kdfName = "PBKDF2-HMAC-SHA256"
    static let cipherName = "AES-256-GCM"

    var format: String
    var version: Int
    var kdf: String
    var iterations: Int
    var salt: String          // Base64（16 字节）
    var cipher: String
    var payload: String       // Base64（nonce 12 字节 + 密文 + GCM 标签 16 字节）
    var createdAt: Double
    var setDigest: String     // 明文 zip 的 SHA-256 十六进制
    var gameKey: String
    var setName: String       // 仅作显示/检索提示，已纳入 AAD 认证

    func associatedData() -> Data {
        return VGSyncCrypto.associatedData(format: format, version: version, kdf: kdf, iterations: iterations,
                                           saltBase64: salt, cipher: cipher, gameKey: gameKey, setName: setName, setDigest: setDigest)
    }
}

// MARK: - 配置与钥匙串

enum VGSyncProviderKind: String, CaseIterable, Codable {
    case localFolder
    case webdav
    case s3
    case lan

    var title: String {
        switch self {
        case .localFolder: return "镜像文件夹（本机 · 可用）"
        case .webdav: return "WebDAV（可用）"
        case .s3: return "S3 兼容存储（可用）"
        case .lan: return "局域网直连（可用）"
        }
    }

    var detail: String {
        switch self {
        case .localFolder: return "把加密后的 .mrsync 写到 Moonreel 的 Documents/SyncMirror/；可交给「文件」或 iCloud 网盘同步到其他设备。只写出密文。"
        case .webdav: return "PROPFIND 列目录 / PUT 上传 / GET 下载 / DELETE 删除（必要时 MKCOL 建目录），Basic 认证走系统 TLS。服务器只看到 .mrsync 密文。仅支持 https 地址。"
        case .s3: return "AWS SigV4 签名的 ListObjectsV2 / PUT / GET / DELETE（路径风格，兼容 AWS S3、MinIO、R2、B2 等 S3 兼容服务）。仅支持 https 地址。"
        case .lan: return "同一 Wi-Fi 下直连另一台 Moonreel：Bonjour（_moonreel._sync._tcp）为主、UDP 47823 广播公告为回退发现对端；TCP 47822 分块收发 .mrsync 密文（256 KiB/块，单文件上限 64 MB）。两端输入同一同步口令做会话确认（口令不传输）；对端只拿到密文。"
        }
    }

    /// 真正的网络/文件传输是否已实现：镜像文件夹、WebDAV、S3、局域网直连均已实现（网络动作只在用户点按时发生）
    var isTransportReady: Bool { true }
}

struct VGSyncConfig: Codable, Equatable {
    var kind: VGSyncProviderKind = .localFolder
    var remotePath: String = "moonreel-saves"
    var endpoint: String = ""       // WebDAV / S3 / 局域网 地址
    var bucket: String = ""         // S3 桶名
    var region: String = "us-east-1"
    var accessKeyId: String = ""    // S3 Access Key ID 或 WebDAV 用户名（非机密；机密存钥匙串）
}

enum VGSyncConfigStore {
    static let key = "vgemu.save.sync.config.v1"

    static func load() -> VGSyncConfig {
        guard let data = UserDefaults.standard.data(forKey: key), let cfg = try? JSONDecoder().decode(VGSyncConfig.self, from: data) else {
            return VGSyncConfig()
        }
        return cfg
    }

    static func save(_ cfg: VGSyncConfig) {
        if let data = try? JSONEncoder().encode(cfg) {
            UserDefaults.standard.set(data, forKey: key)
            VGLog.write("save.sync.config kind=\(cfg.kind.rawValue) remotePath=\(cfg.remotePath)")
        }
    }
}

/// 同步机密只放钥匙串：远程密钥（sync.secret.<提供方>）与可选记住的同步口令（sync.passphrase）
/// R11-17：WebDAV 与 S3 的远程密钥分账户保存（sync.secret.webdav / sync.secret.s3），切换提供方不会串用；
/// 读取时若分账户不存在则回退到 R10 旧账户 sync.secret（升级兼容）。
enum VGSyncKeychain {
    static let service = "com.moonreel.app.savesync"
    static let secretAccount = "sync.secret"
    static let passphraseAccount = "sync.passphrase"

    /// 某传输方式用到的远程密钥账户；镜像文件夹与局域网不使用远程密钥
    static func secretAccount(for kind: VGSyncProviderKind) -> String? {
        switch kind {
        case .webdav: return "sync.secret.webdav"
        case .s3: return "sync.secret.s3"
        case .localFolder, .lan: return nil
        }
    }

    /// 某传输方式当前生效的远程密钥（分账户优先，旧账户兜底）
    static func secret(for kind: VGSyncProviderKind) -> String? {
        guard let account = secretAccount(for: kind) else { return nil }
        if let value = secret(account: account), !value.isEmpty { return value }
        if let legacy = secret(account: secretAccount), !legacy.isEmpty { return legacy }
        return nil
    }

    /// 写入某传输方式的远程密钥；空串表示删除分账户（不回退删除旧账户）
    @discardableResult
    static func setSecret(_ value: String, for kind: VGSyncProviderKind) -> Bool {
        guard let account = secretAccount(for: kind) else { return true }
        return setSecret(value, account: account)
    }

    static func hasStoredSecret(for kind: VGSyncProviderKind) -> Bool {
        return secret(for: kind) != nil
    }

    private static func baseQuery(account: String) -> [String: Any] {
        return [kSecClass as String: kSecClassGenericPassword,
                kSecAttrService as String: service,
                kSecAttrAccount as String: account]
    }

    @discardableResult
    static func setSecret(_ value: String, account: String) -> Bool {
        let query = baseQuery(account: account)
        SecItemDelete(query as CFDictionary)
        guard !value.isEmpty else { return true }
        var add = query
        add[kSecValueData as String] = Data(value.utf8)
        add[kSecAttrAccessible as String] = kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly
        let status = SecItemAdd(add as CFDictionary, nil)
        VGLog.write("save.sync.keychain account=\(account) stored=\(status == errSecSuccess ? 1 : 0)")
        return status == errSecSuccess
    }

    static func secret(account: String) -> String? {
        var query = baseQuery(account: account)
        query[kSecReturnData as String] = true
        query[kSecMatchLimit as String] = kSecMatchLimitOne
        var item: CFTypeRef?
        let status = SecItemCopyMatching(query as CFDictionary, &item)
        guard status == errSecSuccess, let data = item as? Data else { return nil }
        return String(data: data, encoding: .utf8)
    }

    static func deleteSecret(account: String) {
        SecItemDelete(baseQuery(account: account) as CFDictionary)
    }
}

// MARK: - 传输提供方协议与实现

struct VGSyncRemoteItem: Identifiable, Hashable, Codable {
    var name: String
    var byteCount: Int
    var modified: Double?

    var id: String { name }
}

/// 所有提供方只负责搬运密文 .mrsync；加密/解密在 VGSyncEngine 内完成
protocol VGSyncProvider {
    var kind: VGSyncProviderKind { get }
    func list(remotePath: String) throws -> [VGSyncRemoteItem]
    func upload(name: String, data: Data, remotePath: String) throws
    func download(name: String, remotePath: String) throws -> Data
    func delete(name: String, remotePath: String) throws
}

/// 本机镜像文件夹：唯一已实现传输；根目录固定为 Documents/SyncMirror/<remotePath>/
struct VGSyncLocalFolderProvider: VGSyncProvider {
    let root: URL

    var kind: VGSyncProviderKind { .localFolder }

    static var defaultMirrorRoot: URL {
        return VGToolbox.docs.appendingPathComponent("SyncMirror", isDirectory: true)
    }

    private func directory(remotePath: String, create: Bool) throws -> URL {
        let trimmed = remotePath.trimmingCharacters(in: .whitespacesAndNewlines)
        let rel = trimmed.isEmpty ? "moonreel-saves" : trimmed
        guard VGToolbox.isSafeRelativePath(rel), let dir = VGToolbox.confinedURL(root: root, relativePath: rel) else {
            throw VGSyncError.message("远程路径无效：只能是镜像目录内的相对路径（例如 moonreel-saves）")
        }
        if create {
            do {
                try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
            } catch {
                throw VGSyncError.message("无法创建镜像目录：" + error.localizedDescription)
            }
        }
        return dir
    }

    private func fileURL(name: String, remotePath: String, createDir: Bool) throws -> URL {
        guard VGToolbox.isSafeRelativePath(name), !name.contains("/") else {
            throw VGSyncError.message("远程文件名无效")
        }
        let dir = try directory(remotePath: remotePath, create: createDir)
        guard let url = VGToolbox.confinedURL(root: dir, relativePath: name) else {
            throw VGSyncError.message("远程文件名越界")
        }
        return url
    }

    func list(remotePath: String) throws -> [VGSyncRemoteItem] {
        let fm = FileManager.default
        let dir = try directory(remotePath: remotePath, create: false)
        guard fm.fileExists(atPath: dir.path) else { return [] }
        let keys: [URLResourceKey] = [.isRegularFileKey, .fileSizeKey, .contentModificationDateKey]
        let items = (try? fm.contentsOfDirectory(at: dir, includingPropertiesForKeys: keys, options: [.skipsHiddenFiles])) ?? []
        var out: [VGSyncRemoteItem] = []
        for item in items where item.pathExtension.lowercased() == VGSyncEngine.fileExtension {
            guard let vals = try? item.resourceValues(forKeys: Set(keys)), vals.isRegularFile == true else { continue }
            out.append(VGSyncRemoteItem(name: item.lastPathComponent, byteCount: vals.fileSize ?? 0,
                                        modified: vals.contentModificationDate?.timeIntervalSince1970))
        }
        out.sort { lhs, rhs in
            if (lhs.modified ?? 0) != (rhs.modified ?? 0) { return (lhs.modified ?? 0) > (rhs.modified ?? 0) }
            return lhs.name.localizedStandardCompare(rhs.name) == .orderedAscending
        }
        return out
    }

    func upload(name: String, data: Data, remotePath: String) throws {
        let url = try fileURL(name: name, remotePath: remotePath, createDir: true)
        do {
            try data.write(to: url, options: .atomic)
        } catch {
            throw VGSyncError.message("写入镜像文件失败：" + error.localizedDescription)
        }
    }

    func download(name: String, remotePath: String) throws -> Data {
        let url = try fileURL(name: name, remotePath: remotePath, createDir: false)
        guard let data = try? Data(contentsOf: url) else {
            throw VGSyncError.message("镜像目录里找不到 " + name)
        }
        return data
    }

    func delete(name: String, remotePath: String) throws {
        let url = try fileURL(name: name, remotePath: remotePath, createDir: false)
        guard FileManager.default.fileExists(atPath: url.path) else { return }
        do {
            try FileManager.default.removeItem(at: url)
        } catch {
            throw VGSyncError.message("删除镜像文件失败：" + error.localizedDescription)
        }
    }
}

// WebDAV、S3 兼容存储与局域网直连（R12-19）的真实实现都在 SaveSyncBackends.swift：
// VGSWebDAVProvider / VGS3Provider / VGLANProvider（+ VGSyncLANHost / VGSyncLANDiscovery / VGSyncLANCodec）。
// 局域网直连只在本机组播/广播权限可用时用 UDP 公告做回退发现；Bonjour 是主通道。所有网络动作都只在用户点按时发生。

// MARK: - 同步引擎（加密信封 + 传输编排）

enum VGSyncEngine {
    static let fileExtension = "mrsync"

    /// 构造提供方；WebDAV/S3 需要从钥匙串取远程密钥，缺少时抛出中文错误（不发起请求）。
    /// 局域网直连用同步口令（password）做会话确认——口令不传输。
    static func makeProvider(config: VGSyncConfig, password: String? = nil) throws -> VGSyncProvider {
        switch config.kind {
        case .localFolder: return VGSyncLocalFolderProvider(root: VGSyncLocalFolderProvider.defaultMirrorRoot)
        case .webdav: return try VGSWebDAVProvider(config: config)
        case .s3: return try VGS3Provider(config: config)
        case .lan: return try VGLANProvider(config: config, passphrase: password)
        }
    }

    /// 测试连接：不搬运存档，只做最轻量的认证/可达性探测
    static func probe(config: VGSyncConfig, password: String? = nil) throws -> String {
        switch config.kind {
        case .localFolder:
            let fm = FileManager.default
            let root = VGSyncLocalFolderProvider.defaultMirrorRoot
            do {
                try fm.createDirectory(at: root, withIntermediateDirectories: true)
            } catch {
                throw VGSyncError.message("无法创建镜像目录：" + error.localizedDescription)
            }
            return "镜像目录可用：" + root.path
        case .webdav:
            return try VGSWebDAVProvider(config: config).probe()
        case .s3:
            return try VGS3Provider(config: config).probe()
        case .lan:
            return try VGLANProvider(config: config, passphrase: password).probe()
        }
    }

    /// 远程对象名：<游戏键>__<存档集名>.mrsync（存档集名做安全化处理）
    static func remoteName(gameKey: String, setName: String) -> String {
        let safeKey = VGToolbox.sanitizeComponent(gameKey, maxLength: 64, fallback: "game")
        let safeSet = VGToolbox.sanitizeComponent(setName, maxLength: 48, fallback: "set")
        return safeKey + "__" + safeSet + "." + fileExtension
    }

    /// 明文 → 加密信封 JSON；gameKey / setName 写入信封并作为 AAD 认证
    static func encrypt(plain: Data, password: String, gameKey: String, setName: String, iterations: Int = VGSyncCrypto.defaultIterations) throws -> VGSyncEnvelope {
        let iters = min(VGSyncCrypto.maxIterations, max(VGSyncCrypto.minIterations, iterations))
        let digest = VGSyncCrypto.sha256Hex(plain)
        let salt = VGSyncCrypto.randomBytes(VGSyncCrypto.saltBytes)
        let saltB64 = salt.base64EncodedString()
        let aad = VGSyncCrypto.associatedData(format: VGSyncEnvelope.formatName, version: VGSyncEnvelope.currentVersion,
                                              kdf: VGSyncEnvelope.kdfName, iterations: iters, saltBase64: saltB64,
                                              cipher: VGSyncEnvelope.cipherName, gameKey: gameKey, setName: setName, setDigest: digest)
        let keyData = VGSyncCrypto.pbkdf2(password: VGSyncCrypto.normalizePassword(password), salt: salt, iterations: iters)
        let key = SymmetricKey(data: keyData)
        let combined: Data
        do {
            let nonce = AES.GCM.Nonce()
            let box = try AES.GCM.seal(plain, using: key, nonce: nonce, authenticating: aad)
            guard let joined = box.combined else { throw VGSyncError.message("加密结果缺少认证标签") }
            combined = joined
        } catch let err as VGSyncError {
            throw err
        } catch {
            throw VGSyncError.message("加密失败：" + error.localizedDescription)
        }
        return VGSyncEnvelope(format: VGSyncEnvelope.formatName, version: VGSyncEnvelope.currentVersion,
                              kdf: VGSyncEnvelope.kdfName, iterations: iters, salt: saltB64,
                              cipher: VGSyncEnvelope.cipherName, payload: combined.base64EncodedString(),
                              createdAt: Date().timeIntervalSince1970, setDigest: digest, gameKey: gameKey, setName: setName)
    }

    /// 解密信封并校验格式/版本/摘要；口令错误或密文被改会抛错
    static func decrypt(_ envelope: VGSyncEnvelope, password: String) throws -> Data {
        guard envelope.format == VGSyncEnvelope.formatName else {
            throw VGSyncError.message("不是 Moonreel 同步信封（format 不匹配）")
        }
        guard envelope.version == VGSyncEnvelope.currentVersion else {
            throw VGSyncError.message("同步信封版本不受支持：" + String(envelope.version))
        }
        guard envelope.kdf == VGSyncEnvelope.kdfName, envelope.cipher == VGSyncEnvelope.cipherName else {
            throw VGSyncError.message("同步信封使用了不支持的算法")
        }
        guard let salt = Data(base64Encoded: envelope.salt), salt.count >= 8,
              let combined = Data(base64Encoded: envelope.payload), combined.count >= 28 else {
            throw VGSyncError.message("同步信封内容损坏")
        }
        let plain = try VGSyncCrypto.open(combined: combined, password: password, salt: salt,
                                          iterations: envelope.iterations, aad: envelope.associatedData())
        guard VGSyncCrypto.sha256Hex(plain) == envelope.setDigest else {
            throw VGSyncError.message("明文摘要与信封不一致，已拒绝导入")
        }
        return plain
    }

    static func encodeEnvelope(_ envelope: VGSyncEnvelope) throws -> Data {
        let enc = JSONEncoder()
        enc.outputFormatting = [.sortedKeys]
        return try enc.encode(envelope)
    }

    static func decodeEnvelope(_ data: Data) throws -> VGSyncEnvelope {
        guard let envelope = try? JSONDecoder().decode(VGSyncEnvelope.self, from: data) else {
            throw VGSyncError.message("无法解析同步信封（不是 .mrsync 文件？）")
        }
        return envelope
    }

    /// 把备份存档集打成存储模式 zip（包含 manifest.json 与 files/…，与 exportZip 的包结构一致，但不写 Exports 目录）
    static func zipData(of set: VGSaveSet) throws -> Data {
        let fm = FileManager.default
        let setDir = set.url.standardizedFileURL
        let keys: [URLResourceKey] = [.isRegularFileKey, .isDirectoryKey, .contentModificationDateKey]
        guard let en = fm.enumerator(at: setDir, includingPropertiesForKeys: keys, options: [.skipsHiddenFiles, .skipsPackageDescendants]) else {
            throw VGSyncError.message("无法读取存档集目录")
        }
        var entries: [VGZipEntry] = []
        for case let item as URL in en {
            let vals = try? item.resourceValues(forKeys: Set(keys))
            let rel = VGSaveScanner.relativePath(item, under: setDir)
            if vals?.isDirectory == true {
                if !rel.isEmpty { entries.append(VGZipEntry(path: rel, isDirectory: true, data: Data(), modified: vals?.contentModificationDate)) }
            } else if vals?.isRegularFile == true {
                if entries.count > VGZipWriter.maxEntries - 2 { throw VGSyncError.message("存档集文件过多，无法打包") }
                guard let data = try? Data(contentsOf: item) else { throw VGSyncError.message("无法读取文件：" + rel) }
                entries.append(VGZipEntry(path: rel, isDirectory: false, data: data, modified: vals?.contentModificationDate))
            }
        }
        entries.sort { $0.path.localizedStandardCompare($1.path) == .orderedAscending }
        let temp = fm.temporaryDirectory.appendingPathComponent("mrsync-" + UUID().uuidString + ".zip")
        defer { try? fm.removeItem(at: temp) }
        do {
            _ = try VGZipWriter.write(entries: entries, to: temp)
            return try Data(contentsOf: temp)
        } catch {
            throw VGSyncError.message("打包备份失败：" + error.localizedDescription)
        }
    }

    /// 加密并上传一套备份（镜像文件夹 / WebDAV / S3 / 局域网直连可用）
    @discardableResult
    static func upload(set: VGSaveSet, gameKey: String, config: VGSyncConfig, password: String) throws -> VGSyncRemoteItem {
        let plain = try zipData(of: set)
        let envelope = try encrypt(plain: plain, password: password, gameKey: gameKey, setName: set.name)
        let data = try encodeEnvelope(envelope)
        let name = remoteName(gameKey: gameKey, setName: set.name)
        let provider = try makeProvider(config: config, password: password)
        try provider.upload(name: name, data: data, remotePath: config.remotePath)
        VGLog.write("save.sync.upload kind=\(config.kind.rawValue) game=\(gameKey) set=\(set.name) bytes=\(data.count) plain=\(plain.count)")
        return VGSyncRemoteItem(name: name, byteCount: data.count, modified: Date().timeIntervalSince1970)
    }

    /// 远程列表；局域网直连需要同步口令（password）做会话确认，其余提供方忽略该参数
    static func listRemote(config: VGSyncConfig, password: String? = nil) throws -> [VGSyncRemoteItem] {
        return try makeProvider(config: config, password: password).list(remotePath: config.remotePath)
    }

    /// 下载密文 → 本机解密 → 校验 → 以新备份存档集导入（不直接写游戏目录，与导入 zip 一样需要再点「恢复到游戏」）
    static func downloadAndImport(name: String, game: VGToolGame, config: VGSyncConfig, password: String) throws -> VGSaveImportOutcome {
        let provider = try makeProvider(config: config, password: password)
        let data = try provider.download(name: name, remotePath: config.remotePath)
        let plain: Data
        do {
            let envelope = try decodeEnvelope(data)
            plain = try decrypt(envelope, password: password)
        } catch {
            // R12-23：口令不对 / 信封损坏时也落一条导入失败记录（R12-18 清单 H4-3 预期 `save.sync.import … ok=0`）；
            // 不写文件名以外的内容，不经过明文，错误原文由调用方显示（「解密失败：口令不对，或密文被改动/截断」）。
            VGLog.write("save.sync.import kind=\(config.kind.rawValue) name=\(name) ok=0 files=0")
            throw error
        }
        let temp = FileManager.default.temporaryDirectory.appendingPathComponent("mrsync-" + UUID().uuidString + ".zip")
        defer { try? FileManager.default.removeItem(at: temp) }
        do {
            try plain.write(to: temp, options: .atomic)
        } catch {
            throw VGSyncError.message("写入临时文件失败：" + error.localizedDescription)
        }
        let outcome = VGSaveManager.importZip(from: temp, game: game)
        VGLog.write("save.sync.import kind=\(config.kind.rawValue) name=\(name) ok=\(outcome.setName == nil ? 0 : 1) files=\(outcome.fileCount)")
        if let err = outcome.error { throw VGSyncError.message("下载成功但导入失败：" + err) }
        return outcome
    }
}

// MARK: - 加密自检（纯本地；含 RFC 测试向量与跨语言固定信封）

struct VGSyncSelfTestItem {
    let name: String
    let ok: Bool
    let detail: String
}

enum VGSyncSelfTest {
    /// 由独立 Python 参考实现（hashlib.pbkdf2_hmac + cryptography AESGCM）生成的交叉验证信封：
    /// 口令 moonreel-selftest，明文 "Moonreel save fixture v1"，迭代 1000。
    static let fixtureEnvelopeBase64 = "eyJjaXBoZXIiOiJBRVMtMjU2LUdDTSIsImNyZWF0ZWRBdCI6MTc2NjQwMDAwMC4wLCJmb3JtYXQiOiJtb29ucmVlbC5zYXZlLnN5bmMiLCJnYW1lS2V5Ijoic2VsZnRlc3QtZ2FtZSIsIml0ZXJhdGlvbnMiOjEwMDAsImtkZiI6IlBCS0RGMi1ITUFDLVNIQTI1NiIsInBheWxvYWQiOiJaR1ZtWjJocGFtdHNiVzV2MXNWYXE3UVludTBoUWYzaEowSENNT20ycUF3WE1EWVlpZ2EzcmJOVkFKVDRrb2lRaVFXVDd3PT0iLCJzYWx0IjoiQUFFQ0F3UUZCZ2NJQ1FvTERBME9Edz09Iiwic2V0RGlnZXN0IjoiMjJkMzFlZWI5ODZiZmQ1OTYwOGZiYjExYTVhNmZhMDFjNmI5YjU1MzMyODAyODhlMTgyYjViN2QzZDk0ZDlkOSIsInNldE5hbWUiOiLlm7rlrprlpIfku70iLCJ2ZXJzaW9uIjoxfQ=="
    static let fixturePassword = "moonreel-selftest"
    static let fixturePlaintext = "Moonreel save fixture v1"

    static func run() -> [VGSyncSelfTestItem] {
        var out: [VGSyncSelfTestItem] = []
        let pw = Data("password".utf8)
        let salt = Data("salt".utf8)

        let v1 = VGSyncCrypto.hex(VGSyncCrypto.pbkdf2(password: pw, salt: salt, iterations: 1, keyLength: 32))
        out.append(VGSyncSelfTestItem(name: "PBKDF2-HMAC-SHA256 c=1",
                                      ok: v1 == "120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b",
                                      detail: String(v1.prefix(16))))
        let v2 = VGSyncCrypto.hex(VGSyncCrypto.pbkdf2(password: pw, salt: salt, iterations: 2, keyLength: 32))
        out.append(VGSyncSelfTestItem(name: "PBKDF2-HMAC-SHA256 c=2",
                                      ok: v2 == "ae4d0c95af6b46d32d0adff928f06dd02a303f8ef3c251dfd6e2d85a95474c43",
                                      detail: String(v2.prefix(16))))
        let v4096 = VGSyncCrypto.hex(VGSyncCrypto.pbkdf2(password: pw, salt: salt, iterations: 4096, keyLength: 32))
        out.append(VGSyncSelfTestItem(name: "PBKDF2-HMAC-SHA256 c=4096",
                                      ok: v4096 == "c5e478d59288c841aa530db6845c4c8d962893a001ce4e11a4963873aa98134a",
                                      detail: String(v4096.prefix(16))))

        // 跨语言固定信封：Python 生成，Swift 解密
        var fixtureOK = false
        var fixtureDetail = "no-fixture"
        if let raw = Data(base64Encoded: fixtureEnvelopeBase64), let env = try? VGSyncEngine.decodeEnvelope(raw) {
            if let plain = try? VGSyncEngine.decrypt(env, password: fixturePassword),
               let text = String(data: plain, encoding: .utf8) {
                fixtureOK = text == fixturePlaintext
                fixtureDetail = text
            } else {
                fixtureDetail = "decrypt-failed"
            }
        }
        out.append(VGSyncSelfTestItem(name: "跨实现固定信封（Python→Swift）", ok: fixtureOK, detail: fixtureDetail))

        // 本机往返 + 错口令 + 篡改
        let payload = Data((0..<4096).map { UInt8(($0 * 37 + 11) & 0xFF) })
        do {
            let env = try VGSyncEngine.encrypt(plain: payload, password: "正确口令-κ", gameKey: "selftest", setName: "固定备份", iterations: 1000)
            let back = try VGSyncEngine.decrypt(env, password: "正确口令-κ")
            out.append(VGSyncSelfTestItem(name: "AES-256-GCM 往返（含 AAD）", ok: back == payload, detail: "bytes=" + String(back.count)))

            var wrongRejected = false
            do { _ = try VGSyncEngine.decrypt(env, password: "错误口令") } catch { wrongRejected = true }
            out.append(VGSyncSelfTestItem(name: "错口令必须拒绝", ok: wrongRejected, detail: wrongRejected ? "rejected" : "accepted"))

            var tamperRejected = false
            if let pdata = Data(base64Encoded: env.payload), pdata.count > 20 {
                var mutated = pdata
                mutated[pdata.count / 2] = mutated[pdata.count / 2] ^ 0x01
                var tampered = env
                tampered.payload = mutated.base64EncodedString()
                do { _ = try VGSyncEngine.decrypt(tampered, password: "正确口令-κ") } catch { tamperRejected = true }
            }
            out.append(VGSyncSelfTestItem(name: "篡改密文必须拒绝", ok: tamperRejected, detail: tamperRejected ? "rejected" : "accepted"))

            var aadRejected = false
            var renamed = env
            renamed.setName = "改名后的存档集"
            do { _ = try VGSyncEngine.decrypt(renamed, password: "正确口令-κ") } catch { aadRejected = true }
            out.append(VGSyncSelfTestItem(name: "篡改信封头（AAD）必须拒绝", ok: aadRejected, detail: aadRejected ? "rejected" : "accepted"))
        } catch {
            out.append(VGSyncSelfTestItem(name: "AES-256-GCM 往返（含 AAD）", ok: false, detail: error.localizedDescription))
        }
        // R12-19：局域网直连的纯本机用例（帧/分块/会话确认/发现公告/对端地址），不打开任何套接字
        out.append(contentsOf: runLAN())
        return out
    }

    /// R12-19 新增：局域网直连（moonreel.lan.1）纯逻辑自检。固定向量由 Python 镜像 G:/VGEmuTmp/r12/R12-19/lan_ref.py 生成。
    static func runLAN() -> [VGSyncSelfTestItem] {
        var out: [VGSyncSelfTestItem] = []

        // 1) 帧编解码往返 + 跨语言固定帧
        do {
            let ping = try VGSyncLANCodec.encodeFrame(header: VGSyncLANHeader(t: "ping"))
            let data = try VGSyncLANCodec.encodeFrame(header: VGSyncLANHeader(t: "data", i: 0), payload: Data("hi".utf8))
            let headerLen = VGSyncLANCodec.readBE32(data.prefix(4))
            let headerBytes = Data(data.dropFirst(4).prefix(headerLen))
            let payloadLen = VGSyncLANCodec.readBE32(data.dropFirst(4 + headerLen).prefix(4))
            let payload = Data(data.dropFirst(4 + headerLen + 4).prefix(payloadLen))
            let decoded = try VGSyncLANCodec.decodeHeader(headerBytes)
            let ok = VGSyncCrypto.hex(ping) == "0000000c7b2274223a2270696e67227d00000000"
                && VGSyncCrypto.hex(data) == "000000127b2269223a302c2274223a2264617461227d000000026869"
                && headerLen == 18 && payloadLen == 2 && decoded.t == "data" && decoded.i == 0 && payload == Data("hi".utf8)
            out.append(VGSyncSelfTestItem(name: "LAN 帧编解码往返（跨实现固定帧）", ok: ok, detail: "hdr=" + String(decoded.t) + " payload=" + String(payload.count)))
        } catch {
            out.append(VGSyncSelfTestItem(name: "LAN 帧编解码往返（跨实现固定帧）", ok: false, detail: "error"))
        }

        // 2) 分块与重组：700000 B → 3 块 [262144, 262144, 175712]；恰好 256 KiB 为 1 块；空载荷 0 块
        do {
            let payload = Data((0..<700_000).map { UInt8(($0 * 131 + 7) & 0xFF) })
            let parts = VGSyncLANCodec.chunk(payload)
            let sizes = parts.map { $0.count }
            let digest = VGSyncCrypto.sha256Hex(payload)
            let back = try VGSyncLANCodec.reassemble(parts, expectedChunks: parts.count, expectedBytes: payload.count, expectedSHA256: digest)
            let exact = VGSyncLANCodec.chunk(Data(payload.prefix(VGSyncLANProtocol.chunkSize)))
            let emptyOK = VGSyncLANCodec.chunk(Data()).isEmpty && VGSyncLANCodec.chunkCount(totalBytes: 0) == 0
            let ok = sizes == [262144, 262144, 175712] && back == payload && exact.count == 1 && exact[0].count == VGSyncLANProtocol.chunkSize && emptyOK
            out.append(VGSyncSelfTestItem(name: "LAN 分块与重组（256 KiB 块 / SHA-256）", ok: ok, detail: "chunks=" + sizes.map { String($0) }.joined(separator: ",")))
        } catch {
            out.append(VGSyncSelfTestItem(name: "LAN 分块与重组（256 KiB 块 / SHA-256）", ok: false, detail: "error"))
        }

        // 3) 分块异常必须拒绝：缺块/多块/换序/末块尺寸不符/摘要不符/计数不符/超 64 MB
        do {
            let payload = Data((0..<700_000).map { UInt8(($0 * 37 + 3) & 0xFF) })
            let parts = VGSyncLANCodec.chunk(payload)
            let digest = VGSyncCrypto.sha256Hex(payload)
            let lastShort = Data(parts[2].dropLast())
            let attempts: [() throws -> Data] = [
                { try VGSyncLANCodec.reassemble(Array(parts.prefix(2)), expectedChunks: 3, expectedBytes: payload.count, expectedSHA256: digest) },
                { try VGSyncLANCodec.reassemble(parts + [Data([1])], expectedChunks: 3, expectedBytes: payload.count, expectedSHA256: digest) },
                { try VGSyncLANCodec.reassemble([parts[1], parts[0], parts[2]], expectedChunks: 3, expectedBytes: payload.count, expectedSHA256: digest) },
                { try VGSyncLANCodec.reassemble([parts[0], parts[1], lastShort], expectedChunks: 3, expectedBytes: payload.count, expectedSHA256: digest) },
                { try VGSyncLANCodec.reassemble(parts, expectedChunks: 3, expectedBytes: payload.count, expectedSHA256: String(repeating: "0", count: 64)) },
                { try VGSyncLANCodec.reassemble(parts, expectedChunks: 4, expectedBytes: payload.count, expectedSHA256: digest) },
                { try VGSyncLANCodec.reassemble(parts, expectedChunks: 3, expectedBytes: VGSyncLANProtocol.maxObjectBytes + 1, expectedSHA256: digest) }
            ]
            var rejected = 0
            for attempt in attempts {
                do { _ = try attempt() } catch { rejected += 1 }
            }
            out.append(VGSyncSelfTestItem(name: "LAN 分块异常必须拒绝（缺块/多块/换序/尺寸/摘要/计数/超限）", ok: rejected == attempts.count, detail: "rejected=" + String(rejected) + "/" + String(attempts.count)))
        }

        // 4) 会话确认跨实现固定向量（PBKDF2-HMAC-SHA256 + HMAC-SHA256，client/host 域分离）
        do {
            let serverNonce = "00112233445566778899aabbccddeeff"
            let clientNonce = "ffeeddccbbaa99887766554433221100"
            let clientProof = VGSyncLANHandshake.clientProof(passphrase: "moonreel-lan-selftest", serverNonce: serverNonce, clientNonce: clientNonce, iterations: 1000)
            let hostProof = VGSyncLANHandshake.hostProof(passphrase: "moonreel-lan-selftest", serverNonce: serverNonce, clientNonce: clientNonce, iterations: 1000)
            let ok = clientProof == "82d288a82a2041eeaef14c494bd8d51e782a9053a21139cba4136e1534b52162"
                && hostProof == "9d86bf3f63eda4808c3cae46299e0bf2db1c36c2805ece9a855098813b3c9d27"
            out.append(VGSyncSelfTestItem(name: "LAN 会话确认（跨实现固定向量）", ok: ok, detail: String(clientProof.prefix(16)) + "…"))
        }

        // 5) 错口令 / 换挑战 / 域分离：证明必须不同；常数时间比较自反；格式校验
        do {
            let serverNonce = "00112233445566778899aabbccddeeff"
            let clientNonce = "ffeeddccbbaa99887766554433221100"
            let good = VGSyncLANHandshake.clientProof(passphrase: "moonreel-lan-selftest", serverNonce: serverNonce, clientNonce: clientNonce, iterations: 1000)
            let wrongPw = VGSyncLANHandshake.clientProof(passphrase: "moonreel-lan-selftesX", serverNonce: serverNonce, clientNonce: clientNonce, iterations: 1000)
            let otherNonce = VGSyncLANHandshake.clientProof(passphrase: "moonreel-lan-selftest", serverNonce: "ffeeddccbbaa99887766554433221100", clientNonce: clientNonce, iterations: 1000)
            let hostSide = VGSyncLANHandshake.hostProof(passphrase: "moonreel-lan-selftest", serverNonce: serverNonce, clientNonce: clientNonce, iterations: 1000)
            let ok = good != wrongPw && good != otherNonce && good != hostSide && good.count == 64
                && VGSyncLANHandshake.constantTimeEquals(good, good) && !VGSyncLANHandshake.constantTimeEquals(good, wrongPw)
                && !VGSyncLANHandshake.constantTimeEquals(good, String(good.dropLast()))
                && VGSyncLANHandshake.isNonce(clientNonce) && VGSyncLANHandshake.isDigest(good)
                && !VGSyncLANHandshake.isNonce("xyz") && !VGSyncLANHandshake.isDigest(good.uppercased())
            out.append(VGSyncSelfTestItem(name: "LAN 会话确认：错口令/换挑战/域分离必须不同", ok: ok, detail: ok ? "wrong-pw & replay differ" : "unexpected"))
        }

        // 6) 发现公告编解码 + 负例（错 magic/截断/端口越界/设备名过长/含控制字符/协议版本不符）
        do {
            let announce = VGSyncLANAnnounce(app: "moonreel", v: 1, proto: VGSyncLANProtocol.name, name: "月轨 iPhone", port: Int(VGSyncLANProtocol.defaultPort), fp: "1a2b3c4d")
            let encoded = try VGSyncLANBeacon.encode(announce)
            let expectedHex = "4d4f4f4e5245454c5f4c414e5f414e4e4f554e43455f56310a7b22617070223a226d6f6f6e7265656c222c226670223a223161326233633464222c226e616d65223a22e69c88e8bda8206950686f6e65222c22706f7274223a34373832322c2270726f746f223a226d6f6f6e7265656c2e6c616e2e31222c2276223a317d"
            let decoded = VGSyncLANBeacon.decode(encoded)
            var badMagic = encoded
            badMagic[0] = 0x58
            var badPort = announce
            badPort.port = 70000
            var badName = announce
            badName.name = String(repeating: "x", count: 49)
            var badCtl = announce
            badCtl.name = "a\nb"
            var badProto = announce
            badProto.proto = "moonreel.lan.2"
            var rejected = 0
            for candidate in [badPort, badName, badCtl, badProto] {
                do { _ = try VGSyncLANBeacon.encode(candidate) } catch { rejected += 1 }
            }
            let ok = decoded == announce && VGSyncCrypto.hex(encoded) == expectedHex && encoded.count <= VGSyncLANProtocol.maxAnnounceBytes
                && VGSyncLANBeacon.decode(badMagic) == nil && VGSyncLANBeacon.decode(encoded.dropLast(3)) == nil
                && VGSyncLANBeacon.decode(Data()) == nil && VGSyncLANBeacon.decode(encoded + Data(repeating: 0x20, count: 600)) == nil
                && rejected == 4
            out.append(VGSyncSelfTestItem(name: "LAN 发现公告编解码（magic/字段/负例）", ok: ok, detail: "bytes=" + String(encoded.count)))
        } catch {
            out.append(VGSyncSelfTestItem(name: "LAN 发现公告编解码（magic/字段/负例）", ok: false, detail: "error"))
        }

        // 7) 对端地址解析：主机:端口 / [IPv6]:端口 / bonjour:名称；拒绝缺端口、越界、非法字符
        do {
            var ok = VGSyncLANProtocol.parseEndpointSpec("192.168.1.20:47822") == VGSyncLANTargetSpec.hostPort("192.168.1.20", 47822)
                && VGSyncLANProtocol.parseEndpointSpec("[fe80::1]:47822") == VGSyncLANTargetSpec.hostPort("fe80::1", 47822)
                && VGSyncLANProtocol.parseEndpointSpec("bonjour:月轨 iPhone") == VGSyncLANTargetSpec.bonjour("月轨 iPhone")
            for bad in ["", "hostonly", "host:0", "host:70000", "host:abc", "http://x:1", "a b:1", "1.2.3.4:5:6", "[::1]", "bonjour:"] {
                if VGSyncLANProtocol.parseEndpointSpec(bad) != nil { ok = false }
            }
            out.append(VGSyncSelfTestItem(name: "LAN 对端地址解析（主机:端口 / [IPv6]:端口 / bonjour:名）", ok: ok, detail: ok ? "parse ok" : "parse"))
        }

        return out
    }
}
