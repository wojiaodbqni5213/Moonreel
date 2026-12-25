/* win32_kernel_c.inc — file I/O, console std handles, ws2_32, user32 minimal */
static const char *win_mode_from_access(uint32_t access, uint32_t disp) {
    int rd = (access & 0x80000000u) != 0 || access == 0, wr = (access & 0x40000000u) != 0;
    if (disp == 2) return (wr && rd) ? "w+b" : "wb"; /* CREATE_ALWAYS */
    if (disp == 1) return wr ? "w+b" : "rb"; /* CREATE_NEW */
    if (disp == 4) return "r+b";           /* OPEN_ALWAYS (fallback w+b below on fail) */
    if (disp == 5) return "w+b";           /* TRUNCATE_EXISTING */
    if (wr && rd) return "r+b";
    if (wr) return "r+b";
    return "rb";
}
static int k_CreateFileA(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); char path[512]; x86_rd_cstr(c, ARG(0), path, sizeof(path));
    uint32_t access = ARG(1), disp = ARG(4); const char *mode = win_mode_from_access(access, disp);
    FILE *f = fopen(path, mode);
    if (!f && disp == 4) f = fopen(path, "w+b");
    if (!f) { e->last_error = 2; RET(0xFFFFFFFFu); }
    int slot = wfile_new(e, f, path, 0); if (slot < 0) { fclose(f); RET(0xFFFFFFFFu); }
    e->last_error = 0; RET(wfake_handle(e, slot)); }
static int k_CreateFileW(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); uint16_t w[512]; x86_rd_wstr(c, ARG(0), w, 512); char path[512]; for (int i = 0; i < 511; i++) { path[i] = (char)(w[i] & 0xff); if (!w[i]) break; }
    uint32_t access = ARG(1), disp = ARG(4); const char *mode = win_mode_from_access(access, disp);
    FILE *f = fopen(path, mode); if (!f && disp == 4) f = fopen(path, "w+b");
    if (!f) { e->last_error = 2; RET(0xFFFFFFFFu); }
    int slot = wfile_new(e, f, path, 0); if (slot < 0) { fclose(f); RET(0xFFFFFFFFu); }
    if (getenv("X86_TRACE_API")) fprintf(stderr, "[CreateFileW] path=%s disp=%u mode=%s slot=%d h=%08x\n", path, disp, mode, slot, wfake_handle(e, slot));
    e->last_error = 0; RET(wfake_handle(e, slot)); }
static int k_CloseHandle(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); uint32_t h = ARG(0); int slot = wslot_from_fake_handle(e, h);
    if (slot >= 3 && slot < WINENV_MAX_FILES && e->fds[slot]) { fclose(e->fds[slot]); e->fds[slot] = NULL; e->fd_path[slot][0] = 0; RET(1); }
    RET(h == 0xFFFFFFFFu ? 0u : 1u); }
static int k_ReadFile(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); int slot = wslot_from_fake_handle(e, ARG(0)); uint32_t buf = ARG(1), n = ARG(2), outp = ARG(3);
    if (slot < 0 || !e->fds[slot]) { e->last_error = 6; RET(0); }
    uint8_t tmp[65536]; if (n > sizeof(tmp)) n = sizeof(tmp);
    size_t got = fread(tmp, 1, n, e->fds[slot]); e->bytes_read += got;
    if (got) x86mem_write(c->mem, buf, tmp, (uint32_t)got);
    if (outp) x86mem_write(c->mem, outp, &(uint32_t){(uint32_t)got}, 4);
    e->last_error = 0; RET(1); }
static int k_WriteFile(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); int slot = wslot_from_fake_handle(e, ARG(0)); uint32_t buf = ARG(1), n = ARG(2), outp = ARG(3);
    if (slot < 0 || !e->fds[slot]) { e->last_error = 6; RET(0); }
    uint8_t tmp[65536]; if (n > sizeof(tmp)) n = sizeof(tmp);
    if (x86mem_read(c->mem, buf, tmp, n) != 0) { e->last_error = 5; RET(0); }
    size_t put = fwrite(tmp, 1, n, e->fds[slot]); fflush(e->fds[slot]); e->bytes_written += put;
    if (outp) x86mem_write(c->mem, outp, &(uint32_t){(uint32_t)put}, 4);
    e->last_error = 0; RET(1); }
