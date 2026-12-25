/* win32_api_table.c — name lookup across kernel32/crt tables. C99. */
#include "vgemu/compat/win32_env.h"
#include <string.h>
#include <ctype.h>
static int cieq(const char *a, const char *b) { while (*a && *b) { if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0; a++; b++; } return *a == 0 && *b == 0; }
const X86Api *vg_api_lookup(const char *family, const char *name) {
    const X86Api *arrs[2] = { vg_kernel_apis, vg_crt_apis }; int ns[2] = { vg_kernel_api_count, vg_crt_api_count };
    for (int k = 0; k < 2; k++) for (int i = 0; i < ns[k]; i++) { const X86Api *a = &arrs[k][i]; if (cieq(a->dll, family) && cieq(a->name, name)) return a; }
    return 0;
}
