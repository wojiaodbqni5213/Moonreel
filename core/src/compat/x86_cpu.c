/* x86_cpu.c — IA-32 interpreter core: state, memory access, flags, run loop, thunks. C99. */
#include "vgemu/compat/x86_32.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CF_BIT 0x0001u
#define PF_BIT 0x0004u
#define AF_BIT 0x0010u
#define ZF_BIT 0x0040u
#define SF_BIT 0x0080u
#define DF_BIT 0x0400u
#define OF_BIT 0x0800u

#define REG_EAX 0
#define REG_ECX 1
#define REG_EDX 2
#define REG_EBX 3
#define REG_ESP 4
#define REG_EBP 5
#define REG_ESI 6
#define REG_EDI 7

/* ------------------------------------------------------------------ */
/* memory access with fault accounting                                 */
/* ------------------------------------------------------------------ */
static int mem_ok(X86Cpu *c, uint32_t addr, uint32_t n, int wr) {
    X86Mem *m = c->mem;
    if (!m || !m->reservation_ok) return 0;
    if ((uint64_t)addr + n > X86_ADDR_LIMIT) return 0;
    uint32_t p0 = addr >> 12, p1 = (uint32_t)(((uint64_t)addr + n - 1) >> 12);
    for (uint32_t p = p0; p <= p1; p++) {
        if (!((m->committed[p >> 3] >> (p & 7)) & 1)) {
            if (!c->fault_kind) { c->fault_kind = X86_FAULT_UNMAPPED; c->fault_addr = addr; c->fault_eip = c->eip; }
            return 0;
        }
        if (wr && !(m->prot[p] & X86_PROT_WRITE)) {
            if (!c->fault_kind) { c->fault_kind = X86_FAULT_PROT; c->fault_addr = addr; c->fault_eip = c->eip; }
            return 0;
        }
        if (!wr && !(m->prot[p] & X86_PROT_READ)) {
            /* execute-only pages are not used here; treat as readable if EXEC set */
            if (!(m->prot[p] & X86_PROT_EXEC)) {
                if (!c->fault_kind) { c->fault_kind = X86_FAULT_PROT; c->fault_addr = addr; c->fault_eip = c->eip; }
                return 0;
            }
        }
    }
    return 1;
}
static inline uint8_t rd8(X86Cpu *c, uint32_t a) {
    if (!mem_ok(c, a, 1, 0)) return 0;
    return c->mem->base[a];
}
static inline uint16_t rd16(X86Cpu *c, uint32_t a) {
    if (!mem_ok(c, a, 2, 0)) return 0;
    uint16_t v; memcpy(&v, c->mem->base + a, 2); return v;
}
static inline uint32_t rd32(X86Cpu *c, uint32_t a) {
    if (!mem_ok(c, a, 4, 0)) return 0;
    uint32_t v; memcpy(&v, c->mem->base + a, 4); return v;
}
static inline uint64_t rd64(X86Cpu *c, uint32_t a) {
    if (!mem_ok(c, a, 8, 0)) return 0;
    uint64_t v; memcpy(&v, c->mem->base + a, 8); return v;
}
static inline void wr8(X86Cpu *c, uint32_t a, uint8_t v) {
    if (!mem_ok(c, a, 1, 1)) return;
    c->mem->base[a] = v;
}
static inline void wr16(X86Cpu *c, uint32_t a, uint16_t v) {
    if (!mem_ok(c, a, 2, 1)) return;
    memcpy(c->mem->base + a, &v, 2);
}
static inline void wr32(X86Cpu *c, uint32_t a, uint32_t v) {
    if (!mem_ok(c, a, 4, 1)) return;
    memcpy(c->mem->base + a, &v, 4);
}
static inline void wr64(X86Cpu *c, uint32_t a, uint64_t v) {
    if (!mem_ok(c, a, 8, 1)) return;
    memcpy(c->mem->base + a, &v, 8);
}

