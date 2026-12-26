// Moonreel iOS — 兼容运行时（第九轮 J-01：JIT 状态探测 + 启用指引 + 样本兼容列表）
// 定位：原生引擎优先，兼容运行时只作备用。本页只做只读状态探测与保存偏好，不启动 JIT、不改启动流程。
// 纯 SwiftUI + Foundation + Darwin；新文件由 XcodeGen 的 sources: Moonreel 自动收录，无需改 project.yml。
// 探测手段：csops(CS_DEBUGGED) 调试标志、嵌入描述文件 entitlements 只读解析、mmap/mprotect 可执行映射试探
// （只映射并立即 munmap，不写入、不执行任何生成代码）；全部为公开接口/常规系统调用，不含注入或越狱逻辑。
import SwiftUI
import UIKit
import Foundation
import Darwin
// R12-16 compat 段：C3 present→Metal 纹理上传（MTLTexture bgra8Unorm）+ C4 ring→AVAudioEngine（AVAudioSourceNode）
import Metal
import AVFoundation

// MARK: - 配色（Moonreel 暖色）

private let vgCompatAccent = Color(red: 0.74, green: 0.34, blue: 0.25)
private let vgCompatInk = Color(red: 0.27, green: 0.17, blue: 0.12)
private let vgCompatSubInk = Color(red: 0.45, green: 0.30, blue: 0.22)
private let vgCompatWarm = Color(red: 1.0, green: 0.90, blue: 0.78)

/// 兼容运行时偏好键（仅保存偏好，不启动 JIT；不修改 AppSettings.swift 以免与其他成员冲突）
enum VGCompatRuntimeKey {
    static let enabled = "vgemu.compatRuntime.enabled"
    // R10-02：运行时开关（core vg_compat_apply）：C2 JIT 层开关 + 执行层（0=auto 1=interp 2=jit）
    static let jitEnabled = "vgemu.compatRuntime.jitEnabled"
    static let tier = "vgemu.compatRuntime.tier"
}

// MARK: - 系统调用直连（C 符号；csops 未暴露给 Swift Darwin 模块）

@_silgen_name("csops")
private func vgCompatCSOps(_ pid: Int32, _ ops: UInt32, _ useraddr: UnsafeMutableRawPointer?, _ usersize: Int) -> Int32

// R11-05：pthread_jit_write_protect_supported_np 在 iOS SDK 中标注为不可用（R10 的 core/compat 已因 iOS 不可用而限定 macOS），
// 这里**不能**再用 @_silgen_name 直接声明：那样会把 `_pthread_jit_write_protect_supported_np` 写进主程序未定义导入表
// （R10 IPA 实测 nlist type=0x01 N_UNDF），一旦设备系统的 libsystem_pthread 不再导出该符号，dyld 装载即报
// "Symbol not found" 闪退。改为运行时 dlsym(RTLD_DEFAULT, ...) 动态解析：符号在就调用，不在就按「不支持」处理。
private typealias VGCompatJITWriteProtectSupportedFn = @convention(c) () -> Int32
private let vgCompatRTLDDefault = UnsafeMutableRawPointer(bitPattern: -2)   // dlfcn.h: RTLD_DEFAULT = (void *)-2

// MARK: - 探测模型

enum VGCompatJITVerdict {
    case likelyAvailable
    case likelyBlocked
    case unknown

    var title: String {
        switch self {
        case .likelyAvailable: return "疑似可用（基于探测）"
        case .likelyBlocked: return "当前不可用（未检测到 JIT 权限）"
        case .unknown: return "未知，需真机确认"
        }
    }

    var symbol: String {
        switch self {
        case .likelyAvailable: return "checkmark.seal.fill"
        case .likelyBlocked: return "xmark.seal.fill"
        case .unknown: return "questionmark.circle.fill"
        }
    }

    var color: Color {
        switch self {
        case .likelyAvailable: return Color(red: 0.20, green: 0.60, blue: 0.38)
        case .likelyBlocked: return Color(red: 0.78, green: 0.30, blue: 0.24)
        case .unknown: return Color(red: 0.80, green: 0.55, blue: 0.18)
        }
    }

    var logName: String {
        switch self {
        case .likelyAvailable: return "likely-available"
        case .likelyBlocked: return "likely-blocked"
        case .unknown: return "unknown"
        }
    }
}

struct VGCompatJITProbeResult {
    let time: Date
    let csFlagsValid: Bool
    let csFlags: UInt32
    let debugged: Bool
    let profileFound: Bool
    let getTaskAllow: Bool?
    let dynamicCodesigning: Bool?
    let allowJIT: Bool?
    let mapRwxOk: Bool
    let mapRwxErrno: Int32
    let mapRwxErrnoText: String
    let mapJitOk: Bool
    let mapJitErrno: Int32
    let mapJitErrnoText: String
    let writeProtectSupported: Bool
    let jailbreakHints: [String]
    let runtimeHints: [String]
    let verdict: VGCompatJITVerdict
    let verdictSummary: String

    /// 写入 VGLog 的单行 ASCII 键值日志（前缀 compat.jit.probe，便于真机日志复核）
    var logLine: String {
        let verdictText = verdict.logName
        let debugText = debugged ? "1" : "0"
        let flagsText = csFlagsValid ? String(format: "0x%x", csFlags) : "na"
        let profileText = profileFound ? "1" : "0"
        let gta = VGCompatJITProbe.rawBool(getTaskAllow)
        let dc = VGCompatJITProbe.rawBool(dynamicCodesigning)
        let aj = VGCompatJITProbe.rawBool(allowJIT)
        let rwx = (mapRwxOk ? "1" : "0") + "(errno=" + String(mapRwxErrno) + ")"
        let jit = (mapJitOk ? "1" : "0") + "(errno=" + String(mapJitErrno) + ")"
        let wp = writeProtectSupported ? "1" : "0"
        let jb = String(jailbreakHints.count)
        let env = String(runtimeHints.count)
        let parts: [String] = [
            "compat.jit.probe",
            "verdict=" + verdictText,
            "cs_debugged=" + debugText,
            "csflags=" + flagsText,
            "profile=" + profileText,
            "get_task_allow=" + gta,
            "dynamic_codesigning=" + dc,
            "allow_jit=" + aj,
            "mmap_rwx=" + rwx,
            "mmap_jit=" + jit,
            "jit_write_protect=" + wp,
            "jb_hints=" + jb,
            "env_hints=" + env
        ]
        return parts.joined(separator: " ")
    }
}

// MARK: - 只读探测实现

enum VGCompatJITProbe {
    private static let csOpsStatus: UInt32 = 0
    private static let csDebugged: UInt32 = 0x10000000
    private static let protRead: Int32 = 0x1
    private static let protWrite: Int32 = 0x2
    private static let protExec: Int32 = 0x4
    private static let mapPrivate: Int32 = 0x0002
    private static let mapAnon: Int32 = 0x1000
    private static let mapJit: Int32 = 0x0800

    /// 常见越狱/持久签名环境路径（只读 fileExists，不做任何写入或探测性访问）
    private static let jailbreakPaths: [String] = [
        "/var/jb",
        "/Applications/Cydia.app",
        "/Applications/Sileo.app",
        "/Applications/TrollStore.app",
        "/usr/sbin/sshd",
        "/usr/bin/ssh",
        "/bin/bash",
        "/private/var/lib/dpkg/status",
        "/var/lib/apt",
        "/etc/apt",
        "/private/var/lib/cydia"
    ]

    private static let timeFormatter: DateFormatter = {
        let formatter = DateFormatter()
        formatter.locale = Locale(identifier: "zh_CN")
        formatter.dateFormat = "HH:mm:ss"
        return formatter
    }()

    static func timeText(_ date: Date) -> String {
        return timeFormatter.string(from: date)
    }

    static func rawBool(_ value: Bool?) -> String {
        guard let value = value else { return "na" }
        return value ? "1" : "0"
    }

    static func boolText(_ value: Bool?) -> String {
        guard let value = value else { return "未读到" }
        return value ? "是" : "否"
    }

    private static func errnoText(_ code: Int32) -> String {
        if code == 0 { return "errno 0" }
        let name: String
        if let raw = strerror(code) {
            name = String(cString: raw)
        } else {
            name = "未知错误"
        }
        return name + "（errno " + String(code) + "）"
    }

