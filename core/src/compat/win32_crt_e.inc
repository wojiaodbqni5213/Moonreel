/* win32_crt_e.inc — R11: msvcrt extensions used by real VN tools: wide strings, snprintf, sscanf, fopen_s/strcpy_s,
 * qsort/bsearch, rand/srand/time/clock, strtod/atof, 64-bit int conversions, strtok/strspn, file helpers, math. */
static int c_snprintf(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t buf = CARG(0), cnt = CARG(1); SB b = {0}; guest_vformat(c, CARG(2), c->r[4] + 12u, &b);
    if (cnt > 0) { uint32_t m = (uint32_t)b.len < cnt - 1 ? (uint32_t)b.len : cnt - 1; x86mem_write(c->mem, buf, b.p, m); x86_wr8(c, buf + m, 0); }
    uint32_t n = (uint32_t)b.len; free(b.p); CRET(n); }
static int c_sscanf(X86Cpu *c, X86Thunk *t) {
    (void)t; char src[2048], fmt[256]; if (x86_rd_cstr(c, CARG(0), src, sizeof(src)) < 0) src[sizeof(src) - 1] = 0; x86_rd_cstr(c, CARG(1), fmt, sizeof(fmt));
    uint32_t ap = c->r[4] + 8u; /* after return-address pop: arg0 str @+0, arg1 fmt @+4, first vararg @+8 */ const char *s = src, *p = fmt; int matched = 0, consumed_chars = 0;
    while (*p) {
        if (isspace((unsigned char)*p)) { while (isspace((unsigned char)*p)) p++; while (isspace((unsigned char)*s)) s++; continue; }
        if (*p != '%') { if (*s != *p) break; s++; p++; consumed_chars++; continue; }
        p++; if (*p == '%') { if (*s != '%') break; s++; p++; continue; }
        if (*p == '*') { /* suppressed: skip token */ p++; while (*s && !isspace((unsigned char)*s)) s++; continue; }
        int width = 0; while (*p >= '0' && *p <= '9') { width = width * 10 + (*p - '0'); p++; }
        int lm = 0; if (*p == 'l') { if (p[1] == 'l') { lm = 2; p += 2; } else { lm = 1; p++; } } else if (*p == 'h') { lm = -1; p++; }
        char conv = *p; if (!conv) break; p++;
        while (isspace((unsigned char)*s)) s++;
        if (!*s && conv != 'c') break;
        char tok[512]; int tl = 0;
        if (conv == 'd' || conv == 'i' || conv == 'u' || conv == 'x' || conv == 'X' || conv == 'o') {
            if (width == 0 || width > 500) width = 500; while (tl < width && *s && !isspace((unsigned char)*s) && tl < (int)sizeof(tok) - 1) tok[tl++] = *s++;
            tok[tl] = 0; char *end = NULL; int base = conv == 'x' || conv == 'X' ? 16 : conv == 'o' ? 8 : (conv == 'i' ? 0 : 10);
            long long v = (conv == 'u' || conv == 'x' || conv == 'X' || conv == 'o') ? (long long)strtoull(tok, &end, base) : strtoll(tok, &end, base);
            if (end == tok) break; uint32_t dst = ap32(c, &ap);
            if (lm == 2) { uint64_t q = (uint64_t)v; x86mem_write(c->mem, dst, &q, 8); } else if (lm == -1) { uint16_t w = (uint16_t)v; x86mem_write(c->mem, dst, &w, 2); } else { uint32_t d = (uint32_t)v; x86mem_write(c->mem, dst, &d, 4); }
            matched++; consumed_chars += tl;
        } else if (conv == 's') {
            if (width == 0 || width > 500) width = 500; while (tl < width && *s && !isspace((unsigned char)*s)) tok[tl++] = *s++; tok[tl] = 0;
            uint32_t dst = ap32(c, &ap); x86mem_write(c->mem, dst, tok, (uint32_t)tl + 1); matched++; consumed_chars += tl;
        } else if (conv == 'c') {
            if (width == 0) width = 1; for (int k = 0; k < width && *s; k++) tok[tl++] = *s++; uint32_t dst = ap32(c, &ap); x86mem_write(c->mem, dst, tok, (uint32_t)tl); matched++; consumed_chars += tl;
        } else if (conv == 'f' || conv == 'g' || conv == 'e' || conv == 'F' || conv == 'G' || conv == 'E') {
            if (width == 0 || width > 500) width = 500; while (tl < width && *s && !isspace((unsigned char)*s) && tl < (int)sizeof(tok) - 1) tok[tl++] = *s++; tok[tl] = 0;
            char *end = NULL; double d = strtod(tok, &end); if (end == tok) break; uint32_t dst = ap32(c, &ap);
            if (lm == 1) { float f = (float)d; uint32_t fb; memcpy(&fb, &f, 4); x86mem_write(c->mem, dst, &fb, 4); } else { uint64_t bits; memcpy(&bits, &d, 8); x86mem_write(c->mem, dst, &bits, 8); }
            matched++; consumed_chars += tl;
        } else break;
    }
    CRET((uint32_t)matched);
}
/* ---- string functions ---- */
static int c_strnlen(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t s = CARG(0), maxn = CARG(1), i = 0; while (i < maxn && x86_rd8(c, s + i)) i++; CRET(i); }
static int c_strspn(X86Cpu *c, X86Thunk *t) { (void)t; char s[1024], a[256]; x86_rd_cstr(c, CARG(0), s, sizeof(s)); x86_rd_cstr(c, CARG(1), a, sizeof(a)); CRET((uint32_t)strspn(s, a)); }
static int c_strcspn(X86Cpu *c, X86Thunk *t) { (void)t; char s[1024], a[256]; x86_rd_cstr(c, CARG(0), s, sizeof(s)); x86_rd_cstr(c, CARG(1), a, sizeof(a)); CRET((uint32_t)strcspn(s, a)); }
static int c_strpbrk(X86Cpu *c, X86Thunk *t) { (void)t; char s[2048], a[256]; x86_rd_cstr(c, CARG(0), s, sizeof(s)); x86_rd_cstr(c, CARG(1), a, sizeof(a)); char *r = strpbrk(s, a); CRET(r ? CARG(0) + (uint32_t)(r - s) : 0u); }
static int c_strtok(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = cenv(c); static char save[1024]; static int have = 0;
    if (CARG(0) && CARG(1) == 0) { x86_rd_cstr(c, CARG(0), save, sizeof(save)); have = 1; } char del[256]; x86_rd_cstr(c, CARG(1), del, sizeof(del)); if (!have) CRET(0);
    char *tok = strtok(save, del); if (!tok) { have = 0; CRET(0); } uint32_t p = wmalloc_str(e, tok); memmove(save, tok + strlen(tok) + 1, strlen(tok + strlen(tok) + 1) + 1); CRET(p); }
