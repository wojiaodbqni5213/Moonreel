/* jit_opt.c — IR optimisation passes: const fold, copy propagation, algebraic simplification, DCE, hot-loop detection. C99. */
#include "vgemu/compat/jit_ir.h"
#include <string.h>

static int is_pure(IrOp op) {
    switch (op) {
    case IR_NOP: case IR_CONST: case IR_MOV: case IR_ADD: case IR_SUB: case IR_AND: case IR_OR: case IR_XOR:
    case IR_SHL: case IR_SHR: case IR_SAR: case IR_MUL: case IR_PHI:
    case IR_LEA: case IR_ZX8: case IR_ZX16: case IR_SXT8: case IR_SXT16: case IR_UMULH: case IR_SMULH: case IR_ROL: case IR_ROR: return 1;
    default: return 0;
    }
}
static int is_branch(IrOp op) { return op == IR_JMP || op == IR_JCC || op == IR_RET || op == IR_JMP_REG; }
static uint32_t mask32(uint64_t v) { return (uint32_t)v; }
static int64_t sext32(uint32_t v) { return (int64_t)(int32_t)v; }

int ir_const_fold(IrFunc *f) {
    int total = 0;
    for (int pass = 0; pass < 6; pass++) {
        int changed = 0;
        int known[IR_MAX_VREG]; int64_t val[IR_MAX_VREG]; memset(known, 0, sizeof(known));
        for (int i = 0; i < f->n; i++) {
            IrInsn *x = &f->ins[i]; if (x->dead) continue;
            if (x->op == IR_LABEL) continue;
            if (x->hot) { if (x->dst >= 0) known[x->dst] = 0; continue; } /* loop-carried values: no cross-iteration folding */
            int a_known = 0, b_known = 0; int64_t a = 0, b = 0;
            if (x->src1 >= 0) { if (known[x->src1]) { a_known = 1; a = val[x->src1]; } }
            if (x->src2 >= 0) { if (known[x->src2]) { b_known = 1; b = val[x->src2]; } }
            else if (x->imm != 0 && x->op != IR_CONST) { b_known = 1; b = x->imm; }
            int folded = 0; int64_t r = 0;
            switch (x->op) {
            case IR_CONST: known[x->dst] = 1; val[x->dst] = x->imm; continue;
            case IR_MOV: if (x->src1 >= 0 && known[x->src1]) { r = val[x->src1]; folded = 1; } break;
            case IR_INC: if (x->src1 >= 0 && known[x->src1]) { r = sext32(mask32((uint64_t)val[x->src1] + 1)); folded = 1; } break;
            case IR_DEC: if (x->src1 >= 0 && known[x->src1]) { r = sext32(mask32((uint64_t)val[x->src1] - 1)); folded = 1; } break;
            case IR_ADD: case IR_SUB: case IR_AND: case IR_OR: case IR_XOR: case IR_MUL:
                if (a_known && b_known) { uint32_t ua = mask32((uint64_t)a), ub = mask32((uint64_t)b), ur = 0;
                    switch (x->op) { case IR_ADD: ur = ua + ub; break; case IR_SUB: ur = ua - ub; break; case IR_AND: ur = ua & ub; break; case IR_OR: ur = ua | ub; break; case IR_XOR: ur = ua ^ ub; break; case IR_MUL: ur = ua * ub; break; default: break; }
                    r = sext32(ur); folded = 1; }
                break;
            case IR_SHL: case IR_SHR: case IR_SAR:
                if (a_known && b_known) { uint32_t ua = mask32((uint64_t)a); uint32_t sh = (uint32_t)b & 31u; uint32_t ur = 0;
                    if (x->op == IR_SHL) ur = ua << sh; else if (x->op == IR_SHR) ur = ua >> sh; else ur = (uint32_t)((int32_t)ua >> sh);
                    r = sext32(ur); folded = 1; }
                break;
            /* R12 subset extension folds */
            case IR_LEA: {
                int bk = x->src1 < 0 || known[x->src1], ik = x->src2 < 0 || known[x->src2];
                if (bk && ik) { uint32_t ub = x->src1 >= 0 ? (uint32_t)val[x->src1] : 0u; uint32_t ui = x->src2 >= 0 ? ((uint32_t)val[x->src2] << (x->scale & 3)) : 0u;
                    r = sext32(ub + ui + (uint32_t)x->imm); folded = 1; }
                break; }
            case IR_ZX8: case IR_ZX16: if (a_known) { r = (int64_t)(mask32((uint64_t)a) & (x->op == IR_ZX8 ? 0xFFu : 0xFFFFu)); folded = 1; } break;
            case IR_SXT8: case IR_SXT16: if (a_known) { uint32_t ua = mask32((uint64_t)a);
                    r = sext32(x->op == IR_SXT8 ? (uint32_t)(int32_t)(int8_t)ua : (uint32_t)(int32_t)(int16_t)ua); folded = 1; } break;
            case IR_UMULH: if (a_known && b_known) { uint64_t p = (uint64_t)mask32((uint64_t)a) * (uint64_t)mask32((uint64_t)b); r = sext32((uint32_t)(p >> 32)); folded = 1; } break;
            case IR_ROL: case IR_ROR: if (a_known && b_known) { uint32_t ua = mask32((uint64_t)a), sh = (uint32_t)b & 31u;
                    if (x->op == IR_ROL) r = sext32(sh ? ((ua << sh) | (ua >> (32u - sh))) : ua);
                    else r = sext32(sh ? ((ua >> sh) | (ua << (32u - sh))) : ua);
                    folded = 1; } break;
            case IR_SMULH: if (a_known && b_known) { int64_t p = (int64_t)(int32_t)mask32((uint64_t)a) * (int64_t)(int32_t)mask32((uint64_t)b); r = sext32((uint32_t)((uint64_t)p >> 32)); folded = 1; } break;
            default: break;
            }
            if (folded && x->dst >= 0) {
                x->op = IR_CONST; x->src1 = x->src2 = -1; x->imm = r; x->cc = 0; changed++; total++;
                known[x->dst] = 1; val[x->dst] = r;
            }
        }
        if (!changed) break;
    }
    return total;
}

