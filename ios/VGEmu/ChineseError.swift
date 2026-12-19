// VGEmu iOS — 错误信息中文化：core 与系统层返回的英文错误统一映射成用户可读的中文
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
        if low.contains("cannot open") || low.contains("failed to open") { return "无法打开游戏文件" }
        if low.contains("no such file") || low.contains("enoent") || low.contains("not found") { return "找不到文件或目录" }

        // —— 导入层（core library / 系统文件错误）——
        if low.contains("import unknown exception") { return "导入发生未知异常" }
        if low.contains("import exception") { return "导入异常：\(detail(s, marker: "import exception:"))" }
        if low.contains("invalid arguments") { return "参数无效" }
        if low.contains("import failed") { return "导入失败" }
        if low.contains("no space") || low.contains("enospc") || low.contains("disk full") { return "存储空间不足，请清理设备空间后重试" }
        if low.contains("permission") || low.contains("eacces") || low.contains("operation not permitted") { return "没有访问权限，请重试或检查文件位置" }
        if low.contains("password") || low.contains("encrypted") { return "压缩包已加密或密码不正确" }
        if low.contains("invalid header") || low.contains("corrupt") || low.contains("unexpected end") ||
            low.contains("checksum") || low.contains("crc") { return "压缩包已损坏或不完整（分卷请确认全部选中）" }
        if low.contains("unsupported") { return "不支持的压缩包格式或压缩算法" }
        if low.contains("is a directory") { return "目标路径是文件夹" }
        if low.contains("not a directory") { return "路径不是文件夹" }
        if low.contains("already exists") || low.contains("eexist") { return "目标已存在" }
        if low.contains("out of memory") || low.contains("enomem") { return "内存不足" }
        if low.contains("no such device") || low.contains("enodev") { return "存储设备不可用" }
        if low.contains("not enough") { return "空间或资源不足" }
        if low.contains("i/o") || low.contains("io error") || low.contains("input/output") { return "读写文件出错" }

        // 未能识别的英文错误：给中文前缀并保留原文便于排查
        return "操作失败：\(s)"
    }

    static func map(_ error: Error) -> String {
        if let localized = error as? LocalizedError, let desc = localized.errorDescription {
            return map(desc)
        }
        return map(error.localizedDescription)
    }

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
