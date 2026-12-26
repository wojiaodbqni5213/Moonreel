/* compat_runtime.c — R10 runtime switches, compat.jit.probe logging, JIT tier hook and execution entries.
 * Original project code (compat-runtime-dev, R10). No third-party code.
 */
#include "vgemu/compat/compat_runtime.h"
#include "vgemu/compat/a64_jit.h"
#include "vgemu/compat/win32_env.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#if TARGET_OS_OSX && !TARGET_OS_SIMULATOR
#include <pthread.h>
extern int pthread_jit_write_protect_supported_np(void);
#endif
#endif

static VgCompatLogFn g_log = NULL;
#define VG_SELFTEST_CASES 13 /* R12: 5 (R10) + 5 (R11) + 3 (R12: short-imm/mul/shift/rot, fixed-base memory loop, MUL/IMUL hi:lo); keep in sync with g_guest_cases */
static void *g_log_user = NULL;
static int g_enabled = 0, g_jit = 0, g_tier = VG_COMPAT_TIER_AUTO;

void vg_compat_set_log(VgCompatLogFn fn, void *user) { g_log = fn; g_log_user = user; }

void vg_compat_logf(const char *fmt, ...) {
    char line[640];
    va_list ap; va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (g_log) g_log(line, g_log_user);
    else if (getenv("VG_COMPAT_LOG")) { fputs(line, stderr); fputc('\n', stderr); }
}

void vg_compat_set_enabled(int enabled) { g_enabled = enabled ? 1 : 0; }
int vg_compat_enabled(void) { return g_enabled; }
void vg_compat_set_jit_enabled(int enabled) { g_jit = enabled ? 1 : 0; }
int vg_compat_jit_enabled(void) { return g_jit; }
void vg_compat_set_tier(int tier) { g_tier = (tier >= 0 && tier <= 2) ? tier : VG_COMPAT_TIER_AUTO; }
int vg_compat_tier(void) { return g_tier; }
const char *vg_compat_tier_name(int tier) {
    switch (tier) { case VG_COMPAT_TIER_INTERP: return "interp"; case VG_COMPAT_TIER_JIT: return "jit"; case VG_COMPAT_TIER_AUTO: return "auto"; default: return "?"; }
}
int vg_compat_jit_active(void) { return g_jit && g_tier != VG_COMPAT_TIER_INTERP; }

void vg_compat_apply(int enabled, int jit_enabled, int tier) {
    vg_compat_set_enabled(enabled); vg_compat_set_jit_enabled(jit_enabled); vg_compat_set_tier(tier);
    vg_compat_logf("compat.runtime.state enabled=%d jit_enabled=%d tier=%s jit_active=%d", g_enabled, g_jit, vg_compat_tier_name(g_tier), vg_compat_jit_active());
}

void vg_compat_probe(VgCompatProbe *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->abi_version = VG_COMPAT_ABI_VERSION;
    snprintf(out->arch, sizeof(out->arch), "%s", a64_host_arch_name());
    out->arm64_host = a64_exec_native_available();
    out->jit_native_compiled = a64_exec_native_available();
    out->exec_rw_rx_ok = vg_a64_probe_exec_map(VG_A64_MAP_RW_RX, &out->exec_rw_rx_errno);
    out->exec_map_jit_ok = vg_a64_probe_exec_map(VG_A64_MAP_JIT, &out->exec_map_jit_errno);
#if defined(__APPLE__) && TARGET_OS_OSX && !TARGET_OS_SIMULATOR
    out->write_protect_np = pthread_jit_write_protect_supported_np() ? 1 : 0;
#else
    out->write_protect_np = 0;
#endif
    out->runtime_enabled = g_enabled; out->jit_enabled = g_jit; out->tier = g_tier;
    /* R11: real executable-memory self-test (emit movz w0,#0x1234; ret and run it through a64_jit_exec_words) */
    { int nm = -1; uint64_t nsteps = 0; out->native_exec_ok = vg_a64_native_selftest((uint32_t *)&out->native_exec_eax, &nm, &nsteps); out->native_exec_mode = nm; out->native_exec_steps = nsteps; }
    out->selftest_cases = VG_SELFTEST_CASES;
    out->jit_ready = (g_jit && out->jit_native_compiled && out->native_exec_ok && out->native_exec_mode == VG_A64_MODE_NATIVE && (out->exec_rw_rx_ok || out->exec_map_jit_ok || out->write_protect_np)) ? 1 : 0;
    if (out->jit_ready) snprintf(out->notes, sizeof(out->notes), "native AArch64 JIT execution path available");
    else if (!out->jit_native_compiled) snprintf(out->notes, sizeof(out->notes), "non-ARM64 host: emits A64 and executes via instruction-exact A64 subset executor");
    else if (!g_jit) snprintf(out->notes, sizeof(out->notes), "JIT switch off: interpreter only");
    else snprintf(out->notes, sizeof(out->notes), "no executable memory (W^X/Library Validation): interpreter only");
}

