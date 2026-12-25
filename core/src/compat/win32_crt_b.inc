/* win32_crt_b.inc — msvcrt stdio / low-level fd / startup / atexit shims */
static int c_fopen(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = cenv(c); char path[512], mode[16]; x86_rd_cstr(c, CARG(0), path, sizeof(path)); x86_rd_cstr(c, CARG(1), mode, sizeof(mode));
    if (getenv("X86_TRACE_API")) fprintf(stderr, "[fopen] path=%s mode=%s\n", path, mode);
    FILE *f = fopen(path, mode); if (!f) { e->errno_value = 2; CRET(0); }
    int slot = wfile_new(e, f, path, 0); if (slot < 0) { fclose(f); CRET(0); }
    uint32_t gf = wfile_alloc_guest(e, slot);
    if (getenv("X86_TRACE_API")) fprintf(stderr, "[fopen] -> slot=%d guest=%08x\n", slot, gf);
    CRET(gf); }
static int c_fclose(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = cenv(c); int slot = -1; FILE *f = wfile_from_guest(e, CARG(0), &slot);
    if (!f) CRET(-1); if (slot >= 3) { fclose(f); e->fds[slot] = NULL; e->fd_path[slot][0] = 0; } CRET(0); }
static int c_fread(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = cenv(c); uint32_t ptr = CARG(0), sz = CARG(1), cnt = CARG(2); FILE *f = wfile_from_guest(e, CARG(3), NULL); if (!f || !sz) CRET(0);
    uint64_t total = (uint64_t)sz * cnt; if (total > (64u << 20)) total = 64u << 20;
    uint8_t *tmp = (uint8_t *)malloc((size_t)total + 1); if (!tmp) CRET(0);
    size_t got = fread(tmp, 1, (size_t)total, f); if (got) { x86mem_write(c->mem, ptr, tmp, (uint32_t)got); e->bytes_read += got; }
    if (getenv("X86_TRACE_API")) fprintf(stderr, "[fread] ptr=%08x sz=%u cnt=%u got=%u feof=%d ferr=%d\n", ptr, sz, cnt, (unsigned)got, feof(f), ferror(f));
    free(tmp); CRET((uint32_t)(got / sz)); }
static int c_fwrite(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = cenv(c); uint32_t ptr = CARG(0), sz = CARG(1), cnt = CARG(2); FILE *f = wfile_from_guest(e, CARG(3), NULL);
    if (getenv("X86_TRACE_API")) fprintf(stderr, "[fwrite-entry] ptr=%08x sz=%u cnt=%u FILE*=%08x host=%p\n", ptr, sz, cnt, CARG(3), (void*)f);
    if (!f || !sz) CRET(0);
    uint64_t total = (uint64_t)sz * cnt; if (total > (64u << 20)) total = 64u << 20;
    uint8_t *tmp = (uint8_t *)malloc((size_t)total + 1); if (!tmp) CRET(0);
    if (x86mem_read(c->mem, ptr, tmp, (uint32_t)total) != 0) { free(tmp); CRET(0); }
    size_t put = fwrite(tmp, 1, (size_t)total, f); if (f == stdout || f == stderr) fflush(f); e->bytes_written += put;
    if (getenv("X86_TRACE_API")) fprintf(stderr, "[fwrite] ptr=%08x sz=%u cnt=%u put=%u ferr=%d\n", ptr, sz, cnt, (unsigned)put, ferror(f));
    free(tmp); CRET((uint32_t)(put / sz)); }