int ir_copy_propagate(IrFunc *f) {
    int alias[IR_MAX_VREG]; for (int i = 0; i < IR_MAX_VREG; i++) alias[i] = i;
    int total = 0;
    for (int i = 0; i < f->n; i++) {
        IrInsn *x = &f->ins[i]; if (x->dead || x->hot) continue; /* R12: loop-lowered slots are mutable: never alias them */
        if (x->op == IR_MOV && x->src1 >= 0 && x->dst >= 0) { alias[x->dst] = alias[x->src1]; }
    }
    for (int i = 0; i < f->n; i++) {
        IrInsn *x = &f->ins[i]; if (x->dead || x->op == IR_LABEL || x->hot) continue;
        if (x->src1 >= 0 && alias[x->src1] != x->src1) { x->src1 = alias[x->src1]; total++; }
        if (x->src2 >= 0 && alias[x->src2] != x->src2) { x->src2 = alias[x->src2]; total++; }
    }
    return total;
}

int ir_alg_simplify(IrFunc *f) {
    int total = 0;
    for (int i = 0; i < f->n; i++) {
        IrInsn *x = &f->ins[i]; if (x->dead) continue;
        int same = (x->src1 >= 0 && x->src1 == x->src2);
        switch (x->op) {
        case IR_SUB: case IR_XOR: if (same) { x->op = IR_CONST; x->src1 = x->src2 = -1; x->imm = 0; total++; } break;
        case IR_ADD: if (x->src2 < 0 && x->imm == 0) { x->op = IR_MOV; total++; } break;
        case IR_OR: case IR_MOV: if (x->src2 < 0 && x->imm == 0 && x->op == IR_OR) { x->op = IR_MOV; total++; } break;
        case IR_MUL: {
            int64_t m = x->imm;
            if (x->src2 >= 0) break;
            if (m == 1) { x->op = IR_MOV; total++; }
            else if (m > 0 && (m & (m - 1)) == 0) { int sh = 0; while ((1ll << sh) < m) sh++; x->op = IR_SHL; x->imm = sh; total++; }
            break; }
        case IR_SHL: case IR_SHR: case IR_SAR: if (x->src2 < 0 && (x->imm & 31) == 0) { x->op = IR_MOV; total++; } break;
        case IR_AND: if (x->src2 < 0 && x->imm == 0) { x->op = IR_CONST; x->src1 = -1; total++; } else if (x->src2 < 0 && (x->imm & 0xffffffffll) == 0xffffffffll) { x->op = IR_MOV; total++; } break;
        default: break;
        }
    }
    return total;
}

int ir_dce(IrFunc *f) {
    int removed = 0, changed = 1;
    int used[IR_MAX_VREG];
    while (changed) {
        changed = 0; memset(used, 0, sizeof(used));
        for (int k = 0; k < 8; k++) if (f->final_reg[k] >= 0) used[f->final_reg[k]] = 1; /* architectural roots: guest regs */
        for (int i = 0; i < f->n; i++) { IrInsn *x = &f->ins[i]; if (x->dead) continue;
            if (x->op == IR_LABEL || x->op == IR_NOP) continue;
            if (x->src1 >= 0) used[x->src1] = 1; if (x->src2 >= 0) used[x->src2] = 1; }
        for (int i = 0; i < f->n; i++) { IrInsn *x = &f->ins[i];
            if (x->dead || x->op == IR_LABEL) continue;
            if (is_pure(x->op) && x->dst >= 0 && !used[x->dst] && !x->hot) { x->dead = 1; removed++; changed = 1; }
            else if (x->op == IR_NOP) { x->dead = 1; changed = 1; }
        }
    }
    return removed;
}

int ir_detect_loops(IrFunc *f) {
    f->nloops = 0;
    for (int i = 0; i < f->n; i++) { IrInsn *x = &f->ins[i];
        if (x->op != IR_JMP && x->op != IR_JCC) continue;
        int lbl = -1; for (int k = 0; k < f->n; k++) if (f->ins[k].op == IR_LABEL && f->ins[k].target == x->target && !f->ins[k].dead) { lbl = k; break; }
        if (lbl >= 0 && lbl <= i && f->nloops < 16) {
            f->loop_start[f->nloops] = lbl; f->loop_end[f->nloops] = i; f->loop_headers[f->nloops] = (int)x->target; f->nloops++;
            for (int k = lbl; k <= i; k++) f->ins[k].hot = 1;
        }
    }
    return f->nloops;
}
