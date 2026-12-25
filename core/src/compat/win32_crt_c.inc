/* win32_crt_c.inc — msvcrt startup/exit/time/string/memory/locale shims */
static void run_atexit_funcs(X86Cpu *c) { WinEnv *e = cenv(c); while (e->atexit_count > 0 && !c->halted) { uint32_t fn = e->atexit_fns[--e->atexit_count]; if (fn) x86_call_guest(c, fn, 0, NULL, NULL); } }
static int c_exit(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = cenv(c); int code = (int)CARG(0); run_atexit_funcs(c); e->exit_code = code; e->exit_called = 1; x86_stop(c, (uint32_t)e->exit_code); return 1; }
static int c__exit(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = cenv(c); e->exit_code = (int)CARG(0); e->exit_called = 1; x86_stop(c, (uint32_t)e->exit_code); return 1; }
static int c_abort(X86Cpu *c, X86Thunk *t) { (void)t; cenv(c)->exit_code = 3; cenv(c)->exit_called = 1; x86_stop(c, 3); return 1; }
static int c__cexit(X86Cpu *c, X86Thunk *t) { (void)t; run_atexit_funcs(c); CRET(0); }
static int c__amsg_exit(X86Cpu *c, X86Thunk *t) { (void)t; int code = (int)CARG(0); fprintf(stderr, "[msvcrt _amsg_exit] runtime error R%04d\n", 6000 + code); cenv(c)->exit_code = 255; cenv(c)->exit_called = 1; x86_stop(c, 255); return 1; }
static int c__initterm(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t a = CARG(0), b = CARG(1); if (b < a || (b - a) / 4 > 4096) CRET(0);
    for (uint32_t p = a; p < b; p += 4) { uint32_t fn = x86_rd32(c, p); if (fn) { int rc = x86_call_guest(c, fn, 0, NULL, NULL); if (rc != 0 || c->halted) return c->halted ? 1 : 0; } } CRET(0); }
static int c__onexit(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = cenv(c); uint32_t fn = CARG(0); if (e->atexit_count < 32 && fn) e->atexit_fns[e->atexit_count++] = fn; CRET(fn); }
static int c_atexit(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = cenv(c); uint32_t fn = CARG(0); if (e->atexit_count < 32 && fn) e->atexit_fns[e->atexit_count++] = fn; CRET(0); }
static int c___dllonexit(X86Cpu *c, X86Thunk *t) { (void)t; CRET(CARG(0)); }
static int c___getmainargs(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = cenv(c); uint32_t pa = CARG(0), pv = CARG(1), pe = CARG(2), psi = CARG(4);
    if (pa) x86_wr32(c, pa, (uint32_t)e->argc); if (pv) x86_wr32(c, pv, e->argv_arr); if (pe) x86_wr32(c, pe, e->envp_arr); if (psi) x86_wr32(c, psi, 0); CRET(0); }
static int c___set_app_type(X86Cpu *c, X86Thunk *t) { (void)t; CRET(0); }
static int c___setusermatherr(X86Cpu *c, X86Thunk *t) { (void)t; CRET(0); }
static int c___lconv_init(X86Cpu *c, X86Thunk *t) { (void)t; CRET(0); }
static int c__tzset(X86Cpu *c, X86Thunk *t) { (void)t; CRET(0); }
static int c__errno_fn(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = cenv(c); uint32_t p = wmalloc(e, 4); x86_wr32(c, p, (uint32_t)e->errno_value); CRET(p); }
static void civil_from_days(int64_t z, int *y, int *m, int *d) { z += 719468; int64_t era = (z >= 0 ? z : z - 146096) / 146097; unsigned doe = (unsigned)(z - era * 146097); unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365; int64_t yy = (int64_t)yoe + era * 400; unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100); unsigned mp = (5 * doy + 2) / 153; unsigned dd = doy - (153 * mp + 2) / 5 + 1; unsigned mm = mp < 10 ? mp + 3 : mp - 9; *y = (int)(yy + (mm <= 2)); *m = (int)mm; *d = (int)dd; }
static uint32_t gmtime_fill(X86Cpu *c, int64_t secs) {
    WinEnv *e = cenv(c); if (!e->gmtime_buf) e->gmtime_buf = wmalloc(e, 36);
    int64_t days = secs >= 0 ? secs / 86400 : -((-secs + 86399) / 86400); int64_t rem = secs - days * 86400;
    int y, mo, d; civil_from_days(days, &y, &mo, &d);
    int64_t wd = (days + 4) % 7; if (wd < 0) wd += 7;
    int yd = 0; static const int mdays[12] = {31,28,31,30,31,30,31,31,30,31,30,31}; for (int i = 0; i < mo - 1; i++) yd += mdays[i]; if (mo > 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) yd++; yd += d - 1;
    int32_t tm[9] = { (int32_t)(rem % 60), (int32_t)((rem / 60) % 60), (int32_t)(rem / 3600), d, mo - 1, y - 1900, (int32_t)wd, yd, 0 };
    x86mem_write(c->mem, e->gmtime_buf, tm, 36); return e->gmtime_buf; }
