/* x86_sse.inc — SSE/SSE2/MMX subset (xmm0-7), included by x86_cpu.c */
#ifndef VG_X86_SSE_INC
#define VG_X86_SSE_INC
/* prefix decoding: 66h => opsize==16, F3 => rep==0xF3, F2 => rep==0xF2 */
static void xmm_load_mem128(Dec *d, const ModRM *m, uint8_t out[16]) {
    if (m->is_mem) { if (mem_ok(d->c, m->addr, 16, 0)) memcpy(out, d->c->mem->base + m->addr, 16); else memset(out, 0, 16); }
    else memcpy(out, d->c->xmm[m->rm], 16);
}
static int xmm_store_mem(Dec *d, const ModRM *m, const uint8_t v[16], int n) {
    if (m->is_mem) { if (!mem_ok(d->c, m->addr, (uint32_t)n, 1)) return -1; memcpy(d->c->mem->base + m->addr, v, (size_t)n); }
    else { memcpy(d->c->xmm[m->rm], v, (size_t)n); }
    return 0;
}
static inline float ld_f32(const uint8_t *p) { float f; memcpy(&f, p, 4); return f; }
static inline void st_f32(uint8_t *p, float f) { memcpy(p, &f, 4); }
static inline double ld_f64(const uint8_t *p) { double f; memcpy(&f, p, 8); return f; }
static inline void st_f64(uint8_t *p, double f) { memcpy(p, &f, 8); }

static void sse_ps_op(X86Cpu *c, int op, uint8_t dst[16], const uint8_t src[16], int dbl) {
    int lane = dbl ? 8 : 4, n = 16 / lane;
    for (int i = 0; i < n; i++) {
        uint8_t *a = dst + i * lane; const uint8_t *b = src + i * lane;
        if (!dbl) { float x = ld_f32(a), y = ld_f32(b), r = 0;
            switch (op) { case 0: r = x + y; break; case 1: r = x * y; break; case 2: r = x - y; break; case 3: r = x / y; break;
                case 4: r = (x < y) ? x : y; break; case 5: r = (x > y) ? x : y; break; case 6: r = -x; break; }
            st_f32(a, r);
        } else { double x = ld_f64(a), y = ld_f64(b), r = 0;
            switch (op) { case 0: r = x + y; break; case 1: r = x * y; break; case 2: r = x - y; break; case 3: r = x / y; break;
                case 4: r = (x < y) ? x : y; break; case 5: r = (x > y) ? x : y; break; case 6: r = -x; break; }
            st_f64(a, r); }
    }
}
static uint32_t sse_cvt_to_i(float f, int dbl, int trunc) {
    double v = dbl ? (double)f : (double)f;
    if (trunc) return (uint32_t)(int32_t)v;
    return (uint32_t)(int32_t)(v + (v >= 0 ? 0.5 : -0.5));
}