    /// csops(CS_OPS_STATUS) 读取进程代码签名标志；CS_DEBUGGED 置位表示当前被调试器附加
    private static func readCodeSignFlags() -> (valid: Bool, flags: UInt32) {
        var flags: UInt32 = 0
        let rc: Int32 = withUnsafeMutablePointer(to: &flags) { ptr -> Int32 in
            return vgCompatCSOps(getpid(), csOpsStatus, UnsafeMutableRawPointer(ptr), MemoryLayout<UInt32>.size)
        }
        return (rc == 0, flags)
    }

    /// 只读解析嵌入描述文件 embedded.mobileprovision 的 Entitlements（不入库、不修改）
    static func readEmbeddedProfileEntitlements() -> [String: Any]? {
        guard let url = Bundle.main.url(forResource: "embedded", withExtension: "mobileprovision"),
              let data = try? Data(contentsOf: url) else { return nil }
        guard let start = data.range(of: Data("<?xml".utf8)) else { return nil }
        guard let end = data.range(of: Data("</plist>".utf8), options: [], in: start.lowerBound..<data.endIndex) else { return nil }
        let plistData = data.subdata(in: start.lowerBound..<end.upperBound)
        guard let obj = try? PropertyListSerialization.propertyList(from: plistData, options: [], format: nil) else { return nil }
        guard let plist = obj as? [String: Any] else { return nil }
        return plist["Entitlements"] as? [String: Any]
    }

    private static func entitlementBool(_ entitlements: [String: Any]?, _ key: String) -> Bool? {
        guard let entitlements = entitlements, let raw = entitlements[key] else { return nil }
        if let value = raw as? Bool { return value }
        if let number = raw as? NSNumber { return number.boolValue }
        if let text = raw as? String { return text == "true" || text == "1" }
        return nil
    }

    /// 可执行映射试探：只 mmap 并立即 munmap，不写入、不执行任何生成代码。
    /// mapJIT=true 时附带 MAP_JIT(0x0800)；mapJIT=false 时不带标志直接请求 RWX。
    static func probeExecutableMapping(mapJIT: Bool) -> (ok: Bool, code: Int32) {
        let rawPage = sysconf(_SC_PAGESIZE)
        let pageSize = rawPage > 0 ? Int(rawPage) : 16384
        let prot = protRead | protWrite | protExec
        let flags = mapPrivate | mapAnon | (mapJIT ? mapJit : 0)
        errno = 0
        let ptr = mmap(nil, pageSize, prot, flags, -1, 0)
        let failed = UnsafeMutableRawPointer(bitPattern: -1)
        if ptr == nil || ptr == failed {
            let code = errno
            return (false, code == 0 ? -1 : code)
        }
        if let raw = ptr {
            _ = munmap(raw, pageSize)
        }
        return (true, 0)
    }

    /// R11-05：动态解析可选符号；缺失/为空时返回 false（不崩溃、不影响其余探测）。
    private static func jitWriteProtectSupported() -> Bool {
        guard let sym = dlsym(vgCompatRTLDDefault, "pthread_jit_write_protect_supported_np") else {
            return false
        }
        let fn = unsafeBitCast(sym, to: VGCompatJITWriteProtectSupportedFn.self)
        return fn() != 0
    }

    private static func jailbreakHints() -> [String] {
        var hints: [String] = []
        let fm = FileManager.default
        for path in jailbreakPaths where fm.fileExists(atPath: path) {
            hints.append(path)
        }
        return hints
    }

    /// 运行环境线索（仅供参考，不作为 JIT 判定依据）
    private static func runtimeHints() -> [String] {
        var hints: [String] = []
        let env = ProcessInfo.processInfo.environment
        let bundlePath = Bundle.main.bundleURL.path
        if env["DYLD_INSERT_LIBRARIES"] != nil {
            hints.append("检测到 DYLD_INSERT_LIBRARIES（动态库注入）")
        }
        if bundlePath.contains("LiveContainer") {
            hints.append("应用包位于 LiveContainer 目录")
        }
        if let home = env["HOME"], home.contains("LiveContainer") {
            hints.append("HOME 位于 LiveContainer 数据目录")
        }
        if bundlePath.contains("TrollStore") {
            hints.append("应用包位于 TrollStore 路径")
        }
        if bundlePath == "/var/jb" || bundlePath.hasPrefix("/var/jb/") {
            hints.append("应用包位于越狱根 /var/jb")
        }
        var envHits: [String] = []
        for key in env.keys.sorted() {
            let upper = key.uppercased()
            if upper.hasPrefix("LC_") || upper.contains("LIVECONTAINER") || upper.contains("TROLLSTORE") || upper.contains("SIDESTORE") {
                envHits.append(key)
            }
        }
        if !envHits.isEmpty {
            hints.append("相关环境变量：" + envHits.joined(separator: "、"))
        }
        return hints
    }

    private static func judge(debugged: Bool,
                              profileFound: Bool,
                              getTaskAllow: Bool?,
                              dynamicCodesigning: Bool?,
                              allowJIT: Bool?,
                              mapRwxOk: Bool,
                              mapJitOk: Bool) -> (VGCompatJITVerdict, String) {
        if debugged {
            return (.likelyAvailable, "检测到调试器附加标志（CS_DEBUGGED）：按公开资料，开发签名的进程在调试器附加后允许创建可执行内存；是否能跑兼容运行时仍需真机试点确认。")
        }
        if dynamicCodesigning == true || allowJIT == true {
            return (.likelyAvailable, "描述文件授予了 JIT 相关 entitlement（dynamic-codesigning / allow-jit）：大概率可用；首次在兼容运行时中使用前请真机确认。")
        }
        if mapRwxOk || mapJitOk {
            return (.likelyAvailable, "可执行内存映射试探通过：当前进程允许创建可执行映射，疑似具备 JIT 条件；本页未执行任何生成代码，需真机试点确认。")
        }
        if getTaskAllow == true {
            return (.unknown, "开发签名（get-task-allow）已具备，但当前未检测到调试器附加标志（CS_DEBUGGED），可执行映射也未通过：按公开资料需用调试器或 JIT 启用工具附加后才允许 JIT，请在对应路线下重新探测。")
        }
        if profileFound && getTaskAllow == false {
            return (.likelyBlocked, "嵌入描述文件未授予 get-task-allow，且未检测到调试器附加或可执行映射：当前安装形态大概率没有 JIT 权限（如普通分发形态）。原生引擎不受影响。")
        }
        return (.unknown, "信息不足：未读到嵌入描述文件，也未检测到调试器标志或可执行映射。可能由 LiveContainer / TrollStore 等重签，请按上方路线启动后点「重新探测」；不能确定时以真机实际运行结果为准。")
    }

    static func run() -> VGCompatJITProbeResult {
        let cs = readCodeSignFlags()
        let debugged = cs.valid && (cs.flags & csDebugged) != 0
        let entitlements = readEmbeddedProfileEntitlements()
        let profileFound = entitlements != nil
        let getTaskAllow = entitlementBool(entitlements, "get-task-allow")
        let dynamicCodesigning = entitlementBool(entitlements, "dynamic-codesigning")
        let allowJIT = entitlementBool(entitlements, "com.apple.security.cs.allow-jit")
        let rwx = probeExecutableMapping(mapJIT: false)
        let jit = probeExecutableMapping(mapJIT: true)
        let writeProtect = jitWriteProtectSupported()
        let jb = jailbreakHints()
        let envHints = runtimeHints()
        let verdictPair = judge(debugged: debugged,
                                profileFound: profileFound,
                                getTaskAllow: getTaskAllow,
                                dynamicCodesigning: dynamicCodesigning,
                                allowJIT: allowJIT,
                                mapRwxOk: rwx.ok,
                                mapJitOk: jit.ok)
        return VGCompatJITProbeResult(time: Date(),
                                      csFlagsValid: cs.valid,
                                      csFlags: cs.flags,
                                      debugged: debugged,
                                      profileFound: profileFound,
                                      getTaskAllow: getTaskAllow,
                                      dynamicCodesigning: dynamicCodesigning,
                                      allowJIT: allowJIT,
                                      mapRwxOk: rwx.ok,
                                      mapRwxErrno: rwx.code,
                                      mapRwxErrnoText: errnoText(rwx.code),
                                      mapJitOk: jit.ok,
                                      mapJitErrno: jit.code,
                                      mapJitErrnoText: errnoText(jit.code),
                                      writeProtectSupported: writeProtect,
                                      jailbreakHints: jb,
                                      runtimeHints: envHints,
                                      verdict: verdictPair.0,
                                      verdictSummary: verdictPair.1)
    }
}