static int c__gmtime64(X86Cpu *c, X86Thunk *t) { (void)t; uint64_t v = 0; uint32_t p = CARG(0); x86mem_read(c->mem, p, &v, 8); CRET(gmtime_fill(c, (int64_t)v)); }
static int c_gmtime(X86Cpu *c, X86Thunk *t) { (void)t; int64_t v = (int64_t)(int32_t)CARG(0); CRET(gmtime_fill(c, v)); }
static int c__time64(X86Cpu *c, X86Thunk *t) { (void)t; int64_t t64 = (int64_t)time(NULL); uint32_t p = CARG(0); if (p) x86mem_write(c->mem, p, &t64, 8); c->r[0] = (uint32_t)t64; c->r[2] = (uint32_t)((uint64_t)t64 >> 32); return 0; }
static int c_strftime(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t out = CARG(0), maxn = CARG(1), fmtp = CARG(2), tmp = CARG(3);
    char fmt[512]; x86_rd_cstr(c, fmtp, fmt, sizeof(fmt)); int32_t tm[9] = {0}; x86mem_read(c->mem, tmp, tm, 36);
    static const char *wd_s[] = {"Sun","Mon","Tue","Wed","Thu","Fri","Sat"}, *wd_l[] = {"Sunday","Monday","Tuesday","Wednesday","Thursday","Friday","Saturday"};
    static const char *mo_s[] = {"Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec"}, *mo_l[] = {"January","February","March","April","May","June","July","August","September","October","November","December"};
    int y = tm[5] + 1900, mo = tm[4], d = tm[3]; char res[2048]; size_t rl = 0;
    for (const char *p = fmt; *p && rl + 64 < sizeof(res); p++) {
        if (*p != '%') { res[rl++] = *p; continue; } p++; if (!*p) break; char tmp2[64]; tmp2[0] = 0;
        switch (*p) {
        case 'a': snprintf(tmp2, sizeof(tmp2), "%s", wd_s[(tm[6] % 7 + 7) % 7]); break; case 'A': snprintf(tmp2, sizeof(tmp2), "%s", wd_l[(tm[6] % 7 + 7) % 7]); break;
        case 'b': case 'h': snprintf(tmp2, sizeof(tmp2), "%s", mo_s[(mo % 12 + 12) % 12]); break; case 'B': snprintf(tmp2, sizeof(tmp2), "%s", mo_l[(mo % 12 + 12) % 12]); break;
        case 'Y': snprintf(tmp2, sizeof(tmp2), "%04d", y); break; case 'y': snprintf(tmp2, sizeof(tmp2), "%02d", ((y % 100) + 100) % 100); break;
        case 'm': snprintf(tmp2, sizeof(tmp2), "%02d", mo + 1); break; case 'd': snprintf(tmp2, sizeof(tmp2), "%02d", d); break; case 'e': snprintf(tmp2, sizeof(tmp2), "%2d", d); break;
        case 'H': snprintf(tmp2, sizeof(tmp2), "%02d", tm[2]); break; case 'I': { int hh = tm[2] % 12; if (hh == 0) hh = 12; snprintf(tmp2, sizeof(tmp2), "%02d", hh); break; }
        case 'M': snprintf(tmp2, sizeof(tmp2), "%02d", tm[1]); break; case 'S': snprintf(tmp2, sizeof(tmp2), "%02d", tm[0]); break;
        case 'p': snprintf(tmp2, sizeof(tmp2), "%s", tm[2] < 12 ? "AM" : "PM"); break; case 'j': snprintf(tmp2, sizeof(tmp2), "%03d", tm[7] + 1); break;
        case 'w': snprintf(tmp2, sizeof(tmp2), "%d", ((tm[6] % 7) + 7) % 7); break; case 'Z': snprintf(tmp2, sizeof(tmp2), "UTC"); break; case 'z': { time_t now = time(NULL); struct tm lt = *localtime(&now); struct tm gt = *gmtime(&now); long off = (long)(lt.tm_hour - gt.tm_hour) * 3600 + (long)(lt.tm_min - gt.tm_min) * 60; if (off > 12 * 3600) off -= 24 * 3600; if (off < -12 * 3600) off += 24 * 3600; long a = off < 0 ? -off : off; snprintf(tmp2, sizeof(tmp2), "%c%02ld%02ld", off < 0 ? '-' : '+', a / 3600, (a % 3600) / 60); break; }
        case '%': snprintf(tmp2, sizeof(tmp2), "%%"); break; default: tmp2[0] = '%'; tmp2[1] = *p; tmp2[2] = 0; break; }
        for (size_t k = 0; tmp2[k] && rl + 2 < sizeof(res); k++) res[rl++] = tmp2[k];
    }
    res[rl] = 0; if (maxn == 0) CRET(0); uint32_t cp = (uint32_t)(rl < maxn - 1 ? rl : maxn - 1); x86mem_write(c->mem, out, res, cp); x86_wr8(c, out + cp, 0); CRET(cp); }
static int c_setlocale(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = cenv(c); CRET(wmalloc_str(e, "C")); }
static int c_getenv(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = cenv(c); char nm[128]; x86_rd_cstr(c, CARG(0), nm, sizeof(nm)); if (getenv("X86_TRACE_API")) fprintf(stderr, "[getenv] %s\n", nm); if (strcasecmp(nm, "PATH") == 0) CRET(wmalloc_str(e, ".")); CRET(0); }
static int c_system(X86Cpu *c, X86Thunk *t) { (void)t; CRET(-1); }
static int c___p__fmode(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = cenv(c); uint32_t p = wmalloc(e, 4); uint32_t v = e->fmode_var ? x86_rd32(c, e->fmode_var) : 0; x86_wr32(c, p, v); e->fmode_var = p; CRET(p); }
