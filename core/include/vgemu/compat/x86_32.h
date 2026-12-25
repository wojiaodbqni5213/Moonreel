/* x86_32.h — 32-bit x86 (IA-32 protected mode, flat) interpreter for VGEmu compat runtime prototype.
 * Original C99 code (compat-runtime-dev, R9). No third-party code.
 * R10: integrated into Moonreel core as the compat runtime (include/vgemu/compat, src/compat). Original project code.
 */
#ifndef VG_X86_32_H
#define VG_X86_32_H
#include <stdint.h>
#include <stddef.h>
#include <setjmp.h>

#ifdef __cplusplus
extern "C" {
#endif

#define X86_PAGE_SIZE 4096u
#define X86_ADDR_LIMIT 0x100000000ull

/* protection bits (guest page protection) */
#define X86_PROT_NONE 0u
#define X86_PROT_READ 1u
#define X86_PROT_WRITE 2u
#define X86_PROT_EXEC 4u
#define X86_PROT_RW (X86_PROT_READ | X86_PROT_WRITE)
#define X86_PROT_RX (X86_PROT_READ | X86_PROT_EXEC)
#define X86_PROT_RWX (X86_PROT_READ | X86_PROT_WRITE | X86_PROT_EXEC)

/* run status */
enum {
    X86_RUN_EXIT = 0,        /* halted (ExitProcess / x86_stop) */
    X86_RUN_FAULT = 1,       /* unhandled fault (see cpu->fault_kind) */
    X86_RUN_MAXINSNS = 2,    /* instruction budget exhausted */
    X86_RUN_SENTINEL = 3     /* nested call sentinel reached */
};

/* fault kinds */
enum {
    X86_FAULT_NONE = 0,
    X86_FAULT_UNMAPPED = 1,
    X86_FAULT_PROT = 2,
    X86_FAULT_UNSUPPORTED = 3,
    X86_FAULT_DIV0 = 4,
    X86_FAULT_PRIV = 5,
    X86_FAULT_BREAKPOINT = 6,
    X86_FAULT_INVALID_OP = 7,
    X86_FAULT_STACK = 8
};

typedef struct X86Mem X86Mem;
typedef struct X86Cpu X86Cpu;

typedef struct X86Api X86Api;
typedef struct X86Thunk X86Thunk;

/* API handler: returns 0 = keep running, 1 = cpu halted. */
typedef int (*X86ApiFn)(X86Cpu *cpu, X86Thunk *thunk);
/* size of guest function that is imported as data symbol (0 = function) */
struct X86Api {
    const char *dll;
    const char *name;
    X86ApiFn fn;
    uint16_t nargs;     /* number of stack arguments (stdcall pops nargs*4; cdecl 0) */
    uint16_t conv;      /* 1 = stdcall, 2 = cdecl, 3 = data symbol */
    uint32_t data_size; /* for conv==3: bytes of guest data object exported */
    uint32_t data_addr; /* runtime-assigned guest address of exported data object */
};

struct X86Thunk {
    char dll[40];
    char name[128];
    const X86Api *api;      /* resolved API or NULL */
    uint32_t addr;          /* synthetic guest address */
    uint64_t calls;
    uint64_t last_insn;
    uint32_t last_caller;
    int kind;               /* 0=unresolved function, 1=api fn, 2=data import */
    uint32_t data_addr;     /* for data imports */
    uint32_t data_size;
};

struct X86Mem {
    uint8_t *base;          /* host pointer to reservation of 4 GiB (addr 0 -> base+0) */
    uint8_t *committed;     /* 1 MiB bitmap: 1 bit per 4 KiB page */
    uint8_t *prot;          /* 1 MiB: protection bits per page */
    uint32_t page_count;
    uint32_t reservation_ok;
    uint64_t mapped_pages;
    uint64_t committed_bytes;
};

struct X86Cpu {
    uint32_t r[8];          /* eax ecx edx ebx esp ebp esi edi */
    uint32_t eip;
    uint32_t eflags;
    uint32_t seg_fs, seg_gs; /* linear bases for fs/gs (TEB in fs) */

    /* x87 */
    long double st[8];
    int st_top;
    uint16_t fcw, fsw;

    /* SSE */
    uint8_t xmm[8][16];
    uint32_t mxcsr;

    /* runtime */
    X86Mem *mem;
    X86Thunk *thunks;
    uint32_t thunk_count, thunk_cap;
    uint32_t thunk_base;    /* guest address where synthetic thunks live */
    uint32_t data_base;     /* guest data-export pool cursor (host mapped by runner) */
    uint64_t insns;
    uint64_t stop_code;
    int halted;
    int fault_kind;
    uint32_t fault_addr;
    uint32_t fault_eip;
    uint64_t fault_insn;
    uint8_t fault_bytes[16];
    int fault_bytes_len;
    char unsupported_msg[96];

    /* nested guest calls (API -> guest) */
    uint32_t sentinel_addr;
    int nest_depth;

    /* R10 C2: optional JIT tier hook (installed by compat_runtime.c). Called at block boundaries while running;
     * returns >0 when a block was executed (eip/registers updated), 0 to fall back to one interpreter step. */
    int (*jit_try)(X86Cpu *c, void *ctx);
    void *jit_ctx;
    uint64_t jit_blocks;      /* blocks executed through the JIT tier */
    uint64_t jit_steps;       /* AArch64 instructions executed by those blocks */
    uint64_t jit_fallbacks;   /* blocks rejected by the JIT tier -> interpreter */
    int jit_last_mode;        /* 0 none, 1 A64-emulated, 2 native AArch64 */
    uint32_t jit_last_pc;
    char jit_last_detail[96];

    /* options */
    int trace;              /* print each instruction */
    uint64_t trace_from, trace_to;
    void *user;
};

/* ---- memory ---- */
X86Mem *x86mem_create(void);
void x86mem_destroy(X86Mem *m);
int x86mem_map(X86Mem *m, uint32_t addr, uint32_t size, uint32_t prot);
int x86mem_unmap(X86Mem *m, uint32_t addr, uint32_t size);
int x86mem_protect(X86Mem *m, uint32_t addr, uint32_t size, uint32_t prot);
/* returns 1 mapped, fills base/size/prot */
int x86mem_query(X86Mem *m, uint32_t addr, uint32_t *base, uint32_t *size, uint32_t *prot);
int x86mem_is_mapped(const X86Mem *m, uint32_t addr, uint32_t len);
uint8_t *x86mem_ptr(X86Mem *m, uint32_t addr);
int x86mem_read(const X86Mem *m, uint32_t addr, void *dst, uint32_t n);
int x86mem_write(X86Mem *m, uint32_t addr, const void *src, uint32_t n);

/* ---- cpu ---- */
void x86_init(X86Cpu *c, X86Mem *m);
void x86_destroy(X86Cpu *c);
int x86_run(X86Cpu *c, uint64_t max_insns);
void x86_stop(X86Cpu *c, uint32_t code);
static inline uint32_t x86_reg(const X86Cpu *c, int i) { return c->r[i]; }
int x86_trap(X86Cpu *c, int kind, uint32_t addr, const char *msg); /* deliver SEH or set fault */
uint32_t x86_flags(const X86Cpu *c);

/* guest memory helpers for API shims / loaders (return 0 ok, -1 fault) */
int x86_rd(X86Cpu *c, uint32_t addr, void *dst, uint32_t n);
int x86_wr(X86Cpu *c, uint32_t addr, const void *src, uint32_t n);
uint32_t x86_rd32(X86Cpu *c, uint32_t addr);
uint16_t x86_rd16(X86Cpu *c, uint32_t addr);
uint8_t x86_rd8(X86Cpu *c, uint32_t addr);
int x86_wr32(X86Cpu *c, uint32_t addr, uint32_t v);
int x86_wr16(X86Cpu *c, uint32_t addr, uint16_t v);
int x86_wr8(X86Cpu *c, uint32_t addr, uint8_t v);
int x86_rd_cstr(X86Cpu *c, uint32_t addr, char *dst, size_t cap);
int x86_rd_wstr(X86Cpu *c, uint32_t addr, uint16_t *dst, size_t cap_chars);
int x86_wr_cstr(X86Cpu *c, uint32_t addr, const char *s, size_t cap);

/* register API for loader: returns thunk index */
int x86_add_thunk(X86Cpu *c, const char *dll, const char *name, const X86Api *api, int kind);
X86Thunk *x86_get_thunk(X86Cpu *c, int idx);
uint32_t x86_alloc_data(X86Cpu *c, uint32_t size);

/* nested call: call guest stdcall function with nargs 32-bit args; returns eax (or -1 on fault) */
int x86_call_guest(X86Cpu *c, uint32_t fn, int nargs, const uint32_t *args, uint32_t *eax_out);

void x86_fpu_push_double(X86Cpu *c, double v);
void x86_fpu_push_float(X86Cpu *c, float v);
/* helpers */
uint32_t x86_get_flags(const X86Cpu *c);
void x86_set_flags(X86Cpu *c, uint32_t f);

#ifdef __cplusplus
}
#endif
#endif
