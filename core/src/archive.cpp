// VGEmu core — 多格式压缩包读取（zip / rar / 7z / tar / gzip / xz）
#include "vgemu/archive.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#ifndef _WIN32
#include <sys/types.h>
#endif

#include "vgemu/fsutil.h"
#include "vgemu/zip.h"

#ifndef MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#endif
#include "../third_party/miniz.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#ifndef _UNIX
#define _UNIX
#endif
#endif

#include "../third_party/unrar/dll.hpp"

#ifdef _WIN32
// unrar 的 isnt.cpp 用 COM/WMI 检测系统版本；我们只编 DLL 接口用到的两个函数，给简单实现避免链接 COM
DWORD WinNT() { return 0x0a00; }  // WNT_W10
bool IsWindows11OrGreater() { return false; }
typedef HANDLE VG_RAR_HANDLE;
typedef LPARAM VG_RAR_LPARAM;
typedef UINT VG_RAR_UINT;
#else
// dll.hpp 在非 Windows 下把 UINT/LONG/HANDLE/LPARAM 定义成宏，会和 LZMA SDK 的 typedef 冲突：用完即撤
#undef UINT
#undef LONG
#undef HANDLE
#undef LPARAM
#undef PASCAL
#undef CALLBACK
typedef void* VG_RAR_HANDLE;
typedef long VG_RAR_LPARAM;
typedef unsigned int VG_RAR_UINT;
#endif

extern "C" {
#include "../third_party/lzma/7z.h"
#include "../third_party/lzma/7zAlloc.h"
#include "../third_party/lzma/7zCrc.h"
#include "../third_party/lzma/7zTypes.h"
#include "../third_party/lzma/Alloc.h"
#include "../third_party/lzma/Xz.h"
#include "../third_party/lzma/XzCrc64.h"
}

namespace vgemu {

namespace {

// ---------------------------------------------------------------- 基础工具

bool read_file_bytes(const std::string& path, std::vector<uint8_t>& out, size_t max_bytes = 0) {
    FILE* f = open_file_utf8(path, "rb");
    if (!f) return false;
    out.clear();
    uint8_t buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        out.insert(out.end(), buf, buf + n);
        if (max_bytes && out.size() >= max_bytes) break;
    }
    fclose(f);
    return true;
}

std::string lower_copy(const std::string& s) {
    std::string o = s;
    for (auto& c : o) c = (char)std::tolower((unsigned char)c);
    return o;
}

std::string file_ext_lower(const std::string& p) {
    size_t sl = p.find_last_of("/\\");
    std::string base = sl == std::string::npos ? p : p.substr(sl + 1);
    size_t dot = base.find_last_of('.');
    if (dot == std::string::npos) return "";
    return lower_copy(base.substr(dot + 1));
}

std::string strip_archive_ext(const std::string& p) {
    size_t sl = p.find_last_of("/\\");
    std::string base = sl == std::string::npos ? p : p.substr(sl + 1);
    std::string low = lower_copy(base);
    for (const char* ext : {".tar.gz", ".tar.xz", ".tar.bz2", ".tgz", ".txz", ".tbz2", ".zip", ".rar", ".7z", ".tar",
                            ".gz", ".xz", ".bz2"}) {
        size_t l = std::strlen(ext);
        if (low.size() > l && low.compare(low.size() - l, l, ext) == 0) return base.substr(0, base.size() - l);
    }
    size_t dot = base.find_last_of('.');
    if (dot != std::string::npos && dot > 0) return base.substr(0, dot);
    return base.empty() ? "game" : base;
}

// 写单个条目（做路径清洗、跳过垃圾文件），返回 1 写了文件 / 0 跳过 / -1 失败
int write_entry(const std::string& out_dir, const std::string& raw_name, const uint8_t* data, size_t len,
                bool is_dir, std::string* err) {
    std::string rel = sanitize_zip_relpath(raw_name);
    if (rel.empty()) return 0;
    std::string low = lower_copy(rel);
    if (low == "__macosx" || low.rfind("__macosx/", 0) == 0) return 0;
    size_t sl = low.find_last_of('/');
    std::string base = sl == std::string::npos ? low : low.substr(sl + 1);
    if (base == ".ds_store" || base == "thumbs.db" || base == "desktop.ini") return 0;
    std::string full = out_dir + "/" + rel;
    if (is_dir) {
        ensure_dir_utf8(full);
        return 0;
    }
    size_t ps = full.find_last_of('/');
    if (ps != std::string::npos && !ensure_dir_utf8(full.substr(0, ps))) {
        if (err) *err = "cannot create directory for: " + rel;
        return -1;
    }
    if (!write_file_utf8(full, data, len)) {
        if (err) *err = "cannot write file: " + full;
        return -1;
    }
    return 1;
}

// UTF-8 <-> 宽字符（Windows: UTF-16；其他平台: Unicode 码点）
std::wstring utf8_to_wide(const std::string& s) {
#ifdef _WIN32
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)(n > 0 ? n : 0), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
#else
    std::wstring w;
    size_t i = 0, n = s.size();
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        uint32_t cp;
        size_t extra;
        if (c < 0x80) { cp = c; extra = 0; }
        else if ((c & 0xE0) == 0xC0) { cp = c & 0x1Fu; extra = 1; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0Fu; extra = 2; }
        else if ((c & 0xF8) == 0xF0) { cp = c & 0x07u; extra = 3; }
        else { cp = 0xFFFDu; extra = 0; }
        ++i;
        for (size_t k = 0; k < extra && i < n; ++k, ++i) cp = (cp << 6) | ((unsigned char)s[i] & 0x3Fu);
        w.push_back((wchar_t)cp);
    }
    return w;
