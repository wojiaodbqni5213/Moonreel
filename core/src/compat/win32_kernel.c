/* win32_kernel.c — Win32 API shims (kernel32/ntdll/user32/gdi32/advapi32/ws2_32) for IA-32 prototype. C99.
 * Host-specific calls (VirtualAlloc/QueryPerformanceCounter/system time) are isolated here; an iOS port
 * replaces them with mmap/mach_absolute_time/gettimeofday (see REPORT_c1). */
#include "vgemu/compat/win32_env.h"
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <time.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <strings.h>
#include "compat_host.h"
#endif

#define ARG(i) x86_rd32(c, c->r[4] + 4u * (uint32_t)(i))
#define RET(v) do { c->r[0] = (uint32_t)(v); return 0; } while (0)
static WinEnv *kenv(X86Cpu *c) { return ENV(c); }

#include "vgemu/compat/gfx_bridge.h"
#include "vgemu/compat/media_bridge.h"
#include "win32_kernel_a.inc"
#include "win32_kernel_b.inc"
#include "win32_kernel_c.inc"
#include "win32_kernel_d.inc"
#include "win32_kernel_e.inc"
#include "win32_kernel_table.inc"