int vg_compat_probe_text(char *out, size_t cap) {
    if (!out || cap == 0) return 0;
    VgCompatProbe p; vg_compat_probe(&p);
    int n = snprintf(out, cap,
        "compat.jit.probe abi=0x%x arch=%s arm64=%d jit_native_compiled=%d mmap_rw_rx=%d(errno=%d) mmap_jit=%d(errno=%d) jit_write_protect=%d jit_ready=%d native_exec=%d native_exec_eax=0x%x native_exec_mode=%s native_exec_steps=%llu selftest_cases=%d\n"
        "compat.runtime.state enabled=%d jit_enabled=%d tier=%s jit_active=%d notes=%s",
        p.abi_version, p.arch, p.arm64_host, p.jit_native_compiled,
        p.exec_rw_rx_ok, p.exec_rw_rx_errno, p.exec_map_jit_ok, p.exec_map_jit_errno, p.write_protect_np, p.jit_ready,
        p.native_exec_ok, (unsigned)p.native_exec_eax, p.native_exec_mode == VG_A64_MODE_NATIVE ? "native" : (p.native_exec_mode == VG_A64_MODE_EMULATED ? "emulated" : "failed"), (unsigned long long)p.native_exec_steps, p.selftest_cases,
        p.runtime_enabled, p.jit_enabled, vg_compat_tier_name(p.tier), vg_compat_jit_active(), p.notes);
    return n;
}

/* ---------------- JIT tier hook ---------------- */
#define VG_JIT_REJECT_SLOTS 16384
typedef struct VgJitState {
    uint32_t fail_pc; int has_fail;
    /* R10: direct-mapped cache of PCs rejected by the JIT tier. Without it every interpreter instruction would
     * retry a full decode/compile attempt (measured 58 s vs 0.33 s on the zsyncmake guest). */
    uint32_t reject_pc[VG_JIT_REJECT_SLOTS];
    uint8_t reject_valid[VG_JIT_REJECT_SLOTS];
} VgJitState;
static inline unsigned vg_jit_reject_slot(uint32_t pc) { return (unsigned)((((uint64_t)pc * 2654435761ull) >> 13) & (VG_JIT_REJECT_SLOTS - 1)); }

