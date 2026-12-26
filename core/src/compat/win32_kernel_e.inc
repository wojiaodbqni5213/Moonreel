/* win32_kernel_e.inc — R11: kernel32 extensions commonly used by real VN tools: file attributes / directory
 * enumeration / file times / 64-bit seek / environment store / memory-mapped files / events / console / volume.
 * Original project code; no third-party code. */
#include <sys/stat.h>
#include <dirent.h>
#ifdef _WIN32
#include <direct.h>
#define vg_rmdir _rmdir
#else
#include <unistd.h>
#define vg_rmdir rmdir
#endif

static uint64_t unix_to_ft(int64_t t) { return (uint64_t)(t + 11644473600ll) * 10000000ull; }
static void put_ft(X86Cpu *c, uint32_t addr, uint64_t ft) { if (addr) x86mem_write(c->mem, addr, &ft, 8); }
static const char *kenv_get(WinExt *x, const char *name) {
    if (strcasecmp(name, "PATH") == 0) return ".";
    if (!x) return NULL; size_t nl = strlen(name);
    for (int i = 0; i < x->env_count; i++) { const char *s = x->env_store[i]; if (strncasecmp(s, name, nl) == 0 && s[nl] == '=') return s + nl + 1; }
    return NULL;
}
static void kenv_set(WinExt *x, const char *name, const char *val) {
    if (!x || !name || !name[0]) return; size_t nl = strlen(name);
    for (int i = 0; i < x->env_count; i++) {
        if (strncasecmp(x->env_store[i], name, nl) == 0 && x->env_store[i][nl] == '=') {
            if (!val) { memmove(x->env_store[i], x->env_store[x->env_count - 1], 192); x->env_count--; return; }
            snprintf(x->env_store[i], 192, "%s=%s", name, val); return;
        }
    }
    if (val && x->env_count < WIN_EXT_MAX_ENV) snprintf(x->env_store[x->env_count++], 192, "%s=%s", name, val);
}
static uint32_t k_ext_getenv(X86Cpu *c, uint32_t namep, uint32_t buf, uint32_t n) {
    char name[128]; x86_rd_cstr(c, namep, name, sizeof(name));
    const char *v = kenv_get(winext(kenv(c)), name); if (!v) return 0;
    if (buf && n) { size_t l = strlen(v); if (l + 1 > n) l = n - 1; x86mem_write(c->mem, buf, v, (uint32_t)l); x86_wr8(c, buf + (uint32_t)l, 0); }
    return (uint32_t)strlen(v);
}
static uint32_t kenv_get_var(X86Cpu *c, WinExt *x, uint32_t namep, int wide) {
    char name[128]; if (wide) kwd_to_ansi(c, namep, name, sizeof(name)); else x86_rd_cstr(c, namep, name, sizeof(name));
    const char *v = kenv_get(x, name); if (!v) return 0xFFFFFFFFu;
    uint32_t buf = ARG(1), n = ARG(2);
    if (wide) { if (buf && n) k_ansi_to_wide_guest_copy(c, buf, v, (int)n); return (uint32_t)strlen(v); }
    if (buf && n) { size_t l = strlen(v); if (l + 1 > n) l = n - 1; x86mem_write(c->mem, buf, v, (uint32_t)l); x86_wr8(c, buf + (uint32_t)l, 0); }
    return (uint32_t)strlen(v);
}
static int k_GetEnvironmentVariableW(X86Cpu *c, X86Thunk *t) { (void)t; RET(kenv_get_var(c, winext(kenv(c)), ARG(0), 1)); }
static int k_SetEnvironmentVariableA(X86Cpu *c, X86Thunk *t) { (void)t; char name[128], val[160]; x86_rd_cstr(c, ARG(0), name, sizeof(name));
    if (ARG(1)) x86_rd_cstr(c, ARG(1), val, sizeof(val)); kenv_set(winext(kenv(c)), name, ARG(1) ? val : NULL); RET(1); }
static int k_SetEnvironmentVariableW(X86Cpu *c, X86Thunk *t) { (void)t; char name[128], val[160]; kwd_to_ansi(c, ARG(0), name, sizeof(name));
    if (ARG(1)) kwd_to_ansi(c, ARG(1), val, sizeof(val)); kenv_set(winext(kenv(c)), name, ARG(1) ? val : NULL); RET(1); }
