/* win32_env.c — Win32 environment: TEB/PEB, bump heap, argv, stdio slots, API resolver. C99. */
#include "vgemu/compat/win32_env.h"
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#define HEAP_BASE 0x10000000u
#define HEAP_SIZE 0x08000000u
#define STACK_BASE 0x20000000u
#define STACK_SIZE 0x00100000u
#define TEB_ADDR 0x7FFDE000u
#define PEB_ADDR 0x7FFDF000u

static int ci_eq(const char *a, const char *b) { while (*a && *b) { int x = tolower((unsigned char)*a), y = tolower((unsigned char)*b); if (x != y) return 0; a++; b++; } return *a == 0 && *b == 0; }
static int ci_startswith(const char *s, const char *pre) { while (*pre) { if (tolower((unsigned char)*s) != tolower((unsigned char)*pre)) return 0; s++; pre++; } return 1; }

uint32_t wmalloc(WinEnv *e, uint32_t n) {
    uint32_t total = (n + 16u + 15u) & ~15u;
    if (!total) total = 16;
    if (e->heap_brk + total > e->heap_end) return 0;
    uint32_t h = e->heap_brk; e->heap_brk += total; e->heap_blocks++;
    uint32_t magic = 0x48454150u;
    x86mem_write(e->mem, h, &magic, 4); x86mem_write(e->mem, h + 4, &n, 4);
    uint32_t p = h + 16;
    uint32_t zero = 0; for (uint32_t o = 0; o < n; o += 4) x86mem_write(e->mem, p + o, &zero, (n - o >= 4) ? 4 : (n - o));
    return p;
}
uint32_t wcalloc(WinEnv *e, uint32_t n) { return wmalloc(e, n); }
void wfree(WinEnv *e, uint32_t ptr) { (void)e; (void)ptr; }
uint32_t wrealloc(WinEnv *e, uint32_t ptr, uint32_t n) {
    if (!ptr) return wmalloc(e, n);
    uint32_t old = 0, magic = 0;
    if (x86mem_read(e->mem, ptr - 16, &magic, 4) != 0 || magic != 0x48454150u) return wmalloc(e, n);
    x86mem_read(e->mem, ptr - 12, &old, 4);
    uint32_t np = wmalloc(e, n);
    if (!np) return 0;
    uint32_t c = old < n ? old : n;
    if (c) x86mem_read(e->mem, ptr, x86mem_ptr(e->mem, np), c);
    return np;
}
uint32_t wmalloc_str(WinEnv *e, const char *s) {
    uint32_t n = (uint32_t)strlen(s) + 1; uint32_t p = wmalloc(e, n);
    if (p) x86mem_write(e->mem, p, s, n);
    return p;
}

int wfile_new(WinEnv *e, FILE *f, const char *path, int is_handle) {
    for (int i = 3; i < WINENV_MAX_FILES; i++) if (!e->fds[i]) {
        e->fds[i] = f; e->fd_is_handle[i] = is_handle;
        snprintf(e->fd_path[i], sizeof(e->fd_path[i]), "%s", path ? path : "");
        e->files_opened++;
        return i;
    }
    return -1;
}
uint32_t wfile_alloc_guest(WinEnv *e, int slot) {
    uint32_t gf = wmalloc(e, sizeof(GuestFile));
    if (!gf) return 0;
    GuestFile g; memset(&g, 0, sizeof(g)); g.magic = 0x4746494Cu; g.slot = slot;
    x86mem_write(e->mem, gf, &g, sizeof(g));
    return gf;
}
FILE *wfile_from_guest(WinEnv *e, uint32_t gf, int *slot_out) {
    GuestFile g; memset(&g, 0, sizeof(g));
    if (!gf || x86mem_read(e->mem, gf, &g, sizeof(g)) != 0 || g.magic != 0x4746494Cu) return NULL;
    if (g.slot < 0 || g.slot >= WINENV_MAX_FILES) return NULL;
    if (slot_out) *slot_out = g.slot;
    return e->fds[g.slot];
}