/* public wrappers */
int x86_rd(X86Cpu *c, uint32_t a, void *dst, uint32_t n) {
    if (!x86mem_is_mapped(c->mem, a, n)) { if (!c->fault_kind) { c->fault_kind = X86_FAULT_UNMAPPED; c->fault_addr = a; } return -1; }
    memcpy(dst, c->mem->base + a, n); return 0;
}
int x86_wr(X86Cpu *c, uint32_t a, const void *src, uint32_t n) {
    if (x86mem_write(c->mem, a, src, n) != 0) { if (!c->fault_kind) { c->fault_kind = X86_FAULT_PROT; c->fault_addr = a; } return -1; }
    return 0;
}
uint32_t x86_rd32(X86Cpu *c, uint32_t a) { uint32_t v = 0; x86_rd(c, a, &v, 4); return v; }
uint16_t x86_rd16(X86Cpu *c, uint32_t a) { uint16_t v = 0; x86_rd(c, a, &v, 2); return v; }
uint8_t x86_rd8(X86Cpu *c, uint32_t a) { uint8_t v = 0; x86_rd(c, a, &v, 1); return v; }
int x86_wr32(X86Cpu *c, uint32_t a, uint32_t v) { return x86_wr(c, a, &v, 4); }
int x86_wr16(X86Cpu *c, uint32_t a, uint16_t v) { return x86_wr(c, a, &v, 2); }
int x86_wr8(X86Cpu *c, uint32_t a, uint8_t v) { return x86_wr(c, a, &v, 1); }
int x86_rd_cstr(X86Cpu *c, uint32_t a, char *dst, size_t cap) {
    if (cap == 0) return -1;
    for (size_t i = 0; i < cap; i++) {
        uint8_t ch = 0; if (x86_rd(c, a + (uint32_t)i, &ch, 1) != 0) { dst[i] = 0; return -1; }
        dst[i] = (char)ch;
        if (!ch) return (int)i;
    }
    dst[cap - 1] = 0; return -1;
}
int x86_rd_wstr(X86Cpu *c, uint32_t a, uint16_t *dst, size_t cap_chars) {
    if (cap_chars == 0) return -1;
    for (size_t i = 0; i < cap_chars; i++) {
        uint16_t ch = 0; if (x86_rd(c, a + (uint32_t)(i * 2), &ch, 2) != 0) { dst[i] = 0; return -1; }
        dst[i] = ch; if (!ch) return (int)i;
    }
    dst[cap_chars - 1] = 0; return -1;
}
int x86_wr_cstr(X86Cpu *c, uint32_t a, const char *s, size_t cap) {
    size_t n = strlen(s); if (n + 1 > cap) return -1;
    return x86_wr(c, a, s, (uint32_t)(n + 1));
}

/* ------------------------------------------------------------------ */
/* flags                                                               */
/* ------------------------------------------------------------------ */
uint32_t x86_flags(const X86Cpu *c) { return c->eflags; }
uint32_t x86_get_flags(const X86Cpu *c) { return c->eflags; }
void x86_set_flags(X86Cpu *c, uint32_t f) { c->eflags = f; }
static inline int parity8(uint8_t v) { v ^= v >> 4; v ^= v >> 2; v ^= v >> 1; return !(v & 1); }
static inline void flags_zsp(X86Cpu *c, uint32_t v, int bits) {
    uint32_t mask = bits == 8 ? 0xffu : bits == 16 ? 0xffffu : 0xffffffffu;
    v &= mask;
    c->eflags &= ~(ZF_BIT | SF_BIT | PF_BIT);
    if (!v) c->eflags |= ZF_BIT;
    if (v & (1u << (bits - 1))) c->eflags |= SF_BIT;
    if (parity8((uint8_t)v)) c->eflags |= PF_BIT;
}
static inline uint32_t mask_bits(int bits) { return bits == 8 ? 0xffu : bits == 16 ? 0xffffu : 0xffffffffu; }