static int c_strlwr(X86Cpu *c, X86Thunk *t) { (void)t; char b[2048]; int n = x86_rd_cstr(c, CARG(0), b, sizeof(b)); if (n < 0) n = (int)strlen(b); for (int i = 0; i < n; i++) b[i] = (char)tolower((unsigned char)b[i]); x86_wr_cstr(c, CARG(0), b, sizeof(b)); CRET(CARG(0)); }
static int c_strupr(X86Cpu *c, X86Thunk *t) { (void)t; char b[2048]; int n = x86_rd_cstr(c, CARG(0), b, sizeof(b)); if (n < 0) n = (int)strlen(b); for (int i = 0; i < n; i++) b[i] = (char)toupper((unsigned char)b[i]); x86_wr_cstr(c, CARG(0), b, sizeof(b)); CRET(CARG(0)); }
static int c_strrev(X86Cpu *c, X86Thunk *t) { (void)t; char b[2048]; int n = x86_rd_cstr(c, CARG(0), b, sizeof(b)); if (n < 0) n = (int)strlen(b); for (int i = 0; i < n / 2; i++) { char tmp = b[i]; b[i] = b[n - 1 - i]; b[n - 1 - i] = tmp; } x86_wr_cstr(c, CARG(0), b, sizeof(b)); CRET(CARG(0)); }
static int c_isprint(X86Cpu *c, X86Thunk *t) { (void)t; CRET(isprint((int)(CARG(0) & 0xff)) ? 1u : 0u); }
static int c_ispunct(X86Cpu *c, X86Thunk *t) { (void)t; CRET(ispunct((int)(CARG(0) & 0xff)) ? 1u : 0u); }
static int c_iscntrl(X86Cpu *c, X86Thunk *t) { (void)t; CRET(iscntrl((int)(CARG(0) & 0xff)) ? 1u : 0u); }
static int c_isgraph(X86Cpu *c, X86Thunk *t) { (void)t; CRET(isgraph((int)(CARG(0) & 0xff)) ? 1u : 0u); }
/* ---- secure CRT (_s) helpers ---- */
static int c_strcpy_s(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t dst = CARG(0), sz = CARG(1), src = CARG(2); char b[2048]; x86_rd_cstr(c, src, b, sizeof(b)); size_t l = strlen(b) + 1;
    if (sz == 0 || l > sz) { if (sz) x86_wr8(c, dst, 0); CRET(34u); } x86mem_write(c->mem, dst, b, (uint32_t)l); CRET(0); }
