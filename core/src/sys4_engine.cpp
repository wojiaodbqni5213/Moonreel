// VGEmu core — System4 engine (IEngine implementation: probe/start/step/input/render)
#include "vgemu/sys4.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "vgemu/fsutil.h"
#include "vgemu/game_config.h"
#include "vgemu/soft_surface.h"
#include "vgemu/sys4_internal.h"
#include "vgemu/zip.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace vgemu {

using namespace sys4;

struct Sys4Engine::Impl {
    std::unique_ptr<Vm> vm;
    GfxState gfx;
    std::thread th;
    std::atomic<bool> exited{false};
    std::atomic<int> frame_count{0};
    std::atomic<bool> auto_click{false};
    SoftGlyphRaster glyph;
    std::string err;
    std::string ain_file;
    int probe_score = 0;
    bool started = false;
    bool cfg_font_active = false;
    vgemu::VgemuConfig game_cfg;
    std::mutex tick_mu;
    std::condition_variable tick_cv;
};

#ifdef _WIN32
static std::wstring sys4_widen(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)std::max(0, n), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}
// Read the family name (nameID 1 or 16) from a TTF/OTF/TTC file (first font).
static std::wstring sys4_font_family(const std::vector<uint8_t>& d) {
    auto rd16 = [&](size_t o) -> uint16_t { return o + 2 <= d.size() ? (uint16_t)((d[o] << 8) | d[o + 1]) : 0; };
    auto rd32 = [&](size_t o) -> uint32_t { return o + 4 <= d.size() ? ((uint32_t)d[o] << 24) | ((uint32_t)d[o + 1] << 16) | ((uint32_t)d[o + 2] << 8) | d[o + 3] : 0; };
    if (d.size() < 12) return std::wstring();
    size_t base = 0;
    if (d[0] == 't' && d[1] == 't' && d[2] == 'c' && d[3] == 'f') {
        if (d.size() < 16) return std::wstring();
        base = rd32(12);
        if (base + 12 > d.size()) return std::wstring();
    }
    uint16_t nt = rd16(base + 4);
    size_t name_off = 0, name_len = 0;
    for (uint16_t i = 0; i < nt; i++) {
        size_t rec = base + 12 + (size_t)i * 16;
        if (rec + 16 > d.size()) break;
        if (d[rec] == 'n' && d[rec + 1] == 'a' && d[rec + 2] == 'm' && d[rec + 3] == 'e') {
            name_off = rd32(rec + 8);
            name_len = rd32(rec + 12);
            break;
        }
    }
    if (!name_off || name_off + 6 > d.size() || name_off + name_len > d.size()) return std::wstring();
    uint16_t count = rd16(name_off + 2);
    uint16_t str_off = rd16(name_off + 4);
    std::wstring best16, best1;
    for (uint16_t i = 0; i < count; i++) {
        size_t r = name_off + 6 + (size_t)i * 12;
        if (r + 12 > d.size()) break;
        uint16_t plat = rd16(r), lang = rd16(r + 4), nid = rd16(r + 6), len = rd16(r + 8), off = rd16(r + 10);
        if (nid != 1 && nid != 16) continue;
        size_t so = name_off + str_off + off;
        if (so + len > d.size()) continue;
        if (plat == 3 && (lang == 0x409 || best16.empty())) {
            std::wstring w;
            for (size_t k = 0; k + 1 < len; k += 2) w.push_back((wchar_t)rd16(so + k));
            if (!w.empty() && (nid == 16 || best16.empty())) best16 = w;
        } else if (plat == 1 && best1.empty()) {
            std::wstring w;
            for (size_t k = 0; k < len; k++) w.push_back((wchar_t)d[so + k]);
            best1 = w;
        }
    }
    return !best16.empty() ? best16 : best1;
}
// GDI glyph rasterizer for an explicit face (from vgemu_config.json / VGEMU_FONT_FILE).
static SoftGlyphRaster sys4_make_gdi_raster(const std::wstring& face) {
    struct GdiState {
        HDC dc = nullptr;
        HFONT font = nullptr;
        HBITMAP bmp = nullptr;
        void* bits = nullptr;
        int size = -1, w = 0, h = 0;
        std::wstring cur_face;
    };
    static GdiState st;
    std::wstring use_face = face;
    return [use_face](uint32_t cp, int size, SoftGlyph& out) -> bool {
        if (cp == 0 || cp > 0xFFFF) return false;
        if (!st.dc) st.dc = CreateCompatibleDC(nullptr);
        if (st.size != size || !st.bmp || st.cur_face != use_face) {
            if (st.bmp) { DeleteObject(st.bmp); st.bmp = nullptr; }
            if (st.font) { DeleteObject(st.font); st.font = nullptr; }
            std::vector<const wchar_t*> faces;
            if (!use_face.empty()) faces.push_back(use_face.c_str());
            faces.push_back(L"Microsoft YaHei");
            faces.push_back(L"SimHei");
            faces.push_back(L"MS Gothic");
            faces.push_back(L"SimSun");
            for (const wchar_t* f : faces) {
                st.font = CreateFontW(-size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                      OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, f);
                if (st.font) break;
            }
            int tm_h = size;
            if (st.font) {
                TEXTMETRICW tm{};
                HGDIOBJ of = SelectObject(st.dc, st.font);
                GetTextMetricsW(st.dc, &tm);
                SelectObject(st.dc, of);
                if (tm.tmHeight > tm_h) tm_h = tm.tmHeight;
            }
            st.w = size + 4;
            st.h = tm_h + 4;
            BITMAPINFO bi;
            std::memset(&bi, 0, sizeof(bi));
            bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bi.bmiHeader.biWidth = st.w;
            bi.bmiHeader.biHeight = -st.h;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            st.bmp = CreateDIBSection(st.dc, &bi, DIB_RGB_COLORS, &st.bits, nullptr, 0);
            st.size = size;
            st.cur_face = use_face;
        }
        if (!st.bmp) return false;
        wchar_t wc[2] = {(wchar_t)cp, 0};
        HGDIOBJ oldbmp = SelectObject(st.dc, st.bmp);
        HGDIOBJ oldfont = SelectObject(st.dc, st.font);
        RECT rc = {0, 0, st.w, st.h};
        HBRUSH black = (HBRUSH)GetStockObject(BLACK_BRUSH);
        FillRect(st.dc, &rc, black);
        SetBkMode(st.dc, TRANSPARENT);
        SetTextColor(st.dc, RGB(255, 255, 255));
        TextOutW(st.dc, 2, 2, wc, 1);
        GdiFlush();
        out.width = st.w;
        out.height = st.h;
        out.alpha.assign((size_t)st.w * (size_t)st.h, 0);
        const uint8_t* px = (const uint8_t*)st.bits;
        for (int i = 0; i < st.w * st.h; ++i) out.alpha[(size_t)i] = px[i * 4 + 1];
        SelectObject(st.dc, oldfont);
        SelectObject(st.dc, oldbmp);
        return true;
    };
}
#endif