static uint32_t alu_add(X86Cpu *c, uint32_t a, uint32_t b, uint32_t cin, int bits) {
    uint32_t m = mask_bits(bits);
    a &= m; b &= m; uint64_t r64 = (uint64_t)a + b + cin; uint32_t r = (uint32_t)r64 & m;
    uint32_t f = c->eflags & ~(CF_BIT | OF_BIT | AF_BIT | ZF_BIT | SF_BIT | PF_BIT);
    if (bits == 32 ? r64 > 0xffffffffull : r64 > (uint64_t)m) f |= CF_BIT;
    if (~(a ^ b) & (a ^ r) & (1u << (bits - 1))) f |= OF_BIT;
    if ((a ^ b ^ r) & 0x10) f |= AF_BIT;
    c->eflags = f; flags_zsp(c, r, bits);
    return r;
}
static uint32_t alu_sub(X86Cpu *c, uint32_t a, uint32_t b, uint32_t cin, int bits) {
    uint32_t m = mask_bits(bits);
    a &= m; b &= m; uint64_t sub = (uint64_t)b + cin; uint32_t r = (uint32_t)((uint64_t)a - sub) & m;
    uint32_t f = c->eflags & ~(CF_BIT | OF_BIT | AF_BIT | ZF_BIT | SF_BIT | PF_BIT);
    if ((uint64_t)a < sub) f |= CF_BIT;
    if ((a ^ b) & (a ^ r) & (1u << (bits - 1))) f |= OF_BIT;
    if ((a ^ b ^ r) & 0x10) f |= AF_BIT;
    c->eflags = f; flags_zsp(c, r, bits);
    return r;
}
static inline uint32_t alu_logic(X86Cpu *c, uint32_t r, int bits) {
    c->eflags &= ~(CF_BIT | OF_BIT | AF_BIT); flags_zsp(c, r, bits); return r & mask_bits(bits);
}
static inline uint32_t alu_inc(X86Cpu *c, uint32_t a, int bits) {
    uint32_t cf = c->eflags & CF_BIT;
    uint32_t r = alu_add(c, a, 1, 0, bits);
    c->eflags = (c->eflags & ~CF_BIT) | cf; return r;
}
static inline uint32_t alu_dec(X86Cpu *c, uint32_t a, int bits) {
    uint32_t cf = c->eflags & CF_BIT;
    uint32_t r = alu_sub(c, a, 1, 0, bits);
    c->eflags = (c->eflags & ~CF_BIT) | cf; return r;
}
static inline uint32_t alu_op(X86Cpu *c, int op, uint32_t a, uint32_t b, int bits) {
    switch (op & 7) {
    case 0: return alu_add(c, a, b, 0, bits);
    case 1: return alu_logic(c, a | b, bits);
    case 2: return alu_add(c, a, b, (c->eflags & CF_BIT) ? 1u : 0u, bits);
    case 3: return alu_sub(c, a, b, (c->eflags & CF_BIT) ? 1u : 0u, bits);
    case 4: return alu_logic(c, a & b, bits);
    case 5: return alu_sub(c, a, b, 0, bits);
    case 6: return alu_logic(c, a ^ b, bits);
    default: return alu_sub(c, a, b, 0, bits); /* 7 CMP */
    }
}
static inline int cc_true(const X86Cpu *c, int cc) {
    int cf = (c->eflags & CF_BIT) != 0, zf = (c->eflags & ZF_BIT) != 0, sf = (c->eflags & SF_BIT) != 0, of = (c->eflags & OF_BIT) != 0, pf = (c->eflags & PF_BIT) != 0;
    int r;
    switch (cc >> 1) {
    case 0: r = of; break;                                   /* O */
    case 1: r = cf; break;                                   /* B */
    case 2: r = zf; break;                                   /* E */
    case 3: r = cf || zf; break;                             /* BE */
    case 4: r = sf; break;                                   /* S */
    case 5: r = pf; break;                                   /* P */
    case 6: r = sf != of; break;                             /* L */
    default: r = zf || (sf != of); break;                    /* LE */
    }
    return (cc & 1) ? !r : r;
}

/* ------------------------------------------------------------------ */
/* lifecycle / thunks                                                   */
/* ------------------------------------------------------------------ */
void x86_init(X86Cpu *c, X86Mem *m) {
    memset(c, 0, sizeof(*c));
    c->mem = m;
    c->eflags = 0x202u;           /* IF=1, bit1=1 */
    c->st_top = 0;
    c->fcw = 0x037Fu;
    c->fsw = 0;
    c->mxcsr = 0x1F80u;
    c->thunk_base = 0x70000000u;
    c->sentinel_addr = 0x6FFFFFF0u;
    c->data_base = 0x70100000u;
}
void x86_destroy(X86Cpu *c) { if (c && c->thunks) { free(c->thunks); c->thunks = NULL; c->thunk_count = c->thunk_cap = 0; } }
int x86_add_thunk(X86Cpu *c, const char *dll, const char *name, const X86Api *api, int kind) {
    if (c->thunk_count == c->thunk_cap) {
        uint32_t nc = c->thunk_cap ? c->thunk_cap * 2 : 128;
        X86Thunk *nt = (X86Thunk *)realloc(c->thunks, (size_t)nc * sizeof(X86Thunk));
        if (!nt) return -1;
        c->thunks = nt; c->thunk_cap = nc;
    }
    uint32_t idx = c->thunk_count++;
    X86Thunk *t = &c->thunks[idx];
    memset(t, 0, sizeof(*t));
    snprintf(t->dll, sizeof(t->dll), "%s", dll ? dll : "");
    snprintf(t->name, sizeof(t->name), "%s", name ? name : "");
    t->api = api; t->kind = kind; t->addr = c->thunk_base + idx * 8;
    return (int)idx;
}
X86Thunk *x86_get_thunk(X86Cpu *c, int idx) { return (idx >= 0 && (uint32_t)idx < c->thunk_count) ? &c->thunks[idx] : NULL; }
uint32_t x86_alloc_data(X86Cpu *c, uint32_t size) {
    uint32_t a = c->data_base; c->data_base += (size + 15u) & ~15u; return a;
}

