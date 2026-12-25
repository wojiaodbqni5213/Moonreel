/* jit_ir.c — x86-32 subset → SSA-style IR builder + dumper (C2 skeleton). C99. */
#include "vgemu/compat/jit_ir.h"
#include <stdio.h>
#include <string.h>

int ir_vreg_new(IrFunc *f) { return f->cap_vreg < IR_MAX_VREG ? f->cap_vreg++ : IR_MAX_VREG - 1; }
const char *ir_op_name(IrOp op) {
    static const char *n[] = { "nop","const","mov","add","sub","and","or","xor","shl","shr","sar","mul","load32","store32","cmp","test","inc","dec","label","jmp","jcc","jmp_reg","ret","phi" };
    return (int)op >= 0 && (int)op <= IR_RET ? n[op] : "?";
}
int ir_emit(IrFunc *f, IrOp op, int dst, int s1, int s2, int64_t imm, uint32_t target, int cc, uint32_t pc) {
    if (f->n >= IR_MAX_INSN) return -1;
    IrInsn *in = &f->ins[f->n];
    memset(in, 0, sizeof(*in));
    in->op = op; in->dst = dst; in->src1 = s1; in->src2 = s2; in->imm = imm; in->target = target; in->cc = cc; in->x86_pc = pc;
    return f->n++;
}
static int map_cc8(int op) {
    switch (op & 0xf) {
    case 0x4: return IRCC_E; case 0x5: return IRCC_NE; case 0x2: return IRCC_B; case 0x3: return IRCC_AE;
    case 0x6: return IRCC_BE; case 0x7: return IRCC_A; case 0xC: return IRCC_L; case 0xD: return IRCC_GE;
    case 0xE: return IRCC_LE; case 0xF: return IRCC_G; case 0x8: return IRCC_S; case 0x9: return IRCC_NS;
    default: return IRCC_E; }
}
static uint32_t r32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

/* R10: pre-scan for backward-branch targets (loop headers) within the decodable subset.
 * Mirrors the length rules of the linear decoder below; stops at anything it cannot size exactly. */
static int ir_scan_headers(const uint8_t *code, size_t len, uint32_t base_va, uint32_t *hdrs, int maxh) {
    int nh = 0; size_t p = 0; int nx = 0;
    while (p < len && nx < 64) {
        uint32_t pc = base_va + (uint32_t)p; uint8_t op = code[p++]; nx++;
        if (op == 0x90 || (op >= 0x40 && op <= 0x4F)) continue;
        if (op >= 0xB8 && op <= 0xBF) { if (p + 4 > len) break; p += 4; continue; }
        if (op >= 0x70 && op <= 0x7F) { if (p + 1 > len) break; int8_t rel = (int8_t)code[p++]; uint32_t t = pc + 2u + (uint32_t)(int32_t)rel; if (t < pc && t >= base_va && nh < maxh) hdrs[nh++] = t; continue; }
        if (op == 0xEB) { if (p + 1 > len) break; int8_t rel = (int8_t)code[p++]; uint32_t t = pc + 2u + (uint32_t)(int32_t)rel; if (t < pc && t >= base_va && nh < maxh) hdrs[nh++] = t; continue; }
        if (op == 0xE9) { if (p + 4 > len) break; int32_t rel = (int32_t)r32(code + p); p += 4; uint32_t t = pc + 5u + (uint32_t)rel; if (t < pc && t >= base_va && nh < maxh) hdrs[nh++] = t; continue; }
        if (op == 0xC3) break;
        if (op == 0xE8 || op == 0xFF || op == 0x68 || op == 0x6A || op == 0xC2 || (op >= 0x50 && op <= 0x5F)) break;
        if (p >= len) break; uint8_t modrm = code[p++]; if ((modrm >> 6) != 3) break;
        if (op == 0x01 || op == 0x03 || op == 0x29 || op == 0x2B || op == 0x21 || op == 0x23 || op == 0x09 || op == 0x0B ||
            op == 0x31 || op == 0x33 || op == 0x39 || op == 0x3B || op == 0x85 || op == 0x89 || op == 0x8B) continue;
        if (op == 0x81) { if (p + 4 > len) break; p += 4; continue; }
        if (op == 0x83) { if (p + 1 > len) break; p += 1; continue; }
        break;
    }
    return nh;
}