static int c_fflush(X86Cpu *c, X86Thunk *t) { (void)t; FILE *f = wfile_from_guest(cenv(c), CARG(0), NULL); if (!f) { fflush(NULL); CRET(0); } CRET(fflush(f)); }
static int c_feof(X86Cpu *c, X86Thunk *t) { (void)t; FILE *f = wfile_from_guest(cenv(c), CARG(0), NULL); CRET(f ? (uint32_t)feof(f) : 1u); }
static int c_ferror(X86Cpu *c, X86Thunk *t) { (void)t; FILE *f = wfile_from_guest(cenv(c), CARG(0), NULL); if (getenv("X86_TRACE_API")) fprintf(stderr, "[ferror] FILE*=%08x host=%p ferr=%d\n", CARG(0), (void*)f, f ? ferror(f) : -1); CRET(f ? (uint32_t)ferror(f) : 0u); }
static int c_rewind(X86Cpu *c, X86Thunk *t) { (void)t; FILE *f = wfile_from_guest(cenv(c), CARG(0), NULL); if (f) { rewind(f); clearerr(f); } CRET(0); }
static int c_fgetc(X86Cpu *c, X86Thunk *t) { (void)t; FILE *f = wfile_from_guest(cenv(c), CARG(0), NULL); CRET(f ? (uint32_t)fgetc(f) : 0xFFFFFFFFu); }
static int c_fgets(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t buf = CARG(0); int n = (int)CARG(1); FILE *f = wfile_from_guest(cenv(c), CARG(2), NULL); if (!f || n <= 0) CRET(0);
    char tmp[65536]; if (n > (int)sizeof(tmp)) n = (int)sizeof(tmp); if (!fgets(tmp, n, f)) CRET(0); x86mem_write(c->mem, buf, tmp, (uint32_t)strlen(tmp) + 1); CRET(buf); }
static int c_fileno(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = cenv(c); int slot = -1; if (!wfile_from_guest(e, CARG(0), &slot)) CRET(0xFFFFFFFFu); CRET((uint32_t)slot); }
static int c_fdopen(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = cenv(c); int fd = (int)CARG(0); if (fd < 0 || fd >= WINENV_MAX_FILES || !e->fds[fd]) CRET(0); CRET(wfile_alloc_guest(e, fd)); }
static int c_get_osfhandle(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = cenv(c); int fd = (int)CARG(0); if (fd < 0 || fd >= WINENV_MAX_FILES || !e->fds[fd]) CRET(0xFFFFFFFFu); CRET(wfake_handle(e, fd)); }
static int c_open_osfhandle(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = cenv(c); uint32_t h = CARG(0); int slot = wslot_from_fake_handle(e, h); if (slot < 0 && h >= 3 && h < WINENV_MAX_FILES && e->fds[h]) slot = (int)h; if (slot < 0 || !e->fds[slot]) CRET(0xFFFFFFFFu); CRET((uint32_t)slot); }
static int c_write(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = cenv(c); int fd = (int)CARG(0); uint32_t buf = CARG(1), n = CARG(2); if (fd < 0 || fd >= WINENV_MAX_FILES || !e->fds[fd]) CRET(0xFFFFFFFFu);
    uint8_t *tmp = (uint8_t *)malloc(n + 1); if (!tmp) CRET(0xFFFFFFFFu); x86mem_read(c->mem, buf, tmp, n); size_t w = fwrite(tmp, 1, n, e->fds[fd]); free(tmp); e->bytes_written += w; CRET((uint32_t)w); }
static int c_read(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = cenv(c); int fd = (int)CARG(0); uint32_t buf = CARG(1), n = CARG(2); if (fd < 0 || fd >= WINENV_MAX_FILES || !e->fds[fd]) CRET(0xFFFFFFFFu);
    uint8_t *tmp = (uint8_t *)malloc(n + 1); if (!tmp) CRET(0xFFFFFFFFu); size_t got = fread(tmp, 1, n, e->fds[fd]); if (got) { x86mem_write(c->mem, buf, tmp, (uint32_t)got); e->bytes_read += got; } free(tmp); CRET((uint32_t)got); }
