// Moonreel iOS — 错误信息中文化：core、系统层与 Swift 抛出的英文错误统一映射成用户可读的中文
// 原则：已经包含中文的文本原样返回；系统错误优先按错误域 + 错误码精确映射，其次按英文关键字兜底；
// 仍无法识别时保留原文并加中文前缀，方便在诊断日志里排查。
import Foundation

enum ChineseError {
    /// 将任意错误文本映射为中文；已经是中文的文本原样返回
    static func map(_ raw: String) -> String {
        let s = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        if s.isEmpty { return "未知错误" }
        if containsCJK(s) { return s }
        let low = s.lowercased()

        // —— 桥接层 / 引擎状态 ——
        if low.contains("engine not created") { return "游戏引擎未创建" }
        if low.contains("start unknown exception") { return "游戏启动发生未知异常" }
        if low.contains("start exception") { return "游戏启动异常：\(detail(s, marker: "start exception:"))" }
        if low.contains("start failed") { return "游戏启动失败" }
        if low.contains("step unknown exception") { return "游戏运行发生未知异常" }
        if low.contains("step exception") { return "游戏运行异常：\(detail(s, marker: "step exception:"))" }
        if low.contains("step failed") { return "游戏运行失败" }
        if low.contains("script ended") { return "游戏脚本已结束" }
        if low.contains("cannot load script") { return "无法加载游戏脚本（请确认游戏文件完整）" }
        if low.contains("not running") { return "游戏引擎尚未运行或已停止" }
        if low.contains("cannot open") || low.contains("failed to open") || low.contains("couldn't be opened") || low.contains("could not be opened") { return "无法打开游戏文件" }
        if low.contains("no such file") || low.contains("enoent") || low.contains("not found") || low.contains("doesn't exist") || low.contains("does not exist") { return "找不到文件或目录" }

        // —— 导入层（core library / 系统文件错误）——
        if low.contains("import unknown exception") { return "导入发生未知异常" }
        if low.contains("import exception") { return "导入异常：\(detail(s, marker: "import exception:"))" }
        if low.contains("invalid arguments") || low.contains("invalid argument") || low.contains("einval") { return "参数无效" }
        if low.contains("import failed") { return "导入失败" }
        if low.contains("no space") || low.contains("enospc") || low.contains("disk full") || low.contains("volume is full") || low.contains("out of space") { return "存储空间不足，请清理设备空间后重试" }
        if low.contains("quota") || low.contains("edquot") { return "已超出存储配额，请清理设备空间后重试" }
        if low.contains("read-only file system") || low.contains("erofs") || low.contains("read only file system") { return "目标位置是只读的，无法写入" }
        if low.contains("you don't have permission") || low.contains("you do not have permission") || low.contains("don't have permission") || low.contains("permission") || low.contains("eacces") || low.contains("operation not permitted") || low.contains("eperm") { return "没有访问权限，请重试或检查文件位置" }
        if low.contains("wrong password") || low.contains("bad password") || low.contains("incorrect password") { return "压缩包密码不正确" }
        if low.contains("password") || low.contains("encrypted") { return "压缩包已加密或密码不正确" }
        if low.contains("invalid header") || low.contains("corrupt") || low.contains("unexpected end") || low.contains("end of file") ||
            low.contains("checksum") || low.contains("crc") || low.contains("truncated") || low.contains("malformed") { return "压缩包已损坏或不完整（分卷请确认全部选中）" }
        if low.contains("unsupported") { return "不支持的压缩包格式或压缩算法" }
        if low.contains("is a directory") || low.contains("eisdir") { return "目标路径是文件夹" }
        if low.contains("not a directory") || low.contains("enotdir") { return "路径不是文件夹" }
        if low.contains("directory not empty") || low.contains("enotempty") { return "文件夹内还有文件，未清空" }
        if low.contains("already exists") || low.contains("eexist") || low.contains("file exists") { return "目标已存在" }
        if low.contains("out of memory") || low.contains("enomem") || low.contains("cannot allocate") { return "内存不足" }
        if low.contains("no such device") || low.contains("enodev") { return "存储设备不可用" }
        if low.contains("not enough") { return "空间或资源不足" }
        if low.contains("too many open files") || low.contains("emfile") || low.contains("enfile") || low.contains("file descriptors") { return "同时打开的文件过多，请稍后重试" }
        if low.contains("file name too long") || low.contains("enametoolong") { return "文件名或路径过长" }
        if low.contains("bad file descriptor") || low.contains("ebadf") { return "文件句柄无效" }
        if low.contains("resource busy") || low.contains("ebusy") || low.contains("being used") || low.contains("in use by another") { return "文件正在被占用，请稍后重试" }
        if low.contains("i/o") || low.contains("io error") || low.contains("input/output") || low.contains("eio") { return "读写文件出错" }
        if low.contains("cancelled") || low.contains("canceled") || low.contains("user cancelled") { return "操作已取消" }
        if low.contains("timed out") || low.contains("timeout") { return "操作超时，请重试" }
        if low.contains("not connected to the internet") || low.contains("offline") { return "设备未联网" }
        if low.contains("network connection") || low.contains("network") { return "网络连接异常" }
        if low.contains("couldn't be saved") || low.contains("could not be saved") || low.contains("couldn't be written") || low.contains("could not be written") { return "无法保存文件" }
        if low.contains("couldn't be moved") || low.contains("could not be moved") { return "无法移动文件" }
        if low.contains("couldn't be copied") || low.contains("could not be copied") { return "无法复制文件" }
        if low.contains("couldn't be removed") || low.contains("could not be removed") { return "无法删除文件" }
        if low.contains("decoding") || low.contains("couldn't be decoded") || low.contains("could not be decoded") || low.contains("not valid json") || low.contains("parse") { return "数据格式错误或已损坏" }
        if low.contains("encoding") || low.contains("invalid utf") || low.contains("unable to convert") || low.contains("incorrect string") { return "文本编码转换失败" }
        if low.contains("out of bounds") || (low.contains("range") && low.contains("index")) { return "数据越界或文件不完整" }
        if low.contains("bad url") || low.contains("invalid url") || low.contains("unsupported url") { return "文件地址无效" }
        if low.contains("download") || low.contains("icloud") || low.contains("not downloaded") { return "文件尚未从 iCloud 下载到本机，请稍后重试" }

        // 未能识别的英文错误：给中文前缀并保留原文便于排查
        return "操作失败：\(s)"
    }