Sys4Engine::Sys4Engine() : impl_(new Impl()) {}
Sys4Engine::~Sys4Engine() {
    if (impl_ && impl_->vm) {
        impl_->vm->halted = true;
        {
            std::lock_guard<std::mutex> lk(impl_->vm->wait_mu);
        }
        impl_->vm->wait_cv.notify_all();
    }
    if (impl_ && impl_->th.joinable()) impl_->th.join();
}

static std::string lower_str(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

// Patch-aware main-script selection: AliceSoft games declare their entry AIN in
// AliceStart.ini / System40.ini as `CodeName = "..."`. Fan patches (e.g. Rance7
// AliceCN.ain, Rance02 ランス０２.ain) change that value; honouring it ensures the
// patched script wins over the original even when both files are present.
static std::string sys4_ini_codename(const std::string& root) {
    std::vector<DirEntry> ents;
    if (!list_dir_utf8(root, ents)) return std::string();
    const char* ini_names[] = {"system40.ini", "alicestart.ini"};
    for (const char* want : ini_names) {
        std::string ini_path;
        for (const auto& e : ents) {
            if (e.is_dir) continue;
            if (lower_str(e.name) == want) { ini_path = root + "/" + e.name; break; }
        }
        if (ini_path.empty()) continue;
        std::vector<uint8_t> raw;
        if (!read_file_utf8(ini_path, raw) || raw.empty()) continue;
        std::string txt((const char*)raw.data(), raw.size());
        if (txt.size() >= 3 && (unsigned char)txt[0] == 0xEF && (unsigned char)txt[1] == 0xBB && (unsigned char)txt[2] == 0xBF) txt.erase(0, 3);
        size_t pos = 0;
        while (pos <= txt.size()) {
            size_t nl = txt.find_first_of("\r\n", pos);
            std::string line = txt.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
            pos = nl == std::string::npos ? txt.size() + 1 : nl + 1;
            auto trim = [](std::string x) {
                size_t a = x.find_first_not_of(" \t");
                size_t b = x.find_last_not_of(" \t");
                return a == std::string::npos ? std::string() : x.substr(a, b - a + 1);
            };
            size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string key = trim(line.substr(0, eq));
            if (lower_str(key) != "codename") continue;
            std::string val = trim(line.substr(eq + 1));
            if (val.size() >= 2 && val.front() == '"' && val.back() == '"') val = val.substr(1, val.size() - 2);
            if (val.empty()) continue;
            if (is_valid_utf8(val)) return val;
            // INI files are usually Shift-JIS; a few fan patches rewrote them in GBK.
            std::string u = sys4_to_utf8(val, "cp932");
            if (!u.empty()) return u;
            return val;
        }
    }
    return std::string();
}

// Read `ViewWidth` / `ViewHeight` from the game's own AliceStart.ini / System40.ini.
// Values are plain ASCII digits in both Shift-JIS and GBK INIs. Out-of-range or
// missing values leave the 800x600 default in place.
static void sys4_ini_view_size(const std::string& root, int& w, int& h) {
    std::vector<DirEntry> ents;
    if (!list_dir_utf8(root, ents)) return;
    int vw = w, vh = h;
    const char* ini_names[] = {"alicestart.ini", "system40.ini"};
    for (const char* want : ini_names) {
        std::string ini_path;
        for (const auto& e : ents) {
            if (e.is_dir) continue;
            if (lower_str(e.name) == want) { ini_path = root + "/" + e.name; break; }
        }
        if (ini_path.empty()) continue;
        std::vector<uint8_t> raw;
        if (!read_file_utf8(ini_path, raw) || raw.empty()) continue;
        std::string txt((const char*)raw.data(), raw.size());
        size_t pos = 0;
        while (pos <= txt.size()) {
            size_t nl = txt.find_first_of("\r\n", pos);
            std::string line = txt.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
            pos = nl == std::string::npos ? txt.size() + 1 : nl + 1;
            auto trim = [](std::string x) {
                size_t a = x.find_first_not_of(" \t");
                size_t b = x.find_last_not_of(" \t");
                return a == std::string::npos ? std::string() : x.substr(a, b - a + 1);
            };
            size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string key = lower_str(trim(line.substr(0, eq)));
            if (key != "viewwidth" && key != "viewheight") continue;
            std::string val = trim(line.substr(eq + 1));
            int n = std::atoi(val.c_str());
            if (n < 1) continue;
            if (key == "viewwidth") vw = n;
            else vh = n;
        }
    }
    if (vw >= 320 && vw <= 4096 && vh >= 240 && vh <= 4096) { w = vw; h = vh; }
}

// System40 `config.ini` [set] Fontname=/FontSize= (fan patches set e.g. 黑体 / 100).
// Fontname names a UI face for the glyph rasterizer; FontSize is a percent scale.
static void sys4_config_ini_font(const std::string& root, std::string& face_utf8, int& font_scale) {
    std::vector<DirEntry> ents;
    if (!list_dir_utf8(root, ents)) return;
    std::string path;
    for (const auto& e : ents) {
        if (e.is_dir) continue;
        if (lower_str(e.name) == "config.ini") { path = root + "/" + e.name; break; }
    }
    if (path.empty()) return;
    std::vector<uint8_t> raw;
    if (!read_file_utf8(path, raw) || raw.empty()) return;
    std::string txt((const char*)raw.data(), raw.size());
    if (txt.size() >= 3 && (unsigned char)txt[0] == 0xEF && (unsigned char)txt[1] == 0xBB && (unsigned char)txt[2] == 0xBF) txt.erase(0, 3);
    size_t pos = 0;
    while (pos <= txt.size()) {
        size_t nl = txt.find_first_of("\r\n", pos);
        std::string line = txt.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = nl == std::string::npos ? txt.size() + 1 : nl + 1;
        auto trim = [](std::string x) {
            size_t a = x.find_first_not_of(" \t");
            size_t b = x.find_last_not_of(" \t");
            return a == std::string::npos ? std::string() : x.substr(a, b - a + 1);
        };
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = lower_str(trim(line.substr(0, eq)));
        std::string val = trim(line.substr(eq + 1));
        if (val.size() >= 2 && val.front() == '"' && val.back() == '"') val = val.substr(1, val.size() - 2);
        if (key == "fontname" && !val.empty()) {
            if (is_valid_utf8(val)) face_utf8 = val;
            else {
                std::string u = sys4_to_utf8(val, "gbk");
                if (u.empty() || !is_valid_utf8(u)) u = sys4_to_utf8(val, "cp932");
                face_utf8 = u;
            }
        } else if (key == "fontsize") {
            int n = std::atoi(val.c_str());
            if (n >= 50 && n <= 300) font_scale = n;
        }
    }
}

int Sys4Engine::probe(const GameSource& src) const {
    std::vector<DirEntry> ents;
    if (!list_dir_utf8(src.root, ents)) return 0;
    int score = 0;
    int ains = 0, alds = 0, afas = 0, ex = 0, fnl = 0, wai = 0;
    for (const auto& e : ents) {
        if (e.is_dir) continue;
        std::string low = lower_str(e.name);
        auto ends = [&](const char* suf) {
            size_t n = std::strlen(suf);
            return low.size() >= n && low.compare(low.size() - n, n, suf) == 0;
        };
        if (ends(".ain")) ains++;
        else if (ends(".ald")) alds++;
        else if (ends(".afa")) afas++;
        else if (ends(".ex")) ex++;
        else if (ends(".fnl")) fnl++;
        else if (ends(".wai")) wai++;
    }
    if (ains == 0) return 0;
    score += 45;
    if (ains > 1) score += 5;
    if (alds > 0) score += 15 + std::min(10, alds * 2);
    if (afas > 0) score += 15 + std::min(10, afas * 2);
    if (ex > 0) score += 5;
    if (fnl > 0) score += 5;
    if (wai > 0) score += 3;
    // .bgi (System4 window parts config) is a strong signal too
    for (const auto& e : ents) {
        if (e.is_dir) continue;
        std::string low = lower_str(e.name);
        if (low.size() > 4 && low.compare(low.size() - 4, 4, ".bgi") == 0) { score += 3; break; }
    }
    return std::min(score, 100);
}

std::string Sys4Engine::last_error() const { return impl_->err.empty() && impl_->vm ? impl_->vm->last_error : impl_->err; }

bool Sys4Engine::start(const GameSource& src, std::string* err) {
    try {
        return start_impl(src, err);
    } catch (const std::exception& e) {
        impl_->err = std::string("exception: ") + e.what();
        if (err) *err = impl_->err;
        return false;
    } catch (...) {
        impl_->err = "unknown exception during start";
        if (err) *err = impl_->err;
        return false;
    }
}

bool Sys4Engine::start_impl(const GameSource& src, std::string* err) {
    Impl& im = *impl_;
    im.vm.reset(new Vm());
    Vm& vm = *im.vm;
    vm.gfx = &im.gfx;
    vm.root_dir = src.root;
    // Per-game external config (vgemu_config.json > env > auto). Invalid config stops start.
    if (!vgemu::load_vgemu_config(src.root, im.game_cfg)) {
        im.err = "vgemu_config: " + im.game_cfg.error;
        if (err) *err = im.err;
        return false;
    }
    for (const auto& note : im.game_cfg.notes) std::fprintf(stderr, "[vgemu_config] %s\n", note.c_str());
    vm.game_cfg = im.game_cfg;
    // game name = last path component
    {
        std::string r = src.root;
        while (r.size() > 1 && (r.back() == '/' || r.back() == '\\')) r.pop_back();
        size_t sl = r.find_last_of("/\\");
        vm.game_name = sl == std::string::npos ? r : r.substr(sl + 1);
    }
    std::string serr;
    if (!vm.ars.scan_dir(src.root, &serr)) {
        im.err = "scan_dir failed: " + serr;
        if (err) *err = im.err;
        return false;
    }
    // pick main AIN
    std::vector<DirEntry> ents;
    list_dir_utf8(src.root, ents);
    std::vector<std::string> cands;
    for (const auto& e : ents) {
        if (e.is_dir) continue;
        std::string low = lower_str(e.name);
        if (low.size() > 4 && low.compare(low.size() - 4, 4, ".ain") == 0) cands.push_back(e.name);
    }
    std::sort(cands.begin(), cands.end(), [](const std::string& a, const std::string& b) {
        auto bad = [](const std::string& s) {
            std::string l = lower_str(s);
            return l.find("back") != std::string::npos || l.find("beifen") != std::string::npos || l.find(".bak") != std::string::npos;
        };
        bool ba = bad(a), bb = bad(b);
        if (ba != bb) return !ba;  // good ones first
        return a.size() > b.size();
    });
    // Honour CodeName from the game's own INI first (Chinese patch scripts win).
    {
        std::string pref = sys4_ini_codename(src.root);
        if (!pref.empty()) {
            auto it = std::find_if(cands.begin(), cands.end(), [&](const std::string& c) { return lower_str(c) == lower_str(pref); });
            if (it != cands.end()) cands.erase(it);
            cands.insert(cands.begin(), pref);
        }
    }
    bool loaded = false;
    std::string first_err;
    for (const auto& name : cands) {
        std::vector<uint8_t> raw;
        if (!read_file_utf8(src.root + "/" + name, raw) || raw.size() < 64) continue;
        std::vector<uint8_t> plain;
        std::string e1;
        if (!ain_decode_container(raw, plain, &e1)) {
            if (first_err.empty()) first_err = e1;
            continue;
        }
        Ain a;
        std::string e2;
        bool ok = ain_parse(plain, a, &e2);
        if (!ok && a.code.empty()) {
            if (first_err.empty()) first_err = e2;
            continue;
        }
        vm.ain = std::move(a);
        im.ain_file = name;
        loaded = true;
        break;
    }
    if (!loaded) {
        im.err = "no usable .ain in " + src.root + (first_err.empty() ? "" : " (" + first_err + ")");
        if (err) *err = im.err;
        return false;
    }
    vm.encoding = ain_detect_encoding(vm.ain);
    vm.trace_hll = false;
    std::string ierr;
    if (!vm.init(&ierr)) {
        im.err = "vm init failed: " + ierr;
        if (err) *err = im.err;
        return false;
    }
    // View size: AliceStart.ini / System40.ini `ViewWidth` / `ViewHeight`
    // (Rance8 1024x768, Rance9 1280x720, Rance6 640x480, ...); default 800x600.
    int view_w = 800, view_h = 600;
    sys4_ini_view_size(src.root, view_w, view_h);
    im.gfx.width = view_w;
    im.gfx.height = view_h;
    ensure_screen:
    {
        std::lock_guard<std::recursive_mutex> lk(im.gfx.mu);
        im.gfx.screen.width = view_w;
        im.gfx.screen.height = view_h;
        im.gfx.screen.bgra.assign((size_t)view_w * view_h * 4, 0);
        for (size_t i = 0; i < (size_t)view_w * view_h; i++) im.gfx.screen.bgra[i * 4 + 3] = 255;
    }
    // External font (vgemu_config.json / VGEMU_FONT_FILE): game-internal fonts are
    // not parsed by this engine, so an explicit external font overrides the default
    // platform glyph rasterizer when present.
    im.cfg_font_active = false;
    if (im.game_cfg.text.has_font_file) {
        std::string fpath, ferr;
        if (vgemu::game_config_resolve_font(im.game_cfg, src.root, fpath, &ferr)) {
#ifdef _WIN32
            std::vector<uint8_t> fdata;
            std::wstring fam;
            if (read_file_utf8(fpath, fdata)) fam = sys4_font_family(fdata);
            std::wstring wpath = sys4_widen(fpath);
            if (AddFontResourceExW(wpath.c_str(), FR_PRIVATE, nullptr)) {
                SoftGlyphRaster r = sys4_make_gdi_raster(fam);
                if (r) {
                    im.glyph = r;
                    vm.glyph = r;
                    im.cfg_font_active = true;
                    std::fprintf(stderr, "[vgemu_config] font applied: %s (face=%ls)\n", fpath.c_str(), fam.empty() ? L"<default>" : fam.c_str());
                }
            } else {
                std::fprintf(stderr, "[vgemu_config] font load failed: %s\n", fpath.c_str());
            }
#else
            std::fprintf(stderr, "[vgemu_config] font resolved (%s); platform glyph raster is external on this build\n", fpath.c_str());
#endif
        } else {
            std::fprintf(stderr, "[vgemu_config] font ignored: %s\n", ferr.c_str());
        }
    }
    // Game's own config.ini font (used when no external vgemu_config font was applied).
    {
        std::string face;
        int fscale = 100;
        sys4_config_ini_font(src.root, face, fscale);
        if (!face.empty() && !im.cfg_font_active) {
#ifdef _WIN32
            std::wstring wface = sys4_widen(face);
            SoftGlyphRaster r = sys4_make_gdi_raster(wface);
            if (r) {
                im.glyph = r;
                vm.glyph = r;
                im.cfg_font_active = true;
                std::fprintf(stderr, "[config.ini] font applied: face=%s scale=%d%%\n", face.c_str(), fscale);
            }
#else
            std::fprintf(stderr, "[config.ini] font resolved (%s, %d%%); platform glyph raster is external on this build\n", face.c_str(), fscale);
#endif
        }
    }
    im.started = true;
    im.exited = false;
    im.th = std::thread([this]() {
        Vm& v = *impl_->vm;
        v.run();
        impl_->exited = true;
        {
            std::lock_guard<std::mutex> lk(v.wait_mu);
        }
        v.wait_cv.notify_all();
    });
    return true;
}

static void text_put_px(Image& im, int x, int y, int r, int g, int b, int cov, int alpha) {
    if (x < 0 || y < 0 || x >= im.width || y >= im.height) return;
    int sa = cov * alpha / 255;
    if (sa <= 0) return;
    uint8_t* p = &im.bgra[((size_t)y * im.width + x) * 4];
    int da = p[3];
    int ia = 255 - sa;
    int outa = sa + da * ia / 255;
    if (outa <= 0) return;
    p[0] = (uint8_t)((b * sa + p[0] * da * ia / 255) / outa);
    p[1] = (uint8_t)((g * sa + p[1] * da * ia / 255) / outa);
    p[2] = (uint8_t)((r * sa + p[2] * da * ia / 255) / outa);
    p[3] = (uint8_t)outa;
}

// Rasterize a text sprite (CharSprite / MultiSprite text) into sp.img using the
// injected glyph raster. One glyph per character, horizontal advance; optional
// outline drawn in font_edge color. Glyph bitmaps carry a 2px padding, mirrored
// by origin_x/origin_y = 2 so that sp.x/sp.y address the glyph's top-left.
static void render_text_sprite(SpriteState& sp, const SoftGlyphRaster& raster) {
    if (!raster || sp.text.empty()) return;
    int size = sp.font_size > 0 ? sp.font_size : 24;
    auto cps = utf8_codepoints(sp.text);
    struct GPlace { SoftGlyph g; uint32_t cp; int x, y; };
    std::vector<GPlace> gs;
    int pen_x = 0, line = 0, maxw = 0, maxh = 0;
    int line_h = size + 4;
    bool first_in_line = true;
    for (uint32_t cp : cps) {
        if (cp == '\n') {
            if (pen_x > maxw) maxw = pen_x;
            pen_x = 0;
            line++;
            first_in_line = true;
            continue;
        }
        if (cp == '\r') continue;
        int adv = (cp < 0x80 ? size / 2 : size);
        if (cp == ' ' || cp == 0x3000) { pen_x += adv + sp.font_space; first_in_line = false; continue; }
        if (cp == '\t') { pen_x += adv * 2 + sp.font_space; continue; }
        SoftGlyph g;
        bool ok = raster(cp, size, g) && g.width > 0 && g.height > 0;
        if (ok) {
            int gy_off = line * line_h;
            gs.push_back({g, cp, pen_x, gy_off});
            if (g.height + gy_off > maxh) maxh = g.height + gy_off;
            if (first_in_line && cp >= 0x80) {
                // full-width glyph: advance by the cell width (size)
                adv = size;
            }
        }
        pen_x += adv + sp.font_space;
        first_in_line = false;
    }
    if (pen_x > maxw) maxw = pen_x;
    if (gs.empty() && maxw <= 0) return;
    int pad = 4;
    int w = maxw + pad, h = maxh + pad;
    if (w < 4) w = 4;
    if (h < 4) h = 4;
    auto im = std::make_shared<Image>();
    im->width = w;
    im->height = h;
    im->has_alpha = true;
    im->bgra.assign((size_t)w * h * 4, 0);
    int cr = (sp.font_color >> 16) & 0xff, cg = (sp.font_color >> 8) & 0xff, cb = sp.font_color & 0xff;
    int er = (sp.font_edge >> 16) & 0xff, eg = (sp.font_edge >> 8) & 0xff, eb = sp.font_edge & 0xff;
    int ew = sp.font_edge_w;
    int alpha = std::clamp(sp.blend_rate != 255 ? sp.blend_rate : sp.alpha, 0, 255);
    if (alpha <= 0) alpha = sp.alpha;
    for (const auto& pl : gs) {
        const SoftGlyph& g = pl.g;
        if (ew > 0) {
            for (int oy = -ew; oy <= ew; oy++)
                for (int ox = -ew; ox <= ew; ox++) {
                    if (!ox && !oy) continue;
                    if (ox * ox + oy * oy > ew * ew + 1) continue;
                    for (int gy = 0; gy < g.height; gy++)
                        for (int gx = 0; gx < g.width; gx++) {
                            uint8_t cov = g.alpha[(size_t)gy * g.width + gx];
                            if (cov) text_put_px(*im, pl.x + gx + ox, pl.y + gy + oy, er, eg, eb, cov, alpha);
                        }
                }
        }
        for (int gy = 0; gy < g.height; gy++)
            for (int gx = 0; gx < g.width; gx++) {
                uint8_t cov = g.alpha[(size_t)gy * g.width + gx];
                if (cov) text_put_px(*im, pl.x + gx, pl.y + gy, cr, cg, cb, cov, alpha);
            }
    }
    sp.img = im;
    if (sp.origin_x == 0 && sp.origin_y == 0) { sp.origin_x = 2; sp.origin_y = 2; }
    sp.w = w;
    sp.h = h;
}

static void blit_sprite_rgba(uint8_t* dst, int dw, int dh, int dx, int dy, const Image& img, int opacity, int bright) {
    if (opacity <= 0) return;
    const bool has_a = img.has_alpha;
    for (int y = 0; y < img.height; y++) {
        int ty = dy + y;
        if (ty < 0 || ty >= dh) continue;
        for (int x = 0; x < img.width; x++) {
            int tx = dx + x;
            if (tx < 0 || tx >= dw) continue;
            const uint8_t* s = &img.bgra[((size_t)y * img.width + x) * 4];
            int a = has_a ? s[3] : 255;
            if (bright > 0) a = a * (255 - bright) / 255;
            a = a * opacity / 255;
            if (a <= 0) continue;
            uint8_t* d = dst + ((size_t)ty * dw + tx) * 4;
            int ia = 255 - a;
            d[0] = (uint8_t)((s[2] * a + d[0] * ia) / 255);
            d[1] = (uint8_t)((s[1] * a + d[1] * ia) / 255);
            d[2] = (uint8_t)((s[0] * a + d[2] * ia) / 255);
            d[3] = 255;
        }
    }
}

bool Sys4Engine::step(Frame& frame, AudioChunk& audio) {
    Impl& im = *impl_;
    if (!im.started) return false;
    Vm& vm = *im.vm;
    // advance VM clock
    bool dbg = std::getenv("VG_SYS4_DEBUG") != nullptr;
    if (dbg) std::fprintf(stderr, "[step] f=%d wait_mu...\n", im.frame_count.load() + 1);
    {
        std::lock_guard<std::mutex> lk(vm.wait_mu);
        vm.tick_counter++;
    }
    if (dbg) std::fprintf(stderr, "[step] tick=%lld\n", (long long)vm.tick_counter);
    vm.wait_cv.notify_all();
    im.frame_count++;
    // auto click: periodic confirm
    if (im.auto_click.load()) {
        int f = im.frame_count.load();
        if (f % 30 == 10) {
            std::lock_guard<std::mutex> lk(vm.wait_mu);
            vm.key_state[0x1c] = 1;
            vm.key_state[0x0d] = 1;
            vm.key_state[0x01] = 1;  // VK_LBUTTON
            vm.key_state[0x20] = 1;  // VK_SPACE
            vm.mouse_down = 1;
        } else if (f % 30 == 13) {
            std::lock_guard<std::mutex> lk(vm.wait_mu);
            vm.key_state[0x1c] = 0;
            vm.key_state[0x0d] = 0;
            vm.key_state[0x01] = 0;
            vm.key_state[0x20] = 0;
            vm.mouse_down = 0;
        }
    }
    // compose frame
    std::vector<uint8_t> rgba;
    int w = im.gfx.width, h = im.gfx.height;
    {
        if (dbg) std::fprintf(stderr, "[step] gfx_mu...\n");
        std::lock_guard<std::recursive_mutex> lk(im.gfx.mu);
        if (dbg) std::fprintf(stderr, "[step] gfx_locked\n");
        rgba.assign((size_t)w * h * 4, 0);
        for (int i = 0; i < w * h; i++) rgba[i * 4 + 3] = 255;
        if (!im.gfx.screen.bgra.empty()) {
            for (int y = 0; y < h && y < im.gfx.screen.height; y++) {
                for (int x = 0; x < w && x < im.gfx.screen.width; x++) {
                    const uint8_t* s = &im.gfx.screen.bgra[((size_t)y * im.gfx.screen.width + x) * 4];
                    uint8_t* d = &rgba[((size_t)y * w + x) * 4];
                    d[0] = s[2];
                    d[1] = s[1];
                    d[2] = s[0];
                    d[3] = 255;
                }
            }
        }
        if (dbg) std::fprintf(stderr, "[step] screen copied\n");
        // sprites sorted by z
        std::vector<SpriteState*> order;
        for (auto& kv : im.gfx.sprites)
            if (kv.second.exists && kv.second.show && (kv.second.img || !kv.second.text.empty())) order.push_back(&kv.second);
        std::stable_sort(order.begin(), order.end(), [](const SpriteState* a, const SpriteState* b) {
            if (a->z != b->z) return a->z < b->z;
            return a->id < b->id;
        });
        if (dbg) std::fprintf(stderr, "[step] sprites=%zu\n", order.size());
        if (std::getenv("VG_SYS4_STEPDBG") && im.frame_count.load() % 500 == 0) {
            int shown = 0, withalpha = 0;
            for (SpriteState* sp : order) {
                shown++;
                if (sp->img) for (size_t k = 3; k < sp->img->bgra.size(); k += 4) if (sp->img->bgra[k]) { withalpha++; break; }
            }
            std::fprintf(stderr, "[step %d] shown=%d withalpha=%d\n", im.frame_count.load(), shown, withalpha);
        }
        for (SpriteState* sp : order) {
            // GUI parts (GUIEngine/GoatGUIEngine) can carry a text overlay on top of a CG
            if (sp->img && sp->img->width > 0 && sp->img->height > 0 && !sp->text.empty() && !sp->text_img) {
                SpriteState t = *sp;
                t.img.reset();
                t.text_img.reset();
                t.origin_x = 0;
                t.origin_y = 0;
                t.w = 0;
                t.h = 0;
                render_text_sprite(t, im.glyph);
                if (t.img) sp->text_img = t.img;
            }
            if ((!sp->img || sp->img->width <= 0 || sp->img->height <= 0) && !sp->text.empty()) render_text_sprite(*sp, im.glyph);
            if (!sp->img && !sp->text_img) continue;
            // Resolve parent-relative position for GUI parts (child position is offset of parent part).
            int pos_x = sp->x, pos_y = sp->y;
            {
                int par = sp->parent;
                int guard = 0;
                while (par >= 0 && guard++ < 32) {
                    auto pit = im.gfx.sprites.find(par);
                    if (pit == im.gfx.sprites.end() || !pit->second.exists) break;
                    pos_x += pit->second.x;
                    pos_y += pit->second.y;
                    par = pit->second.parent;
                }
            }
            if (!sp->img) {
                if (sp->text_img && sp->text_img->width > 0 && sp->text_img->height > 0) {
                    int dx = sp->origin_x ? pos_x - sp->origin_x : pos_x;
                    int dy = sp->origin_y ? pos_y - sp->origin_y : pos_y;
                    int op = sp->blend_rate != 255 ? sp->blend_rate : sp->alpha;
                    blit_sprite_rgba(rgba.data(), w, h, dx, dy, *sp->text_img, std::clamp(op, 0, 255), sp->bright);
                }
                continue;
            }
            if (dbg) std::fprintf(stderr, "[step] sprite id=%d z=%d pos=%d,%d img=%dx%d img_has_a=%d\n", sp->id, sp->z, sp->x, sp->y, sp->img->width, sp->img->height, (int)sp->img->has_alpha);
            int dx = sp->origin_x ? pos_x - sp->origin_x : pos_x;
            int dy = sp->origin_y ? pos_y - sp->origin_y : pos_y;
            int op = sp->blend_rate != 255 ? sp->blend_rate : sp->alpha;
            if (op <= 0) op = sp->alpha;
            blit_sprite_rgba(rgba.data(), w, h, dx, dy, *sp->img, std::clamp(op, 0, 255), sp->bright);
            // SACT2 text layer (SP_TextDraw / Stoat text sprites), drawn over the sprite image
            if (sp->text_img && sp->text_img->width > 0 && sp->text_img->height > 0 && !sp->text_img->bgra.empty())
                blit_sprite_rgba(rgba.data(), w, h, dx, dy, *sp->text_img, std::clamp(op, 0, 255), sp->bright);
        }
    }
    if (dbg) std::fprintf(stderr, "[step] compose done\n");
    frame.width = w;
    frame.height = h;
    frame.rgba = std::move(rgba);
    audio = AudioChunk();
    return true;
}

void Sys4Engine::input(int key, bool down) {
    Impl& im = *impl_;
    if (!im.vm) return;
    Vm& vm = *im.vm;
    std::lock_guard<std::mutex> lk(vm.wait_mu);
    int code = -1;
    switch (key) {
        case 0: code = 0x0d; break;  // VK_RETURN
        case 1: code = 0x1b; break;  // VK_ESCAPE
        case 2: code = 0x26; break;  // VK_UP
        case 3: code = 0x28; break;  // VK_DOWN
        case 4: code = 0x25; break;  // VK_LEFT
        case 5: code = 0x27; break;  // VK_RIGHT
        case 6: code = 0x09; break;  // VK_TAB
        case 7: code = 0x20; break;  // VK_SPACE
        case 8:  // auto
            im.auto_click = down;
            return;
        default: break;
    }
    if (key == 0) {
        // confirm also acts as mouse button press at pointer pos
        vm.mouse_down = down ? 1 : 0;
        vm.key_state[0x01] = down ? 1 : 0;  // VK_LBUTTON
        vm.key_state[0x0d] = down ? 1 : 0;
        vm.key_state[0x1c] = down ? 1 : 0;
        vm.key_state[0x20] = down ? 1 : 0;
    }
    if (key == 8) {
        vm.key_state[0x11] = down ? 1 : 0;  // VK_CONTROL
    }
    if (code >= 0 && code < 256) {
        vm.key_state[code] = down ? 1 : 0;
        if (down) vm.key_pressed[code] = 1;
    }
    vm.wait_cv.notify_all();
}

void Sys4Engine::set_pointer(int x, int y) {
    Impl& im = *impl_;
    if (!im.vm) return;
    std::lock_guard<std::mutex> lk(im.vm->wait_mu);
    im.vm->mouse_x = x;
    im.vm->mouse_y = y;
}

void Sys4Engine::set_glyph_raster(SoftGlyphRaster raster) {
    if (impl_->cfg_font_active) return;  // explicit external font has priority
    impl_->glyph = raster;
    if (impl_->vm) impl_->vm->glyph = raster;  // HLL text drawing (SP_TextDraw) uses the same rasterizer
}
bool Sys4Engine::wait_vm_idle(int timeout_ms) {
    if (!impl_->vm) return false;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        if (impl_->exited.load()) return true;
        int64_t cur;
        {
            std::lock_guard<std::mutex> lk(impl_->vm->wait_mu);
            cur = impl_->vm->tick_counter;
        }
        if (impl_->vm->idle_tick.load() == cur) return true;
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::microseconds(150));
    }
}
void Sys4Engine::set_auto_click(bool on) { impl_->auto_click = on; }
bool Sys4Engine::exited() const { return impl_->exited.load(); }
sys4::Vm* Sys4Engine::vm() { return impl_->vm.get(); }
int Sys4Engine::frames() const { return impl_->frame_count.load(); }
void Sys4Engine::set_trace_hll(bool on) { if (impl_->vm) impl_->vm->trace_hll = on; }
void Sys4Engine::set_insn_limit(int64_t n) { if (impl_->vm) impl_->vm->insn_limit = n; }

