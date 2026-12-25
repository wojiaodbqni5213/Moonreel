/* a64_emit.c — AArch64 encoders + stack-slot IR→A64 compiler (JIT skeleton). C99. */
#include "vgemu/compat/a64_emit.h"
#include <string.h>

uint32_t e_add_reg(int rd, int rn, int rm) { return 0x0B000000u | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31); }
uint32_t e_sub_reg(int rd, int rn, int rm) { return 0x4B000000u | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31); }
uint32_t e_adds_reg(int rd, int rn, int rm) { return 0x2B000000u | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31); }
uint32_t e_subs_reg(int rd, int rn, int rm) { return 0x6B000000u | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31); }
uint32_t e_and_reg(int rd, int rn, int rm) { return 0x0A000000u | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31); }
uint32_t e_ands_reg(int rd, int rn, int rm) { return 0x6A000000u | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31); }
uint32_t e_orr_reg(int rd, int rn, int rm) { return 0x2A000000u | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31); }
uint32_t e_eor_reg(int rd, int rn, int rm) { return 0x4A000000u | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31); }
uint32_t e_add_imm(int rd, int rn, uint32_t imm12) { return 0x11000000u | ((imm12 & 0xFFFu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31); }
uint32_t e_sub_imm(int rd, int rn, uint32_t imm12) { return 0x51000000u | ((imm12 & 0xFFFu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31); }
uint32_t e_add_imm64(int rd, int rn, uint32_t imm12) { return 0x91000000u | ((imm12 & 0xFFFu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31); }
uint32_t e_sub_imm64(int rd, int rn, uint32_t imm12) { return 0xD1000000u | ((imm12 & 0xFFFu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31); }
uint32_t e_movz(int rd, uint32_t imm16, int shift) { return 0x52800000u | (((uint32_t)(shift / 16) & 3u) << 21) | ((imm16 & 0xFFFFu) << 5) | (uint32_t)(rd & 31); }
uint32_t e_movk(int rd, uint32_t imm16, int shift) { return 0x72800000u | (((uint32_t)(shift / 16) & 3u) << 21) | ((imm16 & 0xFFFFu) << 5) | (uint32_t)(rd & 31); }
uint32_t e_movn(int rd, uint32_t imm16, int shift) { return 0x12800000u | (((uint32_t)(shift / 16) & 3u) << 21) | ((imm16 & 0xFFFFu) << 5) | (uint32_t)(rd & 31); }
uint32_t e_mov_reg(int rd, int rm) { return e_orr_reg(rd, 31, rm); }
static uint32_t e_mov_x(int rd, int rm) { return 0xAA0003E0u | ((uint32_t)(rm & 31) << 16) | (uint32_t)(rd & 31); }
int e_load_imm32(uint32_t *out, int rd, uint32_t imm) {
    int n = 0; out[n++] = e_movz(rd, imm & 0xFFFFu, 0);
    if (imm & 0xFFFF0000u) { out[n++] = e_movk(rd, (imm >> 16) & 0xFFFFu, 16); }
    return n;
}
uint32_t e_cmp_reg(int rn, int rm) { return e_subs_reg(31, rn, rm); }
uint32_t e_cmp_imm(int rn, uint32_t imm12) { return 0x71000000u | ((imm12 & 0xFFFu) << 10) | ((uint32_t)(rn & 31) << 5) | 31u; }
uint32_t e_adds_imm(int rd, int rn, uint32_t imm12) { return 0x31000000u | ((imm12 & 0xFFFu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31); }
uint32_t e_subs_imm(int rd, int rn, uint32_t imm12) { return 0x71000000u | ((imm12 & 0xFFFu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31); }
uint32_t e_udiv(int rd, int rn, int rm) { return 0x1AC00800u | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31); }
uint32_t e_sdiv(int rd, int rn, int rm) { return 0x1AC00C00u | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31); }
uint32_t e_lslv(int rd, int rn, int rm) { return 0x1AC02000u | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31); }
uint32_t e_lsrv(int rd, int rn, int rm) { return 0x1AC02400u | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31); }
uint32_t e_asrv(int rd, int rn, int rm) { return 0x1AC02800u | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31); }
uint32_t e_madd(int rd, int rn, int rm, int ra) { return 0x1B000000u | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(ra & 31) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31); }
uint32_t e_mul(int rd, int rn, int rm) { return e_madd(rd, rn, rm, 31); }
uint32_t e_ldr_w(int rt, int rn, uint32_t off) { return 0xB9400000u | (((off >> 2) & 0xFFFu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31); }
uint32_t e_str_w(int rt, int rn, uint32_t off) { return 0xB9000000u | (((off >> 2) & 0xFFFu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31); }
uint32_t e_ldr_x(int rt, int rn, uint32_t off) { return 0xF9400000u | (((off >> 3) & 0xFFFu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31); }
uint32_t e_str_x(int rt, int rn, uint32_t off) { return 0xF9000000u | (((off >> 3) & 0xFFFu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31); }
uint32_t e_ldrb_w(int rt, int rn, uint32_t off) { return 0x39400000u | ((off & 0xFFFu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31); }
uint32_t e_strb_w(int rt, int rn, uint32_t off) { return 0x39000000u | ((off & 0xFFFu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31); }
uint32_t e_ldrh_w(int rt, int rn, uint32_t off) { return 0x79400000u | (((off >> 1) & 0xFFFu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31); }
uint32_t e_strh_w(int rt, int rn, uint32_t off) { return 0x79000000u | (((off >> 1) & 0xFFFu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31); }
uint32_t e_b(int64_t imm) { return 0x14000000u | ((uint32_t)imm & 0x03FFFFFFu); }
uint32_t e_bl(int64_t imm) { return 0x94000000u | ((uint32_t)imm & 0x03FFFFFFu); }
uint32_t e_bcond(int cond, int64_t imm) { return 0x54000000u | (((uint32_t)imm & 0x7FFFFu) << 5) | ((uint32_t)cond & 0xFu); }
uint32_t e_csel(int rd, int rn, int rm, int cond) { return 0x1A800000u | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(cond & 15) << 12) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31); }
uint32_t e_cset(int rd, int cond) { return 0x1A800400u | (31u << 16) | (((uint32_t)(cond ^ 1) & 15u) << 12) | (31u << 5) | (uint32_t)(rd & 31); }
uint32_t e_ret(void) { return 0xD65F03C0u; }
uint32_t e_nop(void) { return 0xD503201Fu; }
uint32_t e_br(int rm) { return 0xD61F0000u | ((uint32_t)(rm & 31) << 5); }
uint32_t e_blr(int rm) { return 0xD63F0000u | ((uint32_t)(rm & 31) << 5); }
uint32_t e_stp_x29_x30_pre(void) { return 0xA9BF7BFDu; }
uint32_t e_ldp_x29_x30_post(void) { return 0xA8C17BFDu; }
uint32_t e_mov_x29_sp(void) { return 0x910003FDu; }
uint32_t e_mov_sp_x29(void) { return 0x910003BFu; }
int a64_ir_cond(int cc) {
    switch (cc) { case IRCC_E: return A64_EQ; case IRCC_NE: return A64_NE; case IRCC_B: return A64_LO; case IRCC_AE: return A64_HS;
    case IRCC_BE: return A64_LS; case IRCC_A: return A64_HI; case IRCC_L: return A64_LT; case IRCC_GE: return A64_GE;
    case IRCC_LE: return A64_LE; case IRCC_G: return A64_GT; case IRCC_S: return A64_MI; case IRCC_NS: return A64_PL; default: return A64_EQ; }
}

/* ---------------- IR -> A64 (stack-slot backend) ---------------- */
typedef struct { int word_idx, label, is_cond, cond, is_ret; } Patch;
static void put(A64Code *c, uint32_t w) { if (c->n < 4096) c->words[c->n++] = w; else c->overflow = 1; }
static void ldr_v(A64Code *c, int wreg, int v) { put(c, e_ldr_w(wreg, 31, (uint32_t)v * 4)); }
static void str_v(A64Code *c, int wreg, int v) { put(c, e_str_w(wreg, 31, (uint32_t)v * 4)); }
static void imm_w(A64Code *c, int wreg, uint32_t imm) { uint32_t t[4]; int k = e_load_imm32(t, wreg, imm); for (int i = 0; i < k; i++) put(c, t[i]); }
static void load_op2(A64Code *c, const IrInsn *x) { if (x->src2 >= 0) ldr_v(c, 1, x->src2); else imm_w(c, 1, (uint32_t)x->imm); }

int a64_compile_ir(const IrFunc *f, A64Code *c) {
    memset(c, 0, sizeof(*c));
    int nv = f->cap_vreg ? f->cap_vreg : 8; if (nv > 512) nv = 512;
    c->vreg_slots = nv; c->frame_bytes = (nv * 4 + 16 + 15) & ~15; c->nlabels = f->nlabels;
    for (int i = 0; i < IR_MAX_LABEL; i++) c->label_pos[i] = -1;
    if (c->frame_bytes > 4095) { c->unsupported_ir = 1; return -1; }
    uint32_t ctx_off = (uint32_t)(nv * 4 + 8) & ~7u;
    uint32_t scratch_off = (uint32_t)nv * 4u; /* spare 4-byte slot inside the frame: pre-INC/DEC value for exact flag replay */
    Patch patches[256]; int np = 0;
    put(c, e_stp_x29_x30_pre()); put(c, e_mov_x29_sp()); put(c, e_sub_imm64(31, 31, (uint32_t)c->frame_bytes));
    put(c, e_str_x(0, 31, ctx_off));
    put(c, e_ldr_x(1, 31, ctx_off));
    for (int i = 0; i < 8; i++) { put(c, e_ldr_w(0, 1, (uint32_t)i * 4)); put(c, e_str_w(0, 31, (uint32_t)i * 4)); }
    int last_flag = -1; /* IR index of last flag producer */
    int label_since_flag = 0; /* a label between the flag producer and JCC may merge paths: not flag-exact */
    for (int i = 0; i < f->n; i++) {
        const IrInsn *x = &f->ins[i]; if (x->dead || x->op == IR_NOP) continue;
        switch (x->op) {
        case IR_LABEL: if (x->target < IR_MAX_LABEL) c->label_pos[x->target] = c->n; label_since_flag = 1; break;
        case IR_CONST: imm_w(c, 2, (uint32_t)x->imm); str_v(c, 2, x->dst); break;
        case IR_MOV: ldr_v(c, 0, x->src1); str_v(c, 0, x->dst); break;
        case IR_PHI: ldr_v(c, 0, x->src1); str_v(c, 0, x->dst); break; /* R10: loop-header entry copy (mutable register slot) */
        case IR_INC: ldr_v(c, 0, x->src1); put(c, e_str_w(0, 31, scratch_off)); put(c, e_add_imm(2, 0, 1)); str_v(c, 2, x->dst); last_flag = i; label_since_flag = 0; break;
        case IR_DEC: ldr_v(c, 0, x->src1); put(c, e_str_w(0, 31, scratch_off)); put(c, e_sub_imm(2, 0, 1)); str_v(c, 2, x->dst); last_flag = i; label_since_flag = 0; break;
        case IR_CMP: ldr_v(c, 0, x->src1); load_op2(c, x); put(c, e_cmp_reg(0, 1)); last_flag = i; label_since_flag = 0; break;
        case IR_TEST: ldr_v(c, 0, x->src1); load_op2(c, x); put(c, e_ands_reg(2, 0, 1)); last_flag = i; label_since_flag = 0; break;
        case IR_ADD: case IR_SUB: case IR_AND: case IR_OR: case IR_XOR: case IR_MUL: case IR_SHL: case IR_SHR: case IR_SAR: {
            ldr_v(c, 0, x->src1); load_op2(c, x); uint32_t w = 0;
            switch (x->op) { case IR_ADD: w = e_add_reg(2, 0, 1); break; case IR_SUB: w = e_sub_reg(2, 0, 1); break; case IR_AND: w = e_and_reg(2, 0, 1); break;
                case IR_OR: w = e_orr_reg(2, 0, 1); break; case IR_XOR: w = e_eor_reg(2, 0, 1); break; case IR_MUL: w = e_mul(2, 0, 1); break;
                case IR_SHL: w = e_lslv(2, 0, 1); break; case IR_SHR: w = e_lsrv(2, 0, 1); break; default: w = e_asrv(2, 0, 1); break; }
            put(c, w); str_v(c, 2, x->dst); last_flag = i; label_since_flag = 0; break; }
        case IR_JMP: patches[np].word_idx = c->n; patches[np].label = (int)x->target; patches[np].is_cond = 0; patches[np].is_ret = 0; np++; put(c, 0); break;
        case IR_RET: patches[np].word_idx = c->n; patches[np].label = -1; patches[np].is_cond = 0; patches[np].is_ret = 1; np++; put(c, 0); break;
        case IR_JCC: {
            /* R10: replay the x86 flag producer before b.cond; only flag-exact producers are accepted. */
            if (i > 0 && last_flag >= 0 && !label_since_flag) { const IrInsn *fl = &f->ins[last_flag];
                if (fl->op == IR_CMP) { ldr_v(c, 0, fl->src1); load_op2(c, fl); put(c, e_cmp_reg(0, 1)); }
                else if (fl->op == IR_TEST) { ldr_v(c, 0, fl->src1); load_op2(c, fl); put(c, e_ands_reg(2, 0, 1)); }
                else if (fl->op == IR_INC) { put(c, e_ldr_w(0, 31, scratch_off)); put(c, e_adds_imm(2, 0, 1)); if (x->cc == IRCC_B || x->cc == IRCC_AE || x->cc == IRCC_BE || x->cc == IRCC_A) c->unsupported_ir = 1; }
                else if (fl->op == IR_DEC) { put(c, e_ldr_w(0, 31, scratch_off)); put(c, e_subs_imm(2, 0, 1)); if (x->cc == IRCC_B || x->cc == IRCC_AE || x->cc == IRCC_BE || x->cc == IRCC_A) c->unsupported_ir = 1; }
                else if (fl->op == IR_ADD) { ldr_v(c, 0, fl->src1); load_op2(c, fl); put(c, e_adds_reg(2, 0, 1)); }
                else if (fl->op == IR_SUB) { ldr_v(c, 0, fl->src1); load_op2(c, fl); put(c, e_subs_reg(2, 0, 1)); }
                else if (fl->op == IR_AND) { ldr_v(c, 0, fl->src1); load_op2(c, fl); put(c, e_ands_reg(2, 0, 1)); }
                else if (fl->op == IR_OR) { ldr_v(c, 0, fl->src1); load_op2(c, fl); put(c, e_orr_reg(2, 0, 1)); put(c, e_ands_reg(2, 2, 2)); }
                else if (fl->op == IR_XOR) { ldr_v(c, 0, fl->src1); load_op2(c, fl); put(c, e_eor_reg(2, 0, 1)); put(c, e_ands_reg(2, 2, 2)); }
                else c->unsupported_ir = 1; /* MUL/SHL/SHR/SAR flag semantics not modelled: tier falls back to interpreter */
            } else c->unsupported_ir = 1;
            patches[np].word_idx = c->n; patches[np].label = (int)x->target; patches[np].is_cond = 1; patches[np].cond = a64_ir_cond(x->cc); patches[np].is_ret = 0; np++; put(c, 0); break; }
        default: c->unsupported_ir = 1; break;
        }
        if (np >= 256) { c->overflow = 1; break; }
    }
    int epilogue = c->n;
    put(c, e_ldr_x(1, 31, ctx_off));
    for (int i = 0; i < 8; i++) { int fv = (f->final_reg[i] >= 0 && f->final_reg[i] < nv) ? f->final_reg[i] : i; put(c, e_ldr_w(0, 31, (uint32_t)fv * 4)); put(c, e_str_w(0, 1, (uint32_t)i * 4)); }
    { int fe = (f->final_reg[0] >= 0 && f->final_reg[0] < nv) ? f->final_reg[0] : 0; put(c, e_ldr_w(0, 31, (uint32_t)fe * 4)); } /* return eax */
    put(c, e_mov_sp_x29()); put(c, e_ldp_x29_x30_post()); put(c, e_ret());
    for (int k = 0; k < np; k++) {
        int tgt = patches[k].is_ret ? epilogue : (patches[k].label >= 0 && patches[k].label < IR_MAX_LABEL ? c->label_pos[patches[k].label] : -1);
        if (tgt < 0) { c->patch_fail = 1; continue; }
        int64_t off = (int64_t)tgt - (int64_t)patches[k].word_idx;
        c->words[patches[k].word_idx] = patches[k].is_cond ? e_bcond(patches[k].cond, off) : e_b(off);
    }
    return c->n;
}

const char *a64_word_family(uint32_t w) {
    if (w == e_ret()) return "ret";
    if (w == e_nop()) return "nop";
    if (w == e_stp_x29_x30_pre()) return "stp.pre";
    if (w == e_ldp_x29_x30_post()) return "ldp.post";
    if (w == e_mov_x29_sp()) return "mov.x29.sp";
    if (w == e_mov_sp_x29()) return "mov.sp.x29";
    uint32_t top = w & 0xFF000000u;
    if ((w & 0xFF800000u) == 0x52800000u || (w & 0xFF800000u) == 0x72800000u || (w & 0xFF800000u) == 0x12800000u) return "movz/movk/movn";
    if ((w & 0x7F000000u) == 0x11000000u) return "add/sub imm";
    if ((w & 0x7F000000u) == 0x51000000u) return "add/sub imm";
    if ((w & 0x7F000000u) == 0x31000000u) return "adds/subs imm";
    if ((w & 0x7F000000u) == 0x71000000u) return "adds/subs imm";
    if ((w & 0x7F000000u) == 0x11000000u) return "add/sub imm";
    if ((w & 0x7FE08000u) == 0x0B000000u) return "add/sub reg";
    if ((w & 0x7FE08000u) == 0x4B000000u) return "add/sub reg";
    if ((w & 0x7FE08000u) == 0x2B000000u) return "adds/subs reg";
    if ((w & 0x7FE08000u) == 0x6B000000u) return "adds/subs reg";
    if ((w & 0x7FE08000u) == 0x0A000000u) return "logic reg";
    if ((w & 0x7FE08000u) == 0x6A000000u) return "logic reg";
    if ((w & 0x7FE08000u) == 0x2A000000u) return "logic reg";
    if ((w & 0x7FE08000u) == 0x4A000000u) return "logic reg";
    if ((w & 0x7FE0FC00u) == 0x1B000000u) return "madd/mul";
    if ((w & 0x7FE0FC00u) == 0x1AC00000u) return "dp2 (udiv/sdiv/shift)";
    if ((w & 0xFFC00000u) == 0xB9400000u) return "ldr w";
    if ((w & 0xFFC00000u) == 0xB9000000u) return "str w";
    if ((w & 0xFFC00000u) == 0xF9400000u) return "ldr x";
    if ((w & 0xFFC00000u) == 0xF9000000u) return "str x";
    if ((w & 0xFF000010u) == 0x54000000u) return "b.cond";
    if ((w & 0xFC000000u) == 0x14000000u) return "b";
    if ((w & 0xFF000000u) == 0xAA000000u && (w & 0x001F0000u) == 0) return "mov x";
    (void)top; return "unknown";
}
int a64_word_known(uint32_t w) { return strcmp(a64_word_family(w), "unknown") != 0; }