/* R10: loop-aware linear decoder. Registers that take part in a loop are lowered in place to one slot per
 * guest register A[i] with IR_PHI entry copies (PHI nodes are emitted BEFORE the loop's IR_LABEL), so
 * loop-carried values survive the back-edge and the stack-slot backend executes loops correctly. */
int ir_build_x86(IrFunc *f, const uint8_t *code, size_t len, uint32_t base_va, int max_x86) {
    memset(f, 0, sizeof(*f)); f->guest_pc_start = (int)base_va; f->nlabels = 0;
    int cur[8]; for (int i = 0; i < 8; i++) cur[i] = ir_vreg_new(f);
    int A[8]; for (int i = 0; i < 8; i++) A[i] = -1;
    uint32_t hdrs[8]; int nh = code ? ir_scan_headers(code, len, base_va, hdrs, 8) : 0;
    int active = -1;
    int last_cmp = -1; size_t p = 0; int nx = 0;
    while (p < len && nx < max_x86 && f->n < IR_MAX_INSN - 16) {
        uint32_t pc = base_va + (uint32_t)p; uint8_t op = code[p++]; nx++;
        int dst, s1, s2;
        /* entering a loop header: PHI A[i] <- cur[i] for all 8 registers (placed before IR_LABEL by the
         * x86_pc sentinel 0xFFFFFFF0, which no real instruction/label uses) */
        for (int h = 0; h < nh && active < 0; h++) if (hdrs[h] == pc) {
            for (int i = 0; i < 8; i++) { A[i] = ir_vreg_new(f); ir_emit(f, IR_PHI, A[i], cur[i], -1, 0, 0, 0, 0xFFFFFFF0u); cur[i] = A[i]; }
            active = h;
        }
        int inl = active >= 0;
        if (op == 0x90) continue;
        if (op >= 0xB8 && op <= 0xBF) { int r = op - 0xB8; if (p + 4 > len) return -1; uint32_t imm = r32(code + p); p += 4; dst = inl ? A[r] : ir_vreg_new(f); ir_emit(f, IR_CONST, dst, -1, -1, (int64_t)(int64_t)(int32_t)imm, 0, 0, pc); cur[r] = dst; continue; }
        if (op >= 0x40 && op <= 0x47) { int r = op - 0x40; dst = inl ? A[r] : ir_vreg_new(f); ir_emit(f, IR_INC, dst, cur[r], -1, 0, 0, 0, pc); cur[r] = dst; last_cmp = f->n - 1; continue; }
        if (op >= 0x48 && op <= 0x4F) { int r = op - 0x48; dst = inl ? A[r] : ir_vreg_new(f); ir_emit(f, IR_DEC, dst, cur[r], -1, 0, 0, 0, pc); cur[r] = dst; last_cmp = f->n - 1; continue; }
        if (op >= 0x70 && op <= 0x7F) { if (p + 1 > len) return -1; int8_t rel = (int8_t)code[p++]; uint32_t tgt = pc + 2u + (uint32_t)(int32_t)rel; if (ir_emit(f, IR_JCC, -1, -1, -1, 0, tgt, map_cc8(op), pc) < 0) return -1; if (active >= 0 && hdrs[active] == tgt) active = -1; continue; }
        if (op == 0xEB) { if (p + 1 > len) return -1; int8_t rel = (int8_t)code[p++]; uint32_t tgt = pc + 2u + (uint32_t)(int32_t)rel; ir_emit(f, IR_JMP, -1, -1, -1, 0, tgt, 0, pc); if (active >= 0 && hdrs[active] == tgt) active = -1; continue; }
        if (op == 0xE9) { if (p + 4 > len) return -1; int32_t rel = (int32_t)r32(code + p); p += 4; uint32_t tgt = pc + 5u + (uint32_t)rel; ir_emit(f, IR_JMP, -1, -1, -1, 0, tgt, 0, pc); if (active >= 0 && hdrs[active] == tgt) active = -1; continue; }
        if (op == 0xC3) { ir_emit(f, IR_RET, -1, -1, -1, 0, 0, 0, pc); break; }
        if (op == 0xE8 || op == 0xFF || op == 0x68 || op == 0x6A || op == 0x50 || op == 0x58 || op == 0xC2) { return -2; } /* CALL/stack: bail out (interpreter fallback) */
        /* ModRM register-register ALU ops: 01/03 add, 29/2B sub, 21/23 and, 09/0B or, 31/33 xor, 39/3B cmp, 85 test */
        if (p >= len) return -1; uint8_t modrm = code[p++];
        if ((modrm >> 6) != 3) return -3; /* memory operand form not handled by this demo decoder */
        int reg = (modrm >> 3) & 7, rm = modrm & 7; int dr, sr;
        switch (op) {
        case 0x01: case 0x03: dr = (op == 0x01) ? rm : reg; sr = (op == 0x01) ? reg : rm; dst = inl ? A[dr] : ir_vreg_new(f); ir_emit(f, IR_ADD, dst, cur[dr], cur[sr], 0, 0, 0, pc); cur[dr] = dst; last_cmp = f->n - 1; break;
        case 0x29: case 0x2B: dr = (op == 0x29) ? rm : reg; sr = (op == 0x29) ? reg : rm; dst = inl ? A[dr] : ir_vreg_new(f); ir_emit(f, IR_SUB, dst, cur[dr], cur[sr], 0, 0, 0, pc); cur[dr] = dst; last_cmp = f->n - 1; break;
        case 0x21: case 0x23: dr = (op == 0x21) ? rm : reg; sr = (op == 0x21) ? reg : rm; dst = inl ? A[dr] : ir_vreg_new(f); ir_emit(f, IR_AND, dst, cur[dr], cur[sr], 0, 0, 0, pc); cur[dr] = dst; last_cmp = f->n - 1; break;
        case 0x09: case 0x0B: dr = (op == 0x09) ? rm : reg; sr = (op == 0x09) ? reg : rm; dst = inl ? A[dr] : ir_vreg_new(f); ir_emit(f, IR_OR, dst, cur[dr], cur[sr], 0, 0, 0, pc); cur[dr] = dst; last_cmp = f->n - 1; break;
        case 0x31: case 0x33: dr = (op == 0x31) ? rm : reg; if ((op == 0x31 ? reg : rm) == dr) { dst = inl ? A[dr] : ir_vreg_new(f); ir_emit(f, IR_CONST, dst, -1, -1, 0, 0, 0, pc); cur[dr] = dst; last_cmp = -1; } else { sr = (op == 0x31) ? reg : rm; dst = inl ? A[dr] : ir_vreg_new(f); ir_emit(f, IR_XOR, dst, cur[dr], cur[sr], 0, 0, 0, pc); cur[dr] = dst; last_cmp = f->n - 1; } break;
        case 0x39: case 0x3B: dr = (op == 0x39) ? rm : reg; sr = (op == 0x39) ? reg : rm; ir_emit(f, IR_CMP, -1, cur[dr], cur[sr], 0, 0, 0, pc); last_cmp = f->n - 1; break;
        case 0x85: ir_emit(f, IR_TEST, -1, cur[rm], cur[reg], 0, 0, 0, pc); last_cmp = f->n - 1; break;
        case 0x89: dst = inl ? A[rm] : ir_vreg_new(f); ir_emit(f, IR_MOV, dst, cur[reg], -1, 0, 0, 0, pc); cur[rm] = dst; break;
        case 0x8B: dst = inl ? A[reg] : ir_vreg_new(f); ir_emit(f, IR_MOV, dst, cur[rm], -1, 0, 0, 0, pc); cur[reg] = dst; break;
        case 0x81: case 0x83: { int64_t imm; if (op == 0x81) { if (p + 4 > len) return -1; imm = (int32_t)r32(code + p); p += 4; } else { if (p + 1 > len) return -1; imm = (int8_t)code[p++]; }
            static const IrOp arop[8] = { IR_ADD, IR_OR, IR_ADD, IR_ADD, IR_AND, IR_SUB, IR_XOR, IR_CMP };
            if (reg == 2 || reg == 3) return -4; /* ADC/SBB carry-chain not modelled by this subset: reject -> interpreter fallback (R10) */
            if (reg == 7) { ir_emit(f, IR_CMP, -1, cur[rm], -1, imm, 0, 0, pc); last_cmp = f->n - 1; }
            else { dst = inl ? A[rm] : ir_vreg_new(f); ir_emit(f, arop[reg], dst, cur[rm], -1, imm, 0, 0, pc); cur[rm] = dst; last_cmp = f->n - 1; }
            break; }
        default: return -4;
        }
    }
    f->n_x86_insns = nx; f->guest_pc_end = (int)(base_va + p);
    for (int i = 0; i < 8; i++) f->final_reg[i] = cur[i];
    /* resolve branch targets to label ids and insert IR_LABEL nodes at target positions */
    int label_pc[IR_MAX_LABEL]; int nl = 0;
    for (int i = 0; i < f->n; i++) if (f->ins[i].op == IR_JMP || f->ins[i].op == IR_JCC) {
        uint32_t t = f->ins[i].target; int found = -1;
        for (int k = 0; k < nl; k++) if ((uint32_t)label_pc[k] == t) { found = k; break; }
        if (found < 0 && nl < IR_MAX_LABEL) { label_pc[nl] = (int)t; found = nl++; }
        f->ins[i].target = (uint32_t)found;
    }
    f->nlabels = nl;
    /* insert IR_LABEL before the first non-PHI instruction at each target pc (PHIs stay before the label) */
    IrInsn tmp[IR_MAX_INSN]; int tn = 0;
    for (int i = 0; i < f->n; i++) {
        uint32_t pc = f->ins[i].x86_pc;
        if (f->ins[i].op != IR_PHI) for (int k = 0; k < nl; k++) if ((uint32_t)label_pc[k] == pc) { IrInsn l; memset(&l, 0, sizeof(l)); l.op = IR_LABEL; l.target = (uint32_t)k; l.dst = l.src1 = l.src2 = -1; l.x86_pc = pc; if (tn < IR_MAX_INSN) tmp[tn++] = l; }
        if (tn < IR_MAX_INSN) tmp[tn++] = f->ins[i];
        else { f->n = tn; return -1; }
    }
    for (int k = 0; k < nl; k++) if ((uint32_t)label_pc[k] == (uint32_t)f->guest_pc_end) { IrInsn l; memset(&l, 0, sizeof(l)); l.op = IR_LABEL; l.target = (uint32_t)k; l.dst = l.src1 = l.src2 = -1; l.x86_pc = (uint32_t)label_pc[k]; if (tn < IR_MAX_INSN) tmp[tn++] = l; }
    memcpy(f->ins, tmp, (size_t)tn * sizeof(IrInsn)); f->n = tn;
    for (int k = 0; k < nl; k++) f->label_pc[k] = label_pc[k];
    return f->n;
}

void ir_dump(const IrFunc *f) {
    for (int i = 0; i < f->n; i++) { const IrInsn *x = &f->ins[i];
        printf("  %3d: %-7s", i, ir_op_name(x->op));
        if (x->op == IR_LABEL) printf(" L%d", x->target);
        else if (x->op == IR_JMP) printf(" L%u", x->target);
        else if (x->op == IR_JCC) printf(" cc=%d L%u", x->cc, x->target);
        else if (x->op == IR_CONST) printf(" v%d = %lld", x->dst, (long long)x->imm);
        else { if (x->dst >= 0) printf(" v%d =", x->dst); if (x->src1 >= 0) printf(" v%d", x->src1); if (x->src2 >= 0) printf(", v%d", x->src2); if (x->imm && x->op != IR_CONST) printf(", #%lld", (long long)x->imm); }
        printf("%s\n", x->dead ? "   ; dead" : ""); }
}
void ir_stats(const IrFunc *f, IrStats *st) {
    memset(st, 0, sizeof(*st));
    for (int i = 0; i < f->n; i++) { if (f->ins[i].dead) continue; st->insns++; if (f->ins[i].op == IR_CONST) st->consts++; }
    st->vregs = f->cap_vreg; st->loops = f->nloops;
}
