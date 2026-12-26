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

#define DBG10(why) do { if (getenv("VG_JIT_DEBUG")) fprintf(stderr, "[vg_jit_debug] flag10 base=0x%08x why=%s n_ir=%d nlabels=%d start=0x%08x end=0x%08x\n", base_va, (why), f.n, f.nlabels, (unsigned)f.guest_pc_start, (unsigned)f.guest_pc_end); } while (0)
int a64_jit_compile_x86_mem(const uint8_t *code, size_t len, uint32_t base_va, const A64GuestMem *gm, A64Code *code_out, IrFunc *func_out, int *opt_changes_out) {
    static IrFunc f; static A64Code c; /* large structs (~40 KiB + 16 KiB): keep off small iOS thread stacks */
    if (!code || len == 0) return -1;
    int max_x86 = (len > 128) ? 160 : 64; /* R12: larger blocks (memory operands/CALL) when the caller supplies a bigger window */
    int n = ir_build_x86_ex(&f, code, len, base_va, max_x86, gm != NULL);
    if (n < 0) {
        if (getenv("VG_JIT_DEBUG")) { uint32_t rpc = 0; uint8_t rop = 0; int rr = 0; ir_last_reject(&rpc, &rop, &rr); fprintf(stderr, "[vg_jit_debug] compile-reject n=%d base=0x%08x reject_pc=0x%08x op=%02x f.n=%d vregs=%d mem_n=%d\n", n, base_va, rpc, (unsigned)rop, f.n, f.cap_vreg, f.mem_n); }
        return n; /* -1..-5 */
    }
    if (n == 0) return -1;
    int loops = ir_detect_loops(&f);
    int ch = 0;
    ch += ir_const_fold(&f); ch += ir_copy_propagate(&f); ch += ir_alg_simplify(&f); ch += ir_dce(&f);
    int trace = (gm != NULL);
    int last_live = -1;
    for (int i = 0; i < f.n; i++) if (!f.ins[i].dead && f.ins[i].op != IR_LABEL) last_live = i;
    int exit_ok = 0;
    if (trace) {
        /* R12 trace mode: a block may end at RET (emitted code pops the return address), at CALL rel32, or fall
         * through at the decode-window end (w0 returns the next guest eip). */
        if (f.exit_call) { if (last_live < 0 || f.ins[last_live].op != IR_CALL) { DBG10("call-not-last"); return -10; } exit_ok = 1; }
        else if (f.exit_ret) { if (last_live < 0 || f.ins[last_live].op != IR_RET) { DBG10("ret-not-last"); return -10; } exit_ok = 1; }
        else if (f.exit_fall) { exit_ok = 1; }
        else { DBG10("no-exit"); return -10; }
        /* a branch to guest_pc_end is a fall-through exit (allowed for fall/call blocks); anything else must be inside */
        for (int k = 0; k < f.nlabels; k++) {
            int lp = f.label_pc[k];
            if (lp < f.guest_pc_start) { DBG10("label-before-block"); return -10; }
            if (lp > f.guest_pc_end || (lp == f.guest_pc_end && !(f.exit_fall || f.exit_call))) { DBG10("label-outside-block"); return -10; }
        }
    } else {
        if (f.exit_call) {
            if (last_live < 0 || f.ins[last_live].op != IR_CALL) { DBG10("call-not-last"); return -10; }
        } else {
            int has_ret = 0, ret_idx = -1;
            for (int i = 0; i < f.n; i++) if (!f.ins[i].dead && f.ins[i].op == IR_RET) { has_ret = 1; ret_idx = i; }
            /* only straight-line / backward-loop blocks that terminate with RET inside this block are jittable */
            if (!has_ret) { DBG10("no-ret-in-window"); return -10; }
            for (int i = ret_idx + 1; i < f.n; i++) if (!f.ins[i].dead && f.ins[i].op != IR_LABEL) { DBG10("code-after-ret"); return -10; }
        }
        /* every branch target must land inside this block (before its end); a branch past the RET is not jittable */
        for (int k = 0; k < f.nlabels; k++) if (f.label_pc[k] < f.guest_pc_start || f.label_pc[k] >= f.guest_pc_end) { DBG10("label-outside-block"); return -10; }
    }
    (void)exit_ok;
    int w = a64_compile_ir_ex(&f, &c, trace);
    if (c.patch_fail || c.unsupported_ir || c.overflow) {
        if (getenv("VG_JIT_DEBUG")) { fprintf(stderr, "[vg_jit_debug] codegen-reject base=0x%08x patch_fail=%d unsup=%d ovf=%d\n", base_va, c.patch_fail, c.unsupported_ir, c.overflow); ir_dump(&f); }
        return -11;
    }
    if (w <= 0) return -11;
    if (code_out) *code_out = c;
    if (func_out) *func_out = f;
    if (opt_changes_out) *opt_changes_out = ch + loops * 0;
    return w;
}
int a64_jit_compile_x86(const uint8_t *code, size_t len, uint32_t base_va, A64Code *code_out, IrFunc *func_out, int *opt_changes_out) {
    return a64_jit_compile_x86_mem(code, len, base_va, NULL, code_out, func_out, opt_changes_out);
}

