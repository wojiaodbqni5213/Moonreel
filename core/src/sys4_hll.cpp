// VGEmu core — System4 HLL (system library) implementations
// Clean-room implementations of the subset of System4 HLL libraries needed to
// start the games and draw their title / ADV screens. Unimplemented functions
// fall through to a logged default stub (see Vm::hll_call / note_missing).
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <random>

#include "vgemu/fsutil.h"
#include "vgemu/image_io.h"
#include "vgemu/soft_surface.h"
#include "vgemu/sys4_internal.h"

namespace vgemu {
namespace sys4 {

namespace {

// ---------------------------------------------------------------- image helpers
void ensure_image(Image& im, int w, int h) {
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (im.width != w || im.height != h || im.bgra.size() < (size_t)w * h * 4) {
        im.width = w;
        im.height = h;
        im.bgra.assign((size_t)w * h * 4, 0);
    }
}

inline void blend_px(Image& im, int x, int y, uint8_t sb, uint8_t sg, uint8_t sr, int sa) {
    if (x < 0 || y < 0 || x >= im.width || y >= im.height) return;
    if (sa <= 0) return;
    uint8_t* p = &im.bgra[((size_t)y * im.width + x) * 4];
    if (sa >= 255) {
        p[0] = sb;
        p[1] = sg;
        p[2] = sr;
        p[3] = 255;
        return;
    }
    // standard source-over (dest is opaque RGB unless it has alpha)
    int da = p[3];
    int ia = 255 - sa;
    int outa = sa + da * ia / 255;
    if (outa <= 0) {
        p[0] = p[1] = p[2] = p[3] = 0;
        return;
    }
    p[0] = (uint8_t)((sb * sa + p[0] * da * ia / 255) / outa);
    p[1] = (uint8_t)((sg * sa + p[1] * da * ia / 255) / outa);
    p[2] = (uint8_t)((sr * sa + p[2] * da * ia / 255) / outa);
    p[3] = (uint8_t)outa;
}

Image* dst_image(Vm& vm, int no) {
    GfxState* g = vm.gfx;
    if (!g) return nullptr;
    if (no < 0) {
        ensure_image(g->screen, g->width, g->height);
        return &g->screen;
    }
    auto& sp = g->sprites[no];
    sp.exists = true;
    if (!sp.img) sp.img = std::make_shared<Image>();
    return sp.img.get();
}

const Image* src_image(Vm& vm, int no) {
    GfxState* g = vm.gfx;
    if (!g) return nullptr;
    if (no < 0) return g->screen.bgra.empty() ? nullptr : &g->screen;
    auto it = g->sprites.find(no);
    if (it == g->sprites.end() || !it->second.img) return nullptr;
    return it->second.img.get();
}

void draw_rect(Vm& vm, int dst, int dx, int dy, const Image* src, int sx, int sy, int w, int h, int mode, int alpha) {
    // mode 0: copy (src alpha map applied for dest alpha-less surfaces via blend too)
    // mode 1: blend with alpha (0..255)
    // mode 2: copy using src alpha as mask over dest (BlendAMap)
    Image* d = dst_image(vm, dst);
    if (!d || !src || w <= 0 || h <= 0) return;
    if (alpha <= 0) return;
    for (int y = 0; y < h; y++) {
        int ty = dy + y, fy = sy + y;
        if (ty < 0 || ty >= d->height || fy < 0 || fy >= src->height) continue;
        for (int x = 0; x < w; x++) {
            int tx = dx + x, fx = sx + x;
            if (tx < 0 || tx >= d->width || fx < 0 || fx >= src->width) continue;
            const uint8_t* s = &src->bgra[((size_t)fy * src->width + fx) * 4];
            uint8_t* dp = &d->bgra[((size_t)ty * d->width + tx) * 4];
            int sa = src->has_alpha ? s[3] : 255;
            if (mode == 1) sa = sa * alpha / 255;
            else if (mode == 2) sa = s[3] * alpha / 255;
            if (mode == 0 && dst >= 0) {
                dp[0] = s[0];
                dp[1] = s[1];
                dp[2] = s[2];
                dp[3] = src->has_alpha ? s[3] : 255;
            } else if (sa >= 255) {
                dp[0] = s[0];
                dp[1] = s[1];
                dp[2] = s[2];
                dp[3] = 255;
            } else if (sa > 0) {
                if (d->bgra[((size_t)ty * d->width + tx) * 4 + 3] == 0) {
                    dp[0] = s[0];
                    dp[1] = s[1];
                    dp[2] = s[2];
                    dp[3] = (uint8_t)sa;
                } else {
                    blend_px(*d, tx, ty, s[0], s[1], s[2], sa);
                }
            }
        }
    }
}

// Priority of a CG archive file for overrides (higher wins):
//   3: *Ex.afa / *Ex.ald        (Rance9 2.0 patch extra archives, Rance9CGEx / Rance9FlatEx)
//   2: *追加*.afa / add / patch / chs / cn, Rance6 GA/GB/GZ (Chinese patch overlays over GM)
//   1: base archives
static int cg_archive_priority(const std::string& base_norm) {
    std::string b = base_norm;
    size_t sl = b.find_last_of('/');
    if (sl != std::string::npos) b = b.substr(sl + 1);
    auto has = [&](const char* x) { return b.find(x) != std::string::npos; };
    if (has("ex.afa") || has("ex.ald") || has("_ex.") || has("cgex") || has("flatex")) return 3;
    if (has("\xe8\xbf\xbd\xe5\x8a\xa0") /* UTF-8 追加 */ || has("add") || has("patch") || has("chs") || has("_cn")) return 2;
    if (has("rance6ga") || has("rance6gb") || has("rance6gz")) return 2;  // patch overlay ALDs (GM is the renamed original)
    return 1;
}

bool load_cg_by_number(Vm& vm, int cg_no, Image& out) {
    std::string err;
    struct Cand { const Archive* ar; std::string base; int prio; };
    std::vector<Cand> cands;
    // AFA CG archives
    for (const auto& ar : vm.ars.archives) {
        if (ar.kind != 0) continue;
        std::string p = sys4_norm_name(ar.path);
        size_t sl = p.find_last_of('/');
        std::string base = sl == std::string::npos ? p : p.substr(sl + 1);
        if (base.find("cg") == std::string::npos) continue;
        if (base.find("cgpact") != std::string::npos) continue;
        cands.push_back({&ar, base, cg_archive_priority(base)});
    }
    // CG ALD archives (e.g. Rance6 *GA.ald / *GB.ald / *GM.ald / *GZ.ald)
    for (const auto& ar : vm.ars.archives) {
        if (ar.kind != 1) continue;
        std::string p = sys4_norm_name(ar.path);
        size_t sl = p.find_last_of('/');
        std::string base = sl == std::string::npos ? p : p.substr(sl + 1);
        bool cg_ald = base.find("ga.ald") != std::string::npos || base.find("gm.ald") != std::string::npos ||
                      base.find("gz.ald") != std::string::npos || base.find("gb.ald") != std::string::npos ||
                      base.find("cg.ald") != std::string::npos;
        if (!cg_ald) continue;
        cands.push_back({&ar, base, cg_archive_priority(base)});
    }
    // Stable: higher priority (patch) first; original scan order within same priority.
    std::stable_sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) { return a.prio > b.prio; });
    for (const auto& c : cands) {
        std::vector<uint8_t> data;
        bool got = false;
        if (c.ar->kind == 0) got = vm.ars.read_afa_number(c.base, cg_no, data);
        else got = vm.ars.read_ald_number(c.base, cg_no, data);
        if (got && decode_sys4_image(data, out, &err)) return true;
    }
    return false;
}

// ---------------------------------------------------------------- soft text
void draw_text_into(Image& img, int x, int y, const std::string& text, int size, uint32_t color, int edge_w,
                    uint32_t edge_color) {
    SoftSurface surf;
    surf.width = img.width;
    surf.height = img.height;
    surf.rgba.resize((size_t)img.width * img.height * 4);
    // convert BGRA -> RGBA
    for (size_t i = 0; i < (size_t)img.width * img.height; i++) {
        surf.rgba[i * 4 + 0] = img.bgra[i * 4 + 2];
        surf.rgba[i * 4 + 1] = img.bgra[i * 4 + 1];
        surf.rgba[i * 4 + 2] = img.bgra[i * 4 + 0];
        surf.rgba[i * 4 + 3] = img.bgra[i * 4 + 3];
    }
    // built-in tiny ASCII 5x7 fallback if no raster is injected
    SoftGlyphRaster raster = [](uint32_t cp, int sz, SoftGlyph& g) -> bool {
        if (cp >= 0x80) return false;
        g.width = sz / 2 + 1;
        g.height = sz;
        g.alpha.assign((size_t)g.width * g.height, 0);
        // draw a simple hollow box for non-ASCII-less: use 5x7 bitmap font for A-Z0-9 basic
        static const uint8_t fontDummy = 0;
        (void)fontDummy;
        // minimal 5x7 glyphs for digits/uppercase would be verbose; fallback draws block
        for (int yy = 1; yy < sz - 1; yy++)
            for (int xx = 1; xx < g.width - 1; xx++) {
                if (yy == 1 || yy == sz - 2 || xx == 1 || xx == g.width - 2) g.alpha[yy * g.width + xx] = 160;
            }
        return true;
    };
    SoftTextStyle st;
    st.size = size;
    st.r = (uint8_t)(color & 0xff);
    st.g = (uint8_t)((color >> 8) & 0xff);
    st.b = (uint8_t)((color >> 16) & 0xff);
    st.a = 255;
    if (edge_w > 0) {
        SoftTextStyle es = st;
        es.r = (uint8_t)(edge_color & 0xff);
        es.g = (uint8_t)((edge_color >> 8) & 0xff);
        es.b = (uint8_t)((edge_color >> 16) & 0xff);
        for (int oy = -edge_w; oy <= edge_w; oy++)
            for (int ox = -edge_w; ox <= edge_w; ox++)
                if (ox || oy) soft_draw_text(surf, raster, text, x + ox, y + oy, 0, es);
    }
    soft_draw_text(surf, raster, text, x, y, 0, st);
    for (size_t i = 0; i < (size_t)img.width * img.height; i++) {
        uint8_t a = surf.rgba[i * 4 + 3];
        if (a) {
            img.bgra[i * 4 + 0] = surf.rgba[i * 4 + 2];
            img.bgra[i * 4 + 1] = surf.rgba[i * 4 + 1];
            img.bgra[i * 4 + 2] = surf.rgba[i * 4 + 0];
            img.bgra[i * 4 + 3] = 255;
        }
    }
}

std::recursive_mutex& dummy_gfx_mu() {
    static std::recursive_mutex m;
    return m;
}

std::mt19937& rng() {
    static std::mt19937 r(12345);
    return r;
}

bool contains_ci(const std::string& s, const char* needle) {
    std::string n = needle;
    std::string ls = s;
    for (auto& c : ls) c = (char)std::tolower((unsigned char)c);
    for (auto& c : n) c = (char)std::tolower((unsigned char)c);
    return ls.find(n) != std::string::npos;
}

}  // namespace