static uint32_t expand_env_impl(X86Cpu *c, WinExt *x, uint32_t srcp, int wide) {
    char src[512]; if (wide) kwd_to_ansi(c, srcp, src, sizeof(src)); else x86_rd_cstr(c, srcp, src, sizeof(src));
    char out[1024]; size_t ol = 0; const char *p = src;
    while (*p && ol + 160 < sizeof(out)) {
        if (*p == '%') { const char *e = strchr(p + 1, '%'); if (e && e > p + 1 && e - p - 1 < 100) {
                char nm[128]; size_t nl = (size_t)(e - p - 1); memcpy(nm, p + 1, nl); nm[nl] = 0; const char *v = kenv_get(x, nm);
                if (v) { size_t vl = strlen(v); if (ol + vl + 1 < sizeof(out)) { memcpy(out + ol, v, vl); ol += vl; } p = e + 1; continue; }
            } }
        out[ol++] = *p++;
    }
    out[ol] = 0; uint32_t dst = ARG(1), n = ARG(2);
    if (wide) { if (dst && n) k_ansi_to_wide_guest_copy(c, dst, out, (int)n); }
    else if (dst && n) { size_t l = ol < n - 1 ? ol : n - 1; x86mem_write(c->mem, dst, out, (uint32_t)l); x86_wr8(c, dst + (uint32_t)l, 0); }
    return (uint32_t)ol + 1;
}
static int k_ExpandEnvironmentStringsA(X86Cpu *c, X86Thunk *t) { (void)t; RET(expand_env_impl(c, winext(kenv(c)), ARG(0), 0)); }
static int k_ExpandEnvironmentStringsW(X86Cpu *c, X86Thunk *t) { (void)t; RET(expand_env_impl(c, winext(kenv(c)), ARG(0), 1)); }

static uint32_t get_attrs(WinEnv *e, const char *path) {
    struct stat st; if (stat(path, &st) != 0) { e->last_error = 2; return 0xFFFFFFFFu; }
    (void)e; return (st.st_mode & S_IFDIR) ? 0x10u : 0x80u;
}
static int k_GetFileAttributesA(X86Cpu *c, X86Thunk *t) { (void)t; char p[512]; x86_rd_cstr(c, ARG(0), p, sizeof(p)); RET(get_attrs(kenv(c), p)); }
static int k_GetFileAttributesW(X86Cpu *c, X86Thunk *t) { (void)t; char p[512]; kwd_to_ansi(c, ARG(0), p, sizeof(p)); RET(get_attrs(kenv(c), p)); }
static int k_GetFileAttributesExA(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); char p[512]; x86_rd_cstr(c, ARG(0), p, sizeof(p)); uint32_t out = ARG(2);
    struct stat st; if (stat(p, &st) != 0) { e->last_error = 2; RET(0); }
    if (out) { uint32_t attr = (st.st_mode & S_IFDIR) ? 0x10u : 0x80u; uint64_t ct = unix_to_ft((int64_t)st.st_ctime), at = unix_to_ft((int64_t)st.st_atime), wt = unix_to_ft((int64_t)st.st_mtime);
        uint64_t sz = (uint64_t)st.st_size; x86mem_write(c->mem, out, &attr, 4); x86mem_write(c->mem, out + 4, &ct, 8); x86mem_write(c->mem, out + 12, &at, 8); x86mem_write(c->mem, out + 20, &wt, 8);
        uint32_t hi = (uint32_t)(sz >> 32), lo = (uint32_t)sz; x86mem_write(c->mem, out + 28, &hi, 4); x86mem_write(c->mem, out + 32, &lo, 4); }
    RET(1); }
static int k_SetFilePointerEx(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); int slot = wslot_from_fake_handle(e, ARG(0)); if (slot < 0 || !e->fds[slot]) { e->last_error = 6; RET(0); }
    uint64_t dist = (uint64_t)ARG(1) | ((uint64_t)ARG(2) << 32); uint32_t method = ARG(4); int whence = method == 0 ? SEEK_SET : method == 1 ? SEEK_CUR : SEEK_END;
    if (fseeko(e->fds[slot], (off_t)(int64_t)dist, whence) != 0) { e->last_error = 87; RET(0); }
    int64_t pos = (int64_t)ftello(e->fds[slot]); if (ARG(3)) x86mem_write(c->mem, ARG(3), &pos, 8); RET(1); }
static int k_GetFileTime(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); int slot = wslot_from_fake_handle(e, ARG(0)); uint64_t ft = 0;
    if (slot >= 0 && e->fds[slot]) { struct stat st; if (fstat(fileno(e->fds[slot]), &st) == 0) ft = unix_to_ft((int64_t)st.st_mtime); }
    put_ft(c, ARG(1), ft); put_ft(c, ARG(2), ft); put_ft(c, ARG(3), ft); RET(1); }
