// Standalone ADVHD Lua 5.3 host harness.
//
//   harness_advhd_lua.exe <Script.arc>              load-only probe (R9 output)
//   harness_advhd_lua.exe <Script.arc> --run [opts]   execute Script.arc menus
//
// --run options:
//   --eval "lua code"     evaluate a snippet inside the host (repeatable)
//   --invoke NAME [a...]  call a Lua callback with numeric args (repeatable)
//   --gallery             run the gallery/CG scenario (openGallery + tab menus + CG browser)
//   --menu                run the title/menu scenario (initLegacyGame + config/menu callbacks)
//   --input               run the simulated input scenario (onLButtonDown/onMouseMove/onKeyDown)
//   --log [N]             print recorded engine API calls (default all; N = cap)
//   --actions             print recorded high-level actions (already printed with --run)
//   --selftest            run the built-in scenarios and emit PASS/FAIL lines
//   --quiet               suppress per-chunk lines
//
// Read-only: never executes game binaries; only Script.arc bytecode in the
// embedded upstream Lua 5.3.6 interpreter.
#include "vgemu/advhd_lua.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "vgemu/advhd_engine.h"
#include "vgemu/engine.h"
#include "vgemu/fsutil.h"
#include "vgemu/soft_surface.h"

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

bool load_members(const std::string& arc_path,
                  std::vector<std::pair<std::string, std::vector<uint8_t>>>& members) {
    std::vector<uint8_t> blob;
    if (!vgemu::read_file_utf8(arc_path, blob)) {
        std::fprintf(stderr, "cannot read %s\n", arc_path.c_str());
        return false;
    }
    vgemu::AdvhdArcInfo info;
    std::string err;
    if (!vgemu::advhd_arc_parse(blob.data(), blob.size(), blob.size(), info, &err)) {
        std::fprintf(stderr, "arc parse failed: %s\n", err.c_str());
        return false;
    }
    for (const auto& e : info.entries) {
        if (e.offset + e.size > blob.size()) continue;
        members.emplace_back(e.name, std::vector<uint8_t>(blob.begin() + (size_t)e.offset,
                                                          blob.begin() + (size_t)(e.offset + e.size)));
    }
    return true;
}

// ---- R12: engine-mode helpers (arc member reader, PNG writer, hashing) ----
std::string dir_of(const std::string& path) {
    size_t p = path.find_last_of("/\\");
    return p == std::string::npos ? std::string(".") : path.substr(0, p);
}
std::string base_name_lower(const std::string& path) {
    size_t p = path.find_last_of("/\\");
    std::string b = p == std::string::npos ? path : path.substr(p + 1);
    for (char& c : b) c = (char)std::tolower((unsigned char)c);
    return b;
}

// Reads arc members by name from the game directory on demand (only the arcs
// the menu actually asks for are opened). Member lookup is case-insensitive
// like the original Win32 game; everything is read through the data-only ARC
// directory parser in advhd_engine.cpp.
struct ArcReader {
    std::string root;
    std::map<std::string, std::string> arc_files;  // lower name -> file name
    std::map<std::string, std::vector<uint8_t>> arc_bytes;
    std::map<std::string, vgemu::AdvhdArcInfo> arc_infos;
    bool open_dir(const std::string& dir) {
        root = dir;
        std::vector<vgemu::DirEntry> entries;
        if (!vgemu::list_dir_utf8(root, entries)) return false;
        for (const auto& de : entries) {
            if (de.is_dir) continue;
            std::string low = base_name_lower(de.name);
            if (low.size() > 4 && low.compare(low.size() - 4, 4, ".arc") == 0) arc_files[low] = de.name;
        }
        return !arc_files.empty();
    }
    bool ensure_arc(const std::string& low) {
        if (arc_infos.count(low)) return true;
        auto it = arc_files.find(low);
        if (it == arc_files.end()) return false;
        std::string full = root + "/" + it->second;
        std::vector<uint8_t> bytes;
        if (!vgemu::read_file_utf8(full, bytes)) return false;
        vgemu::AdvhdArcInfo info;
        if (!vgemu::advhd_arc_parse(bytes.data(), bytes.size(), bytes.size(), info)) return false;
        arc_infos[low] = std::move(info);
        arc_bytes[low] = std::move(bytes);
        return true;
    }
    bool read(const std::string& arc, const std::string& member, std::vector<uint8_t>& out) {
        std::string low = base_name_lower(arc);
        if (!ensure_arc(low)) return false;
        std::string want = base_name_lower(member);
        const auto& info = arc_infos[low];
        const auto& bytes = arc_bytes[low];
        for (const auto& e : info.entries) {
            if (base_name_lower(e.name) != want) continue;
            if (e.offset + e.size > bytes.size()) return false;
            out.assign(bytes.begin() + (size_t)e.offset, bytes.begin() + (size_t)(e.offset + e.size));
            return true;
        }
        return false;
    }
};