// ================================================================ dispatcher
bool Vm::hll_impl(int libno, int fno) {
    // AIN v11+ (System4.2): generic Array / String libraries and friends.
    if (ain.version >= 11 && hll_impl_v11(libno, fno)) return true;
    const std::string& lib = ain.libs[libno].name;
    const std::string& fn = ain.libs[libno].funcs[fno].name;
    HllState& s = *hs;
    GfxState* g = gfx;
    std::unique_lock<std::recursive_mutex> glk(g ? g->mu : dummy_gfx_mu());
    auto set_surface = [&](int no, int w, int h) -> Image* {
        Image* im = dst_image(*this, no);
        if (im && w > 0 && h > 0) ensure_image(*im, w, h);
        return im;
    };

    // ---------------- Math ----------------
    if (lib == "Math") {
        const double D2R = 3.14159265358979323846 / 180.0;
        if (fn == "Cos") { ret_float((float)std::cos(hfloat(0) * D2R)); return true; }
        if (fn == "Sin") { ret_float((float)std::sin(hfloat(0) * D2R)); return true; }
        if (fn == "Tan") { ret_float((float)std::tan(hfloat(0) * D2R)); return true; }
        if (fn == "Sqrt") { ret_float(std::sqrt(std::max(0.0f, hfloat(0)))); return true; }
        if (fn == "Asin") { ret_float((float)(std::asin(std::clamp(hfloat(0), -1.0f, 1.0f)) / D2R)); return true; }
        if (fn == "Acos") { ret_float((float)(std::acos(std::clamp(hfloat(0), -1.0f, 1.0f)) / D2R)); return true; }
        if (fn == "Atan") { ret_float((float)(std::atan(hfloat(0)) / D2R)); return true; }
        if (fn == "Atan2") { ret_float((float)(std::atan2(hfloat(0), hfloat(1)) / D2R)); return true; }
        if (fn == "Abs") { ret_int(std::abs(hint(0))); return true; }
        if (fn == "AbsF") { ret_float(std::fabs(hfloat(0))); return true; }
        if (fn == "Pow") { ret_float((float)std::pow(hfloat(0), hfloat(1))); return true; }
        if (fn == "Log") { ret_float((float)std::log(hfloat(0))); return true; }
        if (fn == "Log10") { ret_float((float)std::log10(hfloat(0))); return true; }
        if (fn == "Ceil") { ret_int((int32_t)std::ceil(hfloat(0))); return true; }
        if (fn == "Floor") { ret_int((int32_t)std::floor(hfloat(0))); return true; }
        if (fn == "SetSeed") { rng().seed((uint32_t)hint(0)); ret_void(); return true; }
        if (fn == "SetSeedByCurrentTime") { rng().seed((uint32_t)std::time(nullptr)); ret_void(); return true; }
        if (fn == "Rand") { ret_int((int32_t)(rng()() & 0x7fffffff)); return true; }
        if (fn == "RandF") { std::uniform_real_distribution<float> d(0.0f, 1.0f); ret_float(d(rng())); return true; }
        if (fn == "Min") { ret_int(std::min(hint(0), hint(1))); return true; }
        if (fn == "Max") { ret_int(std::max(hint(0), hint(1))); return true; }
        if (fn == "MinF") { ret_float(std::min(hfloat(0), hfloat(1))); return true; }
        if (fn == "MaxF") { ret_float(std::max(hfloat(0), hfloat(1))); return true; }
        if (fn == "Swap") { int32_t t = href_i(0); href_i(0) = href_i(1); href_i(1) = t; ret_void(); return true; }
        if (fn == "SwapF") { float t = href_f(0); href_setf(0, href_f(1)); href_setf(1, t); ret_void(); return true; }
        return false;
    }

    // ---------------- SystemService ----------------
    if (lib == "SystemService") {
        if (fn == "GetMixerNumof") { ret_int(8); return true; }
        if (fn == "GetMixerName") { set_str(hargs[1].raw, "Master"); ret_bool(true); return true; }
        if (fn == "GetMixerVolume" || fn == "GetMixerDefaultVolume") { href_i(1) = 100; ret_bool(true); return true; }
        if (fn == "GetMixerMute") { href_i(1) = 0; ret_bool(true); return true; }
        if (fn == "SetMixerName" || fn == "SetMixerVolume" || fn == "SetMixerMute") { ret_bool(true); return true; }
        if (fn == "GetGameVersion") { ret_int(ain.gver ? ain.gver : 100); return true; }
        if (fn == "GetGameName") { set_str(hargs[0].raw, sys4_from_utf8(game_name, encoding)); ret_void(); return true; }
        if (fn == "GetGameFolderPath") { set_str(hargs[0].raw, root_dir); ret_void(); return true; }
        if (fn == "GetViewWidth" || fn == "GetScreenWidth") { ret_int(g ? g->width : 800); return true; }
        if (fn == "GetViewHeight" || fn == "GetScreenHeight") { ret_int(g ? g->height : 600); return true; }
        if (fn == "IsFullScreen") { ret_bool(false); return true; }
        if (fn == "GetUsePower2Texture") { ret_bool(false); return true; }
        if (fn == "GetAntiAliasingMode" || fn == "GetWaitVSyncMode") { ret_int(0); return true; }
        if (fn == "GetWindowSetting" || fn == "GetMouseCursorConfig") { if (hargs.size() > 1) href_i(1) = 0; ret_bool(true); return true; }
        if (fn == "GetDate") {
            std::time_t t = std::time(nullptr);
            std::tm tm{};
#ifdef _WIN32
            localtime_s(&tm, &t);
#else
            localtime_r(&t, &tm);
#endif
            if (hargs.size() >= 4) { href_i(0) = tm.tm_year + 1900; href_i(1) = tm.tm_mon + 1; href_i(2) = tm.tm_mday; href_i(3) = tm.tm_wday; }
            ret_void();
            return true;
        }
        if (fn == "GetTime") {
            std::time_t t = std::time(nullptr);
            std::tm tm{};
#ifdef _WIN32
            localtime_s(&tm, &t);
#else
            localtime_r(&t, &tm);
#endif
            if (hargs.size() >= 3) { href_i(0) = tm.tm_hour; href_i(1) = tm.tm_min; href_i(2) = tm.tm_sec; }
            ret_void();
            return true;
        }
        if (fn == "IsResetOnce" || fn == "IsExistPlayingManual" || fn == "IsExistSystemMessage") { ret_bool(false); return true; }
        if (fn == "PopSystemMessage") { ret_bool(false); return true; }
        if (fn == "Debug_GetUseVideoMemorySize") { ret_int(64 * 1024 * 1024); return true; }
        if (fn == "UpdateView" || fn == "ChangeNormalScreen" || fn == "ChangeFullScreen" || fn == "InitMainWindowPosAndSize" ||
            fn == "SetUsePower2Texture" || fn == "SetAntiAliasingMode" || fn == "SetWaitVSyncMode" || fn == "SetWindowSetting" ||
            fn == "SetMouseCursorConfig" || fn == "MoveMouseCursorPosImmediately" || fn == "SetHideMouseCursorByGame" ||
            fn == "RestrainScreensaver" || fn == "OpenPlayingManual") { ret_bool(true); return true; }
        if (fn == "GetHideMouseCursorByGame" || fn == "RunProgram" || fn == "IsOpenedMutex") { ret_bool(false); return true; }
        // Built-in "trial / integrity" helpers used by several AliceSoft titles.
        if (fn == "Rance0123456789") { set_str(hargs[0].raw, "-RANCE010ECNAR-"); ret_void(); return true; }
        if (fn == "XXXXX01XXXXXXXX") { set_str(hargs[0].raw, "RANCE01RANCEKAKKOII"); ret_void(); return true; }
        if (fn == "Rance96161988") { set_str(hargs[0].raw, "=Rance99/RANCE99="); ret_void(); return true; }
        if (fn == "Test") { set_str(hargs[0].raw, "DELETE ALL 758490275489207548093"); ret_void(); return true; }
        if (fn == "DRPKT") { set_str(hargs[0].raw, "DRPKT QWERTY NUFUAUEO 75849027582754829"); ret_void(); return true; }
        if (fn == "XXX") { set_str(hargs[0].raw, "FORMAT HDD ERASE 578205024758284076520478254092784789752384758204687293"); ret_void(); return true; }
        return false;
    }

    // ---------------- IbisInputEngine / input ----------------
    if (lib == "IbisInputEngine") {
        if (fn == "Mouse_GetPos") {
            if (hargs.size() >= 2) { href_i(0) = mouse_x; href_i(1) = mouse_y; }
            ret_bool(true);
            return true;
        }
        if (fn == "Mouse_MovePosImmediately") { mouse_x = hint(0); mouse_y = hint(1); ret_bool(true); return true; }
        if (fn == "Mouse_HideCursorByGame") { ret_bool(true); return true; }
        if (fn == "Mouse_IsHideCursorByGame") { ret_bool(false); return true; }
        if (fn == "Mouse_HideByStepMessage" || fn == "MouseWheel_ClearCount") { mouse_wheel = 0; ret_void(); return true; }
        if (fn == "MouseWheel_GetCount") { if (hargs.size() >= 2) { href_i(0) = 0; href_i(1) = 0; } ret_void(); return true; }
        if (fn == "Key_IsDown") {
            int kc = hint(0);
            bool down = (kc >= 0 && kc < 256) ? key_state[kc] != 0 : false;
            ret_bool(down || (auto_mode && (kc == 0x1c || kc == 0x0d || kc == 0x20)));
            return true;
        }
        if (fn == "Joystick_ClearCaptureFlag") { ret_void(); return true; }
        if (fn == "Joystick_GetNumofDevice") { ret_int(0); return true; }
        if (fn == "Joystick_IsKeyDown") { ret_bool(false); return true; }
        if (fn == "Joystick_GetAxis") { ret_float(0.0f); return true; }
        if (fn == "GetKeyState" || fn == "Keyboard_GetState") { ret_bool(false); return true; }
        return false;
    }

    // ---------------- FileOperation / File / File2 / TextFile / VSFile ----------------
    if (lib == "FileOperation") {
        if (fn == "ExistFile") {
            std::string nm = hutf8(0);
            bool ex = ars.file_exists(nm) || path_exists_utf8(root_dir + "/" + nm);
            ret_bool(ex);
            return true;
        }
        if (fn == "ExistFolder") { ret_bool(path_exists_utf8(root_dir + "/" + hutf8(0))); return true; }
        if (fn == "GetFileSize") {
            std::vector<uint8_t> d;
            if (ars.read_file(hutf8(0), d)) { ret_int((int32_t)d.size()); return true; }
            uint64_t sz = 0;
            if (file_size_utf8(root_dir + "/" + hutf8(0), sz)) { ret_int((int32_t)sz); return true; }
            ret_int(0);
            return true;
        }
        if (fn == "GetFileCreationTime" || fn == "GetFileLastAccessTime" || fn == "GetFileLastWriteTime") { ret_int(0); return true; }
        if (fn == "CreateFolder" || fn == "DeleteFile" || fn == "DeleteFolder" || fn == "CopyFile") { ret_bool(false); return true; }
        return false;
    }
    if (lib == "File" || lib == "File2" || lib == "VSFile" || lib == "TextFile" || fn == "TextFileWriter") {
        // Not needed for the title path; minimal defaults
        if (fn == "Exist" || fn == "IsExist") { ret_bool(ars.file_exists(hutf8(0))); return true; }
        return false;
    }

    // ---------------- AFAFactory / CGManager ----------------
    if (lib == "AFAFactory") {
        if (fn == "IsExistArchive") { ret_bool(ars.find_archive(hutf8(0)) != nullptr); return true; }
        if (fn == "LoadArchive") {
            // type 2 = CG, type 3 = Flat; archives are already scanned
            const Archive* a = ars.find_archive(hutf8(1));
            ret_bool(a != nullptr);
            return true;
        }
        if (fn == "GetCountOfData") {
            ret_int((int32_t)ars.archives.size());
            return true;
        }
        if (fn == "SearchTitle" || fn == "PrefixSearchTitle" || fn == "SuffixSearchTitle") { ret_int(-1); return true; }
        if (fn == "GetTitleByIndex") {
            if (hargs.size() > 1) set_str(hargs[1].raw, "");
            ret_void();
            return true;
        }
        return false;
    }
    if (lib == "CGManager") {
        if (fn == "Init") { ret_bool(true); return true; }
        if (fn == "LoadArchive") { ret_bool(ars.find_archive(hutf8(0)) != nullptr); return true; }
        if (fn == "IsExist") { ret_bool(ars.file_exists(hutf8(0))); return true; }
        if (fn == "GetInfo") {
            std::vector<uint8_t> d;
            Image im;
            bool ok = ars.read_file(hutf8(0), d) && decode_sys4_image(d, im);
            if (hargs.size() >= 6) {
                href_i(1) = ok ? im.width : 0;
                href_i(2) = ok ? im.height : 0;
                href_i(3) = 24;
                href_i(4) = ok ? 1 : 0;
                href_i(5) = ok && im.has_alpha ? 1 : 0;
            }
            ret_void();
            return true;
        }
        return false;
    }

    // ---------------- OutputLog / MsgSkip / PassRegister / CommonSystemData / misc ----------------
    if (lib == "OutputLog") {
        if (fn == "Create") { ret_int(1); return true; }
        if (fn == "Output" || fn == "EnableAutoSave" || fn == "DisableAutoSave" || fn == "Clear" || fn == "Save") { ret_int(1); return true; }
        return false;
    }
    if (lib == "MsgLogManager") {
        // Message-log bookkeeping (Rance6/Rance7): no persistent log needed.
        if (fn == "AddInt" || fn == "AddString" || fn == "SetLineMax") { ret_void(); return true; }
        if (fn == "GetString") { if (hargs.size() > 1) set_str(hargs[1].raw, ""); ret_void(); return true; }
        if (fn == "Numof" || fn == "GetType" || fn == "GetInt" || fn == "Save" || fn == "Load" || fn == "GetInterface") { ret_int(0); return true; }
        return false;
    }
    if (lib == "DrawPluginManager") {
        if (fn == "Load") { ret_bool(true); return true; }
        if (fn == "IsLoad") { ret_bool(true); return true; }
        return false;
    }
    if (lib == "MsgSkip") { ret_int(0); return true; }
    if (lib == "PassRegister") {
        if (fn == "ExistNumber" || fn == "ExistText") { ret_bool(false); return true; }
        if (fn == "RegistNumber" || fn == "RegistText") { ret_bool(true); return true; }
        ret_bool(true);
        return true;
    }
    if (lib == "CommonSystemData") {
        if (fn.rfind("Get", 0) == 0 && hargs.size() >= 1) {
            if (fn == "GetDataInt") { href_i(1) = 0; ret_bool(true); return true; }
            if (fn == "GetDataFloat") { href_setf(1, 0.0f); ret_bool(true); return true; }
            if (fn == "GetDataString") { if (hargs.size() > 2) set_str(hargs[2].raw, ""); ret_bool(true); return true; }
            if (fn == "GetDataBool") { href_i(1) = 0; ret_bool(true); return true; }
        }
        if (fn.rfind("Set", 0) == 0 || fn == "LoadAtStartup") { ret_bool(true); return true; }
        return false;
    }
    if (lib == "MarmotModelEngine" || lib == "DrawPluginManager" || lib == "InstallInfo") {
        if (fn == "IsInstalledGame") { ret_bool(true); return true; }
        return false;
    }
    if (lib == "AliceLogo" || lib == "AliceLogo2" || lib == "AliceLogo3" || lib == "AliceLogo4" || lib == "AliceLogo5") {
        if (fn == "Run") { glk.unlock(); wait_frames(30); ret_int(1); return true; }
        if (fn == "Init" || fn == "SetWaveNum") { ret_int(1); return true; }
        return false;
    }
    if (lib == "Confirm" || lib == "Confirm2" || lib == "Confirm3") {
        // Copy-protection / key-file checks: report "present and valid".
        if (fn == "CheckProtectFile" || fn == "ExistKeyFile" || fn == "CreateKeyFile" || fn == "Init") { ret_int(1); return true; }
        if (fn == "GetDrive") { ret_int(0); return true; }
        ret_int(1);
        return true;
    }
    if (lib == "KiwiSoundEngine" || lib == "MusicSystem" || lib == "Sound2ex") {
        if (fn == "Music_IsPlay" || fn == "Music_IsFade" || fn == "Music_IsPause" || fn == "Sound_IsPlay" || fn == "Sound_IsFade")
            { ret_int(0); return true; }
        if (fn == "Music_IsExist" || fn == "Sound_IsExist") { ret_int(1); return true; }
        if (fn == "GetFreeID" || fn == "GetFreeSeID" || fn == "Sound_GetUnuseChannel" || fn == "GetFreeNum") { ret_int(0); return true; }
        if (fn == "GetMixerNumof") { ret_int(8); return true; }
        ret_int(1);
        return true;
    }
    if (lib == "InputString") { return false; }
    if (lib == "CrayfishLogViewer" || lib == "MainEXFile" || lib == "Sys43VM" || lib == "Clipboard" || lib == "HTTPDownloader") {
        if (fn == "IsExist" || fn == "IsOpenedViewer") { ret_bool(false); return true; }
        return false;
    }

    // ---------------- DrawGraph (and simple DrawGraph4 / DrawGraph2 variants) ----------------
    if (lib == "DrawGraph" || lib.rfind("DrawGraph", 0) == 0) {
        auto A = [&](int i) -> int { return i < (int)hargs.size() ? hint(i) : 0; };
        if (fn == "Fill" || fn == "FillScreen") {
            int dst = A(0), x = A(1), y = A(2), w = A(3), h = A(4), r = A(5), g_ = A(6), b = A(7);
            Image* im = dst_image(*this, dst);
            if (im) {
                for (int yy = std::max(0, y); yy < std::min(im->height, y + h); yy++)
                    for (int xx = std::max(0, x); xx < std::min(im->width, x + w); xx++) {
                        uint8_t* p = &im->bgra[((size_t)yy * im->width + xx) * 4];
                        p[0] = (uint8_t)b; p[1] = (uint8_t)g_; p[2] = (uint8_t)r; p[3] = 255;
                    }
            }
            ret_void();
            return true;
        }
        if (fn == "FillAlphaColor" || fn == "FillWithAlpha") {
            int dst = A(0), x = A(1), y = A(2), w = A(3), h = A(4), r = A(5), g_ = A(6), b = A(7);
            int rate = hargs.size() > 8 ? A(8) : (fn == "FillAlphaColor" ? 255 : A(8));
            Image* im = dst_image(*this, dst);
            if (im) {
                for (int yy = std::max(0, y); yy < std::min(im->height, y + h); yy++)
                    for (int xx = std::max(0, x); xx < std::min(im->width, x + w); xx++)
                        blend_px(*im, xx, yy, (uint8_t)b, (uint8_t)g_, (uint8_t)r, rate);
            }
            ret_void();
            return true;
        }
        if (fn == "FillAMap" || fn == "FillAMapOverBorder" || fn == "FillAMapUnderBorder") {
            int dst = A(0), x = A(1), y = A(2), w = A(3), h = A(4), a = A(5);
            Image* im = dst_image(*this, dst);
            if (im) {
                for (int yy = std::max(0, y); yy < std::min(im->height, y + h); yy++)
                    for (int xx = std::max(0, x); xx < std::min(im->width, x + w); xx++)
                        blend_px(*im, xx, yy, 0, 0, 0, a);
            }
            ret_void();
            return true;
        }
        if (fn == "Copy" || fn == "CopyBright" || fn == "CopyAMap" || fn == "CopySprite" || fn == "CopyColorReverse") {
            int dst = A(0), dx = A(1), dy = A(2), src = A(3), sx = A(4), sy = A(5), w = A(6), h = A(7);
            const Image* si = src_image(*this, src);
            if (si) draw_rect(*this, dst, dx, dy, si, sx, sy, w, h, fn == "Copy" ? 0 : 1, fn == "CopyAMap" ? 255 : 255);
            ret_void();
            return true;
        }
        if (fn == "Blend" || fn == "BlendAMap" || fn == "BlendAMapAlpha" || fn == "BlendSrcBright" || fn == "BlendScreen" ||
            fn == "BlendScreenAlpha" || fn == "BlendMultiply" || fn == "BlendAddSatur" || fn == "BlendAMapBright" ||
            fn == "BlendAMapSrcOnly" || fn == "CopyWithAlphaMap" || fn == "CopyWithAlphaMap") {
            int dst = A(0), dx = A(1), dy = A(2), src = A(3), sx = A(4), sy = A(5), w = A(6), h = A(7);
            int alpha = 255;
            if (fn == "Blend") alpha = A(8);
            if (fn == "BlendAMapAlpha" || fn == "BlendScreenAlpha") alpha = A(8);
            if (fn == "BlendAMapBright") alpha = 255;
            const Image* si = src_image(*this, src);
            if (si) draw_rect(*this, dst, dx, dy, si, sx, sy, w, h, 1, alpha);
            ret_void();
            return true;
        }
        if (fn == "CopyStretch" || fn == "CopyStretchBlend" || fn == "CopyStretchInterp" || fn == "CopyStretchBlendAMap" ||
            fn == "CopyStretchAMap") {
            int dst = A(0), dx = A(1), dy = A(2), dw = A(3), dh = A(4), src = A(5), sx = A(6), sy = A(7), sw = A(8), sh = A(9);
            const Image* si = src_image(*this, src);
            Image* di = dst_image(*this, dst);
            int alpha = fn == "CopyStretchBlend" ? A(10) : 255;
            if (si && di && sw > 0 && sh > 0 && dw > 0 && dh > 0) {
                for (int y = 0; y < dh; y++) {
                    for (int x = 0; x < dw; x++) {
                        int fx = sx + x * sw / dw, fy = sy + y * sh / dh;
                        if (fx < 0 || fy < 0 || fx >= si->width || fy >= si->height) continue;
                        const uint8_t* spx = &si->bgra[((size_t)fy * si->width + fx) * 4];
                        int sa = si->has_alpha ? spx[3] : 255;
                        if (fn == "CopyStretchBlend") sa = sa * alpha / 255;
                        blend_px(*di, dx + x, dy + y, spx[0], spx[1], spx[2], sa);
                    }
                }
            }
            ret_void();
            return true;
        }
        if (fn == "CopyReduce") {
            int dst = A(0), dx = A(1), dy = A(2), dw = A(3), dh = A(4), src = A(5), sx = A(6), sy = A(7), sw = A(8), sh = A(9);
            const Image* si = src_image(*this, src);
            Image* di = dst_image(*this, dst);
            if (si && di && sw > 0 && sh > 0 && dw > 0 && dh > 0) {
                for (int y = 0; y < dh; y++)
                    for (int x = 0; x < dw; x++) {
                        int fx = sx + x * sw / dw, fy = sy + y * sh / dh;
                        if (fx < 0 || fy < 0 || fx >= si->width || fy >= si->height) continue;
                        const uint8_t* spx = &si->bgra[((size_t)fy * si->width + fx) * 4];
                        blend_px(*di, dx + x, dy + y, spx[0], spx[1], spx[2], si->has_alpha ? spx[3] : 255);
                    }
            }
            ret_void();
            return true;
        }
        if (fn == "DrawLine") {
            int dst = A(0), x0 = A(1), y0 = A(2), x1 = A(3), y1 = A(4), r = A(5), g_ = A(6), b = A(7);
            Image* di = dst_image(*this, dst);
            if (di) {
                int dx = std::abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
                int dy = -std::abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
                int err = dx + dy;
                for (;;) {
                    if (x0 >= 0 && y0 >= 0 && x0 < di->width && y0 < di->height) {
                        uint8_t* p = &di->bgra[((size_t)y0 * di->width + x0) * 4];
                        p[0] = (uint8_t)b; p[1] = (uint8_t)g_; p[2] = (uint8_t)r; p[3] = 255;
                    }
                    if (x0 == x1 && y0 == y1) break;
                    int e2 = 2 * err;
                    if (e2 >= dy) { err += dy; x0 += sx; }
                    if (e2 <= dx) { err += dx; y0 += sy; }
                }
            }
            ret_void();
            return true;
        }
        if (fn == "GetPixelColor") {
            int surf = A(0), x = A(1), y = A(2);
            const Image* si = src_image(*this, surf);
            if (si && x >= 0 && y >= 0 && x < si->width && y < si->height) {
                const uint8_t* p = &si->bgra[((size_t)y * si->width + x) * 4];
                href_i(3) = p[2]; href_i(4) = p[1]; href_i(5) = p[0];
                ret_bool(true);
            } else ret_bool(false);
            return true;
        }
        if (fn == "GetAlphaColor") {
            int surf = A(0), x = A(1), y = A(2);
            const Image* si = src_image(*this, surf);
            if (si && x >= 0 && y >= 0 && x < si->width && y < si->height) {
                href_i(3) = si->bgra[((size_t)y * si->width + x) * 4 + 3];
                ret_bool(true);
            } else ret_bool(false);
            return true;
        }
        if (fn == "SetFontSize") { s.msg_font_size = hint(0); ret_void(); return true; }
        if (fn == "GetFontSize") { ret_int(s.msg_font_size); return true; }
        if (fn == "SetFontName" || fn == "SetFontWeight" || fn == "SetFontUnderline" || fn == "SetFontStrikeOut" || fn == "SetFontSpace") {
            ret_void();
            return true;
        }
        if (fn == "GetFontName") { ret_string(""); return true; }
        if (fn == "SetFontColor") { ret_void(); return true; }
        if (fn == "GetFontColor") { if (hargs.size() >= 3) { href_i(0) = 255; href_i(1) = 255; href_i(2) = 255; } ret_void(); return true; }
        if (fn == "BrightDestOnly" || fn == "FillMultiply" || fn == "FillOverlay" || fn == "FillOverlayAlpha" || fn == "BlendUseAMapColor" ||
            fn == "CopyBright" || fn == "CopyReverseLR" || fn == "CopyReverseUD") { ret_void(); return true; }
        return false;
    }

    // ---------------- sprite engines: SACT2 / StoatSpriteEngine / ChipmunkSpriteEngine / LoadCG ----------------
    if (lib == "SACT2" || lib == "StoatSpriteEngine" || lib == "ChipmunkSpriteEngine" || lib == "LoadCG" || lib == "AliceLogo" ||
        lib == "AnteaterADVEngine") {
        auto A = [&](int i) -> int { return i < (int)hargs.size() ? hint(i) : 0; };
        if (fn == "Init") { ret_int(1); return true; }
        // Screen effects / joypad flags / number formatting used by Rance7's title.
        // Effect: report "not running" (same value the generic missing-HLL default produced).
        if (fn == "Effect") { ret_int(0); return true; }
        if (fn == "Joypad_ClearKeyDownFlag") { ret_void(); return true; }
        if (fn == "IntToHankaku") {
            // IntToHankaku(ref string s, int value, int figures, bool zeroPadding)
            int32_t val = hargs.size() > 1 ? hint(1) : 0;
            int figs = hargs.size() > 2 ? hint(2) : 0;
            int zp = hargs.size() > 3 ? hint(3) : 0;
            char buf[64];
            if (zp && figs > 0) std::snprintf(buf, sizeof(buf), "%0*lld", std::min(figs, 18), (long long)val);
            else std::snprintf(buf, sizeof(buf), "%d", val);
            if (hargs.size() > 0) set_str(hargs[0].raw, std::string(buf));
            ret_void();
            return true;
        }
        if (fn == "Update") {
            glk.unlock();
            wait_frames(1);
            ret_int(1);
            return true;
        }
        if (fn == "GetScreenWidth") { ret_int(g ? g->width : 800); return true; }
        if (fn == "GetScreenHeight") { ret_int(g ? g->height : 600); return true; }
        if (fn == "GetMainSurfaceNumber") { ret_int(-1); return true; }
        if (fn == "Error") { if (trace_hll) log_hll("SP Error: " + hutf8(0)); ret_int(0); return true; }
        if (fn == "SetWP_Color" || fn == "ClearWP" || fn == "SetWP" || fn == "TRANS_Begin" || fn == "TRANS_Update" || fn == "TRANS_End" ||
            fn == "VIEW_SetMode" || fn == "VIEW_SetOffsetPos") { ret_int(1); return true; }
        if (fn == "VIEW_GetMode") { ret_int(0); return true; }
        if (fn == "FPS_Get") { ret_float(60.0f); return true; }
        if (fn == "SP_GetUnuseNum") {
            int mn = std::max(0, A(0));
            while (g && g->sprites.count(mn) && g->sprites[mn].exists) mn++;
            ret_int(mn);
            return true;
        }
        if (fn == "SP_Count") { int c = 0; if (g) for (auto& kv : g->sprites) if (kv.second.exists) c++; ret_int(c); return true; }
        if (fn == "SP_Enum") {
            int cnt = 0;
            Page* arr = hpage(0);
            if (g && arr) {
                std::vector<int> ids;
                for (auto& kv : g->sprites) if (kv.second.exists) ids.push_back(kv.first);
                for (int id : ids) if (cnt < (int)arr->v.size()) arr->v[cnt++] = id;
            }
            ret_int(cnt);
            return true;
        }
        if (fn == "SP_GetMaxZ") {
            int mz = 0;
            if (g) for (auto& kv : g->sprites) if (kv.second.exists && kv.second.z > mz) mz = kv.second.z;
            ret_int(mz);
            return true;
        }
        if (fn == "SP_SetCG") {
            int sp = A(0), cg = A(1);
            auto& spr = g->sprites[sp];
            spr.id = sp; spr.exists = true; spr.cg_no = cg;
            Image im;
            std::string err;
            if (load_cg_by_number(*this, cg, im)) {
                spr.img = std::make_shared<Image>(std::move(im));
                spr.w = spr.img->width;
                spr.h = spr.img->height;
                ret_int(1);
            } else {
                log_hll("SP_SetCG failed: sp=" + std::to_string(sp) + " cg=" + std::to_string(cg));
                ret_int(0);
            }
            return true;
        }
        if (fn == "SP_SetCGFromFile") {
            int sp = A(0);
            std::string nm = hutf8(1);
            std::vector<uint8_t> d;
            Image im;
            auto& spr = g->sprites[sp];
            spr.id = sp; spr.exists = true;
            if (ars.read_file(nm, d) && decode_sys4_image(d, im)) {
                spr.img = std::make_shared<Image>(std::move(im));
                spr.w = spr.img->width; spr.h = spr.img->height;
                ret_int(1);
            } else ret_int(0);
            return true;
        }
        if (fn == "SP_Create" || fn == "SP_CreatePixelOnly" || fn == "SP_CreateCustom") {
            int sp = A(0), w = fn == "SP_CreateCustom" ? 0 : A(1), h = fn == "SP_CreateCustom" ? 0 : A(2);
            auto& spr = g->sprites[sp];
            spr = SpriteState();  // fresh state (drops stale text layer / cursor when a slot is reused)
            spr.id = sp; spr.exists = true; spr.show = true; spr.blend_rate = 255; spr.alpha = 255;
            if (w > 0 && h > 0) {
                spr.img = std::make_shared<Image>();
                ensure_image(*spr.img, w, h);
                if (fn == "SP_Create") {
                    int r = A(3), gg = A(4), b = A(5), a = A(6);
                    for (size_t i = 0; i < (size_t)w * h; i++) {
                        spr.img->bgra[i * 4 + 0] = (uint8_t)b;
                        spr.img->bgra[i * 4 + 1] = (uint8_t)gg;
                        spr.img->bgra[i * 4 + 2] = (uint8_t)r;
                        spr.img->bgra[i * 4 + 3] = (uint8_t)(a < 0 ? 255 : a);
                    }
                    spr.img->has_alpha = a >= 0;
                } else {
                    // SP_CreatePixelOnly / SP_CreateCustom: transparent pixel surface
                    spr.img->has_alpha = true;
                    spr.img->bgra.assign((size_t)w * h * 4, 0);
                }
                spr.w = w; spr.h = h;
            }
            ret_int(1);
            return true;
        }
        if (fn == "SP_Delete") { int sp = A(0); if (g) g->sprites.erase(sp); ret_int(1); return true; }
        if (fn == "SP_DeleteAll") { if (g) g->sprites.clear(); ret_int(1); return true; }
        if (fn == "SP_IsUsing") { ret_int(g && g->sprites.count(A(0)) && g->sprites[A(0)].exists ? 1 : 0); return true; }
        if (fn == "SP_SetPos") { auto& sp = g->sprites[A(0)]; sp.exists = true; sp.x = A(1); sp.y = A(2); ret_int(1); return true; }
        if (fn == "SP_SetX") { auto& sp = g->sprites[A(0)]; sp.exists = true; sp.x = A(1); ret_int(1); return true; }
        if (fn == "SP_SetY") { auto& sp = g->sprites[A(0)]; sp.exists = true; sp.y = A(1); ret_int(1); return true; }
        if (fn == "SP_SetZ") { auto& sp = g->sprites[A(0)]; sp.exists = true; sp.z = A(1); ret_int(1); return true; }
        if (fn == "SP_SetShow") { auto& sp = g->sprites[A(0)]; sp.exists = true; sp.show = A(1) != 0; ret_int(1); return true; }
        if (fn == "SP_SetBlendRate") { auto& sp = g->sprites[A(0)]; sp.exists = true; sp.blend_rate = std::clamp(A(1), 0, 255); sp.alpha = sp.blend_rate; ret_int(1); return true; }
        if (fn == "SP_SetAlpha") { auto& sp = g->sprites[A(0)]; sp.exists = true; sp.alpha = std::clamp(A(1), 0, 255); ret_int(1); return true; }
        if (fn == "SP_SetBrightness") { auto& sp = g->sprites[A(0)]; sp.exists = true; sp.bright = A(1); ret_int(1); return true; }
        if (fn == "SP_GetPosX") { ret_int(g && g->sprites.count(A(0)) ? g->sprites[A(0)].x : 0); return true; }
        if (fn == "SP_GetPosY") { ret_int(g && g->sprites.count(A(0)) ? g->sprites[A(0)].y : 0); return true; }
        if (fn == "SP_GetWidth") { ret_int(g && g->sprites.count(A(0)) ? g->sprites[A(0)].w : 0); return true; }
        if (fn == "SP_GetHeight") { ret_int(g && g->sprites.count(A(0)) ? g->sprites[A(0)].h : 0); return true; }
        if (fn == "SP_GetZ") { ret_int(g && g->sprites.count(A(0)) ? g->sprites[A(0)].z : 0); return true; }
        if (fn == "SP_GetShow") { ret_int(g && g->sprites.count(A(0)) && g->sprites[A(0)].show ? 1 : 0); return true; }
        if (fn == "SP_GetBlendRate") { ret_int(g && g->sprites.count(A(0)) ? g->sprites[A(0)].blend_rate : 0); return true; }
        if (fn == "SP_GetBrightness") { ret_int(g && g->sprites.count(A(0)) ? g->sprites[A(0)].bright : 0); return true; }
        if (fn == "SP_ExistAlpha") { auto it = g ? g->sprites.find(A(0)) : std::map<int, SpriteState>::iterator(); ret_int((g && it != g->sprites.end() && it->second.img && it->second.img->has_alpha) ? 1 : 0); return true; }
        if (fn == "SP_GetPos") { if (hargs.size() >= 3) { href_i(1) = g && g->sprites.count(A(0)) ? g->sprites[A(0)].x : 0; href_i(2) = g && g->sprites.count(A(0)) ? g->sprites[A(0)].y : 0; } ret_int(1); return true; }
        if (fn == "SP_IsPtIn" || fn == "SP_IsPtInRect") {
            int sp = A(0), x = A(1), y = A(2);
            bool in = false;
            int ox = 0, oy = 0, sw = 0, sh = 0;
            if (g && g->sprites.count(sp)) {
                auto& spr = g->sprites[sp];
                ox = spr.origin_x ? spr.x - spr.origin_x : spr.x; oy = spr.origin_y ? spr.y - spr.origin_y : spr.y;
                sw = spr.w; sh = spr.h;
                in = x >= ox && y >= oy && x < ox + sw && y < oy + sh;
                if (fn == "SP_IsPtIn" && spr.img) {
                    // pixel-accurate: transparent pixels do not count
                    int lx = x - ox, ly = y - oy;
                    if (in && lx >= 0 && ly >= 0 && lx < spr.img->width && ly < spr.img->height) {
                        const uint8_t* p = &spr.img->bgra[((size_t)ly * spr.img->width + lx) * 4];
                        if (spr.img->has_alpha && p[3] < 16) in = false;
                    }
                }
            }
            if (std::getenv("VG_SYS4_DBG")) {
                static int logged = 0;
                if (logged++ < 40) std::fprintf(stderr, "[SP_IsPtIn] %s sp=%d pt=%d,%d rect=%d,%d %dx%d -> %d\n", fn.c_str(), sp, x, y, ox, oy, sw, sh, (int)in);
            }
            ret_int(in ? 1 : 0);
            return true;
        }
        if (fn == "Mouse_GetPos") {
            if (hargs.size() >= 2) { href_i(0) = mouse_x; href_i(1) = mouse_y; }
            if (std::getenv("VG_SYS4_DBG")) {
                static int lx = -99999, ly = -99999;
                if (mouse_x != lx || mouse_y != ly) { std::fprintf(stderr, "[Mouse_GetPos] -> %d,%d\n", mouse_x, mouse_y); lx = mouse_x; ly = mouse_y; }
            }
            ret_int(1);
            return true;
        }
        if (fn == "Mouse_ClearWheel") { ret_void(); return true; }
        if (fn == "Mouse_GetWheel") { if (hargs.size() >= 2) { href_i(0) = 0; href_i(1) = 0; } ret_void(); return true; }
        if (fn == "Key_ClearFlag") { ret_int(1); return true; }
        if (fn == "Key_ClearFlagNoCtrl" || fn == "Key_ClearFlagOne") { ret_void(); return true; }
        if (fn == "Key_IsDown") {
            int kc = A(0);
            bool down = (kc >= 0 && kc < 256) ? key_state[kc] != 0 : false;
            ret_int((down || (auto_mode && (kc == 0x1c || kc == 0x0d || kc == 0x20))) ? 1 : 0);
            return true;
        }
        if (fn == "KEY_GetState") {
            int kc = A(0);
            bool down = (kc >= 0 && kc < 256) ? key_state[kc] != 0 : false;
            if (std::getenv("VG_SYS4_DBG")) {
                static std::set<int> seen;
                if (seen.insert(kc).second) std::fprintf(stderr, "[KEY_GetState] kc=%d first_ret=%d\n", kc, (int)down);
                if (kc == 1) {
                    static int last = -1;
                    if ((int)down != last) { std::fprintf(stderr, "[KEY_GetState] kc=1 -> %d\n", (int)down); last = (int)down; }
                }
            }
            ret_bool(down);
            return true;
        }
        if (fn == "Timer_Get") { ret_int((int32_t)(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() & 0x7fffffff)); return true; }
        if (fn == "CG_IsExist") { Image im; ret_int(load_cg_by_number(*this, A(0), im) ? 1 : 0); return true; }
        if (fn == "CG_GetMetrics") { Image im; bool ok = load_cg_by_number(*this, A(0), im); Page* pg = hpage(1); if (pg && pg->v.size() >= 2) { pg->v[0] = ok ? im.width : 0; pg->v[1] = ok ? im.height : 0; } ret_int(ok ? 1 : 0); return true; }
        if (fn == "System_GetDate" || fn == "System_GetTime") {
            if (hargs.size() >= 3) { for (size_t i = 0; i < hargs.size(); i++) href_i((int)i) = 0; }
            ret_void();
            return true;
        }
        if (fn == "SP_SetTextSprite" || fn == "SP_SetTextSpriteType" || fn == "SP_SetTextSpriteSize" || fn == "SP_SetTextSpriteColor" ||
            fn == "SP_SetTextSpriteBoldWeight" || fn == "SP_SetTextSpriteEdgeWeight" || fn == "SP_SetTextSpriteEdgeColor") {
            ret_bool(true);
            return true;
        }
        // ---------------- SACT2 / Stoat text drawing: SP_Text* ----------------
        // Rance6/Rance7 draw dialogue and menu text character-by-character into
        // pixel sprites with SP_TextDraw + sact_text_metrics_t. Text goes into a
        // per-sprite RGBA text layer (SpriteState::text_img) composited by step().
        if (fn == "SP_SetDrawMethod") { auto& sp = g->sprites[A(0)]; sp.exists = true; sp.draw_method = A(1); ret_int(1); return true; }
        if (fn == "SP_GetDrawMethod") { ret_int(g && g->sprites.count(A(0)) ? g->sprites[A(0)].draw_method : 0); return true; }
        if (fn == "SP_SetTextHome") { auto& sp = g->sprites[A(0)]; sp.exists = true; sp.text_home_x = A(1); sp.text_home_y = A(2); ret_int(1); return true; }
        if (fn == "SP_SetTextLineSpace") { auto& sp = g->sprites[A(0)]; sp.exists = true; sp.text_line_space = A(1); ret_int(1); return true; }
        if (fn == "SP_SetTextCharSpace") { auto& sp = g->sprites[A(0)]; sp.exists = true; sp.text_char_space = A(1); ret_int(1); return true; }
        if (fn == "SP_SetTextPos") {
            auto& sp = g->sprites[A(0)]; sp.exists = true;
            if (sp.text_pos_y != A(2)) sp.text_line_height = 0;
            sp.text_pos_x = A(1); sp.text_pos_y = A(2);
            ret_int(1); return true;
        }
        if (fn == "SP_GetTextHomeX") { ret_int(g && g->sprites.count(A(0)) ? g->sprites[A(0)].text_home_x : 0); return true; }
        if (fn == "SP_GetTextHomeY") { ret_int(g && g->sprites.count(A(0)) ? g->sprites[A(0)].text_home_y : 0); return true; }
        if (fn == "SP_GetTextPosX") { ret_int(g && g->sprites.count(A(0)) ? g->sprites[A(0)].text_pos_x : 0); return true; }
        if (fn == "SP_GetTextPosY") { ret_int(g && g->sprites.count(A(0)) ? g->sprites[A(0)].text_pos_y : 0); return true; }
        if (fn == "SP_GetTextCharSpace") { ret_int(g && g->sprites.count(A(0)) ? g->sprites[A(0)].text_char_space : 0); return true; }
        if (fn == "SP_GetTextLineSpace") { ret_int(g && g->sprites.count(A(0)) ? g->sprites[A(0)].text_line_space : 0); return true; }
        if (fn == "SP_TextClear") {
            auto it = g ? g->sprites.find(A(0)) : std::map<int, SpriteState>::iterator();
            if (g && it != g->sprites.end()) it->second.text_img.reset();
            ret_int(1); return true;
        }
        if (fn == "SP_TextHome") {
            auto it = g ? g->sprites.find(A(0)) : std::map<int, SpriteState>::iterator();
            if (g && it != g->sprites.end()) {
                SpriteState& sp = it->second;
                sp.text_pos_x = sp.text_home_x; sp.text_pos_y = sp.text_home_y; sp.text_line_height = A(1);
            }
            ret_int(1); return true;
        }
        if (fn == "SP_TextNewLine") {
            auto it = g ? g->sprites.find(A(0)) : std::map<int, SpriteState>::iterator();
            if (g && it != g->sprites.end()) {
                SpriteState& sp = it->second;
                int sz = A(1); if (!sz) sz = sp.text_line_height;
                sp.text_pos_x = sp.text_home_x; sp.text_pos_y += sz + sp.text_line_space; sp.text_line_height = 0;
            }
            ret_int(1); return true;
        }
        if (fn == "SP_TextDraw") {
            int spn = A(0);
            auto it = g ? g->sprites.find(spn) : std::map<int, SpriteState>::iterator();
            if (g && it != g->sprites.end()) {
                SpriteState& spr = it->second;
                std::string u8 = hargs.size() > 1 ? hutf8(1) : std::string();
                Page* tm = hargs.size() > 2 ? hpage(2) : nullptr;
                if (std::getenv("VG_SYS4_TEXTDBG")) {
                    static int n = 0;
                    if (n++ < 80) {
                        std::fprintf(stderr, "[SP_TextDraw] sp=%d exists=%d show=%d z=%d br=%d a=%d pos=%d,%d wh=%dx%d raw(%zu)=%s tm=%zu", spn, (int)spr.exists, (int)spr.show, spr.z, spr.blend_rate, spr.alpha, spr.text_pos_x, spr.text_pos_y, spr.w, spr.h, hraw(1).size(), u8.c_str(), tm ? tm->v.size() : (size_t)0);
                        if (tm && tm->v.size() >= 13) std::fprintf(stderr, " col=%d,%d,%d size=%d w=%d face=%d edge=%d,%d,%d,%d shcol=%d,%d,%d", tm->v[0], tm->v[1], tm->v[2], tm->v[3], tm->v[4], tm->v[5], tm->v[6], tm->v[7], tm->v[8], tm->v[9], tm->v[10], tm->v[11], tm->v[12]);
                        std::fprintf(stderr, "\n");
                    }
                }
                if (spr.w > 0 && spr.h > 0 && !u8.empty()) {
                    if (!spr.text_img || spr.text_img->width != spr.w || spr.text_img->height != spr.h) {
                        spr.text_img = std::make_shared<Image>();
                        spr.text_img->width = spr.w; spr.text_img->height = spr.h; spr.text_img->has_alpha = true;
                        spr.text_img->bgra.assign((size_t)spr.w * spr.h * 4, 0);
                    }
                    Image& layer = *spr.text_img;
                    int cr = 255, cg = 255, cb = 255, size = 16;
                    int el = 0, eu = 0, er = 0, ed = 0, shr_ = 0, shg_ = 0, shb_ = 0;
                    if (tm && tm->v.size() >= 13) {
                        cr = std::clamp(tm->v[0], 0, 255); cg = std::clamp(tm->v[1], 0, 255); cb = std::clamp(tm->v[2], 0, 255);
                        size = tm->v[3];
                        el = std::clamp(tm->v[6], 0, 16); eu = std::clamp(tm->v[7], 0, 16);
                        er = std::clamp(tm->v[8], 0, 16); ed = std::clamp(tm->v[9], 0, 16);
                        shr_ = std::clamp(tm->v[10], 0, 255); shg_ = std::clamp(tm->v[11], 0, 255); shb_ = std::clamp(tm->v[12], 0, 255);
                    } else if (tm && tm->v.size() >= 4) {
                        cr = std::clamp(tm->v[0], 0, 255); cg = std::clamp(tm->v[1], 0, 255); cb = std::clamp(tm->v[2], 0, 255);
                        size = tm->v[3];
                    }
                    if (size <= 0) size = 16;
                    if (size > 200) size = 200;
                    int px = spr.text_pos_x, py = spr.text_pos_y;
                    auto cps = utf8_codepoints(u8);
                    for (uint32_t cp : cps) {
                        if (cp == '\n') {
                            int lh = spr.text_line_height > 0 ? spr.text_line_height : size;
                            px = spr.text_home_x; py += lh + spr.text_line_space; spr.text_line_height = 0;
                            continue;
                        }
                        if (cp == '\r') continue;
                        if (cp == '\t') { px += size; continue; }
                        int adv = (cp < 0x80) ? size / 2 : size;
                        if (cp == ' ' || cp == 0x3000) { px += adv + spr.text_char_space; continue; }
                        SoftGlyph gl;
                        bool ok = glyph && glyph(cp, size, gl) && gl.width > 0 && gl.height > 0;
                        if (ok) {
                            int gx = px - 2, gy = py - 2;  // glyph bitmaps carry 2px padding
                            if (el || eu || er || ed) {
                                for (int oy = -eu; oy <= ed; oy++)
                                    for (int ox = -el; ox <= er; ox++) {
                                        if (!ox && !oy) continue;
                                        for (int yy = 0; yy < gl.height; yy++)
                                            for (int xx = 0; xx < gl.width; xx++) {
                                                uint8_t cov = gl.alpha[(size_t)yy * gl.width + xx];
                                                if (cov) blend_px(layer, gx + xx + ox, gy + yy + oy, (uint8_t)shb_, (uint8_t)shg_, (uint8_t)shr_, cov);
                                            }
                                    }
                            }
                            for (int yy = 0; yy < gl.height; yy++)
                                for (int xx = 0; xx < gl.width; xx++) {
                                    uint8_t cov = gl.alpha[(size_t)yy * gl.width + xx];
                                    if (cov) blend_px(layer, gx + xx, gy + yy, (uint8_t)cb, (uint8_t)cg, (uint8_t)cr, cov);
                                }
                            // Proportional advance from the glyph ink extent (the GDI bitmap
                            // has a 2px padding; pen origin is at bitmap x=2). Fixed half-width
                            // advance caused ASCII glyphs like m/O/w to be overlapped by the
                            // following character.
                            int maxx = -1;
                            for (int yy = 0; yy < gl.height; yy++)
                                for (int xx = 0; xx < gl.width; xx++)
                                    if (gl.alpha[(size_t)yy * gl.width + xx] > 16 && xx > maxx) maxx = xx;
                            int right_pen = maxx - 2 + 1;
                            if (cp < 0x80) adv = std::max(size / 2, right_pen + 1);
                            else adv = std::max(size, right_pen + 2);
                        }
                        px += adv + spr.text_char_space;
                    }
                    spr.text_pos_x = px;
                    if (spr.text_line_height < size) spr.text_line_height = size;
                }
            }
            ret_int(1);
            return true;
        }
        if (fn == "SP_TextCopy") {
            int dno = A(0), sno = A(1);
            auto sit = g->sprites.find(sno);
            auto& dsp = g->sprites[dno];
            dsp.exists = true; dsp.id = dno; dsp.show = true; dsp.blend_rate = 255; dsp.alpha = 255;
            if (sit != g->sprites.end()) {
                const SpriteState& ssp = sit->second;
                if (dsp.w <= 0) { dsp.w = std::max(1, ssp.w); dsp.h = std::max(1, ssp.h); }
                if (ssp.text_img) dsp.text_img = std::make_shared<Image>(*ssp.text_img);
                else dsp.text_img.reset();
                dsp.text_home_x = ssp.text_home_x; dsp.text_home_y = ssp.text_home_y;
                dsp.text_pos_x = ssp.text_pos_x; dsp.text_pos_y = ssp.text_pos_y;
                dsp.text_char_space = ssp.text_char_space; dsp.text_line_space = ssp.text_line_space;
                dsp.text_line_height = ssp.text_line_height;
                ret_int(1);
            } else {
                ret_int(0);
            }
            return true;
        }

        // CharSprite manager (Stoat engine): per-character text sprites. Each
        // handle maps to a GfxState sprite id 500000+handle; engine step()
        // rasterizes the glyph lazily with the injected glyph raster.
        {
            auto char_sprite = [&](int handle, bool create) -> SpriteState* {
                if (!g) return nullptr;
                int id = 500000 + handle;
                auto it = g->sprites.find(id);
                if (it == g->sprites.end()) {
                    if (!create) return nullptr;
                    SpriteState& sp = g->sprites[id];
                    sp.id = id;
                    sp.exists = true;
                    sp.show = true;
                    sp.alpha = 255;
                    sp.blend_rate = 255;
                    sp.z = 100;
                    sp.font_size = 16;
                    sp.font_color = 0xffffff;
                    sp.font_edge = 0;
                    sp.font_edge_w = 0;
                    return &sp;
                }
                return &it->second;
            };
            auto apply_prop = [&](SpriteState& sp, int argi) {
                if (argi >= (int)hargs.size()) return;
                Page* prop = hpage(argi);
                if (!prop || prop->v.size() < 6) return;
                sp.font_type = prop->v[0];
                int sz = prop->v[1];
                if (sz > 0 && sz < 300) sp.font_size = sz;
                Page* col = page(prop->v[2]);
                if (col && col->v.size() >= 3) {
                    int r = std::clamp(col->v[0], 0, 255), gg = std::clamp(col->v[1], 0, 255), b = std::clamp(col->v[2], 0, 255);
                    sp.font_color = (r << 16) | (gg << 8) | b;
                }
                sp.font_weight = (int)(bits_to_float(prop->v[3]) * 10.0f);
                float ew = bits_to_float(prop->v[4]);
                sp.font_edge_w = std::clamp((int)std::lround(ew), 0, 8);
                Page* ec = page(prop->v[5]);
                if (ec && ec->v.size() >= 3) {
                    int r = std::clamp(ec->v[0], 0, 255), gg = std::clamp(ec->v[1], 0, 255), b = std::clamp(ec->v[2], 0, 255);
                    sp.font_edge = (r << 16) | (gg << 8) | b;
                } else if (ec && ec->v.size() >= 3) {
                    sp.font_edge = 0;
                }
                if (sp.font_edge_w > 0 && sp.font_edge == 0 && ec && ec->v.size() >= 3) {
                    // keep black edge
                }
            };
            if (fn == "CharSpriteManager_CreateHandle") { ret_int(s.next_char_handle++); return true; }
            if (fn == "CharSpriteManager_ReleaseHandle") { int id = 500000 + A(0); if (g && g->sprites.count(id)) g->sprites.erase(id); ret_bool(true); return true; }
            if (fn == "CharSpriteManager_Clear") {
                if (g) for (auto it = g->sprites.begin(); it != g->sprites.end();) { if (it->first >= 500000) it = g->sprites.erase(it); else ++it; }
                ret_void();
                return true;
            }
            if (fn == "CharSpriteManager_Rebuild") { ret_void(); return true; }
            if (fn == "CharSprite_Release") { int id = 500000 + A(0); if (g && g->sprites.count(id)) g->sprites.erase(id); ret_void(); return true; }
            if (fn == "CharSprite_SetChar") {
                int h = A(0);
                SpriteState* sp = char_sprite(h, true);
                if (sp) {
                    sp->text = hargs.size() > 1 ? hutf8(1) : std::string();
                    if (std::getenv("VG_SYS4_DBG")) {
                        std::string raw = hraw(1);
                        std::fprintf(stderr, "[CharSprite_SetChar] h=%d raw(%zu)=", h, raw.size());
                        for (unsigned char ch : raw) std::fprintf(stderr, "%02x ", ch);
                        std::fprintf(stderr, " utf8=%s nargs=%zu pslot=%d", sp->text.c_str(), hargs.size(), hargs.size() > 2 ? hargs[2].raw : -999);
                        Page* pr = hargs.size() > 2 ? hpage(2) : nullptr;
                        std::fprintf(stderr, " pvsz=%zu", pr ? pr->v.size() : (size_t)0);
                        if (pr && pr->v.size() >= 6) {
                            Page* c0 = page(pr->v[2]);
                            std::fprintf(stderr, " type=%d size=%d col=%d,%d,%d,%d bold=%.2f ew=%.2f", pr->v[0], pr->v[1],
                                         c0 ? c0->v[0] : -1, c0 ? c0->v[1] : -1, c0 ? c0->v[2] : -1, c0 ? c0->v[3] : -1,
                                         bits_to_float(pr->v[3]), bits_to_float(pr->v[4]));
                        }
                        std::fprintf(stderr, "\n");
                    }
                    apply_prop(*sp, 2);
                    sp->img.reset();
                    sp->origin_x = 0;
                    sp->origin_y = 0;
                    if (sp->text.size() > 64) sp->text = sp->text.substr(0, 64);
                }
                ret_void();
                return true;
            }
            if (fn == "CharSprite_SetPos") {
                SpriteState* sp = char_sprite(A(0), true);
                if (sp) { sp->x = A(1); sp->y = A(2); }
                ret_void();
                return true;
            }
            if (fn == "CharSprite_SetZ") { if (auto* sp = char_sprite(A(0), true)) sp->z = A(1); ret_void(); return true; }
            if (fn == "CharSprite_SetAlphaRate") {
                if (auto* sp = char_sprite(A(0), true)) { sp->alpha = std::clamp(A(1), 0, 255); sp->blend_rate = sp->alpha; sp->img.reset(); }
                ret_void();
                return true;
            }
            if (fn == "CharSprite_SetShow") { if (auto* sp = char_sprite(A(0), true)) sp->show = A(1) != 0; ret_void(); return true; }
            if (fn == "CharSprite_GetChar") { if (hargs.size() > 1 && char_sprite(A(0), false)) set_str(hargs[1].raw, hraw(1)); ret_void(); return true; }
            if (fn == "CharSprite_GetAlphaRate") { auto* sp = char_sprite(A(0), false); ret_int(sp ? sp->alpha : 0); return true; }
        }
        // MultiSprite (Stoat engine): (type, n) pairs rendered as sprites
        {
            auto msp = [&](int type, int n) -> SpriteState& {
                int id = 100000 + type * 1000 + n;
                auto& sp = g->sprites[id];
                if (!sp.exists) {
                    sp.id = id;
                    sp.exists = true;
                    sp.show = true;
                    sp.z = 1;
                    sp.alpha = 255;
                    sp.blend_rate = 255;
                    sp.x = 0;
                    sp.y = (type == 0) ? 300 : 0;
                }
                return sp;
            };
            if (fn == "MultiSprite_SetCG") {
                int type = A(0), n = A(1), cg = A(2);
                if (type == 5) { ret_bool(true); return true; }
                SpriteState& sp = msp(type, n);
                if (cg != 0) {
                    Image im;
                    if (!load_cg_by_number(*this, cg, im)) {
                        log_hll("MultiSprite_SetCG: CG not found " + std::to_string(cg));
                        ret_bool(false);
                        return true;
                    }
                    sp.img = std::make_shared<Image>(std::move(im));
                    sp.w = sp.img->width;
                    sp.h = sp.img->height;
                    sp.cg_no = cg;
                } else {
                    auto im = std::make_shared<Image>();
                    im->width = 1; im->height = 1; im->has_alpha = true; im->bgra.assign(4, 0);
                    sp.img = im;
                    sp.w = 1; sp.h = 1;
                    sp.cg_no = 0;
                }
                ret_bool(true);
                return true;
            }
            if (fn == "MultiSprite_SetPos") {
                SpriteState& sp = msp(A(0), A(1));
                sp.x = A(2); sp.y = A(3);
                ret_bool(true);
                return true;
            }
            if (fn == "MultiSprite_SetDefaultPos") { ret_bool(true); return true; }
            if (fn == "MultiSprite_SetZ") { msp(A(0), A(1)).z = A(2); ret_bool(true); return true; }
            if (fn == "MultiSprite_SetAlpha") {
                SpriteState& sp = msp(A(0), A(1));
                sp.alpha = std::clamp(A(2), 0, 255);
                sp.blend_rate = sp.alpha;
                ret_bool(true);
                return true;
            }
            if (fn == "MultiSprite_GetCG") { ret_int(msp(A(0), A(1)).cg_no); return true; }
            if (fn == "MultiSprite_GetPos") {
                SpriteState& sp = msp(A(0), A(1));
                if (hargs.size() >= 4) { href_i(2) = sp.x; href_i(3) = sp.y; }
                ret_bool(true);
                return true;
            }
            if (fn == "MultiSprite_GetAlpha") { if (hargs.size() >= 3) href_i(2) = msp(A(0), A(1)).alpha; ret_bool(true); return true; }
            if (fn == "MultiSprite_GetTransitionInfo") { if (hargs.size() >= 4) { href_i(2) = 0; href_i(3) = 0; } ret_bool(true); return true; }
            if (fn == "MultiSprite_ResetAllCG") {
                int type = A(0);
                for (auto& kv : g->sprites) {
                    if (kv.first >= 100000 && (kv.first - 100000) / 1000 == type) {
                        kv.second.cg_no = 0;
                        auto im = std::make_shared<Image>();
                        im->width = 1; im->height = 1; im->has_alpha = true; im->bgra.assign(4, 0);
                        kv.second.img = im;
                        kv.second.w = 1; kv.second.h = 1;
                    }
                }
                ret_void();
                return true;
            }
            if (fn == "MultiSprite_SetText") {
                SpriteState& sp = msp(A(0), A(1));
                sp.text = hutf8(2);
                if (std::getenv("VG_SYS4_DBG")) {
                    std::string raw = hraw(2);
                    std::fprintf(stderr, "[MultiSprite_SetText] t=%d n=%d raw(%zu)=", A(0), A(1), raw.size());
                    for (unsigned char ch : raw) std::fprintf(stderr, "%02x ", ch);
                    std::fprintf(stderr, " utf8=%s\n", sp.text.c_str());
                }
                sp.img.reset();
                sp.origin_x = 0;
                sp.origin_y = 0;
                ret_bool(true);
                return true;
            }
            if (fn == "MultiSprite_SetCharSpace") { msp(A(0), A(1)).font_space = A(2); ret_bool(true); return true; }
            if (fn == "MultiSprite_CharSpriteProperty_SetType") { auto& sp = msp(A(0), A(1)); sp.font_type = A(2); sp.img.reset(); ret_bool(true); return true; }
            if (fn == "MultiSprite_CharSpriteProperty_SetSize") { auto& sp = msp(A(0), A(1)); int sz = A(2); if (sz > 0 && sz < 300) sp.font_size = sz; sp.img.reset(); ret_bool(true); return true; }
            if (fn == "MultiSprite_CharSpriteProperty_SetColor") {
                auto& sp = msp(A(0), A(1));
                int r = std::clamp(A(2), 0, 255), gg = std::clamp(A(3), 0, 255), b = std::clamp(A(4), 0, 255);
                sp.font_color = (r << 16) | (gg << 8) | b;
                sp.img.reset();
                ret_bool(true);
                return true;
            }
            if (fn == "MultiSprite_CharSpriteProperty_SetBoldWeight") { auto& sp = msp(A(0), A(1)); sp.font_weight = (int)(hfloat(2) * 10.0f); sp.img.reset(); ret_bool(true); return true; }
            if (fn == "MultiSprite_CharSpriteProperty_SetEdgeWeight") { auto& sp = msp(A(0), A(1)); sp.font_edge_w = std::clamp((int)std::lround(hfloat(2)), 0, 8); sp.img.reset(); ret_bool(true); return true; }
            if (fn == "MultiSprite_CharSpriteProperty_SetEdgeColor") {
                auto& sp = msp(A(0), A(1));
                int r = std::clamp(A(2), 0, 255), gg = std::clamp(A(3), 0, 255), b = std::clamp(A(4), 0, 255);
                sp.font_edge = (r << 16) | (gg << 8) | b;
                sp.img.reset();
                ret_bool(true);
                return true;
            }
            if (fn.rfind("MultiSprite_", 0) == 0) { ret_bool(true); return true; }
        }
        if (fn.rfind("Music_", 0) == 0 || fn.rfind("Sound_", 0) == 0) {
            int ch = A(0);
            if (fn == "Sound_GetUnuseChannel") {
                for (int c = 1; c < 256; c++) {
                    auto it = s.sound_until.find(c);
                    if (it == s.sound_until.end() || it->second <= tick_counter) { ret_int(c); return true; }
                }
                ret_int(0);
                return true;
            }
            if (fn == "Sound_Prepare" || fn == "Sound_PrepareFromFile") { ret_int(1); return true; }
            if (fn == "Sound_Play") { s.sound_until[ch] = tick_counter + 12; ret_int(1); return true; }
            if (fn == "Sound_Stop" || fn == "Sound_Unprepare") { s.sound_until.erase(ch); ret_int(1); return true; }
            if (fn == "Sound_IsPlay") {
                auto it = s.sound_until.find(ch);
                ret_int(it != s.sound_until.end() && it->second > tick_counter ? 1 : 0);
                return true;
            }
            if (fn == "Music_Play") { s.music_playing[ch] = true; ret_int(1); return true; }
            if (fn == "Music_Stop") { s.music_playing[ch] = false; ret_int(1); return true; }
            if (fn == "Music_Fade") { if (hargs.size() >= 4 && A(3)) s.music_playing[ch] = false; ret_int(1); return true; }
            if (fn == "Music_IsPlay") { ret_int(s.music_playing[ch] ? 1 : 0); return true; }
            if (fn.find("IsFade") != std::string::npos || fn.find("IsPause") != std::string::npos) { ret_int(0); return true; }
            if (fn.find("IsExist") != std::string::npos) { ret_int(1); return true; }
            if (fn == "Music_GetLoopCount") { ret_int(1); return true; }
            if (fn == "Sound_GetGroupNum" || fn == "Sound_GetGroupNumFromDataNum" || fn == "Sound_GetTimeLength") { ret_int(0); return true; }
            ret_int(1);
            return true;
        }
        if (fn.rfind("SYSTEM_", 0) == 0 || fn.rfind("FPS_", 0) == 0 || fn.rfind("DX_", 0) == 0 || fn.rfind("KeepPreviousView_", 0) == 0) {
            ret_int(0);
            return true;
        }
        if (fn == "SYSTEM_GetConfigOverFrameRateSleep" || fn == "SYSTEM_GetConfigSleepByInactiveWindow" || fn == "SYSTEM_GetReadMessageSkipping" ||
            fn == "SYSTEM_GetConfigFrameSkipWhileMessageSkip" || fn == "SYSTEM_GetInvalidateFrameSkipWhileMessageSkip" || fn == "SYSTEM_IsResetOnce")
            { ret_bool(false); return true; }
        if (fn == "Debug_GetCurrentAllocatedMemorySize" || fn == "Debug_GetMaxAllocatedMemorySize" || fn == "Debug_GetFillRate") { ret_int(0); return true; }
        if (fn == "Debug_Pause" || fn == "Debug_GetFuncStack") { ret_void(); return true; }
        return false;
    }

    if (lib == "DrawMovie2" || lib == "DrawMovie3" || lib == "PlayMovie") {
        // Movies are not decoded here; report "finished" immediately so the
        // script continues and clears its black overlay surface.
        if (fn == "IsEnd") { ret_bool(true); return true; }
        if (fn == "Run" || fn == "Draw" || fn == "Load" || fn == "Play" || fn == "Release" || fn == "Stop") { ret_int(1); return true; }
        ret_int(0);
        return true;
    }
    (void)libno;
    return false;
}