static int k_SetFileTime(X86Cpu *c, X86Thunk *t) { (void)t; (void)c; RET(1); }
static int k_SetFileAttributesA(X86Cpu *c, X86Thunk *t) { (void)t; (void)c; RET(1); }
static int k_GetFileInformationByHandle(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); int slot = wslot_from_fake_handle(e, ARG(0)); uint32_t out = ARG(1); if (slot < 0 || !e->fds[slot] || !out) RET(0);
    struct stat st; if (fstat(fileno(e->fds[slot]), &st) != 0) RET(0);
    uint8_t b[52]; memset(b, 0, sizeof(b)); uint32_t attr = (st.st_mode & S_IFDIR) ? 0x10u : 0x80u; memcpy(b, &attr, 4);
    uint64_t ct = unix_to_ft((int64_t)st.st_ctime), at = unix_to_ft((int64_t)st.st_atime), wt = unix_to_ft((int64_t)st.st_mtime);
    memcpy(b + 4, &ct, 8); memcpy(b + 12, &at, 8); memcpy(b + 20, &wt, 8); uint32_t serial = 0x12345678u; memcpy(b + 28, &serial, 4);
    uint64_t sz = (uint64_t)st.st_size; memcpy(b + 32, &sz, 8); uint32_t nlinks = 1; memcpy(b + 40, &nlinks, 4);
    x86mem_write(c->mem, out, b, 52); RET(1); }
static int k_CompareFileTime(X86Cpu *c, X86Thunk *t) { (void)t; uint64_t a = 0, b = 0; x86mem_read(c->mem, ARG(0), &a, 8); x86mem_read(c->mem, ARG(1), &b, 8); RET(a < b ? (uint32_t)-1 : a > b ? 1u : 0u); }
static int k_FileTimeToLocalFileTime(X86Cpu *c, X86Thunk *t) { (void)t; uint64_t v = 0; x86mem_read(c->mem, ARG(0), &v, 8); x86mem_write(c->mem, ARG(1), &v, 8); RET(1); }
static int k_LocalFileTimeToFileTime(X86Cpu *c, X86Thunk *t) { return k_FileTimeToLocalFileTime(c, t); }
static int k_GetSystemTimePreciseAsFileTime(X86Cpu *c, X86Thunk *t) { (void)t; FILETIME ft; GetSystemTimeAsFileTime(&ft); uint64_t v = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime; x86mem_write(c->mem, ARG(0), &v, 8); RET(0); }
static int k_GetVolumeInformationA(X86Cpu *c, X86Thunk *t) { (void)t; if (ARG(1) && ARG(2) >= 6) { memcpy(x86mem_ptr(c->mem, ARG(1)), "VGEMU", 6); } if (ARG(3)) x86_wr32(c, ARG(3), 0x1234ABCDu);
    if (ARG(4)) x86_wr32(c, ARG(4), 255); if (ARG(5)) x86_wr32(c, ARG(5), 0x3E7FFu); if (ARG(6) && ARG(7) >= 6) { memcpy(x86mem_ptr(c->mem, ARG(6)), "FAT32", 6); } RET(1); }
static int k_GetVolumeInformationW(X86Cpu *c, X86Thunk *t) { (void)t; if (ARG(1) && ARG(2) >= 6) k_ansi_to_wide_guest_copy(c, ARG(1), "VGEMU", (int)ARG(2)); if (ARG(3)) x86_wr32(c, ARG(3), 0x1234ABCDu);
    if (ARG(4)) x86_wr32(c, ARG(4), 255); if (ARG(5)) x86_wr32(c, ARG(5), 0x3E7FFu); if (ARG(6) && ARG(7) >= 6) k_ansi_to_wide_guest_copy(c, ARG(6), "FAT32", (int)ARG(7)); RET(1); }
