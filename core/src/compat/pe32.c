/* pe32.c — PE32/PE32+ parser, image mapper, relocations, import binding. C99. */
#include "vgemu/compat/pe32.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#ifdef _WIN32
#define VG_FSEEK64 _fseeki64
#define VG_FTELL64 _ftelli64
#else
#define VG_FSEEK64 fseeko  /* POSIX/iOS: 64-bit offsets are native */
#define VG_FTELL64 ftello
#endif

static uint16_t rd16f(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t rd32f(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint16_t rgu16(const uint8_t *b, uint32_t off, uint32_t lim) { uint16_t v = 0; if (off + 2 <= lim) memcpy(&v, b + off, 2); return v; }
static uint32_t rgu32(const uint8_t *b, uint32_t off, uint32_t lim) { uint32_t v = 0; if (off + 4 <= lim) memcpy(&v, b + off, 4); return v; }

static double entropy_calc(const uint8_t *p, uint32_t n) {
    if (!n) return 0.0;
    uint32_t cnt[256]; memset(cnt, 0, sizeof(cnt));
    uint32_t lim = n > (1u << 20) ? (1u << 20) : n;
    for (uint32_t i = 0; i < lim; i++) cnt[p[i]]++;
    double e = 0.0;
    for (int i = 0; i < 256; i++) if (cnt[i]) { double q = (double)cnt[i] / (double)lim; e -= q * log2(q); }
    return e;
}

const char *pe32_arch_name(const Pe32Info *info) {
    if (info->machine == 0x14c) return "x86 (i386)";
    if (info->machine == 0x8664) return "x86-64";
    if (info->machine == 0xaa64) return "arm64";
    return "unknown";
}

static int name_contains_ci(const char *hay, const char *needle) {
    size_t nl = strlen(needle); size_t hl = strlen(hay);
    if (nl > hl) return 0;
    for (size_t i = 0; i + nl <= hl; i++) {
        size_t j = 0; for (; j < nl; j++) { char a = hay[i + j], b = needle[j]; if (a >= 'A' && a <= 'Z') a = (char)(a + 32); if (b >= 'A' && b <= 'Z') b = (char)(b + 32); if (a != b) break; }
        if (j == nl) return 1;
    }
    return 0;
}

int pe32_parse_file(const char *path, Pe32Info *info, char *err, size_t errcap) {
    memset(info, 0, sizeof(*info));
    snprintf(info->path, sizeof(info->path), "%s", path);
    FILE *f = fopen(path, "rb");
    if (!f) { if (err) snprintf(err, errcap, "cannot open file"); return -1; }
    VG_FSEEK64(f, 0, SEEK_END); int64_t fsz = (int64_t)VG_FTELL64(f); VG_FSEEK64(f, 0, SEEK_SET);
    if (fsz < 0x100 || fsz > (int64_t)512 * 1024 * 1024) { fclose(f); if (err) snprintf(err, errcap, "bad file size"); return -1; }
    info->file_size = (uint32_t)fsz;
    uint8_t *buf = (uint8_t *)malloc((size_t)fsz);
    if (!buf) { fclose(f); if (err) snprintf(err, errcap, "oom"); return -1; }
    if (fread(buf, 1, (size_t)fsz, f) != (size_t)fsz) { fclose(f); free(buf); if (err) snprintf(err, errcap, "short read"); return -1; }
    fclose(f);
    uint32_t lim = info->file_size;
    if (buf[0] != 'M' || buf[1] != 'Z') { if (err) snprintf(err, errcap, "not MZ"); free(buf); return -1; }
    uint32_t pe = rgu32(buf, 0x3c, lim);
    if (pe + 24 > lim || memcmp(buf + pe, "PE\0\0", 4) != 0) { if (err) snprintf(err, errcap, "no PE signature"); free(buf); return -1; }
    uint32_t cf = pe + 4;
    info->machine = rgu16(buf, cf + 0, lim);
    info->num_sections = rgu16(buf, cf + 2, lim);
    info->timestamp = rgu32(buf, cf + 4, lim);
    uint16_t size_opt = rgu16(buf, cf + 16, lim);
    info->characteristics = rgu16(buf, cf + 18, lim);
    info->is_dll = (info->characteristics & 0x2000) != 0;
    uint32_t opt = cf + 20;
    if (opt + 96 > lim) { free(buf); if (err) snprintf(err, errcap, "truncated optional header"); return -1; }
    info->magic = rgu16(buf, opt, lim);
    if (info->magic == 0x10b) { info->is_pe32plus = 0; info->bits = 32; }
    else if (info->magic == 0x20b) { info->is_pe32plus = 1; info->bits = 64; }
    else { free(buf); if (err) snprintf(err, errcap, "bad optional magic 0x%x", info->magic); return -1; }
    info->linker_major = (uint8_t)buf[opt + 2]; info->linker_minor = (uint8_t)buf[opt + 3];
    info->entry_rva = rgu32(buf, opt + 16, lim);
    info->image_base = info->is_pe32plus ? rgu32(buf, opt + 24, lim) : rgu32(buf, opt + 28, lim);
    info->size_of_code = rgu32(buf, opt + 4, lim);
    info->size_of_image = rgu32(buf, opt + 56, lim);
    info->size_of_headers = rgu32(buf, opt + 60, lim);
    info->subsystem = rgu16(buf, opt + 68, lim);
    info->dll_chars = rgu16(buf, opt + 70, lim);
    uint32_t ndirs = rgu32(buf, opt + (info->is_pe32plus ? 108 : 92), lim);
    if (ndirs > 16) ndirs = 16;
    uint32_t dd = opt + (info->is_pe32plus ? 112 : 96);
    for (uint32_t i = 0; i < ndirs; i++) { info->dirs[i].rva = rgu32(buf, dd + i * 8, lim); info->dirs[i].size = rgu32(buf, dd + i * 8 + 4, lim); }
    info->has_reloc = info->dirs[5].rva != 0 && info->dirs[5].size != 0;
    info->has_tls = info->dirs[9].rva != 0;
    info->has_com = info->dirs[14].rva != 0;
    info->has_resources = info->dirs[2].rva != 0;
    /* sections */
    uint32_t sh = opt + size_opt;
    info->nsections = info->num_sections > 32 ? 32 : info->num_sections;
    for (int i = 0; i < info->nsections; i++) {
        uint32_t o = sh + (uint32_t)i * 40;
        if (o + 40 > lim) break;
        Pe32Section *s = &info->sec[i];
        memcpy(s->name, buf + o, 8); s->name[8] = 0;
        for (int k = 0; k < 8; k++) if (s->name[k] && (unsigned char)s->name[k] < 0x20) s->name[k] = '?';
        s->vsize = rgu32(buf, o + 8, lim); s->rva = rgu32(buf, o + 12, lim);
        s->raw_size = rgu32(buf, o + 16, lim); s->raw_ptr = rgu32(buf, o + 20, lim);
        s->chars = rgu32(buf, o + 36, lim);
        if (s->raw_size && s->raw_ptr + s->raw_size <= lim) s->entropy = entropy_calc(buf + s->raw_ptr, s->raw_size);
        else s->entropy = 0.0;
    }
    /* imports (RVA -> file offset via section table) */
    {
        #define RVA2OFF(rv, out) do { uint32_t _r = (rv); int _ok = 0; if (_r < info->size_of_headers && _r < lim) { (out) = _r; _ok = 1; } else for (int _i = 0; _i < info->nsections; _i++) { uint32_t _vsz = info->sec[_i].vsize ? info->sec[_i].vsize : info->sec[_i].raw_size; if (_r >= info->sec[_i].rva && _r < info->sec[_i].rva + _vsz) { (out) = info->sec[_i].raw_ptr + (_r - info->sec[_i].rva); _ok = 1; break; } } (void)_ok; } while (0)
        uint32_t ioff = 0, irva = info->dirs[1].rva, isz = info->dirs[1].size;
        RVA2OFF(irva, ioff);
        if (irva && isz && ioff < lim) {
            for (int d = 0; d < 32; d++) {
                uint32_t o = ioff + (uint32_t)d * 20;
                if (o + 20 > lim) break;
                uint32_t oft = rgu32(buf, o, lim), name_rva = rgu32(buf, o + 12, lim), ft = rgu32(buf, o + 16, lim);
                if (!oft && !name_rva && !ft) break;
                uint32_t noff = 0; RVA2OFF(name_rva, noff);
                if (noff >= lim) break;
                char dn[64] = {0}; for (int k = 0; k < 63 && noff + k < lim && buf[noff + k]; k++) dn[k] = (char)buf[noff + k];
                snprintf(info->import_dlls[info->import_dll_count], 64, "%s", dn);
                info->import_dll_count++;
                uint32_t th_rva = oft ? oft : ft, th = 0; RVA2OFF(th_rva, th);
                if (!th_rva || th >= lim) continue;
                for (int t = 0; t < 4096 && info->import_func_count < 1024; t++) {
                    uint32_t tv = rgu32(buf, th + (uint32_t)t * 4, lim);
                    if (!tv) break;
                    char fn[80];
                    if (info->is_pe32plus) { uint64_t tv64 = (uint64_t)tv | ((uint64_t)rgu32(buf, th + (uint32_t)t * 4 + 4, lim) << 32); if (tv64 >> 63) { snprintf(fn, sizeof(fn), "#%llu", (unsigned long long)(tv64 & 0xffff)); } else { uint32_t no = 0; RVA2OFF((uint32_t)tv64, no); if (no + 2 < lim) { int k = 0; for (; k < 79 && no + 2 + k < lim && buf[no + 2 + k]; k++) fn[k] = (char)buf[no + 2 + k]; fn[k] = 0; } else fn[0] = 0; } }
                    else if (tv & 0x80000000u) snprintf(fn, sizeof(fn), "#%u", tv & 0xffffu);
                    else { uint32_t no = 0; RVA2OFF(tv, no); if (no + 2 < lim) { int k = 0; for (; k < 79 && no + 2 + k < lim && buf[no + 2 + k]; k++) fn[k] = (char)buf[no + 2 + k]; fn[k] = 0; } else fn[0] = 0; }
                    if (fn[0]) { snprintf(info->import_names[info->import_func_count], 80, "%s!%s", dn, fn); info->import_func_count++; }
                }
            }
        }
        #undef RVA2OFF
    }
    pe32_classify_protection(info);
    free(buf);
    return 0;
}

int pe32_classify_protection(Pe32Info *info) {
    int upx = 0, vmp = 0, enigma = 0, mpress = 0, adata = 0, blank = 0;
    for (int i = 0; i < info->nsections; i++) {
        const char *n = info->sec[i].name;
        if (name_contains_ci(n, "UPX0") || name_contains_ci(n, "UPX1")) upx++;
        if (name_contains_ci(n, ".vmp")) vmp++;
        if (name_contains_ci(n, ".enigma")) enigma++;
        if (name_contains_ci(n, ".mpress")) mpress++;
        if (name_contains_ci(n, ".adata")) adata++;
        if (!n[0]) blank++;
    }
    info->is_protected = 0; info->packer[0] = 0;
    if (vmp) { info->is_protected = 1; snprintf(info->packer, sizeof(info->packer), "VMProtect"); }
    else if (enigma) { info->is_protected = 1; snprintf(info->packer, sizeof(info->packer), "Enigma"); }
    else if (mpress) { info->is_protected = 1; snprintf(info->packer, sizeof(info->packer), "MPRESS"); }
    else if (upx) { info->is_protected = 1; snprintf(info->packer, sizeof(info->packer), "UPX"); }
    else if (adata) { info->is_protected = 1; snprintf(info->packer, sizeof(info->packer), ".adata(Enigma marker?)"); }
    else if (blank >= 3) { info->is_protected = 1; snprintf(info->packer, sizeof(info->packer), "heuristic(blank sections)"); }
    return info->is_protected;
}

void pe32_print_info(const Pe32Info *x) {
    printf("file: %s\n", x->path);
    printf("size: %u bytes\n", x->file_size);
    printf("machine: 0x%04x (%s)  magic: 0x%x (%s)  bits: %d\n", x->machine, pe32_arch_name(x), x->magic, x->is_pe32plus ? "PE32+" : "PE32", x->bits);
    printf("linker: %u.%u  timestamp: 0x%08x  characteristics: 0x%04x (%s)\n", x->linker_major, x->linker_minor, x->timestamp, x->characteristics, x->is_dll ? "DLL" : "EXE");
    printf("image_base: 0x%08x  entry_rva: 0x%x  size_of_image: 0x%x  subsystem: %u (%s)\n", x->image_base, x->entry_rva, x->size_of_image, x->subsystem, x->subsystem == 2 ? "GUI" : x->subsystem == 3 ? "CUI" : "other");
    printf("dirs: import=0x%x/0x%x reloc=0x%x/0x%x tls=0x%x/0x%x resource=0x%x/0x%x clr=%s\n", x->dirs[1].rva, x->dirs[1].size, x->dirs[5].rva, x->dirs[5].size, x->dirs[9].rva, x->dirs[9].size, x->dirs[2].rva, x->dirs[2].size, x->has_com ? "yes" : "no");
    printf("sections: %d\n", x->nsections);
    for (int i = 0; i < x->nsections; i++) { const Pe32Section *s = &x->sec[i];
        printf("  %-8s rva=0x%06x vsize=0x%07x raw=0x%06x@0x%06x chars=0x%08x entropy=%.3f%s\n", s->name, s->rva, s->vsize, s->raw_size, s->raw_ptr, s->chars, s->entropy, (s->chars & 0x20000000) ? " X" : ""); }
    printf("protected: %s%s%s\n", x->is_protected ? "yes" : "no", x->is_protected ? " packer=" : "", x->is_protected ? x->packer : "");
    printf("imports: %d dlls, %d functions\n", x->import_dll_count, x->import_func_count);
    for (int i = 0; i < x->import_dll_count; i++) {
        printf("  %s:", x->import_dlls[i]); int n = 0;
        size_t dl = strlen(x->import_dlls[i]);
        for (int k = 0; k < x->import_func_count; k++) if (strncmp(x->import_names[k], x->import_dlls[i], dl) == 0 && x->import_names[k][dl] == '!') { printf(" %s", x->import_names[k] + dl + 1); n++; }
        printf("  (%d)\n", n);
    }
}
void pe32_print_stats(const Pe32Stats *st) {
    printf("imports: dlls=%d total=%d bound=%d data=%d unresolved=%d data_bytes=%d\n", st->import_dlls, st->import_total, st->import_bound, st->import_data, st->import_unresolved, st->resolved_data_bytes);
}

/* ------------------------------------------------------------------ */
/* mapping                                                             */
/* ------------------------------------------------------------------ */
int pe32_load(const char *path, X86Mem *mem, Pe32Info *info, uint32_t *load_base_inout, char *err, size_t errcap) {
    if (pe32_parse_file(path, info, err, errcap) != 0) return -1;
    if (info->is_pe32plus || info->machine != 0x14c) { if (err) snprintf(err, errcap, "not a 32-bit x86 PE (machine=0x%04x PE32+=%d)", info->machine, info->is_pe32plus); return -2; }
    if (info->is_dll) { if (err) snprintf(err, errcap, "DLL loading not supported by prototype loader (EXE only)"); return -3; }
    if (info->is_protected) { if (err) snprintf(err, errcap, "protected/packed image (%s) not executable by loader", info->packer); return -4; }
    FILE *f = fopen(path, "rb"); if (!f) { if (err) snprintf(err, errcap, "open failed"); return -1; }
    uint32_t fsz = info->file_size;
    uint8_t *file = (uint8_t *)malloc(fsz); if (!file) { fclose(f); return -1; }
    if (fread(file, 1, fsz, f) != fsz) { fclose(f); free(file); if (err) snprintf(err, errcap, "read failed"); return -1; }
    fclose(f);
    uint32_t base = *load_base_inout ? *load_base_inout : info->image_base;
    uint32_t span = (info->size_of_image + 0xFFFu) & ~0xFFFu;
    if (span == 0) span = 0x1000;
    if (x86mem_map(mem, base, span, X86_PROT_RWX) != 0) { free(file); if (err) snprintf(err, errcap, "cannot map guest image at 0x%08x", base); return -1; }
    uint32_t hdr = info->size_of_headers > fsz ? fsz : info->size_of_headers;
    if (hdr > span) hdr = span;
    x86mem_write(mem, base, file, hdr);
    for (int i = 0; i < info->nsections; i++) {
        const Pe32Section *s = &info->sec[i];
        if (!s->raw_size || s->raw_ptr >= fsz) continue;
        uint32_t n = s->raw_size; if (s->raw_ptr + n > fsz) n = fsz - s->raw_ptr;
        if (s->rva + n > span) n = (s->rva < span) ? span - s->rva : 0;
        if (n) x86mem_write(mem, base + s->rva, file + s->raw_ptr, n);
    }
    free(file);
    *load_base_inout = base;
    if (base != info->image_base) {
        int applied = 0, blocks = 0;
        if (pe32_relocate(info, mem, info->image_base, base, &applied, &blocks) != 0) { if (err) snprintf(err, errcap, "relocation failed (no .reloc for base change)"); return -5; }
    }
    return 0;
}

int pe32_relocate(const Pe32Info *info, X86Mem *mem, uint32_t old_base, uint32_t new_base, int *applied, int *blocks) {
    int na = 0, nb = 0;
    uint32_t delta = new_base - old_base;
    if (!info->has_reloc || delta == 0) { if (applied) *applied = 0; if (blocks) *blocks = 0; return 0; }
    uint32_t rva = info->dirs[5].rva, end = rva + info->dirs[5].size, cur = new_base + rva;
    while (rva + 8 <= end) {
        uint32_t page_rva = 0, blk_size = 0;
        if (x86mem_read(mem, cur, &page_rva, 4) != 0 || x86mem_read(mem, cur + 4, &blk_size, 4) != 0) break;
        if (blk_size < 8 || rva + blk_size > end) break;
        nb++;
        uint32_t n = (blk_size - 8) / 2;
        for (uint32_t i = 0; i < n; i++) {
            uint16_t e = 0; if (x86mem_read(mem, cur + 8 + i * 2, &e, 2) != 0) break;
            int type = e >> 12; uint32_t off = e & 0xFFF;
            uint32_t addr = new_base + page_rva + off;
            if (type == 3) { uint32_t v = 0; if (x86mem_read(mem, addr, &v, 4) == 0) { v += delta; x86mem_write(mem, addr, &v, 4); na++; } }
            else if (type == 10) { uint64_t v = 0; if (x86mem_read(mem, addr, &v, 8) == 0) { v += delta; x86mem_write(mem, addr, &v, 8); na++; } }
        }
        rva += blk_size; cur += blk_size;
    }
    if (applied) *applied = na; if (blocks) *blocks = nb;
    return 0;
}

int pe32_resolve_imports(const Pe32Info *info, X86Mem *mem, uint32_t load_base,
                         int (*resolve)(void *ctx, const char *dll, const char *name, uint32_t ordinal,
                                        uint32_t *out_addr, uint32_t *out_size),
                         void *ctx, Pe32Stats *stats, char *err, size_t errcap) {
    memset(stats, 0, sizeof(*stats));
    if (!info->dirs[1].rva) return 0;
    uint32_t base = load_base + info->dirs[1].rva;
    for (int d = 0; d < 64; d++) {
        uint32_t desc[5];
        if (x86mem_read(mem, base + (uint32_t)d * 20, desc, 20) != 0) break;
        if (!desc[0] && !desc[3] && !desc[4]) break;
        uint32_t oft = desc[0], name_rva = desc[3], ft = desc[4];
        char dll[64] = {0};
        x86mem_read(mem, load_base + name_rva, dll, 63);
        stats->import_dlls++;
        uint32_t th = load_base + (oft ? oft : ft);
        for (int t = 0; t < 8192; t++) {
            uint32_t tv = 0; if (x86mem_read(mem, th + (uint32_t)t * 4, &tv, 4) != 0) break;
            if (!tv) break;
            stats->import_total++;
            char fn[96] = {0}; uint32_t ord = 0; const char *nm = fn;
            if (tv & 0x80000000u) { ord = tv & 0xffffu; snprintf(fn, sizeof(fn), "#%u", ord); nm = NULL; }
            else { x86mem_read(mem, load_base + tv + 2, fn, 95); }
            uint32_t addr = 0, dsize = 0;
            int rc = resolve(ctx, dll, nm, ord, &addr, &dsize);
            if (rc < 0) { if (err) snprintf(err, errcap, "unresolved import %s!%s (hard)", dll, fn); return -1; }
            if (rc == 1) stats->import_unresolved++; else stats->import_bound++;
            if (dsize) { stats->import_data++; stats->resolved_data_bytes += (int)dsize; }
            x86mem_write(mem, load_base + ft + (uint32_t)t * 4, &addr, 4);
        }
    }
    return 0;
}
