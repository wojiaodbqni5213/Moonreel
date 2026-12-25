/* x86_fpu.inc — x87 subset emulation (host long double), included by x86_cpu.c */
#ifndef VG_X86_FPU_INC
#define VG_X86_FPU_INC
#include <math.h>

static inline long double *fpu_st(X86Cpu *c, int i) { return &c->st[(c->st_top + i) & 7]; }
static inline void fpu_push(X86Cpu *c, long double v) { c->st_top = (c->st_top - 1) & 7; c->st[c->st_top] = v; }
static inline void fpu_pop(X86Cpu *c) { c->st_top = (c->st_top + 1) & 7; }
static inline void fpu_swap(X86Cpu *c, int i) { long double *a = fpu_st(c, 0), *b = fpu_st(c, i); long double t = *a; *a = *b; *b = t; }
static int mrd(X86Cpu *c, uint32_t a, void *dst, uint32_t n) { if (!mem_ok(c, a, n, 0)) return 0; memcpy(dst, c->mem->base + a, n); return 1; }
static int mwr(X86Cpu *c, uint32_t a, const void *src, uint32_t n) { if (!mem_ok(c, a, n, 1)) return 0; memcpy(c->mem->base + a, src, n); return 1; }
static void fpu_cmp_fsw(X86Cpu *c, int res) { /* -1 <, 0 =, 1 >, 2 unordered */
    c->fsw &= ~((1u << 8) | (1u << 10) | (1u << 14));
    if (res == 2) c->fsw |= (1u << 8) | (1u << 10) | (1u << 14);
    else if (res == 0) c->fsw |= (1u << 14);
    else if (res < 0) c->fsw |= (1u << 8);
    c->eflags &= ~(ZF_BIT | PF_BIT | CF_BIT);
    if (res == 2) c->eflags |= ZF_BIT | PF_BIT | CF_BIT;
    else if (res == 0) c->eflags |= ZF_BIT;
    else if (res < 0) c->eflags |= CF_BIT;
}
static int fpu_cmp(long double a, long double b) { if (isnan(a) || isnan(b)) return 2; if (a < b) return -1; if (a > b) return 1; return 0; }
static long double fpu_round(X86Cpu *c, long double v) {
    int rc = (c->fcw >> 10) & 3;
    if (rc == 0) return rintl(v);
    if (rc == 1) return floorl(v);
    if (rc == 2) return ceill(v);
    return truncl(v);
}
static int32_t fpu_to_i32(X86Cpu *c, long double v) { return (int32_t)fpu_round(c, v); }
static int16_t fpu_to_i16(X86Cpu *c, long double v) { return (int16_t)fpu_round(c, v); }
static int64_t fpu_to_i64(X86Cpu *c, long double v) { return (int64_t)fpu_round(c, v); }