static int c_strncpy_s(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t dst = CARG(0), sz = CARG(1), src = CARG(2), cnt = CARG(3); char b[2048]; x86_rd_cstr(c, src, b, sizeof(b)); size_t l = strlen(b);
    if (cnt != 0xFFFFFFFFu && l > cnt) l = cnt; if (sz == 0 || l + 1 > sz) { if (sz) x86_wr8(c, dst, 0); CRET(34u); } x86mem_write(c->mem, dst, b, (uint32_t)l); x86_wr8(c, dst + (uint32_t)l, 0); CRET(0); }
static int c_strcat_s(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t dst = CARG(0), sz = CARG(1), src = CARG(2); char a[2048], b[1024]; x86_rd_cstr(c, dst, a, sizeof(a)); x86_rd_cstr(c, src, b, sizeof(b));
    size_t la = strlen(a), lb = strlen(b); if (sz == 0 || la + lb + 1 > sz) { if (sz) x86_wr8(c, dst, 0); CRET(34u); } memcpy(a + la, b, lb + 1); x86mem_write(c->mem, dst, a, (uint32_t)(la + lb + 1)); CRET(0); }
static int c_memcpy_s(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t dst = CARG(0), dsz = CARG(1), src = CARG(2), cnt = CARG(3); if (cnt > dsz) CRET(34u);
    if (cnt) { uint8_t *tmp = (uint8_t *)malloc(cnt); if (!tmp) CRET(12u); if (x86mem_read(c->mem, src, tmp, cnt) != 0) { free(tmp); CRET(5u); } x86mem_write(c->mem, dst, tmp, cnt); free(tmp); } CRET(0); }
static int c_fopen_s(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = cenv(c); uint32_t ppf = CARG(0); char path[512], mode[16]; x86_rd_cstr(c, CARG(1), path, sizeof(path)); x86_rd_cstr(c, CARG(2), mode, sizeof(mode));
    if (ppf) x86_wr32(c, ppf, 0); FILE *f = fopen(path, mode); if (!f) { e->errno_value = 2; CRET(2u); } int slot = wfile_new(e, f, path, 0); if (slot < 0) { fclose(f); CRET(24u); }
    if (ppf) x86_wr32(c, ppf, wfile_alloc_guest(e, slot)); CRET(0); }