void put_be32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back((uint8_t)(v >> 24)); out.push_back((uint8_t)(v >> 16));
    out.push_back((uint8_t)(v >> 8)); out.push_back((uint8_t)v);
}
uint32_t crc32_bytes(const uint8_t* p, size_t n) {
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < n; ++i) {
        crc ^= p[i];
        for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ (0xedb88320u & (uint32_t)(0u - (crc & 1u)));
    }
    return crc ^ 0xffffffffu;
}
void png_chunk(std::vector<uint8_t>& out, const char type[4], const std::vector<uint8_t>& data) {
    put_be32(out, (uint32_t)data.size());
    const size_t begin = out.size();
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), data.begin(), data.end());
    put_be32(out, crc32_bytes(out.data() + begin, out.size() - begin));
}
bool save_rgba_png(const std::string& path, int width, int height, const uint8_t* rgba) {
    if (width <= 0 || height <= 0 || !rgba) return false;
    std::vector<uint8_t> raw;
    raw.reserve((size_t)height * ((size_t)width * 3 + 1));
    for (int y = 0; y < height; ++y) {
        raw.push_back(0);
        for (int x = 0; x < width; ++x) {
            const uint8_t* px = rgba + ((size_t)y * width + x) * 4;
            raw.push_back(px[0]); raw.push_back(px[1]); raw.push_back(px[2]);
        }
    }
    std::vector<uint8_t> z = {0x78, 0x01};
    size_t pos = 0;
    while (pos < raw.size()) {
        const size_t n = std::min<size_t>(65535, raw.size() - pos);
        z.push_back(pos + n == raw.size() ? 1 : 0);
        z.push_back((uint8_t)n); z.push_back((uint8_t)(n >> 8));
        z.push_back((uint8_t)~n); z.push_back((uint8_t)(~n >> 8));
        z.insert(z.end(), raw.begin() + pos, raw.begin() + pos + n);
        pos += n;
    }
    uint32_t a = 1, b = 0;
    for (uint8_t c : raw) { a = (a + c) % 65521; b = (b + a) % 65521; }
    put_be32(z, (b << 16) | a);
    std::vector<uint8_t> out = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
    std::vector<uint8_t> ihdr;
    put_be32(ihdr, (uint32_t)width); put_be32(ihdr, (uint32_t)height);
    ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0});
    png_chunk(out, "IHDR", ihdr);
    png_chunk(out, "IDAT", z);
    png_chunk(out, "IEND", {});
    return vgemu::write_file_utf8(path, out.data(), out.size());
}
uint32_t hash_rgba(const uint8_t* p, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 16777619u; }
    return h;
}
void composite_over(std::vector<uint8_t>& dst, const std::vector<uint8_t>& overlay) {
    if (dst.size() != overlay.size()) return;
    for (size_t i = 0; i + 3 < dst.size(); i += 4) {
        unsigned a = overlay[i + 3];
        if (!a) continue;
        if (a == 255) {
            dst[i] = overlay[i]; dst[i + 1] = overlay[i + 1]; dst[i + 2] = overlay[i + 2]; dst[i + 3] = 255;
        } else {
            for (int k = 0; k < 3; ++k) dst[i + k] = (uint8_t)((overlay[i + k] * a + dst[i + k] * (255 - a) + 127) / 255);
            dst[i + 3] = (uint8_t)std::min(255u, a + dst[i + 3]);
        }
    }
}