void x86_stop(X86Cpu *c, uint32_t code) { c->halted = 1; c->stop_code = code; }

/* ------------------------------------------------------------------ */
/* nested guest call                                                   */
/* ------------------------------------------------------------------ */
static int x86_exec_one(X86Cpu *c);

int x86_call_guest(X86Cpu *c, uint32_t fn, int nargs, const uint32_t *args, uint32_t *eax_out) {
    if (c->nest_depth > 32) return -1;
    uint32_t esp0 = c->r[REG_ESP];
    uint32_t save_eip = c->eip;
    uint32_t esp = esp0;
    for (int i = nargs - 1; i >= 0; i--) { esp -= 4; wr32(c, esp, args ? args[i] : 0); }
    esp -= 4; wr32(c, esp, c->sentinel_addr);
    c->r[REG_ESP] = esp; c->eip = fn;
    c->nest_depth++;
    int st = x86_run(c, 0);
    c->nest_depth--;
    c->r[REG_ESP] = esp0;
    c->eip = save_eip;
    if (st != X86_RUN_SENTINEL || c->halted) { return -2; }
    if (eax_out) *eax_out = c->r[REG_EAX];
    return 0;
}

/* ------------------------------------------------------------------ */
/* SEH: minimal i386 dispatch through fs:[0] chain                     */
/* ------------------------------------------------------------------ */
#define CTX_OFF_EDI 0x9C
#define CTX_OFF_ESI 0xA0
#define CTX_OFF_EBX 0xA4
#define CTX_OFF_EDX 0xA8
#define CTX_OFF_ECX 0xAC
#define CTX_OFF_EAX 0xB0
#define CTX_OFF_EBP 0xB4
#define CTX_OFF_EIP 0xB8
#define CTX_OFF_EFLAGS 0xC0
#define CTX_OFF_ESP 0xC4
#define CTX_SIZE 0x2CC

