/* x86_selftest.c — self-tests for the IA-32 interpreter prototype (integer/flags/mem/string/x87/SSE/TEB/SEH/thunks). C99. */
#include "vgemu/compat/x86_32.h"
#include "vgemu/compat/compat_runtime.h"
#include "vgemu/compat/a64_jit.h"
#include "vgemu/compat/a64_emit.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static int g_pass, g_fail;
#define CHECK(cond, name) do { if (cond) { g_pass++; printf("PASS %s\n", name); } else { g_fail++; printf("FAIL %s (line %d)\n", name, __LINE__); } } while (0)
#define CODE 0x401000u
#define DATA 0x402000u
#define STK_BASE 0x20000000u
#define STK_TOP 0x200FF000u
#define EXITMAGIC 0x6FFFFF00u
static X86Mem *M;
static X86Cpu C;
static unsigned char code[2048];

static void reset(void) {
    x86_destroy(&C); x86_init(&C, M);
    x86mem_map(M, CODE, 0x4000, X86_PROT_RWX);
    x86mem_map(M, DATA, 0x4000, X86_PROT_RW);
    x86mem_map(M, STK_BASE, 0x100000, X86_PROT_RW);
    memset(code, 0, sizeof(code));
    x86mem_write(M, CODE, code, 2048);
    x86mem_write(M, DATA, code, 2048); /* zero data (same zero buf) */
    C.r[4] = STK_TOP - 0x20; C.r[5] = STK_TOP - 0x10;
    uint32_t ret = EXITMAGIC; x86_wr32(&C, C.r[4], ret);
    C.eip = CODE;
}
static void put(uint32_t off, const void *p, size_t n) { x86mem_write(M, CODE + off, p, n); }
static void d32(uint32_t off, uint32_t v) { x86mem_write(M, CODE + off, &v, 4); }   /* data at DATA+off */
static uint32_t dw32(uint32_t off) { return x86_rd32(&C, DATA + off); }

static int api_add2(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t a = x86_rd32(c, c->r[4]), b = x86_rd32(c, c->r[4] + 4); c->r[0] = a + b; return 0; }
static const X86Api add2_api = { "test.dll", "add2", api_add2, 2, 1, 0, 0 };