static int jit_hook(X86Cpu *c, void *ctx) {
    VgJitState *st = (VgJitState *)ctx;
    if (!vg_compat_jit_active()) return 0;
    if (c->eip >= c->thunk_base) return 0; /* thunks are interpreter/API territory */
    if (!c->mem) return 0; /* trace-mode JIT needs the guest memory descriptor */
    uint32_t pc = c->eip;
    if (st->has_fail && st->fail_pc == pc) return 0;
    unsigned slot = vg_jit_reject_slot(pc);
    if (st->reject_valid[slot] && st->reject_pc[slot] == pc) return 0; /* negative cache: known non-jittable block */
    uint8_t buf[640]; int n = 0; /* R12: was 128 bytes; extended so blocks with memory operands/CALL are not cut off mid-instruction */
    for (; n < (int)sizeof(buf); n++) { if (!x86mem_is_mapped(c->mem, pc + (uint32_t)n, 1)) break; buf[n] = c->mem->base[pc + (uint32_t)n]; }
    uint32_t gpr[8]; memcpy(gpr, c->r, sizeof(gpr));
    A64JitResult jr; memset(&jr, 0, sizeof(jr));
    /* R12: attach the guest memory descriptor so the JIT can compile/execute memory operands and CALL rel32
     * (the page guard in a64_jit_run_x86_mem validates every access before the block runs). */
    A64GuestMem gm; memset(&gm, 0, sizeof(gm));
    if (c->mem) { gm.base = c->mem->base; gm.committed = c->mem->committed; gm.prot = c->mem->prot; gm.pages = c->mem->page_count; }
    int rc = (n >= 2) ? a64_jit_run_x86_mem(buf, (size_t)n, pc, gpr, c->mem ? &gm : NULL, 20000000ull, &jr) : -1;
    if (rc != 0) {
        st->has_fail = 1; st->fail_pc = pc; c->jit_fallbacks++; c->jit_last_pc = pc;
        if (rc != -30) { st->reject_valid[slot] = 1; st->reject_pc[slot] = pc; } /* page-guard rejections are retried after mapping changes */
        snprintf(c->jit_last_detail, sizeof(c->jit_last_detail), "%s", jr.detail[0] ? jr.detail : "ir-decode-reject fallback=interpreter");
        if (getenv("VG_COMPAT_TRACE_JIT")) {
            uint32_t rpc = 0; uint8_t rop = 0; int rr = 0; ir_last_reject(&rpc, &rop, &rr);
            vg_compat_logf("compat.exec.jitfallback pc=0x%08x reason=%s reject_pc=0x%08x op=%02x bytes=%02x %02x %02x %02x %02x %02x %02x %02x", pc, c->jit_last_detail, rpc, (unsigned)rop, buf[0], n > 1 ? buf[1] : 0, n > 2 ? buf[2] : 0, n > 3 ? buf[3] : 0, n > 4 ? buf[4] : 0, n > 5 ? buf[5] : 0, n > 6 ? buf[6] : 0, n > 7 ? buf[7] : 0);
        }
        return 0;
    }
    /* R12 trace protocol (guest memory attached): the compiled block executed its RET (guest pop [esp], esp+=4),
     * CALL (guest push [esp-4], esp-=4) or fall-through exit itself; w0 returned the next guest eip and gpr[]
     * holds the final guest register file. */
    memcpy(c->r, gpr, sizeof(gpr));
    c->eip = jr.next_eip;
    c->jit_blocks++; c->jit_steps += jr.steps; c->insns += jr.steps;
    c->jit_last_mode = (jr.mode == VG_A64_MODE_NATIVE) ? 2 : 1;
    c->jit_last_pc = pc;
    {
        const char *kind = jr.exit_kind == 1 ? "call" : jr.exit_kind == 2 ? "fall" : "ret";
        snprintf(c->jit_last_detail, sizeof(c->jit_last_detail), "words=%d steps=%llu mode=%s exit=%s next=0x%08x", jr.words, (unsigned long long)jr.steps, jr.mode == VG_A64_MODE_NATIVE ? "native" : "emulated", kind, (unsigned)jr.next_eip);
        if (getenv("VG_COMPAT_TRACE_JIT")) vg_compat_logf("compat.exec.jitblock pc=0x%08x words=%d steps=%llu mode=%s exit=%s next=0x%08x eax=%u", pc, jr.words, (unsigned long long)jr.steps, jr.mode == VG_A64_MODE_NATIVE ? "native" : "emulated", kind, (unsigned)jr.next_eip, gpr[0]);
    }
    return 1;
}

int vg_compat_jit_attach(X86Cpu *c) {
    if (!c || c->jit_try) return 0;
    VgJitState *st = (VgJitState *)calloc(1, sizeof(VgJitState));
    if (!st) return 0;
    c->jit_ctx = st; c->jit_try = jit_hook;
    return 1;
}
void vg_compat_jit_detach(X86Cpu *c) {
    if (!c) return;
    if (c->jit_try == jit_hook) { free(c->jit_ctx); c->jit_ctx = NULL; c->jit_try = NULL; }
}

/* ---------------- embedded guest self-test (real execution entry) ---------------- */
#define VG_SELFTEST_CODE 0x401000u
#define VG_SELFTEST_STK  0x20000000u
#define VG_SELFTEST_STKSZ 0x00100000u
#define VG_SELFTEST_EXIT 0x6FFFFF00u
#define VG_SELFTEST_STOP 0x6FFFFF04u

typedef struct { const char *name; const uint8_t *code; size_t len; uint32_t expect_eax, expect_ebx; int expects_jit; int uses_data_ptr; } VgGuestCase;

