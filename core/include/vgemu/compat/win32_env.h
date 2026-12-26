/* win32_env.h — Win32 32-bit process environment for the compat prototype (TEB/PEB/HEAP/stdio/files). */
#ifndef VG_WIN32_ENV_H
#define VG_WIN32_ENV_H
#include "vgemu/compat/x86_32.h"
#include "vgemu/compat/pe32.h"
#include <stdio.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WINENV_EXIT_ADDR 0x6FFFFF00u
#define WINENV_MAX_FILES 128
#define WINENV_MAX_HANDLES 128

typedef struct GuestFile { /* 32 bytes, opaque to guest */
    uint32_t magic;      /* 'GFIL' */
    int32_t slot;
    uint32_t flags;
    uint32_t eof;
    uint32_t err;
    uint32_t ungot;
    uint32_t base;
    uint32_t cnt;
} GuestFile;

typedef struct WinEnv {
    X86Cpu *cpu;
    X86Mem *mem;
    Pe32Info info;             /* copy */
    uint32_t load_base;
    /* heap (bump allocator with 16-byte headers) */
    uint32_t heap_base, heap_brk, heap_end;
    int heap_blocks;
    /* stack / teb / peb */
    uint32_t stk_base, stk_top;
    uint32_t teb, peb, tls_array;
    /* process strings (guest addresses) */
    uint32_t cmdline_a, cmdline_w;
    uint32_t argv_arr, envp_arr;
    uint32_t acmdln_var, argv_var, initenv_var, fmode_var, daylight_var, errno_var, iob_addr;
    int argc;
    const char *cwd;
    /* msvcrt FILE slots */
    FILE *fds[WINENV_MAX_FILES];
    int fd_is_handle[WINENV_MAX_FILES];
    uint32_t fd_guest_handle[WINENV_MAX_FILES];
    char fd_path[WINENV_MAX_FILES][260];
    /* Win32 handles: kind 1 = host HANDLE (HANDLE cast to uintptr_t), 2 = msvcrt slot */
    uint64_t handles[WINENV_MAX_HANDLES];
    int handle_kind[WINENV_MAX_HANDLES];
    int handle_close[WINENV_MAX_HANDLES];
    /* state */
    uint32_t last_error;
    int errno_value;
    uint32_t tls_slots[64];
    uint32_t next_tls;
    int exit_code, exit_called;
    int trace_api;
    uint64_t api_calls;
    /* stats counters */
    uint64_t files_opened, bytes_read, bytes_written;
    /* timing base */
    uint64_t qpc_freq, qpc_base;
    uint32_t temp_counter;
    /* atexit / TLS / scratch */
    uint32_t atexit_fns[32]; int atexit_count;
    uint32_t gmtime_buf;
    uint32_t va_next, va_end;       /* VirtualAlloc arena */
    uint32_t last_hmodule;          /* fake module handle from GetModuleHandle */
    uint32_t last_errno_ptr;
    int stdout_is_tty;
    void *ext;              /* R11: lazy per-env extension state (GDI soft surfaces, registry, events, find/map handles) */
} WinEnv;

const X86Api *vg_api_lookup(const char *family, const char *name);

#define ENV(c) ((WinEnv *)((c)->user))

extern const X86Api vg_kernel_apis[]; extern const int vg_kernel_api_count;
extern const X86Api vg_crt_apis[]; extern const int vg_crt_api_count;

int winenv_init(WinEnv *e, X86Cpu *c, X86Mem *m, const Pe32Info *info, uint32_t load_base, int argc, char **argv);
void winenv_shutdown(WinEnv *e);
int winenv_resolve(void *ctx, const char *dll, const char *name, uint32_t ordinal, uint32_t *out_addr, uint32_t *out_size);
void winenv_finalize_data(WinEnv *e);

/* guest heap */
uint32_t wmalloc(WinEnv *e, uint32_t n);
uint32_t wcalloc(WinEnv *e, uint32_t n);
uint32_t wrealloc(WinEnv *e, uint32_t ptr, uint32_t n);
void wfree(WinEnv *e, uint32_t ptr);
uint32_t wmalloc_str(WinEnv *e, const char *s);

/* file slots */
int wfile_new(WinEnv *e, FILE *f, const char *path, int is_handle);
FILE *wfile_from_guest(WinEnv *e, uint32_t gf, int *slot_out);
uint32_t wfile_alloc_guest(WinEnv *e, int slot);

/* helpers */
uint32_t wansi_to_wide_guest(WinEnv *e, const char *s);
char *wwide_to_ansi(const uint16_t *w);
uint32_t wfake_handle(WinEnv *e, int slot);
int wslot_from_fake_handle(WinEnv *e, uint32_t h);

#ifdef __cplusplus
}
#endif
#endif