/* ---- number conversions ---- */
static int c_atof(X86Cpu *c, X86Thunk *t) { (void)t; char b[128]; x86_rd_cstr(c, CARG(0), b, sizeof(b)); x86_fpu_push_double(c, atof(b)); return 0; }
static int c_strtod(X86Cpu *c, X86Thunk *t) { (void)t; char b[128]; x86_rd_cstr(c, CARG(0), b, sizeof(b)); char *end = NULL; double d = strtod(b, &end); if (CARG(1)) x86_wr32(c, CARG(1), (uint32_t)(CARG(0) + (uint32_t)(end - b))); x86_fpu_push_double(c, d); return 0; }
static int c_atoi64(X86Cpu *c, X86Thunk *t) { (void)t; char b[128]; x86_rd_cstr(c, CARG(0), b, sizeof(b)); long long v = strtoll(b, NULL, 10); c->r[0] = (uint32_t)v; c->r[2] = (uint32_t)((uint64_t)v >> 32); return 0; }
static int c_strtoi64(X86Cpu *c, X86Thunk *t) { (void)t; char b[128]; x86_rd_cstr(c, CARG(0), b, sizeof(b)); char *end = NULL; long long v = strtoll(b, &end, (int)CARG(2)); if (CARG(1)) x86_wr32(c, CARG(1), (uint32_t)(CARG(0) + (uint32_t)(end - b))); c->r[0] = (uint32_t)v; c->r[2] = (uint32_t)((uint64_t)v >> 32); return 0; }
static int c_strtoui64(X86Cpu *c, X86Thunk *t) { (void)t; char b[128]; x86_rd_cstr(c, CARG(0), b, sizeof(b)); char *end = NULL; unsigned long long v = strtoull(b, &end, (int)CARG(2)); if (CARG(1)) x86_wr32(c, CARG(1), (uint32_t)(CARG(0) + (uint32_t)(end - b))); c->r[0] = (uint32_t)v; c->r[2] = (uint32_t)(v >> 32); return 0; }
static int c_itoa32(X86Cpu *c, X86Thunk *t, int is_signed) { (void)t; char b[80]; int radix = (int)CARG(2); int32_t v = (int32_t)CARG(0); if (radix < 2 || radix > 36) radix = 10;
    if (is_signed) snprintf(b, sizeof(b), "%lld", (long long)v); else { char t2[80]; int i = 0; unsigned u = CARG(0); if (u == 0) t2[i++] = '0'; while (u && i < 78) { unsigned d = u % (unsigned)radix; t2[i++] = (char)(d < 10 ? '0' + d : 'a' + d - 10); u /= (unsigned)radix; } int k = 0; while (i > 0) b[k++] = t2[--i]; b[k] = 0; }
    if (is_signed && radix != 10) { char t2[80]; int i = 0; unsigned u = (unsigned)v; if (u == 0) t2[i++] = '0'; while (u && i < 78) { unsigned d = u % (unsigned)radix; t2[i++] = (char)(d < 10 ? '0' + d : 'a' + d - 10); u /= (unsigned)radix; } int k = 0; while (i > 0) b[k++] = t2[--i]; b[k] = 0; }
    x86mem_write(c->mem, CARG(1), b, (uint32_t)strlen(b) + 1); CRET(CARG(1)); }
