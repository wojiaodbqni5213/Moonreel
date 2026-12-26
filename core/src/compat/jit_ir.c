/* jit_ir.c — x86-32 subset → SSA-style IR builder + dumper. C99.
 * R12 subset extension: ModRM/SIB memory operands (pre-scanned for the JIT page guard), short-form accumulator
 * immediates, multiply (MUL/IMUL), shifts (SHL/SHR/SAR), MOVZX/MOVSX, NOT/NEG, TEST imm, C7 MOV imm, LEA,
 * long Jcc rel32, and CALL rel32 as a block terminator (guest push of the return address + exit target).
 * The classic ir_build_x86() entry keeps the R10 register-only subset (CALL / memory operands rejected).
 * Original project code. No third-party code. */
#include "vgemu/compat/jit_ir.h"
#include <stdio.h>
#include <string.h>

static uint32_t g_rej_pc; static uint8_t g_rej_op; static int g_rej_reason;
void ir_last_reject(uint32_t *pc, uint8_t *op, int *reason) {
    if (pc) *pc = g_rej_pc; if (op) *op = g_rej_op; if (reason) *reason = g_rej_reason;
}
static int rej(int rc, uint32_t pc, uint8_t op) { g_rej_pc = pc; g_rej_op = op; g_rej_reason = rc; return rc; }

