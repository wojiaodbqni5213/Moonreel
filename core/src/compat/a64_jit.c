/* a64_jit.c — C2 JIT execution path: x86 subset → IR → optimise → AArch64 → execute.
 * Native path is compiled only on AArch64 (arm64); all other hosts run the instruction-exact
 * AArch64 subset executor over the same emitted words.
 * Original project code (compat-runtime-dev, R10). No third-party code.
 */
#include "vgemu/compat/a64_jit.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#define VG_HAVE_WINPROBE 1
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif
#if defined(__unix__) || defined(__APPLE__) || defined(__linux__)
#define VG_HAVE_MMAP 1
#include <sys/mman.h>
#include <unistd.h>
#endif

#if defined(__APPLE__)
#include <TargetConditionals.h>
#include <libkern/OSCacheControl.h>
#if TARGET_OS_OSX && !TARGET_OS_SIMULATOR
#include <pthread.h>
#define VG_HAVE_APPLE_JIT 1
extern int pthread_jit_write_protect_supported_np(void);
extern void pthread_jit_write_protect_np(int enabled);
#endif
#endif

#ifndef MAP_ANONYMOUS
#ifdef MAP_ANON
#define MAP_ANONYMOUS MAP_ANON
#endif
#endif
#ifndef MAP_JIT
#define MAP_JIT 0x0800
#endif

static int g_last_exec_mode = VG_A64_MODE_EMULATED;

static void vg_clear_cache(void *p, size_t n) {
#if defined(__APPLE__)
    sys_icache_invalidate(p, n);
#else
    __builtin___clear_cache((char *)p, (char *)p + n);
#endif
}


static int is_arm64(void) {
#if defined(__aarch64__) || defined(_M_ARM64)
    return 1;
#else
    return 0;
#endif
}

int a64_jit_compile_x86(const uint8_t *code, size_t len, uint32_t base_va, A64Code *code_out, IrFunc *func_out, int *opt_changes_out) {
    static IrFunc f; static A64Code c; /* large structs (~40 KiB + 16 KiB): keep off small iOS thread stacks */
    if (!code || len == 0) return -1;
    int n = ir_build_x86(&f, code, len, base_va, 64);
    if (n < 0) return n; /* -1..-4 */
    if (n == 0) return -1;
    int loops = ir_detect_loops(&f);
    int ch = 0;
    ch += ir_const_fold(&f); ch += ir_copy_propagate(&f); ch += ir_alg_simplify(&f); ch += ir_dce(&f);
    int has_ret = 0, ret_idx = -1;
    for (int i = 0; i < f.n; i++) if (!f.ins[i].dead && f.ins[i].op == IR_RET) { has_ret = 1; ret_idx = i; }
    /* only straight-line / backward-loop blocks that terminate with RET inside this block are jittable */
    if (!has_ret) return -10;
    for (int i = ret_idx + 1; i < f.n; i++) if (!f.ins[i].dead && f.ins[i].op != IR_LABEL) return -10;
    /* every branch target must land inside this block (before its end); a branch past the RET is not jittable */
    for (int k = 0; k < f.nlabels; k++) if (f.label_pc[k] < f.guest_pc_start || f.label_pc[k] >= f.guest_pc_end) return -10;
    int w = a64_compile_ir(&f, &c);
    if (c.patch_fail || c.unsupported_ir || c.overflow) return -11;
    if (w <= 0) return -11;
    if (code_out) *code_out = c;
    if (func_out) *func_out = f;
    if (opt_changes_out) *opt_changes_out = ch + loops * 0;
    return w;
}

