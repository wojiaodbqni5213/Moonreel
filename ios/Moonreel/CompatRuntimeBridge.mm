// Moonreel iOS — 兼容运行时桥（R10-02，ObjC++）
// 把 core 的 compat 运行时（vgemu/compat/compat_runtime.h）暴露为纯 C 符号，供 CompatRuntimeBridge.swift 以
// @_silgen_name 调用：无需修改 CoreBridge.h/mm 或桥接头。
// 日志：core 的 compat.* 行先写入本文件的线程安全缓冲，再经 NSLog 输出；Swift 侧读出后写入 VGLog（Documents/vgemu.log）。
// 只做开关保存 + 探测 + 内嵌 guest 自检（真实 IA-32 解释器 / C2 JIT 执行路径）；不启动游戏、不写游戏目录。
#include <Foundation/Foundation.h>
#include <string>
#include <vector>
#include <mutex>

#include "vgemu/compat/compat_runtime.h"

static std::mutex g_vgCompatLogMu;
static std::vector<std::string> g_vgCompatLogLines;

static void VGCompatBridgeSink(const char *line, void *user) {
    (void)user;
    if (!line) return;
    {
        std::lock_guard<std::mutex> lk(g_vgCompatLogMu);
        if (g_vgCompatLogLines.size() < 256) g_vgCompatLogLines.push_back(std::string(line));
    }
    NSLog(@"[compat] %s", line);
}

static std::string VGCompatBridgeJoinLines(void) {
    std::lock_guard<std::mutex> lk(g_vgCompatLogMu);
    std::string out;
    for (size_t i = 0; i < g_vgCompatLogLines.size(); i++) {
        if (i) out += "\n";
        out += g_vgCompatLogLines[i];
    }
    return out;
}

extern "C" {

// 探测文本（两行：compat.jit.probe ... 与 compat.runtime.state ...）。返回静态缓冲，调用方立即拷贝。
const char *VGCompatRuntimeProbeText(void) {
    static char buf[1024];
    vg_compat_probe_text(buf, sizeof(buf));
    return buf;
}

// 保存/应用运行时开关（enabled / jitEnabled / tier: 0=auto 1=interp 2=jit）；产生 compat.runtime.state 日志行。
void VGCompatRuntimeApply(int enabled, int jitEnabled, int tier) {
    vg_compat_set_log(VGCompatBridgeSink, NULL);
    {
        std::lock_guard<std::mutex> lk(g_vgCompatLogMu);
        g_vgCompatLogLines.clear();
    }
    vg_compat_apply(enabled, jitEnabled, tier);
}

// 真实执行入口自检：内嵌 IA-32 guest 先走解释器、再挂 C2 JIT tier 各跑一遍（5 用例 x 2 pass）。
// 返回 0 表示全部通过；pass/fail 出参给出计数；compat.exec.selftest 日志行写入缓冲（可经 LastLogText 读取）。
int VGCompatRuntimeSelfTest(int *passOut, int *failOut) {
    vg_compat_set_log(VGCompatBridgeSink, NULL);
    {
        std::lock_guard<std::mutex> lk(g_vgCompatLogMu);
        g_vgCompatLogLines.clear();
    }
    VgCompatRunResult r;
    int rc = vg_compat_selftest(&r);
    if (passOut) *passOut = r.pass;
    if (failOut) *failOut = r.fail;
    return rc;
}

// 上一次 Apply / SelfTest 产生的日志行（换行分隔；空串表示无）。
const char *VGCompatRuntimeLastLogText(void) {
    static std::string buf;
    buf = VGCompatBridgeJoinLines();
    return buf.c_str();
}

// 可选：在 App 沙盒内直接跑一个 PE32 文件（真实执行入口，带 compat.exec.pe 日志）。
// 返回 vg_compat_run_pe 的 rc（0 = 正常退出，3 = 保护壳/非 x86-32 拒载，其余负值 = 装载/解析错误）。
int VGCompatRuntimeRunPE(const char *path) {
    if (!path || !path[0]) return -64;
    vg_compat_set_log(VGCompatBridgeSink, NULL);
    {
        std::lock_guard<std::mutex> lk(g_vgCompatLogMu);
        g_vgCompatLogLines.clear();
    }
    VgCompatRunResult r;
    return vg_compat_run_pe(path, NULL, 0, &r);
}

} // extern "C"