// ================================================================ AIN v11+ HLL (System4.2)
namespace {
size_t v11_char_width(const std::string& enc, unsigned char c) {
    if (c < 0x80) return 1;
    if (enc == "utf-8") {
        if ((c & 0xE0) == 0xC0) return 2;
        if ((c & 0xF0) == 0xE0) return 3;
        if ((c & 0xF8) == 0xF0) return 4;
        return 1;
    }
    return 2;  // GBK / CP932 lead byte
}
int v11_char_len(const std::string& s, const std::string& enc) {
    int n = 0;
    for (size_t i = 0; i < s.size();) {
        size_t w = v11_char_width(enc, (unsigned char)s[i]);
        if (i + w > s.size()) w = 1;
        i += w;
        n++;
    }
    return n;
}
size_t v11_byte_off(const std::string& s, const std::string& enc, int ci) {
    if (ci <= 0) return 0;
    size_t i = 0;
    int n = 0;
    while (i < s.size() && n < ci) {
        size_t w = v11_char_width(enc, (unsigned char)s[i]);
        if (i + w > s.size()) w = 1;
        i += w;
        n++;
    }
    return i;
}
int v11_char_index(const std::string& s, const std::string& enc, size_t bpos) {
    int n = 0;
    for (size_t i = 0; i < bpos && i < s.size();) {
        size_t w = v11_char_width(enc, (unsigned char)s[i]);
        if (i + w > s.size()) w = 1;
        i += w;
        n++;
    }
    return n;
}
}  // namespace