// MARK: - 启用指引（静态文案；真机操作手册见 ios9/jit_guide.md）

struct VGCompatJITRouteGuide: Identifiable {
    let id: String
    let title: String
    let badge: String
    let summary: String
    let steps: [String]
    let verify: String
    let caveat: String
}

enum VGCompatJITGuide {
    static let routes: [VGCompatJITRouteGuide] = [
        VGCompatJITRouteGuide(
            id: "livecontainer",
            title: "LiveContainer 应用辅助进程",
            badge: "优先尝试 · 与当前真机环境一致",
            summary: "设备已装 LiveContainer + SideStore Nightly 时最快的一次性验证路线。",
            steps: [
                "把最新 Moonreel 未签名 IPA（Moonreel-unsigned.ipa）导入 LiveContainer；尽量使用较新版本（Nightly 线，菜单名称随版本略有差异）。",
                "在 LiveContainer 中进入本应用的设置，打开「启用应用辅助进程」（辅助进程 / App Helpers 一类选项）。",
                "同时打开「使用 LiveContainer 的包名」：Moonreel R8 真机已验证，不开这一项时文件选择器点「打开」可能无反应；改完完全退出并重启应用。",
                "如该版本另有 JIT / 调试器相关开关，可一并查看；找不到同名项目时以真机实际菜单为准。",
                "在 LiveContainer 中启动 Moonreel，进入 设置 → 兼容运行时，点「重新探测」。"
            ],
            verify: "探测卡显示「CS_DEBUGGED 已置位」或可执行映射探测通过，才说明该路线真的给了 JIT 权限；只有开关打开而探测仍失败时，以探测结果为准。",
            caveat: "LiveContainer 各版本 JIT 能力变化较快，也有第三方文档称容器内 JIT 不可用或行为不同；以本页探测与真机日志 compat.jit.probe 为准。"
        ),
        VGCompatJITRouteGuide(
            id: "sidestore",
            title: "SideStore 夜间版 / iloader 侧载 + 调试附加",
            badge: "常用 · 非越狱真机事实标准",
            summary: "开发签名（get-task-allow）加调试器附加（CS_DEBUGGED）来启用 JIT。",
            steps: [
                "用 SideStore Nightly（或 iloader / Plume 等侧载器）以免费或付费 Apple ID 开发签名安装 Moonreel；开发描述文件默认带 get-task-allow。",
                "按 SideStore 文档准备配对文件，并开启 LocalDevVPN（或该版本要求的本地 VPN）。",
                "安装并打开 StikDebug（原 StikJIT）：iOS 17.0–17.3 用 SideJITServer，较旧版本可用 SideStore 内置方式，按当前 iPadOS 版本选择。",
                "在 SideStore / StikDebug 中对 Moonreel 启用 JIT 后启动（常见名称为「启用 JIT」/ Enable JIT；附加调试器后进程带 CS_DEBUGGED）。",
                "回到 设置 → 兼容运行时，点「重新探测」。"
            ],
            verify: "成功时探测卡显示 CS_DEBUGGED 置位，且可执行映射探测（RW → mprotect RWX 或 MAP_JIT）通过。",
            caveat: "SideStore 文档曾记录 iOS 26 之后 Apple 再次收紧 JIT（仅少量 App 受支持）；iPadOS 27.2.1 是否可用取决于 StikDebug / SideStore Nightly / iloader 当时版本，需真机确认。免费账号 7 天重签，重签后需重新启用 JIT。"
        ),
        VGCompatJITRouteGuide(
            id: "debugger",
            title: "Xcode / 调试器直接附加",
            badge: "有电脑时最稳",
            summary: "最直接验证 JIT 权限的方式：让进程保持被调试器附加。",
            steps: [
                "Mac 上用 Xcode 选择 Moonreel 工程与真机直接 Run（开发签名 + lldb 附加）。",
                "或无 Xcode 界面：xcrun devicectl device process launch --debug --device <设备 UDID> com.moonreel.app；旧工具链可用 ios-deploy --debug --bundle Moonreel.app。",
                "Windows 侧可用 Sideloadly 安装并勾选「启用 JIT」（Enable JIT），或 AltJIT / AltServer 的 JIT 方式，在附加调试器期间启动。",
                "附加后进入 设置 → 兼容运行时，点「重新探测」。"
            ],
            verify: "需在调试器保持连接时探测；断开调试器或重启后 JIT 状态可能恢复为不可用，需要重新附加。",
            caveat: "适合开发验证，不适合日常游玩；重签/附加工具的使用遵循你自己的开发者账号与设备规则。"
        ),
        VGCompatJITRouteGuide(
            id: "trollstore",
            title: "TrollStore / 越狱环境（持久 JIT）",
            badge: "持久 · 限系统版本",
            summary: "直接签入 dynamic-codesigning，或越狱后任意注入；不依赖电脑与 7 天重签。",
            steps: [
                "TrollStore 官方支持范围：iOS 14.0 beta2–16.6.1、16.7 RC、17.0；16.7.x（除 RC）与 17.0.1 起不在官方支持内。",
                "越狱环境按「设备 SoC × 系统版本」组合选择：如 Dopamine 3.x、palera1n/checkm8、TrollStore Lite 等。",
                "在越狱 / TrollStore 下给 IPA 重签并写入 dynamic-codesigning（TrollStore 安装时可注入 entitlement；越狱环境可用 ldid -S 配合 entitlements）。",
                "启动 Moonreel 后进入 设置 → 兼容运行时，点「重新探测」。"
            ],
            verify: "探测卡应直接通过（dynamic-codesigning 或可执行映射）；无根半持久越狱重启后需重新激活越狱再探测。",
            caveat: "非越狱普通设备上伪造 entitlement 不会生效（AMFI 按描述文件校验）；iPadOS 27.2.1 不在 TrollStore 官方支持范围，需看当前越狱支持列表。"
        ),
        VGCompatJITRouteGuide(
            id: "native",
            title: "不折腾 JIT：坚持原生引擎（默认推荐）",
            badge: "无需 JIT",
            summary: "Moonreel 的原生引擎路线完全不依赖 JIT，普通安装形态即可使用。",
            steps: [
                "日常游戏由原生引擎完成：krkr / krkrz / siglus / bgi / pac / advhd / sys4 / sys35 / cmvs / artemis / ons / tyrano / cs2 / yuris / renpy / haison / generic 等。",
                "只有未来通用 Windows 兼容层（32 位 x86 解释器、x86→ARM64 JIT、图形/音频桥）才需要 JIT；这些目前是原型与可行性评估，尚未接入启动流程。",
                "本页「启用兼容运行时」开关默认关闭：即使打开也只是保存偏好，不会启动 JIT，也不会改变现有游戏的启动方式。"
            ],
            verify: "看下方样本列表：标注「原生引擎」的样本不需要任何 JIT 路线。",
            caveat: ""
        )
    ]

