/* a64_exec.c — AArch64 subset interpreter mirroring the instructions emitted by a64_emit.c / a64_compile_ir().
 * Covers: STP/LDP (x29,x30 prologue/epilogue), ADD/SUB imm & reg (32-bit), ADDS/SUBS (flags), AND/ANDS/ORR/EOR,
 * MOVZ/MOVK/MOVN, MADD/MUL, UDIV/SDIV, LSLV/LSRV/ASRV, LDR/STR W/X (+B/H), B/BL/B.cond, CSEL/CSINC(CSET), BR/BLR, RET, NOP.
 * The simulated address space is two regions: the guest register file (ctx, x0) and a private stack (SP).
 * Original project code (compat-runtime-dev, R10). No third-party code.
 */
#include "vgemu/compat/a64_exec.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#define VG_A64_CTX_BASE   0x10000000ull
#define VG_A64_CTX_SIZE   0x00100000ull
#define VG_A64_STACK_BASE 0x20000000ull
#define VG_A64_STACK_SIZE 0x00010000ull /* 64 KiB: frame_bytes is bounded (<4 KiB) by the compiler */
#define VG_A64_RET_SENTINEL 0xDEAD0000ull

typedef struct {
    uint64_t x[31];
    uint64_t sp;
    int n, z, c, v;
    uint32_t *gpr;
    uint8_t *stack;
    const A64GuestMem *gm; /* R12: guest memory for memory-operand blocks (NULL = none attached) */
    uint32_t bad_pc, bad_insn;
    const char *fault;
    uint64_t steps;
} A64Sim;

static const char *g_a64_last_fault = NULL;

static void sim_flags_nz(A64Sim *s, uint32_t res) {
    s->n = (res >> 31) & 1;
    s->z = res == 0;
}
static void sim_add_flags(A64Sim *s, uint32_t a, uint32_t b, uint32_t res, int sub) {
    sim_flags_nz(s, res);
    if (!sub) {
        s->c = ((uint64_t)a + (uint64_t)b) > 0xFFFFFFFFull;
        s->v = (((a ^ res) & (b ^ res)) >> 31) & 1;
    } else {
        s->c = a >= b;
        s->v = (((a ^ b) & (a ^ res)) >> 31) & 1;
    }
}
static int sim_cond(const A64Sim *s, int cond) {
    int r;
    switch (cond >> 1) {
    case 0: r = s->z; break;                       /* EQ/NE */
    case 1: r = s->c; break;                       /* CS/CC */
    case 2: r = s->n; break;                       /* MI/PL */
    case 3: r = s->v; break;                       /* VS/VC */
    case 4: r = s->c && !s->z; break;              /* HI/LS */
    case 5: r = (s->n == s->v); break;             /* GE/LT */
    case 6: r = !s->z && (s->n == s->v); break;    /* GT/LE */
    default: r = 1; break;                         /* AL/NV */
    }
    return (cond & 1) ? !r : r;
}

/* R12: guest memory region [A64_GUEST_BASE, A64_GUEST_BASE+4GiB) backed by the flat host guest space.
 * Permissions mirror the IA-32 interpreter (X86_PROT_*: bit0 read, bit1 write, bit2 exec). */