    /// 带动作前缀的中文错误，例如 action = "导入失败" → "导入失败：存储空间不足…"
    static func map(_ error: Error, action: String) -> String {
        return action + "：" + map(error)
    }

    /// 导入状态码（对应 CoreBridge.h 的 VGImportStatus 原始值）的中文说明
    static func importStatusText(rawValue: Int) -> String {
        switch rawValue {
        case 0: return "导入成功"
        case 1: return "导入失败"
        case 2: return "压缩包已加密，需要输入密码"
        case 3: return "密码不正确或文件已损坏"
        case 4: return "不支持的压缩包格式或压缩算法"
        default: return "导入失败（未知状态码 " + String(rawValue) + "）"
        }
    }

    static func map(_ error: Error) -> String {
        let ns = error as NSError
        // 1) 系统错误优先按错误域 + 错误码精确映射（描述文本受系统语言影响，不如错误码稳定）
        let domainText: String?
        if ns.domain == NSPOSIXErrorDomain {
            domainText = posixMessage(ns.code)
        } else if ns.domain == NSCocoaErrorDomain {
            domainText = cocoaMessage(ns.code)
        } else if ns.domain == NSURLErrorDomain {
            domainText = urlMessage(ns.code)
        } else {
            domainText = nil
        }
        // 自定义 LocalizedError 优先（例如导入层抛出的中文说明）
        if let localized = error as? LocalizedError, let desc = localized.errorDescription, !desc.isEmpty {
            let mapped = map(desc)
            if containsCJK(mapped) { return mapped }
            if let domainText { return domainText }
            return mapped
        }
        if let domainText { return domainText }
        let desc = ns.localizedDescription
        if !desc.isEmpty {
            let mapped = map(desc)
            if containsCJK(mapped) { return mapped }
        }
        // 2) 有些系统错误把细节放在 NSUnderlyingErrorKey 里
        if let underlying = ns.userInfo[NSUnderlyingErrorKey] as? NSError, underlying.code != ns.code || underlying.domain != ns.domain {
            let inner = map(underlying as Error)
            if containsCJK(inner) { return inner }
        }
        return map(desc)
    }

    // MARK: - 错误码映射

