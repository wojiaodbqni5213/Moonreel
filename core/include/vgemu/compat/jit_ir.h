/* jit_ir.h — tiny SSA-style IR for x86-32 → ARM64 JIT skeleton (C2). Original C99 prototype. */
#ifndef VG_JIT_IR_H
#define VG_JIT_IR_H
#include <stdint.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
/* IR opcodes. Values are virtual registers (vregs), 64-bit to cover full 32-bit arithmetic. */
typedef enum {
    IR_NOP = 0, IR_CONST, IR_MOV, IR_ADD, IR_SUB, IR_AND, IR_OR, IR_XOR,
    IR_SHL, IR_SHR, IR_SAR, IR_MUL, IR_LOAD32, IR_STORE32,
    IR_CMP, IR_TEST, IR_INC, IR_DEC,
    IR_LABEL, IR_JMP, IR_JCC, IR_JMP_REG, IR_RET, IR_PHI
} IrOp;
/* x86 condition codes mapped to IR conditions: 0=E,1=NE,2=B,3=AE,4=BE,5=A,6=L,7=GE,8=LE,9=G,10=S,11=NS */
enum { IRCC_E = 0, IRCC_NE, IRCC_B, IRCC_AE, IRCC_BE, IRCC_A, IRCC_L, IRCC_GE, IRCC_LE, IRCC_G, IRCC_S, IRCC_NS };
typedef struct IrInsn {
    IrOp op;
    int dst, src1, src2;      /* vreg ids, -1 = none */
    int64_t imm;              /* CONST / CMP imm / shift count */
    uint32_t target;          /* LABEL id / JMP/JCC target label id */
    int cc;                   /* IRCC_* for JCC */
    uint32_t x86_pc;          /* guest PC */
    int dead;                 /* set by DCE */
    int hot;                  /* inside detected loop */
} IrInsn;
#define IR_MAX_INSN 512
#define IR_MAX_VREG 512
#define IR_MAX_LABEL 64
typedef struct IrFunc {
    IrInsn ins[IR_MAX_INSN];
    int n, cap_vreg;
    int nlabels;
    /* def / use bookkeeping vreg -> site */
    int def_ins[IR_MAX_VREG], def_ver[IR_MAX_VREG];
    int uses[IR_MAX_VREG];
    int guest_pc_start, guest_pc_end;
    int loop_headers[16], nloops;
    int label_pc[IR_MAX_LABEL];
    int loop_start[16], loop_end[16]; /* IR index ranges of hot loops */
    int n_x86_insns;
    int final_reg[8]; /* vreg holding each guest reg at function end */
} IrFunc;
typedef struct IrStats { int insns, consts, folds, copies, algsimp, dce_removed, loops, vregs; } IrStats;

/* Decode a linear x86-32 subset into IR; labels target x86 offsets relative to code[0] (absolute = base_va). */
int ir_build_x86(IrFunc *f, const uint8_t *code, size_t len, uint32_t base_va, int max_x86);
/* Optimisation passes. Returns number of changes applied. */
int ir_const_fold(IrFunc *f);
int ir_copy_propagate(IrFunc *f);
int ir_alg_simplify(IrFunc *f);
int ir_dce(IrFunc *f);
int ir_detect_loops(IrFunc *f);
void ir_stats(const IrFunc *f, IrStats *st);
int ir_vreg_new(IrFunc *f);
int ir_emit(IrFunc *f, IrOp op, int dst, int s1, int s2, int64_t imm, uint32_t target, int cc, uint32_t pc);
const char *ir_op_name(IrOp op);
void ir_dump(const IrFunc *f);
#ifdef __cplusplus
}
#endif
#endif
