/* x86_decode.inc — fetch / ModRM / register helpers (included by x86_cpu.c) */
#ifndef VG_X86_DECODE_INC
#define VG_X86_DECODE_INC

typedef struct {
    X86Cpu *c;
    uint32_t eip;
    uint32_t start;
    int opsize;     /* 16 or 32 */
    int seg;        /* 0 none, 1 FS, 2 GS */
    int rep;        /* 0 / 0xF2 / 0xF3 */
    int lock;
    int fault;
} Dec;

typedef struct {
    uint8_t mod, reg, rm;
    int is_mem;
    uint32_t addr;
} ModRM;

static uint8_t fetch8(Dec *d) {
    uint32_t a = d->eip;
    if (!mem_ok(d->c, a, 1, 0)) { d->fault = 1; return 0; }
    uint8_t v = d->c->mem->base[a]; d->eip++;
    return v;
}
static uint16_t fetch16(Dec *d) {
    uint32_t a = d->eip;
    if (!mem_ok(d->c, a, 2, 0)) { d->fault = 1; d->eip += 2; return 0; }
    uint16_t v; memcpy(&v, d->c->mem->base + a, 2); d->eip += 2; return v;
}
static uint32_t fetch32(Dec *d) {
    uint32_t a = d->eip;
    if (!mem_ok(d->c, a, 4, 0)) { d->fault = 1; d->eip += 4; return 0; }
    uint32_t v; memcpy(&v, d->c->mem->base + a, 4); d->eip += 4; return v;
}
static int32_t fetch_imm(Dec *d, int bits) {
    if (bits == 8) return (int32_t)(int8_t)fetch8(d);
    if (bits == 16) return (int32_t)(int16_t)fetch16(d);
    return (int32_t)fetch32(d);
}
/* implicit operand size: opsize==16 -> 16, else bits (8 stays 8) */
static inline int osz(Dec *d, int bits) { return (bits == 32 && d->opsize == 16) ? 16 : bits; }

static void decode_modrm(Dec *d, ModRM *m) {
    uint8_t b = fetch8(d);
    m->mod = (uint8_t)(b >> 6); m->reg = (uint8_t)((b >> 3) & 7); m->rm = (uint8_t)(b & 7);
    m->is_mem = 0; m->addr = 0;
    if (m->mod == 3) return;
    m->is_mem = 1;
    uint32_t off = 0;
    if (m->rm == 4) { /* SIB */
        uint8_t sib = fetch8(d);
        int scale = sib >> 6, idx = (sib >> 3) & 7, base = sib & 7;
        uint32_t basev;
        if (base == 5 && m->mod == 0) basev = fetch32(d);
        else basev = d->c->r[base];
        uint32_t idxv = (idx == 4) ? 0 : (d->c->r[idx] << scale);
        off = basev + idxv;
    } else if (m->rm == 5 && m->mod == 0) {
        off = fetch32(d);
    } else {
        off = d->c->r[m->rm];
    }
    if (m->mod == 1) off += (uint32_t)(int32_t)(int8_t)fetch8(d);
    else if (m->mod == 2) off += fetch32(d);
    uint32_t segbase = (d->seg == 1) ? d->c->seg_fs : (d->seg == 2) ? d->c->seg_gs : 0;
    m->addr = off + segbase;
}

/* 8-bit register get/set: idx 0..3 = AL..BL, 4..7 = AH..BH */
static inline uint32_t get_r8(const X86Cpu *c, int idx) {
    return (idx < 4) ? (c->r[idx] & 0xffu) : ((c->r[idx - 4] >> 8) & 0xffu);
}
static inline void set_r8(X86Cpu *c, int idx, uint32_t v) {
    if (idx < 4) c->r[idx] = (c->r[idx] & 0xffffff00u) | (v & 0xffu);
    else c->r[idx - 4] = (c->r[idx - 4] & 0xffff00ffu) | ((v & 0xffu) << 8);
}
static inline uint32_t get_r(const X86Cpu *c, int idx, int bits) {
    if (bits == 8) return get_r8(c, idx);
    if (bits == 16) return c->r[idx & 7] & 0xffffu;
    return c->r[idx & 7];
}
static inline void set_r(X86Cpu *c, int idx, int bits, uint32_t v) {
    if (bits == 8) set_r8(c, idx, v);
    else if (bits == 16) c->r[idx & 7] = (c->r[idx & 7] & 0xffff0000u) | (v & 0xffffu);
    else c->r[idx & 7] = v;
}
/* partial-width result write: preserves upper bits like x86 */
static inline void set_rm(Dec *d, const ModRM *m, int bits, uint32_t v) {
    if (!m->is_mem) { set_r(d->c, m->rm, bits, v); return; }
    if (bits == 8) wr8(d->c, m->addr, (uint8_t)v);
    else if (bits == 16) wr16(d->c, m->addr, (uint16_t)v);
    else wr32(d->c, m->addr, v);
}
static inline uint32_t get_rm(Dec *d, const ModRM *m, int bits) {
    if (!m->is_mem) return get_r(d->c, m->rm, bits);
    if (bits == 8) return rd8(d->c, m->addr);
    if (bits == 16) return rd16(d->c, m->addr);
    return rd32(d->c, m->addr);
}
/* full-width value helper (for address / control operands) */
static inline uint32_t get_rm32(Dec *d, const ModRM *m) {
    return m->is_mem ? rd32(d->c, m->addr) : d->c->r[m->rm];
}
static inline void push32(X86Cpu *c, uint32_t v) { c->r[REG_ESP] -= 4; wr32(c, c->r[REG_ESP], v); }
static inline uint32_t pop32(X86Cpu *c) { uint32_t v = rd32(c, c->r[REG_ESP]); c->r[REG_ESP] += 4; return v; }
static inline void push16(X86Cpu *c, uint16_t v) { c->r[REG_ESP] -= 2; wr16(c, c->r[REG_ESP], v); }
static inline uint16_t pop16(X86Cpu *c) { uint16_t v = rd16(c, c->r[REG_ESP]); c->r[REG_ESP] += 2; return v; }

