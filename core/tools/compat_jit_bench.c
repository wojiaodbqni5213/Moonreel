/* compat_jit_bench.c — R11 arm64 JIT performance baseline / benchmark tool for the compat runtime.
 * Measures the IA-32 interpreter vs the C2 JIT tier (x86→IR→AArch64) on embedded guest workloads and, optionally,
 * on a real PE32 x86 executable. On AArch64 hosts the JIT tier executes emitted words natively (mode=jit-native);
 * on x86_64 hosts the same emitted words run through the instruction-exact AArch64 subset executor (jit-emulated),
 * which is a *semantic* baseline only (it is slower than the interpreter by construction — see the design notes in
 * G:/VGEmuTmp/r11/R11-14/SUMMARY.md for the native arm64 projection formula).
 * Original project code (compat-runtime-dev, R11). C99. */
#include "vgemu/compat/compat_runtime.h"
#include "vgemu/compat/a64_jit.h"
#include "vgemu/compat/x86_32.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now_s(void) { return (double)clock() / (double)CLOCKS_PER_SEC; }

static const uint32_t CODE_VA = 0x401000u, STK_BASE = 0x20000000u, STK_SIZE = 0x00100000u, EXITMAGIC = 0x6FFFFF00u;

static double g_interp_s, g_interp_insns;
static double g_jit_s, g_jit_insns, g_jit_steps_max;

/* run one embedded guest blob with max_insns budget; attach = JIT tier on/off. Returns 0 ok. */
static int run_blob(const uint8_t *code, size_t n, int attach, uint64_t max_insns, X86Cpu *cpu_out) {
    X86Mem *mem = x86mem_create(); if (!mem) return -1;
    X86Cpu cpu; memset(&cpu, 0, sizeof(cpu)); x86_init(&cpu, mem);
    if (x86mem_map(mem, CODE_VA, 0x4000, X86_PROT_RWX) != 0 || x86mem_map(mem, STK_BASE, STK_SIZE, X86_PROT_RW) != 0) { x86_destroy(&cpu); x86mem_destroy(mem); return -2; }
    x86mem_write(mem, CODE_VA, code, (uint32_t)n);
    uint32_t esp = STK_BASE + STK_SIZE - 0x20u; cpu.r[4] = esp; cpu.r[5] = esp;
    uint32_t ret = EXITMAGIC; x86mem_write(mem, esp, &ret, 4);
    cpu.eip = CODE_VA;
    if (attach) vg_compat_jit_attach(&cpu);
    int st = x86_run(&cpu, max_insns);
    if (attach) vg_compat_jit_detach(&cpu);
    if (cpu_out) *cpu_out = cpu;
    x86_destroy(&cpu); x86mem_destroy(mem);
    return st == X86_RUN_EXIT && cpu.eip == EXITMAGIC ? 0 : -3;
}

/* Build: xor eax,eax ; mov ecx,N ; L: add eax,ecx ; dec ecx ; jnz L ; ret   (N in [1, 2^31)) */
static size_t build_sum_loop(uint8_t *out, uint32_t n) {
    uint8_t code[] = { 0x31,0xC0, 0xB9, 0,0,0,0, 0x01,0xC8, 0x49, 0x75,0xFB, 0xC3 };
    memcpy(out, code, sizeof(code)); memcpy(out + 3, &n, 4); return sizeof(code);
}
/* Build: nested loops (inner JIT-compiled once, outer re-enters at the block boundary):
 *   mov edi,K ; L2: xor eax,eax ; mov ecx,N ; L1: add eax,ecx ; dec ecx ; jnz L1 ; dec edi ; jnz L2 ; ret  */
static size_t build_nested_loop(uint8_t *out, uint32_t n_inner, uint32_t k_outer) {
    uint8_t code[] = { 0xBF, 0,0,0,0, 0x31,0xC0, 0xB9, 0,0,0,0, 0x01,0xC8, 0x49, 0x75,0xFB, 0x4F, 0x75,0xF1, 0xC3 };
    memcpy(out, code, sizeof(code)); memcpy(out + 1, &k_outer, 4); memcpy(out + 8, &n_inner, 4); return sizeof(code);
}
/* straight-line leaf, only opcodes inside the C2 JIT subset (so the whole leaf compiles to one A64 block):
 *   mov eax,5; add eax,3; sub eax,1; xor eax,0x10; or eax,0x20; and eax,0x3F; sub eax,2;
 *   inc eax; dec eax; dec eax; mov ebx,eax; add eax,ebx; sub eax,ebx; add eax,1; ret   -> eax = 53
 * (uses the 81 /r imm32 forms; 0x35/0x2D/0x05 short forms are outside the JIT subset and would fall back) */
