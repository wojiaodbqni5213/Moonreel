// Moonreel iOS — R11-17 存档同步网络传输后端：WebDAV 与 S3 兼容存储（AWS SigV4）
// 只搬运端到端加密后的 .mrsync 密文：服务器 / 网盘只看到密文，口令与云端密钥不上传。
// 只用系统框架：Foundation（URLSession / XMLParser）+ CryptoKit + Security。不引入任何第三方库，无 GPL/AGPL/LGPL 代码。
// 安全约束：只允许 https 地址（ATS 默认拒绝明文 HTTP）；不跟随跨主机重定向；密钥只从钥匙串读取，不写日志；错误文案不含密钥。
import Foundation
import CryptoKit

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
        case .localFolder, .lan:
            break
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