static int k_GetDriveTypeA(X86Cpu *c, X86Thunk *t) { (void)t; (void)c; RET(3); }
static int k_GetDriveTypeW(X86Cpu *c, X86Thunk *t) { (void)t; (void)c; RET(3); }
static int k_GetLogicalDrives(X86Cpu *c, X86Thunk *t) { (void)t; (void)c; RET(0x4u); }
static int k_GetLogicalDriveStringsA(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t n = ARG(0), buf = ARG(1); if (n >= 4 && buf) x86mem_write(c->mem, buf, "C:\\\0\0", 5); RET(4); }
static int k_GetLogicalDriveStringsW(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t n = ARG(0), buf = ARG(1); if (n >= 4 && buf) { const uint16_t w[5] = { 'C', ':', '\\', 0, 0 }; x86mem_write(c->mem, buf, w, 10); } RET(4); }
static int k_GetDiskFreeSpaceA(X86Cpu *c, X86Thunk *t) { (void)t; if (ARG(1)) x86_wr32(c, ARG(1), 8); if (ARG(2)) x86_wr32(c, ARG(2), 512); if (ARG(3)) x86_wr32(c, ARG(3), 0x100000); if (ARG(4)) x86_wr32(c, ARG(4), 0x200000); RET(1); }
static int k_GetDiskFreeSpaceExA(X86Cpu *c, X86Thunk *t) { (void)t; uint64_t v[4] = { 8ull * 512ull * 0x100000ull, 0x100000ull * 512ull * 8ull, 0x100000ull * 512ull * 8ull, 0x200000ull * 512ull * 8ull }; v[0] = v[1];
    if (ARG(1)) x86mem_write(c->mem, ARG(1), &v[1], 8); if (ARG(2)) x86mem_write(c->mem, ARG(2), &v[3], 8); if (ARG(3)) x86mem_write(c->mem, ARG(3), &v[2], 8); RET(1); }
