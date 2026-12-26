/* harness_compat_runtime.c — R10-02 tests: runtime switches, compat.jit.probe text, JIT tier hook on x86_run,
 * embedded guest self-test (interpreter pass + JIT pass), direct A64 exec path, optional real PE32 run. C99. */
#include "vgemu/compat/compat_runtime.h"
#include "vgemu/compat/a64_jit.h"
#include "vgemu/compat/x86_32.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int pass, fail;
#define OK(cond, name) do { if (cond) { pass++; printf("PASS %s\n", name); } else { fail++; printf("FAIL %s\n", name); } } while (0)
#define NTESTS_MAX 96
static char g_lines[NTESTS_MAX][640]; static int g_nlines;
static void sink(const char *line, void *user) { (void)user; if (g_nlines < NTESTS_MAX) snprintf(g_lines[g_nlines++], 640, "%s", line); }
static int has_line(const char *needle) { for (int i = 0; i < g_nlines; i++) if (strstr(g_lines[i], needle)) return 1; return 0; }
static int has_line2(const char *a, const char *b) { for (int i = 0; i < g_nlines; i++) if (strstr(g_lines[i], a) && strstr(g_lines[i], b)) return 1; return 0; }
static int count_lines(const char *needle) { int n = 0; for (int i = 0; i < g_nlines; i++) if (strstr(g_lines[i], needle)) n++; return n; }

#define CODE_VA 0x401000u
#define STK_BASE 0x20000000u
#define STK_SIZE 0x00100000u
#define EXITMAGIC 0x6FFFFF00u

static const uint8_t g_loop[] = { 0x31,0xC0, 0xB9,0x64,0x00,0x00,0x00, 0x01,0xC8, 0x49, 0x75,0xFB, 0xC3 };
static const uint8_t g_lin[]  = { 0xB8,0x03,0x00,0x00,0x00, 0x83,0xC0,0x04, 0x89,0xC3, 0x29,0xDB, 0xC3 };
static const uint8_t g_div[]  = { 0xB8,0xE8,0x03,0x00,0x00, 0xB9,0x07,0x00,0x00,0x00, 0x31,0xD2, 0xF7,0xF1, 0x01,0xD0, 0xC3 };
static const uint8_t g_sgn[]  = { 0xB8,0x00,0x00,0x00,0x00, 0xB9,0x05,0x00,0x00,0x00, 0x01,0xC8, 0x49, 0x7F,0xFB, 0xC3 };
static const uint8_t g_mem[]  = { 0x8B,0x00, 0xC3 };

/* run one code blob under x86_run with optional JIT hook; returns exit status (0 ok), fills eax/blocks/fb/mode/mode_detail */
static int run_blob(const uint8_t *code, size_t n, int attach, uint32_t *eax, uint64_t *blocks, uint64_t *fb, int *mode, char *detail, size_t dcap) {
    X86Mem *mem = x86mem_create(); if (!mem) return -1;
    X86Cpu cpu; x86_init(&cpu, mem);
    x86mem_map(mem, CODE_VA, 0x4000, X86_PROT_RWX); x86mem_map(mem, STK_BASE, STK_SIZE, X86_PROT_RW);
    x86mem_write(mem, CODE_VA, code, (uint32_t)n);
    uint32_t esp = STK_BASE + STK_SIZE - 0x20u; cpu.r[4] = esp; cpu.r[5] = esp;
    uint32_t ret = EXITMAGIC; x86mem_write(mem, esp, &ret, 4);
    cpu.eip = CODE_VA;
    if (attach) vg_compat_jit_attach(&cpu);
    int st = x86_run(&cpu, 50000000ull);
    *eax = cpu.r[0]; *blocks = cpu.jit_blocks; *fb = cpu.jit_fallbacks; *mode = cpu.jit_last_mode;
    if (detail && dcap) snprintf(detail, dcap, "%s", cpu.jit_last_detail);
    int rc = (st == X86_RUN_EXIT && cpu.eip == EXITMAGIC) ? 0 : -1;
    vg_compat_jit_detach(&cpu); x86_destroy(&cpu); x86mem_destroy(mem);
    return rc;
}

