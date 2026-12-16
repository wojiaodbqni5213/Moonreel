// VGEmu core — 跨平台文件路径工具（UTF-8 入参）
#include "vgemu/fsutil.h"

#include <cerrno>
#include <cstring>
#include <sys/stat.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <direct.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace vgemu {

#ifdef _WIN32
static std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}
#endif

std::FILE* open_file_utf8(const std::string& path, const char* mode) {
#ifdef _WIN32
    bool write = mode && mode[0] == 'w';
    return _wfopen(utf8_to_wide(path).c_str(), write ? L"wb" : L"rb");
#else
    return std::fopen(path.c_str(), mode ? mode : "rb");
#endif
}

bool remove_file_utf8(const std::string& path) {
#ifdef _WIN32
    return DeleteFileW(utf8_to_wide(path).c_str()) != 0;
#else
    return ::remove(path.c_str()) == 0;
#endif
}

bool path_exists_utf8(const std::string& path) {
#ifdef _WIN32
    return GetFileAttributesW(utf8_to_wide(path).c_str()) != INVALID_FILE_ATTRIBUTES;
#else
    struct stat st;
    return stat(path.c_str(), &st) == 0;
#endif
}

bool file_size_utf8(const std::string& path, uint64_t& size) {
#ifdef _WIN32
    WIN32_FILE_ATTRIBUTE_DATA fd;
    if (!GetFileAttributesExW(utf8_to_wide(path).c_str(), GetFileExInfoStandard, &fd)) return false;
    size = ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
    return true;
#else
    struct stat st;
    if (stat(path.c_str(), &st) != 0) return false;
    size = (uint64_t)st.st_size;
    return true;
#endif
}

bool ensure_dir_utf8(const std::string& dir) {
    if (dir.empty()) return false;
#ifdef _WIN32
    std::wstring w = utf8_to_wide(dir);
    if (w.empty()) return false;
    std::wstring cur;
    for (size_t i = 0; i < w.size(); ++i) {
        wchar_t c = w[i];
        cur.push_back(c);
        if (c == L'/' || c == L'\\' || i + 1 == w.size()) {
            std::wstring probe = cur;
            while (!probe.empty() && (probe.back() == L'/' || probe.back() == L'\\')) probe.pop_back();
            if (probe.empty()) continue;
            if (probe.size() == 2 && probe[1] == L':') continue;
            DWORD attr = GetFileAttributesW(probe.c_str());
            if (attr != INVALID_FILE_ATTRIBUTES) {
                if (attr & FILE_ATTRIBUTE_DIRECTORY) continue;
                return false;
            }
            if (_wmkdir(probe.c_str()) != 0 && errno != EEXIST) return false;
        }
    }
    return true;
#else
    std::string cur;
    for (size_t i = 0; i < dir.size(); ++i) {
        cur.push_back(dir[i]);
        if (dir[i] == '/' || i + 1 == dir.size()) {
            while (cur.size() > 1 && cur.back() == '/') cur.pop_back();
            if (cur.empty() || cur == "/") continue;
            // iOS 沙盒下对 "/" 等已存在目录直接 mkdir 会返回 EPERM/EACCES（而非 EEXIST），
            // 所以先 stat 判断是否已存在
            struct stat st;
            if (stat(cur.c_str(), &st) == 0) {
                if (S_ISDIR(st.st_mode)) continue;
                return false;
            }
            if (mkdir(cur.c_str(), 0755) != 0 && errno != EEXIST) return false;
        }
    }
    return true;
#endif
}

bool write_file_utf8(const std::string& path, const void* data, size_t size) {
    FILE* f = open_file_utf8(path, "wb");
    if (!f) return false;
    bool ok = size == 0 || fwrite(data, 1, size, f) == size;
    fclose(f);
    return ok;
}

bool read_file_utf8(const std::string& path, std::vector<uint8_t>& out) {
    FILE* f = open_file_utf8(path, "rb");
    if (!f) return false;
#ifdef _WIN32
    _fseeki64(f, 0, SEEK_END);
    long long n = _ftelli64(f);
    _fseeki64(f, 0, SEEK_SET);
#else
    fseeko(f, 0, SEEK_END);
    long long n = (long long)ftello(f);
    fseeko(f, 0, SEEK_SET);
#endif
    if (n < 0) {
        fclose(f);
        return false;
    }
    out.resize((size_t)n);
    bool ok = n == 0 || fread(out.data(), 1, (size_t)n, f) == (size_t)n;
    fclose(f);
    return ok;
}

}  // namespace vgemu