static int seh_dispatch(X86Cpu *c, uint32_t code, uint32_t fault_addr) {
    if (c->nest_depth > 0) return -1;
    uint32_t head = rd32(c, c->seg_fs + 0);       /* fs:[0] */
    if (head == 0xFFFFFFFFu || head == 0 || !x86mem_is_mapped(c->mem, head, 8)) return -1;
    /* allocate EXCEPTION_RECORD + CONTEXT on guest stack (below current esp) */
    uint32_t esp = c->r[REG_ESP];
    uint32_t ctx_addr = (esp - CTX_SIZE - 0x100) & ~15u;
    uint32_t rec_addr = ctx_addr - 0x60;
    if (!x86mem_is_mapped(c->mem, rec_addr, CTX_SIZE + 0x60 + 0x40)) return -1;
    memset(c->mem->base + ctx_addr, 0, CTX_SIZE);
    memset(c->mem->base + rec_addr, 0, 0x60);
    wr32(c, ctx_addr + 0, 0x00010007u);           /* ContextFlags = CONTEXT_FULL (i386) */
    wr32(c, ctx_addr + CTX_OFF_EDI, c->r[REG_EDI]);
    wr32(c, ctx_addr + CTX_OFF_ESI, c->r[REG_ESI]);
    wr32(c, ctx_addr + CTX_OFF_EBX, c->r[REG_EBX]);
    wr32(c, ctx_addr + CTX_OFF_EDX, c->r[REG_EDX]);
    wr32(c, ctx_addr + CTX_OFF_ECX, c->r[REG_ECX]);
    wr32(c, ctx_addr + CTX_OFF_EAX, c->r[REG_EAX]);
    wr32(c, ctx_addr + CTX_OFF_EBP, c->r[REG_EBP]);
    wr32(c, ctx_addr + CTX_OFF_EIP, c->eip);
    wr32(c, ctx_addr + CTX_OFF_EFLAGS, c->eflags);
    wr32(c, ctx_addr + CTX_OFF_ESP, c->r[REG_ESP]);
    wr32(c, rec_addr + 0, code);
    wr32(c, rec_addr + 4, 0);
    wr32(c, rec_addr + 8, 0);
    wr32(c, rec_addr + 12, c->eip);
    wr32(c, rec_addr + 16, (code == 0xC0000005u) ? 2u : 0u);
    if (code == 0xC0000005u) { wr32(c, rec_addr + 20, 0); wr32(c, rec_addr + 24, fault_addr); }
    for (int depth = 0; depth < 16; depth++) {
        if (head == 0xFFFFFFFFu || !x86mem_is_mapped(c->mem, head, 8)) return -1;
        uint32_t next = rd32(c, head + 0), handler = rd32(c, head + 4);
        uint32_t args[4] = { rec_addr, head, ctx_addr, rec_addr - 8 };
        uint32_t disp = 0;
        int rc = x86_call_guest(c, handler, 4, args, &disp);
        if (rc != 0) return -1;
        if (disp == 0) { /* ExceptionContinueExecution */
            c->r[REG_EDI] = rd32(c, ctx_addr + CTX_OFF_EDI);
            c->r[REG_ESI] = rd32(c, ctx_addr + CTX_OFF_ESI);
            c->r[REG_EBX] = rd32(c, ctx_addr + CTX_OFF_EBX);
            c->r[REG_EDX] = rd32(c, ctx_addr + CTX_OFF_EDX);
            c->r[REG_ECX] = rd32(c, ctx_addr + CTX_OFF_ECX);
            c->r[REG_EAX] = rd32(c, ctx_addr + CTX_OFF_EAX);
            c->r[REG_EBP] = rd32(c, ctx_addr + CTX_OFF_EBP);
            c->r[REG_ESP] = rd32(c, ctx_addr + CTX_OFF_ESP);
            c->eip = rd32(c, ctx_addr + CTX_OFF_EIP);
            c->eflags = rd32(c, ctx_addr + CTX_OFF_EFLAGS) | 0x200u;
            c->fault_kind = 0;
            return 0;
        }
        head = next; /* ExceptionContinueSearch / NestedException / CollidedUnwind */
    }
    return -1;
}

int x86_trap(X86Cpu *c, int kind, uint32_t addr, const char *msg) {
    uint32_t code = 0xC0000005u;
    if (kind == X86_FAULT_DIV0) code = 0xC0000094u;
    else if (kind == X86_FAULT_BREAKPOINT) code = 0x80000003u;
    else if (kind == X86_FAULT_INVALID_OP) code = 0xC000001Du;
    else if (kind == X86_FAULT_PRIV) code = 0xC0000096u;
    else if (kind == X86_FAULT_STACK) code = 0xC00000FDu;
    if (kind != X86_FAULT_UNSUPPORTED && seh_dispatch(c, code, addr) == 0) return 0;
    c->fault_kind = kind; c->fault_addr = addr;
    if (msg) snprintf(c->unsupported_msg, sizeof(c->unsupported_msg), "%s", msg);
    return -1;
}

/* ================================================================== */
/* decoder + executor (included)                                       */
/* ================================================================== */
#include "x86_decode.inc"
#include "x86_fpu.inc"
#include "x86_sse.inc"
static void exec_fault_unsup(X86Cpu *c, Dec *d, const char *what);
#include "x86_exec.inc"

static void exec_fault_unsup(X86Cpu *c, Dec *d, const char *what) {
    if (!c->fault_kind) {
        c->fault_kind = X86_FAULT_UNSUPPORTED;
        c->fault_addr = d->start;
        snprintf(c->unsupported_msg, sizeof(c->unsupported_msg), "%s @%08x", what, d->start);
    }
    uint32_t cur = d->start;
    c->fault_bytes_len = 0;
    for (int i = 0; i < 12; i++) {
        if (!x86mem_is_mapped(c->mem, cur + i, 1)) break;
        c->fault_bytes[c->fault_bytes_len++] = c->mem->base[cur + i];
    }
}

