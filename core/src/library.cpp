// VGEmu core — 游戏库：压缩包导入 + 目录扫描 + 引擎指纹识别
#include "vgemu/library.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>

#include "vgemu/archive.h"
#include "vgemu/engine.h"
#include "vgemu/fsutil.h"
#include "vgemu/zip.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#endif

namespace vgemu {

static std::string to_lower(const std::string& s) {
    std::string o = s;
    for (auto& c : o) c = (char)std::tolower((unsigned char)c);
    return o;
}

static std::vector<std::string> list_subdirs(const std::string& dir) {
    std::vector<std::string> out;
#ifdef _WIN32
    // 用宽字符 API，中文/日文目录名不乱码
    int wn = MultiByteToWideChar(CP_UTF8, 0, dir.data(), (int)dir.size(), nullptr, 0);
    if (wn <= 0) return out;
    std::wstring wdir((size_t)wn, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, dir.data(), (int)dir.size(), &wdir[0], wn);
    std::wstring pat = wdir + L"/*";
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        int n = WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, nullptr, 0, nullptr, nullptr);
        if (n <= 1) continue;
        std::string name((size_t)n - 1, '\0');
        WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, &name[0], n, nullptr, nullptr);
        out.push_back(name);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
#else
    DIR* d = opendir(dir.c_str());
    if (!d) return out;
    while (struct dirent* de = readdir(d)) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        std::string full = dir + "/" + de->d_name;
        struct stat st;
        if (stat(full.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) out.push_back(de->d_name);
    }
    closedir(d);
#endif
    std::sort(out.begin(), out.end());
    return out;
}

static bool rename_path(const std::string& from, const std::string& to) {
#ifdef _WIN32
    auto wide = [](const std::string& s) {
        int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
        std::wstring w((size_t)(n > 0 ? n : 0), L'\0');
        if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
        return w;
    };
    return _wrename(wide(from).c_str(), wide(to).c_str()) == 0;
#else
    return std::rename(from.c_str(), to.c_str()) == 0;
#endif
}

static int probe_dir(const std::string& dir, std::string* engine_out) {
    GameSource src = make_dir_source(dir);
    int best = 0;
    std::string best_id;
    for (const auto& id : EngineRegistry::instance().ids()) {
        auto eng = EngineRegistry::instance().create(id);
        if (!eng) continue;
        int s = eng->probe(src);
        if (s > best) {
            best = s;
            best_id = id;
        }
    }
    if (engine_out) *engine_out = best_id;
    return best;
}

bool find_game_root(const std::string& dir, std::string& root_out, std::string* engine_out, int* score_out) {
    // 广度优先向下搜索（最多 5 层）：支持压缩包内多套一层目录、带攻略/说明等杂项目录的情况
    struct Cand { std::string path; int depth; };
    std::vector<Cand> queue;
    queue.push_back({dir, 0});
    int best_score = 0;
    std::string best_path, best_engine;
    for (size_t qi = 0; qi < queue.size(); ++qi) {
        const std::string cur = queue[qi].path;
        const int depth = queue[qi].depth;
        std::string eng;
        int score = probe_dir(cur, &eng);
        if (score > best_score) {
            best_score = score;
            best_path = cur;
            best_engine = eng;
            if (score >= 50) break;  // 明确命中引擎，不再继续
        }
        if (depth >= 5) continue;
        for (const auto& s : list_subdirs(cur)) {
            std::string low = to_lower(s);
            if (low == "__macosx" || low == "system volume information" || low == "$recycle.bin" || low == "save") continue;
            if (!s.empty() && s[0] == '.') continue;
            queue.push_back({cur + "/" + s, depth + 1});
        }
    }
    if (best_score > 0) {
        root_out = best_path;
        if (engine_out) *engine_out = best_engine;
        if (score_out) *score_out = best_score;
        return true;
    }
    if (engine_out) engine_out->clear();
    if (score_out) *score_out = 0;
    return false;
}

std::vector<LibraryGame> scan_library(const std::string& library_root) {
    std::vector<LibraryGame> out;
    for (const auto& name : list_subdirs(library_root)) {
        if (!name.empty() && name[0] == '.') continue;
        if (name.rfind(".importing_", 0) == 0) continue;
        LibraryGame g;
        g.title = name;
        std::string sub = library_root + "/" + name;
        std::string root;
        if (find_game_root(sub, root, &g.engine, &g.score)) {
            g.path = root;
        } else {
            g.path = sub;
            g.engine.clear();
            g.score = 0;
        }
        out.push_back(std::move(g));
    }
    return out;
}

