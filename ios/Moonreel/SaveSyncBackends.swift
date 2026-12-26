// Moonreel iOS — R11-17 存档同步网络传输后端：WebDAV 与 S3 兼容存储（AWS SigV4）；R12-19 增局域网直连（LAN）
// 只搬运端到端加密后的 .mrsync 密文：服务器 / 网盘 / 对端只看到密文，口令与云端密钥不上传。
// 只用系统框架：Foundation（URLSession / XMLParser）+ CryptoKit + Network（Bonjour / NWConnection）+ Security。不引入任何第三方库，无 GPL/AGPL/LGPL 代码。
// 安全约束：WebDAV/S3 只允许 https 地址（ATS 默认拒绝明文 HTTP）、不跟随跨主机重定向；LAN 只传密文并在建连后用同步口令做会话确认（不传输口令）。
// 密钥只从钥匙串/同步口令输入读取，不写日志；错误文案不含密钥。
import Foundation
import CryptoKit
import Network

// MARK: - 输入校验（配置校验与请求构造共用）

enum VGSyncValidation {
    static let defaultRemotePath = "moonreel-saves"

    /// 远程路径规范化为安全的相对子目录；空串回落 moonreel-saves；不合法返回 nil
    static func normalizedRemotePath(_ raw: String) -> String? {
        var s = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        while s.hasPrefix("/") { s.removeFirst() }
        while s.hasSuffix("/") { s.removeLast() }
        if s.isEmpty { s = defaultRemotePath }
        if s.count > 200 { return nil }
        for bad in ["\\", "?", "#", "%"] where s.contains(bad) { return nil }
        guard VGToolbox.isSafeRelativePath(s) else { return nil }
        let parts = s.split(separator: "/")
        if parts.count > 8 { return nil }
        for part in parts where part.count > 64 { return nil }
        for scalar in s.unicodeScalars {
            if scalar.value < 0x20 || scalar.value == 0x7F { return nil }
        }
        return s
    }

    static func segments(for remotePath: String) throws -> [String] {
        guard let norm = normalizedRemotePath(remotePath) else {
            throw VGSyncError.message("远程路径无效：只能是子目录形式的相对路径（例如 moonreel-saves 或 saves/game），不能以 / 开头或包含 ..、?、#、%、\\。")
        }
        return norm.split(separator: "/").map(String.init)
    }

    /// 远程对象名必须是单段安全文件名（不含路径分隔符与控制字符）
    static func isValidObjectName(_ name: String) -> Bool {
        if name.isEmpty || name.count > 160 { return false }
        if name == "." || name == ".." { return false }
        for bad in ["/", "\\", "?", "#"] where name.contains(bad) { return false }
        for scalar in name.unicodeScalars {
            if scalar.value < 0x20 || scalar.value == 0x7F { return false }
        }
        return true
    }

    /// 端点地址问题描述；nil 表示合法的 https 基地址
    static func endpointProblem(_ raw: String) -> String? {
        let s = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        if s.isEmpty { return "尚未填写服务地址。" }
        if s.count > 512 { return "服务地址过长。" }
        guard let comps = URLComponents(string: s) else { return "服务地址不是合法的 URL。" }
        let scheme = (comps.scheme ?? "").lowercased()
        if scheme == "http" { return "只支持 https:// 地址：系统 ATS 默认拒绝明文 HTTP（避免口令与密钥被窃听）。" }
        if scheme != "https" { return "服务地址必须以 https:// 开头。" }
        guard let host = comps.host, !host.isEmpty else { return "服务地址缺少主机名。" }
        if comps.user != nil || comps.password != nil { return "请不要把用户名或密码写进地址里：用户名填在「用户名」栏，密码填在密钥栏（存钥匙串）。" }
        if comps.query != nil || comps.fragment != nil { return "服务地址不能带 ? 查询参数或 # 片段。" }
        return nil
    }

    /// 解析 https 基地址；不合法返回 nil（端点具体原因用 endpointProblem）
    static func httpsBaseURL(_ raw: String) -> URL? {
        if endpointProblem(raw) != nil { return nil }
        guard let comps = URLComponents(string: raw.trimmingCharacters(in: .whitespacesAndNewlines)) else { return nil }
        guard let url = comps.url else { return nil }
        return url
    }

    /// S3 桶名：3–63 字符，小写字母/数字/连字符/点，首尾为字母数字，不含连续的 ..
    static func isValidBucket(_ b: String) -> Bool {
        if b.count < 3 || b.count > 63 { return false }
        if b.contains("..") { return false }
        let allowed = Set("abcdefghijklmnopqrstuvwxyz0123456789.-")
        for ch in b where !allowed.contains(ch) { return false }
        guard let first = b.first, let last = b.last else { return false }
        let alnum = Set("abcdefghijklmnopqrstuvwxyz0123456789")
        return alnum.contains(first) && alnum.contains(last)
    }

    static func isValidRegion(_ r: String) -> Bool {
        if r.isEmpty || r.count > 32 { return false }
        let allowed = Set("abcdefghijklmnopqrstuvwxyz0123456789-")
        for ch in r where !allowed.contains(ch) { return false }
        guard let first = r.first, let last = r.last else { return false }
        return first != "-" && last != "-"
    }

    static func isValidAccessKey(_ s: String) -> Bool {
        if s.count < 3 || s.count > 128 { return false }
        for scalar in s.unicodeScalars {
            if scalar.value <= 0x20 || scalar.value == 0x7F { return false }
        }
        return true
    }

    static func isValidUser(_ s: String) -> Bool {
        if s.isEmpty || s.count > 128 { return false }
        if s.contains(":") { return false }
        for scalar in s.unicodeScalars {
            if scalar.value < 0x20 || scalar.value == 0x7F { return false }
        }
        return true
    }

    /// UI「保存同步设置」用：返回所有配置问题（中文）；空数组表示通过。hasSecret 由调用方查钥匙串/输入框后传入。
    static func configErrors(_ cfg: VGSyncConfig, hasSecret: Bool) -> [String] {
        var out: [String] = []
        if normalizedRemotePath(cfg.remotePath) == nil {
            out.append("远程路径无效：只能是相对子目录（例如 moonreel-saves），不能以 / 开头或包含 ..、?、#、%、\\。")
        }
        switch cfg.kind {
        case .localFolder:
            break
        case .lan:
            // R12-19：局域网对端可留空（自动发现第一个对端），也可填「主机:端口」「[IPv6]:端口」或「bonjour:设备名」
            let lanEndpoint = cfg.endpoint.trimmingCharacters(in: .whitespacesAndNewlines)
            if !lanEndpoint.isEmpty && VGSyncLANProtocol.parseEndpointSpec(lanEndpoint) == nil {
                out.append("局域网对端地址无效：请留空（自动发现第一个对端），或填「主机:端口」（例如 192.168.1.20:47822）/「bonjour:设备名」，或点「寻找局域网对端」选中一个对端。")
            }
        case .webdav:
            if let p = endpointProblem(cfg.endpoint) { out.append("WebDAV 服务地址：" + p) }
            if !isValidUser(cfg.accessKeyId.trimmingCharacters(in: .whitespacesAndNewlines)) {
                out.append("WebDAV 用户名不能为空，且不能包含冒号或换行。")
            }
            if !hasSecret { out.append("还没有 WebDAV 远程密钥：请输入应用密码/远程密钥（保存后写入钥匙串）。") }
        case .s3:
            if let p = endpointProblem(cfg.endpoint) { out.append("S3 端点：" + p) }
            if !isValidBucket(cfg.bucket.trimmingCharacters(in: .whitespacesAndNewlines)) {
                out.append("S3 桶名无效：需 3–63 个字符，只能用小写字母、数字、连字符和点，且不能以连字符或点开头/结尾，不能含连续的 ..。")
            }
            if !isValidRegion(cfg.region.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()) {
                out.append("S3 区域无效：例如 us-east-1；Cloudflare R2 填 auto。")
            }
            if !isValidAccessKey(cfg.accessKeyId.trimmingCharacters(in: .whitespacesAndNewlines)) {
                out.append("Access Key ID 不能为空，且不能包含空白或换行。")
            }
            if !hasSecret { out.append("还没有 S3 Secret Access Key：请输入并保存（写入钥匙串）。") }
        }
        return out
    }
}

// MARK: - RFC 3986 百分号编码（SigV4 与 URL 构造共用）

enum VGSyncURLCodec {
    private static let unreserved: Set<UInt8> = Set(Array("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_.~".utf8))

    /// 按 UTF-8 字节编码：仅保留 unreserved，其余（含 /、空格、非 ASCII）→ %XX（大写十六进制）
    static func encodeComponent(_ s: String) -> String {
        var out = ""
        for b in Array(s.utf8) {
            if unreserved.contains(b) {
                out.append(Character(UnicodeScalar(b)))
            } else {
                out += String(format: "%%%02X", b)
            }
        }
        return out
    }

    /// 路径编码：keepSlash=true 时保留 / 作分隔符，其余每段按 encodeComponent 编码（S3 规范 URI 不做双重编码）
    static func encodePath(_ path: String, keepSlash: Bool) -> String {
        if keepSlash {
            return path.split(separator: "/", omittingEmptySubsequences: false).map { encodeComponent(String($0)) }.joined(separator: "/")
        }
        return encodeComponent(path)
    }

    /// host 头：host[:port]；IPv6 字面量加方括号
    static func hostHeader(_ url: URL) -> String {
        var host = url.host ?? ""
        if host.contains(":") && !host.hasPrefix("[") { host = "[" + host + "]" }
        if let port = url.port { host += ":" + String(port) }
        return host
    }
}

// MARK: - 日期解析

enum VGSyncDateParser {
    static func httpDate(_ text: String) -> Double? {
        if text.isEmpty { return nil }
        let f = DateFormatter()
        f.locale = Locale(identifier: "en_US_POSIX")
        f.timeZone = TimeZone(secondsFromGMT: 0)
        f.dateFormat = "EEE, dd MMM yyyy HH:mm:ss zzz"
        if let d = f.date(from: text) { return d.timeIntervalSince1970 }
        let f2 = DateFormatter()
        f2.locale = Locale(identifier: "en_US_POSIX")
        f2.timeZone = TimeZone(secondsFromGMT: 0)
        f2.dateFormat = "yyyy-MM-dd'T'HH:mm:ss'Z'"
        if let d = f2.date(from: text) { return d.timeIntervalSince1970 }
        return nil
    }

    static func iso8601(_ text: String) -> Double? {
        if text.isEmpty { return nil }
        let f = ISO8601DateFormatter()
        f.formatOptions = [.withInternetDateTime, .withFractionalSeconds]
        if let d = f.date(from: text) { return d.timeIntervalSince1970 }
        let f2 = ISO8601DateFormatter()
        f2.formatOptions = [.withInternetDateTime]
        if let d = f2.date(from: text) { return d.timeIntervalSince1970 }
        return nil
    }
}

// MARK: - 同步 HTTP（URLSession 包装为阻塞调用；只能在后台队列调用，UI 侧均由 DispatchQueue.global 触发）

struct VGSyncHTTPResponse {
    let status: Int
    let headers: [String: String]
    let body: Data
}

/// 重定向策略：只跟随同主机重定向（例如 http→https 或补尾斜杠）；跨主机一律不跟随，避免把 Authorization 头带去别的主机
final class VGSyncSameHostRedirectDelegate: NSObject, URLSessionTaskDelegate {
    let allowedHost: String

    init(allowedHost: String) {
        self.allowedHost = allowedHost.lowercased()
    }

    func urlSession(_ session: URLSession, task: URLSessionTask, willPerformHTTPRedirection response: HTTPURLResponse,
                    newRequest request: URLRequest, completionHandler: @escaping (URLRequest?) -> Void) {
        if let next = request.url?.host?.lowercased(), !next.isEmpty, next == allowedHost {
            completionHandler(request)
        } else {
            completionHandler(nil)
        }
    }
}

enum VGSyncHTTP {
    static let defaultTimeout: TimeInterval = 30

    private final class Box {
        var status = 0
        var headers: [String: String] = [:]
        var body = Data()
        var error: Error?
    }

    /// 同步发送一个 HTTP 请求；网络错误 → 中文 VGSyncError。调用线程会被阻塞直到响应/超时，禁止在主线程调用。
    static func send(method: String, url: URL, headers: [String: String] = [:], body: Data? = nil, timeout: TimeInterval = defaultTimeout) throws -> VGSyncHTTPResponse {
        var request = URLRequest(url: url)
        request.httpMethod = method
        request.httpBody = body
        request.cachePolicy = .reloadIgnoringLocalCacheData
        request.timeoutInterval = timeout
        request.httpShouldHandleCookies = false
        for (key, value) in headers {
            request.setValue(value, forHTTPHeaderField: key)
        }
        let cfg = URLSessionConfiguration.ephemeral
        cfg.timeoutIntervalForRequest = timeout
        cfg.timeoutIntervalForResource = max(timeout, 60)
        cfg.waitsForConnectivity = false
        cfg.requestCachePolicy = .reloadIgnoringLocalCacheData
        cfg.httpCookieStorage = nil
        cfg.urlCredentialStorage = nil
        cfg.httpShouldSetCookies = false
        let delegate = VGSyncSameHostRedirectDelegate(allowedHost: url.host ?? "")
        let session = URLSession(configuration: cfg, delegate: delegate, delegateQueue: nil)
        let box = Box()
        let sem = DispatchSemaphore(value: 0)
        let task = session.dataTask(with: request) { data, response, error in
            box.error = error
            box.body = data ?? Data()
            if let http = response as? HTTPURLResponse {
                box.status = http.statusCode
                var normalized: [String: String] = [:]
                for (k, v) in http.allHeaderFields {
                    if let ks = k as? String, let vs = v as? String {
                        normalized[ks.lowercased()] = vs
                    }
                }
                box.headers = normalized
            }
            sem.signal()
        }
        task.resume()
        let waited = sem.wait(timeout: .now() + timeout + 5)
        if waited == .timedOut {
            task.cancel()
            session.invalidateAndCancel()
            throw VGSyncError.message("网络请求超时（" + String(Int(timeout)) + " 秒）：请检查网络、服务地址与端口，或稍后重试。")
        }
        session.finishTasksAndInvalidate()
        if let err = box.error {
            throw VGSyncError.message(describe(err))
        }
        if box.status == 0 {
            throw VGSyncError.message("服务器没有返回有效的 HTTP 响应。")
        }
        return VGSyncHTTPResponse(status: box.status, headers: box.headers, body: box.body)
    }