/* execute one instruction at c->eip; returns 0 ok, -1 fault/unsupported */
static int x86_exec_one(X86Cpu *c) {
    Dec d; memset(&d, 0, sizeof(d));
    d.c = c; d.eip = c->eip; d.start = c->eip; d.opsize = 32;
    /* prefixes */
    for (;;) {
        uint8_t b = fetch8(&d);
        if (d.fault) return -1;
        if (b == 0x66) { d.opsize = 16; }
        else if (b == 0x67) { exec_fault_unsup(c, &d, "addr16 prefix 0x67 unsupported"); return -1; }
        else if (b == 0xF2 || b == 0xF3) { d.rep = b; }
        else if (b == 0xF0) { d.lock = 1; }
        else if (b == 0x64) { d.seg = 1; }
        else if (b == 0x65) { d.seg = 2; }
        else if (b == 0x26 || b == 0x2E || b == 0x36 || b == 0x3E) { d.seg = 0; }
        else { d.eip--; break; }
    }
    uint8_t op = fetch8(&d);
    if (d.fault) return -1;
    int rc = exec_opcode(&d, op);
    if (d.fault || c->fault_kind) return -1;
    if (rc != 0) return -1;
    c->eip = d.eip;
    return 0;
}

/* ------------------------------------------------------------------ */
/* main run loop                                                       */
/* ------------------------------------------------------------------ */
int x86_run(X86Cpu *c, uint64_t max_insns) {
    uint64_t limit = max_insns ? c->insns + max_insns : 0;
    for (;;) {
        if (c->halted) return X86_RUN_EXIT;
        if (c->eip == c->sentinel_addr) return X86_RUN_SENTINEL;
        if (c->eip == 0x6FFFFF00u) { c->halted = 1; c->stop_code = c->r[0]; return X86_RUN_EXIT; }
        if (limit && c->insns >= limit) return X86_RUN_MAXINSNS;
        /* R10 C2: JIT tier hook. Executes a jitable block (hot loop / straight-line leaf ending in RET)
         * through the x86→IR→AArch64 path; returns 0 to fall back to the interpreter for one instruction. */
        if (c->jit_try && c->fault_kind == 0) {
            int jr = c->jit_try(c, c->jit_ctx);
            if (jr > 0) { if (c->halted) return X86_RUN_EXIT; continue; }
        }
        if (c->eip >= c->thunk_base) {
            uint32_t off = c->eip - c->thunk_base, idx = off / 8;
            if (off % 8 == 0 && idx < c->thunk_count) {
                X86Thunk *t = &c->thunks[idx];
                t->calls++; t->last_insn = c->insns;
                uint32_t ret = rd32(c, c->r[REG_ESP]); c->r[REG_ESP] += 4; c->eip = ret; t->last_caller = ret;
                if (t->kind == 1 && t->api && t->api->fn) {
                    int stop = t->api->fn(c, t);
                    if (t->api->conv == 1) c->r[REG_ESP] += (uint32_t)t->api->nargs * 4;
                    if (stop) c->halted = 1;
                } else if (t->kind == 0) {
                    if (getenv("X86_TRACE_MISSING")) fprintf(stderr, "[unresolved api call] %s!%s\n", t->dll, t->name);
                    c->r[REG_EAX] = 0;
                } else if (t->kind == 1) {
                    if (t->api && t->api->conv == 1) c->r[REG_ESP] += (uint32_t)t->api->nargs * 4;
                    c->r[REG_EAX] = 0;
                }
                if (c->halted) return X86_RUN_EXIT;
                continue;
            }
        }
        c->fault_kind = 0;
        uint64_t fi = c->insns; c->insns++;
        int rc = x86_exec_one(c);
        if (rc != 0 || c->fault_kind) {
            int kind = c->fault_kind ? c->fault_kind : X86_FAULT_UNSUPPORTED;
            uint32_t addr = c->fault_kind ? c->fault_addr : c->fault_eip;
            if (kind == X86_FAULT_UNSUPPORTED) { c->fault_insn = fi; return X86_RUN_FAULT; }
            c->fault_kind = 0;
            if (x86_trap(c, kind, addr, NULL) == 0) continue;
            c->fault_kind = kind; c->fault_insn = fi;
            return X86_RUN_FAULT;
        }
    }
}

void x86_fpu_push_double(X86Cpu *c, double v) { fpu_push(c, (long double)v); }
void x86_fpu_push_float(X86Cpu *c, float v) { fpu_push(c, (long double)v); }
