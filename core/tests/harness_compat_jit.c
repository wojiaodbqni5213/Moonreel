/* harness_a64_jit.c — tests for x86-32→ARM64 JIT skeleton: IR builder/optimizer + A64 encoders golden vectors + compile. C99. */
#include "vgemu/compat/jit_ir.h"
#include "vgemu/compat/a64_emit.h"
#include <stdio.h>
#include <string.h>

static int pass, fail;
#define GOLD(expr, expect, name) do { uint32_t got_ = (uint32_t)(expr); if (got_ == (uint32_t)(expect)) { pass++; } else { fail++; printf("FAIL golden %-28s got=0x%08x want=0x%08x\n", name, got_, (uint32_t)(expect)); } } while (0)
#define OK(cond, name) do { if (cond) { pass++; printf("PASS %s\n", name); } else { fail++; printf("FAIL %s\n", name); } } while (0)

static void golden_tests(void) {
    GOLD(e_add_reg(0, 1, 2), 0x0B020020u, "add w0,w1,w2");
    GOLD(e_sub_reg(0, 1, 2), 0x4B020020u, "sub w0,w1,w2");
    GOLD(e_adds_reg(0, 1, 2), 0x2B020020u, "adds w0,w1,w2");
    GOLD(e_subs_reg(0, 1, 2), 0x6B020020u, "subs w0,w1,w2");
    GOLD(e_and_reg(0, 1, 2), 0x0A020020u, "and w0,w1,w2");
    GOLD(e_ands_reg(2, 0, 1), 0x6A010002u, "ands w2,w0,w1");
    GOLD(e_orr_reg(0, 31, 1), 0x2A0103E0u, "mov w0,w1 (orr)");
    GOLD(e_eor_reg(0, 1, 2), 0x4A020020u, "eor w0,w1,w2");
    GOLD(e_add_imm(0, 1, 5), 0x11001420u, "add w0,w1,#5");
    GOLD(e_sub_imm(2, 0, 1), 0x51000402u, "sub w2,w0,#1");
    GOLD(e_add_imm64(29, 31, 0), 0x910003FDu, "mov x29,sp");
    GOLD(e_add_imm64(31, 29, 0), 0x910003BFu, "mov sp,x29");
    GOLD(e_sub_imm64(31, 31, 0x40), 0xD10103FFu, "sub sp,sp,#0x40");
    GOLD(e_movz(0, 0x1234, 0), 0x52824680u, "movz w0,#0x1234");
    GOLD(e_movk(1, 0xABCD, 16), 0x72B579A1u, "movk w1,#0xabcd,lsl16");
    GOLD(e_mov_reg(0, 1), 0x2A0103E0u, "mov w0,w1");
    GOLD(e_mul(0, 1, 2), 0x1B027C20u, "mul w0,w1,w2");
    GOLD(e_madd(0, 1, 2, 3), 0x1B020C20u, "madd w0,w1,w2,w3");
    GOLD(e_udiv(0, 1, 2), 0x1AC20820u, "udiv w0,w1,w2");
    GOLD(e_sdiv(0, 1, 2), 0x1AC20C20u, "sdiv w0,w1,w2");
    GOLD(e_lslv(0, 1, 2), 0x1AC22020u, "lslv w0,w1,w2");
    GOLD(e_lsrv(0, 1, 2), 0x1AC22420u, "lsrv w0,w1,w2");
    GOLD(e_asrv(0, 1, 2), 0x1AC22820u, "asrv w0,w1,w2");
    GOLD(e_ldr_w(0, 1, 0), 0xB9400020u, "ldr w0,[x1]");
    GOLD(e_ldr_w(0, 1, 4), 0xB9400420u, "ldr w0,[x1,#4]");
    GOLD(e_str_w(0, 1, 0), 0xB9000020u, "str w0,[x1]");
    GOLD(e_str_w(2, 31, 12), 0xB9000FE2u, "str w2,[sp,#12]");
    GOLD(e_ldr_x(1, 31, 8), 0xF94007E1u, "ldr x1,[sp,#8]");
    GOLD(e_str_x(0, 31, 8), 0xF90007E0u, "str x0,[sp,#8]");
    GOLD(e_ldrb_w(0, 1, 0), 0x39400020u, "ldrb w0,[x1]");
    GOLD(e_strb_w(0, 1, 0), 0x39000020u, "strb w0,[x1]");
    GOLD(e_ldrh_w(0, 1, 0), 0x79400020u, "ldrh w0,[x1]");
    GOLD(e_strh_w(0, 1, 0), 0x79000020u, "strh w0,[x1]");
    GOLD(e_ret(), 0xD65F03C0u, "ret");
    GOLD(e_nop(), 0xD503201Fu, "nop");
    GOLD(e_br(0), 0xD61F0000u, "br x0");
    GOLD(e_blr(1), 0xD63F0020u, "blr x1");
    GOLD(e_b(0), 0x14000000u, "b +0");
    GOLD(e_b(5), 0x14000005u, "b +5");
    GOLD(e_bl(-1), 0x97FFFFFFu, "bl -1");
    GOLD(e_bcond(A64_NE, 0), 0x54000001u, "b.ne +0");
    GOLD(e_bcond(A64_NE, 3), 0x54000061u, "b.ne +3");
    GOLD(e_csel(0, 1, 2, A64_EQ), 0x1A820020u, "csel w0,w1,w2,eq");
    GOLD(e_cset(0, A64_EQ), 0x1A9F17E0u, "cset w0,eq");
    GOLD(e_cset(0, A64_NE), 0x1A9F07E0u, "cset w0,ne");
    GOLD(e_cmp_reg(1, 2), 0x6B02003Fu, "cmp w1,w2");
    GOLD(e_cmp_imm(0, 0), 0x7100001Fu, "cmp w0,#0");
    GOLD(e_stp_x29_x30_pre(), 0xA9BF7BFDu, "stp x29,x30,[sp,#-16]!");
    GOLD(e_ldp_x29_x30_post(), 0xA8C17BFDu, "ldp x29,x30,[sp],#16");
    OK(a64_ir_cond(IRCC_NE) == A64_NE && a64_ir_cond(IRCC_B) == A64_LO && a64_ir_cond(IRCC_AE) == A64_HS && a64_ir_cond(IRCC_BE) == A64_LS && a64_ir_cond(IRCC_L) == A64_LT && a64_ir_cond(IRCC_G) == A64_GT && a64_ir_cond(IRCC_LE) == A64_LE, "IRcc -> A64 cond mapping (signed/unsigned distinct)");
}