static inline void set_cf(X86Cpu *c, int v) { if (v) c->eflags |= CF_BIT; else c->eflags &= ~CF_BIT; }
static inline void set_zsp_x86(X86Cpu *c, uint32_t r, int bits) { flags_zsp(c, r, bits); }

/* rotate/shift helpers; cnt masked (0x1f for 8/16/32 on 386+) */
static uint32_t shift_op(X86Cpu *c, int op, uint32_t v, uint32_t cnt, int bits, int *cf_out, int *of_out) {
    uint32_t m = mask_bits(bits); v &= m; cnt &= 31;
    int cf = (c->eflags & CF_BIT) != 0, of = 0; uint32_t r = v;
    if (cnt == 0) { *cf_out = cf; *of_out = 0; return v; }
    int msb = bits - 1;
    switch (op) {
    case 0: { /* ROL */
        uint32_t k = cnt % bits; r = ((v << k) | (v >> ((bits - k) % bits))) & m; cf = r & 1; if (cnt == 1) of = ((r >> msb) ^ cf) & 1; break; }
    case 1: { /* ROR */
        uint32_t k = cnt % bits; r = ((v >> k) | (v << ((bits - k) % bits))) & m; cf = (r >> msb) & 1;
        if (cnt == 1) of = (((r >> msb) & 1) ^ ((r >> (msb - 1)) & 1)) & 1; break; }
    case 2: { /* RCL */
        uint32_t k = cnt % (bits + 1);
        for (uint32_t i = 0; i < k; i++) { int ncf = (v >> msb) & 1; v = ((v << 1) | (uint32_t)cf) & m; cf = ncf; }
        r = v; if (cnt == 1) of = (((r >> msb) & 1) ^ cf) & 1; break; }
    case 3: { /* RCR */
        uint32_t k = cnt % (bits + 1);
        if (cnt == 1) of = (((v >> msb) & 1) ^ cf) & 1;
        for (uint32_t i = 0; i < k; i++) { int ncf = v & 1; v = (v >> 1) | ((uint32_t)cf << msb); cf = ncf; }
        r = v & m; break; }
    case 4: case 6: { /* SHL/SAL */
        if (cnt >= (uint32_t)bits) { cf = (cnt == (uint32_t)bits) ? (v & 1) : 0; r = 0; }
        else { cf = (v >> (bits - cnt)) & 1; r = (v << cnt) & m; }
        if (cnt == 1) of = (((r >> msb) & 1) ^ cf) & 1; else of = 0; break; }
    case 5: { /* SHR */
        if (cnt >= (uint32_t)bits) { cf = (cnt == (uint32_t)bits) ? ((v >> msb) & 1) : 0; r = 0; }
        else { cf = (v >> (cnt - 1)) & 1; r = v >> cnt; }
        if (cnt == 1) of = (v >> msb) & 1; break; }
    case 7: { /* SAR */
        int32_t sv = (int32_t)(v << (32 - bits)) >> (32 - bits);
        if (cnt >= (uint32_t)bits) { cf = (sv < 0) ? 1 : 0; r = (sv < 0) ? m : 0; }
        else { cf = (sv >> (cnt - 1)) & 1; r = (uint32_t)(sv >> cnt) & m; }
        if (cnt == 1) of = 0; break; }
    }
    *cf_out = cf; *of_out = of;
    return r & m;
}