bool Vm::hll_impl_v11(int libno, int fno) {
    const std::string& lib = ain.libs[libno].name;
    const std::string& fn = ain.libs[libno].funcs[fno].name;
    const int32_t gen = hll_gen_type;
    auto A = [&](int i) -> int32_t { return i < (int)hargs.size() ? hargs[i].raw : 0; };
    auto Aaux = [&](int i) -> int32_t { return i < (int)hargs.size() ? hargs[i].aux : 0; };

    // ------------------------------------------------------------ Array (generic array<T>)
    if (lib == "Array") {
        auto ensure = [&](int i) -> std::shared_ptr<Page> { return gen_array_ensure(A(i), gen); };
        auto ensure_slot = [&](int32_t slot, int32_t g) -> std::shared_ptr<Page> { return gen_array_ensure(slot, g); };
        auto elem_default = [&](Page* pg) -> int32_t {
            int32_t et = pg ? pg->a_type : gen;
            if (et == T_STRUCT || et == T_REF_STRUCT || et == T_IFACE) {
                if (pg && pg->struct_type >= 0) return create_struct(pg->struct_type);
                return 0;
            }
            return gen_elem_init(et);
        };
        auto ret_ref = [&](int32_t container_slot, int32_t idx, int32_t elem_val) {
            hret_type = T_REF_HLL_PARAM;
            if (gen == T_STRUCT || gen == T_REF_STRUCT || gen == T_DELEGATE || gen == T_REF_DELEGATE || gen == T_ARRAY || gen == T_REF_ARRAY || gen == T_IFACE) {
                hret_raw = elem_val;
                hret_pair = false;
            } else {
                hret_raw = container_slot;
                hret_raw2 = idx;
                hret_pair = true;
            }
            hret_set = true;
        };
        auto invoke = [&](int32_t cb_fno, int32_t cb_obj, const std::vector<int32_t>& args, std::vector<int32_t>& out) -> bool {
            return hll_invoke(cb_fno, cb_obj, args, out);
        };
        auto eq_elem = [&](Page* pg, int32_t a, int32_t b) -> bool {
            int32_t et = pg ? pg->a_type : gen;
            if (et == T_STRING) return str(a) == str(b);
            if (et == T_FLOAT) return bits_to_float(a) == bits_to_float(b);
            return a == b;
        };
        auto lt_elem = [&](Page* pg, int32_t a, int32_t b) -> bool {
            int32_t et = pg ? pg->a_type : gen;
            if (et == T_STRING) return str(a) < str(b);
            if (et == T_FLOAT) return bits_to_float(a) < bits_to_float(b);
            return a < b;
        };
        // Argument layout of the 74 overloads: generic value passed as one raw value.
        switch (fno) {
            case 0: {  // Alloc(self, Numof, Numof2, Numof3, Numof4)
                auto pg = ensure(0);
                if (!pg) break;
                int32_t n = A(1);
                int32_t n2 = hargs.size() > 2 ? A(2) : -1;
                if (n < 0) n = 0;
                (void)n2;
                pg->v.clear();
                pg->v.resize((size_t)n);
                for (int32_t k = 0; k < n; k++) pg->v[(size_t)k] = elem_default(pg.get());
                break;
            }
            case 1: {  // Realloc(self, Numof)
                auto pg = ensure(0);
                if (!pg) break;
                int32_t n = A(1);
                if (n < 0) n = 0;
                size_t old = pg->v.size();
                pg->v.resize((size_t)n);
                for (size_t k = old; k < (size_t)n; k++) pg->v[k] = elem_default(pg.get());
                break;
            }
            case 2: {  // Realloc(self, Numof, Value)
                auto pg = ensure(0);
                if (!pg) break;
                int32_t n = A(1), val = A(2);
                if (n < 0) n = 0;
                size_t old = pg->v.size();
                pg->v.resize((size_t)n);
                for (size_t k = old; k < (size_t)n; k++) pg->v[k] = gen_elem_copy(val, pg->a_type);
                break;
            }
            case 3: {  // Duplicate(self, Src)
                auto dst = ensure(0);
                auto src = ensure_slot(A(1), gen);
                if (!dst || !src) break;
                dst->a_type = src->a_type;
                dst->struct_type = src->struct_type;
                dst->v.clear();
                dst->v.reserve(src->v.size());
                for (int32_t e : src->v) dst->v.push_back(gen_elem_copy(e, src->a_type));
                break;
            }
            case 4:
            case 5: {  // ShallowCopy(self) -> array
                auto src = ensure(0);
                int32_t ns = alloc_slot(1);
                auto dst = std::make_shared<Page>();
                dst->kind = 3;
                dst->rank = 1;
                dst->a_type = src ? src->a_type : gen;
                dst->struct_type = src ? src->struct_type : -1;
                if (src) dst->v = src->v;
                heap[ns].page = dst;
                hret_slot = ns;
                hret_set = true;
                break;
            }
            case 6: {  // Free(self)
                auto pg = ensure(0);
                if (pg) pg->v.clear();
                break;
            }
            case 7: {  // PushBack(self, Value)
                auto pg = ensure(0);
                if (!pg) break;
                pg->v.push_back(gen_elem_copy(A(1), pg->a_type));
                break;
            }
            case 8: {  // PopBack(self)
                auto pg = ensure(0);
                if (pg && !pg->v.empty()) pg->v.pop_back();
                break;
            }
            case 9: {  // EmplaceBack(self) -> ref T
                auto pg = ensure(0);
                if (!pg) { ret_ref(A(0), -1, 0); break; }
                int32_t val = elem_default(pg.get());
                pg->v.push_back(val);
                ret_ref(A(0), (int32_t)pg->v.size() - 1, val);
                break;
            }
            case 10: {  // Concat(self, Src)
                auto dst = ensure(0);
                auto src = ensure_slot(A(1), gen);
                if (!dst || !src) break;
                for (int32_t e : src->v) dst->v.push_back(gen_elem_copy(e, src->a_type));
                break;
            }
            case 11: {  // Insert(self, Index, Value)
                auto pg = ensure(0);
                if (!pg) break;
                int32_t idx = A(1), val = A(2);
                if (idx < 0) idx = 0;
                if (idx > (int32_t)pg->v.size()) idx = (int32_t)pg->v.size();
                pg->v.insert(pg->v.begin() + idx, gen_elem_copy(val, pg->a_type));
                break;
            }
            case 12: {  // Erase(self, Index) -> bool
                auto pg = ensure(0);
                int32_t idx = A(1);
                if (pg && idx >= 0 && idx < (int32_t)pg->v.size()) { pg->v.erase(pg->v.begin() + idx); ret_bool(true); }
                else ret_bool(false);
                break;
            }
            case 13: {  // Erase(self, Func) -> bool
                auto pg = ensure(0);
                int32_t f = A(0 + 1), obj = Aaux(1);
                if (pg) {
                    for (size_t k = 0; k < pg->v.size(); k++) {
                        std::vector<int32_t> out;
                        if (invoke(f, obj, {pg->v[k]}, out) && !out.empty() && out[0]) {
                            pg->v.erase(pg->v.begin() + (long)k);
                            ret_bool(true);
                            return true;
                        }
                    }
                }
                ret_bool(false);
                break;
            }
            case 14: {  // Erase(self, Src) -> bool
                auto pg = ensure(0);
                int32_t s2 = A(1);
                auto src = ensure_slot(s2, gen);
                bool removed = false;
                if (pg && src) {
                    for (size_t k = 0; k < src->v.size(); k++) {
                        for (size_t j = 0; j < pg->v.size(); j++) {
                            if (&pg->v[j] != nullptr && pg->v[j] == src->v[k]) { pg->v.erase(pg->v.begin() + (long)j); removed = true; break; }
                        }
                    }
                }
                ret_bool(removed);
                break;
            }
            case 15: {  // EraseAll(self, Func) -> bool
                auto pg = ensure(0);
                int32_t f = A(1), obj = Aaux(1);
                bool any = false;
                if (pg) {
                    for (size_t k = 0; k < pg->v.size();) {
                        std::vector<int32_t> out;
                        if (invoke(f, obj, {pg->v[k]}, out) && !out.empty() && out[0]) { pg->v.erase(pg->v.begin() + (long)k); any = true; }
                        else k++;
                    }
                }
                ret_bool(any);
                break;
            }
            case 16: {  // Remain(self, Func) -> array
                auto pg = ensure(0);
                int32_t f = A(1), obj = Aaux(1);
                int32_t ns = alloc_slot(1);
                auto dst = std::make_shared<Page>();
                dst->kind = 3;
                dst->rank = 1;
                dst->a_type = pg ? pg->a_type : gen;
                dst->struct_type = pg ? pg->struct_type : -1;
                if (pg) {
                    for (size_t k = 0; k < pg->v.size();) {
                        std::vector<int32_t> out;
                        if (invoke(f, obj, {pg->v[k]}, out) && !out.empty() && out[0]) dst->v.push_back(pg->v[k]);
                        else k++;
                    }
                }
                heap[ns].page = dst;
                hret_slot = ns;
                hret_set = true;
                break;
            }
            case 17: {  // Numof(self)
                Page* pg = page(A(0));
                ret_int(pg && pg->kind == 3 ? (int32_t)pg->v.size() : 0);
                break;
            }
            case 18: {  // Numof(self, Func)
                auto pg = ensure(0);
                int32_t f = A(1), obj = Aaux(1);
                int cnt = 0;
                if (pg) {
                    for (size_t k = 0; k < pg->v.size(); k++) {
                        std::vector<int32_t> out;
                        if (invoke(f, obj, {pg->v[k]}, out) && !out.empty() && out[0]) cnt++;
                    }
                }
                ret_int(cnt);
                break;
            }
            case 19: {  // Empty(self)
                Page* pg = page(A(0));
                ret_bool(!pg || pg->kind != 3 || pg->v.empty());
                break;
            }
            case 20: {  // All(self, Func)
                auto pg = ensure(0);
                int32_t f = A(1), obj = Aaux(1);
                bool all = true;
                if (pg) {
                    for (size_t k = 0; k < pg->v.size(); k++) {
                        std::vector<int32_t> out;
                        if (!(invoke(f, obj, {pg->v[k]}, out) && !out.empty() && out[0])) { all = false; break; }
                    }
                }
                ret_bool(all);
                break;
            }
            case 21: {  // Any(self)
                Page* pg = page(A(0));
                ret_bool(pg && pg->kind == 3 && !pg->v.empty());
                break;
            }
            case 22: {  // Any(self, Func)
                auto pg = ensure(0);
                int32_t f = A(1), obj = Aaux(1);
                bool any = false;
                if (pg) {
                    for (size_t k = 0; k < pg->v.size(); k++) {
                        std::vector<int32_t> out;
                        if (invoke(f, obj, {pg->v[k]}, out) && !out.empty() && out[0]) { any = true; break; }
                    }
                }
                ret_bool(any);
                break;
            }
            case 23: {  // Fill(self, Value) -> int
                auto pg = ensure(0);
                if (!pg) { ret_int(0); break; }
                int32_t val = A(1);
                for (size_t k = 0; k < pg->v.size(); k++) pg->v[k] = gen_elem_copy(val, pg->a_type);
                ret_int((int32_t)pg->v.size());
                break;
            }
            case 24: {  // Fill(self, Index, Length, Value) -> int
                auto pg = ensure(0);
                if (!pg) { ret_int(0); break; }
                int32_t i0 = A(1), len = A(2), val = A(3);
                int n = 0;
                if (i0 < 0) { len += i0; i0 = 0; }
                for (int32_t k = i0; k < i0 + len && k < (int32_t)pg->v.size(); k++) { if (k >= 0) { pg->v[(size_t)k] = gen_elem_copy(val, pg->a_type); n++; } }
                ret_int(n);
                break;
            }
            case 25: {  // Copy(self, Src) -> int
                auto dst = ensure(0);
                auto src = ensure_slot(A(1), gen);
                if (!dst || !src) { ret_int(0); break; }
                int n = (int)std::min(dst->v.size(), src->v.size());
                for (int k = 0; k < n; k++) dst->v[(size_t)k] = gen_elem_copy(src->v[(size_t)k], src->a_type);
                ret_int(n);
                break;
            }
            case 26: {  // Copy(self, DestIndex, Src) -> int
                auto dst = ensure(0);
                auto src = ensure_slot(A(2), gen);
                int32_t di = A(1);
                if (!dst || !src) { ret_int(0); break; }
                int n = 0;
                for (size_t k = 0; k < src->v.size() && di + (int32_t)k < (int32_t)dst->v.size(); k++) {
                    if (di + (int32_t)k >= 0) { dst->v[(size_t)(di + (int32_t)k)] = gen_elem_copy(src->v[k], src->a_type); n++; }
                }
                ret_int(n);
                break;
            }
            case 27: {  // Copy(self, Src, SrcIndex, Length) -> int
                auto dst = ensure(0);
                auto src = ensure_slot(A(1), gen);
                int32_t si = A(2), len = A(3);
                if (!dst || !src) { ret_int(0); break; }
                int n = 0;
                for (int32_t k = 0; k < len && si + k < (int32_t)src->v.size() && k < (int32_t)dst->v.size(); k++) {
                    if (si + k >= 0) { dst->v[k] = gen_elem_copy(src->v[(size_t)(si + k)], src->a_type); n++; }
                }
                ret_int(n);
                break;
            }
            case 28: {  // Copy(self, DestIndex, Src, SrcIndex, Length) -> int
                auto dst = ensure(0);
                auto src = ensure_slot(A(2), gen);
                int32_t di = A(1), si = A(3), len = A(4);
                if (!dst || !src) { ret_int(0); break; }
                int n = 0;
                for (int32_t k = 0; k < len && si + k < (int32_t)src->v.size(); k++) {
                    int32_t dj = di + k;
                    if (dj >= 0 && dj < (int32_t)dst->v.size() && si + k >= 0) { dst->v[(size_t)dj] = gen_elem_copy(src->v[(size_t)(si + k)], src->a_type); n++; }
                }
                ret_int(n);
                break;
            }
            case 29: {  // Sort(self, Func)
                auto pg = ensure(0);
                int32_t f = A(1), obj = Aaux(1);
                if (pg && pg->v.size() > 1) {
                    std::stable_sort(pg->v.begin(), pg->v.end(), [&](int32_t a, int32_t b) {
                        std::vector<int32_t> out;
                        if (!invoke(f, obj, {a, b}, out) || out.empty()) return false;
                        return out[0] < 0;
                    });
                }
                hret_slot = A(0);
                hret_set = true;
                break;
            }
            case 30:  // Sort(self)
            case 31:  // AscSort(self)
            case 32:  // DescSort(self)
            case 33:  // QuickSort(self)
            case 34: {  // QuickSort(self, Func)
                auto pg = ensure(0);
                if (pg && pg->v.size() > 1) {
                    if (fno == 34) {
                        int32_t f = A(1), obj = Aaux(1);
                        std::stable_sort(pg->v.begin(), pg->v.end(), [&](int32_t a, int32_t b) {
                            std::vector<int32_t> out;
                            if (!invoke(f, obj, {a, b}, out) || out.empty()) return false;
                            return out[0] < 0;
                        });
                    } else {
                        bool desc = fno == 32;
                        std::stable_sort(pg->v.begin(), pg->v.end(), [&](int32_t a, int32_t b) { return desc ? lt_elem(pg.get(), b, a) : lt_elem(pg.get(), a, b); });
                    }
                }
                if (fno != 33) { hret_slot = A(0); hret_set = true; }
                break;
            }
            case 35: case 37: case 39: case 41: {  // Find variants -> int index (-1)
                auto pg = ensure(0);
                if (!pg) { ret_int(-1); break; }
                int32_t begin = 0, end = (int32_t)pg->v.size();
                if (fno == 37 || fno == 41) { begin = A(1); end = A(2); }
                if (begin < 0) begin = 0;
                if (end > (int32_t)pg->v.size()) end = (int32_t)pg->v.size();
                int found = -1;
                if (fno == 35 || fno == 37) {
                    int32_t sv = (fno == 35) ? A(1) : A(3);
                    for (int32_t k = begin; k < end; k++) if (eq_elem(pg.get(), pg->v[(size_t)k], sv)) { found = k; break; }
                } else if (fno == 39) {
                    int32_t f = A(1), obj = Aaux(1);
                    for (int32_t k = begin; k < end; k++) { std::vector<int32_t> out; if (invoke(f, obj, {pg->v[(size_t)k]}, out) && !out.empty() && out[0]) { found = k; break; } }
                } else {
                    int32_t f = A(3), obj = Aaux(3);
                    for (int32_t k = begin; k < end; k++) { std::vector<int32_t> out; if (invoke(f, obj, {pg->v[(size_t)k]}, out) && !out.empty() && out[0]) { found = k; break; } }
                }
                ret_int(found);
                break;
            }
            case 36: case 38: case 40: case 42: {  // FindLast variants
                auto pg = ensure(0);
                if (!pg) { ret_int(-1); break; }
                int32_t begin = 0, end = (int32_t)pg->v.size();
                if (fno == 38 || fno == 42) { begin = A(1); end = A(2); }
                if (begin < 0) begin = 0;
                if (end > (int32_t)pg->v.size()) end = (int32_t)pg->v.size();
                int found = -1;
                if (fno == 36 || fno == 38) {
                    int32_t sv = (fno == 36) ? A(1) : A(3);
                    for (int32_t k = end - 1; k >= begin; k--) if (eq_elem(pg.get(), pg->v[(size_t)k], sv)) { found = k; break; }
                } else if (fno == 40) {
                    int32_t f = A(1), obj = Aaux(1);
                    for (int32_t k = end - 1; k >= begin; k--) { std::vector<int32_t> out; if (invoke(f, obj, {pg->v[(size_t)k]}, out) && !out.empty() && out[0]) { found = k; break; } }
                } else {
                    int32_t f = A(3), obj = Aaux(3);
                    for (int32_t k = end - 1; k >= begin; k--) { std::vector<int32_t> out; if (invoke(f, obj, {pg->v[(size_t)k]}, out) && !out.empty() && out[0]) { found = k; break; } }
                }
                ret_int(found);
                break;
            }
            case 43: case 45: case 47: {  // LowerBound / UpperBound / BinarySearch (Search)
                auto pg = ensure(0);
                if (!pg) { ret_int(-1); break; }
                int32_t sv = A(1);
                int lo = 0, hi = (int)pg->v.size();
                while (lo < hi) { int mid = (lo + hi) / 2; bool less = fno == 45 ? lt_elem(pg.get(), sv, pg->v[(size_t)mid]) || eq_elem(pg.get(), sv, pg->v[(size_t)mid]) : lt_elem(pg.get(), pg->v[(size_t)mid], sv); if (less) lo = mid + 1; else hi = mid; }
                if (fno == 47) { ret_int(lo < (int)pg->v.size() && eq_elem(pg.get(), pg->v[(size_t)lo], sv) ? lo : -1); }
                else ret_int(lo);
                break;
            }
            case 44: case 46: case 48: {  // *Bound/BinarySearch (Func)
                auto pg = ensure(0);
                if (!pg) { ret_int(-1); break; }
                int32_t f = A(1), obj = Aaux(1);
                int lo = 0, hi = (int)pg->v.size();
                while (lo < hi) {
                    int mid = (lo + hi) / 2;
                    std::vector<int32_t> out;
                    int r = invoke(f, obj, {pg->v[(size_t)mid]}, out) && !out.empty() ? out[0] : 0;
                    bool go_right = fno == 46 ? r <= 0 : r < 0;
                    if (go_right) lo = mid + 1; else hi = mid;
                }
                if (fno == 48) {
                    bool ok = false;
                    if (lo < (int)pg->v.size()) { std::vector<int32_t> out; ok = invoke(f, obj, {pg->v[(size_t)lo]}, out) && !out.empty() && out[0] == 0; }
                    ret_int(ok ? lo : -1);
                } else ret_int(lo);
                break;
            }
            case 49: {  // IsExist(self, Search)
                auto pg = ensure(0);
                bool found = false;
                if (pg) { int32_t sv = A(1); for (auto& e : pg->v) if (eq_elem(pg.get(), e, sv)) { found = true; break; } }
                ret_bool(found);
                break;
            }
            case 50: {  // IsExist(self, Func)
                auto pg = ensure(0);
                int32_t f = A(1), obj = Aaux(1);
                bool found = false;
                if (pg) for (auto& e : pg->v) { std::vector<int32_t> out; if (invoke(f, obj, {e}, out) && !out.empty() && out[0]) { found = true; break; } }
                ret_bool(found);
                break;
            }
            case 51: {  // Where(self, Func) -> array
                auto pg = ensure(0);
                int32_t f = A(1), obj = Aaux(1);
                int32_t ns = alloc_slot(1);
                auto dst = std::make_shared<Page>();
                dst->kind = 3;
                dst->rank = 1;
                dst->a_type = pg ? pg->a_type : gen;
                dst->struct_type = pg ? pg->struct_type : -1;
                if (pg) for (auto& e : pg->v) { std::vector<int32_t> out; if (invoke(f, obj, {e}, out) && !out.empty() && out[0]) dst->v.push_back(e); }
                heap[ns].page = dst;
                hret_slot = ns;
                hret_set = true;
                break;
            }
            case 52: {  // Reverse(self)
                auto pg = ensure(0);
                if (pg) std::reverse(pg->v.begin(), pg->v.end());
                break;
            }
            case 53: {  // Shuffle(self, Seed)
                auto pg = ensure(0);
                if (pg && pg->v.size() > 1) {
                    uint64_t sd = (uint64_t)(uint32_t)A(1);
                    if (sd == 0) sd = 0x9E3779B97F4A7C15ull;
                    for (size_t k = pg->v.size() - 1; k > 0; k--) {
                        sd ^= sd >> 12; sd ^= sd << 25; sd ^= sd >> 27;
                        size_t j = (size_t)((sd * 2685821657736338717ull) % (k + 1));
                        std::swap(pg->v[k], pg->v[j]);
                    }
                }
                break;
            }
            case 54: case 55: {  // Unique(self[, Func])
                auto pg = ensure(0);
                if (!pg) break;
                int32_t f = fno == 55 ? A(1) : -1, obj = Aaux(1);
                std::vector<int32_t> outv;
                for (auto& e : pg->v) {
                    bool dup = false;
                    for (auto& p : outv) {
                        if (f < 0) { if (eq_elem(pg.get(), e, p)) { dup = true; break; } }
                        else { std::vector<int32_t> o2; if (invoke(f, obj, {e, p}, o2) && !o2.empty() && o2[0]) { dup = true; break; } }
                    }
                    if (!dup) outv.push_back(e);
                }
                pg->v.swap(outv);
                break;
            }
            case 56: case 57: {  // At(self, Index) -> ref T
                auto pg = ensure(0);
                int32_t idx = A(1);
                if (pg && idx >= 0 && idx < (int32_t)pg->v.size()) ret_ref(A(0), idx, pg->v[(size_t)idx]);
                else ret_ref(A(0), -1, 0);
                break;
            }
            case 58: case 59: case 60: case 61: {  // First(self[, Func]) -> ref T
                auto pg = ensure(0);
                int32_t f = (fno == 60 || fno == 61) ? A(1) : -1, obj = Aaux(1);
                int found = -1;
                if (pg) {
                    for (size_t k = 0; k < pg->v.size(); k++) {
                        if (f < 0) { found = (int)k; break; }
                        std::vector<int32_t> out; if (invoke(f, obj, {pg->v[k]}, out) && !out.empty() && out[0]) { found = (int)k; break; }
                    }
                }
                ret_ref(A(0), found, found >= 0 ? pg->v[(size_t)found] : 0);
                break;
            }
            case 62: case 63: case 64: case 65: {  // Last(self[, Func]) -> ref T
                auto pg = ensure(0);
                int32_t f = (fno == 64 || fno == 65) ? A(1) : -1, obj = Aaux(1);
                int found = -1;
                if (pg) {
                    for (int k = (int)pg->v.size() - 1; k >= 0; k--) {
                        if (f < 0) { found = k; break; }
                        std::vector<int32_t> out; if (invoke(f, obj, {pg->v[(size_t)k]}, out) && !out.empty() && out[0]) { found = k; break; }
                    }
                }
                ret_ref(A(0), found, found >= 0 ? pg->v[(size_t)found] : 0);
                break;
            }
            case 66: case 68: case 70: case 72: {  // Min/Max (Compare) → ref T
                auto pg = ensure(0);
                int32_t f = (fno == 68 || fno == 72) ? A(1) : -1, obj = Aaux(1);
                bool is_max = fno == 70 || fno == 72;
                int best = -1;
                if (pg) {
                    for (size_t k = 0; k < pg->v.size(); k++) {
                        if (best < 0) { best = (int)k; continue; }
                        bool take = false;
                        if (f < 0) take = is_max ? lt_elem(pg.get(), pg->v[(size_t)best], pg->v[k]) : lt_elem(pg.get(), pg->v[k], pg->v[(size_t)best]);
                        else { std::vector<int32_t> out; int r = invoke(f, obj, {pg->v[k], pg->v[(size_t)best]}, out) && !out.empty() ? out[0] : 0; take = is_max ? r > 0 : r < 0; }
                        if (take) best = (int)k;
                    }
                }
                ret_ref(A(0), best, best >= 0 ? pg->v[(size_t)best] : 0);
                break;
            }
            case 67: case 69: case 71: case 73: {  // Min/Max with only min/max no ref callback variants
                auto pg = ensure(0);
                bool is_max = fno == 71 || fno == 73;
                int best = -1;
                if (pg) for (size_t k = 0; k < pg->v.size(); k++) {
                    if (best < 0) { best = (int)k; continue; }
                    bool take = is_max ? lt_elem(pg.get(), pg->v[(size_t)best], pg->v[k]) : lt_elem(pg.get(), pg->v[k], pg->v[(size_t)best]);
                    if (take) best = (int)k;
                }
                ret_ref(A(0), best, best >= 0 ? pg->v[(size_t)best] : 0);
                break;
            }
            default:
                return false;
        }
        return true;
    }

    // ------------------------------------------------------------ String
    if (lib == "String") {
        const std::string& enc = encoding;
        auto self_s = [&]() -> std::string { return str(A(0)); };
        auto arg_s = [&](int i) -> std::string { return A(i) >= 0 && A(i) < (int32_t)heap.size() && heap[(size_t)A(i)].str ? heap[(size_t)A(i)].str->s : std::string(); };
        auto ret_native = [&](const std::string& native) { hret_type = T_STRING; hret_str = native; hret_set = true; };
        auto self_mut = [&](const std::string& v) { if (A(0) > 0 && A(0) < (int32_t)heap.size() && heap[(size_t)A(0)].str) heap[(size_t)A(0)].str->s = v; };
        switch (fno) {
            case 0: {  // Int
                std::string u = sys4_to_utf8(self_s(), enc);
                ret_int(std::atoi(u.c_str()));
                break;
            }
            case 1: {  // Float
                std::string u = sys4_to_utf8(self_s(), enc);
                ret_float((float)std::atof(u.c_str()));
                break;
            }
            case 2: {  // Length (characters)
                ret_int(v11_char_len(self_s(), enc));
                break;
            }
            case 3: {  // LengthByte
                ret_int((int32_t)self_s().size());
                break;
            }
            case 4: {  // Empty
                ret_bool(self_s().empty());
                break;
            }
            case 5: {  // PushBack(self, Chara)
                std::string sv = self_s();
                int32_t cp = A(1);
                std::string u = sys4_to_utf8(sv, enc);
                // append UTF-8 encoding of code point cp
                std::string nu = u;
                uint32_t c = (uint32_t)cp;
                if (c < 0x80) nu.push_back((char)c);
                else if (c < 0x800) { nu.push_back((char)(0xC0 | (c >> 6))); nu.push_back((char)(0x80 | (c & 0x3F))); }
                else if (c < 0x10000) { nu.push_back((char)(0xE0 | (c >> 12))); nu.push_back((char)(0x80 | ((c >> 6) & 0x3F))); nu.push_back((char)(0x80 | (c & 0x3F))); }
                else { nu.push_back((char)(0xF0 | (c >> 18))); nu.push_back((char)(0x80 | ((c >> 12) & 0x3F))); nu.push_back((char)(0x80 | ((c >> 6) & 0x3F))); nu.push_back((char)(0x80 | (c & 0x3F))); }
                self_mut(sys4_from_utf8(nu, enc));
                break;
            }
            case 6: {  // PopBack(self)
                std::string sv = self_s();
                if (!sv.empty()) {
                    int n = v11_char_len(sv, enc);
                    self_mut(sv.substr(0, v11_byte_off(sv, enc, n - 1)));
                }
                break;
            }
            case 7: {  // Erase(self, Index, Length)
                std::string sv = self_s();
                int idx = A(1), len = A(2);
                size_t a = v11_byte_off(sv, enc, idx), b = v11_byte_off(sv, enc, idx + len);
                if (a < sv.size()) self_mut(sv.substr(0, a) + sv.substr(std::min(b, sv.size())));
                break;
            }
            case 8: {  // Insert(self, Index, Text)
                std::string sv = self_s();
                size_t a = v11_byte_off(sv, enc, A(1));
                if (a > sv.size()) a = sv.size();
                self_mut(sv.substr(0, a) + arg_s(2) + sv.substr(a));
                break;
            }
            case 9: {  // Find(self, Key)
                const std::string sv = self_s();
                const std::string key = arg_s(1);
                size_t p = sv.find(key);
                ret_int(p == std::string::npos ? -1 : v11_char_index(sv, enc, p));
                break;
            }
            case 10: {  // FindLast(self, Key)
                const std::string sv = self_s();
                const std::string key = arg_s(1);
                size_t p = sv.rfind(key);
                ret_int(p == std::string::npos ? -1 : v11_char_index(sv, enc, p));
                break;
            }
            case 11: {  // Contains
                ret_bool(self_s().find(arg_s(1)) != std::string::npos);
                break;
            }
            case 12: {  // StartsWith
                const std::string sv = self_s(), t = arg_s(1);
                ret_bool(sv.size() >= t.size() && sv.compare(0, t.size(), t) == 0);
                break;
            }
            case 13: {  // EndsWith
                const std::string sv = self_s(), t = arg_s(1);
                ret_bool(sv.size() >= t.size() && sv.compare(sv.size() - t.size(), t.size(), t) == 0);
                break;
            }
            case 19: {  // Replace(self, Key, Replacer)
                const std::string sv = self_s(), key = arg_s(1), rep = arg_s(2);
                std::string out;
                if (key.empty()) out = sv;
                else {
                    size_t pos = 0;
                    for (;;) {
                        size_t p = sv.find(key, pos);
                        if (p == std::string::npos) { out += sv.substr(pos); break; }
                        out += sv.substr(pos, p - pos) + rep;
                        pos = p + key.size();
                    }
                }
                ret_native(out);
                break;
            }
            case 21: {  // GetPart(self, Index)
                const std::string sv = self_s();
                size_t a = v11_byte_off(sv, enc, A(1));
                ret_native(a < sv.size() ? sv.substr(a) : std::string());
                break;
            }
            case 22: {  // GetPart(self, Index, Length)
                const std::string sv = self_s();
                size_t a = v11_byte_off(sv, enc, A(1)), b = v11_byte_off(sv, enc, A(1) + A(2));
                if (a >= sv.size()) ret_native(std::string());
                else ret_native(sv.substr(a, std::min(b, sv.size()) - a));
                break;
            }
            case 27: {  // ToLower
                std::string sv = self_s();
                for (char& ch : sv) if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
                ret_native(sv);
                break;
            }
            case 28: {  // ToUpper
                std::string sv = self_s();
                for (char& ch : sv) if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
                ret_native(sv);
                break;
            }
            case 29: {  // Trim
                std::string sv = self_s();
                const char* ws = " \t\r\n";
                size_t a = sv.find_first_not_of(ws), b = sv.find_last_not_of(ws);
                ret_native(a == std::string::npos ? std::string() : sv.substr(a, b - a + 1));
                break;
            }
            case 30: {  // Trim(CharList)
                std::string sv = self_s(), cs = arg_s(1);
                if (cs.empty()) { ret_native(sv); break; }
                std::vector<std::string> chars;
                for (size_t i = 0; i < cs.size();) { size_t w = v11_char_width(enc, (unsigned char)cs[i]); if (i + w > cs.size()) w = 1; chars.push_back(cs.substr(i, w)); i += w; }
                size_t a = 0, b = sv.size();
                bool changed = true;
                while (changed && a < b) {
                    changed = false;
                    for (auto& c : chars) {
                        if (a + c.size() <= b && sv.compare(a, c.size(), c) == 0) { a += c.size(); changed = true; break; }
                    }
                }
                changed = true;
                while (changed && a < b) {
                    changed = false;
                    for (auto& c : chars) {
                        if (b >= a + c.size() && sv.compare(b - c.size(), c.size(), c) == 0) { b -= c.size(); changed = true; break; }
                    }
                }
                ret_native(sv.substr(a, b - a));
                break;
            }
            case 31: {  // TrimStart(self)
                std::string sv = self_s();
                size_t a = sv.find_first_not_of(" \t\r\n");
                ret_native(a == std::string::npos ? std::string() : sv.substr(a));
                break;
            }
            case 32:   // TrimStart(self, CharList)
            case 34: {  // TrimEnd(self, CharList)
                std::string sv = self_s(), cs = arg_s(1);
                std::vector<std::string> chars;
                for (size_t i = 0; i < cs.size();) { size_t w = v11_char_width(enc, (unsigned char)cs[i]); if (i + w > cs.size()) w = 1; chars.push_back(cs.substr(i, w)); i += w; }
                size_t a = 0, b = sv.size();
                bool changed = true;
                if (fno == 32) {
                    while (changed && a < b) { changed = false; for (auto& c : chars) if (a + c.size() <= b && sv.compare(a, c.size(), c) == 0) { a += c.size(); changed = true; break; } }
                } else {
                    while (changed && a < b) { changed = false; for (auto& c : chars) if (b >= a + c.size() && sv.compare(b - c.size(), c.size(), c) == 0) { b -= c.size(); changed = true; break; } }
                }
                ret_native(sv.substr(a, b - a));
                break;
            }
            case 33: {  // TrimEnd(self)
                std::string sv = self_s();
                size_t b = sv.find_last_not_of(" \t\r\n");
                ret_native(b == std::string::npos ? std::string() : sv.substr(0, b + 1));
                break;
            }
            default:
                return false;
        }
        return true;
    }
    // ------------------------------------------------------------ AIN v11+ runtime glue
    if (lib == "system") {
        if (fn == "GetTime") {
            static const auto t0 = std::chrono::steady_clock::now();
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
            ret_int((int32_t)(ms & 0x7fffffff));
            return true;
        }
        if (fn == "ExistSaveFile" || fn == "DeleteSaveFile" || fn == "CopySaveFile") { ret_bool(false); return true; }
        if (fn == "GetSaveFolderName") { ret_string("SaveData"); return true; }
        if (fn == "GetGameName") { ret_string(game_name); return true; }
        if (fn == "Output") { hret_type = T_STRING; hret_str = hargs.empty() ? std::string() : hraw(0); hret_set = true; return true; }
        if (fn == "GetFuncStackName") { ret_string(""); return true; }
        if (fn == "ExistFunc") { ret_bool(ain.func_index.count(hutf8(0)) != 0); return true; }
        if (fn == "IsDebugMode") { ret_bool(false); return true; }
        if (fn == "Sleep" || fn == "Peek" || fn == "Reset") { ret_void(); return true; }
        return false;
    }
    if (lib == "Delegate") {
        // self:67 = delegate variable slot; Func:95 = (aux=object/env page, raw=function index)
        if (fn == "Numof") { Page* p = page(A(0)); ret_int(p && p->kind == 4 ? (int)(p->v.size() / 3) : 0); return true; }
        if (fn == "Empty") { Page* p = page(A(0)); ret_bool(!p || p->kind != 4 || p->v.empty()); return true; }
        if (fn == "Exist") {
            Page* p = page(A(0)); int fno = A(1), obj = Aaux(1); bool found = false;
            if (p && p->kind == 4) for (size_t k = 0; k + 2 < p->v.size(); k += 3) if (p->v[k] == obj && p->v[k + 1] == fno) { found = true; break; }
            ret_bool(found); return true;
        }
        if (fn == "Clear") {
            int32_t s = A(0);
            if (vs(s)) { heap[s].page = std::make_shared<Page>(); heap[s].page->kind = 4; }
            ret_void(); return true;
        }
        if (fn == "Set" || fn == "Add") {
            int32_t self = A(0); int fno = A(1), obj = Aaux(1);
            Page* pg = page(self);
            if (!pg && vs(self)) { heap[self].page = std::make_shared<Page>(); heap[self].page->kind = 4; pg = heap[self].page.get(); }
            if (pg) {
                if (pg->kind != 4) pg->kind = 4;
                if (fn == "Set") pg->v.clear();
                bool dup = false;
                for (size_t k = 0; k + 2 < pg->v.size(); k += 3) if (pg->v[k] == obj && pg->v[k + 1] == fno) dup = true;
                if (!dup) pg->v.insert(pg->v.end(), {obj, fno, 0});
            }
            ret_void(); return true;
        }
        if (fn == "Erase") {
            Page* pg = page(A(0)); int fno = A(1), obj = Aaux(1);
            if (pg && pg->kind == 4) for (size_t k = 0; k + 2 < pg->v.size(); k += 3) if (pg->v[k] == obj && pg->v[k + 1] == fno) { pg->v.erase(pg->v.begin() + (long)k, pg->v.begin() + (long)k + 3); break; }
            ret_void(); return true;
        }
        return false;
    }
    if (lib == "CrayfishLogViewer") {
        if (fn == "OpenViewer" || fn == "IsOpenedViewer" || fn == "AddText" || fn == "ClearText") { ret_bool(false); return true; }
        if (fn == "CloseViewer") { ret_bool(true); return true; }
        ret_void(); return true;
    }
    if (lib == "SystemService") {
        if (fn == "GetGameVersionByText") {
            // Rance10's main() validates the returned version text by slicing fixed
            // character positions (2..4/10..14/22..26 = "sdf"/"f29fo"/"sdhf1", and
            // matching digits at 6/29 and 18/31). Serve a text satisfying that format.
            ret_raw_string("Vesdf 1   f29fo   0   sdhf1  1 0");
            return true;
        }
        if (fn == "GetGameViewScaleRate") { ret_float(1.0f); return true; }
        if (fn == "GetViewWidth") { ret_int(gfx ? gfx->width : 800); return true; }
        if (fn == "GetViewHeight") { ret_int(gfx ? gfx->height : 600); return true; }
        if (fn == "ShowWaitMessage") { ret_void(); return true; }
        return false;
    }
    if (lib == "Sys43VM") {
        if (fn == "GetFunctionNameList" || fn == "WriteGroupSaveComment" || fn == "ReadGroupSaveComment") { ret_bool(false); return true; }
        if (fn == "BeginProfiler" || fn == "EndProfiler") { ret_bool(true); return true; }
        if (fn == "GetActualNumofPage") { ret_int(1); return true; }
        if (fn == "GetActualMemorySize") { ret_int(64 * 1024 * 1024); return true; }
        return false;
    }
    // ------------------------------------------------------------ PartsEngine (partial, Rance10 GUI)
    if (lib == "PartsEngine") {
        // Message queue: empty by default so the AIN message pump exits its loop.
        if (fn == "PopMessage" || fn == "ReleaseMessage") { ret_void(); return true; }
        if (fn == "GetMessageType") { ret_int(-1); return true; }
        if (fn == "GetMessagePartsNumber") { ret_int(0); return true; }
        if (fn == "GetMessageDelegateIndex" || fn == "GetDelegateIndex") { ret_int(-1); return true; }
        if (fn == "GetMessageVariableCount") { ret_int(0); return true; }
        if (fn == "GetMessageVariableType" || fn == "GetMessageVariableInt" || fn == "GetMessageVariableBool") { ret_int(0); return true; }
        if (fn == "GetMessageVariableFloat") { ret_float(0.0f); return true; }
        if (fn == "GetMessageVariableString") { ret_string(""); return true; }
        if (fn == "GetFreeNumber") { static int32_t next_num = 1; ret_int(next_num++); return true; }
        if (fn == "IsExist") { ret_bool(false); return true; }
        if (fn == "GetActiveController" || fn == "GetActiveParts") { ret_int(0); return true; }
        if (fn == "GetControllerLength") { ret_int(1); return true; }
        if (fn == "GetControllerID") { ret_int(hint(0) == 0 ? 0 : -1); return true; }
        if (fn == "GetControllerIndex") { ret_int(hint(0) == 0 ? 0 : -1); return true; }
        if (fn == "AddController") { ret_int(0); return true; }
        if (fn == "SetActiveController") { ret_void(); return true; }
        if (fn == "Parts_BuildPartsConstructionProcess") { ret_bool(true); return true; }
        if (fn == "Parts_ClearPartsConstructionProcess") { ret_bool(true); return true; }
        if (fn == "AddPartsConstructionProcess") { ret_bool(true); return true; }
        if (fn == "GetComponentType") { ret_int(0); return true; }
        if (fn == "GetComponentPosX" || fn == "GetComponentPosY") { ret_float(0.0f); return true; }
        if (fn == "GetComponentPosZ") { ret_int(0); return true; }
        if (fn == "Parts_GetPartsWidth" || fn == "Parts_GetPartsHeight") { ret_int(0); return true; }
        if (fn == "Parts_GetPartsSize") { return true; }
        if (fn == "GetComponentAlpha") { ret_int(255); return true; }
        if (fn == "IsComponentShow") { ret_bool(true); return true; }
        if (fn == "GetComponentMulColorR" || fn == "GetComponentMulColorG" || fn == "GetComponentMulColorB") { ret_int(255); return true; }
        if (fn == "GetComponentAddColorR" || fn == "GetComponentAddColorG" || fn == "GetComponentAddColorB") { ret_int(0); return true; }
        if (fn == "GetButtonText" || fn == "GetCheckBoxText" || fn == "GetTextBoxText" || fn == "GetComboBoxText" || fn == "GetMultiTextBoxText" || fn == "GetMessageWindowText") { ret_string(""); return true; }
        if (fn == "GetComment") { ret_string(""); return true; }
        if (fn == "GetPartsComment") { ret_string(""); return true; }
        if (fn == "GetNodeNameCount" || fn == "GetEXNameCount" || fn == "NumofActivityParts") { ret_int(0); return true; }
        if (fn == "IsExistActivity") { ret_bool(false); return true; }
        if (fn == "GetActivityPartsNumber" || fn == "GetActivityEXID") { ret_int(-1); return true; }
        if (fn == "ReadActivityFile" || fn == "WriteActivityFile" || fn == "IsExistActivityFile") { ret_bool(false); return true; }
        if (fn == "UpdateComponent" || fn == "UpdateMatrix" || fn == "BeginInput" || fn == "EndInput") { ret_void(); return true; }
        if (fn == "GetClickNumber") { ret_int(0); return true; }
        if (fn == "GetClickMissSoundName") { ret_string(""); return true; }
        // Unknown PartsEngine entry: return a zero/false default rather than relying
        // on the generic fallback (keeps HLL-miss list meaningful for the report).
        return false;
    }
    (void)Aaux;
    (void)fn;
    return false;
}

}  // namespace sys4
}  // namespace vgemu
