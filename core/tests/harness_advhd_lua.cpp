// Standalone ADVHD Lua 5.3 host probe: loads every member of a Script.arc
// with the embedded upstream Lua 5.3.6 interpreter (MIT) and reports which
// chunks the VM accepts. Read-only; does not execute game scripts.
// Usage: harness_advhd_lua.exe <Script.arc>
#include "vgemu/advhd_lua.h"

#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include "vgemu/advhd_engine.h"
#include "vgemu/fsutil.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace {
std::string to_utf8(const char* s) { return s ? std::string(s) : std::string(); }
#ifdef _WIN32
std::string to_utf8(const wchar_t* s) {
    if (!s) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s, -1, out.data(), n, nullptr, nullptr);
    out.resize((size_t)n - 1);
    return out;
}
#else
std::string to_utf8(const wchar_t* s) {
    if (!s) return {};
    std::string out;
    for (const wchar_t* p = s; *p; ++p) out.push_back((char)(*p & 0x7f));  // argv is UTF-8 on POSIX
    return out;
}
#endif

int run_probe(const std::string& arc_path) {
    std::vector<uint8_t> blob;
    if (!vgemu::read_file_utf8(arc_path, blob)) {
        std::fprintf(stderr, "cannot read %s\n", arc_path.c_str());
        return 2;
    }
    vgemu::AdvhdArcInfo info;
    std::string err;
    if (!vgemu::advhd_arc_parse(blob.data(), blob.size(), blob.size(), info, &err)) {
        std::fprintf(stderr, "arc parse failed: %s\n", err.c_str());
        return 2;
    }
    std::vector<std::pair<std::string, std::vector<uint8_t>>> members;
    for (const auto& e : info.entries) {
        if (e.offset + e.size > blob.size()) continue;
        members.emplace_back(e.name, std::vector<uint8_t>(blob.begin() + (size_t)e.offset,
                                                          blob.begin() + (size_t)(e.offset + e.size)));
    }
    vgemu::AdvhdLuaProbeResult res = vgemu::advhd_lua53_probe_list(members);
    for (size_t i = 0; i < members.size(); ++i) {
        const auto& ci = res.chunks[i];
        std::printf("LUA53_CHUNK name=%s size=%zu bytecode=%d loaded=%d%s%s%s\n", members[i].first.c_str(),
                    members[i].second.size(), ci.bytecode ? 1 : 0, ci.loaded ? 1 : 0,
                    ci.error.empty() ? "" : " error=[", ci.error.empty() ? "" : ci.error.c_str(),
                    ci.error.empty() ? "" : "]");
    }
    std::printf("LUA53_PROBE version=[%s] total=%d loaded=%d bytecode_loaded=%d\n", vgemu::advhd_lua53_version(),
                res.total, res.loaded, res.bytecode_loaded);
    return res.loaded == res.total ? 0 : 1;
}
}  // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: harness_advhd_lua <Script.arc>\n");
        return 2;
    }
    return run_probe(to_utf8(argv[1]));
}
#else
int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: harness_advhd_lua <Script.arc>\n");
        return 2;
    }
    return run_probe(to_utf8(argv[1]));
}
#endif
