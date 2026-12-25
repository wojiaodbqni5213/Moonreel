/* win32_kernel_a.inc — process/threads/time/system info shims */
static int k_GetCurrentProcess(X86Cpu *c, X86Thunk *t) { (void)t; RET(0xFFFFFFFFu); }
static int k_GetCurrentProcessId(X86Cpu *c, X86Thunk *t) { (void)t; RET(1000u); }
static int k_GetCurrentThreadId(X86Cpu *c, X86Thunk *t) { (void)t; RET(1004u); }
static int k_GetCurrentThread(X86Cpu *c, X86Thunk *t) { (void)t; RET(0xFFFFFFFEu); }
static int k_GetLastError(X86Cpu *c, X86Thunk *t) { (void)t; RET(kenv(c)->last_error); }
static int k_SetLastError(X86Cpu *c, X86Thunk *t) { (void)t; kenv(c)->last_error = ARG(0); RET(0); }
static int k_ExitProcess(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); e->exit_code = (int)ARG(0); e->exit_called = 1; x86_stop(c, ARG(0)); return 1; }
static int k_TerminateProcess(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); e->exit_code = (int)ARG(1); e->exit_called = 1; x86_stop(c, ARG(1)); return 1; }
static int k_Sleep(X86Cpu *c, X86Thunk *t) { (void)t; (void)c; return 0; }
static int k_GetTickCount(X86Cpu *c, X86Thunk *t) { (void)t; RET((uint32_t)(c->insns / 1000u)); }
static int k_GetTickCount64(X86Cpu *c, X86Thunk *t) { (void)t; uint64_t v = c->insns / 1000u; c->r[0] = (uint32_t)v; c->r[2] = (uint32_t)(v >> 32); return 0; }
static int k_QueryPerformanceCounter(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t p = ARG(0); uint64_t v = c->insns * 10u; x86mem_write(c->mem, p, &v, 8); RET(1); }
static int k_QueryPerformanceFrequency(X86Cpu *c, X86Thunk *t) { (void)t; uint64_t v = 10000000ull; uint32_t p = ARG(0); x86mem_write(c->mem, p, &v, 8); RET(1); }
static int k_GetSystemTime(X86Cpu *c, X86Thunk *t) { (void)t; SYSTEMTIME st; GetSystemTime(&st); uint32_t p = ARG(0);
    uint16_t vals[8] = { st.wYear, st.wMonth, st.wDayOfWeek, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds }; x86mem_write(c->mem, p, vals, 16); RET(0); }
static int k_GetLocalTime(X86Cpu *c, X86Thunk *t) { (void)t; SYSTEMTIME st; GetLocalTime(&st); uint32_t p = ARG(0);
    uint16_t vals[8] = { st.wYear, st.wMonth, st.wDayOfWeek, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds }; x86mem_write(c->mem, p, vals, 16); RET(0); }
static int k_GetSystemTimeAsFileTime(X86Cpu *c, X86Thunk *t) { (void)t; FILETIME ft; GetSystemTimeAsFileTime(&ft); uint64_t v = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime; x86mem_write(c->mem, ARG(0), &v, 8); RET(0); }
static int k_SystemTimeToFileTime(X86Cpu *c, X86Thunk *t) { (void)t; uint16_t v[8]; x86mem_read(c->mem, ARG(0), v, 16); SYSTEMTIME st = { v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7] }; FILETIME ft;
    if (!SystemTimeToFileTime(&st, &ft)) RET(0); uint64_t f = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime; x86mem_write(c->mem, ARG(1), &f, 8); RET(1); }
static int k_FileTimeToSystemTime(X86Cpu *c, X86Thunk *t) { (void)t; uint64_t f = 0; x86mem_read(c->mem, ARG(0), &f, 8); FILETIME ft = { (DWORD)f, (DWORD)(f >> 32) }; SYSTEMTIME st;
    if (!FileTimeToSystemTime(&ft, &st)) RET(0); uint16_t v[8] = { st.wYear, st.wMonth, st.wDayOfWeek, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds }; x86mem_write(c->mem, ARG(1), v, 16); RET(1); }
static int k_GetTimeZoneInformation(X86Cpu *c, X86Thunk *t) { (void)t; TIME_ZONE_INFORMATION tzi; memset(&tzi, 0, sizeof(tzi)); DWORD r = GetTimeZoneInformation(&tzi); if (r != TIME_ZONE_ID_INVALID) x86mem_write(c->mem, ARG(0), &tzi, 172); else { uint8_t z[172]; memset(z, 0, sizeof(z)); x86mem_write(c->mem, ARG(0), z, 172); } RET(r == TIME_ZONE_ID_DAYLIGHT ? 2u : r == TIME_ZONE_ID_STANDARD ? 1u : 0u); }
static int k_GetVersion(X86Cpu *c, X86Thunk *t) { (void)t; RET(0x1DB10106u); }
static int k_GetVersionExA(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t p = ARG(0); uint32_t sz = 0; x86mem_read(c->mem, p, &sz, 4);
    uint32_t info[5] = { sz, 6, 1, 7601, 2 }; if (sz >= 20) x86mem_write(c->mem, p, info, 20); RET(1); }