    static let samples: [VGCompatSample] = [
        VGCompatSample(
            id: "cmvs64",
            title: "ハピメア / ハピメア Fragmentation Dream（CMVS64）",
            engine: "cmvs（CMVS 原生引擎）",
            arch: "数据目录 data/（原 exe 为 x64 Windows）",
            route: .native,
            status: "已有",
            note: "iOS 已桥接 CmvsEngine，直接读 data/ 与汉化补丁，不运行 cmvs64.exe，也不需要 JIT。"
        ),
        VGCompatSample(
            id: "sakura-gamer",
            title: "Sakura Gamer（樱花电玩咖）",
            engine: "renpy（Ren'Py 原生）",
            arch: "Windows x86 32 位 / RPA-3.0 + rpyc",
            route: .native,
            status: "已有（R7）",
            note: "RPA-3.0 / RPYC2 加自研脚本子集 VM，含 tl/chinese 汉化。Ren'Py 官方 iOS 导出是另一条路，但需 macOS 与 Xcode，本机未编译。"
        ),
        VGCompatSample(
            id: "siglus",
            title: "終のステラ / 在月之彼岸邂逅",
            engine: "siglus（Siglus 原生）",
            arch: "Windows x86 32 位",
            route: .native,
            status: "可用（部分功能）",
            note: "标题、正文、选择支、存读档、语音混音已接入；视频与部分画廊条目未完成。"
        ),
        VGCompatSample(
            id: "krkr",
            title: "献给神明般的你 EX / 甘神様の恋祭 / 星相町观光科 / 冥契のルペルカリア",
            engine: "krkr（KiriKiri 原生）",
            arch: "XP3 数据（含汉化重打包）",
            route: .native,
            status: "部分可用 · R9 修复中",
            note: "冥契のルペルカリア可进标题，本轮修性能与音频；献给神明般的你 EX 修复无 BOM UTF-16 存储名后验证中。不依赖 JIT。"
        ),
        VGCompatSample(
            id: "bgi",
            title: "BGI / Ethornell 系列（riptrip_01 等）",
            engine: "bgi（BGI 原生）",
            arch: "Windows x86 32 位",
            route: .native,
            status: "部分可用",
            note: "BCS 正文、BGISAVE 磁盘存档、OTF 字形已通；title._bp 与视频部分本轮推进中。"
        ),
        VGCompatSample(
            id: "advhd",
            title: "献祭 / Nightmare×Sisters 等 AdvHD 作品",
            engine: "advhd（AdvHD 原生）",
            arch: "Windows x86 32 位",
            route: .native,
            status: "部分可用",
            note: "标题、正文、原生 CCST、8 槽存档已通；Lua 5.3 宿主与视频未完成。"
        ),
        VGCompatSample(
            id: "pac",
            title: "白刃 / 红月（CRYSTALiA PAC）",
            engine: "pac（PAC 原生）",
            arch: "Windows x86 32 位",
            route: .native,
            status: "部分可用",
            note: "TEXT 与 CHS.TBL 中文文本已解析，白刃正文与红月字码推进中；原生标题状态机、音频与存档未完成。"
        ),
        VGCompatSample(
            id: "rance",
            title: "Rance 系列（Rance01 / 02 / 06 / 07 / 4.x / 5D 等）",
            engine: "sys4 / sys35（System4 / System35 原生）",
            arch: "Windows x86 32 位",
            route: .native,
            status: "部分可用",
            note: "Rance01/02/06/07 标题或正文可跑，Rance03/08/09/10 仍黑屏；System35 有 PCM/ADPCM/OGG/MP3 与自研 FM。"
        ),
        VGCompatSample(
            id: "aokana",
            title: "苍之彼方的四重奏 / EXTRA1 / EXTRA2（Aokana）",
            engine: "Unity Mono 2018.2.19f1 / 2021.3.15f1",
            arch: "Windows x86 32 位 PE（UnityPlayer.dll 同为 x86）",
            route: .compat,
            status: "评估中 · 未验证",
            note: "无 Unity 工程源码，不能官方导出 iOS。理论上需 32 位 x86 翻译、Wine 用户态、D3D11→Metal 图形桥与调试器 JIT；目前只有第三方兼容层 App 的先例，Moonreel 兼容运行时未接入，不承诺可跑。"
        ),
        VGCompatSample(
            id: "protected-exe",
            title: "受保护汉化补丁 EXE（Enigma / VMProtect / UPX 等）",
            engine: "多引擎 2D ADV 汉化或补丁 exe",
            arch: "Windows x86 32 位",
            route: .compat,
            status: "待评估",
            note: "走兼容层需脱壳与反调试绕过；走原生引擎时 Moonreel 只读数据层、不执行壳 exe，因此不受影响。"
        ),
        VGCompatSample(
            id: "shirokuro",
            title: "シロ.クロ（SHIROKURO）",
            engine: "Unity 6000.0.23f1 IL2CPP + D3D12",
            arch: "Windows x64（GameAssembly.dll x64 与 D3D12Core.dll）",
            route: .unsupported,
            status: "暂不支持 · 本轮",
            note: "需 x64 翻译、D3D12→Metal 图形桥与大内存 entitlement；没有真机实测，Moonreel 不承诺可跑。"
        )
    ]
}

// MARK: - 样本模型

struct VGCompatSample: Identifiable {
    enum Route: String {
        case native
        case compat
        case unsupported

        var title: String {
            switch self {
            case .native: return "原生引擎（无需 JIT）"
            case .compat: return "兼容运行时备用（需 JIT）"
            case .unsupported: return "暂不支持"
            }
        }

        var color: Color {
            switch self {
            case .native: return Color(red: 0.22, green: 0.55, blue: 0.38)
            case .compat: return Color(red: 0.80, green: 0.50, blue: 0.18)
            case .unsupported: return Color(red: 0.62, green: 0.30, blue: 0.28)
            }
        }
    }

    let id: String
    let title: String
    let engine: String
    let arch: String
    let route: Route
    let status: String
    let note: String
}

// MARK: - 页面

struct CompatRuntimeView: View {
    @AppStorage(VGCompatRuntimeKey.enabled) private var compatEnabled: Bool = false
    @AppStorage(VGCompatRuntimeKey.jitEnabled) private var compatJITEnabled: Bool = true
    @AppStorage(VGCompatRuntimeKey.tier) private var compatTier: Int = 0
    @State private var probe: VGCompatJITProbeResult?
    @State private var didAutoProbe = false
    @State private var runtimeSelfTestSummary: String? = nil
    // R11-14：core 探测新增字段摘要（原生执行自检 native_exec / 自检用例数 selftest_cases）
    @State private var coreProbeSummary: String? = nil
    // R12-16：C3 present→Metal 纹理上传 + C4 ring→AVAudioEngine 拉取路径 自检摘要
    @State private var metalAudioSummary: String? = nil

    var body: some View {
        Form {
            noticeSection
            statusSection
            toggleSection
            runtimeExecSection
            compatGraphicsAudioSection
            guideSection
            samplesSection
            footnoteSection
        }
        .tint(vgCompatAccent)
        .navigationTitle("兼容运行时")
        .navigationBarTitleDisplayMode(.inline)
        .onAppear {
            autoProbeIfNeeded()
        }
        .onChange(of: compatEnabled) { value in
            VGLog.write("compat.runtime.toggle enabled=" + (value ? "1" : "0") + " mode=runtime-switch jit_started=0")
            syncRuntimeSwitches(logProbe: false)
        }
        .onChange(of: compatJITEnabled) { value in
            VGLog.write("compat.runtime.toggle jit_enabled=" + (value ? "1" : "0"))
            syncRuntimeSwitches(logProbe: false)
        }
        .onChange(of: compatTier) { _ in
            syncRuntimeSwitches(logProbe: false)
        }
    }

    // MARK: 顶部说明

    private var noticeSection: some View {
        Section {
            VStack(alignment: .leading, spacing: 8) {
                HStack(spacing: 8) {
                    Image(systemName: "square.stack.3d.up.fill").foregroundStyle(vgCompatAccent)
                    Text("原生引擎优先，兼容运行时备用").font(.subheadline.weight(.semibold)).foregroundStyle(vgCompatInk)
                }
                Text("Moonreel 的日常游戏由原生引擎直接解析游戏数据，不需要 JIT。兼容运行时（32 位 x86 解释器、x86→ARM64 JIT、图形与音频桥）目前仍是原型与评估阶段，尚未接入启动流程；本页只做本机状态探测、保存偏好与展示指引。")
                    .font(.footnote)
                    .foregroundStyle(vgCompatSubInk)
                    .fixedSize(horizontal: false, vertical: true)
            }
            .padding(14)
            .frame(maxWidth: .infinity, alignment: .leading)
            .background(
                LinearGradient(colors: [vgCompatWarm, Color(red: 0.98, green: 0.86, blue: 0.76)],
                               startPoint: .topLeading, endPoint: .bottomTrailing),
                in: RoundedRectangle(cornerRadius: 14)
            )
            .accessibilityElement(children: .combine)
            .accessibilityLabel("提示：原生引擎优先，兼容运行时备用；本页只做状态探测与保存偏好，不启动 JIT")
        }
    }

    // MARK: JIT 状态探测

    private var statusSection: some View {
        Section {
            verdictBanner
            if let current = probe {
                probeRows(current)
            } else {
                Text("尚未探测。").font(.footnote).foregroundStyle(.secondary)
            }
            Button {
                runProbe()
            } label: {
                Label("重新探测", systemImage: "arrow.clockwise")
                    .frame(minHeight: 36)
            }
            .accessibilityLabel("重新探测 JIT 可用性")
        } header: {
            Text("JIT 状态探测")
        } footer: {
            Text("探测只读本机状态：csops 调试标志、嵌入描述文件的 entitlement、mmap/mprotect 可执行映射试探（只映射并立即释放，不写入、不执行任何生成代码）。未在真机运行时验证，结果仅作参考；不能确定时如实显示未知，以真机实际运行为准。")
        }
    }

