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

#include <cstdio>
#include <cstdlib>
#include <cstring>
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
    int log_limit = 0;
    bool want_log = false;
    std::vector<std::string> evals;
    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--run") run = true;
        else if (args[i] == "--quiet") quiet = true;
        else if (args[i] == "--gallery") { gallery = true; run = true; }
        else if (args[i] == "--menu") { menu = true; run = true; }
        else if (args[i] == "--input") { input = true; run = true; }
        else if (args[i] == "--selftest") { selftest = true; run = true; }
        else if (args[i] == "--actions") { /* actions are always printed */ }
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
    vgemu::AdvhdLuaHost host;
    std::string err;
    host.set_members(members, &err);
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
