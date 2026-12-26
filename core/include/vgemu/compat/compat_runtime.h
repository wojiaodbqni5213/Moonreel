/* compat_runtime.h — R10 runtime switches, `compat.jit.probe` diagnostics and real execution entries
 * for the 32-bit x86 compat runtime (IA-32 interpreter + C2 x86→AArch64 JIT tier + PE32/Win32 shims).
 * Usable from C, ObjC++ (CoreBridge / CompatRuntimeBridge.mm) and Swift (via @_silgen_name).
 * Original project code (compat-runtime-dev, R10). No third-party code.
 *
 * Log lines (all ASCII key=value, written through the installed sink; iOS forwards them to VGLog):
 *   compat.jit.probe ...          probe of host arch + executable mapping capability + switches
 *   compat.runtime.state ...      applied runtime switches
 *   compat.exec.selftest ...      embedded IA-32 guest self-test (interpreter pass + JIT-tier pass)
 *   compat.exec.pe ...            real PE32 x86 execution summary (insns / jit blocks / exit code)
 *   compat.exec.jitblock ...      per-block JIT trace (only when VG_COMPAT_TRACE_JIT is set)
 */
#ifndef VG_COMPAT_RUNTIME_H
#define VG_COMPAT_RUNTIME_H
#include <stdint.h>
#include <stddef.h>
#include "vgemu/compat/x86_32.h"
#ifdef __cplusplus
extern "C" {
#endif

#define VG_COMPAT_ABI_VERSION 0x101

enum { VG_COMPAT_TIER_AUTO = 0, VG_COMPAT_TIER_INTERP = 1, VG_COMPAT_TIER_JIT = 2 };
enum { VG_COMPAT_MODE_INTERP = 0, VG_COMPAT_MODE_JIT_EMULATED = 1, VG_COMPAT_MODE_JIT_NATIVE = 2, VG_COMPAT_MODE_MIXED = 3 };

typedef void (*VgCompatLogFn)(const char *line, void *user);
void vg_compat_set_log(VgCompatLogFn fn, void *user);
void vg_compat_logf(const char *fmt, ...); /* formats one line and forwards to sink */

/* ---- runtime switches (used by the App / CompatRuntimeView) ---- */
void vg_compat_set_enabled(int enabled);
int  vg_compat_enabled(void);
void vg_compat_set_jit_enabled(int enabled);
int  vg_compat_jit_enabled(void);
void vg_compat_set_tier(int tier);
int  vg_compat_tier(void);
const char *vg_compat_tier_name(int tier);
/* One-call switch application from App settings; emits compat.runtime.state. */
void vg_compat_apply(int enabled, int jit_enabled, int tier);
int  vg_compat_jit_active(void); /* jit_enabled && tier != INTERP */

/* ---- probe ---- */
typedef struct VgCompatProbe {
    int abi_version;
    char arch[24];
    int arm64_host;            /* 1 when this binary is AArch64 */
    int jit_native_compiled;   /* native JIT call path compiled in */
    int exec_rw_rx_ok;         /* mmap RW -> mprotect RX probe ok */
    int exec_rw_rx_errno;
    int exec_map_jit_ok;       /* Apple MAP_JIT RWX mapping probe ok */
    int exec_map_jit_errno;
    int write_protect_np;      /* pthread_jit_write_protect_np supported (Apple) */
    int runtime_enabled, jit_enabled, tier;
    int jit_ready;             /* jit switch on and a native executable-memory path exists */
    /* R11: real exec-memory self-test: emit `movz w0,#0x1234; ret` and run it through a64_jit_exec_words */
    int native_exec_ok;        /* 1 when the snippet returned 0x1234 */
    int native_exec_eax;       /* value returned by the snippet (0x1234 on success) */
    int native_exec_mode;      /* 1=jit-native, 0=jit-emulated (A64 subset executor), -1=failed */
    uint64_t native_exec_steps;
    int selftest_cases;        /* number of embedded guest cases in vg_compat_selftest (R11: 10) */
    char notes[192];
} VgCompatProbe;

void vg_compat_probe(VgCompatProbe *out);
/* Multi-line probe text; each line starts with "compat.jit.probe" or "compat.runtime.state". Returns bytes. */
int vg_compat_probe_text(char *out, size_t cap);

/* ---- real execution entries ---- */
typedef struct VgCompatRunResult {
    int rc;                  /* 0 ok */
    int pass, fail;          /* selftest case verdicts */
    uint64_t insns;          /* guest instruction accounting (interpreter steps + JIT steps) */
    uint64_t jit_blocks, jit_steps, jit_fallbacks;
    int jit_mode;            /* 0 none, 1 emulated-A64, 2 native-AArch64, 3 mixed */
    char summary[200];
} VgCompatRunResult;

/* Embedded IA-32 guest programs run through the runtime: pass 1 interpreter, pass 2 with the JIT tier attached.
 * Emits compat.exec.selftest lines. Returns 0 when every case produced the expected result in both passes. */
int vg_compat_selftest(VgCompatRunResult *out);
/* Run a PE32 x86 executable on the compat runtime (interpreter + optional JIT tier per switches).
 * Emits compat.exec.pe lines. Returns 0 on normal exit, positive exit code, negative on load/parse error. */
int vg_compat_run_pe(const char *path, const char *const *argv, int argc, VgCompatRunResult *out);

/* ---- JIT tier hook (exported for self-tests) ---- */
/* Install the block-level JIT hook on a CPU. Honours the runtime switches at call time. */
int  vg_compat_jit_attach(X86Cpu *c);
void vg_compat_jit_detach(X86Cpu *c);

#ifdef __cplusplus
}
#endif
#endif