    private var verdictBanner: some View {
        let verdict: VGCompatJITVerdict = probe?.verdict ?? VGCompatJITVerdict.unknown
        let summary: String = probe?.verdictSummary ?? "点「重新探测」开始。"
        return HStack(alignment: .top, spacing: 10) {
            Image(systemName: verdict.symbol).foregroundStyle(verdict.color)
            VStack(alignment: .leading, spacing: 4) {
                Text(verdict.title).font(.footnote.weight(.semibold)).foregroundStyle(vgCompatInk)
                Text(summary).font(.caption).foregroundStyle(vgCompatSubInk).fixedSize(horizontal: false, vertical: true)
            }
        }
        .padding(12)
        .frame(maxWidth: .infinity, alignment: .leading)
        .background(vgCompatWarm, in: RoundedRectangle(cornerRadius: 13))
        .accessibilityElement(children: .combine)
        .accessibilityLabel("JIT 状态：" + verdict.title)
    }

    private func probeRows(_ current: VGCompatJITProbeResult) -> some View {
        let timeText = VGCompatJITProbe.timeText(current.time)
        let deviceText = UIDevice.current.model + " · " + UIDevice.current.systemName + " " + UIDevice.current.systemVersion
        let debugText: String
        if current.debugged {
            debugText = "CS_DEBUGGED 已置位（调试器附加中）"
        } else if current.csFlagsValid {
            debugText = "CS_DEBUGGED 未置位"
        } else {
            debugText = "csops 调用失败"
        }
        let debugColor: Color = current.debugged ? current.verdict.color : vgCompatInk
        let flagsText = current.csFlagsValid ? String(format: "0x%x", current.csFlags) : "未读到"
        let profileText = current.profileFound ? "已读取 entitlements" : "未找到（可能由 TrollStore / LiveContainer 等重签）"
        let rwxText = current.mapRwxOk ? "通过：mmap(RWX) 探测成功" : "未通过：" + current.mapRwxErrnoText
        let jitText = current.mapJitOk ? "通过：mmap(MAP_JIT, RWX) 成功" : "未通过：" + current.mapJitErrnoText
        let wpText = current.writeProtectSupported ? "支持 pthread_jit_write_protect" : "不支持或未探测到"
        let jbText = current.jailbreakHints.isEmpty ? "未发现常见越狱路径" : current.jailbreakHints.joined(separator: "、")
        let envText = current.runtimeHints.isEmpty ? "无特殊线索" : current.runtimeHints.joined(separator: "；")
        return VStack(alignment: .leading, spacing: 8) {
            VStack(alignment: .leading, spacing: 8) {
                infoRow("探测时间", timeText)
                infoRow("设备与系统", deviceText)
                infoRow("调试器标志", debugText, valueColor: debugColor)
                infoRow("csops 标志", flagsText)
                infoRow("嵌入描述文件", profileText)
                infoRow("get-task-allow", VGCompatJITProbe.boolText(current.getTaskAllow))
                infoRow("dynamic-codesigning", VGCompatJITProbe.boolText(current.dynamicCodesigning))
            }
            Divider()
            VStack(alignment: .leading, spacing: 8) {
                infoRow("allow-jit", VGCompatJITProbe.boolText(current.allowJIT))
                infoRow("映射探测 A", rwxText)
                infoRow("映射探测 B", jitText)
                infoRow("JIT 写保护", wpText)
                infoRow("越狱线索", jbText)
                infoRow("运行环境线索", envText)
            }
        }
    }

    private func infoRow(_ title: String, _ value: String, valueColor: Color = vgCompatInk) -> some View {
        HStack(alignment: .firstTextBaseline, spacing: 10) {
            Text(title)
                .font(.caption)
                .foregroundStyle(.secondary)
                .frame(width: 104, alignment: .leading)
            Text(value)
                .font(.footnote.weight(.medium))
                .foregroundStyle(valueColor)
                .fixedSize(horizontal: false, vertical: true)
            Spacer(minLength: 0)
        }
        .accessibilityElement(children: .combine)
    }

    // MARK: 启用开关

    private var toggleSection: some View {
        Section {
            Toggle(isOn: $compatEnabled) {
                VStack(alignment: .leading, spacing: 2) {
                    Text("启用兼容运行时（备用）")
                    Text("默认关闭 · 仅保存偏好 · 不启动 JIT").font(.caption).foregroundStyle(.secondary)
                }
            }
            .accessibilityLabel("启用兼容运行时（备用，仅保存偏好，不启动 JIT）")
            Text(compatEnabled ? "已保存为开启：当前版本仍只保存偏好，不启动 JIT，也不改变现有游戏启动流程。" : "当前关闭：所有游戏按原生引擎路由启动。")
                .font(.footnote)
                .foregroundStyle(.secondary)
                .fixedSize(horizontal: false, vertical: true)
        } header: {
            Text("启用开关")
        } footer: {
            Text("原生引擎优先，兼容运行时备用。开关写入本机偏好键并同步到 core 兼容运行时（vg_compat_apply）；不会自动对游戏启动 JIT，也不修改游戏文件。")
        }
    }

    // MARK: R10-02 运行时开关 + 真实执行入口

    private var runtimeExecSection: some View {
        Section {
            Toggle(isOn: $compatJITEnabled) {
                VStack(alignment: .leading, spacing: 2) {
                    Text("启用 C2 JIT 层（x86→ARM64）")
                    Text("关闭后始终走 IA-32 解释器").font(.caption).foregroundStyle(.secondary)
                }
            }
            .accessibilityLabel("启用 C2 JIT 层（x86 到 ARM64）")
            Picker("执行层", selection: $compatTier) {
                ForEach(VGCompatRuntimeTier.allCases) { tier in
                    Text(tier.title).tag(tier.rawValue)
                }
            }
            Button {
                runRuntimeSelfTest()
            } label: {
                Label("运行兼容运行时自检（真实执行）", systemImage: "play.circle")
                    .frame(minHeight: 36)
            }
            .accessibilityLabel("运行兼容运行时自检（真实执行入口）")
            if let s = runtimeSelfTestSummary {
                Text(s).font(.footnote).foregroundStyle(vgCompatSubInk).fixedSize(horizontal: false, vertical: true)
            }
            if let cs = coreProbeSummary {
                Text(cs).font(.caption).foregroundStyle(vgCompatSubInk).fixedSize(horizontal: false, vertical: true)
            }
        } header: {
            Text("运行时开关与真实执行")
        } footer: {
            Text("开关同步到 core 兼容运行时并输出 compat.runtime.state 日志；自检把内嵌 IA-32 小程序分别交给解释器与 C2 JIT 层执行（x86→IR→AArch64，非 ARM64 宿主由 A64 子集执行器验证），compat.jit.probe / compat.exec.selftest 日志行写入 vgemu.log。R11 起 selftest 用例扩到 10 个（原 5 + 内存存/取、栈 push/pop、call/ret、无符号 cmp 循环、按位运算），probe 新增原生执行自检字段 native_exec（执行 movz w0,#0x1234; ret）与 selftest_cases。")
        }
    }

    // MARK: R12-16 C3 Metal 上传 + C4 AVAudioEngine 拉取路径（compat 段）

    private var compatGraphicsAudioSection: some View {
        Section {
            Button {
                runMetalUploadSelfTest()
            } label: {
                Label("C3 present → Metal 纹理上传自检（bgra8Unorm 8x8，回读逐像素比对）", systemImage: "square.stack.3d.up")
                    .frame(minHeight: 36)
            }
            .accessibilityLabel("运行 C3 present 到 Metal 纹理上传自检")
            Button {
                runAudioEngineSelfTest()
            } label: {
                Label("C4 ring → AVAudioEngine 拉取路径离线自检（AVAudioSourceNode 拉取 16 帧）", systemImage: "waveform")
                    .frame(minHeight: 36)
            }
            .accessibilityLabel("运行 C4 ring 到 AVAudioEngine 拉取路径离线自检")
            if let s = metalAudioSummary {
                Text(s).font(.footnote).foregroundStyle(vgCompatSubInk).fixedSize(horizontal: false, vertical: true)
            }
        } header: {
            Text("R12 图形/音频桥（C3 Metal 上传 · C4 AVAudioEngine）")
        } footer: {
            Text("C3：compat present 钩子把 C3 软光栅呈现帧（BGRA）交给 VGCompatMetalFrameUploader，经 MTLTexture.replace 上传到 bgra8Unorm 纹理并回读逐像素比对，present hash（FNV-1a）仍作为帧指纹记录；C4：VgAudioHost 把 C4 混音器/流式 PCM ring 暴露为拉取源，AVAudioSourceNode 渲染回调调用 vg_audio_host_pull_f32 取立体声 float 帧。自检日志写入 vgemu.log（compat.c3.metal.upload / compat.c4.audio.host）。")
        }
    }