static std::string sanitize_dir_name(const std::string& s) {
    std::string o;
    for (unsigned char c : s) {
        if (c < 0x20 || c == '<' || c == '>' || c == ':' || c == '"' || c == '/' || c == '\\' || c == '|' ||
            c == '?' || c == '*') {
            o.push_back('_');
        } else {
            o.push_back((char)c);
        }
    }
    while (!o.empty() && (o.back() == ' ' || o.back() == '.')) o.pop_back();
    while (!o.empty() && (o.front() == ' ' || o.front() == '.')) o.erase(o.begin());
    if (o.empty()) o = "game";
    return o;
}

static std::string archive_stem_name(const std::string& p) {
    size_t sl = p.find_last_of("/\\");
    std::string base = sl == std::string::npos ? p : p.substr(sl + 1);
    std::string low = to_lower(base);
    for (const char* ext : {".tar.gz", ".tar.xz", ".tar.bz2", ".tgz", ".txz", ".tbz2", ".zip", ".rar", ".7z", ".tar",
                            ".gz", ".xz", ".bz2"}) {
        size_t l = std::strlen(ext);
        if (low.size() > l && low.compare(low.size() - l, l, ext) == 0) return base.substr(0, base.size() - l);
    }
    return zip_stem(p);
}

ImportStatus import_archive(const std::string& archive, const std::string& library_root, LibraryGame* out,
                            std::string* err, const std::string& password) {
    auto fail = [&](const std::string& msg) {
        if (err) *err = msg;
        return ImportStatus::Failed;
    };
    if (!path_exists_utf8(archive)) return fail("压缩包不存在: " + archive);
    ArchiveFormat fmt = detect_archive_format(archive);
    if (fmt == ArchiveFormat::Unknown) {
        return fail("不支持的压缩包格式（支持 zip / rar / 7z / tar / gz / xz）: " + archive);
    }
    if (fmt == ArchiveFormat::Bzip2) {
        if (err) *err = "bzip2 压缩包暂不支持（请用 zip / rar / 7z / tar / gz / xz）";
        return ImportStatus::Unsupported;
    }
    if (!ensure_dir_utf8(library_root)) return fail("无法创建游戏库目录: " + library_root);

    std::string stem = sanitize_dir_name(archive_stem_name(archive));
    std::string target = library_root + "/" + stem;
    for (int n = 2; path_exists_utf8(target); ++n) {
        target = library_root + "/" + stem + "_" + std::to_string(n);
        if (n > 999) return fail("无法分配导入目录: " + target);
    }
    // 先解压到临时目录再改名，避免半成品被扫描进游戏库
    std::string staging = library_root + "/.importing_" + stem;
    for (int n = 2; path_exists_utf8(staging); ++n) staging = library_root + "/.importing_" + stem + "_" + std::to_string(n);
    int files = 0;
    std::string e;
    ArchiveStatus st = archive_extract_all(archive, staging, password, &e, &files);
    if (st != ArchiveStatus::Ok) {
        std::error_code ec;
        std::filesystem::remove_all(std::filesystem::u8path(staging), ec);
        if (st == ArchiveStatus::NeedPassword) {
            if (err) *err = e.empty() ? "压缩包已加密，需要密码" : e;
            return ImportStatus::NeedPassword;
        }
        if (st == ArchiveStatus::BadPassword) {
            if (err) *err = e.empty() ? "密码错误" : e;
            return ImportStatus::BadPassword;
        }
        if (st == ArchiveStatus::Unsupported) {
            if (err) *err = e.empty() ? "不支持的压缩包格式" : e;
            return ImportStatus::Unsupported;
        }
        return fail("解压失败: " + e);
    }
    if (!rename_path(staging, target)) return fail("无法移动到游戏目录: " + target);

    LibraryGame g;
    g.title = target.substr(target.find_last_of('/') + 1);
    std::string root;
    if (find_game_root(target, root, &g.engine, &g.score)) {
        g.path = root;
    } else {
        g.path = target;
        g.engine.clear();
        g.score = 0;
    }
    if (out) *out = g;
    if (err) err->clear();
    return ImportStatus::Ok;
}

}  // namespace vgemu