static int c_itoa(X86Cpu *c, X86Thunk *t) { return c_itoa32(c, t, 1); }
static int c_ultoa(X86Cpu *c, X86Thunk *t) { return c_itoa32(c, t, 0); }
static int c_itow(X86Cpu *c, X86Thunk *t) { (void)t; char b[80]; snprintf(b, sizeof(b), "%d", (int32_t)CARG(0)); uint32_t out = CARG(1); size_t l = strlen(b); for (size_t i = 0; i <= l; i++) x86_wr16(c, out + (uint32_t)i * 2, (uint16_t)(uint8_t)b[i]); CRET(out); }
static int c_ultow(X86Cpu *c, X86Thunk *t) { (void)t; char b[80]; snprintf(b, sizeof(b), "%u", CARG(0)); uint32_t out = CARG(1); size_t l = strlen(b); for (size_t i = 0; i <= l; i++) x86_wr16(c, out + (uint32_t)i * 2, (uint16_t)(uint8_t)b[i]); CRET(out); }
static int c_i64toa(X86Cpu *c, X86Thunk *t) { (void)t; int64_t v = (int64_t)((uint64_t)CARG(0) | ((uint64_t)CARG(1) << 32)); char b[96]; snprintf(b, sizeof(b), "%lld", (long long)v); x86mem_write(c->mem, CARG(2), b, (uint32_t)strlen(b) + 1); CRET(CARG(2)); }
static int c_i64tow(X86Cpu *c, X86Thunk *t) { (void)t; int64_t v = (int64_t)((uint64_t)CARG(0) | ((uint64_t)CARG(1) << 32)); char b[96]; snprintf(b, sizeof(b), "%lld", (long long)v); uint32_t out = CARG(2); size_t l = strlen(b); for (size_t i = 0; i <= l; i++) x86_wr16(c, out + (uint32_t)i * 2, (uint16_t)(uint8_t)b[i]); CRET(out); }
/* ---- wide strings ---- */
static int c_wcslen(X86Cpu *c, X86Thunk *t) { (void)t; uint16_t w[2048]; int n = x86_rd_wstr(c, CARG(0), w, 2048); CRET(n < 0 ? 2047u : (uint32_t)n); }
static int c_wcscpy(X86Cpu *c, X86Thunk *t) { (void)t; uint16_t w[2048]; x86_rd_wstr(c, CARG(1), w, 2048); size_t l = 0; while (l < 2047 && w[l]) l++; x86mem_write(c->mem, CARG(0), w, (uint32_t)(l + 1) * 2); CRET(CARG(0)); }
static int c_wcsncpy(X86Cpu *c, X86Thunk *t) { (void)t; uint16_t w[2048]; x86_rd_wstr(c, CARG(1), w, 2048); uint32_t n = CARG(2); size_t l = 0; while (l < 2047 && w[l]) l++;
    uint32_t cp = l < n ? (uint32_t)l : n; uint16_t z[2048]; memset(z, 0, sizeof(z)); memcpy(z, w, cp * 2); uint32_t wn = n < 2048 ? n : 2048; if (wn > 0) x86mem_write(c->mem, CARG(0), z, wn * 2); CRET(CARG(0)); }
static int c_wcscat(X86Cpu *c, X86Thunk *t) { (void)t; uint16_t a[2048], b[2048]; x86_rd_wstr(c, CARG(0), a, 2048); x86_rd_wstr(c, CARG(1), b, 2048); size_t la = 0; while (la < 2047 && a[la]) la++;
    size_t lb = 0; while (lb < 2047 - la && b[lb]) { a[la + lb] = b[lb]; lb++; } a[la + lb] = 0; x86mem_write(c->mem, CARG(0), a, (uint32_t)(la + lb + 1) * 2); CRET(CARG(0)); }
static int c_wcsncmp(X86Cpu *c, X86Thunk *t) { (void)t; uint16_t a[2048], b[2048]; x86_rd_wstr(c, CARG(0), a, 2048); x86_rd_wstr(c, CARG(1), b, 2048); uint32_t n = CARG(2);
    for (uint32_t i = 0; i < n; i++) { if (a[i] != b[i] || !a[i]) CRET((uint32_t)(int32_t)((int)a[i] - (int)b[i])); } CRET(0); }
static int c_wcscmp(X86Cpu *c, X86Thunk *t) { (void)t; uint16_t a[2048], b[2048]; x86_rd_wstr(c, CARG(0), a, 2048); x86_rd_wstr(c, CARG(1), b, 2048); size_t i = 0; while (a[i] && a[i] == b[i]) i++; CRET((uint32_t)(int32_t)((int)a[i] - (int)b[i])); }
static int c__wcsicmp(X86Cpu *c, X86Thunk *t) { (void)t; uint16_t a[2048], b[2048]; x86_rd_wstr(c, CARG(0), a, 2048); x86_rd_wstr(c, CARG(1), b, 2048); size_t i = 0;
    for (;; i++) { int x = tolower((int)(a[i] & 0xff)), y = tolower((int)(b[i] & 0xff)); if (x != y || !x) CRET((uint32_t)(int32_t)(x - y)); } }