/* xor eax,eax; mov ecx,100; L: add eax,ecx; dec ecx; jnz L; ret  -> eax=5050 (hot loop, JIT-compiled) */
static const uint8_t g_case_loop[] = { 0x31,0xC0, 0xB9,0x64,0x00,0x00,0x00, 0x01,0xC8, 0x49, 0x75,0xFB, 0xC3 };
/* mov eax,3; add eax,4; mov ebx,eax; sub ebx,ebx; ret -> eax=7, ebx=0 (const-folded straight line) */
static const uint8_t g_case_linear[] = { 0xB8,0x03,0x00,0x00,0x00, 0x83,0xC0,0x04, 0x89,0xC3, 0x29,0xDB, 0xC3 };
/* mov eax,1000; mov ecx,7; xor edx,edx; div ecx; add eax,edx; ret -> eax=142+6=148 (DIV not in JIT subset -> fallback) */
static const uint8_t g_case_div[] = { 0xB8,0xE8,0x03,0x00,0x00, 0xB9,0x07,0x00,0x00,0x00, 0x31,0xD2, 0xF7,0xF1, 0x01,0xD0, 0xC3 };
/* mov eax,[eax] ; ret -> memory operand rejected by JIT decoder (fallback, but guest must not fault: eax points to DATA) */
static const uint8_t g_case_mem[] = { 0x8B,0x00, 0xC3 };
/* loop with signed compare: mov eax,0; mov ecx,5; L: add eax,ecx; dec ecx; jg L; ret -> 5+4+3+2+1=15? jg at ecx=1 -> dec to 0 -> ZF=1 -> exit = 15 */
static const uint8_t g_case_signed[] = { 0xB8,0x00,0x00,0x00,0x00, 0xB9,0x05,0x00,0x00,0x00, 0x01,0xC8, 0x49, 0x7F,0xFB, 0xC3 };
/* R11 additions ---------------------------------------------------------------------------------------------------- */
/* R11 mem_store_load: mov ecx,0xCAFEBABE; mov [eax],ecx; mov ebx,[eax]; mov eax,ebx; ret -> eax=ebx=0xCAFEBABE (store path; JIT rejects memory operands -> interpreter fallback) */
static const uint8_t g_case_mem_store[] = { 0xB9,0xBE,0xBA,0xFE,0xCA, 0x89,0x08, 0x8B,0x18, 0x89,0xD8, 0xC3 };
/* R11 stack_push_pop: push 0x1234; pop ebx; mov eax,ebx; ret -> eax=ebx=0x1234 (stack path; JIT rejects PUSH/POP -> fallback) */
static const uint8_t g_case_stack[] = { 0x68,0x34,0x12,0x00,0x00, 0x5B, 0x89,0xD8, 0xC3 };
/* R11 call_ret_nested: mov eax,5; call helper(+6 -> offset 16); ret; helper: add eax,7; ret -> eax=12 (CALL/RET path; JIT rejects CALL -> fallback) */
static const uint8_t g_case_call[] = { 0xB8,0x05,0x00,0x00,0x00, 0xE8,0x06,0x00,0x00,0x00, 0xC3, 0x90,0x90,0x90,0x90,0x90, 0x83,0xC0,0x07, 0xC3 };
/* R11 unsigned_cmp_loop: mov eax,0; mov ecx,10; L: add eax,ecx; dec ecx; cmp ecx,3; jae L; ret -> 10+9+...+3=52, ecx=2 (unsigned JAE from CMP -> JIT-compiled) */
static const uint8_t g_case_ucmp[] = { 0xB8,0x00,0x00,0x00,0x00, 0xB9,0x0A,0x00,0x00,0x00, 0x01,0xC8, 0x49, 0x83,0xF9,0x03, 0x73,0xF8, 0xC3 };
/* R11 bitwise_ops: mov eax,0xF0F0; mov ecx,0x0FF0; and eax,ecx; or eax,3; xor eax,0x55; mov ebx,eax; ret -> 0xF0F0&0x0FF0=0xF0 |3=0xF3 ^0x55=0xA6 */
static const uint8_t g_case_bits[] = { 0xB8,0xF0,0xF0,0x00,0x00, 0xB9,0xF0,0x0F,0x00,0x00, 0x21,0xC8, 0x83,0xC8,0x03, 0x35,0x55,0x00,0x00,0x00, 0x89,0xC3, 0xC3 };
/* R12 additions ---------------------------------------------------------------------------------------------------- */
/* R12 short_imm_mul_shift_rot: mov eax,3; add eax,0x10; sub eax,4; and eax,0x1F; imul eax,eax,7; shl eax,2; rol eax,3;
 * ror eax,5; mov ebx,eax; mov ecx,0x11223344; movzx edx,cl; add eax,edx; xor eax,0x80000001; mov ebx,eax; ret
 * -> eax = ebx = 0x800000AC (short accumulator immediates + MUL/IMUL + SHL/ROL/ROR + MOVZX, all JIT-compiled, 0 fallback) */
static const uint8_t g_case_short[] = { 0xB8,0x03,0x00,0x00,0x00, 0x05,0x10,0x00,0x00,0x00, 0x2D,0x04,0x00,0x00,0x00, 0x25,0x1F,0x00,0x00,0x00, 0x6B,0xC0,0x07, 0xC1,0xE0,0x02, 0xC1,0xC0,0x03, 0xC1,0xC8,0x05, 0x89,0xC3, 0xB9,0x44,0x33,0x22,0x11, 0x0F,0xB6,0xD1, 0x01,0xD0, 0x35,0x01,0x00,0x00,0x80, 0x89,0xC3, 0xC3 };
/* R12 mem_loop_fixed_base: xor edx,edx; mov ecx,5; L: add edx,[eax]; dec ecx; jnz L; mov eax,edx; ret
 * with eax = ptr to dword 0x11223344 -> eax = 5 * 0x11223344 = 0x55AB0054 (memory operand inside a lowered loop; 1 block) */