static int sim_guest_ok(const A64Sim *s, uint64_t addr, int size, int wr) {
    const A64GuestMem *g = s->gm;
    if (!g || !g->base || !g->committed || !g->prot || size <= 0) return 0;
    if (addr < A64_GUEST_BASE) return 0;
    uint64_t ga = addr - A64_GUEST_BASE;
    if (ga + (uint64_t)size > 0x100000000ull) return 0;
    uint32_t p0 = (uint32_t)(ga >> 12), p1 = (uint32_t)((ga + (uint64_t)size - 1) >> 12);
    if (p1 >= g->pages) return 0;
    for (uint32_t p = p0; p <= p1; p++) {
        if (!((g->committed[p >> 3] >> (p & 7)) & 1)) return 0;
        if (wr) { if (!(g->prot[p] & 2u)) return 0; }
        else if (!(g->prot[p] & (1u | 4u))) return 0;
    }
    return 1;
}
/* memory: ctx region <-> gpr[], stack region <-> host stack bytes, guest region <-> flat guest space */
static int sim_rd(A64Sim *s, uint64_t addr, int size, uint64_t *out) {
    uint64_t v = 0;
    if (addr >= VG_A64_CTX_BASE && addr + (uint64_t)size <= VG_A64_CTX_BASE + VG_A64_CTX_SIZE) {
        uint64_t off = addr - VG_A64_CTX_BASE;
        if ((off & 3u) != 0 || off + (uint64_t)size > 32) { s->fault = "ctx out of range"; return -1; }
        int idx = (int)(off >> 2);
        if (size == 4) v = s->gpr[idx];
        else if (size == 1) v = ((uint8_t *)s->gpr)[off];
        else if (size == 2) v = ((uint16_t *)s->gpr)[off >> 1];
        else v = ((uint64_t *)s->gpr)[off >> 3];
    } else if (addr >= VG_A64_STACK_BASE && addr + (uint64_t)size <= VG_A64_STACK_BASE + VG_A64_STACK_SIZE) {
        uint64_t off = addr - VG_A64_STACK_BASE;
        memcpy(&v, s->stack + off, (size_t)size);
    } else if (sim_guest_ok(s, addr, size, 0)) {
        memcpy(&v, s->gm->base + (addr - A64_GUEST_BASE), (size_t)size);
    } else { s->fault = "load address not mapped"; return -1; }
    *out = v; return 0;
}
static int sim_wr(A64Sim *s, uint64_t addr, int size, uint64_t val) {
    if (addr >= VG_A64_CTX_BASE && addr + (uint64_t)size <= VG_A64_CTX_BASE + VG_A64_CTX_SIZE) {
        uint64_t off = addr - VG_A64_CTX_BASE;
        if ((off & 3u) != 0 || off + (uint64_t)size > 32) { s->fault = "ctx out of range"; return -1; }
        if (size == 4) s->gpr[off >> 2] = (uint32_t)val;
        else if (size == 1) ((uint8_t *)s->gpr)[off] = (uint8_t)val;
        else if (size == 2) ((uint16_t *)s->gpr)[off >> 1] = (uint16_t)val;
        else ((uint64_t *)s->gpr)[off >> 3] = val;
    } else if (addr >= VG_A64_STACK_BASE && addr + (uint64_t)size <= VG_A64_STACK_BASE + VG_A64_STACK_SIZE) {
        uint64_t off = addr - VG_A64_STACK_BASE;
        memcpy(s->stack + off, &val, (size_t)size);
    } else if (sim_guest_ok(s, addr, size, 1)) {
        memcpy(s->gm->base + (addr - A64_GUEST_BASE), &val, (size_t)size);
    } else { s->fault = "store address not mapped"; return -1; }
    return 0;
}
/* register read with XZR/WZR semantics (31 -> 0) */
static inline uint64_t rreg(const A64Sim *s, int r) { return r == 31 ? 0 : s->x[r]; }
static inline uint64_t rregsp(const A64Sim *s, int r) { return r == 31 ? s->sp : s->x[r]; }

static int64_t sext(uint64_t v, int bits) { uint64_t m = 1ull << (bits - 1); return (int64_t)((v ^ m) - m); }

