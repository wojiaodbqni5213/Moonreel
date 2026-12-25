/* win32_crt.c — msvcrt.dll shims (cdecl) for the IA-32 compat prototype. C99. */
#include "vgemu/compat/win32_env.h"
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <time.h>
#include <errno.h>
#include <math.h>

#define CARG(i) x86_rd32(c, c->r[4] + 4u * (uint32_t)(i))
#define CRET(v) do { c->r[0] = (uint32_t)(v); return 0; } while (0)
static WinEnv *cenv(X86Cpu *c) { return ENV(c); }

typedef struct { char *p; size_t len, cap; } SB;
static void sb_reserve(SB *b, size_t extra) {
    if (b->len + extra + 1 <= b->cap) return;
    size_t nc = b->cap ? b->cap * 2 : 256; while (nc < b->len + extra + 1) nc *= 2;
    char *np = (char *)realloc(b->p, nc); if (!np) return; b->p = np; b->cap = nc;
}
static void sb_putn(SB *b, const char *s, size_t n) { sb_reserve(b, n); if (!b->p) return; memcpy(b->p + b->len, s, n); b->len += n; b->p[b->len] = 0; }
static void sb_puts(SB *b, const char *s) { sb_putn(b, s, strlen(s)); }
static uint32_t ap32(X86Cpu *c, uint32_t *ap) { uint32_t v = x86_rd32(c, *ap); *ap += 4; return v; }
static uint64_t ap64(X86Cpu *c, uint32_t *ap) { uint64_t v = 0; x86mem_read(c->mem, *ap, &v, 8); *ap += 8; return v; }

/* guest printf-style formatter: va_ptr points at first variadic slot */
static void guest_vformat(X86Cpu *c, uint32_t fmt_addr, uint32_t va_ptr, SB *out) {
    char fmt[1024]; x86_rd_cstr(c, fmt_addr, fmt, sizeof(fmt));
    uint32_t ap = va_ptr; const char *p = fmt;
    while (*p) {
        if (*p != '%') { sb_putn(out, p, 1); p++; continue; }
        p++; if (*p == '%') { sb_putn(out, "%", 1); p++; continue; }
        if (!*p) break;
        char spec[48]; int si = 0; spec[si++] = '%';
        while (*p && strchr("-+ #0", *p)) { if (si < 40) spec[si++] = *p; p++; }
        if (*p == '*') { int32_t w = (int32_t)ap32(c, &ap); si += snprintf(spec + si, sizeof(spec) - (size_t)si, "%d", w); p++; }
        else while (*p >= '0' && *p <= '9') { if (si < 40) spec[si++] = *p; p++; }
        if (*p == '.') { if (si < 40) spec[si++] = *p; p++; if (*p == '*') { int32_t pr = (int32_t)ap32(c, &ap); si += snprintf(spec + si, sizeof(spec) - (size_t)si, "%d", pr); p++; } else while (*p >= '0' && *p <= '9') { if (si < 40) spec[si++] = *p; p++; } }
        int lenmod = 0; /* 0 int, 1 long(32), 2 long long(64), 3 short, 4 char */
        if (*p == 'I' && p[1] == '6' && p[2] == '4') { lenmod = 2; p += 3; }
        else if (*p == 'I') { lenmod = 1; p++; }
        else if (*p == 'h') { if (p[1] == 'h') { lenmod = 4; p += 2; } else { lenmod = 3; p++; } }
        else if (*p == 'l') { if (p[1] == 'l') { lenmod = 2; p += 2; } else { lenmod = 1; p++; } }
        else if (*p == 'L' || *p == 'z' || *p == 'j' || *p == 't') { lenmod = (*p == 'L') ? 2 : 1; p++; }
        char conv = *p; if (!conv) break; p++;
        char hf[64]; memcpy(hf, spec, (size_t)si); hf[si] = 0; char *he = hf + si;
        char tmp[512];
        if (conv == 'd' || conv == 'i') {
            long long v; if (lenmod == 2) v = (long long)ap64(c, &ap); else { uint32_t a = ap32(c, &ap); v = (lenmod == 3) ? (int16_t)a : (lenmod == 4) ? (int8_t)a : (int32_t)a; }
            *he++ = 'l'; *he++ = 'l'; *he++ = 'd'; *he = 0; int n = snprintf(tmp, sizeof(tmp), hf, v); if (n > 0) sb_putn(out, tmp, (size_t)n);
        } else if (conv == 'u' || conv == 'o' || conv == 'x' || conv == 'X') {
            unsigned long long v; if (lenmod == 2) v = ap64(c, &ap); else { uint32_t a = ap32(c, &ap); v = (lenmod == 3) ? (uint16_t)a : (lenmod == 4) ? (uint8_t)a : a; }
            *he++ = 'l'; *he++ = 'l'; *he++ = conv; *he = 0; int n = snprintf(tmp, sizeof(tmp), hf, v); if (n > 0) sb_putn(out, tmp, (size_t)n);
        } else if (conv == 'c' || conv == 'C') {
            int chv = (int)ap32(c, &ap); *he++ = 'c'; *he = 0; int n = snprintf(tmp, sizeof(tmp), hf, chv); if (n > 0) sb_putn(out, tmp, (size_t)n);
        } else if (conv == 's' || conv == 'S') {
            uint32_t sp = ap32(c, &ap); char dummy[8] = "(null)"; char *gs = NULL;
            if (sp) { gs = (char *)malloc(65536); if (!gs || x86_rd_cstr(c, sp, gs, 65536) < 0) { if (gs) { gs[65535] = 0; } } }
            *he++ = 's'; *he = 0; int n = snprintf(tmp, sizeof(tmp), hf, sp ? (gs ? gs : "") : dummy); if (n > 0) { if (n < (int)sizeof(tmp)) sb_putn(out, tmp, (size_t)n); else { char *big = (char *)malloc((size_t)n + 1); if (big) { snprintf(big, (size_t)n + 1, hf, sp ? (gs ? gs : "") : dummy); sb_putn(out, big, (size_t)n); free(big); } } }
            free(gs);
        } else if (conv == 'p') {
            uint32_t v = ap32(c, &ap); int n = snprintf(tmp, sizeof(tmp), "0x%08X", v); if (n > 0) sb_putn(out, tmp, (size_t)n);
        } else if (conv == 'f' || conv == 'F' || conv == 'e' || conv == 'E' || conv == 'g' || conv == 'G') {
            uint64_t bits = ap64(c, &ap); double dv; memcpy(&dv, &bits, 8); *he++ = conv; *he = 0; int n = snprintf(tmp, sizeof(tmp), hf, dv); if (n > 0) sb_putn(out, tmp, (size_t)n);
        } else { /* unknown: emit raw */ sb_putn(out, hf, (size_t)si); sb_putn(out, &conv, 1); }
    }
    if (!out->p) { out->p = (char *)malloc(1); out->p[0] = 0; }
}