/* ---------------- native execution (AArch64 only) ---------------- */
#if defined(__aarch64__) || defined(_M_ARM64)
typedef uint32_t (*A64Fn)(uint32_t *);
static int native_call(const uint32_t *words, int nwords, uint32_t gpr[8]) {
    size_t bytes = (size_t)nwords * 4u;
    void *mem = MAP_FAILED;
    int jit_ok = 0;
    (void)jit_ok;
#ifdef VG_HAVE_MMAP
#ifdef VG_HAVE_APPLE_JIT
    if (pthread_jit_write_protect_supported_np()) {
        mem = mmap(NULL, bytes ? bytes : 16, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_JIT, -1, 0);
        if (mem != MAP_FAILED) { jit_ok = 1; pthread_jit_write_protect_np(0); }
    }
    if (mem == MAP_FAILED) {
        mem = mmap(NULL, bytes ? bytes : 16, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mem == MAP_FAILED) return -1;
        memcpy(mem, words, bytes);
        vg_clear_cache(mem, bytes);
        if (mprotect(mem, bytes ? bytes : 16, PROT_READ | PROT_EXEC) != 0) { munmap(mem, bytes ? bytes : 16); return -2; }
        jit_ok = 0;
    } else {
        memcpy(mem, words, bytes);
        pthread_jit_write_protect_np(1);
        vg_clear_cache(mem, bytes);
    }
#else
    mem = mmap(NULL, bytes ? bytes : 16, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) return -1;
    memcpy(mem, words, bytes);
    vg_clear_cache(mem, bytes);
    if (mprotect(mem, bytes ? bytes : 16, PROT_READ | PROT_EXEC) != 0) { munmap(mem, bytes ? bytes : 16); return -2; }
    jit_ok = 1;
#endif
    if (mem != MAP_FAILED) {
        A64Fn fn = (A64Fn)mem;
        uint32_t r = fn(gpr);
        (void)r;
        munmap(mem, bytes ? bytes : 16);
        return 0;
    }
#endif
    return -3;
}
#endif

static int probe_rw_rx(int *errno_out) {
    if (errno_out) *errno_out = 0;
#if defined(VG_HAVE_WINPROBE)
    void *p = VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!p) { if (errno_out) *errno_out = (int)GetLastError(); return 0; }
    DWORD oldp = 0; int ok = VirtualProtect(p, 4096, PAGE_EXECUTE_READ, &oldp) ? 1 : 0;
    if (!ok && errno_out) *errno_out = (int)GetLastError();
    VirtualFree(p, 0, MEM_RELEASE);
    return ok;
#elif defined(VG_HAVE_MMAP)
    size_t pg = (size_t)sysconf(_SC_PAGESIZE);
    if (pg == 0 || pg > 65536) pg = 4096;
    void *p = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) { if (errno_out) *errno_out = errno; return 0; }
    int ok = 0;
    if (mprotect(p, pg, PROT_READ | PROT_EXEC) == 0) ok = 1;
    else if (errno_out) *errno_out = errno;
    munmap(p, pg);
    return ok;
#else
    if (errno_out) *errno_out = ENOSYS;
    return 0;
#endif
}
static int probe_map_jit(int *errno_out) {
    if (errno_out) *errno_out = 0;
#if defined(VG_HAVE_WINPROBE)
    if (errno_out) *errno_out = ENOSYS; /* MAP_JIT is an Apple/ARM64 concept; no executable JIT on x64 Windows host */
    return 0;
#elif defined(VG_HAVE_MMAP) && defined(__APPLE__)
    size_t pg = (size_t)sysconf(_SC_PAGESIZE);
    if (pg == 0 || pg > 65536) pg = 4096;
    void *p = mmap(NULL, pg, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_JIT, -1, 0);
    if (p == MAP_FAILED) { if (errno_out) *errno_out = errno; return 0; }
    munmap(p, pg);
    return 1;
#else
    if (errno_out) *errno_out = ENOSYS;
    return 0;
#endif
}
int vg_a64_probe_exec_map(int mode, int *errno_out) { return mode == VG_A64_MAP_JIT ? probe_map_jit(errno_out) : probe_rw_rx(errno_out); }

static void sanitize_detail(char *dst, size_t cap, const char *s) { if (!dst || cap == 0) return; snprintf(dst, cap, "%s", s ? s : ""); }

