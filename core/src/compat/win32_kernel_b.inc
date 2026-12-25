/* win32_kernel_b.inc — heap/virtual memory/TLS/critical sections/module/strings */
static int k_GetProcessHeap(X86Cpu *c, X86Thunk *t) { (void)t; RET(kenv(c)->heap_base); }
static int k_HeapCreate(X86Cpu *c, X86Thunk *t) { (void)t; RET(kenv(c)->heap_base); }
static int k_HeapDestroy(X86Cpu *c, X86Thunk *t) { (void)t; RET(1); }
static int k_HeapAlloc(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t p = wmalloc(kenv(c), ARG(2)); kenv(c)->last_error = p ? 0 : 8; RET(p); }
static int k_HeapReAlloc(X86Cpu *c, X86Thunk *t) { (void)t; RET(wrealloc(kenv(c), ARG(2), ARG(3))); }
static int k_HeapFree(X86Cpu *c, X86Thunk *t) { (void)t; wfree(kenv(c), ARG(2)); RET(1); }
static int k_HeapSize(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t ptr = ARG(2), sz = 0, magic = 0;
    if (x86mem_read(c->mem, ptr - 16, &magic, 4) == 0 && magic == 0x48454150u) x86mem_read(c->mem, ptr - 12, &sz, 4); RET(sz); }
static int k_LocalAlloc(X86Cpu *c, X86Thunk *t) { (void)t; RET(wmalloc(kenv(c), ARG(1))); }
static int k_LocalReAlloc(X86Cpu *c, X86Thunk *t) { (void)t; RET(wrealloc(kenv(c), ARG(0), ARG(2))); }
static int k_LocalFree(X86Cpu *c, X86Thunk *t) { (void)t; RET(0); }
static int k_GlobalAlloc(X86Cpu *c, X86Thunk *t) { (void)t; RET(wmalloc(kenv(c), ARG(1))); }
static int k_GlobalFree(X86Cpu *c, X86Thunk *t) { (void)t; RET(0); }
static int k_GlobalLock(X86Cpu *c, X86Thunk *t) { (void)t; RET(ARG(0)); }
static int k_GlobalUnlock(X86Cpu *c, X86Thunk *t) { (void)t; RET(1); }
static int k_VirtualAlloc(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); uint32_t addr = ARG(0), size = ARG(1), type = ARG(2), prot = ARG(3);
    if (size == 0) RET(0);
    uint32_t span = (size + 0xFFFFu) & ~0xFFFFu;
    if (addr == 0) { addr = e->va_next; e->va_next += span; if (e->va_next > e->va_end) RET(0); }
    uint32_t gp = X86_PROT_RW; if (prot & 0x100u) gp |= X86_PROT_EXEC;
    if ((type & 0x1000u) || (type & 0x2000u)) { if (x86mem_map(c->mem, addr, span, gp) != 0) RET(0); }
    RET(addr); }
static int k_VirtualFree(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t addr = ARG(0), size = ARG(1), type = ARG(2);
    if (type & 0x8000u) { /* MEM_RELEASE */ uint32_t base = 0, sz = 0, pr = 0; if (x86mem_query(c->mem, addr, &base, &sz, &pr)) x86mem_unmap(c->mem, addr, sz); }
    else if (type & 0x4000u) { if (size) x86mem_unmap(c->mem, addr, (size + 0xFFFu) & ~0xFFFu); }
    RET(1); }