    static func describe(_ error: Error) -> String {
        if let syncErr = error as? VGSyncError {
            return syncErr.errorDescription ?? "同步错误"
        }
        let ns = error as NSError
        if ns.domain == NSURLErrorDomain {
            switch ns.code {
            case NSURLErrorNotConnectedToInternet: return "网络不可用（设备未联网）。"
            case NSURLErrorTimedOut: return "网络请求超时：请检查网络或服务地址。"
            case NSURLErrorCannotFindHost: return "找不到服务器：请检查地址拼写与网络。"
            case NSURLErrorCannotConnectToHost: return "无法连接到服务器：请检查端口、防火墙与网络。"
            case NSURLErrorNetworkConnectionLost: return "网络连接中断，请重试。"
            case NSURLErrorSecureConnectionFailed, NSURLErrorServerCertificateUntrusted, NSURLErrorServerCertificateHasBadDate,
                 NSURLErrorServerCertificateNotYetValid, NSURLErrorServerCertificateHasUnknownRoot, NSURLErrorClientCertificateRejected:
                return "TLS/证书校验失败：服务器证书不受信任、域名不匹配或已过期。"
            case NSURLErrorAppTransportSecurityRequiresSecureConnection: return "系统 ATS 拒绝了明文连接：请使用 https:// 地址。"
            case NSURLErrorCancelled: return "请求已取消。"
            case NSURLErrorInternationalRoamingOff, NSURLErrorDataNotAllowed: return "系统当前不允许蜂窝数据联网。"
            default: return "网络错误（" + String(ns.code) + "）：" + ns.localizedDescription
            }
        }
        return error.localizedDescription
    }

    /// 从错误响应体里取简短说明（XML 的 <Code> 或截断文本）；不含任何密钥
    static func shortDetail(_ body: Data) -> String {
        if body.isEmpty { return "" }
        let code = VGS3XML.errorCode(data: body)
        if !code.isEmpty { return "（" + code + "）" }
        guard let raw = String(data: body.prefix(400), encoding: .utf8) else { return "" }
        let cleaned = raw.replacingOccurrences(of: "\n", with: " ").replacingOccurrences(of: "\r", with: " ").replacingOccurrences(of: "\t", with: " ").trimmingCharacters(in: .whitespacesAndNewlines)
        if cleaned.isEmpty { return "" }
        return "（" + String(cleaned.prefix(100)) + "）"
    }
}

// MARK: - XML 解析辅助（不做外部实体解析；命名空间前缀手动剥离）

private func VGSyncLocalXMLName(_ name: String) -> String {
    if let idx = name.lastIndex(of: ":") {
        return String(name[name.index(after: idx)...])
    }
    return name
}

// MARK: - WebDAV（Basic 认证 + PROPFIND / PUT / GET / DELETE / MKCOL）

/// 解析 WebDAV multistatus 响应：提取同目录下 .mrsync 普通文件的名称、大小、修改时间
final class VGDAVMultistatusParser: NSObject, XMLParserDelegate {
    private var raw: [(href: String, isCollection: Bool, length: String, modified: String)] = []
    private var inResponse = false
    private var respHref = ""
    private var respIsCollection = false
    private var respLength = ""
    private var respModified = ""
    private var text = ""

    /// 只用于解析服务端响应；限制响应体大小（8 MB）避免异常 XML 拖垮内存。解析失败返回空数组。
    /// dirSegments：请求的远程目录（远程路径的各级段），用于只保留「直接位于该目录下」的文件，排除子目录里的同名文件。
    static func parse(data: Data, dirSegments: [String], maxBytes: Int = 8 * 1024 * 1024) -> [VGSyncRemoteItem] {
        if data.isEmpty || data.count > maxBytes { return [] }
        let delegate = VGDAVMultistatusParser()
        let parser = XMLParser(data: data)
        parser.delegate = delegate
        parser.shouldProcessNamespaces = false
        parser.shouldResolveExternalEntities = false
        _ = parser.parse()
        return delegate.finalizeItems(dirSegments: dirSegments)
    }

    func parser(_ parser: XMLParser, didStartElement elementName: String, namespaceURI: String?, qualifiedName qName: String?, attributes attributeDict: [String: String] = [:]) {
        let name = VGSyncLocalXMLName(elementName)
        text = ""
        if name == "response" {
            inResponse = true
            respHref = ""
            respIsCollection = false
            respLength = ""
            respModified = ""
        } else if name == "collection" && inResponse {
            respIsCollection = true
        }
    }

    func parser(_ parser: XMLParser, foundCharacters string: String) {
        text += string
    }

    func parser(_ parser: XMLParser, foundCDATA CDATABlock: Data) {
        if let s = String(data: CDATABlock, encoding: .utf8) { text += s }
    }

    func parser(_ parser: XMLParser, didEndElement elementName: String, namespaceURI: String?, qualifiedName qName: String?) {
        let name = VGSyncLocalXMLName(elementName)
        let value = text.trimmingCharacters(in: .whitespacesAndNewlines)
        text = ""
        if !inResponse { return }
        switch name {
        case "href":
            if respHref.isEmpty { respHref = value }
        case "getcontentlength":
            if respLength.isEmpty { respLength = value }
        case "getlastmodified":
            if respModified.isEmpty { respModified = value }
        case "response":
            raw.append((respHref, respIsCollection, respLength, respModified))
            inResponse = false
        default:
            break
        }
    }

    private func finalizeItems(dirSegments: [String]) -> [VGSyncRemoteItem] {
        var out: [VGSyncRemoteItem] = []
        var seen = Set<String>()
        let expectedDir = "/" + dirSegments.joined(separator: "/") + "/"
        for entry in raw {
            let href = entry.href
            if href.isEmpty { continue }
            var pathPart = href
            if let q = pathPart.firstIndex(of: "?") { pathPart = String(pathPart[..<q]) }
            if let h = pathPart.firstIndex(of: "#") { pathPart = String(pathPart[..<h]) }
            var decoded: String
            if let url = URL(string: href), url.scheme != nil {
                decoded = url.path
            } else {
                decoded = pathPart.removingPercentEncoding ?? pathPart
            }
            let isDirectory = decoded.hasSuffix("/") || entry.isCollection
            if isDirectory { continue }
            if !decoded.hasPrefix("/") { decoded = "/" + decoded }
            // 只保留「直接位于请求目录下」的文件：父目录路径必须以 /<remotePath>/ 结尾（排除子目录里的同名文件）
            guard let slash = decoded.lastIndex(of: "/") else { continue }
            let dirPart = String(decoded[...slash])
            if !dirPart.hasSuffix(expectedDir) { continue }
            let last = String(decoded[decoded.index(after: slash)...])
            if last.isEmpty || last == "." || last == ".." { continue }
            if !last.lowercased().hasSuffix("." + VGSyncEngine.fileExtension) { continue }
            if seen.contains(last) { continue }
            seen.insert(last)
            let bytes = Int(entry.length) ?? 0
            let modified = VGSyncDateParser.httpDate(entry.modified)
            out.append(VGSyncRemoteItem(name: last, byteCount: max(0, bytes), modified: modified))
        }
        out.sort { lhs, rhs in
            if (lhs.modified ?? 0) != (rhs.modified ?? 0) { return (lhs.modified ?? 0) > (rhs.modified ?? 0) }
            return lhs.name.localizedStandardCompare(rhs.name) == .orderedAscending
        }
        return out
    }
}

/// WebDAV 传输（R11-17 真实实现）：PROPFIND Depth:1 列目录；PUT 上传；GET 下载；DELETE 删除；409 时 MKCOL 逐级建目录。
/// 认证：HTTP Basic（用户名 = 配置里的 accessKeyId，密码 = 钥匙串里的远程密钥/应用密码）；只走系统 TLS。
struct VGSWebDAVProvider: VGSyncProvider {
    let config: VGSyncConfig
    let baseURL: URL
    let dirSegments: [String]
    let username: String
    let secret: String

    var kind: VGSyncProviderKind { .webdav }

    static let propfindBody = "<?xml version=\"1.0\" encoding=\"utf-8\"?><d:propfind xmlns:d=\"DAV:\"><d:prop><d:resourcetype/><d:getcontentlength/><d:getlastmodified/></d:prop></d:propfind>"

    init(config: VGSyncConfig) throws {
        self.config = config
        if let problem = VGSyncValidation.endpointProblem(config.endpoint) {
            throw VGSyncError.message("WebDAV 服务地址：" + problem + " 例如 https://dav.example.com/remote.php/dav/files/用户名/")
        }
        guard let base = VGSyncValidation.httpsBaseURL(config.endpoint) else {
            throw VGSyncError.message("WebDAV 服务地址无效：需要以 https:// 开头的完整地址。")
        }
        let user = config.accessKeyId.trimmingCharacters(in: .whitespacesAndNewlines)
        guard VGSyncValidation.isValidUser(user) else {
            throw VGSyncError.message("WebDAV 用户名不能为空，且不能包含冒号或换行。")
        }
        guard let stored = VGSyncKeychain.secret(for: .webdav), !stored.isEmpty else {
            throw VGSyncError.message("钥匙串里没有 WebDAV 远程密钥：请先输入应用密码/远程密钥并点「保存同步设置」。")
        }
        self.baseURL = base
        self.dirSegments = try VGSyncValidation.segments(for: config.remotePath)
        self.username = user
        self.secret = stored
    }

    private func authHeader() -> String {
        let raw = username + ":" + secret
        return "Basic " + Data(raw.utf8).base64EncodedString()
    }

    private func buildURL(segments: [String], directory: Bool) -> URL? {
        var s = baseURL.absoluteString
        if !s.hasSuffix("/") { s += "/" }
        s += segments.map { VGSyncURLCodec.encodeComponent($0) }.joined(separator: "/")
        if directory { s += "/" }
        return URL(string: s)
    }

    private func authFailure(_ status: Int, op: String) -> VGSyncError {
        if status == 401 {
            return VGSyncError.message("WebDAV " + op + "失败：认证被拒绝（HTTP 401）。请检查用户名与远程密钥/应用密码；Nextcloud、坚果云等服务通常需要在账户安全设置里生成「应用密码」。")
        }
        return VGSyncError.message("WebDAV " + op + "失败：服务器拒绝访问（HTTP 403）。请检查账号对该目录的读写权限。")
    }

    func list(remotePath: String) throws -> [VGSyncRemoteItem] {
        guard let url = buildURL(segments: dirSegments, directory: true) else {
            throw VGSyncError.message("WebDAV 列表失败：地址无效。")
        }
        let headers = ["Authorization": authHeader(), "Depth": "1", "Content-Type": "application/xml; charset=utf-8"]
        let resp = try VGSyncHTTP.send(method: "PROPFIND", url: url, headers: headers, body: Data(VGSWebDAVProvider.propfindBody.utf8))
        if resp.status == 404 { return [] }
        if resp.status == 301 || resp.status == 302 || resp.status == 307 || resp.status == 308 {
            throw VGSyncError.message("WebDAV 列表失败：服务器返回重定向（HTTP " + String(resp.status) + "）。请检查服务地址是否包含正确的 DAV 根路径（末尾是否缺少 /）。")
        }
        if resp.status == 401 || resp.status == 403 { throw authFailure(resp.status, op: "列表") }
        if resp.status == 405 || resp.status == 501 {
            throw VGSyncError.message("WebDAV 列表失败：服务器不支持 PROPFIND（HTTP " + String(resp.status) + "）。请确认这是 WebDAV 服务地址。")
        }
        guard resp.status == 207 || resp.status == 200 else {
            throw VGSyncError.message("WebDAV 列表失败：HTTP " + String(resp.status) + VGSyncHTTP.shortDetail(resp.body))
        }
        return VGDAVMultistatusParser.parse(data: resp.body, dirSegments: dirSegments)
    }

    private func put(url: URL, data: Data) throws -> VGSyncHTTPResponse {
        let headers = ["Authorization": authHeader(), "Content-Type": "application/octet-stream"]
        return try VGSyncHTTP.send(method: "PUT", url: url, headers: headers, body: data, timeout: 90)
    }

    /// 逐级 MKCOL 建目录（已存在返回 405 视为成功）
    private func ensureDirectory() throws {
        for i in 0..<dirSegments.count {
            guard let url = buildURL(segments: Array(dirSegments.prefix(i + 1)), directory: true) else { continue }
            let resp = try VGSyncHTTP.send(method: "MKCOL", url: url, headers: ["Authorization": authHeader()])
            if resp.status == 401 || resp.status == 403 { throw authFailure(resp.status, op: "创建目录") }
            if resp.status == 201 || resp.status == 200 || resp.status == 204 || resp.status == 405 { continue }
            if resp.status == 409 {
                throw VGSyncError.message("WebDAV 创建目录失败：HTTP 409（上层路径不存在）。请检查服务地址是否包含正确的 DAV 根路径。")
            }
            if resp.status == 405 || resp.status == 501 {
                throw VGSyncError.message("WebDAV 创建目录失败：服务器不允许 MKCOL（HTTP " + String(resp.status) + "）。请先在服务器上手动创建远程目录「" + dirSegments.joined(separator: "/") + "」。")
            }
            if resp.status == 301 || resp.status == 302 || resp.status == 307 || resp.status == 308 {
                throw VGSyncError.message("WebDAV 创建目录失败：服务器返回重定向（HTTP " + String(resp.status) + "）。请检查服务地址路径与末尾斜杠。")
            }
            throw VGSyncError.message("WebDAV 创建目录失败：HTTP " + String(resp.status) + VGSyncHTTP.shortDetail(resp.body))
        }
    }

