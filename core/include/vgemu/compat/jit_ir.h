/* jit_ir.h — tiny SSA-style IR for x86-32 → ARM64 JIT (C2 prototype + R12 subset extension). Original C99 code. */
#ifndef VG_JIT_IR_H
#define VG_JIT_IR_H
#include <stdint.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
/* IR opcodes. Values are virtual registers (vregs), 64-bit to cover full 32-bit arithmetic.
 * R12 appends: 8/16-bit loads/stores (zero-extending), LEA address arithmetic, zero/sign extend,
 * unsigned/signed high multiply, and a guest CALL block terminator. */
typedef enum {
    IR_NOP = 0, IR_CONST, IR_MOV, IR_ADD, IR_SUB, IR_AND, IR_OR, IR_XOR,
    IR_SHL, IR_SHR, IR_SAR, IR_MUL, IR_LOAD32, IR_STORE32,
    IR_CMP, IR_TEST, IR_INC, IR_DEC,
    IR_LABEL, IR_JMP, IR_JCC, IR_JMP_REG, IR_RET, IR_PHI,
    IR_LOAD8, IR_LOAD16, IR_STORE8, IR_STORE16, IR_LEA,
    IR_ZX8, IR_ZX16, IR_SXT8, IR_SXT16, IR_UMULH, IR_SMULH, IR_CALL, IR_ROL, IR_ROR,
    IR_OP_COUNT
} IrOp;
/* x86 condition codes mapped to IR conditions: 0=E,1=NE,2=B,3=AE,4=BE,5=A,6=L,7=GE,8=LE,9=G,10=S,11=NS */
enum { IRCC_E = 0, IRCC_NE, IRCC_B, IRCC_AE, IRCC_BE, IRCC_A, IRCC_L, IRCC_GE, IRCC_LE, IRCC_G, IRCC_S, IRCC_NS };
#define IR_MAX_MEM 96
typedef struct IrInsn {
    IrOp op;
    int dst, src1, src2;      /* vreg ids, -1 = none */
    int64_t imm;              /* CONST / CMP imm / shift count / LEA disp / CALL return address */
    uint32_t target;          /* LABEL id / JMP/JCC target label id / CALL target guest VA */
    int cc;                   /* IRCC_* for JCC */
    uint32_t x86_pc;          /* guest PC */
    int dead;                 /* set by DCE */
    int hot;                  /* inside detected loop */
    int scale;                /* R12: LEA index scale (0,1,2,3 shifts) */
} IrInsn;
/* R12: one guest-memory access performed by a jitted block (for the pre-execution page guard).
 * base/index are IA-32 register indices (0=eax..7=edi) or -1; the guard evaluates the address from the
 * register values at block entry (the decoder guarantees base/index are not written before the access). */
typedef struct IrMemAccess {
    int8_t base, index; uint8_t scale, size, write; int32_t disp; uint32_t pc;
} IrMemAccess;
#define IR_MAX_INSN 1024
#define IR_MAX_VREG 768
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
    /* R12 subset extension bookkeeping */
    IrMemAccess mem[IR_MAX_MEM]; int mem_n; uint32_t written_mask;
    int exit_call; uint32_t call_target, call_ret; /* block ends by pushing call_ret and exiting to call_target */
    int exit_fall; int exit_ret; /* R12 trace mode: window ended without RET/CALL -> fall through to guest_pc_end; block ended at RET */
    int has_branch; /* R12: block contains a JCC/JMP (pass 1 result: block is lowered in register-slot mode) */
} IrFunc;
typedef struct IrStats { int insns, consts, folds, copies, algsimp, dce_removed, loops, vregs; } IrStats;

/* Decode a linear x86-32 subset into IR; labels target x86 offsets relative to code[0] (absolute = base_va).
 * Classic entry: register-operand subset only (CALL and memory operands are rejected → interpreter fallback). */
int ir_build_x86(IrFunc *f, const uint8_t *code, size_t len, uint32_t base_va, int max_x86);
/* R12: extended decoder. With mem_ok != 0 the decoder also accepts ModRM/SIB memory operands (pre-scan of the
 * block signed/unsigned), the short-form accumulator immediates, shifts, multiply (MUL/IMUL forms) and CALL rel32
 * (as a block terminator: push return address to guest [esp-4], esp-=4, exit target). Return codes:
 *   0..n ok | -1 truncated/overflow | -2 CALL/stack rejected | -3 memory form rejected (mem_ok==0)
 *   -4 unsupported opcode | -5 memory base/index register modified before the access (unsafe for page guard) */
int ir_build_x86_ex(IrFunc *f, const uint8_t *code, size_t len, uint32_t base_va, int max_x86, int mem_ok);
/* R12 diagnostics: last decoder reject (reason, guest pc and opcode of the offending instruction). */
void ir_last_reject(uint32_t *pc, uint8_t *op, int *reason);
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
