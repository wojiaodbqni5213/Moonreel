/* harness_compat_win32_ext.c — R11 tests for the expanded Win32 API coverage: kernel32 file/dir/env/time/mmap/event,
 * gdi32 soft-surface shims landing in the C3 gfx_bridge, user32 window/message/keyboard on C4 DirectInput state,
 * advapi32 in-env registry + CryptoAPI, msvcrt wide strings / snprintf / sscanf / qsort / _s helpers.
 * All calls go through the real import resolution + synthetic thunk path (winenv_resolve + x86_call_guest).
 * Original project test code (compat-runtime-dev, R11). C99. */
#include "vgemu/compat/x86_32.h"
#include "vgemu/compat/pe32.h"
#include "vgemu/compat/win32_env.h"
#include "vgemu/compat/media_bridge.h"
#include "vgemu/compat/gfx_bridge.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int pass, fail;
#define CHECK(cond, name) do { if (cond) { pass++; printf("PASS %s\n", name); } else { fail++; printf("FAIL %s (line %d)\n", name, __LINE__); } } while (0)
#define DBG(...) do { if (getenv("VG_DEBUG_EXT")) printf(__VA_ARGS__); } while (0)

static X86Cpu g_cpu; static WinEnv g_env; static X86Mem *g_mem;
static int call(const char *dll, const char *name, int nargs, const uint32_t *args, uint32_t *ret) {
    uint32_t a = 0, sz = 0; char fam[32]; size_t k = 0; for (; dll[k] && k < 20; k++) fam[k] = (char)(dll[k] == '.' ? 0 : dll[k]); fam[k] = 0;
    int rc = winenv_resolve(&g_env, dll, name, 0, &a, &sz);
    if (rc != 0 || !a) { printf("  resolve failed: %s!%s rc=%d\n", dll, name, rc); if (ret) *ret = 0; return -1; }
    uint32_t r = 0; int r2 = x86_call_guest(&g_cpu, a, nargs, args, &r);
    if (ret) *ret = r; return r2;
}
#define CALL0(dll, name) do { uint32_t r_ = 0; call(dll, name, 0, NULL, &r_); return r_; } while (0)

static void w16(uint8_t *p, uint32_t o, uint16_t v) { memcpy(p + o, &v, 2); }
static void w32(uint8_t *p, uint32_t o, uint32_t v) { memcpy(p + o, &v, 4); }
static void build_pe(uint8_t *img, size_t n) {
    memset(img, 0, n); img[0] = 'M'; img[1] = 'Z'; w32(img, 0x3c, 0x80); memcpy(img + 0x80, "PE\0\0", 4);
    uint32_t cf = 0x84; w16(img, cf + 0, 0x014c); w16(img, cf + 2, 1); w32(img, cf + 4, 0x60000000u); w16(img, cf + 16, 0xE0); w16(img, cf + 18, 0x0102);
    uint32_t opt = cf + 20; w16(img, opt + 0, 0x10b); w32(img, opt + 4, 0x200); w32(img, opt + 16, 0x1000); w32(img, opt + 20, 0x1000); w32(img, opt + 24, 0x2000);
    w32(img, opt + 28, 0x400000); w32(img, opt + 32, 0x1000); w32(img, opt + 36, 0x200); w32(img, opt + 56, 0x2000); w32(img, opt + 60, 0x200); w16(img, opt + 68, 3); w32(img, opt + 92, 16);
    uint32_t sh = opt + 0xE0; memcpy(img + sh, ".text", 6); w32(img, sh + 8, 0x1000); w32(img, sh + 12, 0x1000); w32(img, sh + 16, 0x200); w32(img, sh + 20, 0x400); w32(img, sh + 36, 0x60000020);
    static const uint8_t code[] = { 0xB8, 0x78, 0x56, 0x34, 0x12, 0xC3 }; memcpy(img + 0x400, code, sizeof(code));
}
static char g_tmp[520];
static void tpath(char *out, size_t cap, const char *name) { const char *tmp = getenv("TEMP"); if (!tmp || !tmp[0]) tmp = getenv("TMPDIR"); if (!tmp || !tmp[0]) tmp = "."; snprintf(out, cap, "%s/%s", tmp, name); }
static uint32_t g_g_mem(const void *src, uint32_t n) { uint32_t p = wmalloc(&g_env, n); x86mem_write(g_mem, p, src, n); return p; }
static uint32_t g_str(const char *s) { return wmalloc_str(&g_env, s); }
static void g_read(uint32_t addr, void *dst, uint32_t n) { x86mem_read(g_mem, addr, dst, n); }