    func upload(name: String, data: Data, remotePath: String) throws {
        guard VGSyncValidation.isValidObjectName(name) else {
            throw VGSyncError.message("远程文件名无效。")
        }
        guard let url = buildURL(segments: dirSegments + [name], directory: false) else {
            throw VGSyncError.message("WebDAV 上传失败：地址无效。")
        }
        var resp = try put(url: url, data: data)
        if resp.status == 409 || resp.status == 404 {
            try ensureDirectory()
            // 某些服务在 MKCOL 后要求重新解析父集合，稍等片刻再重试一次
            Thread.sleep(forTimeInterval: 0.2)
            resp = try put(url: url, data: data)
        }
        if resp.status == 200 || resp.status == 201 || resp.status == 204 { return }
        if resp.status == 401 || resp.status == 403 { throw authFailure(resp.status, op: "上传") }
        if resp.status == 413 { throw VGSyncError.message("WebDAV 上传失败：服务器拒绝（HTTP 413，文件过大）。") }
        if resp.status == 507 { throw VGSyncError.message("WebDAV 上传失败：服务器存储空间不足（HTTP 507）。") }
        if resp.status == 301 || resp.status == 302 || resp.status == 307 || resp.status == 308 {
            throw VGSyncError.message("WebDAV 上传失败：服务器返回重定向（HTTP " + String(resp.status) + "）。请检查服务地址是否为最终 DAV 路径。")
        }
        throw VGSyncError.message("WebDAV 上传失败：HTTP " + String(resp.status) + VGSyncHTTP.shortDetail(resp.body))
    }

    func download(name: String, remotePath: String) throws -> Data {
        guard VGSyncValidation.isValidObjectName(name) else {
            throw VGSyncError.message("远程文件名无效。")
        }
        guard let url = buildURL(segments: dirSegments + [name], directory: false) else {
            throw VGSyncError.message("WebDAV 下载失败：地址无效。")
        }
        let resp = try VGSyncHTTP.send(method: "GET", url: url, headers: ["Authorization": authHeader()], timeout: 90)
        if resp.status == 200 { return resp.body }
        if resp.status == 404 {
            throw VGSyncError.message("WebDAV 下载失败：远程目录里找不到 " + name + "（HTTP 404）。")
        }
        if resp.status == 401 || resp.status == 403 { throw authFailure(resp.status, op: "下载") }
        throw VGSyncError.message("WebDAV 下载失败：HTTP " + String(resp.status) + VGSyncHTTP.shortDetail(resp.body))
    }

    func delete(name: String, remotePath: String) throws {
        guard VGSyncValidation.isValidObjectName(name) else {
            throw VGSyncError.message("远程文件名无效。")
        }
        guard let url = buildURL(segments: dirSegments + [name], directory: false) else {
            throw VGSyncError.message("WebDAV 删除失败：地址无效。")
        }
        let resp = try VGSyncHTTP.send(method: "DELETE", url: url, headers: ["Authorization": authHeader()])
        if resp.status == 200 || resp.status == 202 || resp.status == 204 || resp.status == 404 { return }
        if resp.status == 401 || resp.status == 403 { throw authFailure(resp.status, op: "删除") }
        throw VGSyncError.message("WebDAV 删除失败：HTTP " + String(resp.status) + VGSyncHTTP.shortDetail(resp.body))
    }

    /// 测试连接：PROPFIND Depth:0 远程目录；目录不存在时回退探测基地址（认证通过即算可达）
    func probe() throws -> String {
        let headers = ["Authorization": authHeader(), "Depth": "0", "Content-Type": "application/xml; charset=utf-8"]
        let body = Data(VGSWebDAVProvider.propfindBody.utf8)
        guard let url = buildURL(segments: dirSegments, directory: true) else {
            throw VGSyncError.message("WebDAV 服务地址无效。")
        }
        let resp = try VGSyncHTTP.send(method: "PROPFIND", url: url, headers: headers, body: body)
        if resp.status == 207 || resp.status == 200 {
            return "WebDAV 连接成功：认证通过，远程目录可访问（HTTP " + String(resp.status) + "）。"
        }
        if resp.status == 404 {
            let baseResp = try VGSyncHTTP.send(method: "PROPFIND", url: baseURL, headers: headers, body: body)
            if baseResp.status == 401 || baseResp.status == 403 { throw authFailure(baseResp.status, op: "测试连接") }
            if baseResp.status == 207 || baseResp.status == 200 {
                return "WebDAV 连接成功：认证通过；远程目录「" + dirSegments.joined(separator: "/") + "」尚不存在，首次上传时会自动创建（MKCOL）。"
            }
            if baseResp.status == 404 {
                throw VGSyncError.message("WebDAV 测试连接失败：服务地址路径不存在（HTTP 404）。请核对地址是否包含正确的 DAV 根路径（例如 Nextcloud 的 /remote.php/dav/files/用户名/）。")
            }
            if baseResp.status == 405 || baseResp.status == 501 {
                throw VGSyncError.message("WebDAV 测试连接失败：服务器不支持 PROPFIND（HTTP " + String(baseResp.status) + "），可能不是 WebDAV 地址。")
            }
            throw VGSyncError.message("WebDAV 测试连接失败：HTTP " + String(baseResp.status) + VGSyncHTTP.shortDetail(baseResp.body))
        }
        if resp.status == 401 || resp.status == 403 { throw authFailure(resp.status, op: "测试连接") }
        if resp.status == 405 || resp.status == 501 {
            throw VGSyncError.message("WebDAV 测试连接失败：服务器不支持 PROPFIND（HTTP " + String(resp.status) + "），可能不是 WebDAV 地址。")
        }
        if resp.status == 301 || resp.status == 302 || resp.status == 307 || resp.status == 308 {
            throw VGSyncError.message("WebDAV 测试连接失败：服务器返回重定向（HTTP " + String(resp.status) + "）。请直接填写最终 DAV 地址（例如末尾带 /）。")
        }
        throw VGSyncError.message("WebDAV 测试连接失败：HTTP " + String(resp.status) + VGSyncHTTP.shortDetail(resp.body))
    }
}

// MARK: - AWS SigV4 签名（纯 Swift / CryptoKit；已用 AWS 官方测试向量交叉验证，见 G:/VGEmuTmp/r11/R11-17/sigv4_ref.py）

enum VGS3Signer {
    static func amzDate(_ date: Date) -> String {
        let f = DateFormatter()
        f.locale = Locale(identifier: "en_US_POSIX")
        f.timeZone = TimeZone(secondsFromGMT: 0)
        f.dateFormat = "yyyyMMdd'T'HHmmss'Z'"
        return f.string(from: date)
    }

    static func hmacData(key: Data, message: Data) -> Data {
        let mac = HMAC<SHA256>.authenticationCode(for: message, using: SymmetricKey(data: key))
        let bytes: [UInt8] = mac.withUnsafeBytes { Array($0) }
        return Data(bytes)
    }

    /// 规范查询串：键值都按 RFC 3986 unreserved 编码，再按键、值字节序排序
    static func canonicalQuery(_ pairs: [(String, String)]) -> String {
        let encoded: [(String, String)] = pairs.map { (VGSyncURLCodec.encodeComponent($0.0), VGSyncURLCodec.encodeComponent($0.1)) }
        let sorted = encoded.sorted { lhs, rhs in
            if lhs.0 != rhs.0 { return lhs.0 < rhs.0 }
            return lhs.1 < rhs.1
        }
        return sorted.map { $0.0 + "=" + $0.1 }.joined(separator: "&")
    }

    /// 规范请求：Method \n CanonicalURI \n CanonicalQueryString \n CanonicalHeaders \n SignedHeaders \n PayloadHash
    static func canonicalRequest(method: String, canonicalPath: String, canonicalQuery: String, headers: [String: String], payloadHash: String) -> String {
        var lowered: [String: String] = [:]
        for (k, v) in headers {
            lowered[k.lowercased()] = v.trimmingCharacters(in: .whitespacesAndNewlines)
        }
        let keys = lowered.keys.sorted()
        var canonicalHeaders = ""
        for k in keys {
            canonicalHeaders += k + ":" + (lowered[k] ?? "") + "\n"
        }
        let signedHeaders = keys.joined(separator: ";")
        return [method.uppercased(), canonicalPath, canonicalQuery, canonicalHeaders, signedHeaders, payloadHash].joined(separator: "\n")
    }

    /// 派生签名密钥：HMAC(HMAC(HMAC(HMAC("AWS4"+secret, date), region), service), "aws4_request")
    static func signingKey(secretKey: String, date: String, region: String, service: String) -> Data {
        let kDate = hmacData(key: Data(("AWS4" + secretKey).utf8), message: Data(date.utf8))
        let kRegion = hmacData(key: kDate, message: Data(region.utf8))
        let kService = hmacData(key: kRegion, message: Data(service.utf8))
        return hmacData(key: kService, message: Data("aws4_request".utf8))
    }

    /// Authorization 头：AWS4-HMAC-SHA256 Credential=<AK>/<scope>, SignedHeaders=<…>, Signature=<hex>
    static func authorization(accessKey: String, secretKey: String, signedHeaders: String, canonicalRequest: String, amzDate: String, region: String, service: String) -> String {
        let date = String(amzDate.prefix(8))
        let scope = date + "/" + region + "/" + service + "/aws4_request"
        let requestHash = VGSyncCrypto.sha256Hex(Data(canonicalRequest.utf8))
        let stringToSign = ["AWS4-HMAC-SHA256", amzDate, scope, requestHash].joined(separator: "\n")
        let key = signingKey(secretKey: secretKey, date: date, region: region, service: service)
        let signature = VGSyncCrypto.hex(hmacData(key: key, message: Data(stringToSign.utf8)))
        return "AWS4-HMAC-SHA256 Credential=" + accessKey + "/" + scope + ", SignedHeaders=" + signedHeaders + ", Signature=" + signature
    }
}

// MARK: - S3 XML 解析（ListBucketResult / Error；不做外部实体解析）

struct VGS3Object {
    let key: String
    let size: Int
    let modified: Double?
}

struct VGS3ListResult {
    var objects: [VGS3Object] = []
    var isTruncated = false
    var nextToken: String?
    var errorCode: String = ""
}

final class VGS3ListParser: NSObject, XMLParserDelegate {
    private var result = VGS3ListResult()
    private var text = ""
    private var inContents = false
    private var isError = false
    private var key = ""
    private var size = ""
    private var modified = ""

    static func parse(data: Data, maxBytes: Int = 16 * 1024 * 1024) -> VGS3ListResult {
        if data.isEmpty || data.count > maxBytes { return VGS3ListResult() }
        let delegate = VGS3ListParser()
        let parser = XMLParser(data: data)
        parser.delegate = delegate
        parser.shouldProcessNamespaces = false
        parser.shouldResolveExternalEntities = false
        _ = parser.parse()
        return delegate.result
    }

    func parser(_ parser: XMLParser, didStartElement elementName: String, namespaceURI: String?, qualifiedName qName: String?, attributes attributeDict: [String: String] = [:]) {
        let name = VGSyncLocalXMLName(elementName)
        text = ""
        if name == "Error" {
            isError = true
        } else if name == "Contents" {
            inContents = true
            key = ""
            size = ""
            modified = ""
        }
    }

    func parser(_ parser: XMLParser, foundCharacters string: String) {
        text += string
    }

    func parser(_ parser: XMLParser, foundCDATA CDATABlock: Data) {
        if let s = String(data: CDATABlock, encoding: .utf8) { text += s }
    }

    func parser(_ parser: XMLParser, didEndElement elementName: String, namespaceURI: String?, qualifiedName qName: String?) {
        let name = VGSyncLocalXMLName(elementName)
        let value = text.trimmingCharacters(in: .whitespacesAndNewlines)
        text = ""
        if inContents {
            switch name {
            case "Key": key = value
            case "Size": size = value
            case "LastModified": modified = value
            case "Contents":
                result.objects.append(VGS3Object(key: key, size: max(0, Int(size) ?? 0), modified: VGSyncDateParser.iso8601(modified)))
                inContents = false
            default: break
            }
            return
        }
        switch name {
        case "IsTruncated": result.isTruncated = (value.lowercased() == "true")
        case "NextContinuationToken": result.nextToken = value
        case "Code": if isError { result.errorCode = value }
        default: break
        }
    }
}

enum VGS3XML {
    static func errorCode(data: Data) -> String {
        return VGS3ListParser.parse(data: data).errorCode
    }
}

// MARK: - S3 兼容存储（R11-17 真实实现：路径风格 + AWS SigV4）

/// ListObjectsV2（分页）/ PUT / GET / DELETE。端点 + 桶名路径风格：https://<endpoint>/<bucket>/<remotePath>/<name>（兼容 AWS S3、MinIO、R2、B2）。
/// 只支持长期密钥（Access Key ID + Secret Access Key），暂不支持 STS 会话令牌。
struct VGS3Provider: VGSyncProvider {
    let config: VGSyncConfig
    let endpoint: URL
    let bucket: String
    let region: String
    let accessKey: String
    let secretKey: String

    var kind: VGSyncProviderKind { .s3 }

    static let maxListPages = 20

