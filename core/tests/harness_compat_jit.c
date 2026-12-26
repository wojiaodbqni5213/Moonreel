/* harness_a64_jit.c — tests for x86-32→ARM64 JIT skeleton: IR builder/optimizer + A64 encoders golden vectors + compile. C99. */
#include "vgemu/compat/jit_ir.h"
#include "vgemu/compat/a64_emit.h"
#include "vgemu/compat/a64_jit.h"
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
    /* R12 encoders: rotate, high multiply, bitfield extend, register-offset guest memory */
    GOLD(e_rorv(0, 1, 2), 0x1AC22C20u, "rorv w0,w1,w2");
    GOLD(e_umulh(0, 1, 2), 0x9BC20020u, "umulh w0,w1,w2");
    GOLD(e_smulh(0, 1, 2), 0x9B420020u, "smulh w0,w1,w2");
    GOLD(e_ubfm(2, 0, 0, 7), 0x53001C02u, "ubfm w2,w0,#0,#7 (zext8)");
    GOLD(e_ubfm(2, 0, 0, 15), 0x53003C02u, "ubfm w2,w0,#0,#15 (zext16)");
    GOLD(e_sbfm(2, 0, 0, 7), 0x13001C02u, "sbfm w2,w0,#0,#7 (sext8)");
    GOLD(e_ldr_w_reg(5, 3, 4, 2), 0xB8644865u, "ldr w5,[x3,w4,uxtw]");
    GOLD(e_str_w_reg(5, 3, 4, 2), 0xB8244865u, "str w5,[x3,w4,uxtw]");
    GOLD(e_ldrb_reg(5, 3, 4, 2), 0x38644865u, "ldrb w5,[x3,w4,uxtw]");
    GOLD(e_strb_reg(5, 3, 4, 2), 0x38244865u, "strb w5,[x3,w4,uxtw]");
    GOLD(e_ldrh_reg(5, 3, 4, 2), 0x78644865u, "ldrh w5,[x3,w4,uxtw]");
    GOLD(e_strh_reg(5, 3, 4, 2), 0x78244865u, "strh w5,[x3,w4,uxtw]");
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
static int count_op(const IrFunc *f, IrOp op) { int n = 0; for (int i = 0; i < f->n; i++) if (!f->ins[i].dead && f->ins[i].op == op) n++; return n; }
/* R12: extended subset decode/compile tests (memory operands, CALL terminator, short immediates, MUL/shifts/rotate) */
static void r12_tests(void) {
    A64GuestMem gm; memset(&gm, 0, sizeof(gm));
    uint8_t fake[16]; memset(fake, 0, sizeof(fake)); gm.base = fake; gm.committed = fake; gm.prot = fake; gm.pages = 8; /* non-NULL descriptor enables the extended decoder */
    A64Code code; IrFunc f; int ch = 0;
    /* 1) classic entry still rejects CALL and memory forms (R10 semantics frozen) */
    const uint8_t callc[] = { 0xE8, 0, 0, 0, 0, 0xC3 };
    IrFunc h; OK(ir_build_x86(&h, callc, sizeof(callc), 0x403000, 16) == -2, "R12: classic ir_build_x86 still rejects CALL (-2)");
    const uint8_t memc[] = { 0x8B, 0x00, 0xC3 };
    IrFunc k; OK(ir_build_x86(&k, memc, sizeof(memc), 0x404000, 16) == -3, "R12: classic ir_build_x86 still rejects memory operand (-3)");
    /* 2) extended decoder: mov eax,[eax]; ret -> LEA + LOAD32, one guarded read access, trace-mode block */
    IrFunc g; int n = ir_build_x86_ex(&g, memc, sizeof(memc), 0x404000, 16, 1);
    OK(n > 0 && g.mem_n == 2 && g.mem[0].base == 0 && g.mem[0].index == -1 && g.mem[0].size == 4 && g.mem[0].write == 0 && g.mem[0].disp == 0 && g.mem[1].base == 4 && g.mem[1].disp == 0 && g.mem[1].write == 0, "R12 decode: mov eax,[eax] -> guarded 4-byte read (base=eax, disp=0) + guarded RET pop at [esp]");
    OK(count_op(&g, IR_LEA) >= 1 && count_op(&g, IR_LOAD32) == 1 && g.exit_ret == 1 && g.exit_fall == 0, "R12 decode: memory operand lowered to IR_LEA + IR_LOAD32; block ends at RET");
    memset(&code, 0, sizeof(code)); memset(&f, 0, sizeof(f));
    int w = a64_jit_compile_x86_mem(memc, sizeof(memc), 0x404000, &gm, &code, &f, &ch);
    OK(w > 0 && code.trace_mode == 1 && f.mem_n == 2, "R12 compile: memory-operand block compiles in trace mode via a64_jit_compile_x86_mem");
    check_code(&code, "A64 compile trace: mov eax,[eax]; ret (LEA+LOAD32+RET pop)");
    /* 3) extended decoder: store / RMW / SIB form */
    const uint8_t rmw[] = { 0x31, 0xC0, 0x01, 0x84, 0x8B, 0x00, 0x00, 0x00, 0x00, 0xC3 }; /* xor eax,eax; add [ebx+ecx*4+0],eax; ret */
    IrFunc r; int rn = ir_build_x86_ex(&r, rmw, sizeof(rmw), 0x405000, 16, 1);
    OK(rn > 0 && r.mem_n == 2 && r.mem[0].base == 3 && r.mem[0].index == 1 && r.mem[0].scale == 2 && r.mem[0].size == 4 && r.mem[0].write == 1, "R12 decode: add [ebx+ecx*4],eax -> SIB memory RMW access (base=ebx index=ecx scale=4 write=1)");
    OK(count_op(&r, IR_LOAD32) == 1 && count_op(&r, IR_STORE32) == 1, "R12 decode: memory RMW lowered to LOAD32 + ADD + STORE32");
    /* 4) extended decoder: CALL rel32 is a block terminator (push ret addr to [esp-4], exit to target) */
    const uint8_t call_m[] = { 0xB8, 0x05, 0x00, 0x00, 0x00, 0xE8, 0x06, 0x00, 0x00, 0x00, 0xC3, 0x90, 0x90, 0x90, 0x90, 0x90, 0x83, 0xC0, 0x07, 0xC3 };
    IrFunc c; int cn = ir_build_x86_ex(&c, call_m, sizeof(call_m), 0x401000, 64, 1);
    OK(cn > 0 && c.exit_call == 1 && c.call_ret == 0x40100Au && c.call_target == 0x401010u, "R12 decode: CALL rel32 -> terminator with ret=0x40100a target=0x401010");
    OK(count_op(&c, IR_CALL) == 1 && c.mem_n == 1 && c.mem[0].base == 4 && c.mem[0].disp == -4 && c.mem[0].write == 1, "R12 decode: CALL records guarded 4-byte write at [esp-4] + IR_CALL");
    memset(&code, 0, sizeof(code)); memset(&f, 0, sizeof(f));
    w = a64_jit_compile_x86_mem(call_m, sizeof(call_m), 0x401000, &gm, &code, &f, &ch);
    OK(w > 0 && code.trace_mode == 1 && f.exit_call == 1 && f.call_target == 0x401010u, "R12 compile: CALL-terminated block compiles (trace exit_kind=call)");
    check_code(&code, "A64 compile trace: CALL rel32 block (IR_CALL push + exit)");
    /* 5) short accumulator immediates + shifts + rotate + IMUL forms */
    const uint8_t alu[] = { 0x05, 0x10, 0x00, 0x00, 0x00, 0x2D, 0x04, 0x00, 0x00, 0x00, 0x35, 0x55, 0x00, 0x00, 0x00, 0x3D, 0x10, 0x00, 0x00, 0x00, 0xA9, 0x01, 0x00, 0x00, 0x00, 0xB9, 0x03, 0x00, 0x00, 0x00, 0xC1, 0xE0, 0x02, 0xC1, 0xC8, 0x05, 0xD1, 0xE8, 0xD3, 0xE0, 0x6B, 0xC0, 0x07, 0x0F, 0xAF, 0xC1, 0xF7, 0xE1, 0xF7, 0xD8, 0xC3 };
    IrFunc a; int an = ir_build_x86_ex(&a, alu, sizeof(alu), 0x406000, 64, 1);
    OK(an > 0 && count_op(&a, IR_ADD) >= 1 && count_op(&a, IR_SUB) >= 1 && count_op(&a, IR_XOR) >= 1 && count_op(&a, IR_CMP) >= 1 && count_op(&a, IR_TEST) >= 1, "R12 decode: short accumulator immediates 05/2D/35/3D/A9 -> ADD/SUB/XOR/CMP/TEST");
    OK(count_op(&a, IR_SHL) >= 1 && count_op(&a, IR_SHR) >= 1 && count_op(&a, IR_ROR) >= 1 && count_op(&a, IR_MUL) >= 3 && count_op(&a, IR_UMULH) == 1 && count_op(&a, IR_SMULH) == 0, "R12 decode: SHL/SHR/ROR (C1/D1/D3) + IMUL 6B/0F AF + MUL edx:eax (UMULH)");
    OK(a.mem_n == 1 && a.mem[0].base == 4 && a.exit_ret == 1 && a.has_branch == 0, "R12 decode: straight-line ALU block stays in SSA mode (only the RET-pop access, no branch)");
    /* 6) INT multiply signed high half: F7 /5 -> SMULH; F7 /6,/7 (DIV/IDIV) stay interpreter fallbacks */
    const uint8_t imul1[] = { 0xF7, 0xE9, 0xC3 }; /* imul ecx */
    IrFunc im; int imn = ir_build_x86_ex(&im, imul1, sizeof(imul1), 0x407000, 16, 1);
    OK(imn > 0 && count_op(&im, IR_SMULH) == 1 && count_op(&im, IR_MUL) == 1, "R12 decode: F7 /5 IMUL -> IR_SMULH + IR_MUL (edx:eax)");
    const uint8_t divc[] = { 0xF7, 0xF1, 0x01, 0xD0, 0xC3 };
    IrFunc dv; OK(ir_build_x86_ex(&dv, divc, sizeof(divc), 0x408000, 16, 1) == -4, "R12: F7 /6 DIV stays a decoder reject (-4) -> interpreter fallback (x86_selftest frozen)");
    /* 7) long Jcc rel32 (0F 8x), multi-byte NOP (0F 1F), endbr32 (F3 0F 1E FA), LEA, C7, NOT/NEG, MOVZX/MOVSX */
    const uint8_t misc[] = { 0xF3, 0x0F, 0x1E, 0xFA, 0x0F, 0x1F, 0x40, 0x00, 0x8D, 0x04, 0x1D, 0x00, 0x00, 0x00, 0x00, 0xC7, 0x43, 0x04, 0x78, 0x56, 0x34, 0x12, 0x0F, 0xB6, 0xD0, 0x0F, 0xBF, 0xDB, 0x0F, 0xB7, 0xC9, 0x0F, 0x84, 0x00, 0x00, 0x00, 0x00, 0xC3 };
    IrFunc mx; int mn = ir_build_x86_ex(&mx, misc, sizeof(misc), 0x409000, 64, 1);
    OK(mn > 0 && count_op(&mx, IR_LEA) >= 1 && count_op(&mx, IR_ZX8) == 1 && count_op(&mx, IR_SXT16) == 1 && count_op(&mx, IR_ZX16) == 1 && count_op(&mx, IR_JCC) == 1 && mx.has_branch == 1, "R12 decode: endbr32/NOP/LEA/C7/MOVZX+MOVSX + long Jcc 0F84 (branch -> slot mode)");
    /* 8) partial-register ZX/SXT constant folding + NOT/NEG */
    const uint8_t foldx[] = { 0xB8, 0x80, 0x00, 0x00, 0x00, 0x0F, 0xB6, 0xD0, 0xF7, 0xD2, 0x83, 0xC2, 0x01, 0xC3 }; /* mov eax,0x80; movzx edx,al; not edx; add edx,1; ret -> edx=0xFFFFFF80 */
    IrFunc fx; int fn2 = ir_build_x86_ex(&fx, foldx, sizeof(foldx), 0x40A000, 16, 1);
    int cf = fn2 > 0 ? ir_const_fold(&fx) : 0; int have80 = 0; for (int i = 0; i < fx.n; i++) if (!fx.ins[i].dead && fx.ins[i].op == IR_CONST && (fx.ins[i].imm & 0xFFFFFFFFll) == 0xFFFFFF80ll && fx.ins[i].dst == fx.final_reg[2]) have80 = 1;
    OK(fn2 > 0 && cf >= 3 && have80, "R12 const fold: movzx al (0x80) -> 0x80; NOT -> 0xFFFFFF7F; +1 -> 0xFFFFFF80 folded into edx");
    /* 9) a64_jit_run_x86_mem page guard: NULL guest memory fails closed with -30 before executing any access */
    uint32_t gpr[8]; A64JitResult jr; memset(gpr, 0, sizeof(gpr)); memset(&jr, 0, sizeof(jr));
    int grc = a64_jit_run_x86_mem(memc, sizeof(memc), 0x404000, gpr, &gm, 0, &jr); /* gm points at fake zeros: page 0 not committed -> guard rejects */
    OK(grc == -30 && strstr(jr.detail, "guest-mem-guard") != NULL && gpr[0] == 0, "R12 guard: uncommitted guest page -> rc=-30 guest-mem-guard before execution");
    /* 10) legacy a64_jit_run_x86 (no guest memory) still rejects CALL/memory exactly like R10 */
    memset(gpr, 0, sizeof(gpr)); grc = a64_jit_run_x86(callc, sizeof(callc), 0x403000, gpr, 0, &jr);
    OK(grc == -2, "R12: a64_jit_run_x86 (legacy, no guest mem) keeps rejecting CALL with -2");
}
int main(void) {
    golden_tests(); compiler_tests(); r12_tests();
    printf("SUMMARY harness_a64_jit PASS=%d FAIL=%d\n", pass, fail);
    return fail ? 1 : 0;
}
