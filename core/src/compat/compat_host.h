/* compat_host.h — host OS portability layer for the Win32 guest runtime (non-Windows hosts: iOS/Darwin, Linux).
 * The win32_kernel_*.inc shims call a handful of Win32 time functions as *host* services; on Windows they
 * come from <windows.h>. On other hosts this header supplies layout-compatible types (SYSTEMTIME 16 B,
 * FILETIME 8 B, TIME_ZONE_INFORMATION 172 B) and inline implementations built on POSIX time APIs.
 * Original project code (compat-runtime-dev, R10). No third-party code.
 */
#ifndef VG_COMPAT_HOST_H
#define VG_COMPAT_HOST_H
#ifndef _WIN32
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <sys/time.h>

typedef uint32_t DWORD;
typedef uint16_t WORD;
typedef int32_t LONG;
typedef uint16_t WCHAR;

typedef struct {
    WORD wYear, wMonth, wDayOfWeek, wDay, wHour, wMinute, wSecond, wMilliseconds;
} SYSTEMTIME;

typedef struct {
    DWORD dwLowDateTime;
    DWORD dwHighDateTime;
} FILETIME;

typedef struct {
    LONG Bias;
    WCHAR StandardName[32];
    SYSTEMTIME StandardDate;
    LONG StandardBias;
    WCHAR DaylightName[32];
    SYSTEMTIME DaylightDate;
    LONG DaylightBias;
} TIME_ZONE_INFORMATION;

#define TIME_ZONE_ID_INVALID 0xFFFFFFFFu
#define TIME_ZONE_ID_UNKNOWN 0u
#define TIME_ZONE_ID_STANDARD 1u
#define TIME_ZONE_ID_DAYLIGHT 2u

/* Howard Hinnant's civil calendar helpers (public-domain algorithm), 64-bit safe. */
static inline int64_t vg_days_from_civil(int y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153u * (m + (m > 2 ? (unsigned)-3 : 9u)) + 2u) / 5u + d - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097 + (int64_t)doe - 719468;
}
static inline void vg_civil_from_days(int64_t z, int *y, unsigned *m, unsigned *d) {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = (unsigned)(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    const int64_t yy = (int64_t)yoe + era * 400;
    const unsigned doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    const unsigned mp = (5u * doy + 2u) / 153u;
    const unsigned dd = doy - (153u * mp + 2u) / 5u + 1u;
    const unsigned mm = mp < 10 ? mp + 3u : mp - 9u;
    *y = (int)(yy + (mm <= 2));
    *m = mm;
    *d = dd;
}

static inline void vg_systemtime_to_tm(const SYSTEMTIME *st, struct tm *tm) {
    tm->tm_year = (int)st->wYear - 1900;
    tm->tm_mon = (int)st->wMonth - 1;
    tm->tm_mday = (int)st->wDay;
    tm->tm_hour = (int)st->wHour;
    tm->tm_min = (int)st->wMinute;
    tm->tm_sec = (int)st->wSecond;
    tm->tm_isdst = -1;
}
static inline void vg_tm_to_systemtime(const struct tm *tm, int ms, SYSTEMTIME *st) {
    st->wYear = (WORD)(tm->tm_year + 1900);
    st->wMonth = (WORD)(tm->tm_mon + 1);
    st->wDayOfWeek = (WORD)tm->tm_wday;
    st->wDay = (WORD)tm->tm_mday;
    st->wHour = (WORD)tm->tm_hour;
    st->wMinute = (WORD)tm->tm_min;
    st->wSecond = (WORD)tm->tm_sec;
    st->wMilliseconds = (WORD)ms;
}

static inline void GetSystemTime(SYSTEMTIME *st) {
    time_t t = time(NULL);
    struct tm g;
    gmtime_r(&t, &g);
    vg_tm_to_systemtime(&g, 0, st);
}
static inline void GetLocalTime(SYSTEMTIME *st) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    struct tm l;
    localtime_r(&tv.tv_sec, &l);
    vg_tm_to_systemtime(&l, (int)(tv.tv_usec / 1000), st);
}
static inline void GetSystemTimeAsFileTime(FILETIME *ft) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    /* 100ns ticks since 1601-01-01 */
    uint64_t v = ((uint64_t)tv.tv_sec + 11644473600ull) * 10000000ull + (uint64_t)tv.tv_usec * 10ull;
    ft->dwLowDateTime = (DWORD)v;
    ft->dwHighDateTime = (DWORD)(v >> 32);
}
static inline int SystemTimeToFileTime(const SYSTEMTIME *st, FILETIME *ft) {
    if (st->wYear < 1601 || st->wMonth < 1 || st->wMonth > 12 || st->wDay < 1 || st->wDay > 31) return 0;
    int64_t days = vg_days_from_civil((int)st->wYear, (unsigned)st->wMonth, (unsigned)st->wDay) - vg_days_from_civil(1601, 1, 1);
    int64_t secs = days * 86400 + (int64_t)st->wHour * 3600 + (int64_t)st->wMinute * 60 + (int64_t)st->wSecond;
    if (secs < 0) return 0;
    uint64_t v = (uint64_t)secs * 10000000ull + (uint64_t)st->wMilliseconds * 10000ull;
    ft->dwLowDateTime = (DWORD)v;
    ft->dwHighDateTime = (DWORD)(v >> 32);
    return 1;
}
static inline int FileTimeToSystemTime(const FILETIME *ft, SYSTEMTIME *st) {
    uint64_t v = ((uint64_t)ft->dwHighDateTime << 32) | ft->dwLowDateTime;
    int64_t secs = (int64_t)(v / 10000000ull);
    int ms = (int)((v % 10000000ull) / 10000ull);
    int64_t days = secs / 86400;
    int64_t rem = secs % 86400;
    int y; unsigned m, d;
    vg_civil_from_days(days + vg_days_from_civil(1601, 1, 1), &y, &m, &d);
    st->wYear = (WORD)y; st->wMonth = (WORD)m; st->wDay = (WORD)d;
    st->wDayOfWeek = (WORD)((days + 1) % 7); /* 1601-01-01 was Monday */
    st->wHour = (WORD)(rem / 3600); st->wMinute = (WORD)((rem / 60) % 60); st->wSecond = (WORD)(rem % 60);
    st->wMilliseconds = (WORD)ms;
    return 1;
}
static inline DWORD GetTimeZoneInformation(TIME_ZONE_INFORMATION *tzi) {
    memset(tzi, 0, sizeof(*tzi));
    struct timeval tv;
    gettimeofday(&tv, NULL);
    struct tm l, g;
    localtime_r(&tv.tv_sec, &l);
    gmtime_r(&tv.tv_sec, &g);
    int offset_min = (int)((l.tm_hour - g.tm_hour) * 60 + (l.tm_min - g.tm_min));
    if (offset_min > 720) offset_min -= 1440;
    if (offset_min < -720) offset_min += 1440;
    tzi->Bias = -(LONG)offset_min; /* minutes west of UTC, like Win32 */
    return l.tm_isdst > 0 ? TIME_ZONE_ID_DAYLIGHT : (l.tm_isdst == 0 ? TIME_ZONE_ID_STANDARD : TIME_ZONE_ID_UNKNOWN);
}
#endif /* !_WIN32 */
#endif /* VG_COMPAT_HOST_H */