static int k_IsWow64Process(X86Cpu *c, X86Thunk *t) { (void)t; if (ARG(1)) x86_wr32(c, ARG(1), 0); RET(1); }
static int k_GetNativeSystemInfo(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t vals[9] = { 0, 0x1000, 0x10000, 0x7FFEFFFF, 0xF, 4, 586, 0x10000, 6 }; x86mem_write(c->mem, ARG(0), vals, 36); RET(0); }
static int k_GetProcessTimes(X86Cpu *c, X86Thunk *t) { (void)t; for (int i = 1; i <= 4; i++) if (ARG(i)) { uint64_t z = 0; x86mem_write(c->mem, ARG(i), &z, 8); } RET(1); }
/* ---- directory enumeration ---- */
static int wild_match(const char *pat, const char *name) {
    const char *p = pat, *n = name;
    while (*p) {
        if (*p == '*') { p++; while (*p == '*') p++; if (!*p) return 1; for (const char *t = n; ; t++) { if (wild_match(p, t)) return 1; if (!*t) return 0; } }
        if (!*n) return 0;
        if (*p != '?' && tolower((unsigned char)*p) != tolower((unsigned char)*n)) return 0;
        p++; n++;
    }
    return *n == 0;
}
static int find_fill(X86Cpu *c, WinFindState *f, const char *name, uint32_t out, int wide) {
    WinEnv *e = kenv(c); struct stat st; char full[640]; if (stat(name, &st) != 0) memset(&st, 0, sizeof(st));
    uint32_t attr = (st.st_mode & S_IFDIR) ? 0x10u : 0x80u;
    if (wide) {
        uint8_t b[592]; memset(b, 0, sizeof(b)); memcpy(b, &attr, 4); uint64_t ct = unix_to_ft((int64_t)st.st_ctime), at = unix_to_ft((int64_t)st.st_atime), wt = unix_to_ft((int64_t)st.st_mtime);
        memcpy(b + 4, &ct, 8); memcpy(b + 12, &at, 8); memcpy(b + 20, &wt, 8); uint64_t sz = (uint64_t)st.st_size; memcpy(b + 28, &sz, 8);
        int l = (int)strlen(name); if (l > 259) l = 259; for (int i = 0; i < l; i++) { uint16_t w = (uint16_t)(uint8_t)name[i]; memcpy(b + 44 + i * 2, &w, 2); }
        x86mem_write(e->mem, out, b, 592);
    } else {
        uint8_t b[320]; memset(b, 0, sizeof(b)); memcpy(b, &attr, 4); uint64_t ct = unix_to_ft((int64_t)st.st_ctime), at = unix_to_ft((int64_t)st.st_atime), wt = unix_to_ft((int64_t)st.st_mtime);
        memcpy(b + 4, &ct, 8); memcpy(b + 12, &at, 8); memcpy(b + 20, &wt, 8); uint64_t sz = (uint64_t)st.st_size; memcpy(b + 28, &sz, 8);
        int l = (int)strlen(name); if (l > 259) l = 259; memcpy(b + 44, name, (size_t)l);
        x86mem_write(e->mem, out, b, 320);
    }
    (void)full; return 1;
}
static int find_open(X86Cpu *c, const char *pattern, uint32_t out, int wide) {
    WinEnv *e = kenv(c); WinExt *x = winext(e); if (!x) RET(0);
    char pat[512]; snprintf(pat, sizeof(pat), "%s", pattern); for (char *q = pat; *q; q++) if (*q == '\\') *q = '/';
    char *slash = strrchr(pat, '/'); char dir[512], base[128];
    if (slash) { size_t dl = (size_t)(slash - pat); if (dl == 0) { dir[0] = '/'; dir[1] = 0; } else { memcpy(dir, pat, dl); dir[dl] = 0; } snprintf(base, sizeof(base), "%s", slash + 1); }
    else { strcpy(dir, "."); snprintf(base, sizeof(base), "%s", pat); }
    if (!base[0] || strcmp(base, "*.*") == 0) strcpy(base, "*");
    if (!dir[0]) strcpy(dir, ".");
    DIR *d = opendir(dir); if (!d) { e->last_error = 3; RET(0xFFFFFFFFu); }
    for (int i = 1; i < WIN_EXT_MAX_FIND; i++) if (!x->fnd[i].used) {
        WinFindState *f = &x->fnd[i]; memset(f, 0, sizeof(*f)); f->used = 1; f->dir = d; f->handle = 0x8C000000u | (uint32_t)i; snprintf(f->pat, sizeof(f->pat), "%s", base); snprintf(f->dir_path, sizeof(f->dir_path), "%s", dir);
        struct dirent *de; int found = 0;
        while ((de = readdir(d)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
            if (!wild_match(f->pat, de->d_name)) continue;
            char full[1024]; snprintf(full, sizeof(full), "%s/%s", dir, de->d_name);
            struct stat st; if (stat(full, &st) == 0) {
                /* reuse find_fill with the joined path for stat, but write the bare name: emulate via temp swap */
                char saved[128]; (void)saved;
                uint32_t attr = (st.st_mode & S_IFDIR) ? 0x10u : 0x80u; uint64_t ct = unix_to_ft((int64_t)st.st_ctime), at = unix_to_ft((int64_t)st.st_atime), wt = unix_to_ft((int64_t)st.st_mtime); uint64_t sz = (uint64_t)st.st_size;
                int l = (int)strlen(de->d_name); if (l > 259) l = 259;
                if (wide) { uint8_t b[592]; memset(b, 0, sizeof(b)); memcpy(b, &attr, 4); memcpy(b + 4, &ct, 8); memcpy(b + 12, &at, 8); memcpy(b + 20, &wt, 8); memcpy(b + 28, &sz, 8); for (int k = 0; k < l; k++) { uint16_t w = (uint16_t)(uint8_t)de->d_name[k]; memcpy(b + 44 + k * 2, &w, 2); } x86mem_write(e->mem, out, b, 592); }
                else { uint8_t b[320]; memset(b, 0, sizeof(b)); memcpy(b, &attr, 4); memcpy(b + 4, &ct, 8); memcpy(b + 12, &at, 8); memcpy(b + 20, &wt, 8); memcpy(b + 28, &sz, 8); memcpy(b + 44, de->d_name, (size_t)l); x86mem_write(e->mem, out, b, 320); }
                found = 1; break;
            }
        }
        if (found) { e->last_error = 0; RET(f->handle); }
        closedir(d); f->used = 0; f->dir = NULL; e->last_error = 2; RET(0xFFFFFFFFu);
    }
    closedir(d); e->last_error = 8; RET(0xFFFFFFFFu);
}
static int k_FindFirstFileA(X86Cpu *c, X86Thunk *t) { (void)t; char pat[512]; if (x86_rd_cstr(c, ARG(0), pat, sizeof(pat)) < 0) pat[511] = 0; return find_open(c, pat, ARG(1), 0); }
static int k_FindFirstFileW(X86Cpu *c, X86Thunk *t) { (void)t; char pat[512]; kwd_to_ansi(c, ARG(0), pat, sizeof(pat)); return find_open(c, pat, ARG(1), 1); }
static int find_next(X86Cpu *c, uint32_t h, uint32_t out, int wide) {
    WinEnv *e = kenv(c); WinExt *x = winext(e); if (!x || (h & 0xFFFFFF00u) != 0x8C000000u) RET(0);
    int i = (int)(h & 0xffu); if (i >= WIN_EXT_MAX_FIND || !x->fnd[i].used || !x->fnd[i].dir) RET(0);
    WinFindState *f = &x->fnd[i]; struct dirent *de;
    while ((de = readdir((DIR *)f->dir)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        if (!wild_match(f->pat, de->d_name)) continue;
        struct stat st; char full[1024]; snprintf(full, sizeof(full), "%s/%s", f->dir_path, de->d_name);
        if (stat(full, &st) != 0) memset(&st, 0, sizeof(st));
        uint32_t attr = (st.st_mode & S_IFDIR) ? 0x10u : 0x80u; uint64_t ct = unix_to_ft((int64_t)st.st_ctime), at = unix_to_ft((int64_t)st.st_atime), wt = unix_to_ft((int64_t)st.st_mtime); uint64_t sz = (uint64_t)st.st_size;
        int l = (int)strlen(de->d_name); if (l > 259) l = 259;
        if (wide) { uint8_t b[592]; memset(b, 0, sizeof(b)); memcpy(b, &attr, 4); memcpy(b + 4, &ct, 8); memcpy(b + 12, &at, 8); memcpy(b + 20, &wt, 8); memcpy(b + 28, &sz, 8); for (int k = 0; k < l; k++) { uint16_t w = (uint16_t)(uint8_t)de->d_name[k]; memcpy(b + 44 + k * 2, &w, 2); } x86mem_write(e->mem, out, b, 592); }
        else { uint8_t b[320]; memset(b, 0, sizeof(b)); memcpy(b, &attr, 4); memcpy(b + 4, &ct, 8); memcpy(b + 12, &at, 8); memcpy(b + 20, &wt, 8); memcpy(b + 28, &sz, 8); memcpy(b + 44, de->d_name, (size_t)l); x86mem_write(e->mem, out, b, 320); }
        RET(1);
    }
    e->last_error = 18; RET(0);
}
static int k_FindNextFileA(X86Cpu *c, X86Thunk *t) { (void)t; return find_next(c, ARG(0), ARG(1), 0); }
static int k_FindNextFileW(X86Cpu *c, X86Thunk *t) { (void)t; return find_next(c, ARG(0), ARG(1), 1); }
static int k_FindClose(X86Cpu *c, X86Thunk *t) { (void)t; WinExt *x = winext(kenv(c)); uint32_t h = ARG(0);
    if (x && (h & 0xFFFFFF00u) == 0x8C000000u) { int i = (int)(h & 0xffu); if (i < WIN_EXT_MAX_FIND && x->fnd[i].used) { if (x->fnd[i].dir) closedir((DIR *)x->fnd[i].dir); x->fnd[i].dir = NULL; x->fnd[i].used = 0; } }
    RET(1); }
/* ---- memory-mapped files ---- */
static int k_CreateFileMappingA(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); WinExt *x = winext(e); if (!x) RET(0);
    for (int i = 1; i < WIN_EXT_MAX_MAP; i++) if (!x->map[i].used) {
        int slot = wslot_from_fake_handle(e, ARG(0)); uint32_t sz = ARG(4);
        if (sz == 0 && slot >= 0 && e->fds[slot]) { FILE *f = e->fds[slot]; long cur = ftell(f); fseek(f, 0, SEEK_END); sz = (uint32_t)ftell(f); fseek(f, cur, SEEK_SET); }
        if (sz == 0) { e->last_error = 87; RET(0); }
        x->map[i].used = 1; x->map[i].handle = 0x8A000000u | (uint32_t)i; x->map[i].slot = slot; x->map[i].size = sz; RET(x->map[i].handle);
    }
    RET(0); }
static int k_CreateFileMappingW(X86Cpu *c, X86Thunk *t) { return k_CreateFileMappingA(c, t); }
static int k_MapViewOfFile(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); WinExt *x = winext(e); uint32_t h = ARG(0); if (!x || (h & 0xFFFFFF00u) != 0x8A000000u) RET(0);
    int i = (int)(h & 0xffu); if (i >= WIN_EXT_MAX_MAP || !x->map[i].used) RET(0);
    if (ARG(2) || ARG(3)) { e->last_error = 87; RET(0); } /* non-zero file offset views are not modelled */
    WinFileMap *m = &x->map[i]; uint32_t n = ARG(4); if (n == 0 || n > m->size) n = m->size;
    uint32_t p = wmalloc(e, n + 16); if (!p) { e->last_error = 8; RET(0); }
    if (m->slot >= 0 && e->fds[m->slot]) { FILE *f = e->fds[m->slot]; long cur = ftell(f); fseek(f, 0, SEEK_SET); size_t got = fread(x86mem_ptr(e->mem, p), 1, n, f); (void)got; fseek(f, cur, SEEK_SET); e->bytes_read += n; }
    RET(p); }