int run_probe(const std::string& arc_path) {
    std::vector<std::pair<std::string, std::vector<uint8_t>>> members;
    if (!load_members(arc_path, members)) return 2;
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

int to_int(const std::string& s) {
    char* end = nullptr;
    long v = std::strtol(s.c_str(), &end, 0);
    return (int)v;
}

void print_runs(const vgemu::AdvhdLuaHost& host, bool quiet) {
    for (const auto& r : host.chunk_runs()) {
        if (quiet && r.ok) continue;
        std::printf("HOST_CHUNK name=%s bytecode=%d ran=%d ok=%d%s%s%s\n", r.name.c_str(), r.bytecode ? 1 : 0,
                    r.ran ? 1 : 0, r.ok ? 1 : 0, r.error.empty() ? "" : " error=[",
                    r.error.empty() ? "" : r.error.c_str(), r.error.empty() ? "" : "]");
    }
}

void print_stats(const vgemu::AdvhdLuaHost& host) {
    const auto& s = host.stats();
    std::printf("HOST_STATS chunks=%d ok=%d chunk_errors=%d globals_functions=%d globals_tables=%d calls=%d unbound=%d "
                "cclass=%d cfunc=%d callbacks_ok=%d callbacks_error=%d actions=%d\n",
                s.chunks, s.chunks_ok, s.chunk_errors, s.globals_functions, s.globals_tables, s.calls, s.unbound_calls,
                s.cclass_calls, s.cfunc_calls, s.callbacks_ok, s.callbacks_error, s.actions);
}

void print_actions(const vgemu::AdvhdLuaHost& host) {
    for (const auto& a : host.actions()) {
        std::printf("HOST_ACTION name=%s detail=[%s]\n", a.name.c_str(), a.detail.c_str());
    }
}

void print_log(const vgemu::AdvhdLuaHost& host, int limit) {
    int i = 0;
    for (const auto& c : host.calls()) {
        if (limit > 0 && i >= limit) {
            std::printf("HOST_CALL ... (%zu total)\n", host.calls().size());
            break;
        }
        std::printf("HOST_CALL %s%s(%s)\n", c.bound ? "" : "~", c.name.c_str(), c.args.c_str());
        ++i;
    }
}

#define VNUM(x) vgemu::AdvhdLuaValue::num((double)(x))

struct ScenarioResult {
    int checks = 0;
    int passed = 0;
    void check(bool cond, const char* what) {
        ++checks;
        if (cond) {
            ++passed;
            std::printf("SELFTEST PASS %s\n", what);
        } else {
            std::printf("SELFTEST FAIL %s\n", what);
        }
    }
};

void dump_eval(vgemu::AdvhdLuaHost& host, const char* code, const char* label) {
    std::string result, err;
    bool ok = host.eval(code, &result, &err);
    std::printf("EVAL %s ok=%d%s%s%s\n", label, ok ? 1 : 0, result.empty() ? "" : " = ", result.c_str(),
                ok ? "" : (" err=" + err).c_str());
}

// The scenarios assume script bytecode defines the expected globals; each step
// is protected, so a missing API yields a failed check instead of a crash.
void scenario_init(vgemu::AdvhdLuaHost& host, ScenarioResult& sr) {
    std::string err;
    vgemu::AdvhdLuaValue ret;
    // Engine boot order: checkInitVersion() arms g_checkInit, then initLegacyGame(os_arg).
    bool okv = host.call("checkInitVersion", {}, &ret, &err);
    std::printf("SCENARIO checkInitVersion ok=%d%s%s%s\n", okv ? 1 : 0, err.empty() ? "" : " err=[", err.c_str(),
                err.empty() ? "" : "]");
    sr.check(okv, "checkInitVersion callback executes");
    bool ok = host.call("initLegacyGame", {VNUM(0)}, &ret, &err);
    std::printf("SCENARIO initLegacyGame ok=%d%s%s%s\n", ok ? 1 : 0, err.empty() ? "" : " err=[", err.c_str(),
                err.empty() ? "" : "]");
    if (!ok) {
        std::printf("  init error: %s\n", err.c_str());
        sr.check(false, "initLegacyGame callback executes without error");
        return;
    }
    sr.check(ok, "initLegacyGame callback executes without error");
    bool gcheck = false;
    host.get_bool_global("g_checkInit", &gcheck);
    std::printf("  g_checkInit=%d\n", gcheck ? 1 : 0);
    sr.check(gcheck, "g_checkInit set by initLegacyGame");
}

void scenario_gallery(vgemu::AdvhdLuaHost& host, ScenarioResult& sr) {
    std::string err;
    vgemu::AdvhdLuaValue ret;
    bool has = host.has_global("openGallery");
    std::printf("SCENARIO has openGallery=%d\n", has ? 1 : 0);
    sr.check(has, "openGallery function defined by menu_config.lua");
    if (!has) return;

    // Engine -> Lua: openGallery(os_arg) builds the gallery layers/menus and
    // installs g_Menu.GalleryMenu.ptr.
    size_t before = host.actions().size();
    bool ok = host.call("openGallery", {VNUM(0)}, &ret, &err);
    std::printf("SCENARIO openGallery ok=%d%s%s%s\n", ok ? 1 : 0, err.empty() ? "" : " err=[", err.c_str(),
                err.empty() ? "" : "]");
    sr.check(ok, "openGallery callback executes without error");
    sr.check(host.actions().size() > before, "openGallery recorded as action");

    std::string res, e;
    bool ptx = host.eval("return type(g_Menu.GalleryMenu.ptr)", &res, &e);
    std::printf("SCENARIO GalleryMenu.ptr type=%s\n", res.c_str());
    sr.check(ptx && res == "table", "openGallery installs g_Menu.GalleryMenu.ptr");

    // Menu object callbacks: MenuInit() builds the button lists, GetMenuActive()
    // reports the menu as active through the Lua Menu class.
    e.clear();
    res.clear();
    bool mi = host.eval("local p=g_Menu.GalleryMenu.ptr; if not p then error('no ptr') end; p:MenuInit(); return 'ok'", &res, &e);
    std::printf("SCENARIO GalleryMenu:MenuInit ok=%d%s%s%s\n", mi ? 1 : 0, e.empty() ? "" : " err=[", e.c_str(),
                e.empty() ? "" : "]");
    sr.check(mi, "GalleryMenu:MenuInit() executes");
    e.clear();
    res.clear();
    bool ma = host.eval("local p=g_Menu.GalleryMenu.ptr; if not p then error('no ptr') end; return tostring(p:GetMenuActive())", &res, &e);
    std::printf("SCENARIO GalleryMenu:GetMenuActive ok=%d value=%s%s%s%s\n", ma ? 1 : 0, res.c_str(), e.empty() ? "" : " err=[",
                e.c_str(), e.empty() ? "" : "]");
    sr.check(ma && (res == "true" || res == "false"), "GalleryMenu:GetMenuActive() returns a boolean");

    // Tab menus: GalleryCgMenu / GallerySceneMenu / GalleryBgmMenu / GalleryNmsMenu
    // take the GalleryMenu object created by openGallery.
    static const char* tabs[] = {"GalleryCgMenu", "GallerySceneMenu", "GalleryBgmMenu", "GalleryNmsMenu"};
    for (const char* tab : tabs) {
        bool h = host.has_global(tab);
        e.clear();
        res.clear();
        std::string snippet = std::string("local p=g_Menu.GalleryMenu.ptr; if not p then error('no GalleryMenu ptr') end; ") +
                              tab + "(p); return 'ok'";
        bool tok = host.eval(snippet.c_str(), &res, &e);
        std::printf("SCENARIO %s(ptr) defined=%d ok=%d%s%s%s\n", tab, h ? 1 : 0, tok ? 1 : 0, e.empty() ? "" : " err=[",
                    e.c_str(), e.empty() ? "" : "]");
        sr.check(h && tok, (std::string(tab) + " executes on the GalleryMenu object").c_str());
    }

    // CG browser (Lua-implemented, builds the CG list UI).
    bool ok3 = host.call("openCgBrowser", {VNUM(0)}, &ret, &err);
    std::printf("SCENARIO openCgBrowser ok=%d%s%s%s\n", ok3 ? 1 : 0, err.empty() ? "" : " err=[", err.c_str(),
                err.empty() ? "" : "]");
    sr.check(ok3, "openCgBrowser callback executes without error");

    // Engine-side menu actions exposed as C bindings.
    std::string title_err;
    bool t_ok = host.call("GalleryTitle", {VNUM(0)}, nullptr, &title_err);
    std::printf("SCENARIO GalleryTitle ok=%d%s%s%s\n", t_ok ? 1 : 0, title_err.empty() ? "" : " err=[", title_err.c_str(),
                title_err.empty() ? "" : "]");
    sr.check(t_ok, "GalleryTitle engine action bound");
    std::string ot_err;
    bool ot_ok = host.call("openTitle", {VNUM(0)}, nullptr, &ot_err);
    std::printf("SCENARIO openTitle ok=%d%s%s%s\n", ot_ok ? 1 : 0, ot_err.empty() ? "" : " err=[", ot_err.c_str(),
                ot_err.empty() ? "" : "]");
    sr.check(ot_ok, "openTitle engine action bound");
}

void scenario_menu(vgemu::AdvhdLuaHost& host, ScenarioResult& sr) {
    std::string err;
    vgemu::AdvhdLuaValue ret;
    // Config pages + confirm callbacks (Lua-implemented menu entry points).
    static const char* names[] = {"makeMenuList", "openConfig", "getConfigText", "ConfigGetPageFileName",
                                  "ConfigGetPageKeyName", "initThumbnail"};
    for (const char* n : names) {
        bool h = host.has_global(n);
        std::printf("SCENARIO has %s=%d\n", n, h ? 1 : 0);
        sr.check(h, (std::string("function defined: ") + n).c_str());
    }
    bool ok = host.call("makeMenuList", {vgemu::AdvhdLuaValue::strv("GameTitle")}, &ret, &err);
    std::printf("SCENARIO makeMenuList ok=%d err=[%s]\n", ok ? 1 : 0, err.c_str());
    sr.check(ok, "makeMenuList('GameTitle') executes");
    // Drive executeProcess (engine -> Lua per-frame handler) with a few ids.
    for (int id : {100 + 19 /*TITLE*/, 100 + 16 /*RTSNAP*/, 100 + 9 /*MOUSEMOVE*/}) {
        err.clear();
        bool okp = host.call("executeProcess", {VNUM(id), VNUM(0)}, &ret, &err);
        std::printf("SCENARIO executeProcess(%d) ok=%d%s%s%s\n", id, okp ? 1 : 0, err.empty() ? "" : " err=[", err.c_str(),
                    err.empty() ? "" : "]");
        sr.check(okp, "executeProcess callback executes");
    }
}

void scenario_input(vgemu::AdvhdLuaHost& host, ScenarioResult& sr) {
    std::string err;
    vgemu::AdvhdLuaValue ret;
    // Engine input callbacks defined by LegacyGame.inc: onLButtonDown(x,y), onMouseMove(x,y), onKeyDown(code).
    bool has_btn = host.has_global("onLButtonDown");
    bool has_move = host.has_global("onMouseMove");
    bool has_key = host.has_global("onKeyDown");
    std::printf("SCENARIO callbacks onLButtonDown=%d onMouseMove=%d onKeyDown=%d\n", has_btn ? 1 : 0,
                has_move ? 1 : 0, has_key ? 1 : 0);
    sr.check(has_btn && has_move && has_key, "input callbacks defined by LegacyGame.inc");
    if (has_move) {
        bool ok = host.call("onMouseMove", {VNUM(640), VNUM(360)}, &ret, &err);
        std::printf("SCENARIO onMouseMove(640,360) ok=%d%s%s%s\n", ok ? 1 : 0, err.empty() ? "" : " err=[", err.c_str(),
                    err.empty() ? "" : "]");
        sr.check(ok, "onMouseMove callback executes");
    }
    if (has_btn) {
        bool ok = host.call("onLButtonDown", {VNUM(640), VNUM(360)}, &ret, &err);
        std::printf("SCENARIO onLButtonDown(640,360) ok=%d%s%s%s\n", ok ? 1 : 0, err.empty() ? "" : " err=[",
                    err.c_str(), err.empty() ? "" : "]");
        sr.check(ok, "onLButtonDown callback executes");
        ok = host.call("onLButtonUp", {VNUM(640), VNUM(360)}, &ret, &err);
        std::printf("SCENARIO onLButtonUp(640,360) ok=%d%s%s%s\n", ok ? 1 : 0, err.empty() ? "" : " err=[",
                    err.c_str(), err.empty() ? "" : "]");
        sr.check(ok, "onLButtonUp callback executes");
    }
    if (has_key) {
        bool ok = host.call("onKeyDown", {VNUM(13), VNUM(0)}, &ret, &err);
        std::printf("SCENARIO onKeyDown ok=%d%s%s%s\n", ok ? 1 : 0, err.empty() ? "" : " err=[", err.c_str(),
                    err.empty() ? "" : "]");
        sr.check(ok, "onKeyDown callback executes");
    }

    // Menu interaction dispatch: open the gallery, let the Lua Menu class
    // become interactive (enabled / effect off / g_menuExecute as the engine
    // does per frame), then drive the Menu callbacks. Hovering/clicking must
    // reach the engine layer bindings (layer param changes, sound, etc.).
    if (!host.has_global("openGallery")) return;
    std::string res, e;
    bool prep = host.eval(
        "openGallery(0); local p=g_Menu.GalleryMenu.ptr; if not p then error('no GalleryMenu ptr') end;"
        " p:MenuInit(); p.MenuInf.enabled=true; p.MenuInf.effect=false; g_menuExecute=true;"
        " return tostring(p:GetMenuMouseEnable())",
        &res, &e);
    std::printf("SCENARIO menu interactive prep ok=%d mouse_enable=%s%s%s%s\n", prep ? 1 : 0, res.c_str(),
                e.empty() ? "" : " err=[", e.c_str(), e.empty() ? "" : "]");
    sr.check(prep && res == "true", "GalleryMenu becomes interactive (GetMenuMouseEnable=true)");

    size_t cb = host.calls().size();
    size_t cok = host.callbacks_ok();
    e.clear();
    res.clear();
    bool disp = host.eval(
        "local p=g_Menu.GalleryMenu.ptr;"
        " p:MenuMouseMove('Gallery',0,100,200,0,true);"
        " p:MenuLButtonDown('Gallery',0,100,200,0,0,true);"
        " p:MenuLButtonUp('Gallery',0,100,200,0,0,true);"
        " p:MenuMouseMove('Gallery',0,300,400,0,true);"
        " p:MenuKeyDown('Gallery',13,0,true);"
        " return 'ok'",
        &res, &e);
    size_t delta = host.calls().size() - cb;
    std::printf("SCENARIO menu input dispatch ok=%d cb_ok_delta=%zu api_calls_delta=%zu%s%s%s\n", disp ? 1 : 0,
                host.callbacks_ok() - cok, delta, e.empty() ? "" : " err=[", e.c_str(), e.empty() ? "" : "]");
    sr.check(disp, "MenuMouseMove/MenuLButtonDown/MenuLButtonUp/MenuKeyDown execute");
    sr.check(delta > 0, "menu input dispatch reaches the engine API layer (layer/sound calls)");
}

// R12: end-to-end "Lua drives the title, engine holds the frame" scenario.
//   * Lua openTitle(0) -> GameTitle:MenuInit -> MenuLoadLayer -> lua_Layers
//     insertLayer/initSubLayer against real PNA assets read from the game arcs.
//   * AdvhdEngine steps the main loop; every frame the Lua layer graph is
//     rasterised and alpha-composited over the engine frame.
bool run_engine_scenario(vgemu::AdvhdLuaHost& host, ScenarioResult& sr, const std::string& dir, bool selftest,
                         int frames, const std::vector<int>& shots, const std::string& shot_prefix, int px, int py,
                         bool want_report) {
    std::string err;
    vgemu::AdvhdLuaValue ret;
    // Boot the legacy framework unless an earlier scenario already did.
    bool gchk = false;
    host.get_bool_global("g_checkInit", &gchk);
    if (!gchk) {
        host.call("checkInitVersion", {}, &ret, &err);
        host.call("initLegacyGame", {VNUM(0)}, &ret, &err);
    }
    if (host.has_global("makeMenuList")) host.call("makeMenuList", {vgemu::AdvhdLuaValue::strv("GameTitle")}, &ret, &err);
    bool ok = host.call("openTitle", {VNUM(0)}, &ret, &err);
    std::printf("ENGINE openTitle ok=%d%s%s%s\n", ok ? 1 : 0, err.empty() ? "" : " err=[", err.c_str(),
                err.empty() ? "" : "]");
    if (selftest) sr.check(ok, "engine: Lua openTitle(0) runs MenuInit against real PNA assets");
    std::string rep = host.layer_report();
    bool bound = rep.find("LAYER titleBase01") != std::string::npos && rep.find("asset=ok") != std::string::npos;
    if (want_report || selftest) std::printf("ENGINE layer_report:\n%s", rep.c_str());
    std::printf("ENGINE load_proc=[%s] sounds=%zu interrupts=%zu\n", host.load_proc().c_str(), host.sound_events().size(),
                host.interrupt_requests().size());
    if (selftest) sr.check(bound, "engine: titleBase01 bound to a real PNA (record-index sublayer mapping)");
    if (selftest) sr.check(host.load_proc() == "CastOffCall", "engine: initLegacyGame registered load proc CastOffCall");

    vgemu::GameSource src = vgemu::make_dir_source(dir);
    vgemu::AdvhdEngine eng;
    std::string eerr;
    bool started = eng.start(src, &eerr);
    std::printf("ENGINE start ok=%d%s%s%s\n", started ? 1 : 0, eerr.empty() ? "" : " err=[", eerr.c_str(),
                eerr.empty() ? "" : "]");
    if (!started) {
        if (selftest) sr.check(false, "engine: AdvhdEngine.start on game dir");
        return false;
    }
    if (selftest) sr.check(true, "engine: AdvhdEngine.start on game dir");

    // Standalone Lua layer rasterisation (deterministic, pure Lua-host pixels).
    int lw = 1280, lh = 720;
    std::vector<uint8_t> lua_rgba, lua_rgba2;
    vgemu::AdvhdLuaLayerStats ls;
    std::string linfo;
    bool rok = host.render_layers(lw, lh, lua_rgba, &ls, &linfo);
    host.render_layers(lw, lh, lua_rgba2, nullptr, nullptr);
    uint32_t lhash = lua_rgba.empty() ? 0 : hash_rgba(lua_rgba.data(), lua_rgba.size());
    uint32_t lhash2 = lua_rgba2.size() == lua_rgba.size() ? hash_rgba(lua_rgba2.data(), lua_rgba2.size()) : 0;
    std::printf("ENGINE lua_render ok=%d %s hash=%08x deterministic=%d\n", rok ? 1 : 0, linfo.c_str(), lhash,
                lhash == lhash2 ? 1 : 0);
    if (selftest) sr.check(ls.drawn > 0 && ls.drawn_pixels > 0, "engine: Lua layer graph rasterises real PNA pixels");
    if (selftest) sr.check(lhash == lhash2 && lhash != 0, "engine: Lua layer render is deterministic");

    if (frames <= 0) frames = selftest ? 12 : 30;
    uint32_t base_h = 0, comp_h = 0, prev_h = 0;
    int distinct = 0;
    for (int f = 1; f <= frames; ++f) {
        vgemu::Frame frame;
        vgemu::AudioChunk audio;
        bool rc = eng.step(frame, audio);
        // Engine -> Lua per-frame ticks (LUA_PROCESS_MOUSEMOVE = 100 + 9) + pointer hover.
        host.call("executeProcess", {VNUM(109), VNUM(0)}, nullptr, nullptr);
        if (px >= 0) host.call("onMouseMove", {VNUM(px), VNUM(py)}, nullptr, nullptr);
        std::vector<uint8_t> overlay;
        vgemu::AdvhdLuaLayerStats fst;
        host.render_layers(frame.width, frame.height, overlay, &fst, nullptr);
        std::vector<uint8_t> comp = frame.rgba;
        composite_over(comp, overlay);
        base_h = frame.rgba.empty() ? 0 : hash_rgba(frame.rgba.data(), frame.rgba.size());
        comp_h = comp.empty() ? 0 : hash_rgba(comp.data(), comp.size());
        uint32_t olh = overlay.empty() ? 0 : hash_rgba(overlay.data(), overlay.size());
        if (comp_h != prev_h) { ++distinct; prev_h = comp_h; }
        std::printf("ENGINE_FRAME f=%d %dx%d base_hash=%08x lua_hash=%08x comp_hash=%08x lua_drawn=%d lua_pixels=%d rc=%d\n",
                    f, frame.width, frame.height, base_h, olh, comp_h, fst.drawn, fst.drawn_pixels, rc ? 1 : 0);
        bool want = std::find(shots.begin(), shots.end(), f) != shots.end();
        if (want && !shot_prefix.empty()) {
            std::string p1 = shot_prefix + "_" + std::to_string(f) + ".png";
            std::string p2 = shot_prefix + "_lua_" + std::to_string(f) + ".png";
            bool s1 = save_rgba_png(p1, frame.width, frame.height, comp.data());
            bool s2 = save_rgba_png(p2, lw, lh, lua_rgba.data());
            std::printf("ENGINE_SHOT f=%d comp=%s saved=%d lua=%s saved=%d\n", f, p1.c_str(), s1 ? 1 : 0, p2.c_str(),
                        s2 ? 1 : 0);
        }
        if (!rc) break;
    }
    std::printf("ENGINE_SUMMARY frames=%d distinct_frames=%d base_hash=%08x lua_hash=%08x comp_hash=%08x lua_drawn=%d "
                "lua_pixels=%d host_calls=%d\n",
                frames, distinct, base_h, lhash, comp_h, ls.drawn, ls.drawn_pixels, host.stats().calls);
    if (selftest) sr.check(ls.drawn_pixels > 0 && comp_h != 0, "engine: per-frame composite over engine pixels");
    return true;
}

}  // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
#else
int main(int argc, char** argv) {
#endif
    if (argc < 2) {
        std::fprintf(stderr, "usage: harness_advhd_lua <Script.arc> [--run opts]\n");
        return 2;
    }
    std::string arc_path = to_utf8(argv[1]);
    std::vector<std::string> args;
    for (int i = 2; i < argc; ++i) args.push_back(to_utf8(argv[i]));
    bool run = false, quiet = false, gallery = false, menu = false, input = false, selftest = false;
    bool engine_mode = false, layer_report = false;
    int log_limit = 0, frames = 0, pointer_x = -1, pointer_y = -1;
    bool want_log = false;
    std::string shot_prefix;
    std::vector<int> shots;
    std::vector<std::string> evals;
    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--run") run = true;
        else if (args[i] == "--quiet") quiet = true;
        else if (args[i] == "--gallery") { gallery = true; run = true; }
        else if (args[i] == "--menu") { menu = true; run = true; }
        else if (args[i] == "--input") { input = true; run = true; }
        else if (args[i] == "--selftest") { selftest = true; run = true; }
        else if (args[i] == "--engine") { engine_mode = true; run = true; }
        else if (args[i] == "--layer-report") layer_report = true;
        else if (args[i] == "--frames" && i + 1 < args.size()) frames = to_int(args[++i]);
        else if (args[i] == "--shot-prefix" && i + 1 < args.size()) shot_prefix = args[++i];
        else if (args[i] == "--pointer" && i + 1 < args.size()) {
            std::string s = args[++i];
            if (std::sscanf(s.c_str(), "%d,%d", &pointer_x, &pointer_y) != 2) pointer_x = pointer_y = -1;
        } else if (args[i] == "--shots" && i + 1 < args.size()) {
            std::string s = args[++i];
            size_t p = 0;
            while (p < s.size()) {
                size_t c = s.find(',', p);
                std::string item = s.substr(p, c == std::string::npos ? std::string::npos : c - p);
                if (!item.empty()) shots.push_back(std::atoi(item.c_str()));
                if (c == std::string::npos) break;
                p = c + 1;
            }
        } else if (args[i] == "--actions") { /* actions are always printed */ }
        else if (args[i] == "--log") {
            want_log = true;
            if (i + 1 < args.size() && !args[i + 1].empty() && args[i + 1][0] >= '0' && args[i + 1][0] <= '9')
                log_limit = to_int(args[++i]);
        } else if (args[i] == "--eval" && i + 1 < args.size()) {
            evals.push_back(args[++i]);
        }
    }
    if (!run) return run_probe(arc_path);

    std::vector<std::pair<std::string, std::vector<uint8_t>>> members;
    if (!load_members(arc_path, members)) return 2;
    std::string game_dir = dir_of(arc_path);
    ArcReader arc_reader;
    bool reader_ok = false;
    // R12 engine mode: bind real game resources (arc reader + PNA logical-name
    // aliases) BEFORE the menu callbacks run.
    if (engine_mode) {
        reader_ok = arc_reader.open_dir(game_dir);
        std::printf("ENGINE reader dir=[%s] arcs=%zu ok=%d\n", game_dir.c_str(), arc_reader.arc_files.size(),
                    reader_ok ? 1 : 0);
    }
    vgemu::AdvhdLuaHost host;
    std::string err;
    host.set_members(members, &err);
    if (engine_mode) {
        ArcReader* rp = &arc_reader;
        host.set_resource_reader([rp](const std::string& arc, const std::string& file, std::vector<uint8_t>& out) {
            return rp->read(arc, file, out);
        });
        // Logical PNA names used by LegacyGame.inc map to the NMS members whose
        // record-index space the sublayer ids belong to (evidence: every
        // initSubLayer id of the title/config screens addresses a record of the
        // aliased member, including its kind-1/2 group markers).
        host.add_asset_alias("Sys_Title.pna", "sys_nms.pna");
        host.add_asset_alias("sys_no.pna", "sys_nms_no.pna");
        host.add_asset_alias("Sys_Config_Base.pna", "sys_config_base.pna");
    }
    bool started = host.start(&err);
    std::printf("HOST_START version=[%s] members=%zu started=%d chunk_errors=%d\n", vgemu::advhd_lua53_version(),
                members.size(), started ? 1 : 0, host.stats().chunk_errors);
    print_runs(host, quiet);
    print_stats(host);
    {
        std::string g;
        std::string order;
        for (const auto& r : host.chunk_runs()) order += (order.empty() ? "" : ",") + r.name;
        std::printf("HOST_ORDER [%s]\n", order.c_str());
    }

    ScenarioResult sr;
    if (started) {
        if (selftest || menu || input || gallery) {
            scenario_init(host, sr);
        }
        // R12 engine mode runs right after boot so the title screen is built
        // from a clean Lua state (openTitle -> GameTitle:MenuInit).
        if (engine_mode) {
            run_engine_scenario(host, sr, game_dir, selftest, frames, shots, shot_prefix, pointer_x, pointer_y,
                                layer_report);
        }
        if (selftest || menu) scenario_menu(host, sr);
        if (selftest || gallery) scenario_gallery(host, sr);
        if (selftest || input) scenario_input(host, sr);
        for (size_t i = 0; i < evals.size(); ++i) dump_eval(host, evals[i].c_str(), evals[i].c_str());
    }
    print_actions(host);
    if (want_log) print_log(host, log_limit);
    print_stats(host);
    if (selftest) {
        std::printf("SELFTEST_SUMMARY checks=%d passed=%d failed=%d\n", sr.checks, sr.passed, sr.checks - sr.passed);
        return sr.passed == sr.checks ? 0 : 1;
    }
    return started ? 0 : 1;
}