static int x87_exec(Dec *d, uint8_t op) {
    X86Cpu *c = d->c; ModRM m; decode_modrm(d, &m);
    if (d->fault) return -1;
    int isreg = (m.mod == 3);
    int reg = m.reg, rm = m.rm, sub = (reg << 3) | rm;
    long double tmp = 0; float f32; double f64; uint16_t w16; uint32_t w32; uint64_t w64;
    #define FADD_SUB(tmpv) do { long double t_ = (tmpv); switch (reg) { \
        case 0: *fpu_st(c, 0) += t_; break; case 1: *fpu_st(c, 0) *= t_; break; \
        case 2: fpu_cmp_fsw(c, fpu_cmp(*fpu_st(c, 0), t_)); break; \
        case 3: fpu_cmp_fsw(c, fpu_cmp(*fpu_st(c, 0), t_)); fpu_pop(c); break; \
        case 4: *fpu_st(c, 0) -= t_; break; case 5: *fpu_st(c, 0) = t_ - *fpu_st(c, 0); break; \
        case 6: *fpu_st(c, 0) /= t_; break; case 7: *fpu_st(c, 0) = t_ / *fpu_st(c, 0); break; } } while (0)
    switch (op) {
    case 0xD8:
        if (!isreg) { mrd(c, m.addr, &f32, 4); tmp = f32; FADD_SUB(tmp); }
        else FADD_SUB(*fpu_st(c, rm));
        break;
    case 0xD9:
        if (!isreg) {
            switch (reg) {
            case 0: mrd(c, m.addr, &f32, 4); fpu_push(c, f32); break;
            case 2: f32 = (float)*fpu_st(c, 0); mwr(c, m.addr, &f32, 4); break;
            case 3: f32 = (float)*fpu_st(c, 0); mwr(c, m.addr, &f32, 4); fpu_pop(c); break;
            case 4: { uint8_t z[28] = {0}; mwr(c, m.addr, z, 28); break; }
            case 5: mrd(c, m.addr, &w16, 2); c->fcw = w16; break;
            case 6: { uint8_t z[28] = {0}; memcpy(z + 24, &c->fsw, 2); mwr(c, m.addr, z, 28); break; }
            case 7: mwr(c, m.addr, &c->fcw, 2); break; }
        } else if (reg == 0) fpu_push(c, *fpu_st(c, rm));
        else if (reg == 1) fpu_swap(c, rm);
        else switch (sub) {
            case 0x20: *fpu_st(c, 0) = -(*fpu_st(c, 0)); break;            /* fchs */
            case 0x21: *fpu_st(c, 0) = fabsl(*fpu_st(c, 0)); break;        /* fabs */
            case 0x24: fpu_cmp_fsw(c, fpu_cmp(*fpu_st(c, 0), 0.0L)); break; /* ftst */
            case 0x25: c->fsw &= ~0x4500u; break;                            /* fxam approx */
            case 0x28: fpu_push(c, 1.0L); break;                             /* fld1 */
            case 0x29: fpu_push(c, log2l(10.0L)); break;                     /* fldl2t */
            case 0x2A: fpu_push(c, log2l(expl(1.0L))); break;                /* fldl2e */
            case 0x2B: fpu_push(c, 3.14159265358979323846L); break;          /* fldpi */
            case 0x2C: fpu_push(c, log10l(2.0L)); break;                     /* fldlg2 */
            case 0x2D: fpu_push(c, logl(2.0L)); break;                       /* fldln2 */
            case 0x2E: fpu_push(c, 0.0L); break;                             /* fldz */
            case 0x30: *fpu_st(c, 0) = powl(2.0L, *fpu_st(c, 0)) - 1.0L; break; /* f2xm1 */
            case 0x31: { long double x = *fpu_st(c, 0), y = *fpu_st(c, 1); *fpu_st(c, 1) = y * log2l(x); fpu_pop(c); break; } /* fyl2x */
            case 0x32: *fpu_st(c, 0) = tanl(*fpu_st(c, 0)); break;           /* fptan approx */
            case 0x33: { long double x = *fpu_st(c, 0), y = *fpu_st(c, 1); *fpu_st(c, 1) = atan2l(y, x); fpu_pop(c); break; } /* fpatan */
            case 0x34: { long double x = *fpu_st(c, 0); fpu_push(c, (x == 0) ? INFINITY : 1.0L / x); *fpu_st(c, 1) = (x < 0) ? -1.0L : 1.0L; break; } /* fxtract */
            case 0x36: c->st_top = (c->st_top + 1) & 7; break;               /* fdecstp */
            case 0x37: c->st_top = (c->st_top - 1) & 7; break;               /* fincstp */
            case 0x3A: *fpu_st(c, 0) = sqrtl(*fpu_st(c, 0)); break;          /* fsqrt */
            case 0x3C: *fpu_st(c, 0) = fpu_round(c, *fpu_st(c, 0)); break;   /* frndint */
            case 0x3D: { long double x = *fpu_st(c, 0), y = *fpu_st(c, 1); *fpu_st(c, 1) = y * powl(2.0L, truncl(x)); fpu_pop(c); break; } /* fscale */
            case 0x3E: *fpu_st(c, 0) = sinl(*fpu_st(c, 0)); break;           /* fsin */
            case 0x3F: *fpu_st(c, 0) = cosl(*fpu_st(c, 0)); break;           /* fcos */
            default: break;
        }
        break;
    case 0xDA:
        if (!isreg) { mrd(c, m.addr, &w32, 4); tmp = (int32_t)w32; FADD_SUB(tmp); }
        else if (sub == 0x29) { fpu_cmp_fsw(c, fpu_cmp(*fpu_st(c, 0), *fpu_st(c, 1))); fpu_pop(c); fpu_pop(c); } /* fucompp */
        else if (reg <= 3) {
            int cf = (c->eflags & CF_BIT) != 0, zf = (c->eflags & ZF_BIT) != 0, pf = (c->eflags & PF_BIT) != 0;
            int take = (reg == 0) ? cf : (reg == 1) ? zf : (reg == 2) ? (cf || zf) : pf;
            if (take) *fpu_st(c, 0) = *fpu_st(c, rm);
        }
        break;
    case 0xDB:
        if (!isreg) {
            switch (reg) {
            case 0: mrd(c, m.addr, &w32, 4); fpu_push(c, (int32_t)w32); break;
            case 1: w32 = (uint32_t)fpu_to_i32(c, *fpu_st(c, 0)); mwr(c, m.addr, &w32, 4); fpu_pop(c); break;
            case 2: w32 = (uint32_t)fpu_to_i32(c, *fpu_st(c, 0)); mwr(c, m.addr, &w32, 4); break;
            case 3: w32 = (uint32_t)fpu_to_i32(c, *fpu_st(c, 0)); mwr(c, m.addr, &w32, 4); fpu_pop(c); break;
            case 5: { long double v = 0; mrd(c, m.addr, &v, 10); fpu_push(c, v); break; }
            case 7: { long double v = *fpu_st(c, 0); mwr(c, m.addr, &v, 10); fpu_pop(c); break; }
            default: break; }
        } else if (sub == 0x22) { c->fsw &= ~0x3800u; }                     /* fclex */
        else if (sub == 0x23) { c->fcw = 0x037Fu; c->fsw = 0; c->st_top = 0; } /* fninit */
        else if (reg <= 3) {
            int cf = (c->eflags & CF_BIT) != 0, zf = (c->eflags & ZF_BIT) != 0, pf = (c->eflags & PF_BIT) != 0;
            int take = (reg == 0) ? !cf : (reg == 1) ? !zf : (reg == 2) ? !(cf || zf) : !pf;
            if (take) *fpu_st(c, 0) = *fpu_st(c, rm);
        }
        break;
    case 0xDC:
        if (!isreg) { mrd(c, m.addr, &f64, 8); tmp = f64; FADD_SUB(tmp); }
        else {
            long double a = *fpu_st(c, 0), b = *fpu_st(c, rm);
            switch (reg) { case 0: *fpu_st(c, rm) = b + a; break; case 1: *fpu_st(c, rm) = b * a; break;
                case 4: *fpu_st(c, rm) = a - b; break; case 5: *fpu_st(c, rm) = b - a; break;
                case 6: *fpu_st(c, rm) = a / b; break; case 7: *fpu_st(c, rm) = b / a; break; default: break; }
        }
        break;
    case 0xDD:
        if (!isreg) {
            switch (reg) {
            case 0: mrd(c, m.addr, &f64, 8); fpu_push(c, f64); break;
            case 1: w64 = (uint64_t)fpu_to_i64(c, *fpu_st(c, 0)); mwr(c, m.addr, &w64, 8); fpu_pop(c); break;
            case 2: f64 = (double)*fpu_st(c, 0); mwr(c, m.addr, &f64, 8); break;
            case 3: f64 = (double)*fpu_st(c, 0); mwr(c, m.addr, &f64, 8); fpu_pop(c); break;
            case 7: w16 = c->fsw; mwr(c, m.addr, &w16, 2); break; default: break; }
        } else if (reg == 2) *fpu_st(c, rm) = *fpu_st(c, 0);
        else if (reg == 3) { *fpu_st(c, rm) = *fpu_st(c, 0); fpu_pop(c); }
        else if (reg == 4) fpu_cmp_fsw(c, fpu_cmp(*fpu_st(c, 0), *fpu_st(c, rm)));
        else if (reg == 5) { fpu_cmp_fsw(c, fpu_cmp(*fpu_st(c, 0), *fpu_st(c, rm))); fpu_pop(c); }
        break;
    case 0xDE:
        if (!isreg) { mrd(c, m.addr, &w16, 2); tmp = (int16_t)w16; FADD_SUB(tmp); }
        else if (reg == 3 && rm == 1) { fpu_cmp_fsw(c, fpu_cmp(*fpu_st(c, 0), *fpu_st(c, 1))); fpu_pop(c); fpu_pop(c); } /* fcompp */
        else {
            long double a = *fpu_st(c, 0);
            switch (reg) { case 0: *fpu_st(c, rm) = *fpu_st(c, rm) + a; fpu_pop(c); break;
                case 1: *fpu_st(c, rm) = *fpu_st(c, rm) * a; fpu_pop(c); break;
                case 4: *fpu_st(c, rm) = a - *fpu_st(c, rm); fpu_pop(c); break;
                case 5: *fpu_st(c, rm) = *fpu_st(c, rm) - a; fpu_pop(c); break;
                case 6: *fpu_st(c, rm) = a / *fpu_st(c, rm); fpu_pop(c); break;
                case 7: *fpu_st(c, rm) = *fpu_st(c, rm) / a; fpu_pop(c); break; default: break; }
        }
        break;
    case 0xDF:
        if (!isreg) {
            switch (reg) {
            case 0: mrd(c, m.addr, &w16, 2); fpu_push(c, (int16_t)w16); break;
            case 1: w16 = (uint16_t)fpu_to_i16(c, *fpu_st(c, 0)); mwr(c, m.addr, &w16, 2); fpu_pop(c); break;
            case 2: w16 = (uint16_t)fpu_to_i16(c, *fpu_st(c, 0)); mwr(c, m.addr, &w16, 2); break;
            case 3: w16 = (uint16_t)fpu_to_i16(c, *fpu_st(c, 0)); mwr(c, m.addr, &w16, 2); fpu_pop(c); break;
            case 5: mrd(c, m.addr, &w64, 8); fpu_push(c, (long double)(int64_t)w64); break;
            case 7: w64 = (uint64_t)fpu_to_i64(c, *fpu_st(c, 0)); mwr(c, m.addr, &w64, 8); fpu_pop(c); break;
            default: break; }
        } else if (reg == 4 && rm == 0) set_r(c, 0, 16, c->fsw & 0xffffu); /* fnstsw ax */
        else if ((reg == 5 || reg == 6) && rm == 0) { fpu_cmp_fsw(c, fpu_cmp(*fpu_st(c, 0), *fpu_st(c, rm))); fpu_pop(c); } /* fucomip/fcomip */
        break;
    }
    #undef FADD_SUB
    return 0;
}
#endif
