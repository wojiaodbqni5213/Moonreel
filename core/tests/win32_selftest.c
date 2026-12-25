/* win32_selftest.c — R10-01 self-test for the PE32 loader + Win32 environment + msvcrt/kernel32 shims (22 checks).
 * Builds a minimal synthetic PE32 image (no binary assets in the repo), loads it at its preferred base,
 * binds imports through winenv_resolve, and calls real guest code / Win32 shims through x86_call_guest.
 * C99. Original project test code (compat-runtime-dev, R10). */
#include "vgemu/compat/x86_32.h"
#include "vgemu/compat/pe32.h"
#include "vgemu/compat/win32_env.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int pass, fail;
#define CHECK(cond, name) do { if (cond) { pass++; printf("PASS %s\n", name); } else { fail++; printf("FAIL %s (line %d)\n", name, __LINE__); } } while (0)

static void w16(uint8_t *p, uint32_t o, uint16_t v) { memcpy(p + o, &v, 2); }
static void w32(uint8_t *p, uint32_t o, uint32_t v) { memcpy(p + o, &v, 4); }

/* minimal PE32 x86 EXE: 1 section .text @ RVA 0x1000, raw @ 0x400, entry 0x1000: mov eax,0x12345678; ret */
static void build_pe(uint8_t *img, size_t n) {
    memset(img, 0, n);
    img[0] = 'M'; img[1] = 'Z'; w32(img, 0x3c, 0x80);
    memcpy(img + 0x80, "PE\0\0", 4);
    uint32_t cf = 0x84;
    w16(img, cf + 0, 0x014c);      /* machine i386 */
    w16(img, cf + 2, 1);           /* 1 section */
    w32(img, cf + 4, 0x60000000u);
    w16(img, cf + 16, 0xE0);       /* size of optional header */
    w16(img, cf + 18, 0x0102);     /* EXECUTABLE_IMAGE | 32BIT_MACHINE */
    uint32_t opt = cf + 20;
    w16(img, opt + 0, 0x10b);      /* PE32 */
    img[opt + 2] = 7; img[opt + 3] = 0;
    w32(img, opt + 4, 0x200);      /* size of code */
    w32(img, opt + 16, 0x1000);    /* entry point RVA */
    w32(img, opt + 20, 0x1000);    /* base of code */
    w32(img, opt + 24, 0x2000);    /* base of data */
    w32(img, opt + 28, 0x400000);  /* image base */
    w32(img, opt + 32, 0x1000);    /* section alignment */
    w32(img, opt + 36, 0x200);     /* file alignment */
    w32(img, opt + 56, 0x2000);    /* size of image */
    w32(img, opt + 60, 0x200);     /* size of headers */
    w16(img, opt + 68, 3);         /* console subsystem */
    w32(img, opt + 92, 16);        /* number of data directories */
    uint32_t sh = opt + 0xE0;
    memcpy(img + sh, ".text", 6);
    w32(img, sh + 8, 0x1000);      /* virtual size */
    w32(img, sh + 12, 0x1000);     /* virtual address */
    w32(img, sh + 16, 0x200);      /* size of raw data */
    w32(img, sh + 20, 0x400);      /* pointer to raw data */
    w32(img, sh + 36, 0x60000020); /* code | execute | read */
    /* entry code at raw 0x400 == RVA 0x1000: B8 78 56 34 12 C3 */
    static const uint8_t code[] = { 0xB8, 0x78, 0x56, 0x34, 0x12, 0xC3 };
    memcpy(img + 0x400, code, sizeof(code));
}

