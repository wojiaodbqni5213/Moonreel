/* win32_crt.c — msvcrt.dll shims (cdecl) for the IA-32 compat prototype. C99. */
#include "vgemu/compat/x86_32.h"
#include "vgemu/compat/win32_env.h"
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
extern long _timezone;
extern void _tzset(void);
static long _vg_host_timezone;
static void _vg_tzinit(void) __attribute__((constructor));
static void _vg_tzinit(void) { _tzset(); _vg_host_timezone = _timezone; }
#else
/* POSIX / iOS host: MSVCRT-only names used by win32_crt_b.inc map onto standard C / POSIX calls. */
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#define _fseeki64 fseeko
#define _ftelli64 ftello
#define _stat64 stat
#define _stat stat
#endif

#include <sys/stat.h>
#include "win32_crt_a.inc"
#include "win32_crt_b.inc"
#include "win32_crt_c.inc"
#include "win32_crt_d.inc"
#include "win32_crt_e.inc"
#include "win32_crt_table.inc"