static uint32_t win32prot_to_guest(uint32_t p) { switch (p & 0xFFu) { case 0x01: return X86_PROT_NONE; case 0x02: return X86_PROT_READ; case 0x04: return X86_PROT_RW; case 0x10: return X86_PROT_EXEC; case 0x20: return X86_PROT_RX; case 0x40: return X86_PROT_RWX; default: return X86_PROT_RW; } }
static uint32_t guest_to_win32prot(uint32_t p) { if (p == X86_PROT_NONE) return 0x01; if (p == X86_PROT_READ) return 0x02; if (p == X86_PROT_RX) return 0x20; if (p == X86_PROT_RWX) return 0x40; return 0x04; }
static int k_VirtualProtect(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t addr = ARG(0), size = ARG(1), np = ARG(2), oldp = ARG(3);
    if (!x86mem_is_mapped(c->mem, addr, 1)) { kenv(c)->last_error = 487; RET(0); }
    uint32_t base = 0, sz = 0, pr = 0; x86mem_query(c->mem, addr, &base, &sz, &pr);
    if (oldp) { uint32_t o = guest_to_win32prot(pr); x86mem_write(c->mem, oldp, &o, 4); }
    if (x86mem_protect(c->mem, addr, size ? size : 1, win32prot_to_guest(np)) != 0) { kenv(c)->last_error = 487; RET(0); }
    RET(1); }
static int k_VirtualQuery(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t addr = ARG(0), mbi = ARG(1), len = ARG(2);
    uint32_t base = 0, sz = 0, pr = 0; int ok = x86mem_query(c->mem, addr, &base, &sz, &pr);
    uint32_t out[7]; if (ok) { out[0] = base; out[1] = base; out[2] = guest_to_win32prot(pr); out[3] = (uint32_t)((base + sz) - addr); out[4] = 0x1000; out[5] = guest_to_win32prot(pr); out[6] = 0x20000; }
    else { base = 0; out[0] = 0; out[1] = 0; out[2] = 0; out[3] = 0x10000; out[4] = 0x10000; out[5] = 1; out[6] = 0; }
    uint32_t n = len < 28 ? len : 28; x86mem_write(c->mem, mbi, out, n); RET(ok ? 28u : 0u); }
static int k_TlsAlloc(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); if (e->next_tls >= 64) RET(0xFFFFFFFFu); RET(e->next_tls++); }
static int k_TlsFree(X86Cpu *c, X86Thunk *t) { (void)t; RET(1); }
static int k_TlsSetValue(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); uint32_t idx = ARG(0); if (idx < 64) e->tls_slots[idx] = ARG(1); RET(1); }
static int k_TlsGetValue(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); uint32_t idx = ARG(0); RET(idx < 64 ? e->tls_slots[idx] : 0u); }
static int k_FlsAlloc(X86Cpu *c, X86Thunk *t) { return k_TlsAlloc(c, t); }
static int k_FlsSetValue(X86Cpu *c, X86Thunk *t) { return k_TlsSetValue(c, t); }
static int k_FlsGetValue(X86Cpu *c, X86Thunk *t) { return k_TlsGetValue(c, t); }
static int k_InitializeCriticalSection(X86Cpu *c, X86Thunk *t) { (void)t; uint8_t z[24]; memset(z, 0, 24); x86mem_write(c->mem, ARG(0), z, 24); RET(0); }
static int k_InitializeCriticalSectionAndSpinCount(X86Cpu *c, X86Thunk *t) { return k_InitializeCriticalSection(c, t); }
static int k_DeleteCriticalSection(X86Cpu *c, X86Thunk *t) { (void)t; RET(0); }
static int k_EnterCriticalSection(X86Cpu *c, X86Thunk *t) { (void)t; RET(0); }
static int k_LeaveCriticalSection(X86Cpu *c, X86Thunk *t) { (void)t; RET(0); }
static int k_TryEnterCriticalSection(X86Cpu *c, X86Thunk *t) { (void)t; RET(1); }
static int k_InterlockedIncrement(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t p = ARG(0), v = x86_rd32(c, p) + 1; x86_wr32(c, p, v); RET(v); }
static int k_InterlockedDecrement(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t p = ARG(0), v = x86_rd32(c, p) - 1; x86_wr32(c, p, v); RET(v); }
static int k_InterlockedExchange(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t p = ARG(0), nv = ARG(1), ov = x86_rd32(c, p); x86_wr32(c, p, nv); RET(ov); }
static int k_InterlockedCompareExchange(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t p = ARG(0), ex = ARG(1), co = ARG(2), ov = x86_rd32(c, p); if (ov == co) x86_wr32(c, p, ex); RET(ov); }
static int k_GetModuleHandleA(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); uint32_t p = ARG(0); if (!p) RET(e->load_base); char nm[128]; x86_rd_cstr(c, p, nm, sizeof(nm)); e->last_hmodule = 0x71000000u; RET(e->last_hmodule); }
static int k_GetModuleHandleW(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); uint32_t p = ARG(0); if (!p) RET(e->load_base); e->last_hmodule = 0x71000000u; RET(e->last_hmodule); }
static int k_GetModuleHandleExA(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t outp = ARG(2); uint32_t h = 0x71000000u; x86mem_write(c->mem, outp, &h, 4); RET(1); }
static int k_LoadLibraryA(X86Cpu *c, X86Thunk *t) { (void)t; char nm[128]; x86_rd_cstr(c, ARG(0), nm, sizeof(nm)); kenv(c)->last_hmodule = 0x71000100u; RET(0x71000100u); }
static int k_LoadLibraryW(X86Cpu *c, X86Thunk *t) { (void)t; kenv(c)->last_hmodule = 0x71000100u; RET(0x71000100u); }
static int k_LoadLibraryExA(X86Cpu *c, X86Thunk *t) { (void)t; RET(0x71000100u); }
static int k_LoadLibraryExW(X86Cpu *c, X86Thunk *t) { (void)t; RET(0x71000100u); }
static int k_FreeLibrary(X86Cpu *c, X86Thunk *t) { (void)t; RET(1); }
static int k_GetProcAddress(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t nm_ptr = ARG(1); if (nm_ptr < 0x10000u) RET(0);
    char nm[128]; x86_rd_cstr(c, nm_ptr, nm, sizeof(nm));
    static const char *fams[6] = { "kernel32", "msvcrt", "user32", "gdi32", "ws2_32", "advapi32" };
    for (int f = 0; f < 6; f++) { const X86Api *a = vg_api_lookup(fams[f], nm); if (a && a->conv != 3) { int idx = x86_add_thunk(c, fams[f], nm, a, 1); RET(c->thunk_base + (uint32_t)idx * 8); } }
    RET(0); }