int main(void) {
    char path[600];
    const char *tmp = getenv("TEMP"); if (!tmp || !tmp[0]) tmp = getenv("TMPDIR"); if (!tmp || !tmp[0]) tmp = ".";
    snprintf(path, sizeof(path), "%s/vg_compat_win32_selftest_%s.pe", tmp, "r10");
    uint8_t img[0x600]; build_pe(img, sizeof(img));
    FILE *f = fopen(path, "wb"); if (!f) { printf("cannot write temp PE %s\n", path); return 2; }
    fwrite(img, 1, sizeof(img), f); fclose(f);

    Pe32Info info; char err[256] = {0};
    int rc = pe32_parse_file(path, &info, err, sizeof(err));
    CHECK(rc == 0, "pe32_parse_file: synthetic PE32 parsed");
    CHECK(info.machine == 0x14c && info.bits == 32 && !info.is_pe32plus && !info.is_dll && strstr(pe32_arch_name(&info), "x86") != NULL, "PE header: machine=0x14c PE32 32-bit EXE (arch name x86)");
    CHECK(info.entry_rva == 0x1000 && info.image_base == 0x400000 && info.size_of_image == 0x2000 && info.nsections == 1 && strcmp(info.sec[0].name, ".text") == 0, "PE header: entry/base/image size/.text section");
    CHECK(!info.is_protected && info.import_dll_count == 0 && info.import_func_count == 0 && !info.has_reloc, "PE classify: plain unprotected image, no imports/reloc");
    { Pe32Info cp = info; memcpy(cp.sec[0].name, ".adata", 7); int pr = pe32_classify_protection(&cp); CHECK(pr == 1 && strstr(cp.packer, "adata") != NULL, "pe32_classify_protection: .adata section flagged protected (Enigma marker)"); }

    X86Mem *mem = x86mem_create();
    X86Cpu cpu; x86_init(&cpu, mem);
    uint32_t base = 0;
    rc = pe32_load(path, mem, &info, &base, err, sizeof(err));
    CHECK(rc == 0 && base == 0x400000, "pe32_load: mapped at preferred base 0x400000");
    { uint8_t b[6] = {0}; int ok = x86mem_read(mem, 0x401000, b, 6) == 0 && b[0] == 0xB8 && b[5] == 0xC3; CHECK(ok, "pe32_load: raw section bytes present at base+RVA"); }
    CHECK(x86_rd32(&cpu, 0x401000 + 0x200 + 0x0) == 0 && x86mem_is_mapped(mem, 0x401000 + 0x1000 - 4, 4), "pe32_load: virtual tail mapped and zero-filled (BSS)");
    x86mem_map(mem, 0x20000000u, 0x00100000u, X86_PROT_RW); cpu.r[4] = 0x200FF000u; cpu.r[5] = cpu.r[4]; /* stack for the first guest call */
    uint32_t eax = 0;
    rc = x86_call_guest(&cpu, 0x401000, 0, NULL, &eax);
    CHECK(rc == 0 && eax == 0x12345678u, "x86_call_guest: entry leaf function returns 0x12345678");

    WinEnv env; char *gargv[2] = { path, NULL };
    rc = winenv_init(&env, &cpu, mem, &info, base, 1, gargv);
    cpu.user = &env;
    CHECK(rc == 0 && env.teb == 0x7FFDE000u && cpu.seg_fs == env.teb && x86_rd32(&cpu, env.teb + 0x18) == env.teb, "winenv_init: TEB/FS base + TEB.Self pointer");
    { uint32_t p0 = x86_rd32(&cpu, env.argv_arr); char s[600] = {0}; x86_rd_cstr(&cpu, p0, s, sizeof(s)); CHECK(env.argc == 1 && strcmp(s, path) == 0 && x86_rd32(&cpu, env.peb + 8) == 0x400000u, "winenv_init: argv[0] + PEB.ImageBaseAddress"); }
    { uint32_t p = wmalloc(&env, 64); x86_wr32(&cpu, p, 0xdeadbeefu); uint32_t p2 = wrealloc(&env, p, 128); CHECK(p != 0 && p2 != 0 && x86_rd32(&cpu, p2) == 0xdeadbeefu, "wmalloc/wrealloc: guest heap keeps 0xdeadbeef across growth"); }
    { uint32_t s = wmalloc_str(&env, "hello"); char b[16] = {0}; x86_rd_cstr(&cpu, s, b, sizeof(b)); CHECK(strcmp(b, "hello") == 0, "wmalloc_str: string roundtrip in guest memory"); }

    uint32_t a = 0, sz = 0;
    rc = winenv_resolve(&env, "kernel32.dll", "GetVersion", 0, &a, &sz);
    int thunk_ok = rc == 0 && a >= 0x70000000u && sz == 0;
    CHECK(thunk_ok, "winenv_resolve: kernel32!GetVersion bound to synthetic thunk");
    { uint32_t au = 0; int rcu = winenv_resolve(&env, "kernel32.dll", "NoSuchApiFoo", 0, &au, &sz); CHECK(rcu == 1 && au >= 0x70000000u, "winenv_resolve: unknown API -> unresolved stub thunk (rc=1)"); }
    { uint32_t eax2 = 0; int r2 = x86_call_guest(&cpu, a, 0, NULL, &eax2); CHECK(r2 == 0 && eax2 == 0x1DB10106u, "shim: kernel32!GetVersion via guest call -> 0x1DB10106 (Win7 SP1)"); }
    uint32_t strlen_addr = 0;
    rc = winenv_resolve(&env, "msvcrt.dll", "strlen", 0, &strlen_addr, &sz);
    { uint32_t s = wmalloc_str(&env, "hello"); uint32_t args[1] = { s }; uint32_t r = 0; int r2 = x86_call_guest(&cpu, strlen_addr, 1, args, &r); CHECK(rc == 0 && r2 == 0 && r == 5, "shim: msvcrt!strlen(\"hello\") via guest call = 5"); }
    uint32_t atoi_addr = 0;
    rc = winenv_resolve(&env, "msvcrt.dll", "atoi", 0, &atoi_addr, &sz);
    { uint32_t s = wmalloc_str(&env, "-12345"); uint32_t args[1] = { s }; uint32_t r = 0; int r2 = x86_call_guest(&cpu, atoi_addr, 1, args, &r); CHECK(rc == 0 && r2 == 0 && (int32_t)r == -12345, "shim: msvcrt!atoi(\"-12345\") via guest call = -12345"); }
    uint32_t strcmp_addr = 0;
    rc = winenv_resolve(&env, "msvcrt.dll", "strcmp", 0, &strcmp_addr, &sz);
    { uint32_t s1 = wmalloc_str(&env, "abc"), s2 = wmalloc_str(&env, "abd"); uint32_t args[2] = { s1, s2 }; uint32_t r = 0; int r2 = x86_call_guest(&cpu, strcmp_addr, 2, args, &r); CHECK(rc == 0 && r2 == 0 && (int32_t)r < 0, "shim: msvcrt!strcmp(\"abc\",\"abd\") < 0 (cdecl args)"); }
    uint32_t tick_addr = 0;
    rc = winenv_resolve(&env, "kernel32.dll", "GetTickCount", 0, &tick_addr, &sz);
    { uint32_t r = 0; int r2 = x86_call_guest(&cpu, tick_addr, 0, NULL, &r); CHECK(rc == 0 && r2 == 0 && r == (uint32_t)(cpu.insns / 1000u), "shim: kernel32!GetTickCount = insns/1000 (stdcall, 0 args)"); }
    { uint32_t r = 0; (void)x86_call_guest(&cpu, a, 0, NULL, &r); } /* repeated call on existing thunk stays valid; thunk table size checked below */
    { Pe32Stats st; rc = pe32_resolve_imports(&info, mem, base, winenv_resolve, &env, &st, err, sizeof(err)); CHECK(rc == 0 && st.import_total == 0 && st.import_dlls == 0 && cpu.thunk_count >= 5, "pe32_resolve_imports: no import dir -> no-op stats zero (thunk table holds resolved APIs)"); }
    { Pe32Info dummy; char e2[64]; int rbad = pe32_parse_file("/nonexistent/vg_compat_no_such.pe", &dummy, e2, sizeof(e2)); CHECK(rbad == -1 && strstr(e2, "open") != NULL, "pe32_parse_file: missing file -> -1 with error text (no crash)"); }
    winenv_shutdown(&env); x86_destroy(&cpu); x86mem_destroy(mem);
    remove(path);
    printf("SUMMARY win32_selftest PASS=%d FAIL=%d\n", pass, fail);
    return fail ? 1 : 0;
}