static int k_UnmapViewOfFile(X86Cpu *c, X86Thunk *t) { (void)t; (void)c; RET(1); }
static int k_FlushViewOfFile(X86Cpu *c, X86Thunk *t) { (void)t; (void)c; RET(1); }
/* ---- events / processes ---- */
static int k_CreateEventA(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); WinExt *x = winext(e); if (!x) RET(0);
    for (int i = 1; i < WIN_EXT_MAX_EVENTS; i++) if (!x->ev[i].used) { x->ev[i].used = 1; x->ev[i].handle = 0x8E000000u | (uint32_t)i; x->ev[i].manual = ARG(1) ? 1 : 0; x->ev[i].signalled = ARG(2) ? 1 : 0; RET(x->ev[i].handle); }
    RET(0); }
static int k_CreateEventW(X86Cpu *c, X86Thunk *t) { return k_CreateEventA(c, t); }
static int k_SetEvent(X86Cpu *c, X86Thunk *t) { (void)t; WinExt *x = winext(kenv(c)); uint32_t h = ARG(0); if (x && (h & 0xFFFFFF00u) == 0x8E000000u) { int i = (int)(h & 0xffu); if (i < WIN_EXT_MAX_EVENTS && x->ev[i].used) x->ev[i].signalled = 1; } RET(1); }
static int k_ResetEvent(X86Cpu *c, X86Thunk *t) { (void)t; WinExt *x = winext(kenv(c)); uint32_t h = ARG(0); if (x && (h & 0xFFFFFF00u) == 0x8E000000u) { int i = (int)(h & 0xffu); if (i < WIN_EXT_MAX_EVENTS && x->ev[i].used) x->ev[i].signalled = 0; } RET(1); }
static int k_WaitForSingleObject(X86Cpu *c, X86Thunk *t) { (void)t; (void)c; RET(0); }
static int k_OpenProcess(X86Cpu *c, X86Thunk *t) { (void)t; (void)c; RET(0x40000001u); }
static int k_DuplicateHandle(X86Cpu *c, X86Thunk *t) { (void)t; if (ARG(3)) x86_wr32(c, ARG(3), ARG(1)); RET(1); }
static int k_GetExitCodeProcess(X86Cpu *c, X86Thunk *t) { (void)t; if (ARG(1)) x86_wr32(c, ARG(1), (uint32_t)kenv(c)->exit_code); RET(1); }
static int k_CreateMutexA(X86Cpu *c, X86Thunk *t) { (void)t; (void)c; RET(0x40000002u); }
static int k_ReleaseMutex(X86Cpu *c, X86Thunk *t) { (void)t; (void)c; RET(1); }
/* ---- console ---- */
static int k_AllocConsole(X86Cpu *c, X86Thunk *t) { (void)t; (void)c; RET(1); }
static int k_FreeConsole(X86Cpu *c, X86Thunk *t) { (void)t; (void)c; RET(1); }
static int k_GetConsoleCP(X86Cpu *c, X86Thunk *t) { (void)t; (void)c; RET(437u); }
static int k_GetConsoleOutputCP(X86Cpu *c, X86Thunk *t) { (void)t; (void)c; RET(437u); }
static int k_SetConsoleTitleA(X86Cpu *c, X86Thunk *t) { (void)t; (void)c; RET(1); }
static int k_SetConsoleTitleW(X86Cpu *c, X86Thunk *t) { (void)t; (void)c; RET(1); }
static int k_GetConsoleTitleA(X86Cpu *c, X86Thunk *t) { (void)t; if (ARG(0)) x86_wr8(c, ARG(0), 0); RET(0); }
static int k_SetConsoleTextAttribute(X86Cpu *c, X86Thunk *t) { (void)t; (void)c; RET(1); }
static int k_WriteConsoleOutputCharacterA(X86Cpu *c, X86Thunk *t) { (void)t; if (ARG(4)) x86_wr32(c, ARG(4), ARG(2)); RET(1); }
static int k_GetConsoleScreenBufferInfo(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t out = ARG(1); if (out) { uint16_t b[11]; memset(b, 0, sizeof(b)); b[0] = 80; b[1] = 25; b[7] = 7; x86mem_write(c->mem, out, b, 22); } RET(1); }
/* ---- misc ---- */
static int k_RemoveDirectoryA(X86Cpu *c, X86Thunk *t) { (void)t; char p[512]; x86_rd_cstr(c, ARG(0), p, sizeof(p)); RET(vg_rmdir(p) == 0 ? 1u : 0u); }
static int k_RemoveDirectoryW(X86Cpu *c, X86Thunk *t) { (void)t; char p[512]; kwd_to_ansi(c, ARG(0), p, sizeof(p)); RET(vg_rmdir(p) == 0 ? 1u : 0u); }
static int k_CreateDirectoryW(X86Cpu *c, X86Thunk *t) { (void)t; (void)c; RET(1); }
static int copy_file(const char *src, const char *dst, int fail_if_exists) {
    if (fail_if_exists) { FILE *e = fopen(dst, "rb"); if (e) { fclose(e); return 0; } }
    FILE *in = fopen(src, "rb"); if (!in) return 0; FILE *out = fopen(dst, "wb"); if (!out) { fclose(in); return 0; }
    char buf[8192]; size_t n; int ok = 1; while ((n = fread(buf, 1, sizeof(buf), in)) > 0) if (fwrite(buf, 1, n, out) != n) { ok = 0; break; }
    fclose(in); fclose(out); return ok;
}
static int k_CopyFileA(X86Cpu *c, X86Thunk *t) { (void)t; char a[512], b[512]; x86_rd_cstr(c, ARG(0), a, sizeof(a)); x86_rd_cstr(c, ARG(1), b, sizeof(b)); RET(copy_file(a, b, (int)ARG(2)) ? 1u : 0u); }
static int k_CopyFileW(X86Cpu *c, X86Thunk *t) { (void)t; char a[512], b[512]; kwd_to_ansi(c, ARG(0), a, sizeof(a)); kwd_to_ansi(c, ARG(1), b, sizeof(b)); RET(copy_file(a, b, (int)ARG(2)) ? 1u : 0u); }
static int k_SearchPathA(X86Cpu *c, X86Thunk *t) { (void)t; (void)c; RET(0); }
static int k_GetShortPathNameA(X86Cpu *c, X86Thunk *t) { (void)t; char p[512]; x86_rd_cstr(c, ARG(0), p, sizeof(p)); uint32_t n = ARG(1), out = ARG(2); size_t l = strlen(p); if (out && n > l) x86mem_write(c->mem, out, p, (uint32_t)l + 1); RET((uint32_t)l); }
static int k_GetLongPathNameA(X86Cpu *c, X86Thunk *t) { return k_GetShortPathNameA(c, t); }
static int k_GetSystemDirectoryW(X86Cpu *c, X86Thunk *t) { (void)t; const char *s = "C:\\Windows\\System32"; uint32_t n = ARG(1); if (n < 20) RET(0); k_ansi_to_wide_guest_copy(c, ARG(0), s, (int)n); RET((uint32_t)strlen(s)); }
static int k_GetWindowsDirectoryW(X86Cpu *c, X86Thunk *t) { (void)t; const char *s = "C:\\Windows"; uint32_t n = ARG(1); if (n < 11) RET(0); k_ansi_to_wide_guest_copy(c, ARG(0), s, (int)n); RET((uint32_t)strlen(s)); }
static int k_GetTempFileNameA(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); char pref[16]; x86_rd_cstr(c, ARG(1), pref, sizeof(pref)); char p[64]; uint32_t uniq = ARG(2); if (!uniq) uniq = ++e->temp_counter; snprintf(p, sizeof(p), "%s%04x.tmp", pref, uniq & 0xffffu);
    uint32_t out = ARG(3), n = ARG(2) ? ARG(2) : 64; uint32_t pl = (uint32_t)strlen(p); if (out && pl + 1 <= n) x86mem_write(c->mem, out, p, pl + 1); RET(uniq); }