#endif
}

std::string wide_to_utf8(const std::wstring& w) {
#ifdef _WIN32
    if (w.empty()) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s((size_t)(n > 0 ? n : 0), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
#else
    std::string s;
    for (wchar_t wc : w) {
        uint32_t cp = (uint32_t)wc;
        if (cp < 0x80) {
            s.push_back((char)cp);
        } else if (cp < 0x800) {
            s.push_back((char)(0xC0 | (cp >> 6)));
            s.push_back((char)(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            s.push_back((char)(0xE0 | (cp >> 12)));
            s.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            s.push_back((char)(0x80 | (cp & 0x3F)));
        } else {
            s.push_back((char)(0xF0 | (cp >> 18)));
            s.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
            s.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            s.push_back((char)(0x80 | (cp & 0x3F)));
        }
    }
    return s;
#endif
}

std::string utf16le_to_utf8(const uint16_t* src, size_t len) {
    std::string s;
    for (size_t i = 0; i < len; ++i) {
        uint32_t cp = src[i];
        if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < len && src[i + 1] >= 0xDC00 && src[i + 1] < 0xE000) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (src[i + 1] - 0xDC00);
            ++i;
        }
        if (cp < 0x80) {
            s.push_back((char)cp);
        } else if (cp < 0x800) {
            s.push_back((char)(0xC0 | (cp >> 6)));
            s.push_back((char)(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            s.push_back((char)(0xE0 | (cp >> 12)));
            s.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            s.push_back((char)(0x80 | (cp & 0x3F)));
        } else {
            s.push_back((char)(0xF0 | (cp >> 18)));
            s.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
            s.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            s.push_back((char)(0x80 | (cp & 0x3F)));
        }
    }
    return s;
}

// ---------------------------------------------------------------- RAR（unrar RARDLL）

struct RarPwdCtx {
    std::wstring pwd;
    bool has_pwd = false;
};

int rar_callback(VG_RAR_UINT msg, VG_RAR_LPARAM user, VG_RAR_LPARAM p1, VG_RAR_LPARAM p2) {
    RarPwdCtx* ctx = (RarPwdCtx*)(intptr_t)user;
    switch (msg) {
        case UCM_NEEDPASSWORDW: {
            if (!ctx || !ctx->has_pwd || ctx->pwd.empty()) return -1;
            wchar_t* buf = (wchar_t*)(intptr_t)p1;
            size_t cap = (size_t)p2;
            if (!buf || cap == 0) return -1;
            size_t n = std::min(cap - 1, ctx->pwd.size());
            std::memcpy(buf, ctx->pwd.data(), n * sizeof(wchar_t));
            buf[n] = 0;
            return 0;
        }
        case UCM_NEEDPASSWORD: {
            if (!ctx || !ctx->has_pwd || ctx->pwd.empty()) return -1;
            char* buf = (char*)(intptr_t)p1;
            size_t cap = (size_t)p2;
            if (!buf || cap == 0) return -1;
            std::string p = wide_to_utf8(ctx->pwd);
            size_t n = std::min(cap - 1, p.size());
            std::memcpy(buf, p.data(), n);
            buf[n] = 0;
            return 0;
        }
        case UCM_CHANGEVOLUME:
        case UCM_CHANGEVOLUMEW: {
            // 分卷切换（RARDLL）：p1 = 下一卷文件名缓冲区（unrar 已按 .partN.rar / .rNN 规则填好），
            // p2 = 模式（RAR_VOL_ASK=0 需要提供名字 / RAR_VOL_NOTIFY=1 仅通知）。返回 0 表示接受该卷名。
            const int mode = (int)p2;
            if (mode == 0) {
                if (msg == UCM_CHANGEVOLUMEW) {
                    wchar_t* name = (wchar_t*)(intptr_t)p1;
                    if (!name || !*name) return -1;
                } else {
                    char* name = (char*)(intptr_t)p1;
                    if (!name || !*name) return -1;
                }
            }
            return 0;
        }
        case UCM_LARGEDICT:
            return 1;
        default:
            return 0;
    }
}

ArchiveStatus rar_map_error(int rc, bool had_pwd, std::string* err) {
    switch (rc) {
        case ERAR_MISSING_PASSWORD:
            if (err) *err = "RAR 需要密码";
            return had_pwd ? ArchiveStatus::BadPassword : ArchiveStatus::NeedPassword;
        case ERAR_BAD_PASSWORD:
            if (err) *err = "RAR 密码错误";
            return ArchiveStatus::BadPassword;
        case ERAR_BAD_DATA:
            if (err) *err = "RAR 数据损坏";
            return ArchiveStatus::Failed;
        case ERAR_BAD_ARCHIVE:
            if (err) *err = "不是有效的 RAR 压缩包";
            return ArchiveStatus::Failed;
        case ERAR_EOPEN:
            if (err) *err = "无法打开 RAR（分卷缺失或文件被占用）";
            return ArchiveStatus::Failed;
        case ERAR_UNKNOWN_FORMAT:
            if (err) *err = "RAR 使用了不支持的压缩算法";
            return ArchiveStatus::Unsupported;
        case ERAR_LARGE_DICT:
            if (err) *err = "RAR 字典过大";
            return ArchiveStatus::Unsupported;
        default:
            if (err) *err = "RAR 错误码 " + std::to_string(rc);
            return ArchiveStatus::Failed;
    }
}

ArchiveStatus rar_open_common(const std::string& path, const std::string& password, unsigned open_mode, VG_RAR_HANDLE& h,
                              RarPwdCtx& ctx, std::wstring& wpath, std::string* err) {
    ctx.has_pwd = !password.empty();
    ctx.pwd = utf8_to_wide(password);
    wpath = utf8_to_wide(path);
    RAROpenArchiveDataEx d;
    std::memset(&d, 0, sizeof(d));
    d.ArcName = nullptr;
    d.ArcNameW = wpath.empty() ? nullptr : &wpath[0];
    d.OpenMode = open_mode;
    d.Callback = rar_callback;
    d.UserData = (VG_RAR_LPARAM)(intptr_t)&ctx;
    h = RAROpenArchiveEx(&d);
    if (!h) return rar_map_error((int)d.OpenResult, ctx.has_pwd, err);
    return ArchiveStatus::Ok;
}

ArchiveStatus rar_probe(const std::string& path, const std::string& password, ArchiveProbe& out,
                        std::vector<std::string>* names, std::string* err) {
    VG_RAR_HANDLE h = nullptr;
    RarPwdCtx ctx;
    std::wstring wpath;
    ArchiveStatus st = rar_open_common(path, password, RAR_OM_LIST, h, ctx, wpath, err);
    if (st != ArchiveStatus::Ok) return st;
    out.format = ArchiveFormat::Rar;
    for (;;) {
        RARHeaderDataEx hd;
        std::memset(&hd, 0, sizeof(hd));
        int rc = RARReadHeaderEx(h, &hd);
        if (rc == ERAR_END_ARCHIVE) break;
        if (rc != ERAR_SUCCESS) {
            RARCloseArchive(h);
            return rar_map_error(rc, ctx.has_pwd, err);
        }
        bool is_dir = (hd.Flags & RHDF_DIRECTORY) != 0;
        std::string name = wide_to_utf8(std::wstring(hd.FileNameW));
        if (names) names->push_back(name);
        if (!is_dir) {
            uint64_t sz = (uint64_t)hd.UnpSize | ((uint64_t)hd.UnpSizeHigh << 32);
            out.total_size += sz;
            ++out.entries;
        }
        if (hd.Flags & RHDF_ENCRYPTED) out.encrypted = true;
        if (RARProcessFile(h, RAR_SKIP, nullptr, nullptr) != ERAR_SUCCESS) break;
    }
    RARCloseArchive(h);
    return ArchiveStatus::Ok;
}

ArchiveStatus rar_extract(const std::string& path, const std::string& out_dir, const std::string& password,
                          std::string* err, int* files_out) {
    VG_RAR_HANDLE h = nullptr;
    RarPwdCtx ctx;
    std::wstring wpath;
    ArchiveStatus st = rar_open_common(path, password, RAR_OM_EXTRACT, h, ctx, wpath, err);
    if (st != ArchiveStatus::Ok) return st;
    std::wstring wout = utf8_to_wide(out_dir);
    int files = 0;
    for (;;) {
        RARHeaderDataEx hd;
        std::memset(&hd, 0, sizeof(hd));
        int rc = RARReadHeaderEx(h, &hd);
        if (rc == ERAR_END_ARCHIVE) break;
        if (rc != ERAR_SUCCESS) {
            RARCloseArchive(h);
            return rar_map_error(rc, ctx.has_pwd, err);
        }
        bool is_dir = (hd.Flags & RHDF_DIRECTORY) != 0;
        std::string name = wide_to_utf8(std::wstring(hd.FileNameW));
        std::string rel = sanitize_zip_relpath(name);
        std::string low = lower_copy(rel);
        bool junk = rel.empty() || low == "__macosx" || low.rfind("__macosx/", 0) == 0;
        if (!junk) {
            size_t sl = low.find_last_of('/');
            std::string base = sl == std::string::npos ? low : low.substr(sl + 1);
            if (base == ".ds_store" || base == "thumbs.db" || base == "desktop.ini") junk = true;
        }
        if (junk) {
            rc = RARProcessFileW(h, RAR_SKIP, nullptr, nullptr);
        } else {
            rc = RARProcessFileW(h, RAR_EXTRACT, wout.empty() ? nullptr : &wout[0], nullptr);
            if (rc == ERAR_SUCCESS && !is_dir) ++files;
        }
        if (rc != ERAR_SUCCESS) {
            RARCloseArchive(h);
            return rar_map_error(rc, ctx.has_pwd, err);
        }
    }
    RARCloseArchive(h);
    if (files_out) *files_out = files;
    return ArchiveStatus::Ok;
}

// ---------------------------------------------------------------- 7z（LZMA SDK）

struct Z7Stream {
    ISeekInStream vt;
    FILE* fp;
};

SRes z7_stream_read(const ISeekInStreamPtr p, void* buf, size_t* size) {
    Z7Stream* s = (Z7Stream*)(void*)p;
    size_t got = std::fread(buf, 1, *size, s->fp);
    *size = got;
    return SZ_OK;
}

SRes z7_stream_seek(const ISeekInStreamPtr p, Int64* pos, ESzSeek origin) {
    Z7Stream* s = (Z7Stream*)(void*)p;
    int whence = origin == SZ_SEEK_SET ? SEEK_SET : (origin == SZ_SEEK_CUR ? SEEK_CUR : SEEK_END);
#ifdef _WIN32
    int r = _fseeki64(s->fp, (long long)*pos, whence);
    long long cur = _ftelli64(s->fp);
#else
    int r = fseeko(s->fp, (off_t)*pos, whence);
    off_t cur = ftello(s->fp);
#endif
    if (r != 0 || cur < 0) return SZ_ERROR_READ;
    *pos = (Int64)cur;
    return SZ_OK;
}

const ISzAlloc kZ7Alloc = {SzAlloc, SzFree};

struct SevenZip {
    FILE* fp = nullptr;
    Z7Stream st{};
    CLookToRead2 look{};
    CSzArEx db{};
    bool opened = false;
    bool open(const std::string& path, std::string* err) {
        fp = open_file_utf8(path, "rb");
        if (!fp) {
            if (err) *err = "cannot open: " + path;
            return false;
        }
        st.vt.Read = z7_stream_read;
        st.vt.Seek = z7_stream_seek;
        st.fp = fp;
        LookToRead2_CreateVTable(&look, False);
        look.buf = (Byte*)SzAlloc(nullptr, (size_t)1 << 18);
        if (!look.buf) {
            if (err) *err = "out of memory";
            return false;
        }
        look.bufSize = (size_t)1 << 18;
        look.realStream = &st.vt;
        LookToRead2_INIT(&look);
        CrcGenerateTable();
        SzArEx_Init(&db);
        SRes res = SzArEx_Open(&db, &look.vt, &kZ7Alloc, &kZ7Alloc);
        if (res != SZ_OK) {
            if (err) {
                if (res == SZ_ERROR_UNSUPPORTED)
                    *err = "7z 使用了不支持的编码（如 AES 加密）";
                else if (res == SZ_ERROR_MEM)
                    *err = "7z: 内存不足";
                else if (res == SZ_ERROR_ARCHIVE)
                    *err = "7z 文件头损坏";
                else
                    *err = "7z 打开失败（错误码 " + std::to_string((int)res) + "）";
            }
            return false;
        }
        opened = true;
        return true;
    }
    std::string name_of(UInt32 i) const {
        size_t len = SzArEx_GetFileNameUtf16(&db, i, nullptr);
        if (len == 0) return std::string();
        std::vector<UInt16> buf(len + 1, 0);
        SzArEx_GetFileNameUtf16(&db, i, buf.data());
        size_t l = 0;
        while (l < len && buf[l] != 0) ++l;
        return utf16le_to_utf8(buf.data(), l);
    }
    void close() {
        if (opened) {
            SzArEx_Free(&db, &kZ7Alloc);
            opened = false;
        }
        if (look.buf) {
            SzFree(nullptr, look.buf);
            look.buf = nullptr;
        }
        if (fp) {
            std::fclose(fp);
            fp = nullptr;
        }
    }
    ~SevenZip() { close(); }
};

ArchiveStatus sevenzip_probe(const std::string& path, ArchiveProbe& out, std::vector<std::string>* names,
                             std::string* err) {
    SevenZip z;
    if (!z.open(path, err)) {
        // 加密 7z 在 SDK 里表现为不支持的编码
        return ArchiveStatus::Failed;
    }
    out.format = ArchiveFormat::SevenZip;
    for (UInt32 i = 0; i < z.db.NumFiles; ++i) {
        bool is_dir = SzArEx_IsDir(&z.db, i) != 0;
        if (names) names->push_back(z.name_of(i));
        if (!is_dir) {
            out.total_size += SzArEx_GetFileSize(&z.db, i);
            ++out.entries;
        }
    }
    return ArchiveStatus::Ok;
}

ArchiveStatus sevenzip_extract(const std::string& path, const std::string& out_dir, std::string* err, int* files_out) {
    SevenZip z;
    if (!z.open(path, err)) return ArchiveStatus::Failed;
    UInt32 blockIndex = 0xFFFFFFFF;
    Byte* outBuffer = nullptr;
    size_t outBufferSize = 0;
    int files = 0;
    ArchiveStatus result = ArchiveStatus::Ok;
    for (UInt32 i = 0; i < z.db.NumFiles; ++i) {
        bool is_dir = SzArEx_IsDir(&z.db, i) != 0;
        std::string name = z.name_of(i);
        for (auto& c : name)
            if (c == '\\') c = '/';
        if (is_dir) {
            write_entry(out_dir, name, nullptr, 0, true, nullptr);
            continue;
        }
        size_t offset = 0, outSizeProcessed = 0;
        SRes res = SzArEx_Extract(&z.db, &z.look.vt, i, &blockIndex, &outBuffer, &outBufferSize, &offset,
                                  &outSizeProcessed, &kZ7Alloc, &kZ7Alloc);
        if (res != SZ_OK) {
            if (res == SZ_ERROR_UNSUPPORTED) {
                if (err) *err = "7z 使用了不支持的编码（如 AES 加密），暂不支持该 7z 压缩包";
                result = ArchiveStatus::Unsupported;
            } else {
                if (err) *err = "7z 解压失败（错误码 " + std::to_string((int)res) + "）: " + name;
                result = ArchiveStatus::Failed;
            }
            break;
        }
        int w = write_entry(out_dir, name, outBuffer + offset, outSizeProcessed, false, err);
        if (w < 0) {
            result = ArchiveStatus::Failed;
            break;
        }
        if (w > 0) ++files;
    }
    if (outBuffer) SzFree(nullptr, outBuffer);
    if (result == ArchiveStatus::Ok && files_out) *files_out = files;
    return result;
}

// ---------------------------------------------------------------- tar / gzip / xz

uint64_t tar_octal(const uint8_t* p, size_t n) {
    if (n && (p[0] & 0x80)) {  // GNU base-256
        uint64_t v = 0;
        for (size_t i = 1; i < n; ++i) v = (v << 8) | p[i];
        return v;
    }
    uint64_t v = 0;
    bool started = false;
    for (size_t i = 0; i < n; ++i) {
        if (p[i] == 0 || p[i] == ' ') {
            if (started) break;
            continue;
        }
        if (p[i] < '0' || p[i] > '7') break;
        started = true;
        v = v * 8 + (uint64_t)(p[i] - '0');
    }
    return v;
}

bool tar_checksum_ok(const uint8_t* h) {
    long stored = (long)tar_octal(h + 148, 8);
    long sum = 0;
    for (int i = 0; i < 512; ++i) {
        if (i >= 148 && i < 156)
            sum += ' ';
        else
            sum += (signed char)h[i];
    }
    if (sum == stored) return true;
    unsigned long usum = 0;
    for (int i = 0; i < 512; ++i) usum += (i >= 148 && i < 156) ? ' ' : h[i];
    return (long)usum == stored;
}

bool tar_is_tar(const uint8_t* data, size_t n) {
    if (n < 512) return false;
    if (std::memcmp(data + 257, "ustar", 5) == 0) return true;
    return tar_checksum_ok(data);
}

ArchiveStatus tar_extract_mem(const uint8_t* data, size_t size, const std::string& out_dir, std::string* err,
                              int* files_out) {
    size_t pos = 0;
    int files = 0;
    std::string long_name;
    std::string pax_path;
    bool have_pax_path = false;
    while (pos + 512 <= size) {
        const uint8_t* h = data + pos;
        bool all_zero = true;
        for (int i = 0; i < 512; ++i)
            if (h[i] != 0) {
                all_zero = false;
                break;
            }
        if (all_zero) break;
        if (!tar_checksum_ok(h)) {
            if (err) *err = "tar 头校验失败";
            return ArchiveStatus::Failed;
        }
        char namebuf[101];
        std::memcpy(namebuf, h, 100);
        namebuf[100] = 0;
        std::string name(namebuf);
        if (std::memcmp(h + 257, "ustar", 5) == 0) {
            char pbuf[156];
            std::memcpy(pbuf, h + 345, 155);
            pbuf[155] = 0;
            if (pbuf[0]) name = std::string(pbuf) + "/" + name;
        }
        uint64_t fsize = tar_octal(h + 124, 12);
        char type = (char)h[156];
        pos += 512;
        if (type == 'L') {  // GNU 长文件名
            size_t l = std::min((size_t)fsize, size - std::min(size, pos));
            long_name.assign((const char*)(data + pos), l);
            while (!long_name.empty() && long_name.back() == '\0') long_name.pop_back();
            pos += ((size_t)fsize + 511) & ~(size_t)511;
            continue;
        }
        if (type == 'x' || type == 'X') {  // pax 扩展头
            size_t l = std::min((size_t)fsize, size - std::min(size, pos));
            std::string rec((const char*)(data + pos), l);
            size_t p = 0;
            while (p < rec.size()) {
                size_t sp = rec.find(' ', p);
                if (sp == std::string::npos) break;
                size_t rl = (size_t)std::strtoul(rec.substr(p, sp - p).c_str(), nullptr, 10);
                if (rl == 0 || p + rl > rec.size()) break;
                std::string kv = rec.substr(sp + 1, p + rl - sp - 1);
                while (!kv.empty() && (kv.back() == '\n' || kv.back() == '\0')) kv.pop_back();
                if (kv.rfind("path=", 0) == 0) {
                    pax_path = kv.substr(5);
                    have_pax_path = true;
                }
                p += rl;
            }
            pos += ((size_t)fsize + 511) & ~(size_t)511;
            continue;
        }
        if (type == 'g') {
            pos += ((size_t)fsize + 511) & ~(size_t)511;
            continue;
        }
        if (have_pax_path) name = pax_path;
        if (!long_name.empty()) name = long_name;
        have_pax_path = false;
        long_name.clear();
        size_t avail = size - std::min(size, pos);
        size_t dlen = (size_t)std::min<uint64_t>(fsize, (uint64_t)avail);
        bool is_dir = (type == '5') || (!name.empty() && name.back() == '/');
        if (type == '0' || type == 0 || type == '7' || is_dir) {
            int w = write_entry(out_dir, name, data + pos, dlen, is_dir, err);
            if (w < 0) return ArchiveStatus::Failed;
            if (w > 0) ++files;
        }
        pos += ((size_t)fsize + 511) & ~(size_t)511;
    }
    if (files_out) *files_out = files;
    return ArchiveStatus::Ok;
}

bool gunzip_mem(const std::vector<uint8_t>& in, std::vector<uint8_t>& out, std::string* err) {
    if (in.size() < 18 || in[0] != 0x1f || in[1] != 0x8b) {
        if (err) *err = "not gzip";
        return false;
    }
    if (in[2] != 8) {
        if (err) *err = "unsupported gzip compression method";
        return false;
    }
    uint8_t flg = in[3];
    size_t p = 10;
    if (flg & 4) {
        if (p + 2 > in.size()) return false;
        uint16_t xlen = (uint16_t)(in[p] | (in[p + 1] << 8));
        p += 2 + xlen;
    }
    if (flg & 8) {
        while (p < in.size() && in[p]) ++p;
        ++p;
    }
    if (flg & 16) {
        while (p < in.size() && in[p]) ++p;
        ++p;
    }
    if (flg & 2) p += 2;
    if (p >= in.size()) {
        if (err) *err = "gzip 头损坏";
        return false;
    }
    mz_stream s;
    std::memset(&s, 0, sizeof(s));
    if (mz_inflateInit2(&s, -MZ_DEFAULT_WINDOW_BITS) != MZ_OK) {
        if (err) *err = "inflate init failed";
        return false;
    }
    s.next_in = (const unsigned char*)in.data() + p;
    s.avail_in = (unsigned)std::min<size_t>(in.size() - p, 0x7fffffffu);
    out.clear();
    std::vector<uint8_t> chunk(1 << 18);
    int rc = MZ_OK;
    while (rc == MZ_OK) {
        s.next_out = chunk.data();
        s.avail_out = (unsigned)chunk.size();
        rc = mz_inflate(&s, MZ_NO_FLUSH);
        size_t got = chunk.size() - s.avail_out;
        if (got) out.insert(out.end(), chunk.data(), chunk.data() + got);
        if (rc == MZ_STREAM_END) break;
        if (rc != MZ_OK) break;
        if (s.avail_in == 0) break;  // 单成员 gzip：输入用尽
    }
    mz_inflateEnd(&s);
    if (rc != MZ_STREAM_END) {
        if (err) *err = "gzip 解压失败";
        return false;
    }
    return true;
}

bool unxz_mem(const std::vector<uint8_t>& in, std::vector<uint8_t>& out, std::string* err) {
    CrcGenerateTable();
    Crc64GenerateTable();
    CXzUnpacker p;
    XzUnpacker_Construct(&p, &kZ7Alloc);
    XzUnpacker_Init(&p);
    out.clear();
    std::vector<uint8_t> chunk(1 << 18);
    size_t inPos = 0;
    bool ok = false;
    for (;;) {
        SizeT inLen = in.size() - inPos;
        SizeT outLen = chunk.size();
        ECoderStatus status = CODER_STATUS_NOT_FINISHED;
        SRes res = XzUnpacker_Code(&p, chunk.data(), &outLen, in.data() + inPos, &inLen, inPos + inLen >= in.size() ? 1 : 0,
                                   CODER_FINISH_ANY, &status);
        inPos += inLen;
        if (outLen) out.insert(out.end(), chunk.data(), chunk.data() + outLen);
        if (res != SZ_OK) {
            if (err) *err = "xz 解压失败（错误码 " + std::to_string((int)res) + "）";
            break;
        }
        if (status == CODER_STATUS_FINISHED_WITH_MARK || XzUnpacker_IsStreamWasFinished(&p)) {
            ok = true;
            break;
        }
        if (inLen == 0 && outLen == 0) break;
    }
    XzUnpacker_Free(&p);
    return ok;
}

// gzip/xz 解压后的内容：如果是 tar 就当 tar 解；否则作为单文件写出
ArchiveStatus extract_single_or_tar(const std::vector<uint8_t>& data, const std::string& archive_path,
                                    const std::string& out_dir, std::string* err, int* files_out) {
    if (tar_is_tar(data.data(), data.size())) return tar_extract_mem(data.data(), data.size(), out_dir, err, files_out);
    std::string stem = strip_archive_ext(archive_path);
    int w = write_entry(out_dir, stem, data.data(), data.size(), false, err);
    if (w < 0) return ArchiveStatus::Failed;
    if (files_out) *files_out = w > 0 ? 1 : 0;
    return ArchiveStatus::Ok;
}

}  // namespace

// ---------------------------------------------------------------- 对外接口

const char* archive_format_name(ArchiveFormat f) {
    switch (f) {
        case ArchiveFormat::Zip: return "zip";
        case ArchiveFormat::Rar: return "rar";
        case ArchiveFormat::SevenZip: return "7z";
        case ArchiveFormat::Tar: return "tar";
        case ArchiveFormat::Gzip: return "gzip";
        case ArchiveFormat::Xz: return "xz";
        case ArchiveFormat::Bzip2: return "bzip2";
        default: return "unknown";
    }
}

ArchiveFormat detect_archive_format(const std::string& path) {
    std::vector<uint8_t> head;
    if (!read_file_bytes(path, head, 1024)) return ArchiveFormat::Unknown;
    if (head.size() >= 4 && head[0] == 'P' && head[1] == 'K' &&
        ((head[2] == 3 && head[3] == 4) || (head[2] == 5 && head[3] == 6) || (head[2] == 7 && head[3] == 8)))
        return ArchiveFormat::Zip;
    if (head.size() >= 8 && std::memcmp(head.data(), "Rar!\x1a\x07\x00", 7) == 0) return ArchiveFormat::Rar;
    if (head.size() >= 8 && std::memcmp(head.data(), "Rar!\x1a\x07\x01\x00", 8) == 0) return ArchiveFormat::Rar;
    if (head.size() >= 6 && std::memcmp(head.data(), "7z\xbc\xaf\x27\x1c", 6) == 0) return ArchiveFormat::SevenZip;
    if (head.size() >= 2 && head[0] == 0x1f && head[1] == 0x8b) return ArchiveFormat::Gzip;
    if (head.size() >= 6 && std::memcmp(head.data(), "\xfd""7zXZ\x00", 6) == 0) return ArchiveFormat::Xz;
    if (head.size() >= 3 && head[0] == 'B' && head[1] == 'Z' && head[2] == 'h') return ArchiveFormat::Bzip2;
    if (head.size() >= 512 && std::memcmp(head.data() + 257, "ustar", 5) == 0) return ArchiveFormat::Tar;
    // 扩展名兜底
    std::string ext = file_ext_lower(path);
    if (ext == "zip" || ext == "apk" || ext == "jar") return ArchiveFormat::Zip;
    if (ext == "rar") return ArchiveFormat::Rar;
    if (ext == "7z") return ArchiveFormat::SevenZip;
    if (ext == "tar") return ArchiveFormat::Tar;
    if (ext == "gz" || ext == "tgz") return ArchiveFormat::Gzip;
    if (ext == "xz" || ext == "txz") return ArchiveFormat::Xz;
    if (ext == "bz2" || ext == "tbz2") return ArchiveFormat::Bzip2;
    return ArchiveFormat::Unknown;
}

ArchiveStatus archive_probe(const std::string& path, const std::string& password, ArchiveProbe& out, std::string* err) {
    out = ArchiveProbe{};
    out.format = detect_archive_format(path);
    switch (out.format) {
        case ArchiveFormat::Zip: {
            ZipArchive zip;
            std::string e;
            if (!zip.open(path, &e)) {
                if (err) *err = e;
                return ArchiveStatus::Failed;
            }
            if (!password.empty()) zip.set_password(password);
            out.encrypted = zip.has_encrypted();
            out.entries = 0;
            for (const auto& en : zip.entries()) {
                if (en.is_dir) continue;
                ++out.entries;
                out.total_size += en.size;
            }
            if (out.encrypted && password.empty()) {
                // zip 加密只需要在读条目时给密码；这里标记但不阻止列目录
                out.need_password = false;
            }
            return ArchiveStatus::Ok;
        }
        case ArchiveFormat::Rar:
            return rar_probe(path, password, out, nullptr, err);
        case ArchiveFormat::SevenZip:
            return sevenzip_probe(path, out, nullptr, err);
        case ArchiveFormat::Tar: {
            std::vector<uint8_t> data;
            if (!read_file_bytes(path, data)) {
                if (err) *err = "cannot read: " + path;
                return ArchiveStatus::Failed;
            }
            size_t pos = 0;
            while (pos + 512 <= data.size()) {
                const uint8_t* h = data.data() + pos;
                bool zero = true;
                for (int i = 0; i < 512; ++i)
                    if (h[i]) { zero = false; break; }
                if (zero) break;
                uint64_t sz = tar_octal(h + 124, 12);
                char type = (char)h[156];
                if (type == '0' || type == 0) {
                    ++out.entries;
                    out.total_size += sz;
                }
                pos += 512 + (((size_t)sz + 511) & ~(size_t)511);
            }
            return ArchiveStatus::Ok;
        }
        case ArchiveFormat::Gzip: {
            std::vector<uint8_t> data, dec;
            if (!read_file_bytes(path, data) || !gunzip_mem(data, dec, err)) return ArchiveStatus::Failed;
            if (tar_is_tar(dec.data(), dec.size())) {
                out.format = ArchiveFormat::Gzip;
                size_t pos = 0;
                while (pos + 512 <= dec.size()) {
                    const uint8_t* h = dec.data() + pos;
                    bool zero = true;
                    for (int i = 0; i < 512; ++i)
                        if (h[i]) { zero = false; break; }
                    if (zero) break;
                    uint64_t sz = tar_octal(h + 124, 12);
                    char type = (char)h[156];
                    if (type == '0' || type == 0) {
                        ++out.entries;
                        out.total_size += sz;
                    }
                    pos += 512 + (((size_t)sz + 511) & ~(size_t)511);
                }
            } else {
                out.entries = 1;
                out.total_size = dec.size();
            }
            return ArchiveStatus::Ok;
        }
        case ArchiveFormat::Xz: {
            std::vector<uint8_t> data, dec;
            if (!read_file_bytes(path, data) || !unxz_mem(data, dec, err)) return ArchiveStatus::Failed;
            out.entries = 1;
            out.total_size = dec.size();
            return ArchiveStatus::Ok;
        }
        case ArchiveFormat::Bzip2:
            if (err) *err = "bzip2 压缩包暂不支持（请用 zip / rar / 7z / tar / gz / xz）";
            return ArchiveStatus::Unsupported;
        default:
            if (err) *err = "不支持的压缩包格式（支持 zip / rar / 7z / tar / gz / xz）";
            return ArchiveStatus::Unsupported;
    }
}

ArchiveStatus archive_list(const std::string& path, const std::string& password, std::vector<std::string>& names,
                           std::string* err) {
    names.clear();
    ArchiveFormat fmt = detect_archive_format(path);
    if (fmt == ArchiveFormat::Rar) {
        ArchiveProbe p;
        return rar_probe(path, password, p, &names, err);
    }
    if (fmt == ArchiveFormat::SevenZip) {
        ArchiveProbe p;
        return sevenzip_probe(path, p, &names, err);
    }
    if (fmt == ArchiveFormat::Zip) {
        ZipArchive zip;
        std::string e;
        if (!zip.open(path, &e)) {
            if (err) *err = e;
            return ArchiveStatus::Failed;
        }
        for (const auto& en : zip.entries()) names.push_back(en.name);
        return ArchiveStatus::Ok;
    }
    ArchiveProbe p;
    return archive_probe(path, password, p, err);
}

ArchiveStatus archive_extract_all(const std::string& path, const std::string& out_dir, const std::string& password,
                                  std::string* err, int* files_out) {
    ArchiveFormat fmt = detect_archive_format(path);
    if (fmt == ArchiveFormat::Unknown) {
        if (err) *err = "不支持的压缩包格式（支持 zip / rar / 7z / tar / gz / xz）";
        return ArchiveStatus::Unsupported;
    }
    if (fmt == ArchiveFormat::Bzip2) {
        if (err) *err = "bzip2 压缩包暂不支持（请用 zip / rar / 7z / tar / gz / xz）";
        return ArchiveStatus::Unsupported;
    }
    if (!ensure_dir_utf8(out_dir)) {
        if (err) *err = "cannot create directory: " + out_dir;
        return ArchiveStatus::Failed;
    }
    switch (fmt) {
        case ArchiveFormat::Zip: {
            ZipArchive zip;
            std::string e;
            if (!zip.open(path, &e)) {
                if (err) *err = e;
                return ArchiveStatus::Failed;
            }
            if (zip.has_encrypted()) {
                if (password.empty()) {
                    if (err) *err = "压缩包已加密，需要密码";
                    return ArchiveStatus::NeedPassword;
                }
                if (zip.has_aes_encryption()) {
                    if (err) *err = "zip 使用了 AES 加密，暂不支持（请用 ZipCrypto 或 7z/rar）";
                    return ArchiveStatus::Unsupported;
                }
                zip.set_password(password);
                if (!zip.verify_password()) {
                    if (err) *err = "zip 密码错误";
                    return ArchiveStatus::BadPassword;
                }
            }
            int files = 0;
            if (!zip.extract_all(out_dir, &e, &files)) {
                if (err) *err = "解压失败: " + e;
                return ArchiveStatus::Failed;
            }
            if (files_out) *files_out = files;
            return ArchiveStatus::Ok;
        }
        case ArchiveFormat::Rar:
            return rar_extract(path, out_dir, password, err, files_out);
        case ArchiveFormat::SevenZip:
            return sevenzip_extract(path, out_dir, err, files_out);
        case ArchiveFormat::Tar: {
            std::vector<uint8_t> data;
            if (!read_file_bytes(path, data)) {
                if (err) *err = "cannot read: " + path;
                return ArchiveStatus::Failed;
            }
            return tar_extract_mem(data.data(), data.size(), out_dir, err, files_out);
        }
        case ArchiveFormat::Gzip: {
            std::vector<uint8_t> data, dec;
            if (!read_file_bytes(path, data) || !gunzip_mem(data, dec, err)) return ArchiveStatus::Failed;
            return extract_single_or_tar(dec, path, out_dir, err, files_out);
        }
        case ArchiveFormat::Xz: {
            std::vector<uint8_t> data, dec;
            if (!read_file_bytes(path, data) || !unxz_mem(data, dec, err)) return ArchiveStatus::Failed;
            return extract_single_or_tar(dec, path, out_dir, err, files_out);
        }
        default:
            if (err) *err = "不支持的压缩包格式";
            return ArchiveStatus::Unsupported;
    }
}

}  // namespace vgemu