    private static func posixMessage(_ code: Int) -> String? {
        if code == Int(ENOENT) { return "找不到文件或目录" }
        if code == Int(EACCES) || code == Int(EPERM) { return "没有访问权限，请重试或检查文件位置" }
        if code == Int(ENOSPC) || code == Int(EDQUOT) { return "存储空间不足，请清理设备空间后重试" }
        if code == Int(EROFS) { return "目标位置是只读的，无法写入" }
        if code == Int(EEXIST) { return "目标已存在" }
        if code == Int(EISDIR) { return "目标路径是文件夹" }
        if code == Int(ENOTDIR) { return "路径不是文件夹" }
        if code == Int(ENOTEMPTY) { return "文件夹内还有文件，未清空" }
        if code == Int(EINVAL) { return "参数无效" }
        if code == Int(ENOMEM) { return "内存不足" }
        if code == Int(ENODEV) { return "存储设备不可用" }
        if code == Int(EIO) { return "读写文件出错" }
        if code == Int(EBUSY) { return "文件正在被占用，请稍后重试" }
        if code == Int(EMFILE) || code == Int(ENFILE) { return "同时打开的文件过多，请稍后重试" }
        if code == Int(ENAMETOOLONG) { return "文件名或路径过长" }
        if code == Int(EBADF) { return "文件句柄无效" }
        if code == Int(EXDEV) { return "无法跨存储位置移动，请重试" }
        if code == Int(ENXIO) { return "设备或地址不可用" }
        if code == Int(EFBIG) { return "文件过大，超出系统限制" }
        if code == Int(ENOTSUP) || code == Int(ENOSYS) { return "系统或文件格式不支持该操作" }
        return nil
    }

    /// Foundation / NSCocoaErrorDomain 常见文件错误码（与 NSFile*Error 常量数值一致）
    private static func cocoaMessage(_ code: Int) -> String? {
        switch code {
        case 4, 260: return "找不到文件或目录"                       // NSFileNoSuchFileError / NSFileReadNoSuchFileError
        case 257, 513: return "没有访问权限，请重试或检查文件位置"     // NSFileReadNoPermissionError / NSFileWriteNoPermissionError
        case 640: return "存储空间不足，请清理设备空间后重试"          // NSFileWriteOutOfSpaceError
        case 642: return "目标位置是只读的，无法写入"                 // NSFileWriteVolumeReadOnlyError
        case 516: return "目标已存在"                               // NSFileWriteFileExistsError
        case 259: return "文件已损坏或不完整"                       // NSFileReadCorruptFileError
        case 261, 517: return "文本编码不受支持或编码转换失败"         // NSFileRead/WriteInapplicableStringEncodingError
        case 514: return "文件名无效（含不支持的字符或过长）"          // NSFileWriteInvalidFileNameError
        case 256, 512: return "读写文件出错"                        // NSFileReadUnknownError / NSFileWriteUnknownError
        case 3072: return "操作已取消"                              // NSUserCancelledError
        case 683: return "存储设备正在使用中，暂时无法推出"            // NSFileManagerUnmountBusyError
        default: return nil
        }
    }

    /// Foundation / NSURLErrorDomain 常见错误码（与 URLError.Code 数值一致）
    private static func urlMessage(_ code: Int) -> String? {
        switch code {
        case -1001: return "操作超时，请重试"                       // timedOut
        case -999: return "操作已取消"                              // cancelled
        case -1009, -1020: return "设备未联网"                      // notConnectedToInternet / dataNotAllowed
        case -1005, -1004, -1003, -1006: return "网络连接异常"       // networkConnectionLost / cannotConnectToHost / cannotFindHost / dnsLookupFailed
        case -1100: return "找不到文件或目录"                        // fileDoesNotExist
        case -1102: return "没有访问权限，请重试或检查文件位置"        // noPermissionsToReadFile
        case -1103, -1105: return "无法写入文件（请检查存储空间）"     // cannotCreateFile / cannotWriteToFile
        case -1104: return "无法打开游戏文件"                        // cannotOpenFile
        case -1107: return "无法移动文件"                            // cannotMoveFile
        case -1108: return "无法复制文件"                            // cannotCopyFile
        case -1106: return "无法删除文件"                            // cannotRemoveFile
        case -1101: return "目标路径是文件夹"                        // fileIsDirectory
        case -1000, -1002: return "文件地址无效"                     // badURL / unsupportedURL
        default: return nil
        }
    }

    // MARK: - 内部工具

    private static func containsCJK(_ s: String) -> Bool {
        s.unicodeScalars.contains { scalar in
            let v = scalar.value
            return (0x4E00...0x9FFF).contains(v) || (0x3400...0x4DBF).contains(v)
        }
    }

    /// 取 "xxx exception:" 之后的原始细节（截断过长内容）
    private static func detail(_ s: String, marker: String) -> String {
        guard let r = s.range(of: marker, options: .caseInsensitive) else { return "未知错误" }
        let rest = String(s[r.upperBound...]).trimmingCharacters(in: .whitespaces)
        if rest.isEmpty { return "未知错误" }
        return String(rest.prefix(160))
    }
}