static const uint8_t g_case_memloop[] = { 0x31,0xD2, 0xB9,0x05,0x00,0x00,0x00, 0x03,0x10, 0x49, 0x75,0xFB, 0x89,0xD0, 0xC3 };
/* R12 mul_imul_hi_lo: mov ebx,eax; mov eax,0x12345678; mul ebx; xor eax,edx; mov ebx,eax; mov eax,-7; mov ecx,5;
 * imul ecx; xor eax,edx; ret  (eax = 0x402000 data ptr -> ebx = lo^hi = 0x28CB8F5C; eax = 0xFFFFFFDD ^ 0xFFFFFFFF = 0x22) */
static const uint8_t g_case_mul[] = { 0x89,0xC3, 0xB8,0x78,0x56,0x34,0x12, 0xF7,0xE3, 0x31,0xD0, 0x89,0xC3, 0xB8,0xF9,0xFF,0xFF,0xFF, 0xB9,0x05,0x00,0x00,0x00, 0xF7,0xE9, 0x31,0xD0, 0xC3 };

static const VgGuestCase g_guest_cases[] = {
    { "loop_sum_1_100", g_case_loop, sizeof(g_case_loop), 5050u, 0u, 1, 0 },
    { "linear_constfold", g_case_linear, sizeof(g_case_linear), 7u, 0u, 1, 0 },
    { "div_fallback", g_case_div, sizeof(g_case_div), 148u, 0u, 0, 0 },
    { "mem_operand_fallback", g_case_mem, sizeof(g_case_mem), 0x11223344u, 0u, 1, 1 },
    { "signed_loop_jg", g_case_signed, sizeof(g_case_signed), 15u, 0u, 1, 0 },
    { "mem_store_load_fallback", g_case_mem_store, sizeof(g_case_mem_store), 0xCAFEBABEu, 0xCAFEBABEu, 1, 1 },
    { "stack_push_pop_fallback", g_case_stack, sizeof(g_case_stack), 0x1234u, 0x1234u, 0, 0 },
    { "call_ret_nested_fallback", g_case_call, sizeof(g_case_call), 12u, 0u, 1, 0 },
    { "unsigned_cmp_jae_loop", g_case_ucmp, sizeof(g_case_ucmp), 52u, 0u, 1, 0 },
    { "bitwise_and_or_xor", g_case_bits, sizeof(g_case_bits), 0xA6u, 0xA6u, 1, 0 },
    { "short_imm_mul_shift_rot", g_case_short, sizeof(g_case_short), 0x800000ACu, 0x800000ACu, 1, 0 },
    { "mem_loop_fixed_base", g_case_memloop, sizeof(g_case_memloop), 0x55AB0054u, 0u, 1, 1 },
    { "mul_imul_hi_lo", g_case_mul, sizeof(g_case_mul), 0x22u, 0x28CB8F5Cu, 1, 1 },
};