static int c_printf(X86Cpu *c, X86Thunk *t) { (void)t; SB b = {0}; guest_vformat(c, CARG(0), c->r[4] + 4u, &b); fwrite(b.p, 1, b.len, stdout); fflush(stdout); CRET((uint32_t)b.len); }
static int c_fprintf(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = cenv(c); int slot = -1; FILE *f = wfile_from_guest(e, CARG(0), &slot); SB b = {0}; guest_vformat(c, CARG(1), c->r[4] + 8u, &b);
    if (getenv("X86_TRACE_API")) { char dbg[80]; size_t dn = b.len < 60 ? b.len : 60; memcpy(dbg, b.p, dn); dbg[dn] = 0; for (size_t q = 0; q < dn; q++) if (dbg[q] == 10) dbg[q] = 124; fprintf(stderr, "[fprintf] caller=%08x len=%u text=%s\n", c->eip, (unsigned)b.len, dbg); }
    if (f) { fwrite(b.p, 1, b.len, f); if (f == stdout || f == stderr) fflush(f); e->bytes_written += b.len; } CRET((uint32_t)b.len); }
static int c_vfprintf(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = cenv(c); FILE *f = wfile_from_guest(e, CARG(0), NULL); SB b = {0}; guest_vformat(c, CARG(1), CARG(2), &b);
    if (f) { fwrite(b.p, 1, b.len, f); if (f == stdout || f == stderr) fflush(f); e->bytes_written += b.len; } CRET((uint32_t)b.len); }
static int c_sprintf(X86Cpu *c, X86Thunk *t) { (void)t; SB b = {0}; guest_vformat(c, CARG(1), c->r[4] + 8u, &b); x86mem_write(c->mem, CARG(0), b.p, (uint32_t)b.len + 1); uint32_t n = (uint32_t)b.len; free(b.p); CRET(n); }
static int c_vsnprintf(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t buf = CARG(0), cnt = CARG(1); SB b = {0}; guest_vformat(c, CARG(2), CARG(3), &b);
    if (cnt > 0) { uint32_t m = (uint32_t)b.len < cnt - 1 ? (uint32_t)b.len : cnt - 1; x86mem_write(c->mem, buf, b.p, m); x86_wr8(c, buf + m, 0); }
    uint32_t n = (uint32_t)b.len; free(b.p); CRET(n); }
static int c_vprintf(X86Cpu *c, X86Thunk *t) { (void)t; SB b = {0}; guest_vformat(c, CARG(0), CARG(1), &b); fwrite(b.p, 1, b.len, stdout); fflush(stdout); CRET((uint32_t)b.len); }
static int c_puts(X86Cpu *c, X86Thunk *t) { (void)t; char s[4096]; int n = x86_rd_cstr(c, CARG(0), s, sizeof(s)); if (n < 0) n = (int)strlen(s); fwrite(s, 1, (size_t)n, stdout); fputc('\n', stdout); fflush(stdout); CRET(0); }
static int c_fputc(X86Cpu *c, X86Thunk *t) { (void)t; int ch = (int)CARG(0); FILE *f = wfile_from_guest(cenv(c), CARG(1), NULL); if (!f) CRET(-1); int r = fputc(ch, f); if (f == stdout || f == stderr) fflush(f); CRET(r); }
static int c_putc(X86Cpu *c, X86Thunk *t) { return c_fputc(c, t); }
static int c_fputs(X86Cpu *c, X86Thunk *t) { (void)t; char s[4096]; int n = x86_rd_cstr(c, CARG(0), s, sizeof(s)); FILE *f = wfile_from_guest(cenv(c), CARG(1), NULL); if (!f) CRET(-1); if (n < 0) n = (int)strlen(s); CRET(fwrite(s, 1, (size_t)n, f) >= 0 ? 0 : -1); }
static int c_perror(X86Cpu *c, X86Thunk *t) { (void)t; char s[512] = {0}; x86_rd_cstr(c, CARG(0), s, sizeof(s)); fprintf(stderr, "%s: errno=%d\n", s, cenv(c)->errno_value); CRET(0); }