static int k_InterlockedExchangeAdd(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t p = ARG(0), v = ARG(1), old = x86_rd32(c, p); x86_wr32(c, p, old + v); RET(old); }
static int k_FlushInstructionCache(X86Cpu *c, X86Thunk *t) { (void)t; (void)c; RET(1); }
static int k_lstrcpyW(X86Cpu *c, X86Thunk *t) { (void)t; uint16_t w[1024]; x86_rd_wstr(c, ARG(1), w, 1024); size_t l = 0; while (l < 1023 && w[l]) l++; x86mem_write(c->mem, ARG(0), w, (uint32_t)(l + 1) * 2); RET(ARG(0)); }
static int k_lstrcatW(X86Cpu *c, X86Thunk *t) { (void)t; uint16_t a[1024], b[1024]; x86_rd_wstr(c, ARG(0), a, 1024); x86_rd_wstr(c, ARG(1), b, 1024); size_t la = 0; while (la < 1023 && a[la]) la++; size_t lb = 0; while (lb < 1023 - la && b[lb]) { a[la + lb] = b[lb]; lb++; } a[la + lb] = 0; x86mem_write(c->mem, ARG(0), a, (uint32_t)(la + lb + 1) * 2); RET(ARG(0)); }
static int k_lstrcmpW(X86Cpu *c, X86Thunk *t) { (void)t; uint16_t a[1024], b[1024]; x86_rd_wstr(c, ARG(0), a, 1024); x86_rd_wstr(c, ARG(1), b, 1024); size_t i = 0; while (a[i] && a[i] == b[i]) i++; RET((uint32_t)(int32_t)((int)a[i] - (int)b[i])); }