    private func runMetalUploadSelfTest() {
        let r = VGCompatMetalFrameUploader.shared.runSelfTest()
        VGLog.write("compat.c3.metal.upload selftest ok=\(r.ok ? 1 : 0) detail=\(r.message)")
        let a = VGCompatAudioEnginePlayer.shared.runOfflineSelfTest()
        VGLog.write("compat.c4.audio.host offline_selftest ok=\(a ? 1 : 0) detail=\(VGCompatAudioEnginePlayer.shared.selfTestSummary)")
        metalAudioSummary = r.message + " · " + VGCompatAudioEnginePlayer.shared.selfTestSummary
    }

    private func runAudioEngineSelfTest() {
        let ok = VGCompatAudioEnginePlayer.shared.runOfflineSelfTest()
        VGLog.write("compat.c4.audio.host offline_selftest ok=\(ok ? 1 : 0) detail=\(VGCompatAudioEnginePlayer.shared.selfTestSummary)")
        metalAudioSummary = VGCompatAudioEnginePlayer.shared.selfTestSummary
    }

    // MARK: 启用指引

    private var guideSection: some View {
        Section {
            ForEach(VGCompatJITGuide.routes) { route in
                DisclosureGroup {
                    guideBody(route)
                } label: {
                    routeLabel(route)
                }
            }
        } header: {
            Text("启用指引")
        } footer: {
            Text("所有路线只在本机生效，不串流、不上传，也不修改游戏文件。不同系统版本与工具版本的菜单名称可能不同，以真机为准；涉及越狱、漏洞或重签时请自行确认设备与账号条件。")
        }
    }

    private func routeLabel(_ route: VGCompatJITRouteGuide) -> some View {
        VStack(alignment: .leading, spacing: 5) {
            Text(route.title)
                .font(.subheadline.weight(.semibold))
                .foregroundStyle(vgCompatInk)
                .fixedSize(horizontal: false, vertical: true)
            Text(route.badge)
                .font(.caption2.weight(.semibold))
                .foregroundStyle(vgCompatAccent)
                .padding(.horizontal, 8)
                .padding(.vertical, 3)
                .background(vgCompatWarm, in: Capsule())
        }
        .padding(.vertical, 2)
    }

    private func guideBody(_ route: VGCompatJITRouteGuide) -> some View {
        VStack(alignment: .leading, spacing: 8) {
            Text(route.summary)
                .font(.footnote)
                .foregroundStyle(vgCompatSubInk)
                .fixedSize(horizontal: false, vertical: true)
            ForEach(Array(route.steps.enumerated()), id: \.offset) { item in
                stepRow(index: item.offset + 1, text: item.element)
            }
            if !route.verify.isEmpty {
                Text("验证：" + route.verify)
                    .font(.footnote.weight(.medium))
                    .foregroundStyle(vgCompatInk)
                    .fixedSize(horizontal: false, vertical: true)
            }
            if !route.caveat.isEmpty {
                Text("注意：" + route.caveat)
                    .font(.caption)
                    .foregroundStyle(vgCompatSubInk)
                    .fixedSize(horizontal: false, vertical: true)
            }
        }
        .padding(.vertical, 4)
    }

    private func stepRow(index: Int, text: String) -> some View {
        HStack(alignment: .top, spacing: 8) {
            Text(String(index))
                .font(.caption2.weight(.bold))
                .foregroundStyle(.white)
                .frame(width: 20, height: 20)
                .background(vgCompatAccent, in: Circle())
            Text(text)
                .font(.footnote)
                .foregroundStyle(vgCompatInk)
                .fixedSize(horizontal: false, vertical: true)
        }
        .accessibilityElement(children: .combine)
    }

    // MARK: 样本兼容列表

    private var samplesSection: some View {
        let native = VGCompatJITGuide.samples.filter { $0.route == .native }
        let compat = VGCompatJITGuide.samples.filter { $0.route == .compat }
        let unsupported = VGCompatJITGuide.samples.filter { $0.route == .unsupported }
        return Section {
            sampleGroup(title: "原生引擎（无需 JIT，默认推荐）", items: native)
            sampleGroup(title: "兼容运行时备用（需 JIT，尚未接入启动流程）", items: compat)
            sampleGroup(title: "暂不支持 / 评估中", items: unsupported)
        } header: {
            Text("样本兼容列表")
        } footer: {
            Text("状态来自 Moonreel 开发期回归与只读分析（R9 时点），逐游戏如实标注，不代表真机手测通过。")
        }
    }

    @ViewBuilder
    private func sampleGroup(title: String, items: [VGCompatSample]) -> some View {
        if !items.isEmpty {
            Text(title)
                .font(.caption.weight(.semibold))
                .foregroundStyle(vgCompatAccent)
                .padding(.top, 4)
            ForEach(items) { item in
                sampleRow(item)
            }
        }
    }

    private func sampleRow(_ item: VGCompatSample) -> some View {
        VStack(alignment: .leading, spacing: 5) {
            Text(item.title)
                .font(.subheadline.weight(.semibold))
                .foregroundStyle(vgCompatInk)
                .fixedSize(horizontal: false, vertical: true)
            Text(item.engine + " · " + item.arch)
                .font(.caption)
                .foregroundStyle(.secondary)
                .fixedSize(horizontal: false, vertical: true)
            HStack(spacing: 6) {
                Text(item.status)
                    .font(.caption2.weight(.semibold))
                    .foregroundStyle(.white)
                    .padding(.horizontal, 8)
                    .padding(.vertical, 3)
                    .background(item.route.color, in: Capsule())
                Text(item.route.title)
                    .font(.caption2)
                    .foregroundStyle(item.route.color)
            }
            Text(item.note)
                .font(.caption)
                .foregroundStyle(vgCompatSubInk)
                .fixedSize(horizontal: false, vertical: true)
        }
        .padding(.vertical, 4)
        .accessibilityElement(children: .combine)
    }

    // MARK: 说明

    private var footnoteSection: some View {
        Section {
            Text("本页数据与探测结果只保存在本机，不联网、不串流。样本列表为内置静态清单，引擎与游戏名称仅用于说明运行路线；未在真机上做全量手测，实测步骤见真机操作手册。")
                .font(.footnote)
                .foregroundStyle(.secondary)
                .fixedSize(horizontal: false, vertical: true)
        } header: {
            Text("说明")
        }
    }

    // MARK: 探测动作

    private func autoProbeIfNeeded() {
        guard !didAutoProbe else { return }
        didAutoProbe = true
        runProbe()
    }

    private func runProbe() {
        let result = VGCompatJITProbe.run()
        probe = result
        VGLog.write(result.logLine)
        syncRuntimeSwitches(logProbe: true)
    }

    /// R10-02：把 App 开关同步到 core 兼容运行时；logProbe=true 时追加 core 侧 compat.jit.probe / compat.runtime.state 行。
    private func syncRuntimeSwitches(logProbe: Bool) {
        VGCompatBridge.apply(enabled: compatEnabled, jitEnabled: compatJITEnabled, tier: compatTier)
        for line in VGCompatBridge.drainLogLines() { VGLog.write(line) }
        if logProbe {
            let text = VGCompatBridge.probeText()
            let lines = text.components(separatedBy: "\n").filter { !$0.isEmpty }
            for line in lines { VGLog.write(line) }
            updateCoreProbeSummary(text)
        }
    }

    /// R11-14：从 core 的 compat.jit.probe 行提取原生执行自检字段（native_exec / native_exec_mode / native_exec_eax / selftest_cases）。
    private func updateCoreProbeSummary(_ text: String) {
        var fields: [String: String] = [:]
        for line in text.components(separatedBy: "\n") where line.hasPrefix("compat.jit.probe ") {
            for tok in line.split(separator: " ") {
                let parts = tok.split(separator: "=", maxSplits: 1, omittingEmptySubsequences: false)
                if parts.count == 2 { fields[String(parts[0])] = String(parts[1]) }
            }
        }
        guard let ok = fields["native_exec"], let mode = fields["native_exec_mode"],
              let eax = fields["native_exec_eax"], let cases = fields["selftest_cases"],
              let ready = fields["jit_ready"] else { return }
        coreProbeSummary = "core 探测：jit_ready=\(ready) · 原生执行自检 native_exec=\(ok)（eax=\(eax) mode=\(mode)）· compat.exec.selftest 用例=\(cases)（解释器 + JIT 两轮）"
    }

