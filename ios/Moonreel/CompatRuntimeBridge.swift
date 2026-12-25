// Moonreel iOS — 兼容运行时桥（R10-02，纯 Swift 包装）
// 通过 @_silgen_name 直接调用 CompatRuntimeBridge.mm 的 C 符号（与 CompatRuntimeView.swift 探测 csops 的写法一致），
// 因此无需改动 CoreBridge.h / Moonreel-Bridging-Header.h。XcodeGen 的 sources: Moonreel 会自动收录本文件。
import Foundation

// C 符号（CompatRuntimeBridge.mm，extern "C"）
@_silgen_name("VGCompatRuntimeProbeText")
private func vgCompatRuntimeProbeText() -> UnsafePointer<CChar>?
@_silgen_name("VGCompatRuntimeApply")
private func vgCompatRuntimeApply(_ enabled: Int32, _ jitEnabled: Int32, _ tier: Int32)
@_silgen_name("VGCompatRuntimeSelfTest")
private func vgCompatRuntimeSelfTest(_ passOut: UnsafeMutablePointer<Int32>?, _ failOut: UnsafeMutablePointer<Int32>?) -> Int32
@_silgen_name("VGCompatRuntimeLastLogText")
private func vgCompatRuntimeLastLogText() -> UnsafePointer<CChar>?
@_silgen_name("VGCompatRuntimeRunPE")
private func vgCompatRuntimeRunPE(_ path: UnsafePointer<CChar>?) -> Int32

enum VGCompatRuntimeTier: Int, CaseIterable, Identifiable {
    case auto = 0
    case interp = 1
    case jit = 2
    var id: Int { rawValue }
    var title: String {
        switch self {
        case .auto: return "自动（有 JIT 权限用 JIT，否则解释器）"
        case .interp: return "仅解释器（IA-32）"
        case .jit: return "JIT 优先（C2 x86→ARM64）"
        }
    }
    var logName: String {
        switch self {
        case .auto: return "auto"
        case .interp: return "interp"
        case .jit: return "jit"
        }
    }
}

enum VGCompatBridge {
    static func probeText() -> String {
        guard let p = vgCompatRuntimeProbeText() else { return "" }
        return String(cString: p)
    }

    /// 应用运行时开关（core 侧全局开关 + compat.runtime.state 日志行写入缓冲/NSLog）。
    static func apply(enabled: Bool, jitEnabled: Bool, tier: Int) {
        vgCompatRuntimeApply(enabled ? 1 : 0, jitEnabled ? 1 : 0, Int32(tier))
    }

    /// 读取上一次 Apply / SelfTest 产生的 compat.* 日志行（换行分隔）。
    static func drainLogLines() -> [String] {
        guard let p = vgCompatRuntimeLastLogText() else { return [] }
        let s = String(cString: p)
        if s.isEmpty { return [] }
        return s.split(separator: "\n", omittingEmptySubsequences: true).map(String.init)
    }

    /// 真实执行自检：内嵌 IA-32 guest 先解释器、再挂 C2 JIT tier 各跑一遍。
    static func selfTest() -> (rc: Int32, pass: Int32, fail: Int32, lines: [String]) {
        var pass: Int32 = 0
        var fail: Int32 = 0
        let rc = vgCompatRuntimeSelfTest(&pass, &fail)
        return (rc, pass, fail, drainLogLines())
    }

    /// 可选：在沙盒内直接执行 PE32 x86 文件（真实执行入口，带 compat.exec.pe 日志）。
    static func runPE(path: String) -> (rc: Int32, lines: [String]) {
        let rc = path.withCString { vgCompatRuntimeRunPE($0) }
        return (rc, drainLogLines())
    }
}