    init(config: VGSyncConfig) throws {
        self.config = config
        if let problem = VGSyncValidation.endpointProblem(config.endpoint) {
            throw VGSyncError.message("S3 端点：" + problem + " 例如 https://s3.us-east-1.amazonaws.com 或 https://<账号>.r2.cloudflarestorage.com")
        }
        guard let ep = VGSyncValidation.httpsBaseURL(config.endpoint) else {
            throw VGSyncError.message("S3 端点无效：需要以 https:// 开头的地址。")
        }
        let b = config.bucket.trimmingCharacters(in: .whitespacesAndNewlines)
        guard VGSyncValidation.isValidBucket(b) else {
            throw VGSyncError.message("S3 桶名无效：需 3–63 个字符，只能用小写字母、数字、连字符和点，且不能以连字符或点开头/结尾，不能含连续的 ..。")
        }
        let r = config.region.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        guard VGSyncValidation.isValidRegion(r) else {
            throw VGSyncError.message("S3 区域无效：例如 us-east-1；Cloudflare R2 填 auto。")
        }
        let ak = config.accessKeyId.trimmingCharacters(in: .whitespacesAndNewlines)
        guard VGSyncValidation.isValidAccessKey(ak) else {
            throw VGSyncError.message("Access Key ID 不能为空，且不能包含空白或换行。")
        }
        guard let sk = VGSyncKeychain.secret(for: .s3), !sk.isEmpty else {
            throw VGSyncError.message("钥匙串里没有 S3 Secret Access Key：请先输入并点「保存同步设置」。")
        }
        self.endpoint = ep
        self.bucket = b
        self.region = r
        self.accessKey = ak
        self.secretKey = sk
    }

    private func s3Error(op: String, response: VGSyncHTTPResponse) -> VGSyncError {
        let code = VGS3XML.errorCode(data: response.body)
        let suffix = code.isEmpty ? "" : "（" + code + "）"
        let status = String(response.status)
        if code == "NoSuchBucket" || response.status == 404 {
            return VGSyncError.message("S3 " + op + "失败：桶不存在或对象不存在（HTTP " + status + suffix + "）。请检查桶名、区域与端点。")
        }
        // R12-19 真实 AWS 冒烟确认：SigV4 区域与端点不匹配时 AWS 返回 HTTP 400 AuthorizationHeaderMalformed（不是 401/403），
        // 时间偏移为 400 RequestTimeTooSkewed；故这两类先于 401/403 分支单独映射中文提示。
        if code == "AuthorizationHeaderMalformed" || code == "PermanentRedirect" || code == "InvalidRegion" || code == "IllegalLocationConstraintException" {
            return VGSyncError.message("S3 " + op + "失败：端点与区域不匹配（HTTP " + status + suffix + "）。请核对 region 与 S3 端点（例如 us-east-1 对应 https://s3.us-east-1.amazonaws.com）。")
        }
        if code == "RequestTimeTooSkewed" {
            return VGSyncError.message("S3 " + op + "失败：设备时间与服务端相差过大（HTTP " + status + suffix + "）。请校准系统时间后重试。")
        }
        if response.status == 401 || response.status == 403 {
            var hint = "请检查 Access Key ID 与 Secret Access Key 是否正确、该密钥是否有访问此桶的权限。"
            if code == "AuthorizationHeaderMalformed" || code == "PermanentRedirect" || code == "InvalidRegion" || code == "IllegalLocationConstraintException" {
                hint = "端点与区域不匹配：请核对区域（region）与 S3 端点（例如 us-east-1 对应 https://s3.us-east-1.amazonaws.com）。"
            } else if code == "SignatureDoesNotMatch" {
                hint = "签名不匹配：请检查 Secret Access Key 是否输错、区域是否与端点一致、设备时间是否准确。"
            } else if code == "AccessDenied" {
                hint = "权限不足：该密钥没有访问此桶/前缀的权限。"
            } else if code == "RequestTimeTooSkewed" {
                hint = "设备时间与服务端相差过大：请校准系统时间后重试。"
            }
            return VGSyncError.message("S3 " + op + "失败：认证或权限被拒绝（HTTP " + status + suffix + "）。" + hint)
        }
        if response.status == 301 || response.status == 302 || response.status == 307 || response.status == 308 {
            return VGSyncError.message("S3 " + op + "失败：服务器返回重定向（HTTP " + status + suffix + "）。请检查端点与区域。")
        }
        return VGSyncError.message("S3 " + op + "失败：HTTP " + status + suffix + VGSyncHTTP.shortDetail(response.body))
    }

    /// 构造并发送一个 SigV4 签名的请求。key 为 nil 时针对桶（列表）；否则为对象键（remotePath/name）。
    private func signedRequest(method: String, key: String?, query: [(String, String)], payload: Data, timeout: TimeInterval) throws -> VGSyncHTTPResponse {
        let host = VGSyncURLCodec.hostHeader(endpoint)
        var rawPath = endpoint.path
        while rawPath.hasSuffix("/") { rawPath.removeLast() }
        var canonicalPath = VGSyncURLCodec.encodePath(rawPath, keepSlash: true) + "/" + VGSyncURLCodec.encodeComponent(bucket)
        if let key = key {
            let segs = key.split(separator: "/", omittingEmptySubsequences: false).map { VGSyncURLCodec.encodeComponent(String($0)) }
            canonicalPath += "/" + segs.joined(separator: "/")
        }
        if !canonicalPath.hasPrefix("/") { canonicalPath = "/" + canonicalPath }
        let payloadHash = VGSyncCrypto.sha256Hex(payload)
        let amzDate = VGS3Signer.amzDate(Date())
        let headers: [String: String] = ["host": host, "x-amz-content-sha256": payloadHash, "x-amz-date": amzDate]
        let canonicalQuery = VGS3Signer.canonicalQuery(query)
        let signedHeaders = headers.keys.map { $0.lowercased() }.sorted().joined(separator: ";")
        let canonicalRequest = VGS3Signer.canonicalRequest(method: method, canonicalPath: canonicalPath, canonicalQuery: canonicalQuery, headers: headers, payloadHash: payloadHash)
        let auth = VGS3Signer.authorization(accessKey: accessKey, secretKey: secretKey, signedHeaders: signedHeaders, canonicalRequest: canonicalRequest, amzDate: amzDate, region: region, service: "s3")
        var urlString = "https://" + host + canonicalPath
        if !canonicalQuery.isEmpty { urlString += "?" + canonicalQuery }
        guard let url = URL(string: urlString) else {
            throw VGSyncError.message("S3 请求地址无效。")
        }
        let sendHeaders = ["x-amz-content-sha256": payloadHash, "x-amz-date": amzDate, "Authorization": auth]
        let body: Data? = (method == "GET" || method == "DELETE" || method == "HEAD") ? nil : payload
        return try VGSyncHTTP.send(method: method, url: url, headers: sendHeaders, body: body, timeout: timeout)
    }

    private func remotePrefix(remotePath: String) throws -> String {
        let segs = try VGSyncValidation.segments(for: remotePath)
        return segs.joined(separator: "/") + "/"
    }

    private func objectKey(remotePath: String, name: String?) throws -> String {
        let prefix = try remotePrefix(remotePath: remotePath)
        guard let name = name else { return prefix }
        guard VGSyncValidation.isValidObjectName(name) else {
            throw VGSyncError.message("远程文件名无效。")
        }
        return prefix + name
    }

    func list(remotePath: String) throws -> [VGSyncRemoteItem] {
        let prefix = try remotePrefix(remotePath: remotePath)
        var items: [VGSyncRemoteItem] = []
        var token: String? = nil
        var page = 0
        while page < VGS3Provider.maxListPages {
            page += 1
            var query: [(String, String)] = [("list-type", "2"), ("prefix", prefix), ("max-keys", "1000")]
            if let t = token, !t.isEmpty { query.append(("continuation-token", t)) }
            let resp = try signedRequest(method: "GET", key: nil, query: query, payload: Data(), timeout: 30)
            if resp.status != 200 {
                throw s3Error(op: "列表", response: resp)
            }
            let parsed = VGS3ListParser.parse(data: resp.body)
            for obj in parsed.objects {
                guard obj.key.hasPrefix(prefix) else { continue }
                let name = String(obj.key.dropFirst(prefix.count))
                if name.isEmpty || name.contains("/") { continue }
                guard name.lowercased().hasSuffix("." + VGSyncEngine.fileExtension) else { continue }
                items.append(VGSyncRemoteItem(name: name, byteCount: obj.size, modified: obj.modified))
            }
            if parsed.isTruncated, let next = parsed.nextToken, !next.isEmpty, next != token {
                token = next
                continue
            }
            break
        }
        items.sort { lhs, rhs in
            if (lhs.modified ?? 0) != (rhs.modified ?? 0) { return (lhs.modified ?? 0) > (rhs.modified ?? 0) }
            return lhs.name.localizedStandardCompare(rhs.name) == .orderedAscending
        }
        return items
    }

    func upload(name: String, data: Data, remotePath: String) throws {
        let key = try objectKey(remotePath: remotePath, name: name)
        let resp = try signedRequest(method: "PUT", key: key, query: [], payload: data, timeout: 90)
        if resp.status == 200 || resp.status == 201 || resp.status == 204 { return }
        throw s3Error(op: "上传", response: resp)
    }

    func download(name: String, remotePath: String) throws -> Data {
        let key = try objectKey(remotePath: remotePath, name: name)
        let resp = try signedRequest(method: "GET", key: key, query: [], payload: Data(), timeout: 90)
        if resp.status == 200 { return resp.body }
        if resp.status == 404 {
            throw VGSyncError.message("S3 下载失败：远程目录里找不到 " + name + "（HTTP 404 NoSuchKey）。")
        }
        throw s3Error(op: "下载", response: resp)
    }

    func delete(name: String, remotePath: String) throws {
        let key = try objectKey(remotePath: remotePath, name: name)
        let resp = try signedRequest(method: "DELETE", key: key, query: [], payload: Data(), timeout: 30)
        if resp.status == 200 || resp.status == 202 || resp.status == 204 || resp.status == 404 { return }
        throw s3Error(op: "删除", response: resp)
    }

    /// 测试连接：ListObjectsV2 max-keys=1（只读，不搬运存档）
    func probe() throws -> String {
        let prefix = try remotePrefix(remotePath: config.remotePath)
        let resp = try signedRequest(method: "GET", key: nil, query: [("list-type", "2"), ("prefix", prefix), ("max-keys", "1")], payload: Data(), timeout: 30)
        if resp.status == 200 {
            return "S3 连接成功：签名通过，桶「" + bucket + "」可访问（区域 " + region + "）。"
        }
        throw s3Error(op: "测试连接", response: resp)
    }
}

// MARK: - 局域网直连（R12-19：Bonjour/UDP 广播发现 + TCP 分块 + 同步口令会话确认）
//
// 线上协议 moonreel.lan.1（与 G:/VGEmuTmp/r12/R12-19/lan_ref.py 镜像逐字节一致）：
//   发现：Bonjour 服务类型 _moonreel._sync._tcp（主通道，NWBrowser/NWListener）+ UDP 47823 广播公告（回退：
//         "MOONREEL_LAN_ANNOUNCE_V1\n" + 紧凑 JSON {app,v,proto,name,port,fp}，≤512 字节）。
//   连接：TCP 47822（或公告/手动指定端口）。帧 = u32be(帧头长) + 帧头 JSON + u32be(载荷长) + 载荷；帧头 ≤16 KiB，载荷 ≤8 MiB。
//   握手：主机先发 challenge{nonce}；客户端回 auth{nonce,proof}；主机校验后回 auth-ok{proof}。
//         key = PBKDF2-HMAC-SHA256(NFC(同步口令), "moonreel-lan-auth-v1|" + serverNonce, 210000)，
//         clientProof = HMAC-SHA256(key, "moonreel.lan.client|moonreel.lan.1|serverNonce|clientNonce")，
//         hostProof   = HMAC-SHA256(key, "moonreel.lan.host|moonreel.lan.1|serverNonce|clientNonce")。口令本身不传输、不写日志。
//   请求：ping / list / put / get / del；对象载荷按 256 KiB 分块（data{i=0..n-1} + end），整包 SHA-256 校验，单文件上限 64 MB。
//   传输内容一律是 VGSyncEngine 已加密的 .mrsync 密文：对端（主机）只负责暂存/回传密文，看不到存档内容。

private final class VGSyncLANWaiter {
    let semaphore = DispatchSemaphore(value: 0)
    var ready = false
    var complete = false
    var data: Data?
    var error: NWError?
}

enum VGSyncLANProtocol {
    static let name = "moonreel.lan.1"
    static let serviceType = "_moonreel._sync._tcp"
    static let defaultPort: UInt16 = 47822
    static let beaconPort: UInt16 = 47823
    static let chunkSize = 256 * 1024
    static let maxObjectBytes = 64 * 1024 * 1024
    static let maxHeaderBytes = 16_384
    static let maxFramePayloadBytes = 8 * 1024 * 1024
    static let maxAnnounceBytes = 512
    static let beaconMagic = "MOONREEL_LAN_ANNOUNCE_V1\n"
    static let confirmIterations = VGSyncCrypto.defaultIterations
    static let connectTimeout: TimeInterval = 8
    static let handshakeTimeout: TimeInterval = 12
    static let ioTimeout: TimeInterval = 30
    static let discoveryTimeout: TimeInterval = 3