uint32_t wansi_to_wide_guest(WinEnv *e, const char *s) {
    size_t n = strlen(s) + 1; uint32_t p = wmalloc(e, (uint32_t)(n * 2));
    for (size_t i = 0; i < n; i++) { uint16_t w = (uint8_t)s[i]; x86mem_write(e->mem, p + (uint32_t)(i * 2), &w, 2); }
    return p;
}
char *wwide_to_ansi(const uint16_t *w) {
    size_t n = 0; while (w[n]) n++;
    char *s = (char *)malloc(n + 1); for (size_t i = 0; i <= n; i++) s[i] = (char)(w[i] & 0xff);
    return s;
}
uint32_t wfake_handle(WinEnv *e, int slot) { (void)e; return 0xF0000000u | (uint32_t)slot; }
int wslot_from_fake_handle(WinEnv *e, uint32_t h) { (void)e; if ((h & 0xFFFFFF00u) == 0xF0000000u) { int s = (int)(h & 0xff); return s < WINENV_MAX_FILES ? s : -1; } return -1; }

int winenv_init(WinEnv *e, X86Cpu *c, X86Mem *m, const Pe32Info *info, uint32_t load_base, int argc, char **argv) {
    memset(e, 0, sizeof(*e));
    e->cpu = c; e->mem = m; e->info = *info; e->load_base = load_base; e->cwd = ".";
    if (x86mem_map(m, HEAP_BASE, HEAP_SIZE, X86_PROT_RW) != 0) return -1;
    e->heap_base = HEAP_BASE; e->heap_brk = HEAP_BASE; e->heap_end = HEAP_BASE + HEAP_SIZE;
    if (x86mem_map(m, STACK_BASE, STACK_SIZE, X86_PROT_RW) != 0) return -2;
    e->stk_base = STACK_BASE; e->stk_top = STACK_BASE + STACK_SIZE - 0x1000;
    if (x86mem_map(m, TEB_ADDR, 0x2000, X86_PROT_RW) != 0) return -3;
    e->teb = TEB_ADDR; e->peb = PEB_ADDR;
    c->seg_fs = TEB_ADDR; c->seg_gs = 0;
    uint32_t v;
    v = e->teb; x86mem_write(m, TEB_ADDR + 0x18, &v, 4);           /* Self */
    v = e->stk_top; x86mem_write(m, TEB_ADDR + 0x04, &v, 4);        /* StackBase */
    v = e->stk_base; x86mem_write(m, TEB_ADDR + 0x08, &v, 4);       /* StackLimit */
    v = 1000; x86mem_write(m, TEB_ADDR + 0x20, &v, 4);              /* PID */
    v = 1004; x86mem_write(m, TEB_ADDR + 0x24, &v, 4);              /* TID */
    x86mem_write(m, TEB_ADDR + 0x00, &(uint32_t){0xFFFFFFFFu}, 4);  /* SEH chain end */
    v = PEB_ADDR; x86mem_write(m, TEB_ADDR + 0x30, &v, 4);          /* PEB */
    e->va_next = 0x30000000u; e->va_end = 0x50000000u;
    e->tls_array = wmalloc(e, 64 * 4);
    v = e->tls_array; x86mem_write(m, TEB_ADDR + 0x2C, &v, 4);      /* ThreadLocalStoragePointer */
    uint32_t tlsblk = wmalloc(e, 0x1000); x86mem_write(m, e->tls_array, &tlsblk, 4);
    x86mem_write(m, PEB_ADDR + 0x08, &load_base, 4);                /* ImageBaseAddress */
    v = e->heap_base; x86mem_write(m, PEB_ADDR + 0x18, &v, 4);      /* ProcessHeap */
    /* command line */
    char cmd[2048] = {0}; size_t cl = 0;
    for (int i = 0; i < argc && cl + 4 < sizeof(cmd); i++) {
        const char *a = argv[i]; int quote = (strchr(a, ' ') != NULL);
        if (i) cmd[cl++] = ' ';
        if (quote && cl + 2 < sizeof(cmd)) cmd[cl++] = '"';
        for (const char *p = a; *p && cl + 2 < sizeof(cmd); p++) cmd[cl++] = *p;
        if (quote && cl + 2 < sizeof(cmd)) cmd[cl++] = '"';
    }
    cmd[cl] = 0; e->argc = argc;
    e->cmdline_a = wmalloc_str(e, cmd);
    e->cmdline_w = wansi_to_wide_guest(e, cmd);
    /* argv / envp arrays */
    e->argv_arr = wmalloc(e, (uint32_t)(argc + 1) * 4);
    for (int i = 0; i < argc; i++) { uint32_t sp = wmalloc_str(e, argv[i]); x86mem_write(m, e->argv_arr + (uint32_t)i * 4, &sp, 4); }
    e->envp_arr = wmalloc(e, 2 * 4);
    uint32_t empty = wmalloc_str(e, "PATH=."); x86mem_write(m, e->envp_arr, &empty, 4);
    /* reset CPU state */
    c->r[4] = e->stk_top - 0x40;
    c->eip = load_base + info->entry_rva;
    c->seg_fs = TEB_ADDR; c->seg_gs = 0;
    /* stack: fake return -> WINENV_EXIT_ADDR */
    uint32_t ret = WINENV_EXIT_ADDR; c->r[4] -= 4; x86mem_write(m, c->r[4], &ret, 4);
    /* std streams slots 0,1,2 */
    e->fds[0] = stdin; e->fds[1] = stdout; e->fds[2] = stderr;
    return 0;
}