    /// R10-02：真实执行入口自检（内嵌 guest 解释器 pass + C2 JIT tier pass），日志写入 VGLog。
    /// R11-14：用例 5→10，两轮共 20 项断言；摘要里显示用例数与日志行数（10 interp + 10 jit + 1 summary = 21 行）。
    private func runRuntimeSelfTest() {
        syncRuntimeSwitches(logProbe: false)
        let r = VGCompatBridge.selfTest()
        for line in r.lines { VGLog.write(line) }
        let verdict = (r.rc == 0) ? "通过" : "未通过"
        let cases = (r.pass + r.fail) / 2
        runtimeSelfTestSummary = "真实执行自检：\(verdict) · pass=\(r.pass) fail=\(r.fail)（\(cases) 用例 × 解释器/JIT 两轮） · 日志 \(r.lines.count) 行已写入 vgemu.log"
        VGLog.write("compat.exec.selftest ios_view rc=\(r.rc) pass=\(r.pass) fail=\(r.fail) cases=\(cases) lines=\(r.lines.count)")
    }
}

// MARK: - R12-16 compat 段：C3 present → Metal 纹理上传（Swift 钩子）
// 通过 @_silgen_name 直接调用 core/compat 的 C 符号（gfx_bridge.c: vg_gfx_metal_sink_selftest）。
// C 侧 vg_gfx_present_sink 在每条 PRESENT 指令把呈现帧（BGRA, w*h）交给回调；本类把它 MTLTexture.replace 到
// bgra8Unorm 纹理（可挂到 CAMetalLayer 的 drawable），并支持 getBytes 回读做逐像素断言。

private typealias VGCompatMetalUploadCb = @convention(c) (UnsafeMutableRawPointer?, UnsafePointer<UInt32>?, UInt32, UInt32, UInt32) -> Void

@_silgen_name("vg_gfx_metal_sink_selftest")
private func vgCompatMetalSinkSelftest(_ fn: VGCompatMetalUploadCb?, _ user: UnsafeMutableRawPointer?,
                                       _ outPx: UnsafeMutablePointer<UInt32>?, _ outCap: UInt32,
                                       _ outW: UnsafeMutablePointer<UInt32>?, _ outH: UnsafeMutablePointer<UInt32>?,
                                       _ outHash: UnsafeMutablePointer<UInt32>?, _ outUploads: UnsafeMutablePointer<UInt32>?,
                                       _ outBytes: UnsafeMutablePointer<UInt64>?) -> Int32

private func vgCompatMetalUploadCallback(_ user: UnsafeMutableRawPointer?, _ px: UnsafePointer<UInt32>?, _ w: UInt32, _ h: UInt32, _ hash: UInt32) {
    guard let px = px, w > 0, h > 0 else {
        if let user = user { user.assumingMemoryBound(to: Bool.self).pointee = false }
        return
    }
    let ok = VGCompatMetalFrameUploader.shared.upload(bgra: px, width: Int(w), height: Int(h), hash: hash)
    if let user = user { user.assumingMemoryBound(to: Bool.self).pointee = ok }
}

final class VGCompatMetalFrameUploader {
    static let shared = VGCompatMetalFrameUploader()
    private var device: MTLDevice? = MTLCreateSystemDefaultDevice()
    private var commandQueue: MTLCommandQueue?
    private var texture: MTLTexture?
    private(set) var uploads = 0
    private(set) var lastWidth = 0
    private(set) var lastHeight = 0
    private(set) var lastHash: UInt32 = 0
    private(set) var lastSelfTestOK = false

    /// 把一帧 BGRA 像素（0xAARRGGBB，w*h 个 32-bit 字）上传到 bgra8Unorm 纹理（尺寸变化时重建）。
    @discardableResult
    func upload(bgra: UnsafePointer<UInt32>, width: Int, height: Int, hash: UInt32) -> Bool {
        guard width > 0, height > 0, width <= 4096, height <= 4096 else { return false }
        let dev = device ?? MTLCreateSystemDefaultDevice()
        guard let gpu = dev else { return false }
        device = gpu
        if commandQueue == nil { commandQueue = gpu.makeCommandQueue() }
        if texture == nil || texture!.width != width || texture!.height != height {
            let desc = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .bgra8Unorm, width: width, height: height, mipmapped: false)
            desc.usage = [.shaderRead, .renderTarget]
            desc.storageMode = .shared
            texture = gpu.makeTexture(descriptor: desc)
        }
        guard let tex = texture else { return false }
        let region = MTLRegionMake2D(0, 0, width, height)
        tex.replace(region: region, mipmapLevel: 0, withBytes: bgra, bytesPerRow: width * 4)
        uploads += 1
        lastWidth = width
        lastHeight = height
        lastHash = hash
        return true
    }

    /// 从最近上传的纹理读回 BGRA 像素（回读断言 / 调试）。
    func readBack() -> [UInt32] {
        guard let tex = texture else { return [] }
        let w = tex.width, h = tex.height
        var out = [UInt32](repeating: 0, count: w * h)
        out.withUnsafeMutableBytes { raw in
            if let base = raw.baseAddress {
                tex.getBytes(base, bytesPerRow: w * 4, from: MTLRegionMake2D(0, 0, w, h), mipmapLevel: 0)
            }
        }
        return out
    }

    /// 可选：把上传的纹理 blit 到 CAMetalLayer 的 drawable 并 present（真机接入时的展示路径）。
    @discardableResult
    func present(to layer: CAMetalLayer) -> Bool {
        guard let tex = texture, let queue = commandQueue, let drawable = layer.nextDrawable() else { return false }
        let dst = drawable.texture
        guard dst.width == tex.width, dst.height == tex.height, let cmd = queue.makeCommandBuffer(), let blit = cmd.makeBlitCommandEncoder() else { return false }
        blit.copy(from: tex, sourceSlice: 0, sourceLevel: 0, sourceOrigin: MTLOrigin(x: 0, y: 0, z: 0), sourceSize: MTLSize(width: tex.width, height: tex.height, depth: 1),
                  to: dst, destinationSlice: 0, destinationLevel: 0, destinationOrigin: MTLOrigin(x: 0, y: 0, z: 0))
        blit.endEncoding()
        cmd.present(drawable)
        cmd.commit()
        return true
    }

    /// 自检：C 侧跑一个 8x8 计划（clear + fill + 2x2→4x4 stretch-blit + PRESENT），钩子把帧上传到 Metal 纹理，
    /// 再 getBytes 读回与 C 侧给出的像素逐字比对；同时核对 present hash 仍与 C3 统计一致。
    func runSelfTest() -> (ok: Bool, message: String) {
        var uploaderOK = true
        var px = [UInt32](repeating: 0, count: 64)
        var w: UInt32 = 0, h: UInt32 = 0, hash: UInt32 = 0, uploads: UInt32 = 0
        var bytes: UInt64 = 0
        let ran = withUnsafeMutablePointer(to: &uploaderOK) { flagPtr -> Int32 in
            px.withUnsafeMutableBufferPointer { buf in
                vgCompatMetalSinkSelftest(vgCompatMetalUploadCallback, UnsafeMutableRawPointer(flagPtr), buf.baseAddress, UInt32(buf.count), &w, &h, &hash, &uploads, &bytes)
            }
        }
        let cOK = ran == 6 && uploaderOK && uploads == 1 && bytes == 256 && w == 8 && h == 8 && self.lastHash == hash && self.lastWidth == 8 && self.lastHeight == 8
        let rb = (cOK && self.device != nil) ? readBack() : []
        let rbOK = rb.count == px.count && rb == px
        let ok = cOK && rbOK
        lastSelfTestOK = ok
        let msg = ok
            ? "C3 present→Metal 上传自检通过：8x8 bgra8Unorm replace + 回读逐像素一致 hash=0x\(String(format: "%08x", hash)) uploads=\(uploads) bytes=\(bytes)"
            : "C3 present→Metal 上传自检未通过：ran=\(ran) uploaderOK=\(uploaderOK ? 1 : 0) uploads=\(uploads) w=\(w) h=\(h) hash=0x\(String(format: "%08x", hash)) readback=\(rbOK ? 1 : 0) device=\(device != nil ? 1 : 0)"
        return (ok, msg)
    }
}