static int c_close(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = cenv(c); int fd = (int)CARG(0); if (fd < 3 || fd >= WINENV_MAX_FILES || !e->fds[fd]) CRET(-1); fclose(e->fds[fd]); e->fds[fd] = NULL; e->fd_path[fd][0] = 0; CRET(0); }
static int c_lseeki64(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = cenv(c); int fd = (int)CARG(0); if (fd < 0 || fd >= WINENV_MAX_FILES || !e->fds[fd]) CRET((uint32_t)-1);
    uint64_t off = 0; x86mem_read(c->mem, c->r[4] + 4u, &off, 8); int whence = (int)CARG(3); int r = _fseeki64(e->fds[fd], (int64_t)off, whence); if (r != 0) CRET((uint32_t)-1); CRET((uint32_t)_ftelli64(e->fds[fd])); }
static int c_fstat64(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = cenv(c); int fd = (int)CARG(0); uint32_t out = CARG(1); if (fd < 0 || fd >= WINENV_MAX_FILES || !e->fds[fd]) CRET(-1);
    struct _stat64 st; memset(&st, 0, sizeof(st)); if (_stat64(e->fd_path[fd], &st) != 0) { st.st_mode = 0x8180; }
    uint8_t z[64]; memset(z, 0, sizeof(z)); uint16_t mode = (uint16_t)((st.st_mode & 0xF000) ? st.st_mode : 0x8180); memcpy(z + 6, &mode, 2);
    uint64_t size = (uint64_t)st.st_size; int64_t at = (int64_t)st.st_atime, mt = (int64_t)st.st_mtime, ct = (int64_t)st.st_ctime;
    memcpy(z + 24, &size, 8); memcpy(z + 32, &at, 8); memcpy(z + 40, &mt, 8); memcpy(z + 48, &ct, 8);
    x86mem_write(c->mem, out, z, 64); CRET(0); }
static int c_access(X86Cpu *c, X86Thunk *t) { (void)t; char path[512]; x86_rd_cstr(c, CARG(0), path, sizeof(path)); FILE *f = fopen(path, "rb"); if (!f) CRET(0xFFFFFFFFu); fclose(f); CRET(0); }
static int c_popen(X86Cpu *c, X86Thunk *t) { (void)t; cenv(c)->errno_value = ENOSYS; CRET(0); }
static int c_pclose(X86Cpu *c, X86Thunk *t) { (void)t; CRET(-1); }
static int c_signal(X86Cpu *c, X86Thunk *t) { (void)t; CRET(0); }
static int c__lock(X86Cpu *c, X86Thunk *t) { (void)t; CRET(0); }
static int c__unlock(X86Cpu *c, X86Thunk *t) { (void)t; CRET(0); }
static int c_fseek(X86Cpu *c, X86Thunk *t) { (void)t; FILE *f = wfile_from_guest(cenv(c), CARG(0), NULL); if (!f) CRET(-1); CRET(fseek(f, (long)CARG(1), (int)CARG(2))); }
static int c_ftell(X86Cpu *c, X86Thunk *t) { (void)t; FILE *f = wfile_from_guest(cenv(c), CARG(0), NULL); if (!f) CRET(-1); CRET((uint32_t)ftell(f)); }
static int c_fseeko(X86Cpu *c, X86Thunk *t) { (void)t; FILE *f = wfile_from_guest(cenv(c), CARG(0), NULL); if (!f) CRET(-1); uint64_t off = 0; x86mem_read(c->mem, c->r[4] + 4u, &off, 8); CRET(_fseeki64(f, (int64_t)off, (int)CARG(3))); }
static int c_ftello(X86Cpu *c, X86Thunk *t) { (void)t; FILE *f = wfile_from_guest(cenv(c), CARG(0), NULL); if (!f) { c->r[0] = 0xFFFFFFFFu; c->r[2] = 0xFFFFFFFFu; return 0; } int64_t v = _ftelli64(f); c->r[0] = (uint32_t)v; c->r[2] = (uint32_t)((uint64_t)v >> 32); return 0; }
static int c_setvbuf(X86Cpu *c, X86Thunk *t) { (void)t; CRET(0); }