static int k_GetFileSize(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); int slot = wslot_from_fake_handle(e, ARG(0));
    if (slot < 0 || !e->fds[slot]) { e->last_error = 6; RET(0xFFFFFFFFu); }
    FILE *f = e->fds[slot]; long cur = ftell(f); fseek(f, 0, SEEK_END); long end = ftell(f); fseek(f, cur, SEEK_SET);
    if (ARG(1)) x86mem_write(c->mem, ARG(1), &(uint32_t){0}, 4);
    e->last_error = 0; RET((uint32_t)end); }
static int k_GetFileSizeEx(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); int slot = wslot_from_fake_handle(e, ARG(0)); if (slot < 0 || !e->fds[slot]) RET(0);
    FILE *f = e->fds[slot]; long cur = ftell(f); fseek(f, 0, SEEK_END); long end = ftell(f); fseek(f, cur, SEEK_SET); uint64_t v = (uint64_t)end; x86mem_write(c->mem, ARG(1), &v, 8); RET(1); }
static int k_SetFilePointer(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); int slot = wslot_from_fake_handle(e, ARG(0)); if (slot < 0 || !e->fds[slot]) { e->last_error = 6; RET(0xFFFFFFFFu); }
    int32_t dist = (int32_t)ARG(1); uint32_t method = ARG(3); int whence = method == 0 ? SEEK_SET : method == 1 ? SEEK_CUR : SEEK_END;
    fseek(e->fds[slot], dist, whence); RET((uint32_t)ftell(e->fds[slot])); }
static int k_SetEndOfFile(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); int slot = wslot_from_fake_handle(e, ARG(0)); if (slot < 0 || !e->fds[slot]) RET(0); fflush(e->fds[slot]); RET(1); }
static int k_FlushFileBuffers(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); int slot = wslot_from_fake_handle(e, ARG(0)); if (slot >= 0 && e->fds[slot]) fflush(e->fds[slot]); RET(1); }
static int k_GetFileType(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); int slot = wslot_from_fake_handle(e, ARG(0)); if (slot < 0 || !e->fds[slot]) RET(0); RET(1u); /* FILE_TYPE_DISK */ }
static int k_GetStdHandle(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); int32_t h = (int32_t)ARG(0); int slot = (h == -10) ? 0 : (h == -11) ? 1 : (h == -12) ? 2 : 1; RET(wfake_handle(e, slot)); }
static int k_SetStdHandle(X86Cpu *c, X86Thunk *t) { (void)t; RET(1); }
static int k_GetConsoleMode(X86Cpu *c, X86Thunk *t) { (void)t; x86mem_write(c->mem, ARG(1), &(uint32_t){3}, 4); RET(1); }
static int k_SetConsoleMode(X86Cpu *c, X86Thunk *t) { (void)t; RET(1); }
static int k_WriteConsoleA(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); uint32_t buf = ARG(1), n = ARG(2), outp = ARG(3); uint8_t tmp[8192]; if (n > sizeof(tmp)) n = sizeof(tmp); x86mem_read(c->mem, buf, tmp, n); size_t w = fwrite(tmp, 1, n, stdout); fflush(stdout); e->bytes_written += w; if (outp) x86mem_write(c->mem, outp, &(uint32_t){(uint32_t)w}, 4); RET(1); }
static int k_WriteConsoleW(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t buf = ARG(1), n = ARG(2), outp = ARG(3); for (uint32_t i = 0; i < n; i++) { uint16_t w = x86_rd16(c, buf + i * 2); fputc((int)(w & 0xff), stdout); } fflush(stdout); if (outp) x86mem_write(c->mem, outp, &n, 4); RET(1); }
static int k_DeleteFileA(X86Cpu *c, X86Thunk *t) { (void)t; char p[512]; x86_rd_cstr(c, ARG(0), p, sizeof(p)); RET(remove(p) == 0 ? 1u : 0u); }
static int k_DeleteFileW(X86Cpu *c, X86Thunk *t) { (void)t; uint16_t w[512]; x86_rd_wstr(c, ARG(0), w, 512); char p[512]; for (int i = 0; i < 511; i++) { p[i] = (char)(w[i] & 0xff); if (!w[i]) break; } RET(remove(p) == 0 ? 1u : 0u); }
static int k_GetTempPathW(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); const char *tp = ".\\"; (void)tp; uint16_t w[2] = {'.', 0}; uint32_t n = ARG(0); if (n >= 3) { uint16_t wb[3] = {'.', (uint16_t)'\\', 0}; x86mem_write(c->mem, ARG(1), wb, 6); RET(2); } RET(3); }
static int k_GetTempPathA(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t n = ARG(0); if (n >= 3) { x86mem_write(c->mem, ARG(1), ".\\\0", 3); RET(2); } RET(3); }
static int k_GetTempFileNameW(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); uint16_t pref[16]; x86_rd_wstr(c, ARG(1), pref, 16); char p[32]; int k = 0; for (; k < 3 && pref[k]; k++) p[k] = (char)(pref[k] & 0xff);
    uint32_t uniq = ARG(2); if (!uniq) uniq = ++e->temp_counter; snprintf(p + k, sizeof(p) - (size_t)k, "%04x.tmp", uniq & 0xffffu);
    uint16_t outw[64]; int l = 0; for (const char *s = p; *s && l < 60; s++) outw[l++] = (uint16_t)(uint8_t)*s; outw[l++] = 0; x86mem_write(c->mem, ARG(3), outw, (uint32_t)l * 2); RET(uniq); }