int a64_jit_exec_words(const uint32_t *words, int nwords, uint32_t gpr[8], uint64_t max_steps, A64JitResult *out) {
    A64JitResult r; memset(&r, 0, sizeof(r)); r.words = nwords;
    if (!words || nwords <= 0 || !gpr) { r.rc = -20; sanitize_detail(r.detail, sizeof(r.detail), "bad args"); if (out) *out = r; return -20; }
    int mode = VG_A64_MODE_EMULATED;
#if defined(__aarch64__) || defined(_M_ARM64)
    static int native_disabled = 0;
    if (!native_disabled) {
        uint32_t *tmp = (uint32_t *)malloc(8 * sizeof(uint32_t));
        if (tmp) {
            uint32_t saves[8]; memcpy(saves, gpr, sizeof(saves)); memcpy(tmp, gpr, sizeof(saves));
            int nrc = native_call(words, nwords, tmp);
            if (nrc == 0) { memcpy(gpr, tmp, sizeof(saves)); mode = VG_A64_MODE_NATIVE; }
            else { memcpy(gpr, saves, sizeof(saves)); if (nrc == -1 || nrc == -2) native_disabled = 1; }
            free(tmp);
        }
    }
#endif
    A64ExecResult er; memset(&er, 0, sizeof(er));
    if (mode == VG_A64_MODE_EMULATED) {
        int rc = a64_exec_run(words, nwords, gpr, max_steps, &er);
        r.steps = er.steps; r.eax = er.x0;
        if (rc != 0) {
            r.rc = -20;
            snprintf(r.detail, sizeof(r.detail), "%s at word %u insn=0x%08x (%s)", a64_exec_rc_name(rc), er.bad_pc, er.bad_insn, a64_exec_last_fault_op() ? a64_exec_last_fault_op() : "-");
            if (out) *out = r; return -20;
        }
    } else {
        r.eax = gpr[0];

    }
    g_last_exec_mode = mode;
    r.mode = mode;
    r.rc = 0;
    if (out) *out = r;
    return 0;
}

int a64_jit_run_x86(const uint8_t *code, size_t len, uint32_t base_va, uint32_t gpr[8], uint64_t max_steps, A64JitResult *out) {
    static A64Code c;
    A64JitResult r; memset(&r, 0, sizeof(r));
    int ch = 0;
    int w = a64_jit_compile_x86(code, len, base_va, &c, NULL, &ch);
    if (w <= 0) {
        r.rc = w;
        snprintf(r.detail, sizeof(r.detail), w >= -4 && w <= -1 ? "ir-decode-reject(%d) fallback=interpreter" : (w == -10 ? "ir-flag-safe-reject fallback=interpreter" : "codegen-reject fallback=interpreter"), w);
        if (out) *out = r;
        return w;
    }
    r.words = w; r.opt_changes = ch;
    int rc = a64_jit_exec_words(c.words, c.n, gpr, max_steps, &r);
    r.words = w;
    if (out) *out = r;
    return rc;
}

/* R11: emit the smallest possible AArch64 program (movz w0,#0x1234; ret) and execute it through the real JIT
 * execution path. On AArch64 this proves executable memory + native call; elsewhere it exercises the A64 subset
 * executor. Does not depend on the x86 front-end. */
int vg_a64_native_selftest(uint32_t *eax_out, int *mode_out, uint64_t *steps_out) {
    uint32_t words[2]; words[0] = e_movz(0, 0x1234u, 0); words[1] = e_ret();
    uint32_t gpr[8]; memset(gpr, 0, sizeof(gpr));
    A64JitResult jr; memset(&jr, 0, sizeof(jr));
    int rc = a64_jit_exec_words(words, 2, gpr, 1000ull, &jr);
    /* jr.eax: emulated path = W0 at RET; native path = gpr[0] after the native call */
    if (eax_out) *eax_out = (rc == 0) ? jr.eax : 0u;
    if (mode_out) *mode_out = (rc == 0) ? (jr.mode == VG_A64_MODE_NATIVE ? VG_A64_MODE_NATIVE : VG_A64_MODE_EMULATED) : -1;
    if (steps_out) *steps_out = jr.steps;
    return (rc == 0 && jr.eax == 0x1234u) ? 1 : 0;
}