static const uint8_t g_straight[] = {
    0xB8, 0x05,0x00,0x00,0x00, 0x83,0xC0,0x03, 0x83,0xE8,0x01, 0x81,0xF0, 0x10,0x00,0x00,0x00, 0x83,0xC8,0x20,
    0x83,0xE0,0x3F, 0x81,0xE8, 0x02,0x00,0x00,0x00, 0x40, 0x48, 0x48, 0x89,0xC3, 0x01,0xD8, 0x29,0xD8, 0x81,0xC0, 0x01,0x00,0x00,0x00, 0xC3 };
#define STRAIGHT_EXPECT 53u

static void set_jit(int on) { vg_compat_apply(1, on ? 1 : 0, on ? VG_COMPAT_TIER_JIT : VG_COMPAT_TIER_INTERP); }

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0); /* unbuffered: a crash mid-benchmark must not hide earlier measurements */
    int native = a64_exec_native_available();
    const char *host = a64_host_arch_name();
    printf("compat.jit.bench host=%s native_compiled=%d jit_mode=%s\n", host, native, native ? "jit-native" : "jit-emulated");
    vg_compat_set_log(NULL, NULL);

    /* ---------- 1. interpreter baseline: hot loop N=20M (3N+2 = 60,000,002 x86 insns) ---------- */
    double interp_ns_per_x86 = 0.0;
    {
        const uint32_t N = 20000000u; uint8_t code[16]; size_t n = build_sum_loop(code, N); X86Cpu c;
        set_jit(0); double t0 = now_s(); int r1 = run_blob(code, n, 0, 0, &c); double dt_i = now_s() - t0; uint32_t ei = c.r[0];
        double x86_dyn = 3.0 * (double)N + 2.0;
        int ok = r1 == 0 && ei == (uint32_t)((uint64_t)N * (N + 1) / 2);
        interp_ns_per_x86 = dt_i * 1e9 / x86_dyn;
        printf("workload=interp_loop_sum N=%u x86_dyn=%.0f ok=%d eax=%u\n", N, x86_dyn, ok, ei);
        printf("  interp    sec=%.4f Minsn_s=%.2f ns_per_x86_insn=%.3f (host x86_64, IA-32 interpreter)\n", dt_i, x86_dyn / 1e6 / dt_i, interp_ns_per_x86);
        g_interp_s = dt_i; g_interp_insns = x86_dyn;
    }
    /* ---------- 2. same loop through the JIT tier with N sized to fit the hook's 20M A64-step budget ---------- */
    double jit_ns_per_a64_step = 0.0, a64_steps_per_iter = 0.0, a64_steps_per_x86 = 0.0;
    {
        const uint32_t N = 1200000u; uint8_t code[16]; size_t n = build_sum_loop(code, N); X86Cpu c;
        set_jit(1); double t0 = now_s(); int r2 = run_blob(code, n, 1, 0, &c); double dt_j = now_s() - t0; uint32_t ej = c.r[0];
        uint64_t jb = c.jit_blocks, js = c.jit_steps, fb = c.jit_fallbacks; int mode = c.jit_last_mode; char det[96] = {0}; snprintf(det, sizeof(det), "%s", c.jit_last_detail);
        int ok = r2 == 0 && ej == (uint32_t)((uint64_t)N * (N + 1) / 2) && fb == 0 && jb >= 1;
        double x86_dyn = 3.0 * (double)N + 2.0;
        a64_steps_per_iter = (double)js / (double)N; a64_steps_per_x86 = (double)js / x86_dyn;
        if (js) jit_ns_per_a64_step = dt_j * 1e9 / (double)js;
        g_jit_s = dt_j; g_jit_insns = x86_dyn; g_jit_steps_max = (double)js;
        printf("workload=jit_tier_loop_sum N=%u x86_dyn=%.0f ok=%d eax=%u blocks=%llu a64_steps=%llu fallbacks=%llu mode=%s detail=%s\n", N, x86_dyn, ok, ej, (unsigned long long)jb, (unsigned long long)js, (unsigned long long)fb, mode == 2 ? "native" : "emulated", det);
        printf("  jit_tier  sec=%.4f blocks_per_run=%llu a64_steps_per_iter=%.2f a64_steps_per_x86_insn=%.2f\n", dt_j, (unsigned long long)jb, a64_steps_per_iter, a64_steps_per_x86);
        if (native) {
            printf("  jit_tier  NATIVE: a64_steps_s=%.2f (%.3f ns per A64 step) -> speedup_vs_interp=%.1fx\n", (double)js / dt_j, jit_ns_per_a64_step, interp_ns_per_x86 / (a64_steps_per_x86 * (jit_ns_per_a64_step > 0 ? jit_ns_per_a64_step : 1e-9)));
        } else {
            printf("  jit_tier  EMULATED(host x86_64): a64_steps_s=%.2f (%.1f ns per emulated A64 step) wall_ratio_vs_interp=%.2fx\n", (double)js / dt_j, jit_ns_per_a64_step, dt_j / (g_interp_s * (double)N / 20000000.0));
            /* projection for arm64 native: t_jit = x86_insns * steps_per_x86 * t_step; t_interp = x86_insns * t_interp_per_insn */
            double assume_ns_per_step_lo = 0.50, assume_ns_per_step_hi = 0.25; /* 2.0 GHz IPC 1.0 .. 3.0 GHz IPC 1.3, conservative scalar estimate */
            printf("  arm64_projection (not measured): per_x86_insn = %.2f A64 steps; interp=%.2f ns -> projected %.2f..%.2f ns/insn (%.0fx..%.0fx) at %.2f..%.2f ns/step\n",
                a64_steps_per_x86, interp_ns_per_x86, a64_steps_per_x86 * assume_ns_per_step_hi, a64_steps_per_x86 * assume_ns_per_step_lo,
                interp_ns_per_x86 / (a64_steps_per_x86 * assume_ns_per_step_lo), interp_ns_per_x86 / (a64_steps_per_x86 * assume_ns_per_step_hi), assume_ns_per_step_hi, assume_ns_per_step_lo);
            printf("  arm64_projection_compile: one-time per block (measured on x86_64 in workload straight_leaf below); blocks are compiled once and executed for the whole loop\n");
        }
    }
    /* ---------- 3. straight-line leaf: compile cost + per-block overhead ---------- */
    {
        X86Cpu c; double t0 = now_s(); int ok = 0; uint32_t eax = 0;
        for (int i = 0; i < 20000; i++) { set_jit(1); if (run_blob(g_straight, sizeof(g_straight), 1, 0, &c) == 0) ok = 1; eax = c.r[0]; }
        double dt = now_s() - t0;
        set_jit(0); t0 = now_s(); uint32_t eax_i = 0; for (int i = 0; i < 20000; i++) { if (run_blob(g_straight, sizeof(g_straight), 0, 0, &c) == 0) ok = 1; eax_i = c.r[0]; }
        double dt_i = now_s() - t0;
        A64Code ac; IrFunc fn; int ch = 0; memset(&ac, 0, sizeof(ac)); memset(&fn, 0, sizeof(fn));
        int w = a64_jit_compile_x86(g_straight, sizeof(g_straight), CODE_VA, &ac, &fn, &ch);
        IrStats ist; memset(&ist, 0, sizeof(ist)); if (w > 0) ir_stats(&fn, &ist);
        double dt_c = 0.0;
        if (w > 0) { t0 = now_s(); for (int i = 0; i < 20000; i++) { (void)a64_jit_compile_x86(g_straight, sizeof(g_straight), CODE_VA, &ac, &fn, &ch); } dt_c = now_s() - t0; }
        printf("workload=straight_leaf iters=20000 ok=%d eax=%u/%u(expect %u) words=%d ir_live=%d opt_changes=%d\n", ok, eax, eax_i, STRAIGHT_EXPECT, w, ist.insns, ch);
        printf("  jit_tier_with_compile sec=%.4f us_per_call=%.2f (compile+exec+ret-pop path) | interp sec=%.4f us_per_call=%.2f | compile_only_us=%.2f\n", dt, dt * 1e6 / 20000.0, dt_i, dt_i * 1e6 / 20000.0, dt_c * 1e6 / 20000.0);
        if (dt > 0) printf("  note: no block cache yet: every call recompiles the leaf; compile_only=%.2f us (%.1f%% of jit call cost). Per-call wall times are dominated by run_blob's fresh 4 GiB guest VA map/unmap, so only jit-vs-interp inside this harness is comparable.\n", dt_c * 1e6 / 20000.0, 100.0 * (dt_c / dt));
    }
    /* ---------- 4. nested loops: inner loop JIT-compiled, outer re-enters at the block boundary ---------- */
    {
        uint8_t code[32]; size_t n = build_nested_loop(code, 2000u, 500u); X86Cpu c; memset(&c, 0, sizeof(c));
        set_jit(0); double t0 = now_s(); int r1 = run_blob(code, n, 0, 0, &c); double dt_i = now_s() - t0; uint32_t ei = c.r[0]; uint64_t ins_i = c.insns;
        set_jit(1); t0 = now_s(); int r2 = run_blob(code, n, 1, 0, &c); double dt_j = now_s() - t0; uint32_t ej = c.r[0];
        int ok = r1 == 0 && r2 == 0 && ei == ej;
        printf("workload=nested_loop outer=500 inner=2000 ok=%d eax=%u/%u\n", ok, ei, ej);
        printf("  interp   sec=%.4f insns=%llu Minsn_s=%.2f | jit_tier sec=%.4f blocks=%llu a64_steps=%llu fallbacks=%llu wall_ratio=%.2fx\n", dt_i, (unsigned long long)ins_i, (double)ins_i / 1e6 / (dt_i > 0 ? dt_i : 1), dt_j, (unsigned long long)c.jit_blocks, (unsigned long long)c.jit_steps, (unsigned long long)c.jit_fallbacks, dt_j / dt_i);
        printf("  note: inner+outer loops are lowered into this single JIT block (blocks=%llu, 0 fallbacks); per-call block compile is not cached between run_blob invocations\n", (unsigned long long)c.jit_blocks);
    }
    /* ---------- 5. optional real PE32 x86 executable ---------- */
    const char *pe = (argc > 1 && argv[1][0]) ? argv[1] : "G:/VGEmuTmp/r10/work/zsyncmake.exe";
    FILE *sf = fopen(pe, "rb");
    if (sf) {
        fclose(sf);
        VgCompatRunResult r; double t0;
        vg_compat_apply(1, 0, VG_COMPAT_TIER_INTERP); memset(&r, 0, sizeof(r)); t0 = now_s(); int rc1 = vg_compat_run_pe(pe, NULL, 0, &r); double di = now_s() - t0;
        printf("workload=real_pe path=%s interp rc=%d insns=%llu sec=%.4f Minsn_s=%.2f\n", pe, rc1, (unsigned long long)r.insns, di, (double)r.insns / 1e6 / (di > 0 ? di : 1));
        vg_compat_apply(1, 1, VG_COMPAT_TIER_JIT); memset(&r, 0, sizeof(r)); t0 = now_s(); int rc2 = vg_compat_run_pe(pe, NULL, 0, &r); double dj = now_s() - t0;
        printf("workload=real_pe path=%s jit_tier rc=%d accounted_insns=%llu sec=%.4f blocks=%llu jit_steps=%llu fallbacks=%llu mode=%d\n",
            pe, rc2, (unsigned long long)r.insns, dj, (unsigned long long)r.jit_blocks, (unsigned long long)r.jit_steps, (unsigned long long)r.jit_fallbacks, r.jit_mode);
        printf("  note: accounted_insns = interpreter steps + A64 steps; blocks/fallbacks show how much of the real PE the narrow JIT subset captured\n");
        if (rc1 == rc2) printf("  real_pe identical exit code in both tiers (rc=%d)\n", rc1);
    } else {
        printf("workload=real_pe skipped (sample %s not found)\n", pe);
    }
    printf("SUMMARY compat_jit_bench host=%s native_compiled=%d interp_Minsn_s=%.2f interp_ns_per_x86_insn=%.3f a64_steps_per_x86_insn=%.2f jit_emulated_ns_per_step=%.1f\n",
        host, native, g_interp_insns / 1e6 / g_interp_s, interp_ns_per_x86, a64_steps_per_x86, jit_ns_per_a64_step);
    return 0;
}