    /// 对端地址配置：留空 = 自动发现；"主机:端口" / "[IPv6]:端口" / "bonjour:设备名"
    static func parseEndpointSpec(_ raw: String) -> VGSyncLANTargetSpec? {
        let s = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        if s.isEmpty || s.count > 80 { return nil }
        if s.hasPrefix("bonjour:") {
            let deviceName = String(s.dropFirst("bonjour:".count))
            if deviceName.isEmpty || deviceName.count > 63 { return nil }
            for scalar in deviceName.unicodeScalars where scalar.value < 0x20 || scalar.value == 0x7F { return nil }
            return .bonjour(deviceName)
        }
        var host = ""
        var portText = ""
        if s.hasPrefix("[") {
            guard let close = s.firstIndex(of: "]") else { return nil }
            host = String(s[s.index(after: s.startIndex)..<close])
            let rest = s[s.index(after: close)...]
            guard rest.hasPrefix(":"), host.count >= 2, host.contains(":") else { return nil }
            portText = String(rest.dropFirst())
            for scalar in host.unicodeScalars {
                let v = scalar.value
                let hex = (v >= 48 && v <= 57) || (v >= 97 && v <= 102) || (v >= 65 && v <= 70)
                if !(hex || v == 58 || v == 37) { return nil }
            }
        } else {
            let parts = s.split(separator: ":", omittingEmptySubsequences: false)
            guard parts.count == 2 else { return nil }
            host = String(parts[0])
            portText = String(parts[1])
            if host.isEmpty || host.count > 64 { return nil }
            for scalar in host.unicodeScalars {
                let v = scalar.value
                let alnum = (v >= 48 && v <= 57) || (v >= 97 && v <= 122) || (v >= 65 && v <= 90)
                if !(alnum || v == 46 || v == 45) { return nil }
            }
        }
        guard portText.count >= 1, portText.count <= 5 else { return nil }
        for scalar in portText.unicodeScalars where !(scalar.value >= 48 && scalar.value <= 57) { return nil }
        guard let port = UInt16(portText), port > 0 else { return nil }
        return .hostPort(host, port)
    }

    /// 设备显示名：NFC、去控制字符、最多 48 个 Unicode 标量、去首尾空白；空则回落默认名
    static func sanitizedDeviceName(_ raw: String) -> String {
        var out = ""
        for scalar in raw.precomposedStringWithCanonicalMapping.unicodeScalars {
            if scalar.value < 0x20 || scalar.value == 0x7F { continue }
            if out.unicodeScalars.count >= 48 { break }
            out.unicodeScalars.append(scalar)
        }
        let trimmed = out.trimmingCharacters(in: .whitespacesAndNewlines)
        return trimmed.isEmpty ? "Moonreel 设备" : trimmed
    }

    /// 本进程公告指纹（仅用于过滤自己发出的 UDP 广播，不是安全标识）
    static func localFingerprint() -> String {
        let seed = "moonreel-lan|" + ProcessInfo.processInfo.hostName
        return String(VGSyncCrypto.sha256Hex(Data(seed.utf8)).prefix(8))
    }

    static func announceData(deviceName: String, port: UInt16 = VGSyncLANProtocol.defaultPort) -> Data? {
        let device = VGSyncLANAnnounce(app: "moonreel", v: 1, proto: VGSyncLANProtocol.name, name: sanitizedDeviceName(deviceName), port: Int(port), fp: localFingerprint())
        return try? VGSyncLANBeacon.encode(device)
    }

    /// 把对端的 err 帧映射为中文错误（不含任何口令/密钥）
    static func error(from header: VGSyncLANHeader) -> VGSyncError {
        let code = header.code ?? ""
        let detail = header.msg ?? ""
        switch code {
        case "auth": return VGSyncError.message("局域网会话确认失败：两端同步口令不一致（或对端不是 Moonreel）。")
        case "notfound": return VGSyncError.message("局域网对端上找不到该文件。")
        case "toobig": return VGSyncError.message("文件超过局域网直连上限（" + String(maxObjectBytes / (1024 * 1024)) + " MB）。")
        case "digest": return VGSyncError.message("局域网传输校验失败：密文被改动、损坏或分块不完整，已拒绝。")
        case "proto": return VGSyncError.message("局域网对端协议版本不一致：请把两台设备升级到同一版本。")
        case "io": return VGSyncError.message("局域网对端读写密文文件失败。")
        case "badreq": return VGSyncError.message("局域网对端拒绝了请求（请求格式无效）。")
        default:
            var text = "局域网对端返回错误"
            if !code.isEmpty { text += "（" + code + "）" }
            if !detail.isEmpty { text += "：" + detail }
            return VGSyncError.message(text)
        }
    }

    static func unexpected(_ type: String) -> VGSyncError {
        return VGSyncError.message("局域网对端返回了意外响应（" + type + "）。")
    }

    static func describeNetwork(_ error: NWError) -> String {
        switch error {
        case .posix(let code):
            switch code {
            case .ECONNREFUSED: return "对端拒绝连接（端口未在监听）"
            case .ETIMEDOUT: return "连接超时"
            case .ENETUNREACH, .EHOSTUNREACH: return "网络不可达（不在同一局域网？）"
            case .ECONNRESET, .EPIPE: return "连接被对端重置"
            case .EACCES, .EPERM: return "系统拒绝了本地网络访问（请在系统设置里允许 Moonreel 使用本地网络）"
            default: return "网络错误（" + String(code.rawValue) + "）"
            }
        case .dns:
            return "域名解析失败"
        case .tls:
            return "TLS 错误"
        default:
            return error.localizedDescription
        }
    }
}

struct VGSyncLANHeader: Codable {
    var t: String
    var proto: String?
    var nonce: String?
    var proof: String?
    var device: String?
    var remotePath: String?
    var name: String?
    var bytes: Int?
    var chunks: Int?
    var sha256: String?
    var mtime: Double?
    var i: Int?
    var code: String?
    var msg: String?

    init(t: String, proto: String? = nil, nonce: String? = nil, proof: String? = nil, device: String? = nil,
         remotePath: String? = nil, name: String? = nil, bytes: Int? = nil, chunks: Int? = nil, sha256: String? = nil,
         mtime: Double? = nil, i: Int? = nil, code: String? = nil, msg: String? = nil) {
        self.t = t
        self.proto = proto
        self.nonce = nonce
        self.proof = proof
        self.device = device
        self.remotePath = remotePath
        self.name = name
        self.bytes = bytes
        self.chunks = chunks
        self.sha256 = sha256
        self.mtime = mtime
        self.i = i
        self.code = code
        self.msg = msg
    }
}

struct VGSyncLANFrame {
    let header: VGSyncLANHeader
    let payload: Data
}

struct VGSyncLANAnnounce: Codable, Equatable {
    var app: String
    var v: Int
    var proto: String
    var name: String
    var port: Int
    var fp: String
}

struct VGSyncLANListItem: Codable {
    var name: String
    var bytes: Int
    var mtime: Double?
}

enum VGSyncLANHandshake {
    static let nonceBytes = 16
    static let nonceHexLength = 32
    static let digestHexLength = 64

    static func isLowerHex(_ s: String) -> Bool {
        if s.isEmpty { return false }
        for scalar in s.unicodeScalars {
            let v = scalar.value
            if !((v >= 48 && v <= 57) || (v >= 97 && v <= 102)) { return false }
        }
        return true
    }

    static func isNonce(_ s: String) -> Bool { return s.count == nonceHexLength && isLowerHex(s) }
    static func isDigest(_ s: String) -> Bool { return s.count == digestHexLength && isLowerHex(s) }

    static func constantTimeEquals(_ a: String, _ b: String) -> Bool {
        let x = Array(a.utf8)
        let y = Array(b.utf8)
        if x.count != y.count { return false }
        var diff: UInt8 = 0
        for idx in 0..<x.count { diff |= x[idx] ^ y[idx] }
        return diff == 0
    }

    static func randomNonce() -> String {
        return VGSyncCrypto.hex(VGSyncCrypto.randomBytes(nonceBytes))
    }

    static func confirmKey(passphrase: String, serverNonce: String, iterations: Int) -> Data {
        let salt = Data(("moonreel-lan-auth-v1|" + serverNonce).utf8)
        return VGSyncCrypto.pbkdf2(password: VGSyncCrypto.normalizePassword(passphrase), salt: salt, iterations: iterations)
    }

    static func clientProof(passphrase: String, serverNonce: String, clientNonce: String, iterations: Int = VGSyncLANProtocol.confirmIterations) -> String {
        let key = confirmKey(passphrase: passphrase, serverNonce: serverNonce, iterations: iterations)
        let message = Data(("moonreel.lan.client|" + VGSyncLANProtocol.name + "|" + serverNonce + "|" + clientNonce).utf8)
        return VGSyncCrypto.hex(VGS3Signer.hmacData(key: key, message: message))
    }

    static func hostProof(passphrase: String, serverNonce: String, clientNonce: String, iterations: Int = VGSyncLANProtocol.confirmIterations) -> String {
        let key = confirmKey(passphrase: passphrase, serverNonce: serverNonce, iterations: iterations)
        let message = Data(("moonreel.lan.host|" + VGSyncLANProtocol.name + "|" + serverNonce + "|" + clientNonce).utf8)
        return VGSyncCrypto.hex(VGS3Signer.hmacData(key: key, message: message))
    }
}

enum VGSyncLANBeacon {
    static func isValidDeviceName(_ s: String) -> Bool {
        if s.isEmpty || s.count > 48 { return false }
        for scalar in s.unicodeScalars {
            if scalar.value < 0x20 || scalar.value == 0x7F { return false }
        }
        return true
    }

    static func encode(_ announce: VGSyncLANAnnounce) throws -> Data {
        guard announce.app == "moonreel", announce.v == 1, announce.proto == VGSyncLANProtocol.name else {
            throw VGSyncError.message("局域网公告字段无效。")
        }
        guard isValidDeviceName(announce.name) else { throw VGSyncError.message("局域网公告设备名无效（1–48 个可见字符）。") }
        guard announce.port > 0 && announce.port <= 65535 else { throw VGSyncError.message("局域网公告端口无效。") }
        guard announce.fp.count == 8, VGSyncLANHandshake.isLowerHex(announce.fp) else { throw VGSyncError.message("局域网公告指纹无效。") }
        let enc = JSONEncoder()
        enc.outputFormatting = [.sortedKeys]
        guard let json = try? enc.encode(announce) else { throw VGSyncError.message("局域网公告编码失败。") }
        var out = Data(VGSyncLANProtocol.beaconMagic.utf8)
        out.append(json)
        guard out.count <= VGSyncLANProtocol.maxAnnounceBytes else { throw VGSyncError.message("局域网公告过长。") }
        return out
    }

    static func decode(_ data: Data) -> VGSyncLANAnnounce? {
        if data.isEmpty || data.count > VGSyncLANProtocol.maxAnnounceBytes { return nil }
        let magic = Data(VGSyncLANProtocol.beaconMagic.utf8)
        guard data.count > magic.count, data.prefix(magic.count) == magic else { return nil }
        let body = Data(data.dropFirst(magic.count))
        guard let announce = try? JSONDecoder().decode(VGSyncLANAnnounce.self, from: body) else { return nil }
        guard announce.app == "moonreel", announce.v == 1, announce.proto == VGSyncLANProtocol.name, isValidDeviceName(announce.name),
              announce.port > 0, announce.port <= 65535, announce.fp.count == 8, VGSyncLANHandshake.isLowerHex(announce.fp) else { return nil }
        return announce
    }
}

enum VGSyncLANCodec {
    static func be32(_ value: Int) -> Data {
        var v = UInt32(truncatingIfNeeded: value).bigEndian
        return withUnsafeBytes(of: &v) { Data($0) }
    }

    static func readBE32(_ data: Data) -> Int {
        var v: UInt32 = 0
        for b in data.prefix(4) { v = (v << 8) | UInt32(b) }
        return Int(v)
    }

    static func encodeHeader(_ header: VGSyncLANHeader) throws -> Data {
        let enc = JSONEncoder()
        enc.outputFormatting = [.sortedKeys]
        guard let bytes = try? enc.encode(header) else { throw VGSyncError.message("局域网帧头编码失败。") }
        guard bytes.count > 0, bytes.count <= VGSyncLANProtocol.maxHeaderBytes else { throw VGSyncError.message("局域网帧头过长。") }
        return bytes
    }

    static func encodeFrame(header: VGSyncLANHeader, payload: Data = Data()) throws -> Data {
        let headerBytes = try encodeHeader(header)
        guard payload.count <= VGSyncLANProtocol.maxFramePayloadBytes else { throw VGSyncError.message("局域网帧载荷过大。") }
        var out = Data()
        out.append(be32(headerBytes.count))
        out.append(headerBytes)
        out.append(be32(payload.count))
        out.append(payload)
        return out
    }

    static func decodeHeader(_ bytes: Data) throws -> VGSyncLANHeader {
        guard bytes.count > 0, bytes.count <= VGSyncLANProtocol.maxHeaderBytes else { throw VGSyncError.message("局域网帧头长度无效。") }
        guard let header = try? JSONDecoder().decode(VGSyncLANHeader.self, from: bytes) else { throw VGSyncError.message("局域网帧头无法解析。") }
        guard !header.t.isEmpty, header.t.count <= 16 else { throw VGSyncError.message("局域网帧类型无效。") }
        return header
    }

    static func chunkCount(totalBytes: Int, chunkSize: Int = VGSyncLANProtocol.chunkSize) -> Int {
        if totalBytes <= 0 || chunkSize <= 0 { return 0 }
        return (totalBytes + chunkSize - 1) / chunkSize
    }

    static func chunk(_ payload: Data, chunkSize: Int = VGSyncLANProtocol.chunkSize) -> [Data] {
        if payload.isEmpty || chunkSize <= 0 { return [] }
        var out: [Data] = []
        var offset = payload.startIndex
        while offset < payload.endIndex {
            let end = payload.index(offset, offsetBy: chunkSize, limitedBy: payload.endIndex) ?? payload.endIndex
            out.append(Data(payload[offset..<end]))
            offset = end
        }
        return out
    }