static void check_code(const A64Code *c, const char *name) {
    int ok = c->n > 0 && !c->overflow && !c->patch_fail && !c->unsupported_ir;
    int unknown = 0; for (int i = 0; i < c->n; i++) if (!a64_word_known(c->words[i])) { unknown++; if (unknown <= 3) printf("  unknown word[%d]=0x%08x\n", i, c->words[i]); }
    if (ok && unknown == 0) { pass++; printf("PASS %s: %d A64 words, all classified, frame=%dB\n", name, c->n, c->frame_bytes); }
    else { fail++; printf("FAIL %s: n=%d overflow=%d patchfail=%d unsup=%d unknown=%d\n", name, c->n, c->overflow, c->patch_fail, c->unsupported_ir, unknown); }
}

static void compiler_tests(void) {
    /* 1) hot loop: xor eax,eax; mov ecx,100; L: add eax,ecx; dec ecx; jnz L; ret */
    const uint8_t loop_code[] = { 0x31, 0xC0, 0xB9, 0x64, 0x00, 0x00, 0x00, 0x01, 0xC8, 0x49, 0x75, 0xFB, 0xC3 };
    IrFunc f; int n = ir_build_x86(&f, loop_code, sizeof(loop_code), 0x401000, 64);
    OK(n > 0, "decode loop x86 subset into IR");
    int loops = ir_detect_loops(&f); OK(loops == 1, "hot-loop detection (backward JCC -> 1 loop)");
    int cf = ir_const_fold(&f), cp = ir_copy_propagate(&f), alg = ir_alg_simplify(&f), dce = ir_dce(&f);
    IrStats st; ir_stats(&f, &st);
    printf("  loop stats: ir_insns=%d vregs=%d loops=%d const_folds=%d copies=%d algsimp=%d dce_removed=%d\n", st.insns, st.vregs, loops, cf, cp, alg, dce);
    /* verify hot instructions were NOT folded: DEC in loop stays DEC */
    int dec_kept = 0, jcc_kept = 0; for (int i = 0; i < f.n; i++) { if (f.ins[i].dead) continue; if (f.ins[i].op == IR_DEC && f.ins[i].hot) dec_kept++; if (f.ins[i].op == IR_JCC) jcc_kept++; }
    OK(dec_kept == 1 && jcc_kept == 1, "loop body not const-folded across backedge; JCC kept");
    A64Code code; int words = a64_compile_ir(&f, &code);
    check_code(&code, "A64 compile: hot loop add/dec/jnz");
    int bcond = 0; for (int i = 0; i < code.n; i++) if ((code.words[i] & 0xFF000010u) == 0x54000000u) { bcond++; int64_t imm = (int32_t)(code.words[i] << 8) >> 13; printf("  b.cond word[%d]=0x%08x cond=%d imm=%lld\n", i, code.words[i], code.words[i] & 0xf, (long long)((int32_t)((code.words[i] >> 5) << 13) >> 13)); (void)imm; }
    OK(bcond == 1, "loop emits exactly one conditional branch (b.cond)");
    printf("  code words:"); for (int i = 0; i < words; i++) printf(" %08x", code.words[i]); printf("\n");

    /* 2) straight-line constant folding: mov eax,3; add eax,4; mov ebx,eax; sub ebx,ebx; ret */
    const uint8_t lin[] = { 0xB8, 0x03, 0x00, 0x00, 0x00, 0x83, 0xC0, 0x04, 0x89, 0xC3, 0x29, 0xDB, 0xC3 };
    IrFunc g; int m = ir_build_x86(&g, lin, sizeof(lin), 0x402000, 64); OK(m > 0, "decode straight-line x86 subset into IR");
    int gcf = ir_const_fold(&g), gcp = ir_copy_propagate(&g), galg = ir_alg_simplify(&g), gdce = ir_dce(&g);
    int consts = 0, live = 0; for (int i = 0; i < g.n; i++) if (!g.ins[i].dead) { live++; if (g.ins[i].op == IR_CONST) consts++; }
    printf("  straight stats: ir_insns=%d vregs=%d const_folds=%d copies=%d algsimp=%d dce_removed=%d\n", live, g.cap_vreg, gcf, gcp, galg, gdce);
    int eax_is7 = 0; { int fv = g.final_reg[0]; for (int i = 0; i < g.n; i++) if (!g.ins[i].dead && g.ins[i].dst == fv && g.ins[i].op == IR_CONST && g.ins[i].imm == 7) eax_is7 = 1; }
    OK(gcf >= 2 && consts == 2 && eax_is7 && gdce >= 2 && live == 3, "const fold 3+4 -> 7, sub reg,reg -> 0, DCE removes copies");
    A64Code c2; a64_compile_ir(&g, &c2); check_code(&c2, "A64 compile: straight-line folded code");
    int has_ret = 0; for (int i = 0; i < c2.n; i++) if (c2.words[i] == e_ret()) has_ret = 1; OK(has_ret, "epilogue ends with RET");

    /* 3) unsupported opcode (CALL) is rejected by decoder -> interpreter fallback */
    const uint8_t callc[] = { 0xE8, 0, 0, 0, 0, 0xC3 };
    IrFunc h; int r = ir_build_x86(&h, callc, sizeof(callc), 0x403000, 16); OK(r == -2, "CALL rejected -> tier falls back to interpreter");
    /* 4) memory-form operand rejected */
    const uint8_t memc[] = { 0x8B, 0x00, 0xC3 }; /* mov eax,[eax] */
    IrFunc k; int r2 = ir_build_x86(&k, memc, sizeof(memc), 0x404000, 16); OK(r2 == -3, "memory form rejected by demo decoder (fallback)");
}
int main(void) {
    golden_tests(); compiler_tests();
    printf("SUMMARY harness_a64_jit PASS=%d FAIL=%d\n", pass, fail);
    return fail ? 1 : 0;
}