static int k_GetCurrentDirectoryA(X86Cpu *c, X86Thunk *t) { (void)t; const char *d = "."; uint32_t n = ARG(0); if (n >= 2) { x86mem_write(c->mem, ARG(1), ".\0", 2); RET(1); } RET(2); }
static int k_GetCurrentDirectoryW(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t n = ARG(0); if (n >= 2) { uint16_t w[2] = {'.', 0}; x86mem_write(c->mem, ARG(1), w, 4); RET(1); } RET(2); }
static int k_GetFullPathNameA(X86Cpu *c, X86Thunk *t) { (void)t; char p[512]; x86_rd_cstr(c, ARG(0), p, sizeof(p)); uint32_t n = ARG(1); size_t l = strlen(p); if (n > l) { x86mem_write(c->mem, ARG(2), p, (uint32_t)l + 1); } if (ARG(3)) x86mem_write(c->mem, ARG(3), &(uint32_t){0}, 4); RET((uint32_t)l); }
static int k_MoveFileA(X86Cpu *c, X86Thunk *t) { (void)t; char a[512], b[512]; x86_rd_cstr(c, ARG(0), a, sizeof(a)); x86_rd_cstr(c, ARG(1), b, sizeof(b)); RET(rename(a, b) == 0 ? 1u : 0u); }
static int k_MoveFileW(X86Cpu *c, X86Thunk *t) { (void)t; uint16_t wa[512], wb[512]; x86_rd_wstr(c, ARG(0), wa, 512); x86_rd_wstr(c, ARG(1), wb, 512); char a[512], b[512];
    for (int i = 0; i < 511; i++) { a[i] = (char)(wa[i] & 0xff); if (!wa[i]) break; } for (int i = 0; i < 511; i++) { b[i] = (char)(wb[i] & 0xff); if (!wb[i]) break; } RET(rename(a, b) == 0 ? 1u : 0u); }