static int k_GetModuleFileNameA(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); const char *p = e->info.path; uint32_t n = ARG(2); size_t l = strlen(p); if (n == 0) RET(0); uint32_t cp = (uint32_t)(l < n - 1 ? l : n - 1); x86mem_write(c->mem, ARG(1), p, cp); x86_wr8(c, ARG(1) + cp, 0); RET(cp); }
static int k_GetModuleFileNameW(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); uint32_t wp = wansi_to_wide_guest(e, e->info.path); uint32_t n = ARG(2); uint16_t w[512]; x86_rd_wstr(c, wp, w, 512); size_t l = 0; while (w[l]) l++; if (n == 0) RET(0); uint32_t cp = (uint32_t)(l < n - 1 ? l : n - 1); x86mem_write(c->mem, ARG(1), w, cp * 2); x86_wr16(c, ARG(1) + cp * 2, 0); RET(cp); }
static int k_lstrlenA(X86Cpu *c, X86Thunk *t) { (void)t; char b[1024]; int n = x86_rd_cstr(c, ARG(0), b, sizeof(b)); RET(n < 0 ? (uint32_t)strlen(b) : (uint32_t)n); }
static int k_lstrlenW(X86Cpu *c, X86Thunk *t) { (void)t; uint16_t w[1024]; int n = x86_rd_wstr(c, ARG(0), w, 1024); RET(n < 0 ? 1023u : (uint32_t)n); }
static int k_lstrcpyA(X86Cpu *c, X86Thunk *t) { (void)t; char b[1024]; x86_rd_cstr(c, ARG(1), b, sizeof(b)); x86_wr_cstr(c, ARG(0), b, sizeof(b)); RET(ARG(0)); }
static int k_lstrcatA(X86Cpu *c, X86Thunk *t) { (void)t; char a[1024], b[1024]; x86_rd_cstr(c, ARG(0), a, sizeof(a)); x86_rd_cstr(c, ARG(1), b, sizeof(b)); strncat(a, b, sizeof(a) - strlen(a) - 1); x86_wr_cstr(c, ARG(0), a, sizeof(a)); RET(ARG(0)); }
static int k_lstrcmpA(X86Cpu *c, X86Thunk *t) { (void)t; char a[1024], b[1024]; x86_rd_cstr(c, ARG(0), a, sizeof(a)); x86_rd_cstr(c, ARG(1), b, sizeof(b)); RET((uint32_t)(int32_t)strcmp(a, b)); }
static int k_lstrcmpiA(X86Cpu *c, X86Thunk *t) { (void)t; char a[1024], b[1024]; x86_rd_cstr(c, ARG(0), a, sizeof(a)); x86_rd_cstr(c, ARG(1), b, sizeof(b)); RET((uint32_t)(int32_t)strcasecmp(a, b)); }
static int k_lstrcpynA(X86Cpu *c, X86Thunk *t) { (void)t; char b[1024]; x86_rd_cstr(c, ARG(1), b, sizeof(b)); uint32_t n = ARG(2); if (n) { if (strlen(b) >= n) b[n - 1] = 0; x86_wr_cstr(c, ARG(0), b, sizeof(b)); } RET(ARG(0)); }
static int k_MultiByteToWideChar(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t cp = ARG(0), flags = ARG(1); (void)flags; uint32_t src = ARG(2); int srclen = (int)ARG(3); uint32_t dst = ARG(4), dstlen = ARG(5);
    char tmp[1024]; int n = 0; if (srclen < 0) { n = x86_rd_cstr(c, src, tmp, sizeof(tmp)); if (n < 0) n = (int)strlen(tmp); n += 1; } else { n = srclen; if (n > (int)sizeof(tmp)) n = (int)sizeof(tmp); x86mem_read(c->mem, src, tmp, (uint32_t)n); }
    if (dst == 0 || dstlen == 0) RET((uint32_t)n);
    int m = n < (int)dstlen ? n : (int)dstlen; for (int i = 0; i < m; i++) { uint16_t w = (uint8_t)tmp[i]; x86mem_write(c->mem, dst + (uint32_t)i * 2, &w, 2); } (void)cp; RET((uint32_t)m); }