static int run_guest_case(const VgGuestCase *tc, int with_jit, uint32_t *eax_out, uint32_t *ebx_out, uint64_t *insns, uint64_t *blocks, uint64_t *steps, uint64_t *fb, int *mode_out, char *detail, size_t dcap) {
    X86Mem *mem = x86mem_create();
    if (!mem) return -1;
    X86Cpu cpu; x86_init(&cpu, mem);
    if (x86mem_map(mem, VG_SELFTEST_CODE, 0x4000, X86_PROT_RWX) != 0 || x86mem_map(mem, VG_SELFTEST_STK, VG_SELFTEST_STKSZ, X86_PROT_RW) != 0) { x86_destroy(&cpu); x86mem_destroy(mem); return -2; }
    if (tc->uses_data_ptr) { uint32_t v = 0x11223344u; x86mem_write(mem, VG_SELFTEST_CODE + 0x1000, &v, 4); }
    x86mem_write(mem, VG_SELFTEST_CODE, tc->code, (uint32_t)tc->len);
    cpu.r[0] = tc->uses_data_ptr ? (VG_SELFTEST_CODE + 0x1000u) : 0u;
    uint32_t esp = VG_SELFTEST_STK + VG_SELFTEST_STKSZ - 0x20u;
    cpu.r[4] = esp; cpu.r[5] = esp;
    uint32_t ret = VG_SELFTEST_EXIT;
    x86mem_write(mem, esp, &ret, 4);
    /* sentinel: map VG_SELFTEST_STOP page so a run-away program cannot silently exit */
    x86mem_map(mem, VG_SELFTEST_STOP, 0x1000, X86_PROT_RW);
    cpu.eip = VG_SELFTEST_CODE;
    int attached = 0;
    if (with_jit && vg_compat_jit_active()) attached = vg_compat_jit_attach(&cpu);
    int st = x86_run(&cpu, 50000000ull);
    *eax_out = cpu.r[0]; *ebx_out = cpu.r[3];
    *insns = cpu.insns; *blocks = cpu.jit_blocks; *steps = cpu.jit_steps; *fb = cpu.jit_fallbacks;
    *mode_out = (cpu.jit_blocks == 0) ? VG_COMPAT_MODE_INTERP : (cpu.jit_last_mode == 2 ? VG_COMPAT_MODE_JIT_NATIVE : VG_COMPAT_MODE_JIT_EMULATED);
    if (detail && dcap) snprintf(detail, dcap, "%s", cpu.jit_last_detail[0] ? cpu.jit_last_detail : "-");
    int ok = (st == X86_RUN_EXIT && cpu.r[0] == tc->expect_eax && cpu.r[3] == tc->expect_ebx);
    if (attached) vg_compat_jit_detach(&cpu);
    x86_destroy(&cpu); x86mem_destroy(mem);
    return ok ? 1 : 0;
}

int vg_compat_selftest(VgCompatRunResult *out) {
    VgCompatRunResult r; memset(&r, 0, sizeof(r));
    VgCompatProbe probe; vg_compat_probe(&probe);
    int saved_jit = g_jit, saved_tier = g_tier;
    const int ncase = (int)(sizeof(g_guest_cases) / sizeof(g_guest_cases[0]));
    int native_seen = 0, emu_seen = 0;
    /* pass 1: interpreter only */
    for (int i = 0; i < ncase; i++) {
        uint32_t eax = 0, ebx = 0; uint64_t insns = 0, b = 0, stp = 0, fb = 0; int mode = 0; char det[96] = {0};
        g_jit = 0; g_tier = VG_COMPAT_TIER_INTERP; (void)saved_jit; (void)saved_tier;
        int ok = run_guest_case(&g_guest_cases[i], 0, &eax, &ebx, &insns, &b, &stp, &fb, &mode, det, sizeof(det));
        if (ok == 1) r.pass++; else r.fail++;
        r.insns += insns;
        vg_compat_logf("compat.exec.selftest pass=interp case=%s ok=%d eax=%u expect=%u ebx=%u insns=%llu", g_guest_cases[i].name, ok == 1 ? 1 : 0, eax, g_guest_cases[i].expect_eax, ebx, (unsigned long long)insns);
    }
    /* pass 2: JIT tier attached (forced on for the self-test; switches restored afterwards) */
    g_jit = 1; g_tier = VG_COMPAT_TIER_JIT;
    for (int i = 0; i < ncase; i++) {
        uint32_t eax = 0, ebx = 0; uint64_t insns = 0, b = 0, stp = 0, fb = 0; int mode = 0; char det[96] = {0};
        int ok = run_guest_case(&g_guest_cases[i], 1, &eax, &ebx, &insns, &b, &stp, &fb, &mode, det, sizeof(det));
        if (ok == 1) r.pass++; else r.fail++;
        r.insns += insns; r.jit_blocks += b; r.jit_steps += stp; r.jit_fallbacks += fb;
        if (mode == VG_COMPAT_MODE_JIT_NATIVE) native_seen = 1;
        if (mode == VG_COMPAT_MODE_JIT_EMULATED) emu_seen = 1;
        const char *mname = mode == VG_COMPAT_MODE_JIT_NATIVE ? "jit-native" : (mode == VG_COMPAT_MODE_JIT_EMULATED ? "jit-emulated" : "interp-fallback");
        vg_compat_logf("compat.exec.selftest pass=jit case=%s ok=%d mode=%s eax=%u expect=%u jit_blocks=%llu jit_steps=%llu fallbacks=%llu detail=%s", g_guest_cases[i].name, ok == 1 ? 1 : 0, mname, eax, g_guest_cases[i].expect_eax, (unsigned long long)b, (unsigned long long)stp, (unsigned long long)fb, det);
    }
    g_jit = saved_jit; g_tier = saved_tier;
    r.jit_mode = native_seen && emu_seen ? VG_COMPAT_MODE_MIXED : (native_seen ? VG_COMPAT_MODE_JIT_NATIVE : (emu_seen ? VG_COMPAT_MODE_JIT_EMULATED : VG_COMPAT_MODE_INTERP));
    r.rc = r.fail == 0 ? 0 : 1;
    snprintf(r.summary, sizeof(r.summary), "selftest pass=%d fail=%d jit_blocks=%llu jit_steps=%llu fallbacks=%llu mode=%d arch=%s native_compiled=%d", r.pass, r.fail, (unsigned long long)r.jit_blocks, (unsigned long long)r.jit_steps, (unsigned long long)r.jit_fallbacks, r.jit_mode, probe.arch, probe.jit_native_compiled);
    vg_compat_logf("compat.exec.selftest pass=summary ok=%d pass=%d fail=%d jit_blocks=%llu jit_steps=%llu fallbacks=%llu mode=%s arch=%s jit_native_compiled=%d", r.rc == 0 ? 1 : 0, r.pass, r.fail, (unsigned long long)r.jit_blocks, (unsigned long long)r.jit_steps, (unsigned long long)r.jit_fallbacks, r.jit_mode == VG_COMPAT_MODE_JIT_NATIVE ? "jit-native" : (r.jit_mode == VG_COMPAT_MODE_JIT_EMULATED ? "jit-emulated" : "interp"), probe.arch, probe.jit_native_compiled);
    if (out) *out = r;
    return r.rc;
}