void winenv_shutdown(WinEnv *e) {
    for (int i = 3; i < WINENV_MAX_FILES; i++) if (e->fds[i]) {
        if (e->fd_is_handle[i] == 2) { /* slot duplicates a handle; don't double close */ }
        else fclose(e->fds[i]);
        e->fds[i] = NULL;
    }
    if (e->ext) { free(e->ext); e->ext = NULL; }
}

int winenv_resolve(void *ctx, const char *dll, const char *name, uint32_t ordinal, uint32_t *out_addr, uint32_t *out_size) {
    WinEnv *e = (WinEnv *)ctx; X86Cpu *c = e->cpu;
    (void)ordinal;
    /* normalize dll key */
    const char *base = dll; for (const char *p = dll; *p; p++) if (*p == '\\' || *p == '/') base = p + 1;
    char key[64]; size_t k = 0; for (; base[k] && k < 40; k++) key[k] = (char)tolower((unsigned char)base[k]); key[k] = 0;
    char *dot = strstr(key, ".dll"); if (dot) *dot = 0;
    const char *family = "other";
    if (ci_startswith(key, "kernel32") || ci_startswith(key, "kernelbase") || strcmp(key, "kernel32") == 0) family = "kernel32";
    else if (ci_startswith(key, "api-ms-win-core") || ci_startswith(key, "api-ms-win-crt")) family = "kernel32";
    else if (ci_startswith(key, "ntdll")) family = "ntdll";
    else if (ci_startswith(key, "msvcrt") || ci_startswith(key, "ucrtbase") || ci_startswith(key, "msvcr")) family = "msvcrt";
    else if (ci_startswith(key, "user32")) family = "user32";
    else if (ci_startswith(key, "gdi32")) family = "gdi32";
    else if (ci_startswith(key, "advapi32")) family = "advapi32";
    else if (ci_startswith(key, "ws2_32") || ci_startswith(key, "mswsock")) family = "ws2_32";
    else if (ci_startswith(key, "shell32")) family = "shell32";
    else if (ci_startswith(key, "ole32") || ci_startswith(key, "comctl32") || ci_startswith(key, "shlwapi") || ci_startswith(key, "version")) family = "stub";
    if (!name) { /* ordinal import: unresolved stub */
        int idx = x86_add_thunk(c, dll, "#ordinal", NULL, 0); X86Thunk *t = x86_get_thunk(c, idx); t->addr = c->thunk_base + (uint32_t)idx * 8;
        *out_addr = t->addr; *out_size = 0; return 1;
    }
    {
        const X86Api *a = vg_api_lookup(family, name);
        if (a) {
        if (a->conv == 3) { /* data export */
            uint32_t addr = x86_alloc_data(c, a->data_size ? a->data_size : 4);
            /* record in thunk list kind 2 for finalize */
            int idx = x86_add_thunk(c, dll, name, a, 2);
            X86Thunk *t = x86_get_thunk(c, idx); t->data_addr = addr; t->data_size = a->data_size;
            *out_addr = addr; *out_size = a->data_size; return 0;
        }
        int idx = x86_add_thunk(c, dll, name, a, 1);
        *out_addr = c->thunk_base + (uint32_t)idx * 8; *out_size = 0; return 0;
        }
    }
    /* unresolved function */
    int idx = x86_add_thunk(c, dll, name, NULL, 0);
    *out_addr = c->thunk_base + (uint32_t)idx * 8; *out_size = 0;
    return 1;
}