static int k_WideCharToMultiByte(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t wp = ARG(2); int wlen = (int)ARG(3); uint32_t dst = ARG(4), dstlen = ARG(5);
    uint16_t w[1024]; int n = 0; if (wlen < 0) { n = x86_rd_wstr(c, wp, w, 1024); if (n < 0) n = 1023; n += 1; } else { n = wlen; if (n > 1024) n = 1024; x86mem_read(c->mem, wp, w, (uint32_t)n * 2); }
    if (dst == 0 || dstlen == 0) RET((uint32_t)n);
    int m = n < (int)dstlen ? n : (int)dstlen; uint8_t b[1024]; for (int i = 0; i < m; i++) b[i] = (uint8_t)(w[i] & 0xff); x86mem_write(c->mem, dst, b, (uint32_t)m); RET((uint32_t)m); }
static int k_GetACP(X86Cpu *c, X86Thunk *t) { (void)t; RET(1252u); }
static int k_GetOEMCP(X86Cpu *c, X86Thunk *t) { (void)t; RET(437u); }
static int k_GetCPInfo(X86Cpu *c, X86Thunk *t) { (void)t; uint8_t z[20]; memset(z, 0, 20); uint32_t mx = 1; memcpy(z, &mx, 4); z[4] = '?'; x86mem_write(c->mem, ARG(1), z, 20); RET(1); }
static int k_GetStringTypeA(X86Cpu *c, X86Thunk *t) { (void)t; RET(1); }
static int k_GetStringTypeW(X86Cpu *c, X86Thunk *t) { (void)t; RET(1); }
static int k_LCMapStringA(X86Cpu *c, X86Thunk *t) { (void)t; RET(0); }
static int k_GetLocaleInfoA(X86Cpu *c, X86Thunk *t) { (void)t; RET(0); }
static int k_GetUserDefaultLCID(X86Cpu *c, X86Thunk *t) { (void)t; RET(0x409u); }