static int c_wcsstr(X86Cpu *c, X86Thunk *t) { (void)t; uint16_t h[2048], n[512]; x86_rd_wstr(c, CARG(0), h, 2048); x86_rd_wstr(c, CARG(1), n, 512); size_t hl = 0, nl = 0; while (h[hl]) hl++; while (n[nl]) nl++;
    if (nl == 0) CRET(CARG(0)); for (size_t i = 0; i + nl <= hl; i++) { size_t k = 0; while (k < nl && h[i + k] == n[k]) k++; if (k == nl) CRET(CARG(0) + (uint32_t)i * 2); } CRET(0); }
static int c_wcschr(X86Cpu *c, X86Thunk *t) { (void)t; uint16_t h[2048]; x86_rd_wstr(c, CARG(0), h, 2048); uint16_t ch = (uint16_t)CARG(1); for (size_t i = 0; i < 2048; i++) { if (h[i] == ch) CRET(CARG(0) + (uint32_t)i * 2); if (!h[i]) break; } CRET(0); }
static int c__wcsdup(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = cenv(c); uint16_t w[2048]; int n = x86_rd_wstr(c, CARG(0), w, 2048); if (n < 0) n = 2047; uint32_t p = wmalloc(e, (uint32_t)(n + 1) * 2); x86mem_write(c->mem, p, w, (uint32_t)(n + 1) * 2); CRET(p); }
/* ---- rand / time ---- */
static uint32_t g_vg_rand_state = 1;
static int c_rand(X86Cpu *c, X86Thunk *t) { (void)t; g_vg_rand_state = g_vg_rand_state * 1103515245u + 12345u; CRET((g_vg_rand_state >> 16) & 0x7FFFu); }
static int c_srand(X86Cpu *c, X86Thunk *t) { (void)t; g_vg_rand_state = CARG(0); CRET(0); }
static int c_time(X86Cpu *c, X86Thunk *t) { (void)t; int64_t tt = (int64_t)time(NULL); uint32_t p = CARG(0); if (p) x86_wr32(c, p, (uint32_t)tt); CRET((uint32_t)tt); }
static int c_localtime(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = cenv(c); int64_t tt = (int64_t)(int32_t)CARG(0); time_t tv = (time_t)tt; struct tm *lt = localtime(&tv); if (!lt) CRET(0);
    if (!e->gmtime_buf) e->gmtime_buf = wmalloc(e, 36); int32_t tm[9] = { lt->tm_sec, lt->tm_min, lt->tm_hour, lt->tm_mday, lt->tm_mon, lt->tm_year, lt->tm_wday, lt->tm_yday, lt->tm_isdst }; x86mem_write(c->mem, e->gmtime_buf, tm, 36); CRET(e->gmtime_buf); }