/* ---------------- native execution (AArch64 only) ---------------- */
#if defined(__aarch64__) || defined(_M_ARM64)
/* R12 calling convention: x0 = gpr[8], x1 = guest memory base (host pointer of the flat guest VA space). */
typedef uint32_t (*A64Fn)(uint32_t *, uint8_t *);
static int native_call(const uint32_t *words, int nwords, uint32_t gpr[8], uint8_t *gmem, uint32_t *ret_out) {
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
        uint32_t r = fn(gpr, gmem);
        if (ret_out) *ret_out = r; /* w0 at return: classic = eax, trace = next guest eip */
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
    return a64_jit_exec_words_mem(words, nwords, gpr, NULL, max_steps, out);
}
int a64_jit_exec_words_mem(const uint32_t *words, int nwords, uint32_t gpr[8], const A64GuestMem *gm, uint64_t max_steps, A64JitResult *out) {
    A64JitResult r; memset(&r, 0, sizeof(r)); r.words = nwords;
    if (!words || nwords <= 0 || !gpr) { r.rc = -20; sanitize_detail(r.detail, sizeof(r.detail), "bad args"); if (out) *out = r; return -20; }
    int mode = VG_A64_MODE_EMULATED;
    uint32_t native_w0 = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
    static int native_disabled = 0;
    if (!native_disabled) {
        uint32_t *tmp = (uint32_t *)malloc(8 * sizeof(uint32_t));
        if (tmp) {
            uint32_t saves[8]; memcpy(saves, gpr, sizeof(saves)); memcpy(tmp, gpr, sizeof(saves));
            int nrc = native_call(words, nwords, tmp, gm ? gm->base : NULL, &native_w0);
            if (nrc == 0) { memcpy(gpr, tmp, sizeof(saves)); mode = VG_A64_MODE_NATIVE; }
            else { memcpy(gpr, saves, sizeof(saves)); if (nrc == -1 || nrc == -2) native_disabled = 1; }
            free(tmp);
        }
    }
#endif
    A64ExecResult er; memset(&er, 0, sizeof(er));
    if (mode == VG_A64_MODE_EMULATED) {
        int rc = a64_exec_run_mem(words, nwords, gpr, gm, max_steps, &er);
        r.steps = er.steps; r.eax = er.x0;
        if (rc != 0) {
            r.rc = -20;
            snprintf(r.detail, sizeof(r.detail), "%s at word %u insn=0x%08x (%s)", a64_exec_rc_name(rc), er.bad_pc, er.bad_insn, a64_exec_last_fault_op() ? a64_exec_last_fault_op() : "-");
            if (out) *out = r; return -20;
        }
    } else {
        r.eax = native_w0; /* w0 at return (R12: fixed so the native path reports the real returned word) */
    }
    g_last_exec_mode = mode;
    r.mode = mode;
    r.rc = 0;
    if (out) *out = r;
    return 0;
}

