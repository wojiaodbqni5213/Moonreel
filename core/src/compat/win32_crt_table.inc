/* win32_crt_table.inc — msvcrt.dll name table (cdecl + data exports) */
#define CA(name, fn) { "msvcrt", name, fn, 0, 2, 0, 0 }
#define DA(name, sz) { "msvcrt", name, NULL, 0, 3, sz, 0 }
const X86Api vg_crt_apis[] = {
    CA("printf", c_printf), CA("fprintf", c_fprintf), CA("vfprintf", c_vfprintf), CA("vprintf", c_vprintf), CA("sprintf", c_sprintf), CA("_vsnprintf", c_vsnprintf),
    CA("puts", c_puts), CA("fputs", c_fputs), CA("fputc", c_fputc), CA("putc", c_putc), CA("perror", c_perror), CA("fgetc", c_fgetc), CA("fgets", c_fgets),
    CA("fopen", c_fopen), CA("fclose", c_fclose), CA("fread", c_fread), CA("fwrite", c_fwrite), CA("fflush", c_fflush), CA("feof", c_feof), CA("ferror", c_ferror), CA("rewind", c_rewind),
    CA("_fileno", c_fileno), CA("_fdopen", c_fdopen), CA("_get_osfhandle", c_get_osfhandle), CA("_open_osfhandle", c_open_osfhandle),
    CA("_write", c_write), CA("_read", c_read), CA("_close", c_close), CA("_lseeki64", c_lseeki64), CA("_fstat64", c_fstat64), CA("_access", c_access), CA("_popen", c_popen), CA("_pclose", c_pclose),
    CA("exit", c_exit), CA("_exit", c__exit), CA("abort", c_abort), CA("_cexit", c__cexit), CA("_amsg_exit", c__amsg_exit), CA("_initterm", c__initterm),
    CA("_onexit", c__onexit), CA("atexit", c_atexit), CA("__dllonexit", c___dllonexit), CA("__getmainargs", c___getmainargs), CA("__set_app_type", c___set_app_type), CA("__setusermatherr", c___setusermatherr),
    CA("__lconv_init", c___lconv_init), CA("_tzset", c__tzset), CA("_errno", c__errno_fn), CA("_gmtime64", c__gmtime64), CA("gmtime", c_gmtime), CA("_time64", c__time64), CA("strftime", c_strftime),
    CA("setlocale", c_setlocale), CA("getenv", c_getenv), CA("system", c_system), CA("signal", c_signal), CA("setvbuf", c_setvbuf), CA("_lock", c__lock), CA("_unlock", c__unlock),
    CA("malloc", c_malloc), CA("calloc", c_calloc), CA("realloc", c_realloc), CA("free", c_free),
    CA("memcpy", c_memcpy), CA("memmove", c_memmove), CA("memset", c_memset), CA("memcmp", c_memcmp), CA("memchr", c_memchr),
    CA("strlen", c_strlen), CA("strcpy", c_strcpy), CA("strncpy", c_strncpy), CA("strcat", c_strcat), CA("strncat", c_strcat), CA("strcmp", c_strcmp), CA("strncmp", c_strncmp),
    CA("_strnicmp", c__strnicmp), CA("_stricmp", c__stricmp), CA("strchr", c_strchr), CA("strrchr", c_strrchr), CA("strstr", c_strstr), CA("_strdup", c__strdup), CA("strdup", c_strdup),
    CA("strerror", c_strerror), CA("atoi", c_atoi), CA("atol", c_atol), CA("strtol", c_strtol), CA("strtoul", c_strtoul),
    CA("isalnum", c_isalnum), CA("isalpha", c_isalpha), CA("isdigit", c_isdigit), CA("isxdigit", c_isxdigit), CA("isspace", c_isspace), CA("islower", c_islower), CA("isupper", c_isupper), CA("tolower", c_tolower), CA("toupper", c_toupper),
    CA("ceil", c_ceil), CA("floor", c_floor), CA("mbstowcs", c_mbstowcs), CA("wcstombs", c_wcstombs),
    CA("fseek", c_fseek), CA("ftell", c_ftell), CA("fseeko", c_fseeko), CA("ftello", c_ftello),
    /* ---- R11: msvcrt extensions (win32_crt_e.inc) ---- */
    CA("snprintf", c_snprintf), CA("_snprintf", c_snprintf), CA("sscanf", c_sscanf), CA("_stscanf", c_sscanf),
    CA("strnlen", c_strnlen), CA("strspn", c_strspn), CA("strcspn", c_strcspn), CA("strpbrk", c_strpbrk), CA("strtok", c_strtok),
    CA("_strlwr", c_strlwr), CA("_strupr", c_strupr), CA("_strrev", c_strrev), CA("isprint", c_isprint), CA("ispunct", c_ispunct), CA("iscntrl", c_iscntrl), CA("isgraph", c_isgraph),
    CA("strcpy_s", c_strcpy_s), CA("strncpy_s", c_strncpy_s), CA("strcat_s", c_strcat_s), CA("memcpy_s", c_memcpy_s), CA("fopen_s", c_fopen_s),
    CA("atof", c_atof), CA("strtod", c_strtod), CA("_atoi64", c_atoi64), CA("_strtoi64", c_strtoi64), CA("_strtoui64", c_strtoui64),
    CA("_itoa", c_itoa), CA("_ultoa", c_ultoa), CA("_itow", c_itow), CA("_ultow", c_ultow), CA("_i64toa", c_i64toa), CA("_i64tow", c_i64tow),
    CA("wcslen", c_wcslen), CA("wcscpy", c_wcscpy), CA("wcsncpy", c_wcsncpy), CA("wcscat", c_wcscat), CA("wcscmp", c_wcscmp), CA("wcsncmp", c_wcsncmp),
    CA("_wcsicmp", c__wcsicmp), CA("wcsstr", c_wcsstr), CA("wcschr", c_wcschr), CA("_wcsdup", c__wcsdup),
    CA("rand", c_rand), CA("srand", c_srand), CA("time", c_time), CA("localtime", c_localtime), CA("_localtime64", c__localtime64), CA("clock", c_clock), CA("difftime", c_difftime),
    CA("qsort", c_qsort), CA("bsearch", c_bsearch),
    CA("ungetc", c_ungetc), CA("clearerr", c_clearerr), CA("freopen", c_freopen), CA("remove", c_remove), CA("rename", c_rename), CA("_unlink", c_unlink), CA("_mkdir", c_mkdir), CA("_rmdir", c_rmdir), CA("_chmod", c_chmod), CA("_flushall", c_flushall), CA("fgetpos", c_fgetpos), CA("fsetpos", c_fsetpos), CA("tmpfile", c_tmpfile), CA("tmpnam", c_tmpnam),
    CA("fabs", c_fabs), CA("sqrt", c_sqrt), CA("pow", c_pow), CA("sin", c_sin), CA("cos", c_cos), CA("tan", c_tan), CA("atan2", c_atan2), CA("fmod", c_fmod), CA("exp", c_exp), CA("log", c_log),
    DA("__argv", 4), DA("__argc", 4), DA("__initenv", 4), DA("__winitenv", 4), DA("_acmdln", 4), DA("_wcmdln", 4), DA("_daylight", 4), DA("_fmode", 4), DA("_commode", 4), DA("_iob", 96), DA("__mb_cur_max", 4), DA("_environ", 4), DA("_winmajor", 4), DA("_winminor", 4), DA("_osver", 4), DA("_winver", 4), CA("__p__fmode", c___p__fmode),
};
const int vg_crt_api_count = (int)(sizeof(vg_crt_apis) / sizeof(vg_crt_apis[0]));