static int c__localtime64(X86Cpu *c, X86Thunk *t) { return c_localtime(c, t); }
static int c_clock(X86Cpu *c, X86Thunk *t) { (void)t; CRET((uint32_t)(c->insns / 1000u)); }
static int c_difftime(X86Cpu *c, X86Thunk *t) { (void)t; uint64_t a = 0, b = 0; x86mem_read(c->mem, c->r[4] + 4u, &a, 8); x86mem_read(c->mem, c->r[4] + 12u, &b, 8); double da, db; memcpy(&da, &a, 8); memcpy(&db, &b, 8); x86_fpu_push_double(c, da - db); return 0; }
/* ---- qsort / bsearch (guest comparator) ---- */
typedef struct { X86Cpu *c; uint32_t fn; int rc; } VgCmpCtx;
static int guest_cmp(X86Cpu *c, uint32_t fn, uint32_t a, uint32_t b, int *out) { uint32_t args[2] = { a, b }; uint32_t r = 0; int rc = x86_call_guest(c, fn, 2, args, &r); if (rc != 0) return -1; *out = (int)r; return 0; }
static int c_qsort(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = cenv(c); uint32_t base = CARG(0), n = CARG(1), sz = CARG(2), fn = CARG(3); if (!base || n < 2 || sz == 0 || sz > 256 || n > 4096 || !fn) CRET(0);
    uint8_t *a = (uint8_t *)malloc((size_t)n * sz); uint8_t *tmp = (uint8_t *)malloc(sz); if (!a || !tmp) { free(a); free(tmp); CRET(0); }
    uint32_t scratch = wmalloc(e, sz); /* guest-resident copy of the element being inserted: comparator sees guest memory */
    if (scratch && x86mem_read(e->mem, base, a, n * sz) == 0) {
        for (uint32_t i = 1; i < n; i++) {
            memcpy(tmp, a + (size_t)i * sz, sz); x86mem_write(e->mem, scratch, tmp, sz);
            uint32_t j = i;
            while (j > 0) {
                int r = 0; if (guest_cmp(c, fn, base + (j - 1) * sz, scratch, &r) != 0) break; if (r <= 0) break;
                memcpy(a + (size_t)j * sz, a + (size_t)(j - 1) * sz, sz); x86mem_write(e->mem, base + j * sz, a + (size_t)j * sz, sz); j--;
            }
            memcpy(a + (size_t)j * sz, tmp, sz); x86mem_write(e->mem, base + j * sz, tmp, sz);
        }
    }
    free(a); free(tmp); CRET(0); }
static int c_bsearch(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = cenv(c); uint32_t key = CARG(0), base = CARG(1), n = CARG(2), sz = CARG(3), fn = CARG(4); if (!base || sz == 0 || sz > 256 || !fn) CRET(0);
    uint32_t lo = 0, hi = n; while (lo < hi) { uint32_t mid = lo + (hi - lo) / 2; int r = 0; if (guest_cmp(c, fn, key, base + mid * sz, &r) != 0) CRET(0); if (r == 0) CRET(base + mid * sz); if (r < 0) hi = mid; else lo = mid + 1; } CRET(0); }
/* ---- stdio/file extras ---- */
static int c_ungetc(X86Cpu *c, X86Thunk *t) { (void)t; FILE *f = wfile_from_guest(cenv(c), CARG(1), NULL); if (!f) CRET(-1); CRET((uint32_t)(int32_t)ungetc((int)CARG(0), f)); }
static int c_clearerr(X86Cpu *c, X86Thunk *t) { (void)t; FILE *f = wfile_from_guest(cenv(c), CARG(0), NULL); if (f) clearerr(f); CRET(0); }
static int c_freopen(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = cenv(c); char path[512], mode[16]; x86_rd_cstr(c, CARG(0), path, sizeof(path)); x86_rd_cstr(c, CARG(1), mode, sizeof(mode)); FILE *f = fopen(path, mode); if (!f) CRET(0);
    int slot = wfile_new(e, f, path, 0); if (slot < 0) { fclose(f); CRET(0); } CRET(wfile_alloc_guest(e, slot)); }
