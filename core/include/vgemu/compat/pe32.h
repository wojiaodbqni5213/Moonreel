/* pe32.h — PE32/PE32+ read-only parser, image mapper, importer for x86-32 interpreter prototype */
#ifndef VG_PE32_H
#define VG_PE32_H
#include "vgemu/compat/x86_32.h"
#include <stdint.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct Pe32Section {
    char name[9];
    uint32_t rva, vsize, raw_ptr, raw_size, chars;
    double entropy;
} Pe32Section;

typedef struct Pe32DataDir { uint32_t rva, size; } Pe32DataDir;

typedef struct Pe32Info {
    char path[512];
    uint32_t file_size;
    uint16_t machine, num_sections, characteristics, subsystem, magic, dll_chars, linker_major, linker_minor;
    uint32_t image_base, entry_rva, size_of_image, size_of_headers, size_of_code, timestamp;
    int is_dll, is_pe32plus, bits;
    int has_reloc, has_tls, has_com, has_resources;
    Pe32DataDir dirs[16];
    int nsections;
    Pe32Section sec[32];
    int is_protected;
    char packer[32];
    /* import summary */
    int import_dll_count;
    char import_dlls[32][64];
    int import_func_count;
    char import_names[1024][80];   /* "dll!name" */
    int ndelay;
} Pe32Info;

typedef struct Pe32Stats {
    int import_dlls, import_total, import_bound, import_unresolved, import_data;
    int resolved_data_bytes;
} Pe32Stats;

/* read-only parse (no mapping) */
int pe32_parse_file(const char *path, Pe32Info *info, char *err, size_t errcap);

/* map into guest memory at preferred base; returns 0 ok */
int pe32_load(const char *path, X86Mem *mem, Pe32Info *info, uint32_t *load_base_inout, char *err, size_t errcap);
/* bind imports through resolver callback; writes IAT in guest memory */
int pe32_resolve_imports(const Pe32Info *info, X86Mem *mem, uint32_t load_base,
                         int (*resolve)(void *ctx, const char *dll, const char *name, uint32_t ordinal,
                                        uint32_t *out_addr, uint32_t *out_size),
                         void *ctx, Pe32Stats *stats, char *err, size_t errcap);
/* apply base relocations (HIGHLOW / DIR64) from file bytes or mapped memory */
int pe32_relocate(const Pe32Info *info, X86Mem *mem, uint32_t old_base, uint32_t new_base, int *applied, int *blocks);

/* helpers */
const char *pe32_arch_name(const Pe32Info *info);
void pe32_print_info(const Pe32Info *info);
void pe32_print_stats(const Pe32Stats *st);
int pe32_classify_protection(Pe32Info *info);

#ifdef __cplusplus
}
#endif
#endif