int a64_jit_run_x86(const uint8_t *code, size_t len, uint32_t base_va, uint32_t gpr[8], uint64_t max_steps, A64JitResult *out) {
    return a64_jit_run_x86_mem(code, len, base_va, gpr, NULL, max_steps, out);
}
int a64_jit_run_x86_mem(const uint8_t *code, size_t len, uint32_t base_va, uint32_t gpr[8], const A64GuestMem *gm, uint64_t max_steps, A64JitResult *out) {
    static A64Code c; static IrFunc f;
    A64JitResult r; memset(&r, 0, sizeof(r));
    int ch = 0;
    int w = a64_jit_compile_x86_mem(code, len, base_va, gm, &c, &f, &ch);
    if (w <= 0) {
        r.rc = w;
        if (w >= -5 && w <= -1) snprintf(r.detail, sizeof(r.detail), "ir-decode-reject(%d) fallback=interpreter", w);
        else if (w == -10) snprintf(r.detail, sizeof(r.detail), "ir-flag-safe-reject fallback=interpreter");
        else snprintf(r.detail, sizeof(r.detail), "codegen-reject fallback=interpreter");
        if (out) *out = r;
        return w;
    }
    /* R12 guest-memory page guard: every access address is computed from the entry register file (the decoder
     * rejected blocks whose base/index registers change before the access), then checked against the committed
     * bitmap and page protections. A rejected entry returns -30 so the interpreter runs the block and takes the
     * exact guest fault instead of the native/emulated code touching an unmapped page. */
    for (int i = 0; i < f.mem_n; i++) {
        const IrMemAccess *ma = &f.mem[i];
        uint32_t addr = (ma->base >= 0 ? gpr[ma->base] : 0u) + (ma->index >= 0 ? (gpr[ma->index] << (ma->scale & 3)) : 0u) + (uint32_t)ma->disp;
        int ok = (gm && gm->base && gm->committed && gm->prot) ? 1 : 0;
        if (ok && (uint64_t)addr + (uint64_t)ma->size > 0x100000000ull) ok = 0;
        if (ok) {
            uint32_t p0 = addr >> 12, p1 = (uint32_t)(((uint64_t)addr + (uint64_t)ma->size - 1) >> 12);
            for (uint32_t p = p0; ok && p <= p1; p++) {
                if (p >= gm->pages) { ok = 0; break; }
                if (!((gm->committed[p >> 3] >> (p & 7)) & 1u)) ok = 0;
                else if (ma->write) { if (!(gm->prot[p] & 2u)) ok = 0; }
                else if (!(gm->prot[p] & (1u | 4u))) ok = 0;
            }
        }
        if (!ok) { r.rc = -30; snprintf(r.detail, sizeof(r.detail), "guest-mem-guard(page=0x%05x) fallback=interpreter", (unsigned)(addr >> 12)); if (out) *out = r; return -30; }
    }
    A64JitResult xr; memset(&xr, 0, sizeof(xr));
    int rc = a64_jit_exec_words_mem(c.words, c.n, gpr, gm, max_steps, &xr);
    if (rc != 0 && getenv("VG_JIT_DEBUG")) {
        fprintf(stderr, "[vg_jit_debug] rc=%d detail=%s pc=0x%08x exit_call=%d target=0x%08x words=%d mem_n=%d\n", rc, xr.detail, base_va, f.exit_call, f.call_target, c.n, f.mem_n);
        for (int i = 0; i < f.mem_n; i++) { const IrMemAccess *ma = &f.mem[i]; fprintf(stderr, "[vg_jit_debug]  mem[%d] base=%d idx=%d scale=%d disp=%d size=%d wr=%d pc=0x%08x\n", i, ma->base, ma->index, ma->scale, ma->disp, ma->size, ma->write, ma->pc); }
        ir_dump(&f);
    }
    if (out) {
        *out = xr; out->words = w; out->opt_changes = ch; out->exit_call = f.exit_call; out->exit_target = f.call_target; out->rc = xr.rc;
        out->exit_kind = f.exit_call ? 1 : (f.exit_fall ? 2 : 0);
        if (gm != NULL) { out->next_eip = xr.eax; out->eax = gpr[0]; } /* trace mode: w0 = next guest eip, eax from the restored register file */
    }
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