static int k_GetVersionExW(X86Cpu *c, X86Thunk *t) { return k_GetVersionExA(c, t); }
static int k_GetComputerNameA(X86Cpu *c, X86Thunk *t) { (void)t; const char *nm = "VGEMU-PC"; uint32_t p = ARG(0), sz = 0; x86mem_read(c->mem, ARG(1), &sz, 4); if (sz < 9) sz = 9; x86mem_write(c->mem, p, nm, 9); sz = 8; x86mem_write(c->mem, ARG(1), &sz, 4); RET(1); }
static int k_GetComputerNameW(X86Cpu *c, X86Thunk *t) { (void)t; const uint16_t nm[9] = {'V','G','E','M','U','-','P','C',0}; uint32_t p = ARG(0); uint16_t sz = 0; x86mem_read(c->mem, ARG(1), &sz, 2); if (sz < 9) sz = 9; x86mem_write(c->mem, p, nm, 18); sz = 8; x86mem_write(c->mem, ARG(1), &sz, 2); RET(1); }
static int k_GetUserNameA(X86Cpu *c, X86Thunk *t) { (void)t; const char *nm = "user"; uint32_t p = ARG(0), sz = 0; x86mem_read(c->mem, ARG(1), &sz, 4); if (sz < 5) sz = 5; x86mem_write(c->mem, p, nm, 5); sz = 4; x86mem_write(c->mem, ARG(1), &sz, 4); RET(1); }
static int k_GetStartupInfoA(X86Cpu *c, X86Thunk *t) { (void)t; uint8_t z[68]; memset(z, 0, sizeof(z)); uint32_t cb = 68; memcpy(z, &cb, 4); x86mem_write(c->mem, ARG(0), z, 68); RET(0); }
static int k_GetStartupInfoW(X86Cpu *c, X86Thunk *t) { return k_GetStartupInfoA(c, t); }
static int k_GetCommandLineA(X86Cpu *c, X86Thunk *t) { (void)t; RET(kenv(c)->cmdline_a); }
static int k_GetCommandLineW(X86Cpu *c, X86Thunk *t) { (void)t; RET(kenv(c)->cmdline_w); }
static int k_IsDebuggerPresent(X86Cpu *c, X86Thunk *t) { (void)t; RET(0); }
static int k_SetUnhandledExceptionFilter(X86Cpu *c, X86Thunk *t) { (void)t; RET(0); }
static int k_UnhandledExceptionFilter(X86Cpu *c, X86Thunk *t) { (void)t; RET(1); }
static int k_RaiseException(X86Cpu *c, X86Thunk *t) { (void)t; x86_stop(c, 0xC0000409u); return 1; }
static int k_OutputDebugStringA(X86Cpu *c, X86Thunk *t) { (void)t; char b[512]; x86_rd_cstr(c, ARG(0), b, sizeof(b)); if (getenv("X86_TRACE_API")) fprintf(stderr, "[ods] %s\n", b); RET(0); }
static int k_OutputDebugStringW(X86Cpu *c, X86Thunk *t) { (void)t; RET(0); }
static int k_IsProcessorFeaturePresent(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t f = ARG(0); RET((f == 10u || f == 6u || f == 17u) ? 1u : 0u); }
static int k_GetSystemInfo(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t vals[9] = { 0, 0x1000, 0x10000, 0x7FFEFFFF, 0xF, 4, 586, 0x10000, 6 }; x86mem_write(c->mem, ARG(0), vals, 36); RET(0); }
static int k_GetSystemDirectoryA(X86Cpu *c, X86Thunk *t) { (void)t; const char *s = "C:\\Windows\\System32"; uint32_t n = ARG(1); if (n < 20) RET(0); x86mem_write(c->mem, ARG(0), s, (uint32_t)strlen(s) + 1); RET((uint32_t)strlen(s)); }
static int k_GetWindowsDirectoryA(X86Cpu *c, X86Thunk *t) { (void)t; const char *s = "C:\\Windows"; uint32_t n = ARG(1); if (n < 11) RET(0); x86mem_write(c->mem, ARG(0), s, (uint32_t)strlen(s) + 1); RET((uint32_t)strlen(s)); }
static int k_GetEnvironmentVariableA(X86Cpu *c, X86Thunk *t) { (void)t; char name[128]; x86_rd_cstr(c, ARG(0), name, sizeof(name)); if (strcasecmp(name, "PATH") == 0) { const char *v = "."; uint32_t n = ARG(2); if (n) x86mem_write(c->mem, ARG(1), v, (uint32_t)strlen(v) + 1); RET((uint32_t)strlen(v)); } RET(0); }
static int k_GetEnvironmentStringsA(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); uint32_t p = wmalloc(e, 16); x86mem_write(c->mem, p, "PATH=.\0\0", 9); RET(p); }
static int k_FreeEnvironmentStringsA(X86Cpu *c, X86Thunk *t) { (void)t; RET(1); }
static int k_GetEnvironmentStringsW(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); uint32_t p = wmalloc(e, 32); const uint16_t v[16] = {'P','A','T','H','=','.',0,0}; x86mem_write(c->mem, p, v, 16); RET(p); }
static int k_FreeEnvironmentStringsW(X86Cpu *c, X86Thunk *t) { (void)t; RET(1); }