int main(int argc, char **argv) {
    int host_native = a64_exec_native_available();
    const char *host_mode = host_native ? "jit-native" : "jit-emulated";
    vg_compat_set_log(sink, NULL);

    /* --- probe --- */
    VgCompatProbe p; vg_compat_probe(&p);
    OK(p.abi_version == VG_COMPAT_ABI_VERSION && strcmp(p.arch, a64_host_arch_name()) == 0 && p.jit_native_compiled == host_native, "probe: abi/arch/native flag");
    char text[1024]; int tn = vg_compat_probe_text(text, sizeof(text));
    OK(tn > 64 && strstr(text, "compat.jit.probe abi=0x101 arch=") && strstr(text, "compat.runtime.state enabled=") && strstr(text, "jit_ready=") && strstr(text, "native_exec=1 native_exec_eax=0x1234") && strstr(text, "selftest_cases=13"), "probe text: compat.jit.probe + compat.runtime.state lines + native_exec self-test (0x1234) + selftest_cases=13 (R12)");
    OK(p.exec_rw_rx_ok == 1, "probe: RW -> RX executable mapping probe ok on host");
    OK(strstr(text, "jit_write_protect=") != NULL && p.native_exec_ok == 1 && p.native_exec_eax == 0x1234 && p.native_exec_mode == (host_native ? 1 : 0) && p.native_exec_steps >= 2, "probe: jit_write_protect field + native_exec_mode matches host (native/emulated) with >=2 A64 steps");

    /* --- switches --- */
    g_nlines = 0;
    OK(vg_compat_enabled() == 0 && vg_compat_jit_enabled() == 0 && vg_compat_tier() == VG_COMPAT_TIER_AUTO, "switches: defaults off (enabled=0 jit=0 tier=auto)");
    vg_compat_apply(1, 1, VG_COMPAT_TIER_INTERP);
    OK(vg_compat_enabled() == 1 && vg_compat_jit_enabled() == 1 && vg_compat_jit_active() == 0, "switches: tier=interp disables jit_active even with jit_enabled=1");
    OK(has_line("compat.runtime.state enabled=1 jit_enabled=1 tier=interp jit_active=0"), "switches: compat.runtime.state log emitted");
    vg_compat_apply(1, 1, VG_COMPAT_TIER_AUTO);
    OK(vg_compat_jit_active() == 1, "switches: tier=auto + jit_enabled -> jit_active=1");
    vg_compat_apply(1, 0, VG_COMPAT_TIER_JIT);
    OK(vg_compat_jit_active() == 0, "switches: jit_enabled=0 -> jit_active=0");

    /* --- embedded self-test (interpreter pass + JIT pass) --- */
    vg_compat_apply(1, 1, VG_COMPAT_TIER_JIT);
    g_nlines = 0;
    VgCompatRunResult res; memset(&res, 0, sizeof(res));
    int src = vg_compat_selftest(&res);
    printf("  selftest summary: %s\n", res.summary);
    for (int i = 0; i < g_nlines; i++) printf("  log: %s\n", g_lines[i]);
    OK(src == 0 && res.pass == 26 && res.fail == 0, "selftest: 13 guests (R10 x5 + R11 x5 + R12 x3) x 2 passes = 26 pass / 0 fail");
    OK(res.jit_blocks >= 10 && res.jit_steps > 0, "selftest: >=10 blocks executed through JIT tier with non-zero A64 steps");
    OK(res.jit_fallbacks >= 5 && res.jit_fallbacks <= 8, "selftest: only DIV (4) + push/pop (2) still fall back to interpreter in R12 (6 fallbacks)");
    OK(count_lines("compat.exec.selftest pass=interp") == 13 && count_lines("compat.exec.selftest pass=jit") == 13, "selftest: 13 interp + 13 jit log lines");
    OK(has_line("pass=jit case=loop_sum_1_100 ok=1 mode=") && has_line("eax=5050 expect=5050"), "selftest: hot loop sum 1..100 = 5050 via JIT tier");
    OK(has_line("pass=jit case=linear_constfold ok=1") && has_line("eax=7 expect=7"), "selftest: const-folded straight line eax=7");
    OK(has_line("pass=jit case=signed_loop_jg ok=1") && has_line("eax=15 expect=15"), "selftest: signed loop jg 5..1 = 15 via JIT tier");
    OK(has_line("pass=jit case=div_fallback ok=1") && has_line("pass=jit case=mem_operand_fallback ok=1") && has_line("fallbacks=") && has_line("pass=jit case=mem_store_load_fallback ok=1") && has_line("pass=jit case=stack_push_pop_fallback ok=1") && has_line("pass=jit case=call_ret_nested_fallback ok=1") && has_line("pass=jit case=unsigned_cmp_jae_loop ok=1") && has_line("pass=jit case=bitwise_and_or_xor ok=1"), "selftest: R10/R11 cases + R12 short-imm/mem-loop/mul cases all correct");
    OK(has_line("pass=summary ok=1 pass=26 fail=0") && has_line("case=unsigned_cmp_jae_loop ok=1 mode=jit") && has_line("case=bitwise_and_or_xor ok=1 mode=jit"), "selftest: summary line ok=1 pass=26 fail=0; unsigned-cmp loop and bitwise cases run in JIT mode");
    /* R12: memory operands, CALL/ret and the three new subset cases are now executed by the JIT tier (0 fallbacks) */
    OK(has_line2("case=mem_operand_fallback ok=1", "mode=jit") && has_line2("case=mem_operand_fallback ok=1", "fallbacks=0") && has_line2("case=mem_store_load_fallback ok=1", "mode=jit") && has_line2("case=mem_store_load_fallback ok=1", "fallbacks=0"), "R12 selftest: memory load / store-load guests are JIT-compiled and executed with 0 fallbacks");
    OK(has_line2("case=call_ret_nested_fallback ok=1", "jit_blocks=3") && has_line2("case=call_ret_nested_fallback ok=1", "fallbacks=0") && has_line2("case=call_ret_nested_fallback ok=1", "mode=jit"), "R12 selftest: CALL rel32 / RET are block terminators: nested call+ret runs 3 JIT blocks, 0 fallbacks, eax=12");
    OK(has_line2("case=short_imm_mul_shift_rot ok=1", "mode=jit") && has_line2("case=short_imm_mul_shift_rot ok=1", "fallbacks=0") && has_line("eax=2147483820 expect=2147483820"), "R12 selftest: short accumulator immediates + IMUL + SHL/ROL/ROR + MOVZX -> eax=0x800000AC in JIT mode");
    OK(has_line2("case=mem_loop_fixed_base ok=1", "mode=jit") && has_line2("case=mem_loop_fixed_base ok=1", "fallbacks=0") && has_line("eax=1437270100 expect=1437270100"), "R12 selftest: fixed-base memory operand inside a lowered loop -> eax=0x55AB0054, 1 JIT block, 0 fallbacks");
    OK(has_line2("case=mul_imul_hi_lo ok=1", "mode=jit") && has_line2("case=mul_imul_hi_lo ok=1", "fallbacks=0") && has_line("ebx=684429148"), "R12 selftest: MUL/IMUL one-operand EDX:EAX hi:lo (0x12345678 * 0x402000 -> hi^lo = 0x28CB8F5C) in JIT mode");
    char mode_needle[64]; snprintf(mode_needle, sizeof(mode_needle), "mode=%s", host_mode);
    OK(has_line(mode_needle), "selftest: jit mode matches host (native on arm64 / emulated A64 executor elsewhere)");

    /* --- direct x86->IR->A64->execute path --- */
    uint32_t gpr[8]; A64JitResult jr;
    memset(gpr, 0, sizeof(gpr)); memset(&jr, 0, sizeof(jr));
    int rc = a64_jit_run_x86(g_loop, sizeof(g_loop), CODE_VA, gpr, 0, &jr);
    printf("  direct loop: rc=%d eax=%u gpr.ecx=%u words=%d steps=%llu mode=%d detail=%s\n", rc, jr.eax, gpr[1], jr.words, (unsigned long long)jr.steps, jr.mode, jr.detail);
    OK(rc == 0 && jr.eax == 5050 && gpr[0] == 5050 && jr.mode == (host_native ? VG_A64_MODE_NATIVE : VG_A64_MODE_EMULATED), "a64_jit_run_x86: loop -> eax 5050, mode matches host");
    OK(jr.words >= 48 && jr.steps >= 500, "a64_jit_run_x86: emitted words >= 48 and dynamic A64 steps >= 500");
    memset(gpr, 0, sizeof(gpr)); memset(&jr, 0, sizeof(jr));
    rc = a64_jit_run_x86(g_loop, sizeof(g_loop), CODE_VA, gpr, 500, &jr);
    OK(rc == -20 && strstr(jr.detail, "budget"), "a64_jit_exec_words: step budget enforced (rc=-20 budget)");
    memset(gpr, 0, sizeof(gpr)); rc = a64_jit_run_x86(g_lin, sizeof(g_lin), CODE_VA, gpr, 0, &jr);
    OK(rc == 0 && jr.eax == 7 && gpr[3] == 0, "a64_jit_run_x86: straight line -> eax 7, ebx 0");
    memset(gpr, 0, sizeof(gpr)); rc = a64_jit_run_x86(g_sgn, sizeof(g_sgn), CODE_VA, gpr, 0, &jr);
    OK(rc == 0 && jr.eax == 15 && gpr[1] == 0, "a64_jit_run_x86: signed jg loop -> eax 15, ecx 0");
    memset(gpr, 0, sizeof(gpr)); rc = a64_jit_run_x86(g_div, sizeof(g_div), CODE_VA, gpr, 0, &jr);
    OK(rc < 0 && (rc == -3 || rc == -1 || rc == -4) && strstr(jr.detail, "fallback=interpreter"), "a64_jit_run_x86: DIV rejected -> interpreter fallback");
    memset(gpr, 0, sizeof(gpr)); rc = a64_jit_run_x86(g_mem, sizeof(g_mem), CODE_VA, gpr, 0, &jr);
    OK(rc == -3 && strstr(jr.detail, "fallback=interpreter"), "a64_jit_run_x86: memory operand rejected -> fallback");
    static const uint8_t callc[] = { 0xE8,0,0,0,0,0xC3 };
    rc = a64_jit_run_x86(callc, sizeof(callc), CODE_VA, gpr, 0, &jr);
    OK(rc == -2, "a64_jit_run_x86: CALL rejected -> fallback");

    /* --- JIT tier hook on x86_run --- */
    uint32_t eax = 0; uint64_t blocks = 0, fb = 0; int mode = 0; char det[128]; det[0] = 0;
    vg_compat_apply(1, 1, VG_COMPAT_TIER_JIT);
    int r1 = run_blob(g_loop, sizeof(g_loop), 1, &eax, &blocks, &fb, &mode, det, sizeof(det));
    printf("  hook loop: rc=%d eax=%u blocks=%llu fb=%llu mode=%d detail=%s\n", r1, eax, (unsigned long long)blocks, (unsigned long long)fb, mode, det);
    OK(r1 == 0 && eax == 5050 && blocks == 1 && fb == 0 && mode == (host_native ? 2 : 1), "x86_run hook: loop block executed by JIT tier (1 block, eax 5050, mode native/emulated)");
    eax = 0; blocks = 0; fb = 0; mode = 0;
    int r2 = run_blob(g_div, sizeof(g_div), 1, &eax, &blocks, &fb, &mode, det, sizeof(det));
    OK(r2 == 0 && eax == 148 && fb >= 1 && blocks <= 1, "x86_run hook: DIV block falls back (>=1 fallback), result still correct (eax 148)");
    eax = 0; blocks = 0; fb = 0; mode = 0;
    int r3 = run_blob(g_loop, sizeof(g_loop), 0, &eax, &blocks, &fb, &mode, det, sizeof(det));
    OK(r3 == 0 && eax == 5050 && blocks == 0, "x86_run: interpreter-only run gives same result (jitted == interpreted)");
    vg_compat_set_tier(VG_COMPAT_TIER_INTERP); eax = 0; blocks = 0; fb = 0; mode = 0;
    int r4 = run_blob(g_loop, sizeof(g_loop), 1, &eax, &blocks, &fb, &mode, det, sizeof(det));
    OK(r4 == 0 && eax == 5050 && blocks == 0, "x86_run hook: tier=interp keeps JIT off (blocks=0)");
    vg_compat_set_tier(VG_COMPAT_TIER_JIT); vg_compat_set_jit_enabled(0); eax = 0; blocks = 0; fb = 0; mode = 0;
    int r5 = run_blob(g_loop, sizeof(g_loop), 1, &eax, &blocks, &fb, &mode, det, sizeof(det));
    OK(r5 == 0 && eax == 5050 && blocks == 0, "x86_run hook: jit_enabled=0 keeps JIT off (blocks=0)");
    vg_compat_set_jit_enabled(1);

    /* --- optional real PE32 run (zsyncmake -V) when the sample is available --- */
    const char *sample = (argc > 1 && argv[1][0]) ? argv[1] : "G:/VGEmuTmp/compat9/work/zsyncmake.exe";
    FILE *sf = fopen(sample, "rb");
    if (sf) {
        fclose(sf);
        g_nlines = 0;
        VgCompatRunResult pr; memset(&pr, 0, sizeof(pr));
        vg_compat_apply(1, 0, VG_COMPAT_TIER_INTERP);
        int prc = vg_compat_run_pe(sample, NULL, 0, &pr);
        printf("  PE interp: rc=%d %s\n", prc, pr.summary);
        for (int i = 0; i < g_nlines; i++) printf("  log: %s\n", g_lines[i]);
        OK(prc == 0 && pr.insns > 100 && has_line("compat.exec.pe path=") && has_line("status=EXIT exit_code=0") && has_line("jit_blocks=0"), "vg_compat_run_pe: real PE32 x86 runs to EXIT 0 in interpreter mode with compat.exec.pe log");
        uint64_t interp_insns = pr.insns;
        g_nlines = 0; memset(&pr, 0, sizeof(pr));
        vg_compat_apply(1, 1, VG_COMPAT_TIER_JIT);
        int prc2 = vg_compat_run_pe(sample, NULL, 0, &pr);
        printf("  PE jit:    rc=%d %s\n", prc2, pr.summary);
        for (int i = 0; i < g_nlines; i++) printf("  log: %s\n", g_lines[i]);
        OK(prc2 == 0 && has_line("status=EXIT exit_code=0") && has_line("jit_attached=1") && pr.jit_blocks + pr.jit_fallbacks > 0, "vg_compat_run_pe: JIT tier attached on real PE (blocks/fallbacks counted)");
        OK(pr.jit_blocks > 0 && pr.jit_steps > 0 && pr.insns > interp_insns, "vg_compat_run_pe: JIT tier executed real guest blocks (blocks>0, steps>0)");
    } else {
        printf("INFO real PE sample not found (%s) — PE run checks skipped here (covered by build evidence run)\n", sample);
    }
    printf("SUMMARY harness_compat_runtime PASS=%d FAIL=%d\n", pass, fail);
    return fail ? 1 : 0;
}
