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
#include <dirent.h>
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
    // POSIX / iOS：先从完整路径向上找最深的已存在目录前缀，再只创建缺失的尾部目录。
    // 不触碰 "/"、"/var" 等系统前缀（iOS 沙盒对它们的 stat/mkdir 可能返回 EPERM/EACCES 而非 EEXIST）。
    auto is_dir = [](const std::string& p) {
        struct stat st;
        return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
    };
    if (is_dir(dir)) return true;
    size_t start = 0;
    {
        size_t pos = dir.size();
        while (pos > 0) {
            std::string prefix = dir.substr(0, pos);
            while (prefix.size() > 1 && prefix.back() == '/') prefix.pop_back();
            if (is_dir(prefix)) {
                start = pos;
                break;
            }
            size_t cut = dir.rfind('/', pos - 1);
            if (cut == std::string::npos) {
                start = 0;
                break;
            }
            pos = cut;
        }
    }
    size_t i = start;
    while (i < dir.size()) {
        size_t j = dir.find('/', i);
        if (j == std::string::npos) j = dir.size();
        std::string cur = dir.substr(0, j);
        while (cur.size() > 1 && cur.back() == '/') cur.pop_back();
        if (!cur.empty() && !is_dir(cur)) {
            if (mkdir(cur.c_str(), 0755) != 0 && errno != EEXIST) return false;
        }
        i = j + 1;
    }
    return is_dir(dir);
#endif
}

bool write_file_utf8(const std::string& path, const void* data, size_t size) {
    FILE* f = open_file_utf8(path, "wb");
    if (!f) return false;
    bool ok = size == 0 || fwrite(data, 1, size, f) == size;
    fclose(f);
    return ok;
}

bool list_dir_utf8(const std::string& dir, std::vector<DirEntry>& out) {
    out.clear();
#ifdef _WIN32
    std::wstring w = utf8_to_wide(dir);
    if (w.empty()) return false;
    if (w.back() != L'/' && w.back() != L'\\') w.push_back(L'/');
    w.push_back(L'*');
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(w.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    do {
        std::wstring n = fd.cFileName;
        if (n == L"." || n == L"..") continue;
        int need = WideCharToMultiByte(CP_UTF8, 0, n.c_str(), -1, nullptr, 0, nullptr, nullptr);
        if (need <= 1) continue;
        DirEntry e;
        e.name.assign((size_t)(need - 1), '\0');
        WideCharToMultiByte(CP_UTF8, 0, n.c_str(), -1, &e.name[0], need, nullptr, nullptr);
        e.is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        out.push_back(std::move(e));
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return true;
#else
    DIR* d = opendir(dir.c_str());
    if (!d) return false;
    while (struct dirent* de = readdir(d)) {
        if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0) continue;
        DirEntry e;
        e.name = de->d_name;
        struct stat st;
        e.is_dir = stat((dir + "/" + e.name).c_str(), &st) == 0 && S_ISDIR(st.st_mode);
        out.push_back(std::move(e));
    }
    closedir(d);
    return true;
#endif
}

bool read_file_utf8(const std::string& path, std::vector<uint8_t>& out) {    FILE* f = open_file_utf8(path, "rb");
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