/* Group 3 multiply/divide. op: 4 MUL, 5 IMUL(1-op), 6 DIV, 7 IDIV. Returns r/m result value (for NOT/NEG path unused). */
static uint32_t group3_muldiv(X86Cpu *c, int op, uint32_t src, int bits, int *ovf) {
    uint32_t m = mask_bits(bits);
    src &= m;
    *ovf = 0;
    if (bits == 8) {
        uint32_t al = c->r[REG_EAX] & 0xff;
        if (op == 4) { uint32_t r = al * src; c->r[REG_EAX] = (c->r[REG_EAX] & 0xffff0000u) | (r & 0xffffu); *ovf = (r >> 8) != 0; return 0; }
        if (op == 5) { int32_t r = (int32_t)(int8_t)al * (int32_t)(int8_t)src; c->r[REG_EAX] = (c->r[REG_EAX] & 0xffff0000u) | ((uint32_t)r & 0xffffu); *ovf = (r < -128 || r > 127); return 0; }
        if (src == 0) { c->fault_kind = X86_FAULT_DIV0; return 0; }
        if (op == 6) { uint32_t n = c->r[REG_EAX] & 0xffff; uint32_t q = n / src, r = n % src; if (q > 0xff) { c->fault_kind = X86_FAULT_DIV0; return 0; } c->r[REG_EAX] = (c->r[REG_EAX] & 0xffff0000u) | (q & 0xff) | ((r & 0xff) << 8); return 0; }
        { int32_t n = (int16_t)(c->r[REG_EAX] & 0xffff); int32_t d = (int8_t)src; if (d == 0) { c->fault_kind = X86_FAULT_DIV0; return 0; } int32_t q = n / d, r = n % d; if (q < -128 || q > 127) { c->fault_kind = X86_FAULT_DIV0; return 0; } c->r[REG_EAX] = (c->r[REG_EAX] & 0xffff0000u) | ((uint32_t)q & 0xff) | (((uint32_t)r & 0xff) << 8); return 0; }
    }
    if (bits == 16) {
        uint32_t ax = c->r[REG_EAX] & 0xffff, dx = c->r[REG_EDX] & 0xffff;
        if (op == 4) { uint32_t r = ax * src; c->r[REG_EAX] = (c->r[REG_EAX] & 0xffff0000u) | (r & 0xffffu); c->r[REG_EDX] = (c->r[REG_EDX] & 0xffff0000u) | ((r >> 16) & 0xffffu); *ovf = (r >> 16) != 0; return 0; }
        if (op == 5) { int32_t r = (int32_t)(int16_t)ax * (int32_t)(int16_t)src; c->r[REG_EAX] = (c->r[REG_EAX] & 0xffff0000u) | ((uint32_t)r & 0xffffu); c->r[REG_EDX] = (c->r[REG_EDX] & 0xffff0000u) | (((uint32_t)r >> 16) & 0xffffu); *ovf = (r < -32768 || r > 32767); return 0; }
        if (op == 6) { uint32_t n = (dx << 16) | ax; if (src == 0 || (n / src) > 0xffff) { c->fault_kind = X86_FAULT_DIV0; return 0; } c->r[REG_EAX] = (c->r[REG_EAX] & 0xffff0000u) | ((n / src) & 0xffffu); c->r[REG_EDX] = (c->r[REG_EDX] & 0xffff0000u) | ((n % src) & 0xffffu); return 0; }
        { int32_t n = (int32_t)((dx << 16) | ax); int32_t d = (int16_t)src; if (d == 0) { c->fault_kind = X86_FAULT_DIV0; return 0; } int32_t q = n / d, r = n % d; if (q < -32768 || q > 32767) { c->fault_kind = X86_FAULT_DIV0; return 0; } c->r[REG_EAX] = (c->r[REG_EAX] & 0xffff0000u) | ((uint32_t)q & 0xffffu); c->r[REG_EDX] = (c->r[REG_EDX] & 0xffff0000u) | ((uint32_t)r & 0xffffu); return 0; }
    }
    if (op == 4) { uint64_t r = (uint64_t)c->r[REG_EAX] * src; c->r[REG_EAX] = (uint32_t)r; c->r[REG_EDX] = (uint32_t)(r >> 32); *ovf = (r >> 32) != 0; return 0; }
    if (op == 5) { int64_t r = (int64_t)(int32_t)c->r[REG_EAX] * (int64_t)(int32_t)src; c->r[REG_EAX] = (uint32_t)r; c->r[REG_EDX] = (uint32_t)((uint64_t)r >> 32); *ovf = (r < INT32_MIN || r > INT32_MAX); return 0; }
    uint64_t n = ((uint64_t)c->r[REG_EDX] << 32) | c->r[REG_EAX];
    if (op == 6) {
        if (src == 0) { c->fault_kind = X86_FAULT_DIV0; return 0; }
        uint64_t q = n / src, r = n % src;
        if (q > 0xffffffffull) { c->fault_kind = X86_FAULT_DIV0; return 0; }
        c->r[REG_EAX] = (uint32_t)q; c->r[REG_EDX] = (uint32_t)r; return 0;
    } else {
        int64_t sn = (int64_t)n, sd = (int32_t)src;
        if (sd == 0) { c->fault_kind = X86_FAULT_DIV0; return 0; }
        if (sd == -1 && sn == INT64_MIN) { c->fault_kind = X86_FAULT_DIV0; return 0; }
        int64_t q = sn / sd, r = sn % sd;
        if (q < INT32_MIN || q > INT32_MAX) { c->fault_kind = X86_FAULT_DIV0; return 0; }
        c->r[REG_EAX] = (uint32_t)q; c->r[REG_EDX] = (uint32_t)r; return 0;
    }
}
#endif