    /// 重组并校验：块数/每块长度/总长度/SHA-256 任一不符即抛错（对端发来的 .mrsync 密文在落盘/导入前必过这一关）
    static func reassemble(_ chunks: [Data], expectedChunks: Int, expectedBytes: Int, expectedSHA256: String,
                           maxBytes: Int = VGSyncLANProtocol.maxObjectBytes, chunkSize: Int = VGSyncLANProtocol.chunkSize) throws -> Data {
        guard chunkSize > 0, expectedBytes >= 0, expectedBytes <= maxBytes else {
            throw VGSyncError.message("局域网传输超出大小上限（" + String(maxBytes / (1024 * 1024)) + " MB）。")
        }
        guard expectedChunks >= 0, expectedChunks == chunkCount(totalBytes: expectedBytes, chunkSize: chunkSize), chunks.count == expectedChunks else {
            throw VGSyncError.message("局域网分块数量不一致，已拒绝。")
        }
        var out = Data()
        for (idx, part) in chunks.enumerated() {
            let want = idx == expectedChunks - 1 ? expectedBytes - chunkSize * (expectedChunks - 1) : chunkSize
            guard part.count == want else { throw VGSyncError.message("局域网分块大小不符，已拒绝。") }
            out.append(part)
        }
        guard out.count == expectedBytes else { throw VGSyncError.message("局域网分块总长度不符，已拒绝。") }
        guard VGSyncLANHandshake.constantTimeEquals(VGSyncCrypto.sha256Hex(out), expectedSHA256) else {
            throw VGSyncError.message("局域网传输校验失败：密文被改动、损坏或分块不完整，已拒绝。")
        }
        return out
    }
}

enum VGSyncLANTargetSpec: Equatable {
    case hostPort(String, UInt16)
    case bonjour(String)
}

enum VGSyncLANTarget {
    case hostPort(String, UInt16)
    case service(NWEndpoint)
}

struct VGSyncLANPeer {
    let name: String
    let host: String
    let port: UInt16
    let via: String
    let target: VGSyncLANTarget

    /// 可写进「局域网对端」配置框的文本：Bonjour 对端 → bonjour:<名称>；UDP 公告对端 → 主机:端口（IPv6 加方括号）
    var endpointText: String {
        switch target {
        case .hostPort(let host, let port):
            let shown = host.contains(":") ? "[" + host + "]" : host
            return shown + ":" + String(port)
        case .service:
            return "bonjour:" + name
        }
    }
}

/// 阻塞式 TCP 链路：NWConnection 回调在本链路私有串行队列上执行，调用线程（后台队列）用信号量同步等待。
/// 禁止在主线程调用（VGSyncEngine 的调用全部来自 SaveSyncView 的 DispatchQueue.global）。
final class VGSyncLANLink {
    let connection: NWConnection
    let queue: DispatchQueue
    private var buffer = Data()
    private var closed = false

    init(connection: NWConnection, queue: DispatchQueue) {
        self.connection = connection
        self.queue = queue
    }

    func start(timeout: TimeInterval) throws {
        let waiter = VGSyncLANWaiter()
        connection.stateUpdateHandler = { state in
            switch state {
            case .ready:
                // R12-23：若此前经过 .waiting(err) 又转为 .ready，清除等待期错误，否则下面 `if let err = waiter.error` 会误判失败
                waiter.error = nil
                waiter.ready = true
                waiter.semaphore.signal()
            case .failed(let err):
                waiter.error = err
                waiter.semaphore.signal()
            case .waiting(let err):
                // 同网直连时 .waiting 多为确定性失败（ECONNREFUSED / ENETUNREACH / 本地网络未授权）：立即带错误返回，不等 8 s 超时
                waiter.error = err
                waiter.semaphore.signal()
            case .cancelled:
                waiter.semaphore.signal()
            default:
                break
            }
        }
        connection.start(queue: queue)
        if waiter.semaphore.wait(timeout: .now() + timeout) == .timedOut {
            connection.cancel()
            throw VGSyncError.message("连接局域网对端超时：请确认两台设备在同一 Wi-Fi、对端已开启局域网主机，且系统已允许 Moonreel 使用本地网络。")
        }
        if let err = waiter.error {
            connection.cancel()
            throw VGSyncError.message("无法连接局域网对端：" + VGSyncLANProtocol.describeNetwork(err) + "。")
        }
        guard waiter.ready else { throw VGSyncError.message("局域网连接未能建立。") }
    }

    private func sendRaw(_ data: Data, timeout: TimeInterval) throws {
        let waiter = VGSyncLANWaiter()
        connection.send(content: data, contentContext: .defaultMessage, isComplete: true, completion: .contentProcessed { err in
            waiter.error = err
            waiter.semaphore.signal()
        })
        if waiter.semaphore.wait(timeout: .now() + timeout) == .timedOut {
            throw VGSyncError.message("向局域网对端发送数据超时。")
        }
        if let err = waiter.error {
            throw VGSyncError.message("向局域网对端发送数据失败：" + VGSyncLANProtocol.describeNetwork(err) + "。")
        }
    }

    private func receiveSome(timeout: TimeInterval) throws -> Data {
        let waiter = VGSyncLANWaiter()
        connection.receive(minimumIncompleteLength: 1, maximumLength: 65_536) { data, _, isComplete, err in
            waiter.data = data
            waiter.complete = isComplete
            waiter.error = err
            waiter.semaphore.signal()
        }
        if waiter.semaphore.wait(timeout: .now() + timeout) == .timedOut {
            throw VGSyncError.message("等待局域网对端响应超时。")
        }
        if let d = waiter.data, !d.isEmpty { return d }
        if let err = waiter.error { throw VGSyncError.message("接收局域网对端数据失败：" + VGSyncLANProtocol.describeNetwork(err) + "。") }
        if waiter.complete { throw VGSyncError.message("局域网对端已关闭连接。") }
        return Data()
    }

    private func fill(atLeast count: Int, timeout: TimeInterval) throws {
        let deadline = Date().addingTimeInterval(timeout)
        while buffer.count < count {
            let remain = deadline.timeIntervalSinceNow
            if remain <= 0 { throw VGSyncError.message("等待局域网对端数据超时。") }
            let piece = try receiveSome(timeout: min(remain, 5))
            if !piece.isEmpty { buffer.append(piece) }
        }
    }

    private func take(_ count: Int) -> Data {
        let out = Data(buffer.prefix(count))
        buffer.removeFirst(count)
        return out
    }

    func readFrame(timeout: TimeInterval = VGSyncLANProtocol.ioTimeout) throws -> VGSyncLANFrame {
        try fill(atLeast: 4, timeout: timeout)
        let headerLen = VGSyncLANCodec.readBE32(take(4))
        guard headerLen > 0, headerLen <= VGSyncLANProtocol.maxHeaderBytes else {
            throw VGSyncError.message("局域网帧头长度无效。")
        }
        try fill(atLeast: headerLen + 4, timeout: timeout)
        let headerBytes = take(headerLen)
        let payloadLen = VGSyncLANCodec.readBE32(take(4))
        guard payloadLen >= 0, payloadLen <= VGSyncLANProtocol.maxFramePayloadBytes else {
            throw VGSyncError.message("局域网帧载荷过大。")
        }
        var payload = Data()
        if payloadLen > 0 {
            try fill(atLeast: payloadLen, timeout: timeout)
            payload = take(payloadLen)
        }
        let header = try VGSyncLANCodec.decodeHeader(headerBytes)
        return VGSyncLANFrame(header: header, payload: payload)
    }

    func sendFrame(_ header: VGSyncLANHeader, payload: Data = Data(), timeout: TimeInterval = VGSyncLANProtocol.ioTimeout) throws {
        let bytes = try VGSyncLANCodec.encodeFrame(header: header, payload: payload)
        try sendRaw(bytes, timeout: timeout)
    }

    func sendDataFrames(_ chunks: [Data], timeout: TimeInterval = VGSyncLANProtocol.ioTimeout) throws {
        for (idx, part) in chunks.enumerated() {
            try sendFrame(VGSyncLANHeader(t: "data", i: idx), payload: part, timeout: timeout)
        }
        try sendFrame(VGSyncLANHeader(t: "end"), timeout: timeout)
    }

    func readDataFrames(expectedBytes: Int, expectedChunks: Int, expectedSHA256: String, timeout: TimeInterval = VGSyncLANProtocol.ioTimeout) throws -> Data {
        guard expectedBytes >= 0, expectedBytes <= VGSyncLANProtocol.maxObjectBytes else {
            throw VGSyncError.message("局域网传输超出大小上限（" + String(VGSyncLANProtocol.maxObjectBytes / (1024 * 1024)) + " MB）。")
        }
        guard expectedChunks >= 0, expectedChunks == VGSyncLANCodec.chunkCount(totalBytes: expectedBytes) else {
            throw VGSyncError.message("局域网分块数量不一致，已拒绝。")
        }
        var parts: [Data] = []
        for idx in 0..<expectedChunks {
            let frame = try readFrame(timeout: timeout)
            if frame.header.t == "err" { throw VGSyncLANProtocol.error(from: frame.header) }
            guard frame.header.t == "data", frame.header.i == idx, frame.payload.count <= VGSyncLANProtocol.chunkSize else {
                throw VGSyncError.message("局域网分块序号或大小无效，已拒绝。")
            }
            parts.append(frame.payload)
        }
        let end = try readFrame(timeout: timeout)
        if end.header.t == "err" { throw VGSyncLANProtocol.error(from: end.header) }
        guard end.header.t == "end" else { throw VGSyncError.message("局域网分块序列未正常结束。") }
        return try VGSyncLANCodec.reassemble(parts, expectedChunks: expectedChunks, expectedBytes: expectedBytes, expectedSHA256: expectedSHA256)
    }

    /// 客户端握手：读 challenge → 发 auth{clientNonce, clientProof} → 校验 auth-ok{hostProof}。口令不发送。
    func performClientHandshake(passphrase: String, deviceName: String) throws {
        let challenge = try readFrame(timeout: VGSyncLANProtocol.handshakeTimeout)
        if challenge.header.t == "err" { throw VGSyncLANProtocol.error(from: challenge.header) }
        guard challenge.header.t == "challenge" else {
            throw VGSyncError.message("局域网握手失败：对端不是 Moonreel 局域网主机（或版本不一致）。")
        }
        guard challenge.header.proto == VGSyncLANProtocol.name else {
            throw VGSyncError.message("局域网对端协议版本不一致（" + (challenge.header.proto ?? "未知") + "）：请把两台设备升级到同一版本。")
        }
        guard let serverNonce = challenge.header.nonce, VGSyncLANHandshake.isNonce(serverNonce) else {
            throw VGSyncError.message("局域网握手失败：挑战值无效。")
        }
        let clientNonce = VGSyncLANHandshake.randomNonce()
        let proof = VGSyncLANHandshake.clientProof(passphrase: passphrase, serverNonce: serverNonce, clientNonce: clientNonce)
        try sendFrame(VGSyncLANHeader(t: "auth", proto: VGSyncLANProtocol.name, nonce: clientNonce, proof: proof, device: deviceName), timeout: VGSyncLANProtocol.handshakeTimeout)
        let reply = try readFrame(timeout: VGSyncLANProtocol.handshakeTimeout)
        if reply.header.t == "err" { throw VGSyncLANProtocol.error(from: reply.header) }
        let expected = VGSyncLANHandshake.hostProof(passphrase: passphrase, serverNonce: serverNonce, clientNonce: clientNonce)
        guard reply.header.t == "auth-ok", let hostProofValue = reply.header.proof, VGSyncLANHandshake.constantTimeEquals(hostProofValue, expected) else {
            throw VGSyncError.message("局域网会话确认失败：对端未能证明它持有同一同步口令。")
        }
    }

    func close() {
        if closed { return }
        closed = true
        connection.stateUpdateHandler = nil
        connection.cancel()
    }
}

enum VGSyncLANClient {
    static func open(target: VGSyncLANTarget, passphrase: String, deviceName: String? = nil, connectTimeout: TimeInterval = VGSyncLANProtocol.connectTimeout) throws -> VGSyncLANLink {
        let queue = DispatchQueue(label: "com.moonreel.lan.client." + UUID().uuidString)
        let connection: NWConnection
        switch target {
        case .hostPort(let host, let port):
            guard let nwPort = NWEndpoint.Port(rawValue: port) else { throw VGSyncError.message("局域网端口无效。") }
            connection = NWConnection(host: NWEndpoint.Host(host), port: nwPort, using: NWParameters.tcp)
        case .service(let endpoint):
            connection = NWConnection(to: endpoint, using: NWParameters.tcp)
        }
        let link = VGSyncLANLink(connection: connection, queue: queue)
        try link.start(timeout: connectTimeout)
        do {
            let name = VGSyncLANProtocol.sanitizedDeviceName(deviceName ?? ProcessInfo.processInfo.hostName)
            try link.performClientHandshake(passphrase: passphrase, deviceName: name)
        } catch {
            link.close()
            throw error
        }
        return link
    }
}

enum VGSyncLANDiscovery {
    /// Bonjour 浏览（主通道）：阻塞 timeout 秒后返回去重排序的对端
    static func browse(timeout: TimeInterval = VGSyncLANProtocol.discoveryTimeout) -> [VGSyncLANPeer] {
        let queue = DispatchQueue(label: "com.moonreel.lan.browse")
        let browser = NWBrowser(for: .bonjour(type: VGSyncLANProtocol.serviceType, domain: nil), using: NWParameters.tcp)
        let lock = NSLock()
        var found: [String: VGSyncLANPeer] = [:]
        browser.browseResultsChangedHandler = { results, _ in
            var next: [String: VGSyncLANPeer] = [:]
            for result in results {
                if case let .service(name: serviceName, type: _, domain: _, interface: _) = result.endpoint {
                    let display = VGSyncLANProtocol.sanitizedDeviceName(serviceName)
                    next[serviceName] = VGSyncLANPeer(name: display, host: "bonjour:" + serviceName, port: VGSyncLANProtocol.defaultPort, via: "bonjour", target: .service(result.endpoint))
                }
            }
            lock.lock()
            found = next
            lock.unlock()
        }
        browser.start(queue: queue)
        Thread.sleep(forTimeInterval: max(0.2, timeout))
        browser.cancel()
        lock.lock()
        let out = Array(found.values).sorted { $0.name < $1.name }
        lock.unlock()
        return out
    }