/* ---------------- real PE32 execution ---------------- */
static int pe_setup_tls(WinEnv *e, X86Cpu *c, X86Mem *m, uint32_t base) {
    if (!e->info.dirs[9].rva) return 0;
    uint32_t t[6] = {0}; x86mem_read(m, base + e->info.dirs[9].rva, t, 24);
    uint32_t start = t[0], end = t[1], pidx = t[2], cb = t[3], zerofill = t[4];
    uint32_t size = (end > start ? end - start : 0) + zerofill;
    uint32_t blk = x86_rd32(c, e->tls_array);
    if (x86mem_is_mapped(m, blk, size ? size : 1) && end > start) x86mem_read(m, start, x86mem_ptr(m, blk), end - start);
    if (pidx) x86_wr32(c, pidx, 0);
    if (cb && cb != 0xFFFFFFFFu) {
        for (int i = 0; i < 16; i++) {
            uint32_t fn = x86_rd32(c, cb + (uint32_t)i * 4); if (!fn) break;
            uint32_t args[3] = { base, 1, 0 }; x86_call_guest(c, fn, 3, args, NULL);
        }
    }
    return 0;
}

int vg_compat_run_pe(const char *path, const char *const *argv, int argc, VgCompatRunResult *out) {
    VgCompatRunResult r; memset(&r, 0, sizeof(r));
    if (!path) { r.rc = -64; if (out) *out = r; return -64; }
    Pe32Info info; char err[256] = {0};
    if (pe32_parse_file(path, &info, err, sizeof(err)) != 0) {
        vg_compat_logf("compat.exec.pe path=%s rc=parse-error detail=%s", path, err);
        r.rc = -65; snprintf(r.summary, sizeof(r.summary), "parse-error %s", err); if (out) *out = r; return -65;
    }
    if (info.is_protected || info.is_pe32plus || info.machine != 0x14c) {
        vg_compat_logf("compat.exec.pe path=%s class=NOT_RUNNABLE protected=%d bits=%d machine=0x%04x rc=3", path, info.is_protected, info.bits, info.machine);
        r.rc = 3; snprintf(r.summary, sizeof(r.summary), "NOT_RUNNABLE_CLASS protected=%d bits=%d", info.is_protected, info.bits); if (out) *out = r; return 3;
    }
    X86Mem *mem = x86mem_create();
    if (!mem) { vg_compat_logf("compat.exec.pe path=%s rc=oom-mem", path); r.rc = -70; if (out) *out = r; return -70; }
    X86Cpu cpu; x86_init(&cpu, mem);
    static WinEnv env; memset(&env, 0, sizeof(env)); /* large: keep off small iOS thread stacks */
    uint32_t base = 0;
    if (pe32_load(path, mem, &info, &base, err, sizeof(err)) != 0) {
        vg_compat_logf("compat.exec.pe path=%s rc=load-error detail=%s", path, err);
        x86_destroy(&cpu); x86mem_destroy(mem); r.rc = -65; if (out) *out = r; return -65;
    }
    if (x86mem_map(mem, 0x70100000u, 0x00100000u, X86_PROT_RW) != 0) { x86_destroy(&cpu); x86mem_destroy(mem); r.rc = -70; if (out) *out = r; return -70; }
    static char arg0[600]; snprintf(arg0, sizeof(arg0), "%s", path);
    char *gargv[64]; int g_argc = 0;
    gargv[g_argc++] = arg0;
    for (int i = 0; i < argc && g_argc < 64; i++) gargv[g_argc++] = (char *)(argv ? argv[i] : "");
    if (winenv_init(&env, &cpu, mem, &info, base, g_argc, gargv) != 0) { x86_destroy(&cpu); x86mem_destroy(mem); r.rc = -70; if (out) *out = r; return -70; }
    cpu.user = &env;
    Pe32Stats stats;
    if (pe32_resolve_imports(&info, mem, base, winenv_resolve, &env, &stats, err, sizeof(err)) != 0) {
        vg_compat_logf("compat.exec.pe path=%s rc=import-error detail=%s", path, err);
        winenv_shutdown(&env); x86_destroy(&cpu); x86mem_destroy(mem); r.rc = -66; if (out) *out = r; return -66;
    }
    winenv_finalize_data(&env);
    pe_setup_tls(&env, &cpu, mem, base);
    int jit_attached = 0;
    if (vg_compat_jit_active()) jit_attached = vg_compat_jit_attach(&cpu);
    const char *maxenv = getenv("VG_COMPAT_MAX_INSNS");
    uint64_t max_insns = maxenv ? strtoull(maxenv, NULL, 0) : 0ull;
    clock_t t0 = clock();
    int st = x86_run(&cpu, max_insns);
    double dt = (double)(clock() - t0) / (double)CLOCKS_PER_SEC;
    const char *stn = st == X86_RUN_EXIT ? "EXIT" : st == X86_RUN_FAULT ? "FAULT" : st == X86_RUN_MAXINSNS ? "MAXINSNS" : "SENTINEL";
    int exit_code = env.exit_called ? env.exit_code : (int)cpu.stop_code;
    int called = 0, uncalled_missing = 0; uint64_t host_calls = 0, missing_calls = 0;
    for (uint32_t i = 0; i < cpu.thunk_count; i++) { X86Thunk *t = &cpu.thunks[i];
        if (t->kind == 1 && t->calls) { called++; host_calls += t->calls; }
        if (t->kind == 0) { if (t->calls) missing_calls += t->calls; else uncalled_missing++; }
    }
    r.rc = (st == X86_RUN_FAULT || st == X86_RUN_MAXINSNS) ? 2 : (env.exit_called ? env.exit_code : 0);
    r.insns = cpu.insns; r.jit_blocks = cpu.jit_blocks; r.jit_steps = cpu.jit_steps; r.jit_fallbacks = cpu.jit_fallbacks;
    r.jit_mode = cpu.jit_blocks ? (cpu.jit_last_mode == 2 ? VG_COMPAT_MODE_JIT_NATIVE : VG_COMPAT_MODE_JIT_EMULATED) : VG_COMPAT_MODE_INTERP;
    snprintf(r.summary, sizeof(r.summary), "%s exit=%d insns=%llu jit_blocks=%llu jit_steps=%llu fallbacks=%llu api_called=%d host_calls=%llu unresolved_calls=%llu", stn, exit_code, (unsigned long long)cpu.insns, (unsigned long long)cpu.jit_blocks, (unsigned long long)cpu.jit_steps, (unsigned long long)cpu.jit_fallbacks, called, (unsigned long long)host_calls, (unsigned long long)missing_calls);
    vg_compat_logf("compat.exec.pe path=%s status=%s exit_code=%d insns=%llu elapsed=%.3fs jit_attached=%d jit_blocks=%llu jit_steps=%llu jit_fallbacks=%llu jit_mode=%s api_resolved_called=%d host_calls=%llu unresolved_called=%llu files_opened=%llu bytes_read=%llu bytes_written=%llu",
        path, stn, exit_code, (unsigned long long)cpu.insns, dt, jit_attached, (unsigned long long)cpu.jit_blocks, (unsigned long long)cpu.jit_steps, (unsigned long long)cpu.jit_fallbacks,
        r.jit_mode == VG_COMPAT_MODE_JIT_NATIVE ? "jit-native" : (r.jit_mode == VG_COMPAT_MODE_JIT_EMULATED ? "jit-emulated" : "interp"), called, (unsigned long long)host_calls, (unsigned long long)missing_calls,
        (unsigned long long)env.files_opened, (unsigned long long)env.bytes_read, (unsigned long long)env.bytes_written);
    if (jit_attached) vg_compat_jit_detach(&cpu);
    winenv_shutdown(&env); x86_destroy(&cpu); x86mem_destroy(mem);
    if (out) *out = r;
    return r.rc;
}