int a64_exec_run(const uint32_t *words, int nwords, uint32_t gpr[8], uint64_t max_steps, A64ExecResult *out) {
    return a64_exec_run_mem(words, nwords, gpr, NULL, max_steps, out);
}
int a64_exec_run_mem(const uint32_t *words, int nwords, uint32_t gpr[8], const A64GuestMem *gm, uint64_t max_steps, A64ExecResult *out) {
    A64Sim s; memset(&s, 0, sizeof(s));
    if (out) memset(out, 0, sizeof(*out));
    if (!words || nwords <= 0 || !gpr) { if (out) out->rc = -5; return -5; }
    if ((size_t)nwords > VG_A64_STACK_SIZE / 4) { if (out) out->rc = -5; return -5; }
    uint8_t *stack = (uint8_t *)calloc(1, VG_A64_STACK_SIZE); /* 64 KiB private stack per call (thread-safe, off the small iOS thread stacks) */
    if (!stack) { if (out) out->rc = -5; return -5; }
    s.gpr = gpr; s.stack = stack; s.gm = gm;
    s.x[0] = VG_A64_CTX_BASE; s.x[1] = gm ? A64_GUEST_BASE : 0; s.x[30] = VG_A64_RET_SENTINEL;
    s.sp = VG_A64_STACK_BASE + VG_A64_STACK_SIZE - 0x100; /* 16-byte aligned */
    if (max_steps == 0) max_steps = 50000000ull;
    int pc = 0, rc = 0;
    for (;;) {
        if (pc == (int)VG_A64_RET_SENTINEL) { rc = 0; break; }
        if (pc < 0 || pc >= nwords) { rc = -4; s.fault = "pc outside code"; break; }
        if (s.steps >= max_steps) { rc = -3; s.fault = "step budget"; s.bad_pc = (uint32_t)pc; break; }
        uint32_t w = words[pc]; int cur = pc; pc++;
        s.steps++;
        uint8_t sf = (uint8_t)(w >> 31);
        (void)sf;
        /* --- exact prologue/epilogue forms --- */
        if (w == 0xA9BF7BFDu) { /* stp x29,x30,[sp,#-16]! */
            s.sp -= 16;
            if (sim_wr(&s, s.sp, 8, s.x[29]) || sim_wr(&s, s.sp + 8, 8, s.x[30])) { rc = -2; s.bad_pc = (uint32_t)cur; break; }
            continue;
        }
        if (w == 0xA8C17BFDu) { /* ldp x29,x30,[sp],#16 */
            uint64_t a = 0, b = 0;
            if (sim_rd(&s, s.sp, 8, &a) || sim_rd(&s, s.sp + 8, 8, &b)) { rc = -2; s.bad_pc = (uint32_t)cur; break; }
            s.x[29] = a; s.x[30] = b; s.sp += 16;
            continue;
        }
        if ((w & 0xFF800000u) == 0x91000000u) { /* ADD Xd, Xn, #imm12 (64-bit) */
            int rd = w & 31, rn = (w >> 5) & 31; uint64_t imm = (w >> 10) & 0xFFF;
            uint64_t r = rregsp(&s, rn) + imm;
            if (rd == 31) s.sp = r; else s.x[rd] = r;
            continue;
        }
        if ((w & 0xFF800000u) == 0xD1000000u) { /* SUB Xd, Xn, #imm12 (64-bit) */
            int rd = w & 31, rn = (w >> 5) & 31; uint64_t imm = (w >> 10) & 0xFFF;
            uint64_t r = rregsp(&s, rn) - imm;
            if (rd == 31) s.sp = r; else s.x[rd] = r;
            continue;
        }
        if ((w & 0xFF000000u) == 0x11000000u) { /* ADD Wd, Wn, #imm12 */
            int rd = w & 31, rn = (w >> 5) & 31; uint32_t imm = (w >> 10) & 0xFFF;
            uint32_t r = (uint32_t)rreg(&s, rn) + imm;
            if (rd != 31) s.x[rd] = r;
            continue;
        }
        if ((w & 0xFF000000u) == 0x51000000u) { /* SUB Wd, Wn, #imm12 */
            int rd = w & 31, rn = (w >> 5) & 31; uint32_t imm = (w >> 10) & 0xFFF;
            uint32_t r = (uint32_t)rreg(&s, rn) - imm;
            if (rd != 31) s.x[rd] = r;
            continue;
        }
        if ((w & 0xFF800000u) == 0x31000000u) { /* ADDS Wd, Wn, #imm12 */
            int rd = w & 31, rn = (w >> 5) & 31; uint32_t imm = (w >> 10) & 0xFFF;
            uint32_t a = (uint32_t)rreg(&s, rn), r = a + imm;
            if (rd != 31) s.x[rd] = r;
            sim_add_flags(&s, a, imm, r, 0);
            continue;
        }
        if ((w & 0xFF800000u) == 0x71000000u) { /* SUBS Wd, Wn, #imm12 (CMP imm when Wd = WZR) */
            int rd = w & 31, rn = (w >> 5) & 31; uint32_t imm = (w >> 10) & 0xFFF;
            uint32_t a = (uint32_t)rreg(&s, rn), r = a - imm;
            if (rd != 31) s.x[rd] = r;
            sim_add_flags(&s, a, imm, r, 1);
            continue;
        }
        if ((w & 0xFF800000u) == 0x52800000u || (w & 0xFF800000u) == 0x72800000u || (w & 0xFF800000u) == 0x12800000u) {
            int rd = w & 31; uint32_t imm16 = (w >> 5) & 0xFFFF; int hw = (w >> 21) & 3; uint32_t v;
            uint32_t opc = w & 0xFF800000u;
            if (opc == 0x52800000u) v = imm16 << (hw * 16);
            else if (opc == 0x72800000u) { v = (uint32_t)s.x[rd]; v = (v & ~(0xFFFFu << (hw * 16))) | (imm16 << (hw * 16)); }
            else v = ~(imm16 << (hw * 16));
            if (rd != 31) s.x[rd] = v;
            continue;
        }
        if ((w & 0x7FE08000u) == 0x0B000000u || (w & 0x7FE08000u) == 0x4B000000u) { /* ADD/SUB Wd,Wn,Wm */
            int rd = w & 31, rn = (w >> 5) & 31, rm = (w >> 16) & 31;
            uint32_t a = (uint32_t)rreg(&s, rn), b = (uint32_t)rreg(&s, rm);
            uint32_t r = ((w & 0x7FE08000u) == 0x0B000000u) ? a + b : a - b;
            if (rd != 31) s.x[rd] = r;
            continue;
        }
        if ((w & 0x7FE08000u) == 0x2B000000u || (w & 0x7FE08000u) == 0x6B000000u) { /* ADDS/SUBS Wd,Wn,Wm */
            int rd = w & 31, rn = (w >> 5) & 31, rm = (w >> 16) & 31;
            uint32_t a = (uint32_t)rreg(&s, rn), b = (uint32_t)rreg(&s, rm);
            int sub = ((w & 0x7FE08000u) == 0x6B000000u);
            uint32_t r = sub ? a - b : a + b;
            if (rd != 31) s.x[rd] = r;
            sim_add_flags(&s, a, b, r, sub);
            continue;
        }
        if ((w & 0x7FE08000u) == 0x0A000000u || (w & 0x7FE08000u) == 0x6A000000u || (w & 0x7FE08000u) == 0x2A000000u || (w & 0x7FE08000u) == 0x4A000000u) {
            int rd = w & 31, rn = (w >> 5) & 31, rm = (w >> 16) & 31;
            uint32_t a = (uint32_t)rreg(&s, rn), b = (uint32_t)rreg(&s, rm), r;
            uint32_t op = w & 0x7FE08000u;
            if (op == 0x0A000000u || op == 0x6A000000u) r = a & b;
            else if (op == 0x2A000000u) r = a | b;
            else r = a ^ b;
            if (rd != 31) s.x[rd] = r;
            if (op == 0x6A000000u) { sim_flags_nz(&s, r); s.c = 0; s.v = 0; }
            continue;
        }
        if ((w & 0xFFE00000u) == 0x1B000000u && ((w >> 15) & 1) == 0) { /* MADD/MUL Wd,Wn,Wm,Wa (bit15=0: MADD) */
            int rd = w & 31, rn = (w >> 5) & 31, rm = (w >> 16) & 31, ra = (w >> 10) & 31;
            uint32_t r = (uint32_t)rreg(&s, rn) * (uint32_t)rreg(&s, rm) + (uint32_t)rreg(&s, ra);
            if (rd != 31) s.x[rd] = r;
            continue;
        }
        if ((w & 0xFFE00000u) == 0x1AC00000u) { /* UDIV/SDIV/LSLV/LSRV/ASRV Wd,Wn,Wm */
            int rd = w & 31, rn = (w >> 5) & 31, rm = (w >> 16) & 31;
            uint32_t a = (uint32_t)rreg(&s, rn), b = (uint32_t)rreg(&s, rm), r = 0;
            switch ((w >> 10) & 0x3F) {
            case 0x02: r = b ? a / b : 0; break;                       /* UDIV */
            case 0x03: r = b ? (uint32_t)((int32_t)a / (int32_t)b) : 0; break; /* SDIV */
            case 0x08: r = a << (b & 31); break;                       /* LSLV */
            case 0x09: r = a >> (b & 31); break;                       /* LSRV */
            case 0x0A: r = (uint32_t)((int32_t)a >> (b & 31)); break;  /* ASRV */
            case 0x0B: { uint32_t sh = b & 31u; r = sh ? ((a >> sh) | (a << (32u - sh))) : a; break; } /* RORV */
            default: s.fault = "dp2 opcode not emitted"; rc = -1; s.bad_pc = (uint32_t)cur; s.bad_insn = w; break;
            }
            if (rc) break;
            if (rd != 31) s.x[rd] = r;
            continue;
        }
        /* --- R12: high multiply, bitfield extend, register-offset guest memory --- */
        if ((w & 0xFFE0FC00u) == 0x9BC00000u) { /* UMULH Wd,Wn,Wm */
            int rd = w & 31, rn = (w >> 5) & 31, rm = (w >> 16) & 31;
            uint64_t r = ((uint64_t)(uint32_t)rreg(&s, rn) * (uint64_t)(uint32_t)rreg(&s, rm)) >> 32;
            if (rd != 31) s.x[rd] = (uint32_t)r; continue;
        }
        if ((w & 0xFFE0FC00u) == 0x9B400000u) { /* SMULH Wd,Wn,Wm */
            int rd = w & 31, rn = (w >> 5) & 31, rm = (w >> 16) & 31;
            int64_t p = (int64_t)(int32_t)(uint32_t)rreg(&s, rn) * (int64_t)(int32_t)(uint32_t)rreg(&s, rm);
            if (rd != 31) s.x[rd] = (uint32_t)((uint64_t)p >> 32); continue;
        }
        if ((w & 0xFFC00000u) == 0x53000000u || (w & 0xFFC00000u) == 0x13000000u) { /* UBFM / SBFM (immr==0, imms<31) */
            int rd = w & 31, rn = (w >> 5) & 31, immr = (w >> 16) & 0x3F, imms = (w >> 10) & 0x3F;
            int sg = ((w & 0xFFC00000u) == 0x13000000u);
            uint32_t src = (uint32_t)rreg(&s, rn), r = 0;
            if (immr != 0 || imms >= 31) { s.fault = "bitfield form not emitted"; rc = -1; s.bad_pc = (uint32_t)cur; s.bad_insn = w; break; }
            int width = imms + 1;
            if (sg) { int sh = 32 - width; r = (uint32_t)(((int32_t)src << sh) >> sh); }
            else r = src & ((1u << width) - 1u);
            if (rd != 31) s.x[rd] = r; continue;
        }
        if ((w & 0xFFE06C00u) == 0xB8604800u || (w & 0xFFE06C00u) == 0xB8204800u || (w & 0xFFE06C00u) == 0x38604800u || (w & 0xFFE06C00u) == 0x38204800u || (w & 0xFFE06C00u) == 0x78604800u || (w & 0xFFE06C00u) == 0x78204800u) {
            /* LDR/STR {W,B,H} Wt,[Xn,Wm,UXTW] (guest memory: base register + zero-extended 32-bit index) */
            int rt = w & 31, rn = (w >> 5) & 31, rm = (w >> 16) & 31; uint32_t m = w & 0xFFE06C00u;
            uint64_t addr = rregsp(&s, rn) + (uint64_t)(uint32_t)rreg(&s, rm);
            int sz = (m == 0x38604800u || m == 0x38204800u) ? 1 : (m == 0x78604800u || m == 0x78204800u) ? 2 : 4;
            int load = (m == 0xB8604800u || m == 0x38604800u || m == 0x78604800u);
            if (load) { uint64_t v = 0; if (sim_rd(&s, addr, sz, &v)) { rc = -2; s.bad_pc = (uint32_t)cur; break; } if (rt != 31) s.x[rt] = sz == 4 ? (uint32_t)v : (sz == 2 ? (v & 0xFFFFu) : (v & 0xFFu)); }
            else { if (sim_wr(&s, addr, sz, (uint32_t)rreg(&s, rt))) { rc = -2; s.bad_pc = (uint32_t)cur; break; } }
            continue;
        }
        if ((w & 0xFFC00000u) == 0xB9400000u || (w & 0xFFC00000u) == 0xB9000000u) { /* LDR/STR Wt,[Xn,#off] */
            int rt = w & 31, rn = (w >> 5) & 31; uint64_t addr = rregsp(&s, rn) + (uint64_t)(((w >> 10) & 0xFFF) << 2);
            if ((w & 0xFFC00000u) == 0xB9400000u) { uint64_t v = 0; if (sim_rd(&s, addr, 4, &v)) { rc = -2; s.bad_pc = (uint32_t)cur; break; } if (rt != 31) s.x[rt] = (uint32_t)v; }
            else { if (sim_wr(&s, addr, 4, (uint32_t)rreg(&s, rt))) { rc = -2; s.bad_pc = (uint32_t)cur; break; } }
            continue;
        }
        if ((w & 0xFFC00000u) == 0xF9400000u || (w & 0xFFC00000u) == 0xF9000000u) { /* LDR/STR Xt,[Xn,#off] */
            int rt = w & 31, rn = (w >> 5) & 31; uint64_t addr = rregsp(&s, rn) + (uint64_t)(((w >> 10) & 0xFFF) << 3);
            if ((w & 0xFFC00000u) == 0xF9400000u) { uint64_t v = 0; if (sim_rd(&s, addr, 8, &v)) { rc = -2; s.bad_pc = (uint32_t)cur; break; } if (rt != 31) s.x[rt] = v; }
            else { if (sim_wr(&s, addr, 8, rreg(&s, rt))) { rc = -2; s.bad_pc = (uint32_t)cur; break; } }
            continue;
        }
        if ((w & 0xFFC00000u) == 0x39400000u || (w & 0xFFC00000u) == 0x39000000u) { /* LDRB/STRB */
            int rt = w & 31, rn = (w >> 5) & 31; uint64_t addr = rregsp(&s, rn) + (uint64_t)((w >> 10) & 0xFFF);
            if ((w & 0xFFC00000u) == 0x39400000u) { uint64_t v = 0; if (sim_rd(&s, addr, 1, &v)) { rc = -2; s.bad_pc = (uint32_t)cur; break; } if (rt != 31) s.x[rt] = v & 0xFF; }
            else { if (sim_wr(&s, addr, 1, rreg(&s, rt) & 0xFF)) { rc = -2; s.bad_pc = (uint32_t)cur; break; } }
            continue;
        }
        if ((w & 0xFFC00000u) == 0x79400000u || (w & 0xFFC00000u) == 0x79000000u) { /* LDRH/STRH */
            int rt = w & 31, rn = (w >> 5) & 31; uint64_t addr = rregsp(&s, rn) + (uint64_t)(((w >> 10) & 0xFFF) << 1);
            if ((w & 0xFFC00000u) == 0x79400000u) { uint64_t v = 0; if (sim_rd(&s, addr, 2, &v)) { rc = -2; s.bad_pc = (uint32_t)cur; break; } if (rt != 31) s.x[rt] = v & 0xFFFF; }
            else { if (sim_wr(&s, addr, 2, rreg(&s, rt) & 0xFFFF)) { rc = -2; s.bad_pc = (uint32_t)cur; break; } }
            continue;
        }
        if ((w & 0x7FE00C00u) == 0x1A800000u) { /* CSEL (op=0) / CSINC (op=1, used by CSET) */
            int rd = w & 31, rn = (w >> 5) & 31, rm = (w >> 16) & 31, cond = (w >> 12) & 0xF; int inc = ((w >> 10) & 3) == 1;
            int take = sim_cond(&s, cond);
            uint32_t r = take ? (uint32_t)rreg(&s, rn) : (uint32_t)rreg(&s, rm) + (uint32_t)inc;
            if (rd != 31) s.x[rd] = r;
            continue;
        }
        if ((w & 0xFC000000u) == 0x14000000u) { /* B */
            pc = cur + (int)sext(w & 0x03FFFFFFu, 26); continue;
        }
        if ((w & 0xFC000000u) == 0x94000000u) { /* BL */
            s.x[30] = (uint64_t)((uint32_t)(cur + 1) * 4u); pc = cur + (int)sext(w & 0x03FFFFFFu, 26); continue;
        }
        if ((w & 0xFF000010u) == 0x54000000u) { /* B.cond */
            int cond = w & 0xF; int64_t off = sext((w >> 5) & 0x7FFFFu, 19);
            if (sim_cond(&s, cond)) pc = cur + (int)off;
            continue;
        }
        if ((w & 0xFFFFFC1Fu) == 0xD61F0000u) { /* BR */
            uint64_t t = rreg(&s, (int)((w >> 5) & 31)); pc = (int)t; continue;
        }
        if ((w & 0xFFFFFC1Fu) == 0xD63F0000u) { /* BLR */
            uint64_t t = rreg(&s, (int)((w >> 5) & 31)); s.x[30] = (uint64_t)((uint32_t)(cur + 1) * 4u); pc = (int)t; continue;
        }
        if ((w & 0xFFFFFC1Fu) == 0xD65F0000u) { /* RET */
            uint64_t t = rreg(&s, (int)((w >> 5) & 31));
            if (t == VG_A64_RET_SENTINEL) { rc = 0; break; }
            if ((t & 3u) == 0 && t < (uint64_t)nwords * 4u) { pc = (int)(t / 4u); continue; }
            rc = -4; s.fault = "ret to non-code address"; s.bad_pc = (uint32_t)cur; break;
        }
        if (w == 0xD503201Fu) continue; /* NOP */
        rc = -1; s.fault = "unsupported a64 word"; s.bad_pc = (uint32_t)cur; s.bad_insn = w; break;
    }
    free(stack);
    g_a64_last_fault = s.fault;
    if (out) {
        out->rc = rc; out->steps = s.steps; out->x0 = (uint32_t)s.x[0];
        out->nzcv = (uint32_t)((s.n << 3) | (s.z << 2) | (s.c << 1) | s.v);
        out->bad_pc = s.bad_pc; out->bad_insn = s.bad_insn;
    }
    return rc;
}

int a64_exec_native_available(void) {
#if defined(__aarch64__) || defined(_M_ARM64)
    return 1;
#else
    return 0;
#endif
}
const char *a64_host_arch_name(void) {
#if defined(__aarch64__) || defined(_M_ARM64)
    return "arm64";
#elif defined(__x86_64__) || defined(_M_X64)
    return "x86_64";
#elif defined(__i386__) || defined(_M_IX86)
    return "x86";
#else
    return "other";
#endif
}
const char *a64_exec_rc_name(int rc) {
    switch (rc) { case 0: return "ok"; case -1: return "bad-insn"; case -2: return "mem-fault"; case -3: return "budget"; case -4: return "bad-ret"; case -5: return "bad-args"; default: return "error"; }
}
const char *a64_exec_last_fault_op(void) { return g_a64_last_fault; }