    /// UDP 广播公告（回退通道）：向 255.255.255.255:47823 广播本机公告并监听同端口公告；收不到不影响 Bonjour 主通道
    static func beaconDiscovery(timeout: TimeInterval = 2, deviceName: String? = nil, port: UInt16 = VGSyncLANProtocol.defaultPort) -> [VGSyncLANPeer] {
        guard let listenPort = NWEndpoint.Port(rawValue: VGSyncLANProtocol.beaconPort) else { return [] }
        let queue = DispatchQueue(label: "com.moonreel.lan.beacon")
        let recvParams = NWParameters.udp
        recvParams.allowLocalEndpointReuse = true
        guard let listener = try? NWListener(using: recvParams, on: listenPort) else { return [] }
        let lock = NSLock()
        var found: [String: VGSyncLANPeer] = [:]
        let ownFingerprint = VGSyncLANProtocol.localFingerprint()
        listener.newConnectionHandler = { conn in
            conn.start(queue: queue)
            VGSyncLANDiscovery.receiveBeacons(on: conn, ownFingerprint: ownFingerprint) { peer in
                lock.lock()
                found[peer.endpointText] = peer
                lock.unlock()
            }
        }
        listener.start(queue: queue)
        let name = deviceName ?? ProcessInfo.processInfo.hostName
        if let beacon = VGSyncLANProtocol.announceData(deviceName: name, port: port) {
            let sender = NWConnection(host: NWEndpoint.Host("255.255.255.255"), port: listenPort, using: NWParameters.udp)
            sender.stateUpdateHandler = { state in
                switch state {
                case .ready:
                    sender.send(content: beacon, contentContext: .defaultMessage, isComplete: true, completion: .contentProcessed { _ in
                        sender.stateUpdateHandler = nil
                        sender.cancel()
                    })
                case .failed:
                    sender.stateUpdateHandler = nil
                    sender.cancel()
                default:
                    break
                }
            }
            sender.start(queue: queue)
        }
        Thread.sleep(forTimeInterval: max(0.3, timeout))
        listener.newConnectionHandler = nil
        listener.cancel()
        lock.lock()
        let out = Array(found.values).sorted { $0.name < $1.name }
        lock.unlock()
        return out
    }

    /// 发现对端：先 Bonjour（timeout 秒），再 UDP 公告（≤2 秒），按 endpointText 去重
    static func discover(timeout: TimeInterval = VGSyncLANProtocol.discoveryTimeout, deviceName: String? = nil) -> [VGSyncLANPeer] {
        var out: [VGSyncLANPeer] = []
        var seen = Set<String>()
        for peer in browse(timeout: timeout) where seen.insert(peer.endpointText).inserted {
            out.append(peer)
        }
        let beaconTimeout = min(max(timeout, 0.3), 2.0)
        for peer in beaconDiscovery(timeout: beaconTimeout, deviceName: deviceName) where seen.insert(peer.endpointText).inserted {
            out.append(peer)
        }
        return out
    }

    private static func receiveBeacons(on conn: NWConnection, ownFingerprint: String, onPeer: @escaping (VGSyncLANPeer) -> Void) {
        conn.receiveMessage { data, _, _, error in
            if let data = data, let announce = VGSyncLANBeacon.decode(data), announce.fp != ownFingerprint {
                let host = ipv4Host(of: conn.endpoint)
                let name = VGSyncLANProtocol.sanitizedDeviceName(announce.name)
                let port = UInt16(announce.port) ?? VGSyncLANProtocol.defaultPort
                if !host.isEmpty {
                    onPeer(VGSyncLANPeer(name: name, host: host, port: port, via: "udp", target: .hostPort(host, port)))
                }
            }
            if error == nil {
                VGSyncLANDiscovery.receiveBeacons(on: conn, ownFingerprint: ownFingerprint, onPeer: onPeer)
            }
        }
    }

    /// 从对端端点取 IPv4 文本（IPv6 由 Bonjour 主通道覆盖；UDP 公告只用于 IPv4 局域网）
    private static func ipv4Host(of endpoint: NWEndpoint) -> String {
        guard case let .hostPort(endpointHost, _) = endpoint else { return "" }
        switch endpointHost {
        case .ipv4(let addr):
            let raw = [UInt8](addr.rawValue)
            if raw.count == 4 { return "\(raw[0]).\(raw[1]).\(raw[2]).\(raw[3])" }
            return ""
        case .ipv6(let addr):
            let bytes = [UInt8](addr.rawValue)
            if bytes.count != 16 { return "" }
            var groups: [String] = []
            var idx = 0
            while idx < 16 {
                let group = (Int(bytes[idx]) << 8) | Int(bytes[idx + 1])
                groups.append(String(group, radix: 16))
                idx += 2
            }
            return groups.joined(separator: ":")
        case .name(let name, _):
            return name
        @unknown default:
            return ""
        }
    }
}

private final class VGSyncLANPutBuffer {
    let remotePath: String
    let name: String
    let bytes: Int
    let chunks: Int
    let sha256: String
    var received: [Data] = []

    init(remotePath: String, name: String, bytes: Int, chunks: Int, sha256: String) {
        self.remotePath = remotePath
        self.name = name
        self.bytes = bytes
        self.chunks = chunks
        self.sha256 = sha256
    }
}

/// 局域网主机：只在本机 Documents/SyncMirror/LANShare/<远程路径>/ 暂存对端上传的 .mrsync 密文；由用户在同步页手动开启/关闭。
final class VGSyncLANHost {
    static let shared = VGSyncLANHost()

    static var defaultShareRoot: URL {
        return VGSyncLocalFolderProvider.defaultMirrorRoot.appendingPathComponent("LANShare", isDirectory: true)
    }

    private let queue = DispatchQueue(label: "com.moonreel.lan.host")
    private var listener: NWListener?
    private var sessions: [ObjectIdentifier: VGSyncLANHostSession] = [:]
    private(set) var running = false
    private(set) var passphrase = ""
    private(set) var deviceName = ""
    private(set) var port: UInt16 = VGSyncLANProtocol.defaultPort
    let shareRoot: URL = VGSyncLANHost.defaultShareRoot

    private init() {}

    func start(passphrase: String, deviceName: String, port: UInt16 = VGSyncLANProtocol.defaultPort) throws {
        guard !passphrase.isEmpty else {
            throw VGSyncError.message("请先输入同步口令（两端必须相同），再开启局域网主机。")
        }
        guard let nwPort = NWEndpoint.Port(rawValue: port) else { throw VGSyncError.message("局域网端口无效。") }
        stop()
        let name = VGSyncLANProtocol.sanitizedDeviceName(deviceName)
        do {
            try FileManager.default.createDirectory(at: shareRoot, withIntermediateDirectories: true)
        } catch {
            throw VGSyncError.message("无法创建局域网共享目录：" + error.localizedDescription)
        }
        let params = NWParameters.tcp
        params.allowLocalEndpointReuse = true
        let next: NWListener
        do {
            next = try NWListener(using: params, on: nwPort)
        } catch {
            throw VGSyncError.message("无法开启局域网主机（端口 " + String(port) + " 可能被占用）：" + error.localizedDescription)
        }
        next.service = NWListener.Service(name: name, type: VGSyncLANProtocol.serviceType, domain: nil, txtRecord: nil)
        let waiter = VGSyncLANWaiter()
        next.stateUpdateHandler = { state in
            switch state {
            case .ready:
                waiter.ready = true
                waiter.semaphore.signal()
            case .failed(let err):
                waiter.error = err
                waiter.semaphore.signal()
            default:
                break
            }
        }
        next.newConnectionHandler = { [weak self] conn in
            guard let self = self else { conn.cancel(); return }
            self.queue.async { self.accept(conn) }
        }
        queue.sync {
            self.passphrase = passphrase
            self.deviceName = name
            self.port = port
            self.running = true
            self.listener = next
        }
        next.start(queue: queue)
        if waiter.semaphore.wait(timeout: .now() + 8) == .timedOut {
            stop()
            throw VGSyncError.message("局域网主机启动超时（端口 " + String(port) + " 可能被占用，或系统未允许本地网络）。")
        }
        if let err = waiter.error {
            stop()
            throw VGSyncError.message("局域网主机启动失败：" + VGSyncLANProtocol.describeNetwork(err) + "。")
        }
        VGLog.write("save.sync.lan.host start port=\(port) name=\(name)")
    }

    func stop() {
        queue.sync {
            if let current = self.listener {
                current.stateUpdateHandler = nil
                current.newConnectionHandler = nil
                current.cancel()
            }
            self.listener = nil
            for (_, session) in self.sessions { session.forceClose() }
            self.sessions.removeAll()
            let wasRunning = self.running
            self.running = false
            self.passphrase = ""
            if wasRunning { VGLog.write("save.sync.lan.host stop") }
        }
    }

    fileprivate func accept(_ conn: NWConnection) {
        guard running, !passphrase.isEmpty else { conn.cancel(); return }
        let session = VGSyncLANHostSession(connection: conn, host: self, queue: queue, root: shareRoot)
        sessions[ObjectIdentifier(session)] = session
        session.start()
    }

    fileprivate func sessionClosed(_ session: VGSyncLANHostSession) {
        sessions.removeValue(forKey: ObjectIdentifier(session))
    }
}

final class VGSyncLANHostSession {
    private enum Stage {
        case awaitingAuth
        case ready
        case awaitingPut(VGSyncLANPutBuffer)
    }

    private let connection: NWConnection
    private weak var host: VGSyncLANHost?
    private let queue: DispatchQueue
    private let root: URL
    private let serverNonce: String
    private var stage: Stage = .awaitingAuth
    private var buffer = Data()
    private var closed = false

    init(connection: NWConnection, host: VGSyncLANHost, queue: DispatchQueue, root: URL) {
        self.connection = connection
        self.host = host
        self.queue = queue
        self.root = root
        self.serverNonce = VGSyncLANHandshake.randomNonce()
    }

    func start() {
        connection.stateUpdateHandler = { [weak self] state in
            switch state {
            case .failed, .cancelled:
                self?.finish()
            default:
                break
            }
        }
        connection.start(queue: queue)
        let hostName = host?.deviceName ?? "Moonreel 设备"
        send(VGSyncLANHeader(t: "challenge", proto: VGSyncLANProtocol.name, nonce: serverNonce, device: hostName))
        receiveNext()
    }

    func forceClose() {
        if closed { return }
        closed = true
        connection.stateUpdateHandler = nil
        connection.cancel()
    }

    private func receiveNext() {
        if closed { return }
        connection.receive(minimumIncompleteLength: 1, maximumLength: 65_536) { [weak self] data, _, isComplete, _ in
            guard let self = self else { return }
            if let data = data, !data.isEmpty {
                self.buffer.append(data)
            } else if isComplete {
                self.finish()
                return
            }
            self.drainFrames()
        }
    }

    private func drainFrames() {
        while !closed {
            guard let frame = takeFrame() else { break }
            if closed { return }
            handle(frame)
        }
        if !closed { receiveNext() }
    }

    private func takeFrame() -> VGSyncLANFrame? {
        if buffer.count < 4 { return nil }
        let headerLen = VGSyncLANCodec.readBE32(buffer.prefix(4))
        if headerLen <= 0 || headerLen > VGSyncLANProtocol.maxHeaderBytes {
            fail(code: "badreq")
            return nil
        }
        if buffer.count < 4 + headerLen + 4 { return nil }
        let headerBytes = Data(buffer.dropFirst(4).prefix(headerLen))
        let payloadLen = VGSyncLANCodec.readBE32(buffer.dropFirst(4 + headerLen).prefix(4))
        if payloadLen < 0 || payloadLen > VGSyncLANProtocol.maxFramePayloadBytes {
            fail(code: "badreq")
            return nil
        }
        let total = 4 + headerLen + 4 + payloadLen
        if buffer.count < total { return nil }
        let payload = payloadLen > 0 ? Data(buffer.dropFirst(4 + headerLen + 4).prefix(payloadLen)) : Data()
        buffer = Data(buffer.dropFirst(total))
        guard let header = try? VGSyncLANCodec.decodeHeader(headerBytes) else {
            fail(code: "badreq")
            return nil
        }
        return VGSyncLANFrame(header: header, payload: payload)
    }

    private func handle(_ frame: VGSyncLANFrame) {
        switch stage {
        case .awaitingAuth:
            handleAuth(frame.header)
        case .ready:
            handleRequest(frame)
        case .awaitingPut(let put):
            handlePutFrame(frame, put: put)
        }
    }

    private func handleAuth(_ header: VGSyncLANHeader) {
        guard header.t == "auth" else { fail(code: "badreq"); return }
        guard header.proto == VGSyncLANProtocol.name else { fail(code: "proto"); return }
        guard let clientNonce = header.nonce, VGSyncLANHandshake.isNonce(clientNonce),
              let proof = header.proof, VGSyncLANHandshake.isDigest(proof) else { fail(code: "badreq"); return }
        guard let host = host, !host.passphrase.isEmpty else { fail(code: "auth"); return }
        let pw = host.passphrase
        let expected = VGSyncLANHandshake.clientProof(passphrase: pw, serverNonce: serverNonce, clientNonce: clientNonce)
        guard VGSyncLANHandshake.constantTimeEquals(expected, proof) else {
            VGLog.write("save.sync.lan.reject reason=auth")
            fail(code: "auth")
            return
        }
        let reply = VGSyncLANHandshake.hostProof(passphrase: pw, serverNonce: serverNonce, clientNonce: clientNonce)
        stage = .ready
        VGLog.write("save.sync.lan.host auth ok client=\(VGSyncLANProtocol.sanitizedDeviceName(header.device ?? "?"))")
        send(VGSyncLANHeader(t: "auth-ok", proto: VGSyncLANProtocol.name, proof: reply))
    }

    private func normalizeRemote(_ raw: String?) -> String? {
        guard let raw = raw, let norm = VGSyncValidation.normalizedRemotePath(raw) else { return nil }
        return norm
    }