// MARK: - R12-16 compat 段：C4 ring → AVAudioEngine 播放路径（Swift 侧）
// VgAudioHost（media_bridge.c）把 C4 混音器 + 流式 PCM ring 暴露为拉取源；AVAudioSourceNode 的渲染回调按
// AVAudioEngine 的帧数调用 vg_audio_host_pull_f32() 取立体声 float 帧并写入各声道 AudioBuffer。

@_silgen_name("vg_audio_host_create") private func vgCompatAudioHostCreate(_ outRate: UInt32) -> UnsafeMutableRawPointer?
@_silgen_name("vg_audio_host_destroy") private func vgCompatAudioHostDestroy(_ host: UnsafeMutableRawPointer?)
@_silgen_name("vg_audio_host_play_pcm") private func vgCompatAudioHostPlayPCM(_ host: UnsafeMutableRawPointer?, _ mono: UnsafePointer<Int16>?, _ frames: UInt32, _ srcRate: UInt32, _ loop: Int32, _ gainQ8: Int32, _ panQ8: Int32) -> Int32
@_silgen_name("vg_audio_host_ring_write") private func vgCompatAudioHostRingWrite(_ host: UnsafeMutableRawPointer?, _ mono: UnsafePointer<Int16>?, _ n: UInt32) -> UInt32
@_silgen_name("vg_audio_host_pull_f32") private func vgCompatAudioHostPullF32(_ host: UnsafeMutableRawPointer?, _ outInterleaved: UnsafeMutablePointer<Float>?, _ frames: UInt32) -> UInt32
@_silgen_name("vg_audio_host_stats") private func vgCompatAudioHostStats(_ host: UnsafeMutableRawPointer?, _ pulls: UnsafeMutablePointer<UInt64>?, _ frames: UnsafeMutablePointer<UInt64>?, _ active: UnsafeMutablePointer<UInt32>?, _ peak: UnsafeMutablePointer<UInt32>?)

final class VGCompatAudioEnginePlayer {
    static let shared = VGCompatAudioEnginePlayer()
    private let sampleRate: Double = 48000
    private var engine: AVAudioEngine?
    private var sourceNode: AVAudioSourceNode?
    private var host: UnsafeMutableRawPointer? // VgAudioHost *
    private(set) var running = false
    private(set) var lastError: String?
    private(set) var pullCallbacks = 0
    private(set) var selfTestOK = false
    private(set) var selfTestSummary = "未运行"

    private func ensureHost() -> UnsafeMutableRawPointer? {
        if host == nil { host = vgCompatAudioHostCreate(UInt32(sampleRate)) }
        return host
    }

    /// 启动 AVAudioEngine + AVAudioSourceNode；渲染回调从 C4 混音器/ring 拉取立体声 float 帧。
    @discardableResult
    func start() -> Bool {
        if running { return true }
        guard let h = ensureHost() else { lastError = "VgAudioHost 创建失败"; return false }
        guard let format = AVAudioFormat(standardFormatWithSampleRate: sampleRate, channels: 2) else { lastError = "AVAudioFormat 创建失败"; return false }
        let node = AVAudioSourceNode(format: format) { [weak self] _, _, frameCount, audioBufferList -> OSStatus in
            let abl = UnsafeMutableAudioBufferListPointer(audioBufferList)
            let frames = Int(frameCount)
            var pulled = 0
            if let hostPtr = self?.host {
                var tmp = [Float](repeating: 0, count: max(frames, 1) * 2) // 原型：渲染回调内分配缓冲（初版接入，非实时安全）
                pulled = Int(vgCompatAudioHostPullF32(hostPtr, &tmp, UInt32(frames)))
                tmp.withUnsafeBufferPointer { src in
                    for (ch, buffer) in abl.enumerated() {
                        guard let dst = buffer.mData?.assumingMemoryBound(to: Float.self) else { continue }
                        let c = min(ch, 1)
                        for f in 0..<frames { dst[f] = f < pulled ? src[f * 2 + c] : 0 }
                    }
                }
            } else {
                for (_, buffer) in abl.enumerated() {
                    if let dst = buffer.mData?.assumingMemoryBound(to: Float.self) { for f in 0..<frames { dst[f] = 0 } }
                }
            }
            self?.pullCallbacks += 1
            _ = h
            return noErr
        }
        let eng = AVAudioEngine()
        eng.attach(node)
        eng.connect(node, to: eng.mainMixerNode, format: format)
        eng.prepare()
        do {
            try eng.start()
        } catch {
            lastError = "AVAudioEngine 启动失败: \(error.localizedDescription)"
            return false
        }
        engine = eng
        sourceNode = node
        running = true
        return true
    }

    func stop() {
        engine?.stop()
        engine = nil
        sourceNode = nil
        running = false
    }

    /// 播放一段单声道 int16 PCM（写入 C4 混音器 voice；pcm 由 C 侧拷贝保存）。
    @discardableResult
    func play(mono: [Int16], rate: UInt32 = 48000, loop: Bool = false, gainQ8: Int32 = 256, panQ8: Int32 = 0) -> Int32 {
        guard let h = ensureHost() else { return -1 }
        return mono.withUnsafeBufferPointer { buf in
            vgCompatAudioHostPlayPCM(h, buf.baseAddress, UInt32(mono.count), rate, loop ? 1 : 0, gainQ8, panQ8)
        }
    }

    /// 写入 C4 流式 PCM ring（首次写入时打开 ring 声道，AVAudioSourceNode 拉取路径消费它）。
    @discardableResult
    func feedRing(mono: [Int16]) -> UInt32 {
        guard let h = ensureHost() else { return 0 }
        return mono.withUnsafeBufferPointer { buf in vgCompatAudioHostRingWrite(h, buf.baseAddress, UInt32(mono.count)) }
    }

    /// 离线自检（不启动 AVAudioEngine）：4 帧循环 PCM 进 C4 混音器，拉取 16 帧 float，验证 L/R、循环与统计；
    /// 再验证 ring_write → 拉取路径。真机 AVAudioEngine 启动后的回调计数见 pullCallbacks。
    @discardableResult
    func runOfflineSelfTest() -> Bool {
        guard let h = vgCompatAudioHostCreate(48000) else { selfTestOK = false; selfTestSummary = "VgAudioHost 创建失败"; return false }
        defer { vgCompatAudioHostDestroy(h) }
        let clip: [Int16] = [1000, -1000, 500, -500]
        let v = clip.withUnsafeBufferPointer { vgCompatAudioHostPlayPCM(h, $0.baseAddress, 4, 48000, 1, 256, 0) }
        var out = [Float](repeating: 0, count: 32)
        let n = Int(vgCompatAudioHostPullF32(h, &out, 16))
        var pulls: UInt64 = 0, frames: UInt64 = 0, active: UInt32 = 0, peak: UInt32 = 0
        vgCompatAudioHostStats(h, &pulls, &frames, &active, &peak)
        let expectL = Float(1000) / 32768.0
        let mixerOK = v == 0 && n == 16 && abs(out[0] - expectL) < 0.00001 && abs(out[1] - expectL) < 0.00001 && abs(out[8] - expectL) < 0.00001 && out[2] < 0 && peak == 1000 && active == 1 && pulls == 1 && frames == 16
        let ramp: [Int16] = (0..<32).map { Int16($0 * 10) }
        let wr = ramp.withUnsafeBufferPointer { vgCompatAudioHostRingWrite(h, $0.baseAddress, UInt32($0.count)) }
        var ringOut = [Float](repeating: 0, count: 32)
        let rn = Int(vgCompatAudioHostPullF32(h, &ringOut, 16))
        let expectR = Float(150) / 32768.0
        let ringOK = wr == 32 && rn == 16 && abs(ringOut[0]) < 0.00001 && abs(ringOut[30] - expectR) < 0.00001 && abs(ringOut[31] - expectR) < 0.00001
        let ok = mixerOK && ringOK
        selfTestOK = ok
        selfTestSummary = ok
            ? "C4→AVAudioEngine 拉取自检通过：mixer 4 帧循环→pull_f32 16 帧（L=R=1000/32768, peak=1000）+ ring 32 采样→16 帧（末帧 150/32768）"
            : "C4→AVAudioEngine 拉取自检未通过：mixerOK=\(mixerOK ? 1 : 0) ringOK=\(ringOK ? 1 : 0) v=\(v) n=\(n) rn=\(rn) peak=\(peak)"
        return ok
    }

    deinit {
        stop()
        if let h = host { vgCompatAudioHostDestroy(h); host = nil }
    }
}