static int k_FindFirstFileA(X86Cpu *c, X86Thunk *t) { (void)t; kenv(c)->last_error = 2; RET(0xFFFFFFFFu); }
static int k_FindClose(X86Cpu *c, X86Thunk *t) { (void)t; RET(1); }
static int k_CreateDirectoryA(X86Cpu *c, X86Thunk *t) { (void)t; RET(1); }
static int k_SetErrorMode(X86Cpu *c, X86Thunk *t) { (void)t; RET(0); }
static int k_SetDllDirectoryA(X86Cpu *c, X86Thunk *t) { (void)t; RET(1); }
static int k_LCMapStringEx(X86Cpu *c, X86Thunk *t) { (void)t; RET(0); }
/* ---------------- ws2_32 ---------------- */
static int k_WSAStartup(X86Cpu *c, X86Thunk *t) { (void)t; uint8_t z[400]; memset(z, 0, sizeof(z)); uint16_t v = 0x0202; memcpy(z, &v, 2); x86mem_write(c->mem, ARG(1), z, 400); RET(0); }
static int k_WSACleanup(X86Cpu *c, X86Thunk *t) { (void)t; RET(0); }
static int k_WSAGetLastError(X86Cpu *c, X86Thunk *t) { (void)t; RET(10093u); }
static int k_WSASocketA(X86Cpu *c, X86Thunk *t) { (void)t; RET(0xFFFFFFFFu); }
static int k_closesocket(X86Cpu *c, X86Thunk *t) { (void)t; RET(0); }
static int k_shutdown(X86Cpu *c, X86Thunk *t) { (void)t; RET(0); }
static int k_htons(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t v = ARG(0) & 0xffffu; RET(((v & 0xff) << 8) | ((v >> 8) & 0xff)); }
static int k_ntohs(X86Cpu *c, X86Thunk *t) { return k_htons(c, t); }
static int k_htonl(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t v = ARG(0); RET((v >> 24) | ((v >> 8) & 0xff00u) | ((v << 8) & 0xff0000u) | (v << 24)); }
static int k_WSAHtonl(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t v = ARG(1); v = (v >> 24) | ((v >> 8) & 0xff00u) | ((v << 8) & 0xff0000u) | (v << 24); if (ARG(2)) x86mem_write(c->mem, ARG(2), &v, 4); RET(0); }
/* ---------------- user32 / gdi32 / advapi32 minimal ---------------- */
static int k_MessageBoxA(X86Cpu *c, X86Thunk *t) { (void)t; char txt[512] = {0}, cap[256] = {0}; if (ARG(1)) x86_rd_cstr(c, ARG(1), txt, sizeof(txt)); if (ARG(2)) x86_rd_cstr(c, ARG(2), cap, sizeof(cap)); fprintf(stderr, "[MessageBoxA] %s: %s\n", cap, txt); RET(1); }
static int k_MessageBoxW(X86Cpu *c, X86Thunk *t) { (void)t; RET(1); }
static int k_GetDesktopWindow(X86Cpu *c, X86Thunk *t) { (void)t; RET(0); }
static int k_GetActiveWindow(X86Cpu *c, X86Thunk *t) { (void)t; RET(0); }
static int k_GetForegroundWindow(X86Cpu *c, X86Thunk *t) { (void)t; RET(0); }
static int k_GetDC(X86Cpu *c, X86Thunk *t) { (void)t; RET(0); }
static int k_ReleaseDC(X86Cpu *c, X86Thunk *t) { (void)t; RET(1); }
static int k_GetSystemMetrics(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t i = ARG(0); RET(i == 0 ? 1920u : i == 1 ? 1080u : 0u); }
static int k_RegOpenKeyExA(X86Cpu *c, X86Thunk *t) { (void)t; RET(2); }
static int k_RegQueryValueExA(X86Cpu *c, X86Thunk *t) { (void)t; RET(2); }
static int k_RegCloseKey(X86Cpu *c, X86Thunk *t) { (void)t; RET(0); }
static int k_generic_stub(X86Cpu *c, X86Thunk *t) { (void)t; RET(0); }
