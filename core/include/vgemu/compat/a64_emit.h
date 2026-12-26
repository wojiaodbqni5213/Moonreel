/* a64_emit.h — AArch64 instruction encoder (fixed-width 32-bit) for the x86→ARM64 JIT skeleton (C2). C99. */
#ifndef VG_A64_EMIT_H
#define VG_A64_EMIT_H
#include <stdint.h>
#include "vgemu/compat/jit_ir.h"
#ifdef __cplusplus
extern "C" {
#endif
enum { A64_EQ=0, A64_NE=1, A64_HS=2, A64_LO=3, A64_MI=4, A64_PL=5, A64_VS=6, A64_VC=7, A64_HI=8, A64_LS=9, A64_GE=10, A64_LT=11, A64_GT=12, A64_LE=13, A64_AL=14 };
#define A64_XZR 31
#define A64_SP 31

uint32_t e_add_reg(int rd, int rn, int rm);      /* ADD Wd,Wn,Wm */
uint32_t e_sub_reg(int rd, int rn, int rm);      /* SUB Wd,Wn,Wm */
uint32_t e_adds_reg(int rd, int rn, int rm);
uint32_t e_subs_reg(int rd, int rn, int rm);
uint32_t e_and_reg(int rd, int rn, int rm);
uint32_t e_ands_reg(int rd, int rn, int rm);
uint32_t e_orr_reg(int rd, int rn, int rm);
uint32_t e_eor_reg(int rd, int rn, int rm);
uint32_t e_add_imm(int rd, int rn, uint32_t imm12);
uint32_t e_sub_imm(int rd, int rn, uint32_t imm12);
uint32_t e_add_imm64(int rd, int rn, uint32_t imm12);
uint32_t e_sub_imm64(int rd, int rn, uint32_t imm12);
uint32_t e_movz(int rd, uint32_t imm16, int shift);   /* shift 0/16 */
uint32_t e_movk(int rd, uint32_t imm16, int shift);
uint32_t e_movn(int rd, uint32_t imm16, int shift);
uint32_t e_mov_reg(int rd, int rm);                   /* ORR Wd,WZR,Wm */
uint32_t e_mov_imm32(int rd, uint32_t imm);           /* expands to up to 4 insns via callback? returns first; use helper below */
int e_load_imm32(uint32_t *out, int rd, uint32_t imm);/* writes 1..4 words; returns count */
uint32_t e_cmp_reg(int rn, int rm);                   /* SUBS WZR,Wn,Wm */
uint32_t e_cmp_imm(int rn, uint32_t imm12);           /* SUBS WZR,Wn,#imm12 */
uint32_t e_adds_imm(int rd, int rn, uint32_t imm12); /* ADDS Wd,Wn,#imm12 (R10: JCC flag replay) */
uint32_t e_subs_imm(int rd, int rn, uint32_t imm12); /* SUBS Wd,Wn,#imm12 (R10: JCC flag replay) */
uint32_t e_udiv(int rd, int rn, int rm);
uint32_t e_sdiv(int rd, int rn, int rm);
uint32_t e_lslv(int rd, int rn, int rm);
uint32_t e_lsrv(int rd, int rn, int rm);
uint32_t e_asrv(int rd, int rn, int rm);
uint32_t e_rorv(int rd, int rn, int rm);              /* R12: RORV Wd,Wn,Wm (rotate right by register low 5 bits) */
uint32_t e_umulh(int rd, int rn, int rm);             /* R12: UMULH Wd,Wn,Wm (high 32 of unsigned 32x32) */
uint32_t e_smulh(int rd, int rn, int rm);             /* R12: SMULH Wd,Wn,Wm (high 32 of signed 32x32) */
uint32_t e_ubfm(int rd, int rn, int immr, int imms);  /* R12: UBFM Wd,Wn,#immr,#imms (zero-extend low bits) */
uint32_t e_sbfm(int rd, int rn, int immr, int imms);  /* R12: SBFM Wd,Wn,#immr,#imms (sign-extend low bits) */
uint32_t e_mul(int rd, int rn, int rm);               /* MADD Wd,Wn,Wm,WZR */
uint32_t e_madd(int rd, int rn, int rm, int ra);
uint32_t e_ldr_w(int rt, int rn, uint32_t off);       /* unsigned offset, multiple of 4 */
uint32_t e_str_w(int rt, int rn, uint32_t off);
uint32_t e_ldr_x(int rt, int rn, uint32_t off);       /* multiple of 8 */
uint32_t e_str_x(int rt, int rn, uint32_t off);
uint32_t e_ldrb_w(int rt, int rn, uint32_t off);
uint32_t e_strb_w(int rt, int rn, uint32_t off);
uint32_t e_ldrh_w(int rt, int rn, uint32_t off);
uint32_t e_strh_w(int rt, int rn, uint32_t off);
/* R12: register-offset guest-memory accesses: [Xn, Wm, UXTW] (option 2) */
uint32_t e_ldr_w_reg(int rt, int rn, int rm, int option);
uint32_t e_str_w_reg(int rt, int rn, int rm, int option);
uint32_t e_ldrb_reg(int rt, int rn, int rm, int option);
uint32_t e_strb_reg(int rt, int rn, int rm, int option);
uint32_t e_ldrh_reg(int rt, int rn, int rm, int option);
uint32_t e_strh_reg(int rt, int rn, int rm, int option);
uint32_t e_b(int64_t imm_insns);
uint32_t e_bl(int64_t imm_insns);
uint32_t e_bcond(int cond, int64_t imm_insns);
uint32_t e_csel(int rd, int rn, int rm, int cond);
uint32_t e_cset(int rd, int cond);
uint32_t e_ret(void);
uint32_t e_nop(void);
uint32_t e_br(int rm);
uint32_t e_blr(int rm);
uint32_t e_stp_x29_x30_pre(void);                     /* STP X29,X30,[SP,#-16]! */
uint32_t e_ldp_x29_x30_post(void);                    /* LDP X29,X30,[SP],#16 */
uint32_t e_mov_x29_sp(void);                          /* ADD X29,SP,#0 */
uint32_t e_mov_sp_x29(void);                          /* ADD SP,X29,#0 */
int a64_ir_cond(int ircc);                            /* IRCC_* -> A64_* */

typedef struct A64Code {
    uint32_t words[4096];
    int n, overflow;
    int label_pos[IR_MAX_LABEL];   /* word index of each IR label */
    int nlabels;
    int frame_bytes, vreg_slots;
    int patch_fail, unsupported_ir;
    int trace_mode;                /* R12: 1 = trace block: x86 RET is executed in code and w0 returns the next guest eip */
} A64Code;

/* Compile an (optimised) IrFunc into A64 code. Calling convention (R12):
 *   x0 = uint32_t gpr[8] guest register file; x1 = uint8_t *guest_mem (host base of the flat guest address
 *   space; the A64 code computes guest_base + zero-extended guest VA for memory operands); returns eax in w0.
 * Classic mode (trace_mode=0): block ends at RET; w0 = eax, the caller pops the return address.
 * Trace mode (trace_mode=1): the block pops the guest return address itself (IR_RET loads [esp], esp+=4),
 * CALL blocks push and fall-through blocks continue at guest_pc_end; w0 = next guest eip.
 * Backend uses stack slots for all vregs (no register allocator yet). */
int a64_compile_ir(const IrFunc *f, A64Code *code);
int a64_compile_ir_ex(const IrFunc *f, A64Code *code, int trace_mode);
/* structural classifier of emitted words (for tests): returns non-zero if word looks like one of our emitted families */
int a64_word_known(uint32_t w);
const char *a64_word_family(uint32_t w);
#ifdef __cplusplus
}
#endif
#endif