int main(void) {
    char tmpdir[512]; tpath(tmpdir, sizeof(tmpdir), "");
    size_t tl = strlen(tmpdir); if (tl && tmpdir[tl - 1] == '/') tmpdir[tl - 1] = 0;
    tpath(g_tmp, sizeof(g_tmp), "vg_compat_win32_ext_r11.pe");
    uint8_t img[0x600]; build_pe(img, sizeof(img));
    FILE *f = fopen(g_tmp, "wb"); if (!f) { printf("cannot write temp PE %s\n", g_tmp); return 2; } fwrite(img, 1, sizeof(img), f); fclose(f);

    Pe32Info info; char err[256] = {0};
    int rc = pe32_parse_file(g_tmp, &info, err, sizeof(err));
    g_mem = x86mem_create(); x86_init(&g_cpu, g_mem);
    uint32_t base = 0; pe32_load(g_tmp, g_mem, &info, &base, err, sizeof(err));
    char *gargv[1] = { g_tmp }; winenv_init(&g_env, &g_cpu, g_mem, &info, base, 1, gargv); g_cpu.user = &g_env;
    /* a code page for the guest comparator used by qsort/bsearch (mem[4]=a, mem[8]=b -> [a]-[b]) */
    x86mem_map(g_mem, 0x402000u, 0x1000u, X86_PROT_RWX);
    static const uint8_t cmpcode[] = { 0x8B,0x44,0x24,0x04, 0x8B,0x4C,0x24,0x08, 0x8B,0x00, 0x2B,0x01, 0xC3 };
    x86mem_write(g_mem, 0x402000u, cmpcode, sizeof(cmpcode));

    /* ---------- 1. table coverage & uniqueness ---------- */
    printf("  api tables: kernel=%d crt=%d\n", vg_kernel_api_count, vg_crt_api_count);
    CHECK(vg_kernel_api_count >= 200 && vg_crt_api_count >= 180, "tables: kernel>=200 and crt>=180 API entries after R11");
    {
        int dup = 0;
        for (int i = 0; i < vg_kernel_api_count; i++) for (int j = i + 1; j < vg_kernel_api_count; j++)
            if (strcasecmp(vg_kernel_apis[i].name, vg_kernel_apis[j].name) == 0 && strcasecmp(vg_kernel_apis[i].dll, vg_kernel_apis[j].dll) == 0) { dup++; printf("  dup kernel %s\n", vg_kernel_apis[i].name); }
        for (int i = 0; i < vg_crt_api_count; i++) for (int j = i + 1; j < vg_crt_api_count; j++)
            if (strcasecmp(vg_crt_apis[i].name, vg_crt_apis[j].name) == 0) { dup++; printf("  dup crt %s\n", vg_crt_apis[i].name); }
        CHECK(dup == 0, "tables: no duplicate (dll,name) entries");
    }
    CHECK(vg_api_lookup("kernel32", "GetFileAttributesA") && vg_api_lookup("kernel32", "CreateFileMappingA") && vg_api_lookup("kernel32", "MapViewOfFile") && vg_api_lookup("kernel32", "FindFirstFileW") && vg_api_lookup("kernel32", "GetEnvironmentVariableW"), "lookup: kernel32 R11 file/dir/mmap/env APIs present");
    CHECK(vg_api_lookup("gdi32", "CreateDIBSection") && vg_api_lookup("gdi32", "BitBlt") && vg_api_lookup("gdi32", "StretchDIBits") && vg_api_lookup("user32", "wsprintfA") && vg_api_lookup("user32", "PeekMessageA"), "lookup: gdi32 soft-surface + user32 message/format APIs present");
    CHECK(vg_api_lookup("advapi32", "RegCreateKeyExA") && vg_api_lookup("advapi32", "RegQueryValueExW") && vg_api_lookup("advapi32", "CryptGenRandom") && vg_api_lookup("msvcrt", "wcslen") && vg_api_lookup("msvcrt", "snprintf") && vg_api_lookup("msvcrt", "qsort"), "lookup: advapi32 registry/crypto + msvcrt wide/snprintf/qsort APIs present");
    CHECK(vg_api_lookup("user32", "wsprintfA") && vg_api_lookup("user32", "wsprintfA")->conv == 2, "lookup: wsprintfA registered as cdecl varargs");

    /* ---------- 2. kernel32 ---------- */
    { uint32_t r = 0; uint32_t a[1] = { g_str(g_tmp) }; rc = call("kernel32.dll", "GetFileAttributesA", 1, a, &r); CHECK(rc == 0 && r == 0x80u, "kernel32: GetFileAttributesA temp PE -> FILE_ATTRIBUTE_NORMAL(0x80)"); }
    { uint32_t r = 0; uint32_t a[1] = { g_str("/nonexistent_r11/nope.pe") }; rc = call("kernel32.dll", "GetFileAttributesA", 1, a, &r); uint32_t le = 0; call("kernel32.dll", "GetLastError", 0, NULL, &le); CHECK(rc == 0 && r == 0xFFFFFFFFu && le == 2, "kernel32: GetFileAttributesA missing -> INVALID + last_error=2"); }
    { uint32_t out = wmalloc(&g_env, 36); memset(x86mem_ptr(g_mem, out), 0, 36); uint32_t r = 0; uint32_t a[3] = { g_str(g_tmp), 0, out }; rc = call("kernel32.dll", "GetFileAttributesExA", 3, a, &r);
      uint32_t attr = 0, sz = 0; g_read(out, &attr, 4); g_read(out + 32, &sz, 4);
      CHECK(rc == 0 && r == 1 && attr == 0x80u && sz == sizeof(img), "kernel32: GetFileAttributesExA attr + size 1536"); }
    { uint32_t wp = wansi_to_wide_guest(&g_env, g_tmp); uint32_t r = 0; uint32_t a[1] = { wp }; rc = call("kernel32.dll", "GetFileAttributesW", 1, a, &r); CHECK(rc == 0 && r == 0x80u, "kernel32: GetFileAttributesW wide path -> 0x80"); }
    { uint32_t r = 0; uint32_t a[2] = { g_str("VGEMU_R11"), g_str("hello") }; rc = call("kernel32.dll", "SetEnvironmentVariableA", 2, a, &r);
      uint32_t buf = wmalloc(&g_env, 64); uint32_t a2[3] = { g_str("VGEMU_R11"), buf, 64 }; uint32_t r2 = 0; call("kernel32.dll", "GetEnvironmentVariableA", 3, a2, &r2);
      char got[64]; g_read(buf, got, 6); uint32_t wbuf = wmalloc(&g_env, 64); uint32_t a3[3] = { wansi_to_wide_guest(&g_env, "VGEMU_R11"), wbuf, 64 }; uint32_t r3 = 0; call("kernel32.dll", "GetEnvironmentVariableW", 3, a3, &r3);
      char wgot[16]; uint16_t w[8]; g_read(wbuf, w, 12); for (int i = 0; i < 6; i++) wgot[i] = (char)w[i]; wgot[5] = 0;
      uint32_t ebuf = wmalloc(&g_env, 128); uint32_t a4[3] = { g_str("%VGEMU_R11%/x"), ebuf, 128 }; uint32_t r4 = 0; call("kernel32.dll", "ExpandEnvironmentStringsA", 3, a4, &r4);
      char exp[32]; g_read(ebuf, exp, 9); exp[8] = 0;
      uint32_t pbuf = wmalloc(&g_env, 64); uint32_t a5[3] = { g_str("PATH"), pbuf, 64 }; uint32_t r5 = 0; call("kernel32.dll", "GetEnvironmentVariableA", 3, a5, &r5);
      uint32_t miss = 0; uint32_t a6[3] = { g_str("VGEMU_NO_SUCH_VAR"), pbuf, 64 }; call("kernel32.dll", "GetEnvironmentVariableA", 3, a6, &miss);
      CHECK(r == 1 && r2 == 5 && strcmp(got, "hello") == 0 && r3 == 5 && strcmp(wgot, "hello") == 0 && r4 == 8 && strcmp(exp, "hello/x") == 0 && r5 == 1 && miss == 0, "kernel32: env store roundtrip A/W + ExpandEnvironmentStrings + PATH fallback"); }
    { char cp[520]; tpath(cp, sizeof(cp), "vg_compat_win32_ext_r11_copy.pe"); remove(cp); uint32_t r = 0; uint32_t a[3] = { g_str(g_tmp), g_str(cp), 1 }; rc = call("kernel32.dll", "CopyFileA", 3, a, &r);
      uint32_t attr = 0xFFFFFFFFu; call("kernel32.dll", "GetFileAttributesA", 1, &(uint32_t){ g_str(cp) }, &attr);
      uint32_t rdup = 0; call("kernel32.dll", "CopyFileA", 3, a, &rdup);
      uint32_t wdel = wansi_to_wide_guest(&g_env, cp); uint32_t rd = 0; call("kernel32.dll", "DeleteFileW", 1, &wdel, &rd);
      uint32_t gone = 0; call("kernel32.dll", "GetFileAttributesA", 1, &(uint32_t){ g_str(cp) }, &gone);
      CHECK(rc == 0 && r == 1 && attr == 0x80u && rdup == 0 && rd == 1 && gone == 0xFFFFFFFFu, "kernel32: CopyFileA (fail-if-exists) + DeleteFileW"); }
    { /* directory enumeration: temp dir with our PE + copy */
      char cp[520]; tpath(cp, sizeof(cp), "vg_compat_win32_ext_r11_copy.pe"); uint32_t r = 0; call("kernel32.dll", "CopyFileA", 3, (uint32_t[]){ g_str(g_tmp), g_str(cp), 0 }, &r);
      char pat[600]; snprintf(pat, sizeof(pat), "%s/vg_compat_win32_ext_r11*", tmpdir); uint32_t fd = wmalloc(&g_env, 320); uint32_t a[2] = { g_str(pat), fd }; uint32_t h = 0; call("kernel32.dll", "FindFirstFileA", 2, a, &h);
      char n1[260]; g_read(fd + 44, n1, 260); int c1 = strstr(n1, "vg_compat_win32_ext_r11") != NULL; uint32_t nf = 1; call("kernel32.dll", "FindNextFileA", 2, (uint32_t[]){ h, fd }, &nf);
      char n2[260]; g_read(fd + 44, n2, 260); int c2 = strstr(n2, "vg_compat_win32_ext_r11") != NULL && strcmp(n1, n2) != 0;
      uint32_t more = 1; call("kernel32.dll", "FindNextFileA", 2, (uint32_t[]){ h, fd }, &more);
      uint32_t cl = 0; call("kernel32.dll", "FindClose", 1, &h, &cl);
      DBG("  [find] pat=%s h=%08x n1=%s r=%u nf=%u n2=%s more=%u cl=%u rc=%d\n", pat, h, n1, r, nf, n2, more, cl, rc);
      CHECK(h != 0xFFFFFFFFu && h != 0 && c1 && nf == 1 && c2 && more == 0 && cl == 1, "kernel32: FindFirstFileA/FindNextFileA/FindClose enumerate 2 files then stop");
      uint32_t wfd = wmalloc(&g_env, 592); uint32_t wa[2] = { wansi_to_wide_guest(&g_env, pat), wfd }; uint32_t wh = 0; call("kernel32.dll", "FindFirstFileW", 2, wa, &wh);
      char wn[260]; uint16_t ww[260]; g_read(wfd + 44, ww, 520); for (int i = 0; i < 259 && ww[i]; i++) wn[i] = (char)(ww[i] & 0xff); wn[ww[0] ? 30 : 0] = 0;
      uint32_t wcl = 0; if (wh && wh != 0xFFFFFFFFu) call("kernel32.dll", "FindClose", 1, &wh, &wcl);
      CHECK(wh && wh != 0xFFFFFFFFu && strstr(wn, "vg_compat_win32_ext_r11") != NULL, "kernel32: FindFirstFileW returns wide WIN32_FIND_DATAW name");
      remove(cp);
    }
    { uint32_t r = 0; uint32_t a[8] = { g_str("C:\\"), g_str(""), 0, 0, 0, 0, 0, 0 }; call("gdi32.dll", "GetDeviceCaps", 2, NULL, NULL); (void)a;
      uint32_t vol = wmalloc(&g_env, 32), fs = wmalloc(&g_env, 32);
      uint32_t b[8]; b[0] = g_str("C:\\"); b[1] = vol; b[2] = 16; uint32_t obs = wmalloc(&g_env, 4), obm = wmalloc(&g_env, 4), obf = wmalloc(&g_env, 4); b[3] = obs; b[4] = obm; b[5] = obf; b[6] = fs; b[7] = 16;
      rc = call("kernel32.dll", "GetVolumeInformationA", 8, b, &r); uint32_t ser = 0; g_read(obs, &ser, 4); char fsn[8]; g_read(fs, fsn, 6);
      uint32_t dt = 0; call("kernel32.dll", "GetDriveTypeA", 1, &(uint32_t){ g_str("C:\\") }, &dt);
      uint32_t ld = 0; call("kernel32.dll", "GetLogicalDrives", 0, NULL, &ld);
      CHECK(rc == 0 && r == 1 && ser == 0x1234ABCDu && strcmp(fsn, "FAT32") == 0 && dt == 3 && ld == 4, "kernel32: GetVolumeInformationA(serial/fs) + GetDriveTypeA=3 + GetLogicalDrives=4"); }
    { uint32_t w = 0; uint32_t a[2] = { g_cpu.r[4] /*unused dummy*/, 0 }; (void)a; uint32_t out = wmalloc(&g_env, 4); uint32_t b[2] = { 0, out }; uint32_t r = 0; call("kernel32.dll", "IsWow64Process", 2, b, &r); g_read(out, &w, 4);
      uint32_t si = wmalloc(&g_env, 36); uint32_t r2 = 0; call("kernel32.dll", "GetNativeSystemInfo", 1, &si, &r2); uint32_t page = 0; g_read(si + 4, &page, 4);
      CHECK(r == 1 && w == 0 && r2 == 0 && page == 0x1000u, "kernel32: IsWow64Process=0 + GetNativeSystemInfo page=0x1000"); }
    { /* file pointer / times / mmap over the temp PE */
      uint32_t h = 0; uint32_t a[7] = { g_str(g_tmp), 0x80000000u, 7, 0, 3, 0x80, 0 }; rc = call("kernel32.dll", "CreateFileA", 7, a, &h);
      uint32_t sz = 0; call("kernel32.dll", "GetFileSize", 2, (uint32_t[]){ h, 0 }, &sz);
      uint32_t pos = 0; uint32_t r3 = 0; uint32_t se[5] = { h, 0x3c, 0, pos, 0 }; r3 = 1; uint32_t posOut = wmalloc(&g_env, 8); se[3] = posOut; int rc3 = call("kernel32.dll", "SetFilePointerEx", 5, se, &r3); int64_t p64 = 0; g_read(posOut, &p64, 8);
      uint32_t r4 = 0; uint32_t gt[4] = { h, 0, 0, wmalloc(&g_env, 8) }; call("kernel32.dll", "GetFileTime", 4, gt, &r4); uint64_t ft = 0; g_read(gt[3], &ft, 8);
      uint32_t bi = wmalloc(&g_env, 52); uint32_t r5 = 0; call("kernel32.dll", "GetFileInformationByHandle", 2, (uint32_t[]){ h, bi }, &r5); uint64_t fsz = 0; g_read(bi + 32, &fsz, 8);
      uint32_t hm = 0; uint32_t a6[6] = { h, 0, 2, 0, 0, 0 }; uint32_t rm = 0; call("kernel32.dll", "CreateFileMappingA", 6, a6, &hm);
      uint32_t view = 0; uint32_t am[5] = { hm, 4, 0, 0, 0 }; uint32_t rv = 0; call("kernel32.dll", "MapViewOfFile", 5, am, &rv); view = rv; uint8_t vb[0x40]; memset(vb, 0, sizeof(vb)); g_read(view, vb, 0x40);
      uint32_t ru = 0; call("kernel32.dll", "UnmapViewOfFile", 1, &view, &ru);
      uint32_t cl = 0; call("kernel32.dll", "CloseHandle", 1, &h, &cl);
      int same = memcmp(vb, img, 0x40) == 0;
      DBG("  [file] rc=%d h=%08x sz=%u rc3=%d r3=%u p64=%lld r4=%u ft=%llu r5=%u fsz=%llu hm=%08x rv=%u view=%08x same=%d ru=%u vb0=%02x%02x\n", rc, h, sz, rc3, r3, (long long)p64, r4, (unsigned long long)ft, r5, (unsigned long long)fsz, hm, rv, view, same, ru, vb[0], vb[1]);
      CHECK(rc == 0 && h != 0xFFFFFFFFu && sz == sizeof(img) && rc3 == 0 && r3 == 1 && p64 == 0x3c && r4 == 1 && ft != 0 && r5 == 1 && fsz == sizeof(img) && hm != 0 && view != 0 && same && ru == 1, "kernel32: CreateFileA/GetFileSize/SetFilePointerEx(0x3c)/GetFileTime/GetFileInformationByHandle + CreateFileMappingA/MapViewOfFile bytes match file"); }
    { uint32_t he = 0; uint32_t a[4] = { 0, 1, 0, 0 }; uint32_t r = 0; call("kernel32.dll", "CreateEventA", 4, a, &he);
      uint32_t w = 0; call("kernel32.dll", "WaitForSingleObject", 2, (uint32_t[]){ he, 0 }, &w); uint32_t se = 0; call("kernel32.dll", "SetEvent", 1, &he, &se); uint32_t re = 0; call("kernel32.dll", "ResetEvent", 1, &he, &re);
      uint32_t op = 0; call("kernel32.dll", "OpenProcess", 3, (uint32_t[]){ 0x400, 0, 4 }, &op); uint32_t ec = 0; uint32_t rp = 0; call("kernel32.dll", "GetExitCodeProcess", 2, (uint32_t[]){ op, wmalloc(&g_env, 4) }, &ec);
      uint32_t dh = 0; uint32_t out = wmalloc(&g_env, 4); uint32_t rd = 0; call("kernel32.dll", "DuplicateHandle", 7, (uint32_t[]){ op, op, op, out, 0, 0, 2 }, &rd); g_read(out, &dh, 4);
      CHECK(he != 0 && he != 0xFFFFFFFFu && w == 0 && se == 1 && re == 1 && op != 0 && ec == 1 && rd == 1 && dh == op, "kernel32: CreateEventA/Wait/Set/Reset + OpenProcess/GetExitCodeProcess/DuplicateHandle"); }
    { uint32_t wbuf = wmalloc(&g_env, 128); uint32_t r = 0; call("kernel32.dll", "GetSystemDirectoryW", 2, (uint32_t[]){ wbuf, 64 }, &r); uint16_t w[32]; g_read(wbuf, w, 40); char s[32]; for (int i = 0; i < 19; i++) s[i] = (char)w[i]; s[19] = 0;
      uint32_t cp = 0; call("kernel32.dll", "GetConsoleCP", 0, NULL, &cp);
      CHECK(r == 19 && strcmp(s, "C:\\Windows\\System32") == 0 && cp == 437, "kernel32: GetSystemDirectoryW + GetConsoleCP=437"); }

    /* ---------- 3. gdi32 soft surfaces -> C3 gfx_bridge ---------- */
    uint32_t hdc = 0; call("user32.dll", "GetDC", 1, (uint32_t[]){ 0 }, &hdc);
    { uint32_t hr = 0, vr = 0, bpp = 0; call("gdi32.dll", "GetDeviceCaps", 2, (uint32_t[]){ hdc, 8 }, &hr); call("gdi32.dll", "GetDeviceCaps", 2, (uint32_t[]){ hdc, 10 }, &vr); call("gdi32.dll", "GetDeviceCaps", 2, (uint32_t[]){ hdc, 12 }, &bpp);
      CHECK(hdc == 0x8D000000u && hr == 640 && vr == 480 && bpp == 32, "gdi32: GetDC(NULL) -> screen DC handle, GetDeviceCaps 640x480x32"); }
    uint32_t memdc = 0; call("gdi32.dll", "CreateCompatibleDC", 1, &hdc, &memdc);
    uint32_t bmi = wmalloc(&g_env, 40); { uint8_t b[40]; memset(b, 0, sizeof(b)); w32(b, 0, 40); w32(b, 4, 4); w32(b, 8, (uint32_t)-4); w16(b, 12, 1); w16(b, 14, 32); x86mem_write(g_mem, bmi, b, 40); }
    uint32_t bitsOut = wmalloc(&g_env, 4), hbmp = 0; uint32_t ad[6] = { memdc, bmi, 0, bitsOut, 0, 0 }; uint32_t rb = 0; call("gdi32.dll", "CreateDIBSection", 6, ad, &hbmp); uint32_t bits = 0; g_read(bitsOut, &bits, 4);
    CHECK(memdc == 0x8D000001u && hbmp != 0 && (hbmp & 0xFFFFFF00u) == 0x8B000000u && bits != 0 && x86mem_is_mapped(g_mem, bits, 64), "gdi32: CreateDIBSection 4x4 32bpp -> bitmap handle + guest pixel pointer");
    uint32_t oldsel = 0; call("gdi32.dll", "SelectObject", 2, (uint32_t[]){ memdc, hbmp }, &oldsel);
    for (uint32_t y = 0; y < 4; y++) for (uint32_t x = 0; x < 4; x++) { uint32_t v = ((0x10u + x) << 16) | ((0x20u + y) << 8) | 0x30u; x86mem_write(g_mem, bits + (y * 4 + x) * 4, &v, 4); }
    { uint32_t sp = 0; call("gdi32.dll", "GetPixel", 3, (uint32_t[]){ memdc, 2, 3 }, &sp); uint32_t sp2 = 0; call("gdi32.dll", "SetPixel", 4, (uint32_t[]){ memdc, 0, 0, 0x00456789u }, &sp2); uint32_t sp3 = 0; call("gdi32.dll", "GetPixel", 3, (uint32_t[]){ memdc, 0, 0 }, &sp3); uint32_t oob = 0; call("gdi32.dll", "GetPixel", 3, (uint32_t[]){ memdc, 9, 9 }, &oob);
      CHECK(oldsel != 0 && sp == (((0x10u + 2u) << 16) | ((0x20u + 3u) << 8) | 0x30u) && sp2 == (((0x10u) << 16) | ((0x20u) << 8) | 0x30u) && sp3 == 0x456789u && oob == 0xFFFFFFFFu, "gdi32: SelectObject(DIB) + GetPixel/SetPixel read/write guest DIB pixels, out-of-range CLR_INVALID"); }
    { uint32_t r = 0; call("gdi32.dll", "BitBlt", 9, (uint32_t[]){ hdc, 10, 10, 4, 4, memdc, 0, 0, 0x00CC0020u }, &r);
      uint32_t p1 = 0, p2 = 0, p0 = 0; call("gdi32.dll", "GetPixel", 3, (uint32_t[]){ hdc, 10, 10 }, &p1); call("gdi32.dll", "GetPixel", 3, (uint32_t[]){ hdc, 12, 13 }, &p2); call("gdi32.dll", "GetPixel", 3, (uint32_t[]){ hdc, 9, 10 }, &p0);
      CHECK(r == 1 && p1 == 0x456789u && p2 == (((0x10u + 2u) << 16) | ((0x20u + 3u) << 8) | 0x30u) && p0 == 0, "gdi32: BitBlt SRCCOPY memDC->screen lands pixels via gfx_bridge ROP (10,10)=src(0,0), (12,13)=src(2,3)"); }
    { uint32_t r = 0; call("gdi32.dll", "StretchBlt", 11, (uint32_t[]){ hdc, 30, 10, 8, 8, memdc, 0, 0, 4, 4, 0x00CC0020u }, &r);
      uint32_t a = 0, b = 0; call("gdi32.dll", "GetPixel", 3, (uint32_t[]){ hdc, 30, 10 }, &a); call("gdi32.dll", "GetPixel", 3, (uint32_t[]){ hdc, 37, 17 }, &b);
      CHECK(r == 1 && a == 0x456789u && b == (((0x13u) << 16) | ((0x23u) << 8) | 0x30u), "gdi32: StretchBlt 4x4 -> 8x8 nearest (30,10)=src(0,0)=0x456789 (set via SetPixel), (37,17)=src(3,3)"); }
    { /* StretchDIBits from a 2x2 guest DIB + read back with GetDIBits -> hash equals a C3 gfx_bridge surface hash */
      uint32_t bmi2 = wmalloc(&g_env, 40); { uint8_t b[40]; memset(b, 0, sizeof(b)); w32(b, 0, 40); w32(b, 4, 2); w32(b, 8, (uint32_t)-2); w16(b, 12, 1); w16(b, 14, 32); x86mem_write(g_mem, bmi2, b, 40); }
      uint32_t bits2 = wmalloc(&g_env, 16); uint32_t px2[4] = { 0x00112233u, 0x00445566u, 0x00778899u, 0x00AABBCCu }; x86mem_write(g_mem, bits2, px2, 16);
      uint32_t r = 0; call("gdi32.dll", "StretchDIBits", 13, (uint32_t[]){ hdc, 100, 0, 4, 4, 0, 0, 2, 2, bits2, bmi2, 0, 0x00CC0020u }, &r);
      uint32_t c1 = 0, c2 = 0, c3 = 0, c4 = 0, c5 = 0; call("gdi32.dll", "GetPixel", 3, (uint32_t[]){ hdc, 100, 0 }, &c1); call("gdi32.dll", "GetPixel", 3, (uint32_t[]){ hdc, 101, 0 }, &c2); call("gdi32.dll", "GetPixel", 3, (uint32_t[]){ hdc, 102, 0 }, &c5); call("gdi32.dll", "GetPixel", 3, (uint32_t[]){ hdc, 100, 2 }, &c3); call("gdi32.dll", "GetPixel", 3, (uint32_t[]){ hdc, 103, 3 }, &c4);
      DBG("  [dib] r=%u c1=%06x c2=%06x c5=%06x c3=%06x c4=%06x\n", r, c1, c2, c5, c3, c4);
      CHECK(r == 4 && c1 == 0x112233u && c2 == 0x112233u && c5 == 0x445566u && c3 == 0x778899u && c4 == 0xAABBCCu, "gdi32: StretchDIBits 2x2 DIB -> 4x4 screen nearest (2x2 texels, 4 quadrants)");
      /* dedicated 8x8 DIB DC: StretchDIBits + GetDIBits roundtrip, cross-checked against C3 surface hash */
      uint32_t dc2 = 0; call("gdi32.dll", "CreateCompatibleDC", 1, &hdc, &dc2);
      uint32_t bmi3 = wmalloc(&g_env, 40); { uint8_t b[40]; memset(b, 0, sizeof(b)); w32(b, 0, 40); w32(b, 4, 8); w32(b, 8, (uint32_t)-8); w16(b, 12, 1); w16(b, 14, 32); x86mem_write(g_mem, bmi3, b, 40); }
      uint32_t bo3 = wmalloc(&g_env, 4), hb3 = 0; call("gdi32.dll", "CreateDIBSection", 6, (uint32_t[]){ dc2, bmi3, 0, bo3, 0, 0 }, &hb3); call("gdi32.dll", "SelectObject", 2, (uint32_t[]){ dc2, hb3 }, &oldsel);
      /* target DC (dc2) is 8x8: first fill via BLACKNESS PatBlt, then StretchDIBits the 2x2 into top-left 4x4 */
      uint32_t blk = 0; call("gdi32.dll", "PatBlt", 6, (uint32_t[]){ dc2, 0, 0, 8, 8, 0x00000042u }, &blk);
      uint32_t rs = 0; call("gdi32.dll", "StretchDIBits", 13, (uint32_t[]){ dc2, 0, 0, 4, 4, 0, 0, 2, 2, bits2, bmi2, 0, 0x00CC0020u }, &rs);
      uint32_t out = wmalloc(&g_env, 8 * 8 * 4); memset(x86mem_ptr(g_mem, out), 0xEE, 8 * 8 * 4);
      uint32_t gd = 0; call("gdi32.dll", "GetDIBits", 7, (uint32_t[]){ dc2, hb3, 0, 8, out, bmi3, 0 }, &gd);
      VgGfxSurface gdi_s = { 8, 8, (uint32_t *)x86mem_ptr(g_mem, out) }; uint32_t gdi_hash = vg_gfx_surface_hash(&gdi_s);
      VgGfxSurface ref; vg_gfx_surface_init(&ref, 8, 8); vg_gfx_surface_clear(&ref, 0xFF000000u);
      VgGfxSurface src2 = { 2, 2, px2 }; vg_gfx_surface_blit(&ref, 0, 0, 4, 4, &src2, 0, 0, 2, 2, 0, 0);
      uint32_t ref_hash = vg_gfx_surface_hash(&ref); vg_gfx_surface_free(&ref);
      CHECK(blk == 1 && rs == 4 && gd == 8 && gdi_hash == ref_hash, "gdi32: PatBlt(BLACKNESS)+StretchDIBits+GetDIBits framebuffer hash == C3 vg_gfx_surface_blit reference hash");
      uint32_t del = 0; call("gdi32.dll", "DeleteObject", 1, &hb3, &del); uint32_t ddc = 0; call("gdi32.dll", "DeleteDC", 1, &dc2, &ddc);
      CHECK(del == 1 && ddc == 1, "gdi32: DeleteObject + DeleteDC release soft-surface resources");
    }
    { uint32_t go = wmalloc(&g_env, 24); uint32_t r = 0; call("gdi32.dll", "GetObjectA", 3, (uint32_t[]){ hbmp, 24, go }, &r); uint32_t gw = 0, gh = 0, gb = 0; g_read(go + 4, &gw, 4); g_read(go + 8, &gh, 4); g_read(go + 16, &gb, 4);
      uint32_t r2 = 0; uint32_t pen = 0; call("gdi32.dll", "CreatePen", 3, (uint32_t[]){ 0, 1, 0x00FF0000u }, &pen); uint32_t brush = 0; call("gdi32.dll", "CreateSolidBrush", 1, (uint32_t[]){ 0x0000FF00u }, &brush);
      uint32_t sob = 0; call("gdi32.dll", "SelectObject", 2, (uint32_t[]){ memdc, brush }, &sob);
      DBG("  [gdi] r=%u gw=%u gh=%u gb=%08x pen=%08x brush=%08x sob=%08x\n", r, gw, gh, gb, pen, brush, sob);
      CHECK(r == 24 && gw == 4 && gh == 4 && (gb >> 16) == 32 && pen != 0 && brush != 0 && (sob & 0xFFFFFF00u) == 0x8F000000u, "gdi32: GetObjectA(BITMAP) 4x4x32 + CreatePen/CreateSolidBrush/SelectObject"); }
    { /* R12: TextOutA rasterises real glyphs through the C SoftGlyphRaster onto the C3 soft surface (pixel assertions) */
      uint32_t dc4 = 0; call("gdi32.dll", "CreateCompatibleDC", 1, &hdc, &dc4);
      uint32_t bmi4 = wmalloc(&g_env, 40); { uint8_t b[40]; memset(b, 0, sizeof(b)); w32(b, 0, 40); w32(b, 4, 48); w32(b, 8, (uint32_t)-24); w16(b, 12, 1); w16(b, 14, 32); x86mem_write(g_mem, bmi4, b, 40); }
      uint32_t bo4 = wmalloc(&g_env, 4), hb4 = 0; call("gdi32.dll", "CreateDIBSection", 6, (uint32_t[]){ dc4, bmi4, 0, bo4, 0, 0 }, &hb4); uint32_t osel = 0; call("gdi32.dll", "SelectObject", 2, (uint32_t[]){ dc4, hb4 }, &osel);
      uint32_t blk = 0; call("gdi32.dll", "PatBlt", 6, (uint32_t[]){ dc4, 0, 0, 48, 24, 0x00000042u }, &blk);
      uint32_t lf = wmalloc(&g_env, 64); { uint8_t b[64]; memset(b, 0, sizeof(b)); w32(b, 0, (uint32_t)-16); x86mem_write(g_mem, lf, b, 64); } /* LOGFONT.lfHeight = -16 */
      uint32_t font = 0; call("gdi32.dll", "CreateFontIndirectA", 1, &lf, &font); uint32_t fsel = 0; call("gdi32.dll", "SelectObject", 2, (uint32_t[]){ dc4, font }, &fsel);
      uint32_t oldc = 0, oldb = 0, oldm = 0; call("gdi32.dll", "SetTextColor", 2, (uint32_t[]){ dc4, 0x00FFFFFFu }, &oldc); call("gdi32.dll", "SetBkColor", 2, (uint32_t[]){ dc4, 0 }, &oldb); call("gdi32.dll", "SetBkMode", 2, (uint32_t[]){ dc4, 1 }, &oldm);
      uint32_t to1 = 0; call("gdi32.dll", "TextOutA", 5, (uint32_t[]){ dc4, 2, 2, g_str("A"), 1 }, &to1);
      uint32_t pa = 0, ph = 0, pr = 0; call("gdi32.dll", "GetPixel", 3, (uint32_t[]){ dc4, 4, 2 }, &pa); call("gdi32.dll", "GetPixel", 3, (uint32_t[]){ dc4, 2, 2 }, &ph); call("gdi32.dll", "GetPixel", 3, (uint32_t[]){ dc4, 2, 8 }, &pr);
      DBG("  [text] to=%u pa=%06x ph=%06x pr=%06x font=%08x fsel=%08x\n", to1, pa, ph, pr, font, fsel);
      CHECK(to1 == 1 && font != 0 && fsel == font && pa == 0xFFFFFFu && ph == 0x000000u && pr == 0xFFFFFFu,
            "R12 TextOutA: 'A' size 16 white on black -> covered pixel (4,2)=0xFFFFFF, hole (2,2)=0, full row (2,8)=0xFFFFFF (SoftGlyphRaster -> C3 surface)");
      uint32_t ext = wmalloc(&g_env, 8), ge = 0; call("gdi32.dll", "GetTextExtentPoint32A", 4, (uint32_t[]){ dc4, g_str("AB"), 2, ext }, &ge); int32_t exts[2] = {0,0}; g_read(ext, exts, 8);
      CHECK(ge == 1 && exts[0] == 24 && exts[1] == 16, "R12 TextOutA: GetTextExtentPoint32A(\"AB\") with -16 font -> 24x16 px (5x7 glyph 10x14 + 2 px advance)");
      uint32_t oc2 = 0; call("gdi32.dll", "SetTextColor", 2, (uint32_t[]){ dc4, 0x000000FFu }, &oc2); /* COLORREF BBGGRR = pure red */
      uint32_t to2 = 0; call("gdi32.dll", "TextOutA", 5, (uint32_t[]){ dc4, 20, 2, g_str("."), 1 }, &to2);
      uint32_t pt1 = 0, pt2 = 0, pt3 = 0; call("gdi32.dll", "GetPixel", 3, (uint32_t[]){ dc4, 22, 12 }, &pt1); call("gdi32.dll", "GetPixel", 3, (uint32_t[]){ dc4, 25, 15 }, &pt2); call("gdi32.dll", "GetPixel", 3, (uint32_t[]){ dc4, 26, 15 }, &pt3);
      CHECK(to2 == 1 && pt1 == 0xFF0000u && pt2 == 0xFF0000u && pt3 == 0x000000u,
            "R12 TextOutA: '.' red (COLORREF 0x0000FF -> ARGB 0xFFFF0000) at (20,2) -> dot pixels (22,12),(25,15)=0xFF0000, advance gap (26,15)=0");
      uint32_t t3 = 0; call("gdi32.dll", "TextOutA", 5, (uint32_t[]){ dc4, 40, 2, g_str("B"), 0 }, &t3); /* cbString == 0 -> NUL-terminated */
      uint32_t pb = 0; call("gdi32.dll", "GetPixel", 3, (uint32_t[]){ dc4, 42, 2 }, &pb);
      CHECK(t3 == 1 && pb == 0xFF0000u, "R12 TextOutA: cbString=0 reads NUL-terminated string; 'B' drawn red at (40,2) -> (42,2)=0xFF0000");
      call("gdi32.dll", "SelectObject", 2, (uint32_t[]){ dc4, osel }, &osel); call("gdi32.dll", "DeleteObject", 1, &hb4, &blk); call("gdi32.dll", "DeleteDC", 1, &dc4, &blk);
    }

    /* ---------- 4. user32 + C4 DirectInput ---------- */
    { VgDiState *di = vg_di_shared(); vg_di_init(di);
      vg_di_set_vk(di, 0x0D, 1); uint32_t s1 = 0, s2 = 0, s3 = 0; call("user32.dll", "GetAsyncKeyState", 1, (uint32_t[]){ 0x0D }, &s1); call("user32.dll", "GetAsyncKeyState", 1, (uint32_t[]){ 0x0D }, &s2); call("user32.dll", "GetKeyState", 1, (uint32_t[]){ 0x0D }, &s3);
      vg_di_set_vk(di, 0x0D, 0); uint32_t s4 = 0; call("user32.dll", "GetAsyncKeyState", 1, (uint32_t[]){ 0x0D }, &s4);
      CHECK(s1 == 0x8001u && s2 == 0x8000u && s3 == 0x8000u && s4 == 0, "user32: GetAsyncKeyState = down 0x8000 | pressed-once 0x0001 from shared VgDiState; GetKeyState");

      uint32_t cr = 0; call("user32.dll", "SetCursorPos", 2, (uint32_t[]){ 100, 200 }, &cr); uint32_t pt = wmalloc(&g_env, 8); uint32_t gp = 0; call("user32.dll", "GetCursorPos", 1, &pt, &gp); int32_t xy[2] = {0,0}; g_read(pt, xy, 8);
      CHECK(cr == 1 && gp == 1 && xy[0] == 100 && xy[1] == 200, "user32: SetCursorPos/GetCursorPos roundtrip via VgDiState axes");

      uint32_t rc1 = wmalloc(&g_env, 16); uint32_t gr = 0; call("user32.dll", "GetClientRect", 2, (uint32_t[]){ 0x00010001u, rc1 }, &gr); int32_t rct[4] = {0,0,0,0}; g_read(rc1, rct, 16);
      uint32_t hw = 0; call("user32.dll", "CreateWindowExA", 12, (uint32_t[]){ 0, g_str("cls"), g_str("t"), 0, 0, 0, 640, 480, 0, 0, 0, 0 }, &hw);
      uint32_t iw = 0; call("user32.dll", "IsWindow", 1, &hw, &iw);
      CHECK(gr == 1 && rct[2] == 640 && rct[3] == 480 && hw == 0x00010001u && iw == 1, "user32: CreateWindowExA/IsWindow fake HWND + GetClientRect 640x480");

      uint32_t msg = wmalloc(&g_env, 24); uint32_t gm = 1; call("user32.dll", "GetMessageA", 4, (uint32_t[]){ msg, 0, 0, 0 }, &gm); uint32_t mm = 0; g_read(msg + 4, &mm, 4);
      uint32_t pm = 0; call("user32.dll", "PeekMessageA", 5, (uint32_t[]){ msg, 0, 0, 0, 0 }, &pm); uint32_t mm2 = 0; g_read(msg + 4, &mm2, 4); uint32_t pm2 = 1; call("user32.dll", "PeekMessageA", 5, (uint32_t[]){ msg, 0, 0, 0, 0 }, &pm2);
      CHECK(gm == 0 && mm == 0x12u && pm == 1 && mm2 == 0x12u && pm2 == 1, "user32: GetMessageA returns 0 with WM_QUIT(0x12); PeekMessageA fills WM_QUIT");

      uint32_t dst = wmalloc(&g_env, 128); uint32_t wr = 0; call("user32.dll", "wsprintfA", 6, (uint32_t[]){ dst, g_str("%s %d %04X %c"), g_str("abc"), (uint32_t)-7, 0x1Fu, 'Z' }, &wr); char ws[64]; g_read(dst, ws, 32); ws[31] = 0;
      CHECK(wr == 13 && strcmp(ws, "abc -7 001F Z") == 0, "user32: wsprintfA(\"%s %d %04X %c\") -> \"abc -7 001F Z\"");
      uint32_t up = g_str("abc"); uint32_t ur = 0; call("user32.dll", "CharUpperA", 1, &up, &ur); char ub[8]; g_read(up, ub, 4); ub[3] = 0;
      CHECK(ur == up && strcmp(ub, "ABC") == 0, "user32: CharUpperA in-place string uppercase");
    }

    /* ---------- 5. advapi32 registry + crypto ---------- */
    { uint32_t hk = 0, disp = 0, hk2 = 0;
      uint32_t outk = wmalloc(&g_env, 4), outd = wmalloc(&g_env, 4);
      uint32_t a[9] = { 0x80000001u, g_str("Software\\VGEmuR11"), 0, 0, 0, 0, 0, outk, outd }; uint32_t rcc = 1; call("advapi32.dll", "RegCreateKeyExA", 9, a, &rcc); g_read(outk, &hk, 4); g_read(outd, &disp, 4);
      char vdata[8] = "data\\x"; uint32_t setv = 1; call("advapi32.dll", "RegSetValueExA", 6, (uint32_t[]){ hk, g_str("path"), 0, 1, g_g_mem(vdata, 7), 7 }, &setv);
      uint32_t typep = wmalloc(&g_env, 4), cbp = wmalloc(&g_env, 4), buf = wmalloc(&g_env, 16); uint32_t cb = 16; x86mem_write(g_mem, cbp, &cb, 4);
      uint32_t qv = 1; call("advapi32.dll", "RegQueryValueExA", 6, (uint32_t[]){ hk, g_str("path"), 0, typep, buf, cbp }, &qv);
      uint32_t type = 0, cbo = 0; g_read(typep, &type, 4); g_read(cbp, &cbo, 4); char got[16]; g_read(buf, got, 7); got[6] = 0;
      uint32_t qsmall = 1; uint32_t small = wmalloc(&g_env, 4); uint32_t cb2 = 4; x86mem_write(g_mem, cbp, &cb2, 4); call("advapi32.dll", "RegQueryValueExA", 6, (uint32_t[]){ hk, g_str("path"), 0, 0, small, cbp }, &qsmall); uint32_t cbo2 = 0; g_read(cbp, &cbo2, 4);
      uint32_t open_out = wmalloc(&g_env, 4); uint32_t op = 1; call("advapi32.dll", "RegOpenKeyExA", 5, (uint32_t[]){ 0x80000001u, g_str("Software\\VGEmuR11"), 0, 0, open_out }, &op); g_read(open_out, &hk2, 4);
      uint32_t miss_out = wmalloc(&g_env, 4); uint32_t ms = 0; call("advapi32.dll", "RegOpenKeyExA", 5, (uint32_t[]){ 0x80000001u, g_str("Software\\NoSuchKeyR11"), 0, 0, miss_out }, &ms);
      DBG("  [reg] rcc=%u hk=%08x disp=%u setv=%u qv=%u type=%u cbo=%u got=%s qsmall=%u cbo2=%u op=%u hk2=%08x ms=%u\n", rcc, hk, disp, setv, qv, type, cbo, got, qsmall, cbo2, op, hk2, ms);
      CHECK(rcc == 0 && hk != 0 && disp == 1 && setv == 0 && qv == 0 && type == 1 && cbo == 7 && strcmp(got, "data\\x") == 0 && qsmall == 234 && cbo2 == 7 && op == 0 && hk2 == hk && ms == 2, "advapi32: RegCreateKeyExA/RegSetValueExA/RegQueryValueExA roundtrip + ERROR_MORE_DATA(234) + RegOpenKeyExA hit/miss"); }
    { uint32_t outk = wmalloc(&g_env, 4), outd = wmalloc(&g_env, 4); uint32_t r = 1; call("advapi32.dll", "RegCreateKeyExW", 9, (uint32_t[]){ 0x80000001u, wansi_to_wide_guest(&g_env, "Software\\VGEmuR11\\W"), 0, 0, 0, 0, 0, outk, outd }, &r);
      uint32_t hk = 0; g_read(outk, &hk, 4); uint16_t wv[8] = { 'w','i','d','e','v','a','l',0 }; uint32_t wvbuf = wmalloc(&g_env, 16); x86mem_write(g_mem, wvbuf, wv, 16);
      uint32_t sv = 1; call("advapi32.dll", "RegSetValueExW", 6, (uint32_t[]){ hk, wansi_to_wide_guest(&g_env, "name"), 0, 1, wvbuf, 16 }, &sv);
      uint32_t typep = wmalloc(&g_env, 4), cbp = wmalloc(&g_env, 4), buf = wmalloc(&g_env, 32); uint32_t cb = 32; x86mem_write(g_mem, cbp, &cb, 4);
      uint32_t qw = 1; call("advapi32.dll", "RegQueryValueExW", 6, (uint32_t[]){ hk, wansi_to_wide_guest(&g_env, "name"), 0, typep, buf, cbp }, &qw);
      uint32_t cbo = 0; g_read(cbp, &cbo, 4); uint16_t back[8]; g_read(buf, back, 16);
      uint32_t qik = 1; call("advapi32.dll", "RegQueryInfoKeyA", 12, (uint32_t[]){ hk, 0, 0, 0, 0, 0, wmalloc(&g_env, 4), 0, 0, 0, 0, 0 }, &qik);
      uint32_t del = 1; call("advapi32.dll", "RegDeleteValueA", 2, (uint32_t[]){ hk, g_str("name") }, &del);
      CHECK(r == 0 && hk != 0 && sv == 0 && qw == 0 && cbo == 16 && memcmp(back, wv, 16) == 0 && qik == 0 && del == 0, "advapi32: wide registry RegCreateKeyExW/RegSetValueExW/RegQueryValueExW roundtrip + RegQueryInfoKeyA + RegDeleteValueA"); }
    { uint32_t wbuf = wmalloc(&g_env, 32), szp = wmalloc(&g_env, 4), sz = 16; x86mem_write(g_mem, szp, &sz, 4); uint32_t r = 0; call("advapi32.dll", "GetUserNameW", 2, (uint32_t[]){ wbuf, szp }, &r); uint16_t w[8]; g_read(wbuf, w, 10); char nm[8]; for (int i = 0; i < 4; i++) nm[i] = (char)w[i]; nm[4] = 0; uint32_t szo = 0; g_read(szp, &szo, 4);
      CHECK(r == 1 && strcmp(nm, "user") == 0 && szo == 5, "advapi32: GetUserNameW -> \"user\" (5 incl NUL)"); }
    { uint32_t prov = wmalloc(&g_env, 4), ac = 0; call("advapi32.dll", "CryptAcquireContextA", 5, (uint32_t[]){ prov, 0, 0, 1, 0xF0000000u }, &ac);
      uint32_t b1 = wmalloc(&g_env, 16), b2 = wmalloc(&g_env, 16); uint32_t g1 = 0, g2 = 0; call("advapi32.dll", "CryptGenRandom", 3, (uint32_t[]){ prov, 16, b1 }, &g1); call("advapi32.dll", "CryptGenRandom", 3, (uint32_t[]){ prov, 16, b2 }, &g2);
      uint8_t x1[16], x2[16]; g_read(b1, x1, 16); g_read(b2, x2, 16); int nz = 0; for (int i = 0; i < 16; i++) if (x1[i]) nz = 1;
      uint32_t b3 = wmalloc(&g_env, 16), g3 = 0; call("advapi32.dll", "SystemFunction036", 2, (uint32_t[]){ b3, 16 }, &g3);
      uint32_t rel = 0; call("advapi32.dll", "CryptReleaseContext", 2, (uint32_t[]){ 0, 0 }, &rel);
      CHECK(ac == 1 && g1 == 1 && g2 == 1 && nz && memcmp(x1, x2, 16) != 0 && g3 == 1 && rel == 1, "advapi32: CryptAcquireContextA/CryptGenRandom (16 random bytes, two calls differ) + SystemFunction036"); }

    /* ---------- 6. msvcrt ---------- */
    { uint32_t s = wansi_to_wide_guest(&g_env, "moonreel"), r = 0; call("msvcrt.dll", "wcslen", 1, &s, &r);
      uint32_t dst = wmalloc(&g_env, 64), r2 = 0; call("msvcrt.dll", "wcscpy", 2, (uint32_t[]){ dst, s }, &r2);
      uint32_t t = wansi_to_wide_guest(&g_env, "-r11"); uint32_t r3 = 0; call("msvcrt.dll", "wcscat", 2, (uint32_t[]){ dst, t }, &r3);
      uint32_t l2 = 0; call("msvcrt.dll", "wcslen", 1, &dst, &l2);
      uint32_t srcwith = wansi_to_wide_guest(&g_env, "xx-r11yy"); uint32_t findret = 0; call("msvcrt.dll", "wcsstr", 2, (uint32_t[]){ srcwith, t }, &findret);
      uint32_t cmp = 0; call("msvcrt.dll", "wcscmp", 2, (uint32_t[]){ s, s }, &cmp);
      CHECK(r == 8 && r2 == dst && r3 == dst && l2 == 12 && findret == srcwith + 4 && cmp == 0, "msvcrt: wcslen/wcscpy/wcscat (\"moonreel\"+\"-r11\"=12)/wcsstr/wcscmp"); }
    { uint32_t buf = wmalloc(&g_env, 64); uint32_t r = 0; call("msvcrt.dll", "snprintf", 5, (uint32_t[]){ buf, 64, g_str("%d-%s"), 42, g_str("ok") }, &r); char got[32]; g_read(buf, got, 8); got[7] = 0;
      uint32_t buf2 = wmalloc(&g_env, 8); uint32_t r2 = 0; call("msvcrt.dll", "snprintf", 5, (uint32_t[]){ buf2, 4, g_str("%d-%s"), 42, g_str("ok") }, &r2); char got2[8]; g_read(buf2, got2, 5);
      CHECK(r == 5 && strcmp(got, "42-ok") == 0 && r2 == 5 && memcmp(got2, "42-", 4) == 0, "msvcrt: snprintf varargs \"%d-%s\" -> \"42-ok\"; size 4 -> \"42-\" but returns 5 (would-be length)"); }
    { uint32_t di = wmalloc(&g_env, 4), si = wmalloc(&g_env, 4), ss = wmalloc(&g_env, 16); uint32_t r = 0;
      uint32_t a[6] = { g_str("123 0x1F hello"), g_str("%d %x %s"), di, si, ss, 0 }; call("msvcrt.dll", "sscanf", 5, a, &r);
      int32_t dv = 0; uint32_t xv = 0; char sv[16]; g_read(di, &dv, 4); g_read(si, &xv, 4); g_read(ss, sv, 6); sv[5] = 0;
      CHECK(r == 3 && dv == 123 && xv == 0x1F && strcmp(sv, "hello") == 0, "msvcrt: sscanf(\"123 0x1F hello\", \"%d %x %s\") -> 3 fields (123, 31, hello)"); }
    { uint32_t arr = wmalloc(&g_env, 20); int32_t v[5] = { 5, 3, 1, 4, 2 }; x86mem_write(g_mem, arr, v, 20);
      uint32_t r = 1; call("msvcrt.dll", "qsort", 4, (uint32_t[]){ arr, 5, 4, 0x402000u }, &r); int32_t sv[5]; g_read(arr, sv, 20);
      uint32_t key = g_g_mem(&sv[3], 4); uint32_t found = 0; call("msvcrt.dll", "bsearch", 5, (uint32_t[]){ key, arr, 5, 4, 0x402000u }, &found);
      uint32_t missingk = g_g_mem(&(int32_t){ 9 }, 4); uint32_t notfound = 1; call("msvcrt.dll", "bsearch", 5, (uint32_t[]){ missingk, arr, 5, 4, 0x402000u }, &notfound);
      DBG("  [sort] r=%u sv=%d,%d,%d,%d,%d found=%08x arr=%08x notfound=%u\n", r, sv[0], sv[1], sv[2], sv[3], sv[4], found, arr, notfound);
      CHECK(r == 0 && sv[0] == 1 && sv[1] == 2 && sv[2] == 3 && sv[3] == 4 && sv[4] == 5 && found == arr + 12 && notfound == 0, "msvcrt: qsort guest comparator sorts {5,3,1,4,2}->{1..5}; bsearch key=4 -> &arr[3], missing -> NULL"); }
    { uint32_t r1 = 0, r2 = 0, r3 = 0; call("msvcrt.dll", "srand", 1, (uint32_t[]){ 1 }, &r1); call("msvcrt.dll", "rand", 0, NULL, &r2); call("msvcrt.dll", "srand", 1, (uint32_t[]){ 1 }, &r1); call("msvcrt.dll", "rand", 0, NULL, &r3);
      uint32_t r4 = 0; call("msvcrt.dll", "rand", 0, NULL, &r4); uint32_t tm = 0; call("msvcrt.dll", "time", 1, (uint32_t[]){ 0 }, &tm);
      CHECK(r2 == r3 && r2 != r4 && r2 <= 0x7FFF && tm > 1500000000u, "msvcrt: srand(1) reseeds rand deterministically; time() nonzero"); }
    { uint32_t buf = wmalloc(&g_env, 64); uint32_t r = 0; call("msvcrt.dll", "_itoa", 3, (uint32_t[]){ (uint32_t)-1234, buf, 10 }, &r); char a[16]; g_read(buf, a, 6); a[5] = 0;
      uint32_t rb = 0; call("msvcrt.dll", "_ultoa", 3, (uint32_t[]){ 0xFFFFFFFFu, buf, 10 }, &rb); char b[16]; g_read(buf, b, 11); b[10] = 0;
      uint32_t lo = 0, hi = 1; call("msvcrt.dll", "_i64toa", 4, (uint32_t[]){ lo, hi, buf, 10 }, &r);
      CHECK(r == buf && strcmp(a, "-1234") == 0 && rb == buf && strcmp(b, "4294967295") == 0 && strcmp((char *)x86mem_ptr(g_mem, buf), "4294967296") == 0, "msvcrt: _itoa(-1234)=\"-1234\", _ultoa(0xFFFFFFFF)=\"4294967295\", _i64toa(1<<32)=\"4294967296\""); }
    { uint32_t dst = wmalloc(&g_env, 16); uint32_t r = 0; call("msvcrt.dll", "strcpy_s", 3, (uint32_t[]){ dst, 16, g_str("hello") }, &r);
      uint32_t r2 = 0; uint32_t dst2 = wmalloc(&g_env, 8); call("msvcrt.dll", "strcpy_s", 3, (uint32_t[]){ dst2, 3, g_str("hello") }, &r2);
      uint32_t r3 = 0; call("msvcrt.dll", "strcat_s", 3, (uint32_t[]){ dst, 16, g_str("!") }, &r3);
      char a[16]; g_read(dst, a, 8); a[6] = 0; char b2[8]; g_read(dst2, b2, 2);
      CHECK(r == 0 && strcmp(a, "hello!") == 0 && r2 == 34 && b2[0] == 0 && r3 == 0, "msvcrt: strcpy_s ok / ERANGE(34) on small buffer + strcat_s appends"); }
    { uint32_t ppf = wmalloc(&g_env, 4); uint32_t r = 0; call("msvcrt.dll", "fopen_s", 3, (uint32_t[]){ ppf, g_str(g_tmp), g_str("rb") }, &r); uint32_t gf = 0; g_read(ppf, &gf, 4);
      uint32_t h = 0; call("msvcrt.dll", "_get_osfhandle", 1, (uint32_t[]){ 3 }, &h);
      uint32_t miss = 0; uint32_t perm = wmalloc(&g_env, 4); call("msvcrt.dll", "fopen_s", 3, (uint32_t[]){ perm, g_str("/no/such/file_r11"), g_str("rb") }, &miss);
      uint32_t lowp = g_str("HeLLo!"); uint32_t r3 = 0; call("msvcrt.dll", "_strlwr", 1, &lowp, &r3); char low[8]; g_read(lowp, low, 7); low[6] = 0;
      uint32_t r4 = 0; call("msvcrt.dll", "strspn", 2, (uint32_t[]){ g_str("aabbcc"), g_str("ab") }, &r4); uint32_t r5 = 0; call("msvcrt.dll", "strcspn", 2, (uint32_t[]){ g_str("aabbcc"), g_str("c") }, &r5);
      CHECK(r == 0 && gf != 0 && miss != 0 && strcmp(low, "hello!") == 0 && r4 == 4 && r5 == 4, "msvcrt: fopen_s (ok + missing -> errno_t) + _strlwr + strspn/strcspn");
      if (gf) { uint32_t cl = 0; call("msvcrt.dll", "fclose", 1, &gf, &cl); } }
    { uint32_t r = 0; call("msvcrt.dll", "isprint", 1, (uint32_t[]){ 'A' }, &r); uint32_t r2 = 0; call("msvcrt.dll", "ispunct", 1, (uint32_t[]){ '!' }, &r2); uint32_t r3 = 0; call("msvcrt.dll", "strnlen", 2, (uint32_t[]){ g_str("abcdef"), 3 }, &r3);
      uint32_t r4 = 0; call("msvcrt.dll", "_strtoi64", 3, (uint32_t[]){ g_str("123456789012"), 0, 10 }, &r4); uint32_t hi = g_cpu.r[2]; uint64_t v64 = ((uint64_t)hi << 32) | r4;
      CHECK(r == 1 && r2 == 1 && r3 == 3 && v64 == 123456789012ull, "msvcrt: isprint/ispunct/strnlen(3) + _strtoi64(\"123456789012\") -> edx:eax = 123456789012"); }

    /* ---------- cleanup ---------- */
    { uint32_t dp = 0; call("gdi32.dll", "DeleteObject", 1, &hbmp, &dp); uint32_t dc = 0; call("gdi32.dll", "DeleteDC", 1, &memdc, &dc); }
    winenv_shutdown(&g_env); x86_destroy(&g_cpu); x86mem_destroy(g_mem); remove(g_tmp);
    printf("SUMMARY harness_compat_win32_ext PASS=%d FAIL=%d\n", pass, fail);
    return fail ? 1 : 0;
}