void winenv_finalize_data(WinEnv *e) {
    X86Cpu *c = e->cpu; X86Mem *m = e->mem;
    for (uint32_t i = 0; i < c->thunk_count; i++) {
        X86Thunk *t = &c->thunks[i];
        if (t->kind != 2) continue;
        const char *n = t->name; uint32_t a = t->data_addr;
        if (ci_eq(n, "__argv")) { x86mem_write(m, a, &e->argv_arr, 4); e->argv_var = a; }
        else if (ci_eq(n, "_acmdln")) { x86mem_write(m, a, &e->cmdline_a, 4); e->acmdln_var = a; }
        else if (ci_eq(n, "__initenv")) { x86mem_write(m, a, &e->envp_arr, 4); e->initenv_var = a; }
        else if (ci_eq(n, "_fmode")) { uint32_t z = 0; x86mem_write(m, a, &z, 4); e->fmode_var = a; }
        else if (ci_eq(n, "_commode")) { uint32_t z = 0; x86mem_write(m, a, &z, 4); }
        else if (ci_eq(n, "__mb_cur_max")) { uint32_t z = 1; x86mem_write(m, a, &z, 4); }
        else if (ci_eq(n, "__argc")) { uint32_t z = (uint32_t)e->argc; x86mem_write(m, a, &z, 4); }
        else if (ci_eq(n, "_environ")) { x86mem_write(m, a, &e->envp_arr, 4); }
        else if (ci_eq(n, "_winmajor")) { uint32_t z = 6; x86mem_write(m, a, &z, 4); }
        else if (ci_eq(n, "_winminor")) { uint32_t z = 1; x86mem_write(m, a, &z, 4); }
        else if (ci_eq(n, "_winver")) { uint32_t z = 0x0106; x86mem_write(m, a, &z, 4); }
        else if (ci_eq(n, "_osver")) { uint32_t z = 0x0160; x86mem_write(m, a, &z, 4); }
        else if (ci_eq(n, "_wcmdln")) { x86mem_write(m, a, &e->cmdline_w, 4); }
        else if (ci_eq(n, "__winitenv")) { x86mem_write(m, a, &e->envp_arr, 4); }
        else if (ci_eq(n, "_daylight")) { uint32_t z = 0; x86mem_write(m, a, &z, 4); e->daylight_var = a; }
        else if (ci_eq(n, "_iob") || ci_eq(n, "_iobuf")) {
            e->iob_addr = a; memset(x86mem_ptr(m, a), 0, 96);
            for (int s = 0; s < 3; s++) { GuestFile g; memset(&g, 0, sizeof(g)); g.magic = 0x4746494Cu; g.slot = s; x86mem_write(m, a + (uint32_t)s * 32, &g, sizeof(g)); }
        }
    }
}