int ir_vreg_new(IrFunc *f) { return f->cap_vreg < IR_MAX_VREG ? f->cap_vreg++ : IR_MAX_VREG - 1; }
const char *ir_op_name(IrOp op) {
    static const char *n[IR_OP_COUNT] = { "nop","const","mov","add","sub","and","or","xor","shl","shr","sar","mul","load32","store32","cmp","test","inc","dec","label","jmp","jcc","jmp_reg","ret","phi",
        "load8","load16","store8","store16","lea","zx8","zx16","sxt8","sxt16","umulh","smulh","call","rol","ror" };
    return (int)op >= 0 && (int)op < IR_OP_COUNT ? n[(int)op] : "?";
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

/* Decoded ModRM: register form sets is_mem=0 and rm=modrm.rm; memory form fills base/index/scale/disp. */
typedef struct { int reg, rm, is_mem, base, index, scale; int32_t disp; } XRm;
static int dec_rm(const uint8_t *code, size_t len, size_t *pp, XRm *m) {
    if (*pp >= len) return -1;
    uint8_t modrm = code[(*pp)++];
    int mod = modrm >> 6, rm = modrm & 7;
    m->reg = (modrm >> 3) & 7; m->rm = rm; m->is_mem = 0; m->base = -1; m->index = -1; m->scale = 0; m->disp = 0;
    if (mod == 3) return 0;
    m->is_mem = 1;
    if (rm == 4) { /* SIB */
        if (*pp >= len) return -1;
        uint8_t sib = code[(*pp)++];
        m->scale = sib >> 6;
        m->index = (((sib >> 3) & 7) == 4) ? -1 : ((sib >> 3) & 7);
        int b = sib & 7;
        if (mod == 0 && b == 5) {
            if (*pp + 4 > len) return -1; m->base = -1; m->disp = (int32_t)r32(code + *pp); *pp += 4;
        } else {
            m->base = b;
            if (mod == 1) { if (*pp + 1 > len) return -1; m->disp = (int8_t)code[(*pp)++]; }
            else if (mod == 2) { if (*pp + 4 > len) return -1; m->disp = (int32_t)r32(code + *pp); *pp += 4; }
        }
    } else if (mod == 0 && rm == 5) { /* disp32 absolute */
        if (*pp + 4 > len) return -1; m->base = -1; m->disp = (int32_t)r32(code + *pp); *pp += 4;
    } else {
        m->base = rm;
        if (mod == 1) { if (*pp + 1 > len) return -1; m->disp = (int8_t)code[(*pp)++]; }
        else if (mod == 2) { if (*pp + 4 > len) return -1; m->disp = (int32_t)r32(code + *pp); *pp += 4; }
    }
    return 0;
}
static int add_mem(IrFunc *f, int base, int index, int scale, int32_t disp, int size, int write, uint32_t pc) {
    if (size <= 0) return 0;
    if (f->mem_n >= IR_MAX_MEM) return -1;
    IrMemAccess *ma = &f->mem[f->mem_n++];
    ma->base = (int8_t)base; ma->index = (int8_t)index; ma->scale = (uint8_t)scale; ma->size = (uint8_t)size; ma->write = (uint8_t)(write ? 1 : 0); ma->disp = disp; ma->pc = pc;
    return 0;
}
/* R12: shadow stack-pointer tracking for the page guard. When esp is only adjusted by constant amounts before
 * an access (sub/add esp,imm; inc/dec esp), the runtime address equals entry_esp + g_dec_esp_delta + disp, so
 * the guard can validate it at block entry. Any other write to esp (or an esp change inside a lowered loop)
 * clears g_dec_esp_known and the decoder rejects esp-based accesses with -5. */
static int g_dec_esp_known = 1, g_dec_esp_delta = 0;
/* Emit the address vreg for a memory ModRM operand. size>0 records a guarded access (and rejects -5 when the
 * base/index register is written earlier in the same block, so the entry-time address stays valid). */
static int emit_addr(IrFunc *f, const XRm *m, const int *cur, uint32_t wm, uint32_t pc, int size, int write, int dst_override, int *rc) {
    *rc = 0; int esp_adj = 0;
    if (size > 0) {
        int bad = 0;
        if (m->base >= 0 && (wm & (1u << m->base))) { if (!(m->base == 4 && g_dec_esp_known)) bad = 1; }
        if (m->index >= 0 && (wm & (1u << m->index))) bad = 1;
        if (bad) { *rc = -5; return -1; }
        if (m->base == 4 && g_dec_esp_known) esp_adj = g_dec_esp_delta;
    }
    int s1 = m->base >= 0 ? cur[m->base] : -1, s2 = m->index >= 0 ? cur[m->index] : -1;
    int a = dst_override >= 0 ? dst_override : ir_vreg_new(f);
    int ix = ir_emit(f, IR_LEA, a, s1, s2, m->disp, 0, 0, pc);
    if (ix < 0) { *rc = -1; return -1; }
    f->ins[ix].scale = m->scale;
    if (size > 0 && add_mem(f, m->base, m->index, m->scale, m->disp + esp_adj, size, write, pc) != 0) { *rc = -1; return -1; }
    return a;
}

static void disc_add(uint32_t *disc, int *nd, uint32_t tgt) {
    for (int i = 0; i < *nd; i++) if (disc[i] == tgt) return;
    if (*nd < 8) disc[(*nd)++] = tgt;
}

/* 4/5/7-arg forms (omitted target/cc/imm default to 0), dispatched by argument count. */
#define EMIT_4(o, d, s1, s2) ir_emit(f, (o), (d), (s1), (s2), 0, 0, 0, pc)
#define EMIT_5(o, d, s1, s2, im) ir_emit(f, (o), (d), (s1), (s2), (int64_t)(im), 0, 0, pc)
#define EMIT_7(o, d, s1, s2, im, tg, cnd) ir_emit(f, (o), (d), (s1), (s2), (int64_t)(im), (tg), (cnd), pc)
#define EMIT_GET(_1, _2, _3, _4, _5, _6, _7, NAME, ...) NAME
#define EMIT(...) EMIT_GET(__VA_ARGS__, EMIT_7, EMIT_7, EMIT_5, EMIT_4, EMIT_4, EMIT_4, EMIT_4)(__VA_ARGS__)
#define DST(r, out) do { (out) = inl ? A[(r)] : ir_vreg_new(f); } while (0)
/* mark guest register r as written. esp writes update the shadow stack-pointer delta only while the decode is a
 * single linear run (before the first branch, outside any backward-branch loop); otherwise the guard cannot
 * predict the runtime esp from the entry value and clears g_dec_esp_known. */
#define WR(r_) do { int rr__ = (r_); wm |= 1u << rr__; if (rr__ == 4) { if (esp_const_this && !seen_branch && active < 0) g_dec_esp_delta += esp_delta_this; else g_dec_esp_known = 0; } } while (0)

/* One decode pass. disc != NULL enables backward-branch-target discovery (pass 1, hdrs must be empty).
 * slot_mode lowers the block in register-slot mode: guest register i lives in vreg slot i for the whole block
 * (f->A[i] = cur[i] = i, the slots preloaded/resaved by the prologue/epilogue), so values stay consistent across
 * any forward/backward branch or skipped definition. Straight-line blocks (no branch) use SSA vregs + folding. */
static int ir_build_pass(IrFunc *f, const uint8_t *code, size_t len, uint32_t base_va, int max_x86, int mem_ok,
                         const uint32_t *hdrs, int nh, uint32_t *disc, int *ndisc, int slot_mode) {
    memset(f, 0, sizeof(*f)); f->guest_pc_start = (int)base_va; f->nlabels = 0;
    int cur[8]; for (int i = 0; i < 8; i++) cur[i] = ir_vreg_new(f);
    int A[8]; for (int i = 0; i < 8; i++) A[i] = slot_mode ? cur[i] : -1;
    int active = -1; uint32_t wm = 0; int last_flag = -1; size_t p = 0; int nx = 0; int seen_branch = 0;
    int esp_const_this = 0, esp_delta_this = 0;
    g_dec_esp_known = 1; g_dec_esp_delta = 0;
    (void)last_flag;
    while (p < len && nx < max_x86 && f->n < IR_MAX_INSN - 16 && f->cap_vreg < IR_MAX_VREG - 16) {
        uint32_t pc = base_va + (uint32_t)p; uint8_t op = code[p++]; nx++;
        esp_const_this = 0; esp_delta_this = 0;
        /* entering a loop header: PHI A[i] <- cur[i] for all 8 registers (placed before IR_LABEL by the
         * x86_pc sentinel 0xFFFFFFF0, which no real instruction/label uses). Slot mode needs no PHI copies. */
        for (int h = 0; h < nh && active < 0; h++) if (hdrs[h] == pc) {
            if (!slot_mode) { for (int i = 0; i < 8; i++) { A[i] = ir_vreg_new(f); ir_emit(f, IR_PHI, A[i], cur[i], -1, 0, 0, 0, 0xFFFFFFF0u); cur[i] = A[i]; } }
            active = h;
        }
        int inl = slot_mode || active >= 0;
        if (op == 0x90) continue;
        if (op == 0xF3) { /* endbr32 (F3 0F 1E FA) treated as NOP; other F3-prefixed instructions rejected */
            if (p + 3 <= len && code[p] == 0x0F && code[p + 1] == 0x1E && code[p + 2] == 0xFA) { p += 3; continue; }
            return rej(-4, pc, op);
        }
        if (op >= 0xB8 && op <= 0xBF) { int r = op - 0xB8; if (p + 4 > len) return rej(-1, pc, op); uint32_t imm = r32(code + p); p += 4; int dst; DST(r, dst); if (EMIT(IR_CONST, dst, -1, -1, (int64_t)(int32_t)imm, 0, 0) < 0) return rej(-1, pc, op); cur[r] = dst; WR(r); continue; }
        if (op >= 0x40 && op <= 0x47) { int r = op - 0x40; int dst; DST(r, dst); if (EMIT(IR_INC, dst, cur[r], -1, 0, 0, 0) < 0) return rej(-1, pc, op); cur[r] = dst; if (r == 4) { esp_const_this = 1; esp_delta_this = 1; } WR(r); last_flag = f->n - 1; continue; }
        if (op >= 0x48 && op <= 0x4F) { int r = op - 0x48; int dst; DST(r, dst); if (EMIT(IR_DEC, dst, cur[r], -1, 0, 0, 0) < 0) return rej(-1, pc, op); cur[r] = dst; if (r == 4) { esp_const_this = 1; esp_delta_this = -1; } WR(r); last_flag = f->n - 1; continue; }
        if (op >= 0x70 && op <= 0x7F) {
            if (p + 1 > len) return rej(-1, pc, op);
            int8_t rel = (int8_t)code[p++]; uint32_t tgt = pc + 2u + (uint32_t)(int32_t)rel;
            if (EMIT(IR_JCC, -1, -1, -1, 0, tgt, map_cc8(op)) < 0) return rej(-1, pc, op);
            if (active >= 0 && hdrs[active] == tgt) active = -1;
            if (disc && tgt <= pc && tgt >= base_va) disc_add(disc, ndisc, tgt);
            seen_branch = 1; f->has_branch = 1;
            continue;
        }
        if (op == 0xEB || op == 0xE9) {
            int32_t rel; uint32_t ilen;
            if (op == 0xEB) { if (p + 1 > len) return rej(-1, pc, op); rel = (int8_t)code[p++]; ilen = 2; }
            else { if (p + 4 > len) return rej(-1, pc, op); rel = (int32_t)r32(code + p); p += 4; ilen = 5; }
            uint32_t tgt = pc + ilen + (uint32_t)rel;
            if (EMIT(IR_JMP, -1, -1, -1, 0, tgt, 0) < 0) return rej(-1, pc, op);
            if (active >= 0 && hdrs[active] == tgt) active = -1;
            if (disc && tgt <= pc && tgt >= base_va) disc_add(disc, ndisc, tgt);
            seen_branch = 1; f->has_branch = 1;
            continue;
        }
        if (op == 0xC3) { /* RET: in mem_ok (trace) mode the block pops the guest return address itself */
            if (mem_ok) {
                if (!g_dec_esp_known) return rej(-5, pc, op);
                if (add_mem(f, 4, -1, 0, g_dec_esp_delta, 4, 0, pc) != 0) return rej(-1, pc, op);
                int dst; DST(4, dst);
                if (EMIT(IR_RET, dst, cur[4], -1, 0, 0, 0) < 0) return rej(-1, pc, op);
                cur[4] = dst; wm |= 1u << 4;
            } else { if (EMIT(IR_RET, -1, -1, -1, 0, 0, 0) < 0) return rej(-1, pc, op); }
            f->exit_ret = 1; break;
        }
        if (op == 0xE8) { /* CALL rel32: R12 block terminator (push return address to guest [esp-4], exit to target) */
            if (!mem_ok) return rej(-2, pc, op);
            if (p + 4 > len) return rej(-1, pc, op);
            int32_t rel = (int32_t)r32(code + p); p += 4;
            uint32_t ret = pc + 5u, tgt = pc + 5u + (uint32_t)rel;
            if (!g_dec_esp_known) return rej(-5, pc, op); /* esp changed non-constantly: guard address would differ */
            if (add_mem(f, 4, -1, 0, -4 + g_dec_esp_delta, 4, 1, pc) != 0) return rej(-1, pc, op);
            int dst; DST(4, dst);
            if (EMIT(IR_CALL, dst, cur[4], -1, (int64_t)ret, tgt, 0) < 0) return rej(-1, pc, op);
            cur[4] = dst; wm |= 1u << 4;
            f->exit_call = 1; f->call_target = tgt; f->call_ret = ret;
            break; /* block ends at the call */
        }
        if (op == 0xFF || op == 0x68 || op == 0x6A || (op >= 0x50 && op <= 0x5F) || op == 0xC2 || op == 0x9C || op == 0x9D || op == 0xC8 || op == 0xC9) { return rej(-2, pc, op); } /* indirect CALL/JMP, PUSH/POP, RET imm: interpreter fallback */
        if (op == 0x0F) { /* two-byte opcodes */
            if (p >= len) return rej(-1, pc, op);
            uint8_t op2 = code[p++];
            if (op2 >= 0x80 && op2 <= 0x8F) { /* Jcc rel32 */
                if (p + 4 > len) return rej(-1, pc, op);
                int32_t rel = (int32_t)r32(code + p); p += 4; uint32_t tgt = pc + 6u + (uint32_t)rel;
                if (EMIT(IR_JCC, -1, -1, -1, 0, tgt, map_cc8(op2)) < 0) return rej(-1, pc, op);
                if (active >= 0 && hdrs[active] == tgt) active = -1;
                if (disc && tgt <= pc && tgt >= base_va) disc_add(disc, ndisc, tgt);
                seen_branch = 1; f->has_branch = 1;
                continue;
            }
            if (op2 == 0x1F) { XRm m2; if (dec_rm(code, len, &p, &m2) < 0) return rej(-1, pc, op); continue; } /* multi-byte NOP */
            if (op2 == 0xAF) { /* IMUL r32, r/m32 */
                XRm m2; if (dec_rm(code, len, &p, &m2) < 0) return rej(-1, pc, op); if (m2.is_mem && !mem_ok) return rej(-3, pc, op);
                int src;
                if (!m2.is_mem) src = cur[m2.rm];
                else { int rc0; int addr = emit_addr(f, &m2, cur, wm, pc, 4, 0, -1, &rc0); if (rc0) return rej(rc0, pc, op); src = ir_vreg_new(f); if (EMIT(IR_LOAD32, src, addr, -1) < 0) return rej(-1, pc, op); }
                int r = m2.reg; int dst; DST(r, dst); int ix = EMIT(IR_MUL, dst, cur[r], src); if (ix < 0) return rej(-1, pc, op);
                cur[r] = dst; WR(r); last_flag = ix; continue;
            }
            if (op2 == 0xB6 || op2 == 0xB7 || op2 == 0xBE || op2 == 0xBF) { /* MOVZX/MOVSX r32, r/m8|16 */
                int sz = (op2 == 0xB6 || op2 == 0xBE) ? 1 : 2; int sg = (op2 == 0xBE || op2 == 0xBF);
                XRm m2; if (dec_rm(code, len, &p, &m2) < 0) return rej(-1, pc, op); if (m2.is_mem && !mem_ok) return rej(-3, pc, op);
                int r = m2.reg; int dst; DST(r, dst);
                if (!m2.is_mem) {
                    IrOp ex = sg ? (sz == 1 ? IR_SXT8 : IR_SXT16) : (sz == 1 ? IR_ZX8 : IR_ZX16);
                    if (EMIT(ex, dst, cur[m2.rm], -1) < 0) return rej(-1, pc, op);
                } else {
                    int rc0; int addr = emit_addr(f, &m2, cur, wm, pc, sz, 0, -1, &rc0); if (rc0) return rej(rc0, pc, op);
                    if (EMIT(sz == 1 ? IR_LOAD8 : IR_LOAD16, dst, addr, -1) < 0) return rej(-1, pc, op);
                    if (sg && EMIT(sz == 1 ? IR_SXT8 : IR_SXT16, dst, dst, -1) < 0) return rej(-1, pc, op);
                }
                cur[r] = dst; WR(r); continue;
            }
            return rej(-4, pc, op);
        }
        if (op == 0x05 || op == 0x0D || op == 0x25 || op == 0x2D || op == 0x35 || op == 0x3D) { /* short accumulator imm32 ALU forms */
            if (p + 4 > len) return rej(-1, pc, op);
            int64_t imm = (int32_t)r32(code + p); p += 4;
            if (op == 0x3D) { int ix = EMIT(IR_CMP, -1, cur[0], -1, imm); if (ix < 0) return rej(-1, pc, op); last_flag = ix; continue; }
            IrOp aop = op == 0x05 ? IR_ADD : op == 0x0D ? IR_OR : op == 0x25 ? IR_AND : op == 0x2D ? IR_SUB : IR_XOR;
            int dst; DST(0, dst); int ix = EMIT(aop, dst, cur[0], -1, imm); if (ix < 0) return rej(-1, pc, op);
            cur[0] = dst; WR(0); last_flag = ix; continue;
        }
        if (op == 0xA9) { if (p + 4 > len) return rej(-1, pc, op); int64_t imm = (int32_t)r32(code + p); p += 4; int ix = EMIT(IR_TEST, -1, cur[0], -1, imm); if (ix < 0) return rej(-1, pc, op); last_flag = ix; continue; }
        if (op == 0xA1 || op == 0xA3) { /* MOV EAX, moffs32 / MOV moffs32, EAX (absolute disp32 memory operand) */
            if (!mem_ok) return rej(-3, pc, op);
            if (p + 4 > len) return rej(-1, pc, op);
            int32_t disp = (int32_t)r32(code + p); p += 4;
            if (add_mem(f, -1, -1, 0, disp, 4, op == 0xA3, pc) != 0) return rej(-1, pc, op);
            int av = ir_vreg_new(f); if (EMIT(IR_LEA, av, -1, -1, disp) < 0) return rej(-1, pc, op);
            if (op == 0xA1) { int dst; DST(0, dst); if (EMIT(IR_LOAD32, dst, av, -1) < 0) return rej(-1, pc, op); cur[0] = dst; WR(0); }
            else { if (EMIT(IR_STORE32, -1, av, cur[0]) < 0) return rej(-1, pc, op); }
            continue;
        }
        if (op == 0x8D) { /* LEA r32, m */
            XRm m; if (dec_rm(code, len, &p, &m) < 0) return rej(-1, pc, op);
            if (!m.is_mem) return rej(-4, pc, op); if (!mem_ok) return rej(-3, pc, op); /* R10 entry keeps rejecting memory forms */
            int r = m.reg; int dst; DST(r, dst);
            int rc0; if (emit_addr(f, &m, cur, wm, pc, 0, 0, dst, &rc0) < 0) return rej(rc0, pc, op);
            cur[r] = dst; WR(r); continue;
        }
        if (op == 0xC7) { /* MOV r/m32, imm32 (/0) */
            XRm m; if (dec_rm(code, len, &p, &m) < 0) return rej(-1, pc, op); if (m.is_mem && !mem_ok) return rej(-3, pc, op);
            if (p + 4 > len) return rej(-1, pc, op);
            int64_t imm = (int32_t)r32(code + p); p += 4;
            if (m.reg != 0) return rej(-4, pc, op);
            if (!m.is_mem) { int r = m.rm; int dst; DST(r, dst); if (EMIT(IR_CONST, dst, -1, -1, imm) < 0) return rej(-1, pc, op); cur[r] = dst; WR(r); }
            else { int rc0; int addr = emit_addr(f, &m, cur, wm, pc, 4, 1, -1, &rc0); if (rc0) return rej(rc0, pc, op); int t = ir_vreg_new(f); if (EMIT(IR_CONST, t, -1, -1, imm) < 0) return rej(-1, pc, op); if (EMIT(IR_STORE32, -1, addr, t) < 0) return rej(-1, pc, op); }
            continue;
        }
        if (op == 0x81 || op == 0x83) {
            XRm m; if (dec_rm(code, len, &p, &m) < 0) return rej(-1, pc, op); if (m.is_mem && !mem_ok) return rej(-3, pc, op);
            int64_t imm; if (op == 0x81) { if (p + 4 > len) return rej(-1, pc, op); imm = (int32_t)r32(code + p); p += 4; } else { if (p + 1 > len) return rej(-1, pc, op); imm = (int8_t)code[p++]; }
            static const IrOp arop[8] = { IR_ADD, IR_OR, IR_ADD, IR_ADD, IR_AND, IR_SUB, IR_XOR, IR_CMP };
            int grp = m.reg;
            if (grp == 2 || grp == 3) return rej(-4, pc, op); /* ADC/SBB carry-chain not modelled: reject -> interpreter fallback */
            IrOp aop = arop[grp];
            if (!m.is_mem) {
                int r = m.rm;
                if (grp == 7) { int ix = EMIT(IR_CMP, -1, cur[r], -1, imm); if (ix < 0) return rej(-1, pc, op); last_flag = ix; }
                else { int dst; DST(r, dst); int ix = EMIT(aop, dst, cur[r], -1, imm); if (ix < 0) return rej(-1, pc, op); cur[r] = dst; if (r == 4 && (grp == 0 || grp == 5)) { esp_const_this = 1; esp_delta_this = grp == 0 ? (int)imm : -(int)imm; } WR(r); last_flag = ix; }
            } else {
                int is_cmp = (grp == 7); int rc0;
                int addr = emit_addr(f, &m, cur, wm, pc, 4, !is_cmp, -1, &rc0); if (rc0) return rej(rc0, pc, op);
                int t = ir_vreg_new(f); if (EMIT(IR_LOAD32, t, addr, -1) < 0) return rej(-1, pc, op);
                if (is_cmp) { int ix = EMIT(IR_CMP, -1, t, -1, imm); if (ix < 0) return rej(-1, pc, op); last_flag = ix; }
                else { int r = ir_vreg_new(f); int ix = EMIT(aop, r, t, -1, imm); if (ix < 0) return rej(-1, pc, op); if (EMIT(IR_STORE32, -1, addr, r) < 0) return rej(-1, pc, op); last_flag = ix; }
            }
            continue;
        }
        if (op == 0xC1 || op == 0xD1 || op == 0xD3) { /* shifts by imm8 / 1 / CL */
            XRm m; if (dec_rm(code, len, &p, &m) < 0) return rej(-1, pc, op); if (m.is_mem && !mem_ok) return rej(-3, pc, op);
            int grp = m.reg;
            if (grp == 2 || grp == 3) return rej(-4, pc, op); /* RCL/RCR through carry not in subset */
            IrOp sop = grp == 0 ? IR_ROL : grp == 1 ? IR_ROR : grp == 5 ? IR_SHR : grp == 7 ? IR_SAR : IR_SHL;
            int cnt_imm = -1, cnt_vreg = -1;
            if (op == 0xC1) { if (p + 1 > len) return rej(-1, pc, op); cnt_imm = code[p++] & 31; }
            else if (op == 0xD1) cnt_imm = 1;
            else cnt_vreg = cur[1]; /* CL */
            if (!m.is_mem) {
                int r = m.rm; int dst; DST(r, dst); int src = cur[r];
                if (inl) { int t = ir_vreg_new(f); if (EMIT(IR_MOV, t, src, -1) < 0) return rej(-1, pc, op); src = t; }
                if (cnt_vreg >= 0 && inl) { int tv = ir_vreg_new(f); if (EMIT(IR_MOV, tv, cnt_vreg, -1) < 0) return rej(-1, pc, op); cnt_vreg = tv; }
                int ix = cnt_vreg >= 0 ? EMIT(sop, dst, src, cnt_vreg) : EMIT(sop, dst, src, -1, cnt_imm);
                if (ix < 0) return rej(-1, pc, op); cur[r] = dst; WR(r); last_flag = ix;
            } else {
                int rc0; int addr = emit_addr(f, &m, cur, wm, pc, 4, 1, -1, &rc0); if (rc0) return rej(rc0, pc, op);
                int t = ir_vreg_new(f); if (EMIT(IR_LOAD32, t, addr, -1) < 0) return rej(-1, pc, op);
                int r = ir_vreg_new(f); int ix;
                if (cnt_vreg >= 0) { int tv = cnt_vreg; if (inl) { tv = ir_vreg_new(f); if (EMIT(IR_MOV, tv, cnt_vreg, -1) < 0) return rej(-1, pc, op); } ix = EMIT(sop, r, t, tv); }
                else ix = EMIT(sop, r, t, -1, cnt_imm);
                if (ix < 0) return rej(-1, pc, op);
                if (EMIT(IR_STORE32, -1, addr, r) < 0) return rej(-1, pc, op);
                last_flag = ix;
            }
            continue;
        }
        if (op == 0x69 || op == 0x6B) { /* IMUL r32, r/m32, imm32/imm8 */
            XRm m; if (dec_rm(code, len, &p, &m) < 0) return rej(-1, pc, op); if (m.is_mem && !mem_ok) return rej(-3, pc, op);
            int64_t imm; if (op == 0x69) { if (p + 4 > len) return rej(-1, pc, op); imm = (int32_t)r32(code + p); p += 4; } else { if (p + 1 > len) return rej(-1, pc, op); imm = (int8_t)code[p++]; }
            int src;
            if (!m.is_mem) src = cur[m.rm];
            else { int rc0; int addr = emit_addr(f, &m, cur, wm, pc, 4, 0, -1, &rc0); if (rc0) return rej(rc0, pc, op); src = ir_vreg_new(f); if (EMIT(IR_LOAD32, src, addr, -1) < 0) return rej(-1, pc, op); }
            int r = m.reg; int dst; DST(r, dst); int ix = EMIT(IR_MUL, dst, src, -1, imm); if (ix < 0) return rej(-1, pc, op);
            cur[r] = dst; WR(r); last_flag = ix; continue;
        }
        if (op == 0xF7) { /* group 3 (32-bit): TEST imm, NOT, NEG, MUL, IMUL; DIV/IDIV stay interpreter fallbacks */
            XRm m; if (dec_rm(code, len, &p, &m) < 0) return rej(-1, pc, op); if (m.is_mem && !mem_ok) return rej(-3, pc, op);
            int grp = m.reg;
            if (grp == 6 || grp == 7) return rej(-4, pc, op);
            if (grp == 0) { /* TEST r/m32, imm32 */
                if (p + 4 > len) return rej(-1, pc, op); int64_t imm = (int32_t)r32(code + p); p += 4;
                if (!m.is_mem) { int ix = EMIT(IR_TEST, -1, cur[m.rm], -1, imm); if (ix < 0) return rej(-1, pc, op); last_flag = ix; }
                else { int rc0; int addr = emit_addr(f, &m, cur, wm, pc, 4, 0, -1, &rc0); if (rc0) return rej(rc0, pc, op); int t = ir_vreg_new(f); if (EMIT(IR_LOAD32, t, addr, -1) < 0) return rej(-1, pc, op); int ix = EMIT(IR_TEST, -1, t, -1, imm); if (ix < 0) return rej(-1, pc, op); last_flag = ix; }
                continue;
            }
            if (grp == 2 || grp == 3) { /* NOT (flags unchanged) / NEG (flags from 0 - x) */
                if (!m.is_mem) {
                    int r = m.rm;
                    if (grp == 2) { int dst; DST(r, dst); if (EMIT(IR_XOR, dst, cur[r], -1, -1) < 0) return rej(-1, pc, op); cur[r] = dst; WR(r); }
                    else { int dst; DST(r, dst); int z = ir_vreg_new(f); if (EMIT(IR_CONST, z, -1, -1, 0) < 0) return rej(-1, pc, op); int ix = EMIT(IR_SUB, dst, z, cur[r]); if (ix < 0) return rej(-1, pc, op); cur[r] = dst; WR(r); last_flag = ix; }
                } else {
                    int rc0; int addr = emit_addr(f, &m, cur, wm, pc, 4, 1, -1, &rc0); if (rc0) return rej(rc0, pc, op);
                    int t = ir_vreg_new(f); if (EMIT(IR_LOAD32, t, addr, -1) < 0) return rej(-1, pc, op);
                    if (grp == 2) { int r = ir_vreg_new(f); if (EMIT(IR_XOR, r, t, -1, -1) < 0) return rej(-1, pc, op); if (EMIT(IR_STORE32, -1, addr, r) < 0) return rej(-1, pc, op); }
                    else { int z = ir_vreg_new(f); if (EMIT(IR_CONST, z, -1, -1, 0) < 0) return rej(-1, pc, op); int r = ir_vreg_new(f); int ix = EMIT(IR_SUB, r, z, t); if (ix < 0) return rej(-1, pc, op); if (EMIT(IR_STORE32, -1, addr, r) < 0) return rej(-1, pc, op); last_flag = ix; }
                }
                continue;
            }
            if (grp == 4 || grp == 5) { /* MUL / IMUL one-operand: edx:eax = eax * r/m32 */
                int a;
                if (!m.is_mem) a = cur[m.rm];
                else { int rc0; int addr = emit_addr(f, &m, cur, wm, pc, 4, 0, -1, &rc0); if (rc0) return rej(rc0, pc, op); a = ir_vreg_new(f); if (EMIT(IR_LOAD32, a, addr, -1) < 0) return rej(-1, pc, op); }
                int op1 = cur[0], op2 = a;
                if (inl) { int t0 = ir_vreg_new(f); if (EMIT(IR_MOV, t0, op1, -1) < 0) return rej(-1, pc, op); int t1 = ir_vreg_new(f); if (EMIT(IR_MOV, t1, op2, -1) < 0) return rej(-1, pc, op); op1 = t0; op2 = t1; }
                int hi; DST(2, hi); int hix = EMIT(grp == 4 ? IR_UMULH : IR_SMULH, hi, op1, op2); if (hix < 0) return rej(-1, pc, op); cur[2] = hi; WR(2);
                int lo; DST(0, lo); int lix = EMIT(IR_MUL, lo, op1, op2); if (lix < 0) return rej(-1, pc, op); cur[0] = lo; WR(0);
                last_flag = hix; continue;
            }
            return rej(-4, pc, op);
        }
        if (op == 0x89 || op == 0x8B) {
            XRm m; if (dec_rm(code, len, &p, &m) < 0) return rej(-1, pc, op); if (m.is_mem && !mem_ok) return rej(-3, pc, op);
            if (op == 0x89) {
                if (!m.is_mem) { int r = m.rm; int dst; DST(r, dst); if (EMIT(IR_MOV, dst, cur[m.reg], -1) < 0) return rej(-1, pc, op); cur[r] = dst; WR(r); }
                else { int rc0; int addr = emit_addr(f, &m, cur, wm, pc, 4, 1, -1, &rc0); if (rc0) return rej(rc0, pc, op); if (EMIT(IR_STORE32, -1, addr, cur[m.reg]) < 0) return rej(-1, pc, op); }
            } else {
                int dst; DST(m.reg, dst);
                if (!m.is_mem) { if (EMIT(IR_MOV, dst, cur[m.rm], -1) < 0) return rej(-1, pc, op); }
                else { int rc0; int addr = emit_addr(f, &m, cur, wm, pc, 4, 0, -1, &rc0); if (rc0) return rej(rc0, pc, op); if (EMIT(IR_LOAD32, dst, addr, -1) < 0) return rej(-1, pc, op); }
                cur[m.reg] = dst; WR(m.reg);
            }
            continue;
        }
        if (op == 0x01 || op == 0x03 || op == 0x29 || op == 0x2B || op == 0x21 || op == 0x23 || op == 0x09 || op == 0x0B || op == 0x31 || op == 0x33 || op == 0x39 || op == 0x3B || op == 0x85) {
            XRm m; if (dec_rm(code, len, &p, &m) < 0) return rej(-1, pc, op); if (m.is_mem && !mem_ok) return rej(-3, pc, op);
            IrOp aop = IR_ADD; int to_reg = 0, is_cmp = 0, dr = m.rm, sr = m.reg;
            switch (op) {
            case 0x01: aop = IR_ADD; break; case 0x03: aop = IR_ADD; to_reg = 1; dr = m.reg; sr = m.rm; break;
            case 0x29: aop = IR_SUB; break; case 0x2B: aop = IR_SUB; to_reg = 1; dr = m.reg; sr = m.rm; break;
            case 0x21: aop = IR_AND; break; case 0x23: aop = IR_AND; to_reg = 1; dr = m.reg; sr = m.rm; break;
            case 0x09: aop = IR_OR; break; case 0x0B: aop = IR_OR; to_reg = 1; dr = m.reg; sr = m.rm; break;
            case 0x31: aop = IR_XOR; break; case 0x33: aop = IR_XOR; to_reg = 1; dr = m.reg; sr = m.rm; break;
            case 0x39: aop = IR_CMP; is_cmp = 1; break; case 0x3B: aop = IR_CMP; is_cmp = 1; to_reg = 1; dr = m.reg; sr = m.rm; break;
            default: aop = IR_TEST; is_cmp = 1; break;
            }
            if (!m.is_mem) {
                if ((op == 0x31 || op == 0x33) && dr == sr) { int dst; DST(dr, dst); if (EMIT(IR_CONST, dst, -1, -1, 0) < 0) return rej(-1, pc, op); cur[dr] = dst; WR(dr); last_flag = -1; continue; }
                if (is_cmp) { int ix = EMIT(aop, -1, cur[dr], cur[sr]); if (ix < 0) return rej(-1, pc, op); last_flag = ix; }
                else { int dst; DST(dr, dst); int ix = EMIT(aop, dst, cur[dr], cur[sr]); if (ix < 0) return rej(-1, pc, op); cur[dr] = dst; WR(dr); last_flag = ix; }
                continue;
            }
            int rc0;
            if (to_reg) {
                int addr = emit_addr(f, &m, cur, wm, pc, 4, 0, -1, &rc0); if (rc0) return rej(rc0, pc, op);
                int t = ir_vreg_new(f); if (EMIT(IR_LOAD32, t, addr, -1) < 0) return rej(-1, pc, op);
                if (is_cmp) { int ix = EMIT(IR_CMP, -1, cur[dr], t); if (ix < 0) return rej(-1, pc, op); last_flag = ix; }
                else { int dst; DST(dr, dst); int ix = EMIT(aop, dst, cur[dr], t); if (ix < 0) return rej(-1, pc, op); cur[dr] = dst; WR(dr); last_flag = ix; }
            } else {
                int addr = emit_addr(f, &m, cur, wm, pc, 4, !is_cmp, -1, &rc0); if (rc0) return rej(rc0, pc, op);
                int t = ir_vreg_new(f); if (EMIT(IR_LOAD32, t, addr, -1) < 0) return rej(-1, pc, op);
                if (is_cmp) { int ix = EMIT(aop, -1, t, cur[sr]); if (ix < 0) return rej(-1, pc, op); last_flag = ix; }
                else { int r = ir_vreg_new(f); int ix = EMIT(aop, r, t, cur[sr]); if (ix < 0) return rej(-1, pc, op); if (EMIT(IR_STORE32, -1, addr, r) < 0) return rej(-1, pc, op); last_flag = ix; }
            }
            continue;
        }
        return rej(-4, pc, op);
    }
    f->n_x86_insns = nx; f->guest_pc_end = (int)(base_va + p);
    if (!f->exit_call && !f->exit_ret) f->exit_fall = 1; /* window/IR budget ended before RET/CALL: trace falls through */
    f->written_mask = wm;
    if (slot_mode) { for (int i = 0; i < f->n; i++) f->ins[i].hot = 1; } /* protect slot mode from SSA-only folding / DCE */
    /* the backend replays x86 flags from the IR producers themselves (IR_CMP/TEST/INC/DEC/ALU), so the
     * decoder's last_flag bookkeeping is not carried across passes. */
    (void)last_flag;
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
    uint32_t labeled_pc = 0; int have_labeled = 0; /* R12: multi-IR x86 instructions share x86_pc: label only the first IR op */
    for (int i = 0; i < f->n; i++) {
        uint32_t pc = f->ins[i].x86_pc;
        if (f->ins[i].op != IR_PHI) for (int k = 0; k < nl; k++) if ((uint32_t)label_pc[k] == pc) {
            if (!(have_labeled && labeled_pc == pc)) {
                IrInsn l; memset(&l, 0, sizeof(l)); l.op = IR_LABEL; l.target = (uint32_t)k; l.dst = l.src1 = l.src2 = -1; l.x86_pc = pc;
                if (tn < IR_MAX_INSN) tmp[tn++] = l;
                have_labeled = 1; labeled_pc = pc;
            }
        }
        if (tn < IR_MAX_INSN) tmp[tn++] = f->ins[i];
        else { f->n = tn; return rej(-1, pc, 0); }
    }
    for (int k = 0; k < nl; k++) if ((uint32_t)label_pc[k] == (uint32_t)f->guest_pc_end) { IrInsn l; memset(&l, 0, sizeof(l)); l.op = IR_LABEL; l.target = (uint32_t)k; l.dst = l.src1 = l.src2 = -1; l.x86_pc = (uint32_t)label_pc[k]; if (tn < IR_MAX_INSN) tmp[tn++] = l; }
    memcpy(f->ins, tmp, (size_t)tn * sizeof(IrInsn)); f->n = tn;
    for (int k = 0; k < nl; k++) f->label_pc[k] = label_pc[k];
    return f->n;
}

int ir_build_x86_ex(IrFunc *f, const uint8_t *code, size_t len, uint32_t base_va, int max_x86, int mem_ok) {
    uint32_t disc[8]; int nd = 0;
    g_rej_pc = 0; g_rej_op = 0; g_rej_reason = 0;
    int r = ir_build_pass(f, code, len, base_va, max_x86, mem_ok, NULL, 0, disc, &nd, 0);
    if (r < 0) return r;
    int slot_mode = (nd > 0) || f->has_branch; /* any branch -> register-slot lowering (path-consistent) */
    if (slot_mode == 0) return r; /* straight-line block: SSA vregs + constant folding */
    uint32_t hs[8]; int nh = nd; for (int i = 0; i < nd; i++) hs[i] = disc[i];
    return ir_build_pass(f, code, len, base_va, max_x86, mem_ok, hs, nh, NULL, NULL, 1);
}
int ir_build_x86(IrFunc *f, const uint8_t *code, size_t len, uint32_t base_va, int max_x86) {
    return ir_build_x86_ex(f, code, len, base_va, max_x86, 0);
}

void ir_dump(const IrFunc *f) {
    for (int i = 0; i < f->n; i++) { const IrInsn *x = &f->ins[i];
        printf("  %3d: %-7s", i, ir_op_name(x->op));
        if (x->op == IR_LABEL) printf(" L%d", x->target);
        else if (x->op == IR_JMP) printf(" L%u", x->target);
        else if (x->op == IR_JCC) printf(" cc=%d L%u", x->cc, x->target);
        else if (x->op == IR_CALL) printf(" ret=0x%llx -> 0x%08x", (unsigned long long)x->imm, x->target);
        else if (x->op == IR_CONST) printf(" v%d = %lld", x->dst, (long long)x->imm);
        else { if (x->dst >= 0) printf(" v%d =", x->dst); if (x->src1 >= 0) printf(" v%d", x->src1); if (x->src2 >= 0) printf(", v%d", x->src2); if (x->imm && x->op != IR_CONST) printf(", #%lld", (long long)x->imm); }
        printf("%s\n", x->dead ? "   ; dead" : ""); }
}
void ir_stats(const IrFunc *f, IrStats *st) {
    memset(st, 0, sizeof(*st));
    for (int i = 0; i < f->n; i++) { if (f->ins[i].dead) continue; st->insns++; if (f->ins[i].op == IR_CONST) st->consts++; }
    st->vregs = f->cap_vreg; st->loops = f->nloops;
}