std::string Sys4Engine::stats() const {
    if (!impl_->vm) return "";
    Vm& v = *impl_->vm;
    std::string s;
    char buf[512];
    std::snprintf(buf, sizeof(buf), "ain=%s ver=%d enc=%s gver=%d main=%d msgf=%d alloc=%d funcs=%d globals=%d strings=%d msgs=%d libs=%d code=%zu insns=%llu ip=%lld fn=%s halted=%d exited=%d heap=%zu archs=%zu",
                  impl_->ain_file.c_str(), v.ain.version, v.encoding.c_str(), v.ain.gver, v.ain.main, v.ain.msgf, v.ain.alloc,
                  (int)v.ain.funcs.size(), (int)v.ain.globals.size(), (int)v.ain.strings.size(), (int)v.ain.messages.size(),
                  (int)v.ain.libs.size(), v.ain.code.size(), (unsigned long long)v.insn_count, (long long)v.ip,
                  v.cur_func_name().c_str(), (int)v.halted, (int)impl_->exited.load(), v.heap.size(), v.ars.archives.size());
    s = buf;
    if (!v.last_error.empty()) s += " err=" + v.last_error;
    if (!impl_->err.empty()) s += " engine_err=" + impl_->err;
    return s;
}

std::string Sys4Engine::trace_summary(int max_lines) const {
    if (!impl_->vm) return "";
    Vm& v = *impl_->vm;
    std::vector<std::pair<int, std::string>> items;
    for (auto& kv : v.hll_counts) items.push_back({kv.second, kv.first});
    std::sort(items.begin(), items.end(), [](auto& a, auto& b) { return a.first > b.first; });
    std::string out;
    int n = 0;
    for (auto& it : items) {
        if (n++ >= max_lines) break;
        out += it.second + " x" + std::to_string(it.first) + "\n";
    }
    if (out.empty()) out = "(no HLL calls recorded)\n";
    return out;
}

std::string Sys4Engine::get_trace(int max_lines) const {
    if (!impl_->vm) return "";
    const auto& t = impl_->vm->trace_tail;
    int start = (int)t.size() > max_lines ? (int)t.size() - max_lines : 0;
    std::string out;
    for (int i = start; i < (int)t.size(); i++) out += t[i] + "\n";
    return out;
}

std::string Sys4Engine::missing_summary(int max_lines) const {
    if (!impl_->vm) return "";
    Vm& v = *impl_->vm;
    std::vector<std::pair<int, std::string>> items;
    for (auto& kv : v.missing_hll_counts) items.push_back({kv.second, kv.first});
    std::sort(items.begin(), items.end(), [](auto& a, auto& b) { return a.first > b.first; });
    std::string out;
    int n = 0;
    for (auto& it : items) {
        if (n++ >= max_lines) break;
        out += it.second + " x" + std::to_string(it.first) + "\n";
    }
    return out;
}

REGISTER_ENGINE(Sys4Engine, "sys4", "System4 (AI2)")

}  // namespace vgemu