static int c_remove(X86Cpu *c, X86Thunk *t) { (void)t; char p[512]; x86_rd_cstr(c, CARG(0), p, sizeof(p)); CRET(remove(p) == 0 ? 0u : (uint32_t)-1); }
static int c_rename(X86Cpu *c, X86Thunk *t) { (void)t; char a[512], b[512]; x86_rd_cstr(c, CARG(0), a, sizeof(a)); x86_rd_cstr(c, CARG(1), b, sizeof(b)); CRET(rename(a, b) == 0 ? 0u : (uint32_t)-1); }
static int c_unlink(X86Cpu *c, X86Thunk *t) { (void)t; char p[512]; x86_rd_cstr(c, CARG(0), p, sizeof(p)); CRET(remove(p) == 0 ? 0u : (uint32_t)-1); }
static int c_mkdir(X86Cpu *c, X86Thunk *t) { (void)t; (void)c; CRET(0); }
static int c_rmdir(X86Cpu *c, X86Thunk *t) { (void)t; (void)c; CRET(0); }
static int c_chmod(X86Cpu *c, X86Thunk *t) { (void)t; (void)c; CRET(0); }
static int c_flushall(X86Cpu *c, X86Thunk *t) { (void)t; fflush(NULL); CRET(0); }
static int c_fgetpos(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = cenv(c); FILE *f = wfile_from_guest(e, CARG(0), NULL); if (!f) CRET((uint32_t)-1); long pos = ftell(f); x86_wr32(c, CARG(1), (uint32_t)pos); CRET(0); }
static int c_fsetpos(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = cenv(c); FILE *f = wfile_from_guest(e, CARG(0), NULL); if (!f) CRET((uint32_t)-1); long pos = (long)x86_rd32(c, CARG(1)); CRET(fseek(f, pos, SEEK_SET) == 0 ? 0u : (uint32_t)-1); }
static int c_tmpfile(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = cenv(c); const char *tmp = getenv("TMPDIR"); if (!tmp) tmp = getenv("TEMP"); if (!tmp) tmp = "."; char path[600]; snprintf(path, sizeof(path), "%s/vgvtmp_%u.tmp", tmp, ++e->temp_counter);
    FILE *f = tmpfile(); if (!f) { f = fopen(path, "w+b"); } if (!f) CRET(0); int slot = wfile_new(e, f, path, 0); if (slot < 0) { fclose(f); CRET(0); } CRET(wfile_alloc_guest(e, slot)); }
static int c_tmpnam(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = cenv(c); uint32_t out = CARG(0); char nm[64]; snprintf(nm, sizeof(nm), "vgvtmp_%u.tmp", ++e->temp_counter); if (out) x86mem_write(c->mem, out, nm, (uint32_t)strlen(nm) + 1); CRET(out ? out : wmalloc_str(e, nm)); }
/* ---- math (double args on the stack / result on x87 ST0 like MSVC cdecl) ---- */
static double farg(X86Cpu *c, int idx) { uint64_t bits = 0; x86mem_read(c->mem, c->r[4] + 4u + 8u * (uint32_t)idx, &bits, 8); double d; memcpy(&d, &bits, 8); return d; }
static int c_fabs(X86Cpu *c, X86Thunk *t) { (void)t; x86_fpu_push_double(c, fabs(farg(c, 0))); return 0; }
static int c_sqrt(X86Cpu *c, X86Thunk *t) { (void)t; x86_fpu_push_double(c, sqrt(farg(c, 0))); return 0; }
static int c_pow(X86Cpu *c, X86Thunk *t) { (void)t; x86_fpu_push_double(c, pow(farg(c, 0), farg(c, 1))); return 0; }
static int c_sin(X86Cpu *c, X86Thunk *t) { (void)t; x86_fpu_push_double(c, sin(farg(c, 0))); return 0; }
static int c_cos(X86Cpu *c, X86Thunk *t) { (void)t; x86_fpu_push_double(c, cos(farg(c, 0))); return 0; }
static int c_tan(X86Cpu *c, X86Thunk *t) { (void)t; x86_fpu_push_double(c, tan(farg(c, 0))); return 0; }
static int c_atan2(X86Cpu *c, X86Thunk *t) { (void)t; x86_fpu_push_double(c, atan2(farg(c, 0), farg(c, 1))); return 0; }
static int c_fmod(X86Cpu *c, X86Thunk *t) { (void)t; x86_fpu_push_double(c, fmod(farg(c, 0), farg(c, 1))); return 0; }
static int c_exp(X86Cpu *c, X86Thunk *t) { (void)t; x86_fpu_push_double(c, exp(farg(c, 0))); return 0; }
static int c_log(X86Cpu *c, X86Thunk *t) { (void)t; x86_fpu_push_double(c, log(farg(c, 0))); return 0; }