    private func handleRequest(_ frame: VGSyncLANFrame) {
        let header = frame.header
        let store = VGSyncLocalFolderProvider(root: root)
        switch header.t {
        case "ping":
            send(VGSyncLANHeader(t: "pong", device: host?.deviceName ?? "Moonreel 设备"))
        case "list":
            guard let norm = normalizeRemote(header.remotePath) else { fail(code: "badreq"); return }
            do {
                let items = try store.list(remotePath: norm)
                let list = items.map { VGSyncLANListItem(name: $0.name, bytes: $0.byteCount, mtime: $0.modified) }
                let payload = try JSONEncoder().encode(list)
                var resp = VGSyncLANHeader(t: "list-ok")
                resp.bytes = payload.count
                resp.sha256 = VGSyncCrypto.sha256Hex(payload)
                send(resp, payload: payload)
                VGLog.write("save.sync.lan.host op=list items=\(items.count)")
            } catch {
                fail(code: "io")
            }
        case "get":
            guard let norm = normalizeRemote(header.remotePath), let name = header.name, VGSyncValidation.isValidObjectName(name) else {
                fail(code: "badreq")
                return
            }
            do {
                let data = try store.download(name: name, remotePath: norm)
                guard data.count <= VGSyncLANProtocol.maxObjectBytes else { fail(code: "toobig"); return }
                let parts = VGSyncLANCodec.chunk(data)
                var resp = VGSyncLANHeader(t: "file")
                resp.bytes = data.count
                resp.chunks = parts.count
                resp.sha256 = VGSyncCrypto.sha256Hex(data)
                send(resp)
                for (idx, part) in parts.enumerated() {
                    send(VGSyncLANHeader(t: "data", i: idx), payload: part)
                }
                send(VGSyncLANHeader(t: "end"))
                VGLog.write("save.sync.lan.host op=get name=\(name) bytes=\(data.count) chunks=\(parts.count)")
            } catch {
                fail(code: "notfound")
            }
        case "del":
            guard let norm = normalizeRemote(header.remotePath), let name = header.name, VGSyncValidation.isValidObjectName(name) else {
                fail(code: "badreq")
                return
            }
            do {
                try store.delete(name: name, remotePath: norm)
                send(VGSyncLANHeader(t: "ok"))
                VGLog.write("save.sync.lan.host op=del name=\(name)")
            } catch {
                fail(code: "io")
            }
        case "put":
            guard let norm = normalizeRemote(header.remotePath), let name = header.name, VGSyncValidation.isValidObjectName(name),
                  let bytes = header.bytes, let chunks = header.chunks, let digest = header.sha256, VGSyncLANHandshake.isDigest(digest) else {
                fail(code: "badreq")
                return
            }
            guard bytes >= 0, bytes <= VGSyncLANProtocol.maxObjectBytes else { fail(code: "toobig"); return }
            guard chunks == VGSyncLANCodec.chunkCount(totalBytes: bytes) else { fail(code: "badreq"); return }
            stage = .awaitingPut(VGSyncLANPutBuffer(remotePath: norm, name: name, bytes: bytes, chunks: chunks, sha256: digest))
        default:
            fail(code: "badreq")
        }
    }

    private func handlePutFrame(_ frame: VGSyncLANFrame, put: VGSyncLANPutBuffer) {
        let header = frame.header
        if header.t == "data" {
            guard let idx = header.i, idx == put.received.count, idx < put.chunks else {
                fail(code: "badreq")
                return
            }
            guard frame.payload.count <= VGSyncLANProtocol.chunkSize else {
                fail(code: "badreq")
                return
            }
            put.received.append(frame.payload)
            return
        }
        if header.t == "end" {
            let data: Data
            do {
                data = try VGSyncLANCodec.reassemble(put.received, expectedChunks: put.chunks, expectedBytes: put.bytes, expectedSHA256: put.sha256)
            } catch {
                fail(code: "digest")
                return
            }
            let store = VGSyncLocalFolderProvider(root: root)
            do {
                try store.upload(name: put.name, data: data, remotePath: put.remotePath)
            } catch {
                fail(code: "io")
                return
            }
            stage = .ready
            send(VGSyncLANHeader(t: "ok", bytes: data.count))
            VGLog.write("save.sync.lan.host op=put name=\(put.name) bytes=\(data.count) chunks=\(put.chunks)")
            return
        }
        fail(code: "badreq")
    }

    private func send(_ header: VGSyncLANHeader, payload: Data = Data()) {
        if closed { return }
        guard let bytes = try? VGSyncLANCodec.encodeFrame(header: header, payload: payload) else {
            finish()
            return
        }
        connection.send(content: bytes, contentContext: .defaultMessage, isComplete: true, completion: .contentProcessed { _ in })
    }

    private func fail(code: String, msg: String? = nil) {
        if closed { return }
        closed = true
        var header = VGSyncLANHeader(t: "err", code: code)
        header.msg = msg
        host?.sessionClosed(self)
        if let bytes = try? VGSyncLANCodec.encodeFrame(header: header, payload: Data()) {
            connection.send(content: bytes, contentContext: .defaultMessage, isComplete: true, completion: .contentProcessed { [weak self] _ in
                self?.connection.cancel()
            })
        } else {
            connection.cancel()
        }
    }

    private func finish() {
        if closed { return }
        closed = true
        connection.stateUpdateHandler = nil
        connection.cancel()
        host?.sessionClosed(self)
    }
}

/// 局域网直连传输（R12-19 真实实现）：发现对端（Bonjour / UDP 公告）→ TCP 47822 → challenge/auth 会话确认 → 分块收发 .mrsync 密文。
/// 只搬运 VGSyncEngine 已加密的密文；同步口令只用于会话确认，不传输、不写日志。
struct VGLANProvider: VGSyncProvider {
    let config: VGSyncConfig
    let passphrase: String

    var kind: VGSyncProviderKind { .lan }

    init(config: VGSyncConfig, passphrase: String?) throws {
        _ = try VGSyncValidation.segments(for: config.remotePath)
        guard let pw = passphrase, !pw.isEmpty else {
            throw VGSyncError.message("局域网直连需要同步口令：请先在「同步口令」里输入两端相同的口令（口令不传输，只用于会话确认）。")
        }
        let ep = config.endpoint.trimmingCharacters(in: .whitespacesAndNewlines)
        if !ep.isEmpty && VGSyncLANProtocol.parseEndpointSpec(ep) == nil {
            throw VGSyncError.message("局域网对端地址无效：请留空（自动发现第一个对端），或填「主机:端口」/「bonjour:设备名」，或点「寻找局域网对端」选中一个对端。")
        }
        self.config = config
        self.passphrase = pw
    }

    private func resolveTarget() throws -> VGSyncLANTarget {
        let ep = config.endpoint.trimmingCharacters(in: .whitespacesAndNewlines)
        if !ep.isEmpty {
            guard let spec = VGSyncLANProtocol.parseEndpointSpec(ep) else {
                throw VGSyncError.message("局域网对端地址无效：请留空自动发现，或填「主机:端口」/「bonjour:设备名」。")
            }
            switch spec {
            case .hostPort(let host, let port):
                return .hostPort(host, port)
            case .bonjour(let wanted):
                let peers = VGSyncLANDiscovery.browse(timeout: VGSyncLANProtocol.discoveryTimeout)
                if let hit = peers.first(where: { $0.name == wanted || $0.host == "bonjour:" + wanted }) {
                    return hit.target
                }
                throw VGSyncError.message("没有发现局域网对端「" + wanted + "」：请确认对端在线、已开启局域网主机且与我在同一 Wi-Fi。")
            }
        }
        let peers = VGSyncLANDiscovery.discover(timeout: VGSyncLANProtocol.discoveryTimeout)
        guard let first = peers.first else {
            throw VGSyncError.message("没有发现局域网对端：请确认对端已在本页开启「局域网主机」、两台设备在同一 Wi-Fi，或在「局域网对端」里填写「主机:端口」。")
        }
        return first.target
    }

    private func withLink<T>(_ body: (VGSyncLANLink) throws -> T) throws -> T {
        let target = try resolveTarget()
        let link = try VGSyncLANClient.open(target: target, passphrase: passphrase)
        defer { link.close() }
        return try body(link)
    }

    private func normalized(_ remotePath: String) throws -> String {
        return try VGSyncValidation.segments(for: remotePath).joined(separator: "/")
    }

    func list(remotePath: String) throws -> [VGSyncRemoteItem] {
        let norm = try normalized(remotePath)
        let items = try withLink { link -> [VGSyncRemoteItem] in
            try link.sendFrame(VGSyncLANHeader(t: "list", remotePath: norm))
            let resp = try link.readFrame(timeout: VGSyncLANProtocol.ioTimeout)
            if resp.header.t == "err" { throw VGSyncLANProtocol.error(from: resp.header) }
            guard resp.header.t == "list-ok" else { throw VGSyncLANProtocol.unexpected(resp.header.t) }
            guard resp.header.bytes == resp.payload.count, let digest = resp.header.sha256,
                  VGSyncLANHandshake.constantTimeEquals(digest, VGSyncCrypto.sha256Hex(resp.payload)) else {
                throw VGSyncError.message("局域网列表响应校验失败：数据不完整或被改动。")
            }
            guard let raw = try? JSONDecoder().decode([VGSyncLANListItem].self, from: resp.payload) else {
                throw VGSyncError.message("局域网列表响应无法解析。")
            }
            var out: [VGSyncRemoteItem] = []
            for item in raw where VGSyncValidation.isValidObjectName(item.name) && item.name.lowercased().hasSuffix("." + VGSyncEngine.fileExtension) {
                out.append(VGSyncRemoteItem(name: item.name, byteCount: max(0, item.bytes), modified: item.mtime))
            }
            out.sort { lhs, rhs in
                if (lhs.modified ?? 0) != (rhs.modified ?? 0) { return (lhs.modified ?? 0) > (rhs.modified ?? 0) }
                return lhs.name.localizedStandardCompare(rhs.name) == .orderedAscending
            }
            return out
        }
        VGLog.write("save.sync.lan.list items=\(items.count)")
        return items
    }

    func upload(name: String, data: Data, remotePath: String) throws {
        guard VGSyncValidation.isValidObjectName(name) else { throw VGSyncError.message("远程文件名无效。") }
        let norm = try normalized(remotePath)
        guard data.count <= VGSyncLANProtocol.maxObjectBytes else {
            throw VGSyncError.message("文件超过局域网直连上限（" + String(VGSyncLANProtocol.maxObjectBytes / (1024 * 1024)) + " MB）。")
        }
        let parts = VGSyncLANCodec.chunk(data)
        let digest = VGSyncCrypto.sha256Hex(data)
        try withLink { link -> Void in
            var header = VGSyncLANHeader(t: "put", remotePath: norm, name: name)
            header.bytes = data.count
            header.chunks = parts.count
            header.sha256 = digest
            try link.sendFrame(header)
            try link.sendDataFrames(parts)
            let resp = try link.readFrame(timeout: VGSyncLANProtocol.ioTimeout)
            if resp.header.t == "err" { throw VGSyncLANProtocol.error(from: resp.header) }
            guard resp.header.t == "ok" else { throw VGSyncLANProtocol.unexpected(resp.header.t) }
        }
        VGLog.write("save.sync.lan.upload name=\(name) bytes=\(data.count) chunks=\(parts.count)")
    }

    func download(name: String, remotePath: String) throws -> Data {
        guard VGSyncValidation.isValidObjectName(name) else { throw VGSyncError.message("远程文件名无效。") }
        let norm = try normalized(remotePath)
        let data = try withLink { link -> Data in
            try link.sendFrame(VGSyncLANHeader(t: "get", remotePath: norm, name: name))
            let resp = try link.readFrame(timeout: VGSyncLANProtocol.ioTimeout)
            if resp.header.t == "err" { throw VGSyncLANProtocol.error(from: resp.header) }
            guard resp.header.t == "file" else { throw VGSyncLANProtocol.unexpected(resp.header.t) }
            guard let bytes = resp.header.bytes, let chunks = resp.header.chunks, let digest = resp.header.sha256 else {
                throw VGSyncError.message("局域网下载响应缺少校验信息。")
            }
            return try link.readDataFrames(expectedBytes: bytes, expectedChunks: chunks, expectedSHA256: digest)
        }
        VGLog.write("save.sync.lan.download name=\(name) bytes=\(data.count)")
        return data
    }

    func delete(name: String, remotePath: String) throws {
        guard VGSyncValidation.isValidObjectName(name) else { throw VGSyncError.message("远程文件名无效。") }
        let norm = try normalized(remotePath)
        try withLink { link -> Void in
            try link.sendFrame(VGSyncLANHeader(t: "del", remotePath: norm, name: name))
            let resp = try link.readFrame(timeout: VGSyncLANProtocol.ioTimeout)
            if resp.header.t == "err" { throw VGSyncLANProtocol.error(from: resp.header) }
            guard resp.header.t == "ok" else { throw VGSyncLANProtocol.unexpected(resp.header.t) }
        }
    }

    /// 测试连接：发现/连接对端 → 会话确认 → ping/pong（不搬运任何存档）
    func probe() throws -> String {
        let target = try resolveTarget()
        let link = try VGSyncLANClient.open(target: target, passphrase: passphrase)
        defer { link.close() }
        try link.sendFrame(VGSyncLANHeader(t: "ping"), timeout: VGSyncLANProtocol.ioTimeout)
        let resp = try link.readFrame(timeout: VGSyncLANProtocol.ioTimeout)
        if resp.header.t == "err" { throw VGSyncLANProtocol.error(from: resp.header) }
        guard resp.header.t == "pong" else { throw VGSyncLANProtocol.unexpected(resp.header.t) }
        let device = resp.header.device ?? "局域网对端"
        return "局域网连接成功：已与「" + device + "」完成会话确认（协议 " + VGSyncLANProtocol.name + "）。"
    }
}