static int sse_exec(Dec *d, uint8_t op2) {
    X86Cpu *c = d->c; ModRM m; uint8_t src[16], *dst; int p66 = d->opsize == 16, pf2 = d->rep == 0xF2, pf3 = d->rep == 0xF3;
    decode_modrm(d, &m);
    if (d->fault) return -1;
    uint32_t maddr = m.addr;
    (void)maddr;
    switch (op2) {
    case 0x10: case 0x28: { /* MOVUPS/MOVUPD/MOVAPS/MOVAPD/SS/SD load */
        if (op2 == 0x10 && pf3) { float f = 0; if (m.is_mem) { if (!mem_ok(c, m.addr, 4, 0)) break; memcpy(&f, c->mem->base + m.addr, 4); memset(c->xmm[m.reg], 0, 16); } else f = ld_f32(c->xmm[m.rm]); st_f32(c->xmm[m.reg], f); break; }
        if (op2 == 0x10 && pf2) { double f = 0; if (m.is_mem) { if (!mem_ok(c, m.addr, 8, 0)) break; memcpy(&f, c->mem->base + m.addr, 8); memset(c->xmm[m.reg], 0, 16); } else f = ld_f64(c->xmm[m.rm]); st_f64(c->xmm[m.reg], f); break; }
        xmm_load_mem128(d, &m, src); memcpy(c->xmm[m.reg], src, 16); break; }
    case 0x11: case 0x29: { /* stores */
        if (op2 == 0x11 && pf3) { float f = ld_f32(c->xmm[m.reg]); if (m.is_mem) { if (mem_ok(c, m.addr, 4, 1)) memcpy(c->mem->base + m.addr, &f, 4); } else st_f32(c->xmm[m.rm], f); break; }
        if (op2 == 0x11 && pf2) { double f = ld_f64(c->xmm[m.reg]); if (m.is_mem) { if (mem_ok(c, m.addr, 8, 1)) memcpy(c->mem->base + m.addr, &f, 8); } else st_f64(c->xmm[m.rm], f); break; }
        xmm_store_mem(d, &m, c->xmm[m.reg], 16); break; }
    case 0x12: case 0x16: { /* MOVLPS/MOVHLPS/MOVSLDUP/MOVSHDUP/MOVDDUP / MOVHPS/MOVLHPS */
        if (op2 == 0x12) {
            if (pf3) { memcpy(src, c->xmm[m.reg], 16); for (int i = 0; i < 2; i++) memcpy(c->xmm[m.reg] + i * 4, src + (i % 2) * 4, 4); break; }
            if (pf2) { memcpy(src, c->xmm[m.reg], 16); memcpy(c->xmm[m.reg] + 8, src, 8); break; }
            if (m.is_mem) { memcpy(src, c->xmm[m.reg], 16); if (mem_ok(c, m.addr, 8, 0)) memcpy(src, c->mem->base + m.addr, 8); memcpy(c->xmm[m.reg], src, 16); }
            else { memcpy(src, c->xmm[m.rm] + 8, 8); memset(c->xmm[m.reg], 0, 8); memcpy(c->xmm[m.reg] + 8, src, 8); }
            break; }
        if (pf3) { memcpy(src, c->xmm[m.reg], 16); memcpy(c->xmm[m.reg] + 4, src + 4, 4); memcpy(c->xmm[m.reg] + 12, src + 12, 4); break; }
        if (m.is_mem) { memcpy(src, c->xmm[m.reg], 16); if (mem_ok(c, m.addr, 8, 0)) memcpy(src + 8, c->mem->base + m.addr, 8); memcpy(c->xmm[m.reg], src, 16); }
        else { memcpy(src, c->xmm[m.rm], 8); memcpy(c->xmm[m.reg] + 8, src, 8); }
        break; }
    case 0x13: case 0x17: { /* stores low/high 64 */
        if (m.is_mem) { int off = (op2 == 0x17) ? 8 : 0; if (mem_ok(c, m.addr, 8, 1)) memcpy(c->mem->base + m.addr, c->xmm[m.reg] + off, 8); }
        else { int off = (op2 == 0x17) ? 8 : 0; memcpy(c->xmm[m.rm] + off, c->xmm[m.reg] + off, 8); }
        break; }
    case 0x14: case 0x15: { /* UNPCKLPS/HPS / PD */
        xmm_load_mem128(d, &m, src);
        if (p66) { uint8_t tmp[16]; if (op2 == 0x14) { memcpy(tmp, c->xmm[m.reg], 8); memcpy(tmp + 8, src, 8); } else { memcpy(tmp, c->xmm[m.reg] + 8, 8); memcpy(tmp + 8, src + 8, 8); } memcpy(c->xmm[m.reg], tmp, 16); }
        else { uint8_t tmp[16]; if (op2 == 0x14) { memcpy(tmp, c->xmm[m.reg], 4); memcpy(tmp + 4, src, 4); memcpy(tmp + 8, c->xmm[m.reg] + 4, 4); memcpy(tmp + 12, src + 4, 4); }
            else { memcpy(tmp, c->xmm[m.reg] + 8, 4); memcpy(tmp + 4, src + 8, 4); memcpy(tmp + 8, c->xmm[m.reg] + 12, 4); memcpy(tmp + 12, src + 12, 4); } memcpy(c->xmm[m.reg], tmp, 16); }
        break; }
    case 0x2A: { /* CVTSI2SS / CVTSI2SD */
        uint32_t iv = get_rm32(d, &m); double dv = (double)(int32_t)iv;
        if (pf3) { float f = (float)dv; memcpy(c->xmm[m.reg], &f, 4); }
        else if (pf2) { memcpy(c->xmm[m.reg], &dv, 8); }
        else { float f = (float)dv; memset(c->xmm[m.reg], 0, 16); memcpy(c->xmm[m.reg], &f, 4); }
        break; }
    case 0x2B: case 0x2F: case 0x2E: {
        if (op2 == 0x2B) { xmm_store_mem(d, &m, c->xmm[m.reg], 16); break; }
        /* UCOMISS/COMISS (none) or UCOMISD/COMISD (66/F2) */
        int dbl = p66 || pf2;
        if (dbl) { double a = ld_f64(c->xmm[m.reg]), b; if (m.is_mem) { if (!mem_ok(c, m.addr, 8, 0)) break; memcpy(&b, c->mem->base + m.addr, 8); } else b = ld_f64(c->xmm[m.rm]);
            c->eflags &= ~(ZF_BIT | PF_BIT | CF_BIT | OF_BIT | SF_BIT | AF_BIT); if (a != a || b != b) c->eflags |= ZF_BIT | PF_BIT | CF_BIT; else if (a == b) c->eflags |= ZF_BIT; else if (a < b) c->eflags |= CF_BIT; }
        else { float a = ld_f32(c->xmm[m.reg]), b; if (m.is_mem) { if (!mem_ok(c, m.addr, 4, 0)) break; memcpy(&b, c->mem->base + m.addr, 4); } else b = ld_f32(c->xmm[m.rm]);
            c->eflags &= ~(ZF_BIT | PF_BIT | CF_BIT | OF_BIT | SF_BIT | AF_BIT); if (a != a || b != b) c->eflags |= ZF_BIT | PF_BIT | CF_BIT; else if (a == b) c->eflags |= ZF_BIT; else if (a < b) c->eflags |= CF_BIT; }
        break; }
    case 0x2C: case 0x2D: { /* CVTT*2SI / CVT*2SI */
        int dbl = p66 || pf2; int trunc = (op2 == 0x2C);
        double v = 0;
        if (dbl) { if (m.is_mem) { if (mem_ok(c, m.addr, 8, 0)) memcpy(&v, c->mem->base + m.addr, 8); } else v = ld_f64(c->xmm[m.rm]); }
        else { float f = 0; if (m.is_mem) { if (mem_ok(c, m.addr, 4, 0)) memcpy(&f, c->mem->base + m.addr, 4); } else f = ld_f32(c->xmm[m.rm]); v = f; }
        if (p66 && (op2 == 0x2C)) { /* CVTTPD2PI mm, xmm/m128: store two ints in mm reg (we use xmm low) */
            xmm_load_mem128(d, &m, src); uint32_t out[4] = {0, 0, 0, 0}; for (int i = 0; i < 2; i++) out[i] = (uint32_t)(int32_t)ld_f64(src + i * 8);
            memcpy(c->xmm[m.reg], out, 8); break; }
        c->r[m.reg] = (uint32_t)(int32_t)(trunc ? (int32_t)v : (int32_t)(v >= 0 ? v + 0.5 : v - 0.5));
        break; }
    case 0x50: { /* MOVMSKPS/PD */
        uint32_t r = 0; uint8_t v[16]; memcpy(v, c->xmm[m.rm], 16);
        for (int i = 0; i < (p66 ? 2 : 4); i++) { if (p66) r |= ((v[i * 8 + 7] >> 7) & 1u) << i; else r |= ((v[i * 4 + 3] >> 7) & 1u) << i; }
        c->r[m.reg] = r; break; }
    case 0x51: { /* SQRT */
        int scalar = p66 || pf2 || pf3; int dbl = p66 || pf2;
        if (scalar) { int lane = dbl ? 8 : 4; uint8_t *a = c->xmm[m.reg];
            if (dbl) { double x = ld_f64(a); st_f64(a, sqrt(x)); } else { float x = ld_f32(a); st_f32(a, sqrtf(x)); }
            (void)lane; }
        else if (p66) { uint8_t v[16]; xmm_load_mem128(d, &m, v); for (int i = 0; i < 2; i++) st_f64(c->xmm[m.reg] + i * 8, sqrt(ld_f64(v + i * 8))); }
        else { uint8_t v[16]; xmm_load_mem128(d, &m, v); for (int i = 0; i < 4; i++) st_f32(c->xmm[m.reg] + i * 4, sqrtf(ld_f32(v + i * 4))); }
        break; }
    case 0x52: case 0x53: { /* RSQRTPS/ss, RCPPS/ss (approx by exact 1/sqrt, 1/x) */
        uint8_t v[16]; int scalar = pf3; if (scalar) { memcpy(v, c->xmm[m.rm], 16); } else xmm_load_mem128(d, &m, v);
        int n = scalar ? 1 : 4;
        for (int i = 0; i < n; i++) { float x = ld_f32(v + i * 4); float r = (op2 == 0x52) ? 1.0f / sqrtf(x) : 1.0f / x; st_f32(c->xmm[m.reg] + i * 4, r); }
        break; }
    case 0x54: case 0x55: case 0x56: case 0x57: { /* AND/ANDN/OR/XOR */
        xmm_load_mem128(d, &m, src); uint8_t *a = c->xmm[m.reg];
        for (int i = 0; i < 16; i++) { switch (op2) { case 0x54: a[i] &= src[i]; break; case 0x55: a[i] = (uint8_t)(~a[i] & src[i]); break; case 0x56: a[i] |= src[i]; break; default: a[i] ^= src[i]; break; } }
        break; }
    case 0x58: case 0x59: case 0x5C: case 0x5D: case 0x5E: case 0x5F: { /* ADD/MUL/SUB/MIN/DIV/MAX */
        int pop = (op2 == 0x58) ? 0 : (op2 == 0x59) ? 1 : (op2 == 0x5C) ? 2 : (op2 == 0x5E) ? 3 : (op2 == 0x5D) ? 4 : 5;
        int scalar = pf3 || pf2; int dbl = p66 || pf2;
        xmm_load_mem128(d, &m, src);
        if (scalar) { if (dbl) { double a = ld_f64(c->xmm[m.reg]), b = ld_f64(src), r = 0; switch (pop) { case 0: r = a + b; break; case 1: r = a * b; break; case 2: r = a - b; break; case 3: r = a / b; break; case 4: r = a < b ? a : b; break; case 5: r = a > b ? a : b; break; } st_f64(c->xmm[m.reg], r); }
            else { float a = ld_f32(c->xmm[m.reg]), b = ld_f32(src), r = 0; switch (pop) { case 0: r = a + b; break; case 1: r = a * b; break; case 2: r = a - b; break; case 3: r = a / b; break; case 4: r = a < b ? a : b; break; case 5: r = a > b ? a : b; break; } st_f32(c->xmm[m.reg], r); } }
        else sse_ps_op(c, pop, c->xmm[m.reg], src, p66);
        break; }
    case 0x5A: { /* CVTPS2PD / CVTPD2PS / CVTSS2SD / CVTSD2SS */
        if (pf3) { double x = (double)ld_f32(c->xmm[m.reg]); st_f64(c->xmm[m.reg], x); }
        else if (pf2) { double x = ld_f64(c->xmm[m.reg]); st_f32(c->xmm[m.reg], (float)x); }
        else if (p66) { xmm_load_mem128(d, &m, src); float out[4]; for (int i = 0; i < 2; i++) out[i] = (float)ld_f64(src + i * 8); memcpy(c->xmm[m.reg], out, 16); }
        else { xmm_load_mem128(d, &m, src); double out[2]; for (int i = 0; i < 2; i++) out[i] = (double)ld_f32(src + i * 4); memcpy(c->xmm[m.reg], out, 16); }
        break; }
    case 0x5B: { xmm_load_mem128(d, &m, src);
        if (p66) { float out[4]; for (int i = 0; i < 4; i++) { int32_t iv; memcpy(&iv, src + i * 4, 4); out[i] = (float)iv; } memcpy(c->xmm[m.reg], out, 16); }
        else if (pf3) { int32_t out[4]; for (int i = 0; i < 4; i++) out[i] = (int32_t)ld_f32(src + i * 4); memcpy(c->xmm[m.reg], out, 16); }
        else { int32_t out[4]; for (int i = 0; i < 4; i++) { float fv = ld_f32(src + i * 4); out[i] = (int32_t)(fv >= 0 ? fv + 0.5f : fv - 0.5f); } memcpy(c->xmm[m.reg], out, 16); }
        break; }
    case 0x6E: { uint32_t v = get_rm32(d, &m); memset(c->xmm[m.reg], 0, 16); memcpy(c->xmm[m.reg], &v, 4); break; } /* MOVD xmm, r/m32 */
    case 0x7E: {
        if (pf3) { uint8_t v[8] = {0}; xmm_load_mem128(d, &m, src); memcpy(v, src, 8); memset(c->xmm[m.reg], 0, 16); memcpy(c->xmm[m.reg], v, 8); break; } /* MOVQ xmm, xmm/m64 */
        if (m.is_mem) { if (mem_ok(c, m.addr, 4, 1)) memcpy(c->mem->base + m.addr, c->xmm[m.reg], 4); } else memcpy(&c->r[m.rm], c->xmm[m.reg], 4);
        break; } /* MOVD r/m32, xmm */
    case 0x6F: { xmm_load_mem128(d, &m, src); memcpy(c->xmm[m.reg], src, 16); break; } /* MOVDQA/MOVDQU load */
    case 0x7F: { xmm_store_mem(d, &m, c->xmm[m.reg], 16); break; } /* MOVDQA/MOVDQU store */
    case 0x70: { /* PSHUFD / PSHUFHW / PSHUFLW */
        xmm_load_mem128(d, &m, src); uint8_t imm = fetch8(d); uint8_t outv[16];
        if (pf2) { memcpy(outv, src, 8); for (int i = 0; i < 4; i++) { int s = (imm >> (i * 2)) & 3; memcpy(outv + 8 + i * 2, src + 8 + s * 2, 2); } }
        else if (pf3) { for (int i = 0; i < 4; i++) { int s = (imm >> (i * 2)) & 3; memcpy(outv + i * 2, src + s * 2, 2); } memcpy(outv + 8, src + 8, 8); }
        else { for (int i = 0; i < 4; i++) { int s = (imm >> (i * 2)) & 3; memcpy(outv + i * 4, src + s * 4, 4); } }
        memcpy(c->xmm[m.reg], outv, 16); break; }
    case 0x74: case 0x75: case 0x76: { /* PCMPEQB/W/D */
        int es = (op2 == 0x74) ? 1 : (op2 == 0x75) ? 2 : 4; xmm_load_mem128(d, &m, src);
        for (int i = 0; i < 16; i += es) { int eq = memcmp(c->xmm[m.reg] + i, src + i, (size_t)es) == 0; memset(c->xmm[m.reg] + i, eq ? 0xff : 0, (size_t)es); }
        break; }
    case 0xD7: { /* PMOVMSKB r32, xmm */
        uint32_t r = 0; for (int i = 0; i < 16; i++) r |= ((c->xmm[m.rm][i] >> 7) & 1u) << i; c->r[m.reg] = r; break; }
    case 0xEF: { xmm_load_mem128(d, &m, src); for (int i = 0; i < 16; i++) c->xmm[m.reg][i] ^= src[i]; break; } /* PXOR */
    case 0xEB: { xmm_load_mem128(d, &m, src); for (int i = 0; i < 16; i++) c->xmm[m.reg][i] |= src[i]; break; } /* POR */
    case 0xDB: { xmm_load_mem128(d, &m, src); for (int i = 0; i < 16; i++) c->xmm[m.reg][i] &= src[i]; break; } /* PAND */
    case 0xDF: { xmm_load_mem128(d, &m, src); for (int i = 0; i < 16; i++) c->xmm[m.reg][i] = (uint8_t)(~c->xmm[m.reg][i] & src[i]); break; } /* PANDN */
    case 0xFC: case 0xFD: case 0xFE: case 0xD4: case 0xF8: case 0xF9: case 0xFA: case 0xFB: { /* PADDB/W/D/Q, PSUBB/W/D/Q */
        int es = (op2 == 0xFC || op2 == 0xF8 || op2 == 0xD4) ? 1 : (op2 == 0xFD || op2 == 0xF9) ? 2 : (op2 == 0xFB || op2 == 0xFA || op2 == 0xFE) ? 4 : 0;
        if (es == 0) { /* PADDQ (66 D4) */
            xmm_load_mem128(d, &m, src); uint64_t a, b; memcpy(&a, c->xmm[m.reg], 8); memcpy(&b, src, 8); a += b; memcpy(c->xmm[m.reg], &a, 8);
            memcpy(&a, c->xmm[m.reg] + 8, 8); memcpy(&b, src + 8, 8); a += b; memcpy(c->xmm[m.reg] + 8, &a, 8); break; }
        xmm_load_mem128(d, &m, src); int add = (op2 == 0xFC || op2 == 0xFD || op2 == 0xFE || op2 == 0xD4);
        for (int i = 0; i < 16; i += es) { if (es == 1) { if (add) c->xmm[m.reg][i] = (uint8_t)(c->xmm[m.reg][i] + src[i]); else c->xmm[m.reg][i] = (uint8_t)(c->xmm[m.reg][i] - src[i]); }
            else if (es == 2) { uint16_t a, b; memcpy(&a, c->xmm[m.reg] + i, 2); memcpy(&b, src + i, 2); a = add ? (uint16_t)(a + b) : (uint16_t)(a - b); memcpy(c->xmm[m.reg] + i, &a, 2); }
            else { uint32_t a, b; memcpy(&a, c->xmm[m.reg] + i, 4); memcpy(&b, src + i, 4); a = add ? (a + b) : (a - b); memcpy(c->xmm[m.reg] + i, &a, 4); } }
        break; }
    case 0x71: case 0x72: case 0x73: { /* PSRLW/D/Q, PSRAW/D, PSLLW/D/Q, PSRLDQ/PSLLDQ imm8 */
        uint8_t imm = fetch8(d); uint8_t *a = c->xmm[m.rm];
        if (op2 == 0x73 && (m.reg == 3 || m.reg == 7)) { int cnt = imm & 0xff; uint8_t outv[16]; memset(outv, 0, 16);
            if (cnt < 16) { if (m.reg == 3) memcpy(outv, a + cnt, (size_t)(16 - cnt)); else memcpy(outv + cnt, a, (size_t)(16 - cnt)); } memcpy(a, outv, 16); break; }
        int es = (op2 == 0x71) ? 2 : (op2 == 0x72) ? 4 : 8;
        if (imm == 0) break;
        for (int i = 0; i < 16; i += es) {
            if (es == 2) { uint16_t v; memcpy(&v, a + i, 2); int16_t sv = (int16_t)v;
                if (m.reg == 2) v = (uint16_t)(v >> (imm & 15)); else if (m.reg == 4) v = (uint16_t)(sv >> (imm & 15)); else if (m.reg == 6) v = (uint16_t)(v << (imm & 15)); memcpy(a + i, &v, 2); }
            else if (es == 4) { uint32_t v; memcpy(&v, a + i, 4); int32_t sv = (int32_t)v;
                if (m.reg == 2) v = v >> (imm & 31); else if (m.reg == 4) v = (uint32_t)(sv >> (imm & 31)); else if (m.reg == 6) v = v << (imm & 31); memcpy(a + i, &v, 4); }
            else { uint64_t v; memcpy(&v, a + i, 8); if (m.reg == 2) v >>= (imm & 63); else if (m.reg == 6) v <<= (imm & 63); memcpy(a + i, &v, 8); } }
        break; }
    case 0xAE: { /* FXSAVE/FXRSTOR/LDMXCSR/STMXCSR/LFENCE/MFENCE/SFENCE/CLFLUSH */
        if (m.reg == 2) { if (m.is_mem && mem_ok(c, m.addr, 4, 0)) memcpy(&c->mxcsr, c->mem->base + m.addr, 4); }
        else if (m.reg == 3) { if (m.is_mem && mem_ok(c, m.addr, 4, 1)) memcpy(c->mem->base + m.addr, &c->mxcsr, 4); }
        break; }
    case 0xC2: { /* CMPPS/PD/SS/SD imm8 */
        uint8_t imm = fetch8(d); int scalar = pf3 || pf2, dbl = p66 || pf2;
        xmm_load_mem128(d, &m, src); int lane = dbl ? 8 : 4, cnt = scalar ? 1 : 16 / lane;
        for (int i = 0; i < cnt; i++) { double a = dbl ? ld_f64(c->xmm[m.reg] + i * lane) : (double)ld_f32(c->xmm[m.reg] + i * lane);
            double b = dbl ? ld_f64(src + i * lane) : (double)ld_f32(src + i * lane); int res = 0, un = (a != a || b != b);
            switch (imm & 7) { case 0: res = !un && a == b; break; case 1: res = !un && a < b; break; case 2: res = !un && a <= b; break; case 3: res = un; break; case 4: res = !un && !(a == b); break; case 5: res = !un && !(a < b); break; case 6: res = !un && !(a <= b); break; case 7: res = !un; break; }
            if (dbl) { uint64_t mask = res ? ~0ull : 0ull; memcpy(c->xmm[m.reg] + i * 8, &mask, 8); } else { uint32_t mask = res ? ~0u : 0u; memcpy(c->xmm[m.reg] + i * 4, &mask, 4); } }
        break; }
    case 0xC6: { /* SHUFPS/PD imm8 */
        uint8_t imm = fetch8(d); xmm_load_mem128(d, &m, src);
        if (p66) { uint64_t a = ld_f64(c->xmm[m.reg]), b = ld_f64(src); uint8_t outv[16]; uint64_t o0 = ((imm & 1) ? b : a), o1 = ((imm & 2) ? b : a); memcpy(outv, &o0, 8); memcpy(outv + 8, &o1, 8); memcpy(c->xmm[m.reg], outv, 16); }
        else { uint8_t outv[16], a[16]; memcpy(a, c->xmm[m.reg], 16); for (int i = 0; i < 4; i++) { int s = (imm >> (i * 2)) & 3; memcpy(outv + i * 4, s < 2 ? a + s * 4 : src + (s - 2) * 4, 4); } memcpy(c->xmm[m.reg], outv, 16); }
        break; }
    case 0xF0: { xmm_load_mem128(d, &m, src); memcpy(c->xmm[m.reg], src, 16); break; } /* LDDQU */
    case 0x60: case 0x61: case 0x62: case 0x63: case 0x64: case 0x65: case 0x66: case 0x67: case 0x68: case 0x69: case 0x6A: case 0x6B: case 0x6C: case 0x6D: { /* PUNPCK* / PACK* (subset: low-order bytes/halves) */
        xmm_load_mem128(d, &m, src); uint8_t outv[16], *a = c->xmm[m.reg]; int done = 0;
        if (op2 == 0x6C) { for (int i = 0; i < 8; i++) outv[i] = a[i]; for (int i = 0; i < 8; i++) outv[8 + i] = src[i]; done = 1; }
        else if (op2 == 0x6D) { memcpy(outv, a, 8); memcpy(outv + 8, src, 8); done = 1; }
        if (done) memcpy(a, outv, 16);
        break; }
    default: break;
    }
    return 0;
}
#endif