static void test_alu_loop(void) {
    const unsigned char prog[] = { 0x31, 0xC0, 0xB9, 0x64, 0x00, 0x00, 0x00, 0x01, 0xC8, 0x49, 0x75, 0xFB, 0xC3 };
    reset(); put(0, prog, sizeof(prog));
    int st = x86_run(&C, 100000);
    CHECK(st == X86_RUN_EXIT && C.r[0] == 5050 && C.r[1] == 0, "alu/loop: sum 1..100 = 5050, dec/jnz");
}
static void test_flags(void) {
    /* mov eax,0x7fffffff; add eax,1; pushf; pop ebx; ret */
    const unsigned char p1[] = { 0xB8, 0xFF, 0xFF, 0xFF, 0x7F, 0x83, 0xC0, 0x01, 0x9C, 0x5B, 0xC3 };
    reset(); put(0, p1, sizeof(p1)); int st = x86_run(&C, 1000);
    CHECK(st == X86_RUN_EXIT && C.r[0] == 0x80000000u && (C.r[3] & 0x880) == 0x880 && !(C.r[3] & 1), "flags: 0x7fffffff+1 -> SF|OF, CF=0");
    /* stc; mov eax,0xffffffff; add eax,0; -> CF=1 ZF=1 eax=0 ; stc; mov eax,0; adc eax,0 -> eax=1 */
    const unsigned char p2[] = { 0xF9, 0xB8, 0xFF, 0xFF, 0xFF, 0xFF, 0x83, 0xC0, 0x00, 0xF9, 0xB8, 0x00, 0x00, 0x00, 0x00, 0x83, 0xD0, 0x00, 0xC3 };
    reset(); put(0, p2, sizeof(p2)); st = x86_run(&C, 1000);
    CHECK(st == X86_RUN_EXIT && C.r[0] == 1 && !(C.eflags & 1) && !(C.eflags & 0x40), "flags: stc/add0/adc -> 1");
    /* mov eax,0; sub eax,1 -> eax=0xffffffff CF=1; then sbb eax,0 (CF=1) -> 0xfffffffe CF=1 */
    const unsigned char p3[] = { 0x31, 0xC0, 0x83, 0xE8, 0x01, 0x83, 0xD8, 0x00, 0xC3 };
    reset(); put(0, p3, sizeof(p3)); st = x86_run(&C, 1000);
    CHECK(st == X86_RUN_EXIT && C.r[0] == 0xFFFFFFFEu && !(C.eflags & 1), "flags: sub/sbb borrow chain");
}
static void test_muldiv(void) {
    /* mov ebx,100; imul eax,ebx,0x1234; mov edx,0; mov ecx,1000; mov ecx? : div: xor edx,edx; mov eax,1000; mov ecx,7; div ecx => eax=142 edx=6 */
    const unsigned char p1[] = { 0xBB, 0x64, 0, 0, 0, 0x69, 0xC3, 0x34, 0x12, 0, 0, 0xC3 };
    reset(); put(0, p1, sizeof(p1)); int st = x86_run(&C, 1000);
    CHECK(st == X86_RUN_EXIT && C.r[0] == 100u * 0x1234u, "imul r,r/m,imm32");
    const unsigned char p2[] = { 0x31, 0xD2, 0xB8, 0xE8, 0x03, 0, 0, 0xB9, 0x07, 0, 0, 0, 0xF7, 0xF1, 0xC3 };
    reset(); put(0, p2, sizeof(p2)); st = x86_run(&C, 1000);
    CHECK(st == X86_RUN_EXIT && C.r[0] == 142 && C.r[2] == 6, "div: 1000/7 -> q=142 r=6");
    const unsigned char p3[] = { 0xB8, 0x9C, 0xFF, 0xFF, 0xFF, 0x99, 0xB9, 0x07, 0, 0, 0, 0xF7, 0xF9, 0xC3 };
    reset(); put(0, p3, sizeof(p3)); st = x86_run(&C, 1000);
    CHECK(st == X86_RUN_EXIT && C.r[0] == (uint32_t)-14 && C.r[2] == (uint32_t)-2, "idiv: -100/7 -> q=-14 r=-2");
    const unsigned char p4[] = { 0x31, 0xC0, 0xB9, 0x07, 0, 0, 0, 0xF7, 0xF1, 0xC3 }; /* 0/7 fine; use div by 0: */
    reset(); put(0, p4, sizeof(p4)); st = x86_run(&C, 1000);
    CHECK(st == X86_RUN_EXIT && C.r[0] == 0, "div: 0/7");
    const unsigned char p5[] = { 0xB8, 0x10, 0, 0, 0, 0x31, 0xC9, 0xF7, 0xF1, 0xC3 };
    reset(); put(0, p5, sizeof(p5)); st = x86_run(&C, 1000);
    CHECK(st == X86_RUN_FAULT && C.fault_kind == X86_FAULT_DIV0, "div by zero -> DIV0 fault");
}
static void test_shifts(void) {
    /* mov eax,0x80000001; rol eax,1 (eax=3,CF=1); ror eax,1 -> 0x80000001; shl eax,4 -> 0x10 ; sar?; ret */
    const unsigned char p[] = { 0xB8, 0x01, 0x00, 0x00, 0x80, 0xD1, 0xC0, 0xD1, 0xC8, 0xC1, 0xE0, 0x04, 0xC3 };
    reset(); put(0, p, sizeof(p)); int st = x86_run(&C, 1000);
    CHECK(st == X86_RUN_EXIT && C.r[0] == 0x10 && !(C.eflags & 1), "rol/ror/shl by immediate");
    const unsigned char q[] = { 0xB8, 0x00, 0x00, 0x00, 0x80, 0xB9, 0x04, 0, 0, 0, 0xD3, 0xF8, 0xC3 }; /* sar eax,cl */
    reset(); put(0, q, sizeof(q)); st = x86_run(&C, 1000);
    CHECK(st == X86_RUN_EXIT && C.r[0] == 0xF8000000u, "sar eax,cl (-2^31 >> 4)");
    const unsigned char r[] = { 0xB8, 0x34, 0x12, 0x78, 0x56, 0x0F, 0xC8, 0xC3 }; /* bswap eax */
    reset(); put(0, r, sizeof(r)); st = x86_run(&C, 1000);
    CHECK(st == X86_RUN_EXIT && C.r[0] == 0x34127856u, "bswap eax");
}
static void test_addressing_strings(void) {
    /* SIB: xor eax,eax; mov ecx,8; L: mov [DATA+ecx*4],ecx; dec ecx; jnz L; mov eax,[DATA+4*4]; add eax,[DATA+8*4]; ret */
    reset();
    const unsigned char p[] = { 0x31, 0xC0, 0xB9, 0x08, 0, 0, 0, 0x89, 0x0C, 0x8D, 0x00, 0x20, 0x40, 0x00, 0x49, 0x75, 0xF6, 0xA1, 0x10, 0x20, 0x40, 0x00, 0x03, 0x05, 0x20, 0x20, 0x40, 0x00, 0xC3 };
    put(0, p, sizeof(p)); int st = x86_run(&C, 10000);
    CHECK(st == X86_RUN_EXIT && C.r[0] == 12 && dw32(32) == 8 && dw32(16) == 4, "SIB addressing mov [disp+ecx*4],ecx");
    /* rep movsb: copy 5 bytes DATA+0x100.. to DATA+0x200; then rep stosb? */
    reset();
    uint32_t src = DATA + 0x100, dst = DATA + 0x200;
    x86mem_write(M, src, "HELLO", 6);
    unsigned char q[] = { 0xFC, 0xBE, 0, 0, 0, 0, 0xBF, 0, 0, 0, 0, 0xB9, 0x06, 0, 0, 0, 0xF3, 0xA4, 0xFC, 0x31, 0xC0, 0xC3 };
    memcpy(q + 2, &src, 4); memcpy(q + 7, &dst, 4);
    put(0, q, sizeof(q)); st = x86_run(&C, 10000);
    char got[8] = {0}; x86mem_read(M, dst, got, 6);
    CHECK(st == X86_RUN_EXIT && strcmp(got, "HELLO") == 0 && C.r[6] == src + 6 && C.r[7] == dst + 6, "rep movsb copy + esi/edi/ecx update");
    /* push/pop/call/ret/leave: function add(a,b) via stack frame */
    reset();
    /* main: push 5; push 7; call rel32(+?) ; add esp,8; ret ; func at +0x20: push ebp; mov ebp,esp; mov eax,[ebp+8]; add eax,[ebp+12]; pop ebp; ret */
    unsigned char f[] = { 0x6A, 0x05, 0x6A, 0x07, 0xE8, 0x17, 0x00, 0x00, 0x00, 0x83, 0xC4, 0x08, 0xC3 };
    unsigned char fn[] = { 0x55, 0x89, 0xE5, 0x8B, 0x45, 0x08, 0x03, 0x45, 0x0C, 0x5D, 0xC3 };
    put(0, f, sizeof(f)); put(0x20, fn, sizeof(fn)); st = x86_run(&C, 10000);
    CHECK(st == X86_RUN_EXIT && C.r[0] == 12, "call rel32/ret with stack args");
}
static void test_fpu_sse(void) {
    reset();
    float a = 1.5f, b = 2.25f; uint32_t out = 0; d32(0, 0); x86mem_write(M, DATA, &a, 4); x86mem_write(M, DATA + 4, &b, 4); x86mem_write(M, DATA + 12, &out, 4);
    /* fld dword [DATA]; fadd dword [DATA+4]; fistp dword [DATA+12]; mov eax,[DATA+12]; ret */
    unsigned char p[] = { 0xD9, 0x05, 0, 0, 0, 0, 0xD8, 0x05, 0, 0, 0, 0, 0xDB, 0x1D, 0, 0, 0, 0, 0xA1, 0, 0, 0, 0, 0xC3 };
    uint32_t a0 = DATA, a1 = DATA + 4, a2 = DATA + 12; memcpy(p + 2, &a0, 4); memcpy(p + 8, &a1, 4); memcpy(p + 14, &a2, 4); memcpy(p + 19, &a2, 4);
    put(0, p, sizeof(p)); int st = x86_run(&C, 10000);
    CHECK(st == X86_RUN_EXIT && C.r[0] == 4, "x87: fld/fadd m32/fistp m32 (1.5+2.25 -> 4)");
    reset();
    uint32_t v0[4] = {10, 20, 30, 40}, v1[4] = {1, 2, 3, 4};
    x86mem_write(M, DATA, v0, 16); x86mem_write(M, DATA + 16, v1, 16);
    /* movdqa xmm0,[DATA]; paddd xmm0,[DATA+16]; movdqa [DATA+32],xmm0; mov eax,[DATA+36]; ret */
    unsigned char q[] = { 0x66, 0x0F, 0x6F, 0x05, 0, 0, 0, 0, 0x66, 0x0F, 0xFE, 0x05, 0, 0, 0, 0, 0x66, 0x0F, 0x7F, 0x05, 0, 0, 0, 0, 0x8B, 0x05, 0, 0, 0, 0, 0xC3 };
    uint32_t ad0 = DATA, ad1 = DATA + 16, ad2 = DATA + 32, ad3 = DATA + 36; memcpy(q + 4, &ad0, 4); memcpy(q + 12, &ad1, 4); memcpy(q + 20, &ad2, 4); memcpy(q + 26, &ad3, 4);
    put(0, q, sizeof(q)); st = x86_run(&C, 10000);
    CHECK(st == X86_RUN_EXIT && C.r[0] == 22 && x86_rd32(&C, DATA + 32) == 11 && x86_rd32(&C, DATA + 40) == 33, "SSE2: movdqa/paddd/movdqa");
    reset();
    /* scalar single: mov eax, 0x3f800000 (1.0f); movd xmm0,eax; addss xmm0, xmm1 (xmm1 preset 2.0f); movd eax,xmm0; ret */
    union { float f; uint32_t u; } x1; x1.f = 2.0f; memcpy(C.xmm[1], &x1.u, 4);
    unsigned char s[] = { 0x66, 0x0F, 0x6E, 0xC0, 0xF3, 0x0F, 0x58, 0xC1, 0x66, 0x0F, 0x7E, 0xC0, 0xC3 };
    put(0, s, sizeof(s)); C.r[0] = 0x3f800000u; st = x86_run(&C, 1000);
    CHECK(st == X86_RUN_EXIT && C.r[0] == 0x40400000u, "SSE: movd/addss/movd 1.0+2.0=3.0f");
}
static void test_teb_seh_thunk(void) {
    reset(); C.seg_fs = 0x7FFDE000u; x86mem_map(M, 0x7FFDE000u, 0x2000, X86_PROT_RW); uint32_t self = 0x7FFDE000u; x86mem_write(M, 0x7FFDE018u, &self, 4);
    const unsigned char p[] = { 0x64, 0xA1, 0x18, 0x00, 0x00, 0x00, 0xC3 };
    put(0, p, sizeof(p)); int st = x86_run(&C, 1000);
    CHECK(st == X86_RUN_EXIT && C.r[0] == 0x7FFDE000u, "TEB: mov eax, fs:[0x18] self pointer");
    /* SEH: main at CODE, handler at CODE+0x40, record at DATA+0x40 */
    reset(); C.seg_fs = 0x7FFDE000u;
    uint32_t rec = 0x7FFDE000u, handler = CODE + 0x40, prev = 0xFFFFFFFFu; x86mem_map(M, 0x7FFDE000u, 0x2000, X86_PROT_RW); x86mem_write(M, rec, &prev, 4); x86mem_write(M, rec + 4, &handler, 4);
    unsigned char main_c[] = { 0xB8, 0x00, 0xE0, 0xFD, 0x7F,        /* mov eax, 0x7FFDE000 */
        0x64, 0xA3, 0x00, 0x00, 0x00, 0x00,                  /* mov fs:[0], eax  (moffs32) */
        0xBB, 0x11, 0x11, 0x00, 0x00,                        /* mov ebx,0x1111 */
        0xCC,                                                /* int3 -> SEH */
        0xB8, 0x34, 0x12, 0x00, 0x00,                        /* mov eax,0x1234 */
        0xC3 };
    unsigned char h[] = { 0x8B, 0x44, 0x24, 0x0C, 0x83, 0x80, 0xB8, 0x00, 0x00, 0x00, 0x01, 0x31, 0xC0, 0xC2, 0x10, 0x00 };
    put(0, main_c, sizeof(main_c)); put(0x40, h, sizeof(h));
    st = x86_run(&C, 10000);
    if (getenv("X86_DEBUG_TEST")) fprintf(stderr, "DBG seh st=%d eax=%x ebx=%x eip=%x fk=%d insns=%llu msg=%s esp=%x\n", st, C.r[0], C.r[3], C.eip, C.fault_kind, (unsigned long long)C.insns, C.unsupported_msg, C.r[4]);
    CHECK(st == X86_RUN_EXIT && C.r[0] == 0x1234u && C.r[3] == 0x1111 && C.r[4] == STK_TOP - 0x20 + 4, "SEH: fs:[0] handler adjusts CONTEXT.Eip (skip int3), returns ContinueExecution");
    /* stdcall thunk */
    reset(); int idx = x86_add_thunk(&C, "test.dll", "add2", &add2_api, 1); uint32_t thunk = C.thunk_base + (uint32_t)idx * 8;
    unsigned char t[] = { 0x6A, 0x05, 0x6A, 0x07, 0xB8, 0, 0, 0, 0, 0xFF, 0xD0, 0x8B, 0xD8, 0xC3 };
    memcpy(t + 5, &thunk, 4); put(0, t, sizeof(t));
    st = x86_run(&C, 1000);
    if (getenv("X86_DEBUG_TEST")) fprintf(stderr, "DBG thunk st=%d eax=%x ebx=%x esp=%x exp=%x calls=%llu fk=%d\n", st, C.r[0], C.r[3], C.r[4], STK_TOP-0x20, (unsigned long long)C.thunks[0].calls, C.fault_kind);
    CHECK(st == X86_RUN_EXIT && C.r[0] == 12 && C.r[3] == 12 && C.thunks[0].calls == 1 && C.r[4] == STK_TOP - 0x20 + 4, "thunk: stdcall call [thunk] (args popped, ret addr restored)");
    /* unsupported instruction reporting */
    reset(); const unsigned char u[] = { 0xD5, 0x0A, 0xC3 }; /* AAD is supported; use LOOP? pick 0x67 prefix unsupported */
    const unsigned char u2[] = { 0x67, 0x8B, 0x00, 0xC3 }; put(0, u, sizeof(u)); put(0, u2, sizeof(u2));
    st = x86_run(&C, 100);
    CHECK(st == X86_RUN_FAULT && C.fault_kind == X86_FAULT_UNSUPPORTED && strstr(C.unsupported_msg, "0x67") != NULL, "unsupported: 0x67 address-size prefix reported");
}
/* ======================== R10: C2 JIT execution path (39 checks) ======================== */
static int run_prog_hook(const unsigned char *prog, size_t n, int hook, uint32_t *eax, uint32_t *ebx, uint64_t *blocks, uint64_t *fb, int *mode) {
    x86_destroy(&C); x86_init(&C, M);
    x86mem_map(M, CODE, 0x4000, X86_PROT_RWX); x86mem_map(M, DATA, 0x4000, X86_PROT_RW); x86mem_map(M, STK_BASE, 0x100000, X86_PROT_RW);
    memset(code, 0, sizeof(code)); x86mem_write(M, CODE, code, 2048); x86mem_write(M, DATA, code, 2048);
    x86mem_write(M, CODE, prog, (uint32_t)n);
    C.r[4] = STK_TOP - 0x20; C.r[5] = STK_TOP - 0x10;
    uint32_t ret = EXITMAGIC; x86_wr32(&C, C.r[4], ret);
    C.eip = CODE;
    if (hook) vg_compat_jit_attach(&C);
    int st = x86_run(&C, 5000000);
    *eax = C.r[0]; *ebx = C.r[3]; *blocks = C.jit_blocks; *fb = C.jit_fallbacks; *mode = C.jit_last_mode;
    vg_compat_jit_detach(&C);
    return st == X86_RUN_EXIT ? 0 : -1;
}
static void test_r10_jit_path(void) {
    const int want_mode = a64_exec_native_available() ? 2 : 1;
    uint32_t eax = 0, ebx = 0; uint64_t blocks = 0, fb = 0; int mode = 0, r;
    /* switches default off (1-2) */
    vg_compat_set_enabled(0); vg_compat_set_jit_enabled(0); vg_compat_set_tier(VG_COMPAT_TIER_AUTO);
    CHECK(vg_compat_jit_active() == 0, "R10 JIT switch: default off");
    vg_compat_apply(1, 1, VG_COMPAT_TIER_JIT);
    CHECK(vg_compat_jit_active() == 1 && vg_compat_tier() == VG_COMPAT_TIER_JIT, "R10 JIT switch: apply(enabled=1,jit=1,tier=jit) -> active");

    /* hot loop via x86_run hook + JIT tier (3-7) */
    const unsigned char p_loop[] = { 0x31, 0xC0, 0xB9, 0x64, 0x00, 0x00, 0x00, 0x01, 0xC8, 0x49, 0x75, 0xFB, 0xC3 };
    r = run_prog_hook(p_loop, sizeof(p_loop), 1, &eax, &ebx, &blocks, &fb, &mode);
    CHECK(r == 0 && eax == 5050 && C.r[1] == 0, "R10 JIT: loop sum 1..100 = 5050 (eax=5050 ecx=0)");
    CHECK(blocks == 1 && fb == 0, "R10 JIT: loop block executed by JIT tier (1 block, 0 fallback)");
    CHECK(C.jit_steps >= 500 && C.r[4] == STK_TOP - 0x20 + 4, "R10 JIT: >=500 dynamic A64 steps and RET popped return address");
    CHECK(mode == want_mode, "R10 JIT: execution mode = native AArch64 on arm64, A64-emulated elsewhere");
    { uint32_t e2 = 0, x2 = 0; uint64_t b2 = 0, f2 = 0; int m2 = 0; int r2 = run_prog_hook(p_loop, sizeof(p_loop), 0, &e2, &x2, &b2, &f2, &m2); CHECK(r2 == 0 && e2 == eax && b2 == 0, "R10 JIT: interpreter-only result equals JIT result (5050)"); }

    /* straight line const-folded (8-10) */
    const unsigned char p_lin[] = { 0xB8, 0x03, 0x00, 0x00, 0x00, 0x83, 0xC0, 0x04, 0x89, 0xC3, 0x29, 0xDB, 0xC3 };
    r = run_prog_hook(p_lin, sizeof(p_lin), 1, &eax, &ebx, &blocks, &fb, &mode);
    CHECK(r == 0 && eax == 7, "R10 JIT: straight line 3+4 -> eax=7");
    CHECK(ebx == 0, "R10 JIT: sub ebx,ebx -> ebx=0");
    CHECK(blocks == 1 && mode == want_mode, "R10 JIT: straight line compiled & executed by JIT tier");

    /* signed loop jg (dec + jg) (11-13) */
    const unsigned char p_sgn[] = { 0xB8, 0x00, 0x00, 0x00, 0x00, 0xB9, 0x05, 0x00, 0x00, 0x00, 0x01, 0xC8, 0x49, 0x7F, 0xFB, 0xC3 };
    r = run_prog_hook(p_sgn, sizeof(p_sgn), 1, &eax, &ebx, &blocks, &fb, &mode);
    CHECK(r == 0 && eax == 15, "R10 JIT: signed loop dec+jg -> eax=15");
    CHECK(C.r[1] == 0, "R10 JIT: signed loop leaves ecx=0");
    CHECK(blocks == 1, "R10 JIT: signed loop block executed by JIT tier");

    /* sub + cmp + jne loop (14-16) */
    const unsigned char p_cmp[] = { 0xB8, 0x00, 0x00, 0x00, 0x00, 0xB9, 0x0A, 0x00, 0x00, 0x00, 0x83, 0xC0, 0x03, 0x83, 0xE9, 0x01, 0x83, 0xF9, 0x00, 0x75, 0xF5, 0xC3 };
    r = run_prog_hook(p_cmp, sizeof(p_cmp), 1, &eax, &ebx, &blocks, &fb, &mode);
    CHECK(r == 0 && eax == 30, "R10 JIT: 10x(add 3) loop -> eax=30");
    CHECK(C.r[1] == 0, "R10 JIT: cmp/sub loop leaves ecx=0");
    CHECK(blocks == 1, "R10 JIT: cmp+jne loop executed by JIT tier");

    /* unsigned loop cmp + jb (17-19) */
    const unsigned char p_jb[] = { 0xB8, 0x01, 0x00, 0x00, 0x00, 0xB9, 0x00, 0x00, 0x00, 0x00, 0x01, 0xC8, 0x41, 0x83, 0xF9, 0x06, 0x72, 0xF8, 0xC3 };
    r = run_prog_hook(p_jb, sizeof(p_jb), 1, &eax, &ebx, &blocks, &fb, &mode);
    CHECK(r == 0 && eax == 16, "R10 JIT: unsigned cmp+jb loop -> eax=16");
    CHECK(C.r[1] == 6, "R10 JIT: unsigned loop leaves ecx=6");
    CHECK(blocks == 1, "R10 JIT: inc+cmp+jb loop executed by JIT tier");

    /* and/or/xor immediate (20-22) */
    const unsigned char p_alu[] = { 0xB8, 0xF0, 0x00, 0x00, 0x00, 0x83, 0xE0, 0x3C, 0x83, 0xC8, 0x03, 0x83, 0xF0, 0x01, 0x89, 0xC3, 0xC3 };
    r = run_prog_hook(p_alu, sizeof(p_alu), 1, &eax, &ebx, &blocks, &fb, &mode);
    CHECK(r == 0 && eax == 0x32, "R10 JIT: (0xF0&0x3C)|3^1 -> eax=0x32");
    CHECK(ebx == 0x32, "R10 JIT: mov ebx,eax -> ebx=0x32");
    CHECK(blocks == 1 && fb == 0, "R10 JIT: and/or/xor straight line executed by JIT tier");

    /* cmp + jg loop (23-24) */
    const unsigned char p_jg[] = { 0xB8, 0x00, 0x00, 0x00, 0x00, 0xB9, 0x05, 0x00, 0x00, 0x00, 0x01, 0xC8, 0x83, 0xE9, 0x01, 0x83, 0xF9, 0x00, 0x7F, 0xF6, 0xC3 };
    r = run_prog_hook(p_jg, sizeof(p_jg), 1, &eax, &ebx, &blocks, &fb, &mode);
    CHECK(r == 0 && eax == 15, "R10 JIT: cmp+jg loop -> eax=15");
    CHECK(blocks == 1, "R10 JIT: cmp+jg loop executed by JIT tier");

    /* test + jnz loop (25-27) */
    const unsigned char p_test[] = { 0xB8, 0x01, 0x00, 0x00, 0x00, 0xB9, 0x04, 0x00, 0x00, 0x00, 0x01, 0xC0, 0x49, 0x85, 0xC9, 0x75, 0xF9, 0xC3 };
    r = run_prog_hook(p_test, sizeof(p_test), 1, &eax, &ebx, &blocks, &fb, &mode);
    CHECK(r == 0 && eax == 16, "R10 JIT: test+jnz loop doubles eax -> 16");
    CHECK(C.r[1] == 0, "R10 JIT: test loop leaves ecx=0");
    CHECK(blocks == 1, "R10 JIT: test+jnz loop executed by JIT tier");

    /* direct compiler reject paths (28-31) */
    uint32_t gpr[8]; A64JitResult jr; memset(gpr, 0, sizeof(gpr));
    const unsigned char p_call[] = { 0xE8, 0x00, 0x00, 0x00, 0x00, 0xC3 };
    int jrc = a64_jit_run_x86(p_call, sizeof(p_call), CODE, gpr, 0, &jr);
    CHECK(jrc == -2, "R10 JIT: CALL opcode rejected (rc=-2)");
    CHECK(strstr(jr.detail, "fallback=interpreter") != NULL && jr.mode == 0, "R10 JIT: reject detail names interpreter fallback");
    gpr[0] = 0xAAAA5555u;
    const unsigned char p_mem[] = { 0x8B, 0x00, 0xC3 };
    jrc = a64_jit_run_x86(p_mem, sizeof(p_mem), CODE, gpr, 0, &jr);
    CHECK(jrc == -3, "R10 JIT: memory operand rejected (rc=-3)");
    CHECK(gpr[0] == 0xAAAA5555u && jr.words == 0, "R10 JIT: rejected compile leaves guest registers untouched");

    /* DIV block falls back inside x86_run, result still exact (32-35) */
    const unsigned char p_div[] = { 0xB8, 0xE8, 0x03, 0x00, 0x00, 0xB9, 0x07, 0x00, 0x00, 0x00, 0x31, 0xD2, 0xF7, 0xF1, 0x01, 0xD0, 0xC3 };
    r = run_prog_hook(p_div, sizeof(p_div), 1, &eax, &ebx, &blocks, &fb, &mode);
    CHECK(r == 0 && eax == 148, "R10 JIT: DIV program -> eax=148 (1000/7 + rem)");
    CHECK(blocks == 1, "R10 JIT: DIV prefix falls back; trailing add+ret block jitted (1 block)");
    CHECK(fb >= 1, "R10 JIT: fallback counter incremented");
    CHECK(mode == want_mode, "R10 JIT: tail block after DIV fallback runs in native/emulated JIT mode");

    /* tier / switch gating (36-38) */
    vg_compat_apply(1, 1, VG_COMPAT_TIER_INTERP);
    r = run_prog_hook(p_loop, sizeof(p_loop), 1, &eax, &ebx, &blocks, &fb, &mode);
    CHECK(r == 0 && blocks == 0 && eax == 5050, "R10 switch: tier=interp -> JIT tier inactive, interpreter gives 5050");
    vg_compat_apply(1, 0, VG_COMPAT_TIER_JIT);
    r = run_prog_hook(p_loop, sizeof(p_loop), 1, &eax, &ebx, &blocks, &fb, &mode);
    CHECK(vg_compat_jit_active() == 0 && r == 0 && blocks == 0, "R10 switch: jit_enabled=0 -> JIT tier inactive");
    vg_compat_apply(1, 1, VG_COMPAT_TIER_JIT);
    r = run_prog_hook(p_loop, sizeof(p_loop), 1, &eax, &ebx, &blocks, &fb, &mode);
    CHECK(vg_compat_jit_active() == 1 && r == 0 && blocks == 1 && eax == 5050, "R10 switch: apply(...jit) drives hook (1 JIT block, eax=5050)");

    /* new A64 encoders for JCC flag replay (39) */
    CHECK(e_adds_imm(2, 0, 1) == 0x31000402u && e_subs_imm(2, 0, 1) == 0x71000402u, "R10 A64 encoder: adds/subs w2,w0,#1 for JCC flag replay");
}
int main(void) {
    M = x86mem_create(); if (!M) { fprintf(stderr, "oom\n"); return 70; }
    test_alu_loop(); test_flags(); test_muldiv(); test_shifts(); test_addressing_strings(); test_fpu_sse(); test_teb_seh_thunk();
    test_r10_jit_path(); /* R10: interpreter regressions (22) + JIT execution path (39) = 61 checks */
    printf("SUMMARY x86_selftest PASS=%d FAIL=%d\n", g_pass, g_fail);
    x86_destroy(&C); x86mem_destroy(M);
    return g_fail ? 1 : 0;
}
