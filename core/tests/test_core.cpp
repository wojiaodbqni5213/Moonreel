// VGEmu core 自测工具
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <set>
#include <string>
#include <vector>

#include "vgemu/archive.h"
#include "vgemu/audio.h"
#include "vgemu/cmvs_engine.h"
#include "vgemu/cmvs_render.h"
#include "vgemu/cmv.h"
#include "vgemu/cpz.h"
#include "vgemu/engine.h"
#include "vgemu/fsutil.h"
#include "vgemu/image_filter.h"
#include "vgemu/library.h"
#include "vgemu/pb3.h"
#include "vgemu/jpeg.h"
#include "vgemu/png.h"
#include "vgemu/webp.h"
#include "vgemu/ps2a_vm.h"
#include "vgemu/zip.h"
#include "vgemu/xp3.h"
#include "vgemu/krkr_engine.h"
#include "vgemu/krkr_host.h"
#include "vgemu/krkr_gdi_glyph.h"
#include "vgemu/tjs2.h"
#include "vgemu/tjs2_vm.h"
#include "vgemu/ons_engine.h"
#include "vgemu/tyrano_engine.h"
#include "vgemu/artemis_engine.h"
#include "vgemu/generic_engine.h"
#include "vgemu/pfs.h"
#include "vgemu/mp4_video.h"
#include "vgemu/ogv_video.h"
#include "vgemu/soft_surface.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using namespace vgemu;

// ---------------- 测试用字形光栅（Windows GDI，CP932 字符 → alpha 掩码） ----------------
static GlyphRaster make_glyph_raster() {
#ifdef _WIN32
    struct GdiState {
        HDC dc = nullptr;
        HFONT font = nullptr;
        HBITMAP bmp = nullptr;
        void* bits = nullptr;
        int size = -1, dim_w = 0, dim_h = 0;
        int mode = 0;
    };
    static GdiState st;
    return [](uint32_t code, int size, GlyphBitmap& out) -> bool {
        if (!st.dc) st.dc = CreateCompatibleDC(nullptr);
        if (st.size != size || st.mode != glyph_mode() || !st.bmp) {
            if (st.bmp) { DeleteObject(st.bmp); st.bmp = nullptr; }
            if (st.font) { DeleteObject(st.font); st.font = nullptr; }
            if (glyph_mode() != 0) {
                // 汉化文本用黑体（SimHei）：与汉化补丁 mai.dll / amatsu.dll 的字体一致（原版截图即黑体）
                st.font = CreateFontW(-size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                      OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                      DEFAULT_PITCH, L"SimHei");
                if (!st.font)
                    st.font = CreateFontW(-size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                          OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                          DEFAULT_PITCH, L"Microsoft YaHei");
                if (!st.font)
                    st.font = CreateFontW(-size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                          OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                          DEFAULT_PITCH, L"SimSun");
            } else {
                st.font = CreateFontW(-size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, SHIFTJIS_CHARSET,
                                      OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                      FIXED_PITCH | FF_MODERN, L"MS Gothic");
                if (!st.font)
                    st.font = CreateFontW(-size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                          OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                          DEFAULT_PITCH, L"MS Gothic");
            }
            // GDI 字体（尤其微软雅黑）在 lfHeight=-size 时实际单元格高度 tmHeight 明显大于 size（如 -28 → 36+），
            // 位图高度按 tmHeight+4 给足，字形大小与原版一致（不再缩字号）；宽度仍按 size+4
            int tm_h = size;
            if (st.font) {
                TEXTMETRICW tm{};
                HGDIOBJ of = SelectObject(st.dc, st.font);
                GetTextMetricsW(st.dc, &tm);
                SelectObject(st.dc, of);
                if (tm.tmHeight > tm_h) tm_h = tm.tmHeight;
            }
            int dim_w = size + 4;
            int dim_h = tm_h + 4;
            st.mode = glyph_mode();
            BITMAPINFO bi;
            std::memset(&bi, 0, sizeof(bi));
            bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bi.bmiHeader.biWidth = dim_w;
            bi.bmiHeader.biHeight = -dim_h;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            st.bmp = CreateDIBSection(st.dc, &bi, DIB_RGB_COLORS, &st.bits, nullptr, 0);
            st.size = size;
            st.dim_w = dim_w;
            st.dim_h = dim_h;
        }
        if (!st.bmp) return false;
        wchar_t wc[8] = {0};
        std::string u8 = glyph_code_to_utf8(code);
        if (u8.empty()) return false;
        int wn = MultiByteToWideChar(CP_UTF8, 0, u8.data(), (int)u8.size(), wc, 8);
        if (wn <= 0) return false;
        HGDIOBJ oldbmp = SelectObject(st.dc, st.bmp);
        HGDIOBJ oldfont = SelectObject(st.dc, st.font);
        RECT rc = {0, 0, st.dim_w, st.dim_h};
        HBRUSH black = (HBRUSH)GetStockObject(BLACK_BRUSH);
        FillRect(st.dc, &rc, black);
        SetBkMode(st.dc, TRANSPARENT);
        SetTextColor(st.dc, RGB(255, 255, 255));
        TextOutW(st.dc, 2, 2, wc, wn);
        GdiFlush();
        out.width = st.dim_w;
        out.height = st.dim_h;
        out.alpha.resize((size_t)st.dim_w * (size_t)st.dim_h);
        const uint8_t* px = (const uint8_t*)st.bits;
        for (int i = 0; i < st.dim_w * st.dim_h; ++i) out.alpha[(size_t)i] = px[i * 4 + 1];
        SelectObject(st.dc, oldfont);
        SelectObject(st.dc, oldbmp);
        return true;
    };
#else
    return GlyphRaster();
#endif
}

// ---------------- 测试用 Unicode 字形光栅（Windows GDI，码点 → alpha 掩码），供 ONS / Tyrano 引擎使用 ----------------
static SoftGlyphRaster make_unicode_glyph_raster() {
#ifdef _WIN32
    struct GdiState {
        HDC dc = nullptr;
        HFONT font = nullptr;
        HBITMAP bmp = nullptr;
        void* bits = nullptr;
        int size = -1, w = 0, h = 0;
    };
    static GdiState st;
    return [](uint32_t cp, int size, SoftGlyph& out) -> bool {
        if (cp == 0 || cp > 0xFFFF) return false;
        if (!st.dc) st.dc = CreateCompatibleDC(nullptr);
        if (st.size != size || !st.bmp) {
            if (st.bmp) { DeleteObject(st.bmp); st.bmp = nullptr; }
            if (st.font) { DeleteObject(st.font); st.font = nullptr; }
            const wchar_t* faces[] = {L"Microsoft YaHei", L"SimHei", L"MS Gothic", L"SimSun"};
            for (const wchar_t* face : faces) {
                st.font = CreateFontW(-size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                      OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                      DEFAULT_PITCH, face);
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
#else
    return SoftGlyphRaster();
#endif
}

static void render_frame_with_glyphs(const Ps2aVm& vm, int w, int h, Frame& frame, const ImageFetch& fetch) {
    static GlyphRaster gr = make_glyph_raster();
    render_vm_frame(vm, w, h, frame, fetch, gr);
}

// ---------------- 最小 PNG 写出（不压缩 stored deflate，仅测试用） ----------------
static uint32_t crc_table[256];
static bool crc_ready = false;
static void crc_init() {
    if (crc_ready) return;
    for (uint32_t n = 0; n < 256; ++n) {
        uint32_t c = n;
        for (int k = 0; k < 8; ++k) c = (c & 1) ? (0xedb88320u ^ (c >> 1)) : (c >> 1);
        crc_table[n] = c;
    }
    crc_ready = true;
}
static uint32_t crc32_buf(const uint8_t* p, size_t n, uint32_t crc = 0) {
    crc_init();
    uint32_t c = crc ^ 0xffffffffu;
    for (size_t i = 0; i < n; ++i) c = crc_table[(c ^ p[i]) & 0xff] ^ (c >> 8);
    return c ^ 0xffffffffu;
}
static uint32_t adler32_buf(const uint8_t* p, size_t n) {
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < n; ++i) {
        a = (a + p[i]) % 65521;
        b = (b + a) % 65521;
    }
    return (b << 16) | a;
}
static void put_be32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back((uint8_t)(x >> 24)); v.push_back((uint8_t)(x >> 16));
    v.push_back((uint8_t)(x >> 8)); v.push_back((uint8_t)x);
}
static void png_chunk(std::vector<uint8_t>& out, const char type[4], const std::vector<uint8_t>& data) {
    put_be32(out, (uint32_t)data.size());
    size_t start = out.size();
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), data.begin(), data.end());
    uint32_t crc = crc32_buf(out.data() + start, out.size() - start);
    put_be32(out, crc);
}
static bool write_png(const std::string& path, const Frame& f) {
    if (f.width <= 0 || f.height <= 0) return false;
    std::vector<uint8_t> raw;
    raw.reserve((size_t)f.height * ((size_t)f.width * 4 + 1));
    for (int y = 0; y < f.height; ++y) {
        raw.push_back(0);
        const uint8_t* row = f.rgba.data() + (size_t)y * f.width * 4;
        raw.insert(raw.end(), row, row + (size_t)f.width * 4);
    }
    std::vector<uint8_t> z;
    z.push_back(0x78); z.push_back(0x01);
    size_t pos = 0;
    while (pos < raw.size() || raw.empty()) {
        size_t n = std::min<size_t>(65535, raw.size() - pos);
        bool last = pos + n >= raw.size();
        z.push_back(last ? 1 : 0);
        z.push_back((uint8_t)(n & 0xff)); z.push_back((uint8_t)(n >> 8));
        z.push_back((uint8_t)(~n & 0xff)); z.push_back((uint8_t)((~n >> 8) & 0xff));
        z.insert(z.end(), raw.begin() + pos, raw.begin() + pos + n);
        pos += n;
        if (raw.empty()) break;
    }
    put_be32(z, adler32_buf(raw.data(), raw.size()));
    std::vector<uint8_t> out = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    std::vector<uint8_t> ihdr;
    put_be32(ihdr, (uint32_t)f.width);
    put_be32(ihdr, (uint32_t)f.height);
    ihdr.insert(ihdr.end(), {8, 6, 0, 0, 0});
    png_chunk(out, "IHDR", ihdr);
    png_chunk(out, "IDAT", z);
    png_chunk(out, "IEND", {});
    return write_file_utf8(path, out.data(), out.size());
}

static uint64_t fnv1a(const uint8_t* p, size_t n) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static bool read_file(const std::string& path, std::vector<uint8_t>& out) {
    return read_file_utf8(path, out);
}

static std::string dirname_of(const std::string& p) {
    size_t s = p.find_last_of("/\\");
    return s == std::string::npos ? "." : p.substr(0, s);
}

struct ShellClick { int frame; int x, y; };
struct ShellShot { int frame; std::string path; };

static double frame_nonblack_ratio(const Frame& f) {
    size_t total = f.rgba.size() / 4;
    if (!total) return 0.0;
    size_t nb = 0;
    for (size_t i = 0; i < total; ++i) {
        const uint8_t* p = f.rgba.data() + i * 4;
        if ((int)p[0] + (int)p[1] + (int)p[2] > 24) ++nb;
    }
    return (double)nb / (double)total;
}

static Frame scale_frame_maxw(const Frame& f, int maxw) {
    if (maxw <= 0 || f.width <= maxw || f.width <= 0 || f.height <= 0) return f;
    Frame o;
    o.width = maxw;
    o.height = std::max(1, f.height * maxw / f.width);
    o.rgba.resize((size_t)o.width * (size_t)o.height * 4);
    for (int y = 0; y < o.height; ++y) {
        int sy = y * f.height / o.height;
        for (int x = 0; x < o.width; ++x) {
            int sx = x * f.width / o.width;
            const uint8_t* sp = f.rgba.data() + ((size_t)sy * f.width + sx) * 4;
            uint8_t* dp = o.rgba.data() + ((size_t)y * o.width + x) * 4;
            dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2]; dp[3] = sp[3];
        }
    }
    return o;
}

static int run_shell_engine(const std::string& id, const std::string& dir, int frames, const std::string& out,
                            const std::vector<ShellClick>& clicks, const std::vector<ShellShot>& shots,
                            bool auto_click, bool smoke, int maxw = 0) {
    auto engine = EngineRegistry::instance().create(id);
    if (!engine) { std::printf("no %s engine registered\n", id.c_str()); return 1; }
    auto* ons = dynamic_cast<OnsEngine*>(engine.get());
    auto* ty = dynamic_cast<TyranoEngine*>(engine.get());
    if (!ons && !ty) { std::printf("engine %s has unexpected type\n", id.c_str()); return 1; }
    auto src = make_dir_source(dir);
    int score = engine->probe(src);
    std::printf("engine=%s probe=%d\n", id.c_str(), score);
    if (smoke && score < (id == "ons" ? 40 : 60)) { std::printf("SMOKE FAIL: probe=%d\n", score); return 1; }
    const bool glyph_ok = std::getenv("VG_NO_GLYPH") == nullptr;
    if (glyph_ok) {
        if (ons) ons->set_glyph_raster(make_unicode_glyph_raster());
        else ty->set_glyph_raster(make_unicode_glyph_raster());
    }
    std::string err;
    if (!engine->start(src, &err)) {
        std::printf("STARTUP FAIL: %s\n", err.c_str());
        if (ons) std::printf("%s", ons->log_text().c_str());
        if (ty) std::printf("%s", ty->log_text().c_str());
        return 1;
    }
    std::printf("STARTUP OK %s\n", (ons ? ons->status_text() : ty->status_text()).c_str());
    auto set_auto = [&](bool v) {
        if (ons) ons->set_auto_click(v);
        if (ty) ty->set_auto_click(v);
    };
    if (auto_click && !smoke) set_auto(true);
    Frame f;
    AudioChunk audio;
    std::set<uint64_t> hashes;
    double best_ratio = 0.0;
    int distinct = 0, ran = 0;
    for (ran = 0; ran < frames; ++ran) {
        if (smoke && ran == 10) set_auto(true);
        for (const auto& c : clicks) {
            if (c.frame != ran) continue;
            if (ons) ons->set_pointer(c.x, c.y);
            else ty->set_pointer(c.x, c.y);
            engine->input(0, true);
            engine->input(0, false);
        }
        bool ok = engine->step(f, audio);
        for (const auto& s : shots)
            if (s.frame == ran && ok) { Frame sf = scale_frame_maxw(f, maxw); write_png(s.path, sf); }
        if (!ok) {
            if (ons ? ons->exited() : ty->exited()) break;  // script ended normally
            std::printf("STEP FAIL at frame %d: %s\n", ran, engine->last_error().c_str());
            if (ons) std::printf("%s", ons->log_text().c_str());
            if (ty) std::printf("%s", ty->log_text().c_str());
            return 1;
        }
        double ratio = frame_nonblack_ratio(f);
        if (ratio > best_ratio) best_ratio = ratio;
        if (hashes.insert(fnv1a(f.rgba.data(), f.rgba.size())).second) ++distinct;
    }
    const bool exited = ons ? ons->exited() : ty->exited();
    std::printf("frames=%d size=%dx%d exited=%d distinct=%d max_nonblack=%.3f\n", ran, f.width, f.height,
                (int)exited, distinct, best_ratio);
    if (ons) {
        const auto& st = ons->stats();
        std::printf("stats: lines=%d labels=%d cmds=%d images=%d failed=%d unsupported=%d videos=%d musics=%d enc=%s script=%s title=%s\n",
                    st.lines, st.labels, st.commands, st.images_loaded, st.images_failed, st.unsupported,
                    st.videos, st.musics_played,
                    st.encoding.c_str(), st.script_name.c_str(), st.title.c_str());
    }
    if (ty) {
        auto& st = ty->stats();
        std::printf("stats: tokens=%d tags=%d labels=%d images=%d failed=%d unsupported=%d title=%s first=%s\n",
                    st.lines, st.tags, st.labels, st.images_loaded, st.images_failed, st.unsupported,
                    st.title.c_str(), st.first_script.c_str());
    }
    if (smoke) {
        const int ew = ons ? 800 : 1280, eh = ons ? 600 : 720;
        if (f.width != ew || f.height != eh) {
            std::printf("SMOKE FAIL: size %dx%d expected %dx%d\n", f.width, f.height, ew, eh);
            return 1;
        }
        if (best_ratio < 0.30) { std::printf("SMOKE FAIL: title frame nonblack %.3f\n", best_ratio); return 1; }
        if (distinct < 2) { std::printf("SMOKE FAIL: only %d distinct frame(s)\n", distinct); return 1; }
        set_auto(false);
        std::string e2;
        if (!engine->start(src, &e2)) { std::printf("SMOKE FAIL: restart: %s\n", e2.c_str()); return 1; }
        if (glyph_ok) {
            if (ons) ons->set_glyph_raster(make_unicode_glyph_raster());
            else ty->set_glyph_raster(make_unicode_glyph_raster());
        }
        if (!engine->step(f, audio)) { std::printf("SMOKE FAIL: restart step\n"); return 1; }
        double r2 = frame_nonblack_ratio(f);
        if (r2 < 0.30) { std::printf("SMOKE FAIL: restart frame nonblack %.3f\n", r2); return 1; }
        std::printf("%s SMOKE OK (distinct=%d restart_nonblack=%.3f)\n", ons ? "ONS" : "TYRANO", distinct, r2);
        return 0;
    }
    if (!out.empty() && ran > 0) {
        Frame sf = scale_frame_maxw(f, maxw);
        if (!write_png(out, sf)) { std::printf("write png failed: %s\n", out.c_str()); return 1; }
    }
    if (ons) std::printf("%s", ons->log_text().c_str());
    if (ty) std::printf("%s", ty->log_text().c_str());
    return 0;
}


// Artemis (PFS/.ast) 独立跑测：不走 run_shell_engine（其 smoke 逻辑绑定 ONS/Tyrano）
static int run_artemis_engine(const std::string& dir, int frames, const std::string& out,
                               const std::vector<ShellShot>& shots, bool auto_click, int maxw,
                               const std::vector<ShellClick>& clicks) {
    auto engine = EngineRegistry::instance().create("artemis");
    if (!engine) { std::printf("no artemis engine registered\n"); return 1; }
    auto* ar = dynamic_cast<ArtemisEngine*>(engine.get());
    auto src = make_dir_source(dir);
    int score = engine->probe(src);
    std::printf("engine=artemis probe=%d\n", score);
    if (std::getenv("VG_NO_GLYPH") == nullptr) ar->set_glyph_raster(make_unicode_glyph_raster());
    std::string err;
    if (!engine->start(src, &err)) {
        std::printf("STARTUP FAIL: %s\n", err.c_str());
        std::printf("%s", ar->log_text().c_str());
        return 1;
    }
    std::printf("STARTUP OK %s\n", ar->status_text().c_str());
    if (auto_click) ar->set_auto_click(true);
    if (std::getenv("VG_ARTEMIS_KEEP_WAIT")) ar->set_wait_skippable(false);
    Frame f; AudioChunk audio;
    std::set<uint64_t> hashes;
    double best_ratio = 0.0;
    int distinct = 0, ran = 0;
    for (ran = 0; ran < frames; ++ran) {
        for (const auto& c : clicks)
            if (c.frame == ran) {
                engine->set_pointer(c.x, c.y);
                engine->input(0, true);
                engine->input(0, false);
            }
        bool ok = engine->step(f, audio);
        for (const auto& s : shots)
            if (s.frame == ran && ok) { Frame sf = scale_frame_maxw(f, maxw); write_png(s.path, sf); }
        if (!ok) {
            if (ar->exited()) break;
            std::printf("STEP FAIL at frame %d: %s\n", ran, engine->last_error().c_str());
            std::printf("%s", ar->log_text().c_str());
            return 1;
        }
        double ratio = frame_nonblack_ratio(f);
        if (ratio > best_ratio) best_ratio = ratio;
        if (hashes.insert(fnv1a(f.rgba.data(), f.rgba.size())).second) ++distinct;
    }
    const auto& st = ar->stats();
    std::printf("frames=%d size=%dx%d exited=%d distinct=%d max_nonblack=%.3f\n",
                ran, f.width, f.height, (int)ar->exited(), distinct, best_ratio);
    std::printf("stats: cmds=%d texts=%d images=%d failed=%d unsupported=%d faces=%d mwfaces=%d waits=%d audios=%d scripts=%d selects=%d events=%d title=%s script=%s\n",
                st.commands, st.texts, st.images_loaded, st.images_failed, st.unsupported,
                st.faces, st.mw_faces, st.waits, st.audios, st.scripts, st.selects, st.events,
                st.title.c_str(), st.script.c_str());
    if (!out.empty() && ran > 0) {
        Frame sf = scale_frame_maxw(f, maxw);
        if (!write_png(out, sf)) { std::printf("write png failed: %s\n", out.c_str()); return 1; }
    }
    std::printf("%s", ar->log_text().c_str());
    return 0;
}

// Generic 兜底引擎跑测：扫描目录里的图片/文本/ogg 做成幻灯片 + 文本页 + 背景音
static int run_generic_engine(const std::string& dir, int frames, const std::string& out,
                              const std::vector<ShellShot>& shots, bool auto_click, int maxw,
                              const std::vector<ShellClick>& clicks, bool smoke) {
    auto engine = EngineRegistry::instance().create("generic");
    if (!engine) { std::printf("no generic engine registered\n"); return 1; }
    auto* ge = dynamic_cast<GenericEngine*>(engine.get());
    auto src = make_dir_source(dir);
    int score = engine->probe(src);
    std::printf("engine=generic probe=%d\n", score);
    if (std::getenv("VG_NO_GLYPH") == nullptr) ge->set_glyph_raster(make_unicode_glyph_raster());
    std::string err;
    if (!engine->start(src, &err)) {
        std::printf("STARTUP FAIL: %s\n", err.c_str());
        std::printf("%s", ge->log_text().c_str());
        return 1;
    }
    std::printf("STARTUP OK %s\n", ge->status_text().c_str());
    if (auto_click || smoke) ge->set_auto_click(true);
    Frame f; AudioChunk audio;
    std::set<uint64_t> hashes;
    double best_ratio = 0.0;
    int distinct = 0, ran = 0;
    for (ran = 0; ran < frames; ++ran) {
        for (const auto& c : clicks)
            if (c.frame == ran) {
                engine->set_pointer(c.x, c.y);
                engine->input(0, true);
                engine->input(0, false);
            }
        bool ok = engine->step(f, audio);
        for (const auto& s : shots)
            if (s.frame == ran && ok) { Frame sf = scale_frame_maxw(f, maxw); write_png(s.path, sf); }
        if (!ok) {
            if (ge->exited()) break;
            std::printf("STEP FAIL at frame %d: %s\n", ran, engine->last_error().c_str());
            std::printf("%s", ge->log_text().c_str());
            return 1;
        }
        double ratio = frame_nonblack_ratio(f);
        if (ratio > best_ratio) best_ratio = ratio;
        if (hashes.insert(fnv1a(f.rgba.data(), f.rgba.size())).second) ++distinct;
    }
    const auto& st = ge->stats();
    std::printf("frames=%d size=%dx%d exited=%d distinct=%d max_nonblack=%.3f\n",
                ran, f.width, f.height, (int)ge->exited(), distinct, best_ratio);
    std::printf("stats: images_found=%d images_loaded=%d images_failed=%d videos_found=%d videos_played=%d text_files=%d text_pages=%d audio_files=%d scenes=%d title=%s first=%s\n",
                st.images_found, st.images_loaded, st.images_failed, st.videos_found, st.videos_played,
                st.text_files, st.text_pages, st.audio_files, st.scenes, st.title.c_str(), st.first_scene.c_str());
    if (!out.empty() && ran > 0) {
        Frame sf = scale_frame_maxw(f, maxw);
        if (!write_png(out, sf)) { std::printf("write png failed: %s\n", out.c_str()); return 1; }
    }
    std::printf("%s", ge->log_text().c_str());
    if (smoke) {
        if (ran < frames) { std::printf("SMOKE FAIL: stopped early at frame %d\n", ran); return 1; }
        if (st.images_loaded <= 0) { std::printf("SMOKE FAIL: no image decoded\n"); return 1; }
        if (st.images_failed > 0) { std::printf("SMOKE FAIL: %d image(s) failed to decode\n", st.images_failed); return 1; }
        if (st.scenes < 2) { std::printf("SMOKE FAIL: too few scenes (%d)\n", st.scenes); return 1; }
        if (best_ratio < 0.2) { std::printf("SMOKE FAIL: frame too dark (nonblack=%.3f)\n", best_ratio); return 1; }
        if (distinct < 2) { std::printf("SMOKE FAIL: no visual change (distinct=%d)\n", distinct); return 1; }
        std::printf("SMOKE OK\n");
    }
    return 0;
}

static int run_cli(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "usage:\n"
                     "  vgtest engines\n"
                     "  vgtest cvns-map-test\n"
                     "  vgtest pb3 <file.pb3> [--base-dir=DIR]\n"
                     "  vgtest cpz-info <pack.cpz>\n"
                     "  vgtest cpz-extract <pack.cpz> <name> <out.bin>\n"
                     "  vgtest probe <game_dir>\n"
                     "  vgtest cmvs-image <game_dir> <pack> <name>\n"
                     "  vgtest ps2a-run <script_dir/start.ps3> <story.ps3> [--max-sys=N] [--seed-slots] [--quiet]\n"
                     "  vgtest cmvs-run <game_dir> [--story=X.ps3 [--seed-slots]] [--sys=N | --frames=N] [--out=frame.png] [--dump]\n"
                     "  vgtest tjs-run <script.tjs> | --eval \"code\"\n"
                     "  vgtest zip-list <archive.zip>\n"
                     "  vgtest zip-extract <archive.zip> <out_dir>\n"
                     "  vgtest import <archive.zip> <library_dir>\n"
                     "  vgtest library-scan <library_dir>\n"
                     "  vgtest generic-run <dir> [--frames=N] [--auto] [--out=frame.png] [--shot=N:path]\n"
                     "  vgtest generic-smoke <dir>\n";
        return 2;
    }
    std::string cmd = argv[1];
    if (cmd == "engines") {
        for (auto& id : EngineRegistry::instance().ids())
            std::cout << id << "  " << EngineRegistry::instance().display_name(id) << "\n";
        return 0;
    }
    if (cmd == "cvns-map-test") {
        auto run_one = [](bool pss0, uint16_t source, uint16_t expected) {
            std::vector<uint8_t> raw(0x32, 0);
            std::memcpy(raw.data(), pss0 ? "PSS0" : "PS2A", 4);
            auto wr32 = [&](size_t off, uint32_t v) {
                raw[off] = (uint8_t)v;
                raw[off + 1] = (uint8_t)(v >> 8);
                raw[off + 2] = (uint8_t)(v >> 16);
                raw[off + 3] = (uint8_t)(v >> 24);
            };
            wr32(0x14, 2);  // one SYSTEM instruction
            uint16_t op = (uint16_t)(0x2000 | source);
            raw[0x30] = (uint8_t)op;
            raw[0x31] = (uint8_t)(op >> 8);
            auto script = std::make_shared<Ps2aScript>();
            std::string err;
            if (!script->parse(raw.data(), raw.size(), &err)) return false;
            Ps2aVm vm(script);
            if (vm.step() != 2 || vm.pending_cmd != expected || vm.pending_source_cmd != source) {
                std::printf("FAIL %s source=%#x runtime=%#x expected=%#x\n",
                            pss0 ? "PSS0" : "PS2A", source, vm.pending_cmd, expected);
                return false;
            }
            std::printf("OK %s source=%#x runtime=%#x\n", pss0 ? "PSS0" : "PS2A", source,
                        vm.pending_cmd);
            return true;
        };
        bool ok = run_one(true, 0x10, 0x80) && run_one(true, 0x12, 0x412) &&
                  run_one(true, 0x14, 0x83) && run_one(false, 0x10, 0x10);
        if (!ok) return 1;

        const char common_name[] = "common.pss";
        std::vector<uint8_t> parent_raw(0x30 + 2 + sizeof(common_name), 0);
        std::memcpy(parent_raw.data(), "PSS0", 4);
        parent_raw[0x14] = 2;
        parent_raw[0x1c] = (uint8_t)sizeof(common_name);
        parent_raw[0x30] = 0x12;  // SYSTEM 0x2412
        parent_raw[0x31] = 0x24;
        std::memcpy(parent_raw.data() + 0x32, common_name, sizeof(common_name));
        std::vector<uint8_t> common_raw(0x32, 0);
        std::memcpy(common_raw.data(), "PSS0", 4);
        common_raw[0x14] = 2;
        common_raw[0x30] = 0x10;  // SYSTEM 0x2010 in the loaded CVNS script
        common_raw[0x31] = 0x20;
        auto parent = std::make_shared<Ps2aScript>();
        auto common = std::make_shared<Ps2aScript>();
        std::string err;
        if (!parent->parse(parent_raw.data(), parent_raw.size(), &err) ||
            !common->parse(common_raw.data(), common_raw.size(), &err)) {
            std::printf("FAIL common-script fixture parse: %s\n", err.c_str());
            return 1;
        }
        Ps2aVm vm(parent);
        vm.load_script_cb = [common_raw](const std::string& name, std::vector<uint8_t>& out) {
            if (name != "common.pss") return false;
            out = common_raw;
            return true;
        };
        vm.push_u32(0);  // text-segment reference to common.pss
        vm.run_system(0, 0x412, 2, 1);
        if (vm.slot != 1 || !vm.img() || vm.img()->name != common_name || vm.stack.size() != 12 ||
            vm.step() != 2 || vm.pending_source_cmd != 0x10 || vm.pending_cmd != 0x80) {
            std::printf("FAIL CVNS 0x2412 common slot/argument cleanup/child command\n");
            return 1;
        }
        std::puts("OK CVNS 0x2412 loads common slot 0 and maps child commands");
        return 0;
    }
    if (cmd == "pb3") {
        if (argc < 3) return 2;
        std::string path = argv[2];
        std::string base_dir = dirname_of(path);
        for (int i = 3; i < argc; ++i) {
            std::string a = argv[i];
            if (a.rfind("--base-dir=", 0) == 0) base_dir = a.substr(11);
        }
        std::vector<uint8_t> raw;
        if (!read_file(path, raw)) { std::cerr << "cannot read " << path << "\n"; return 1; }
        Pb3BaseLoader loader = [base_dir](const std::string& name, std::vector<uint8_t>& out) {
            return read_file(base_dir + "/" + name, out);
        };
        Image img;
        std::string err;
        if (!pb3_decode(raw.data(), raw.size(), img, loader, &err)) {
            std::cout << "FAIL " << path << " : " << err << "\n";
            return 1;
        }
        uint64_t h = fnv1a(img.bgra.data(), img.bgra.size());
        std::printf("OK %d %d %d %016llx\n", img.width, img.height, img.has_alpha ? 1 : 0,
                    (unsigned long long)h);
        return 0;
    }
    if (cmd == "cpz-info") {
        if (argc < 3) return 2;
        CpzArchive arc;
        std::string err;
        Cpz7Params p7;
        for (int i = 3; i < argc; ++i) {
            std::string a = argv[i];
            if (a.rfind("--p7=", 0) == 0) {
                unsigned v[4] = {0, 0, 0, 0};
                if (std::sscanf(a.c_str() + 5, "%i,%i,%i,%i", &v[0], &v[1], &v[2], &v[3]) == 4)
                    p7 = Cpz7Params{v[0], v[1], v[2], v[3]};
            }
        }
        if (!arc.open(argv[2], &err, p7)) { std::cerr << "FAIL " << err << "\n"; return 1; }
        auto& h = arc.header();
        std::cout << "ver=" << h.version << " dirs=" << h.dir_count << " files=" << arc.file_count()
                  << " MK=0x" << std::hex << h.master_key << std::dec;
        if (h.version == 5) std::cout << " mode=" << arc.cpz5_mode();
        std::cout << "\n";
        if (argc >= 4) {
            for (const auto& d : arc.dirs()) {
                std::printf("  [dir] %s (%zu files)\n", d.name.c_str(), d.files.size());
                for (const auto& f : d.files) {
                    if (argc >= 5 && (size_t)argc < 6) break;
                    std::printf("    %8u %s/%s\n", f.size, d.name.c_str(), f.name.c_str());
                }
            }
        }
        return 0;
    }
    if (cmd == "cpz-extract") {
        if (argc < 5) return 2;
        CpzArchive arc;
        std::string err;
        Cpz7Params p7;
        for (int i = 5; i < argc; ++i) {
            std::string a = argv[i];
            if (a.rfind("--p7=", 0) == 0) {
                unsigned v[4] = {0, 0, 0, 0};
                if (std::sscanf(a.c_str() + 5, "%i,%i,%i,%i", &v[0], &v[1], &v[2], &v[3]) == 4)
                    p7 = Cpz7Params{v[0], v[1], v[2], v[3]};
            }
        }
        if (!arc.open(argv[2], &err, p7)) { std::cerr << "FAIL " << err << "\n"; return 1; }
        std::vector<uint8_t> out;
        if (!arc.extract_by_name(argv[3], out)) { std::cerr << "FAIL extract\n"; return 1; }
        if (!write_file_utf8(argv[4], out.data(), out.size())) { std::cerr << "FAIL write\n"; return 1; }
        std::cout << "OK " << out.size() << "\n";
        return 0;
    }
    if (cmd == "pkp-info") {
        if (argc < 3) return 2;
        PkpArchive pk;
        std::string err;
        if (!pk.open(argv[2], &err)) { std::cerr << "FAIL " << err << "\n"; return 1; }
        std::cout << "entries=" << pk.entries().size() << "\n";
        if (argc >= 4)
            for (const auto& e : pk.entries()) std::printf("  %8u/%8u %s\n", e.usize, e.csize, e.name.c_str());
        return 0;
    }
    if (cmd == "pkp-extract") {
        if (argc < 5) return 2;
        PkpArchive pk;
        std::string err;
        if (!pk.open(argv[2], &err)) { std::cerr << "FAIL " << err << "\n"; return 1; }
        std::vector<uint8_t> out;
        if (!pk.extract_by_name(argv[3], out)) { std::cerr << "FAIL extract\n"; return 1; }
        if (!write_file_utf8(argv[4], out.data(), out.size())) { std::cerr << "FAIL write\n"; return 1; }
        std::cout << "OK " << out.size() << "\n";
        return 0;
    }
    if (cmd == "ps2a-run") {
        if (argc < 4) return 2;
        std::string start_path = argv[2];
        std::string story = argv[3];
        std::string dir = dirname_of(start_path);
        long long max_sys = 120000;
        bool seed_slots = false, quiet = false;
        for (int i = 4; i < argc; ++i) {
            std::string a = argv[i];
            if (a.rfind("--max-sys=", 0) == 0) max_sys = atoll(a.c_str() + 10);
            else if (a == "--seed-slots") seed_slots = true;
            else if (a == "--quiet") quiet = true;
        }
        std::vector<uint8_t> raw;
        if (!read_file(start_path, raw)) { std::cerr << "cannot read " << start_path << "\n"; return 1; }
        auto sc = std::make_shared<Ps2aScript>();
        std::string err;
        if (!sc->parse(raw.data(), raw.size(), &err)) { std::cerr << "parse: " << err << "\n"; return 1; }
        Ps2aVm vm(sc);
        vm.load_script_cb = [dir](const std::string& name, std::vector<uint8_t>& out) {
            std::string base = name;
            size_t p = base.find_last_of("/\\");
            if (p != std::string::npos) base = base.substr(p + 1);
            return read_file(dir + "/" + base, out);
        };
        vm.script_redirect_cb = [story](const std::string& name) {
            std::string low = name;
            for (auto& c : low) c = (char)tolower((unsigned char)c);
            return low == "main.ps3" ? story : name;
        };
        vm.image_exists_cb = [](const std::string&) { return true; };
        vm.on_text_cb = [quiet](int slot, const std::string& txt) {
            if (!quiet) std::printf("TEXT[win %d]: %s\n", slot, txt.c_str());
        };
        uint64_t step_limit = 40000000ULL;
        uint64_t last_key = ~0ULL;
        int same = 0;
        bool seeded = false;
        while (vm.steps < step_limit) {
            uint64_t sys_before = vm.sys_calls;
            if (!vm.pump_one(&err)) {
                std::printf("VM ERROR at slot=%d pc=%#x: %s\n", vm.slot, vm.pc, err.c_str());
                return 1;
            }
            if (seed_slots && !seeded && vm.img() && vm.img()->name == story) {
                for (int i = 0; i < 8; ++i) vm.set_int((uint32_t)(0xc8 + i * 0xa), -1);
                seeded = true;
            }
            if (vm.sys_calls != sys_before) {
                uint64_t key = ((uint64_t)vm.slot << 40) ^ ((uint64_t)vm.pending_pc << 8) ^ vm.pending_cmd;
                if (key == last_key) ++same; else { last_key = key; same = 1; }
                if (same == 300) { vm.input_released_set.insert(0); vm.input_released_set.insert(20); same = 0; }
            }
            if ((long long)vm.sys_calls >= max_sys) break;
        }
        std::printf("done: steps=%llu sys=%llu texts=%zu slot=%d pc=%#x [%s]\n",
                    (unsigned long long)vm.steps, (unsigned long long)vm.sys_calls, vm.text_log.size(),
                    vm.slot, vm.pc, vm.img() ? vm.img()->name.c_str() : "?");
        return 0;
    }
    if (cmd == "cmvs-run") {
        if (argc < 3) return 2;
        std::string game_dir = argv[2];
        std::string story;  // 默认不重定向 main.ps3，走真实启动流程（标题画面）；测试剧情可传 --story=sir0200.ps3 --seed-slots
        std::string out_png = "frame.png";
        long long max_sys = 120000;
        int frames = 0;
        bool seed = false, quiet = false, dump = false;
        for (int i = 3; i < argc; ++i) {
            std::string a = argv[i];
            if (a.rfind("--story=", 0) == 0) story = a.substr(8);
            else if (a.rfind("--sys=", 0) == 0) max_sys = atoll(a.c_str() + 6);
            else if (a.rfind("--frames=", 0) == 0) frames = atoi(a.c_str() + 9);
            else if (a.rfind("--out=", 0) == 0) out_png = a.substr(6);
            else if (a == "--seed-slots") seed = true;
            else if (a == "--quiet") quiet = true;
            else if (a == "--dump") dump = true;
        }
        GameSource src = make_dir_source(game_dir);
        auto eng = EngineRegistry::instance().create("cmvs");
        auto* cmvs = static_cast<CmvsEngine*>(eng.get());
        if (!story.empty()) cmvs->set_story_override(story, seed);
        cmvs->set_glyph_raster(make_glyph_raster());
        std::string err;
        if (!cmvs->start(src, &err)) {
            std::cerr << "start FAIL: " << err << "\n";
            return 1;
        }
        Ps2aVm* vm = cmvs->vm();
        vm->frame_capture_cb = [cmvs](std::vector<uint8_t>& rgba, int& w, int& h) {
            Frame f;
            static GlyphRaster gr = make_glyph_raster();
            render_vm_frame(*cmvs->vm(), 1280, 720, f,
                            [cmvs](const std::string& n) { return cmvs->fetch_image(n); }, gr);
            rgba = f.rgba;
            w = f.width;
            h = f.height;
            return true;
        };
        if (const char* penv = std::getenv("VG_POINTER")) {
            int px = 0, py = 0;
            if (std::sscanf(penv, "%d,%d", &px, &py) == 2) vm->set_pointer(px, py);
        }
        if (std::getenv("VG_NO_AUTOCLICK")) vm->auto_click = false;
        if (std::getenv("VG_SKIP")) vm->message_skip = true;
        if (frames > 0) {
            Frame frame;
            AudioChunk audio;
            size_t nonzero = 0, pcm_total = 0;
            struct FrameEv { int frame; char mode; int a, b; };
            struct TestCall { int frame; uint16_t cmd; std::vector<uint32_t> args; };
            struct TestObj { int frame; int slot; SceneObject obj; };
            std::vector<TestCall> test_calls;
            std::vector<TestObj> test_objs;
            std::vector<FrameEv> fev;
            if (const char* fi = std::getenv("VG_FRAME_INPUT")) {
                std::string str(fi);
                size_t pos = 0;
                while (pos < str.size()) {
                    size_t comma = str.find(',', pos);
                    std::string tok = str.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
                    int fr = 0, a = 0, b = 0; char md = 0;
                    if (std::sscanf(tok.c_str(), "%d:%c:%d:%d", &fr, &md, &a, &b) >= 3) fev.push_back({fr, md, a, b});
                    if (comma == std::string::npos) break;
                    pos = comma + 1;
                }
            }
            if (const char* si = std::getenv("VG_SET_INT")) {
                std::string s(si);
                size_t pos = 0;
                while (pos < s.size()) {
                    size_t comma = s.find(',', pos);
                    std::string item = s.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
                    unsigned idx = 0; long val = 0;
                    if (std::sscanf(item.c_str(), "%i=%li", &idx, &val) == 2) vm->set_int(idx, (int32_t)val);
                    if (comma == std::string::npos) break;
                    pos = comma + 1;
                }
            }
            if (const char* to = std::getenv("VG_TEST_OBJ")) {
                // 调试用：在指定帧放置带图像的测试对象 "frame@slot:name:posx:posy;..."（默认 frame 0）
                std::string s(to);
                size_t pos = 0;
                while (pos < s.size()) {
                    size_t semi = s.find(';', pos);
                    std::string item = s.substr(pos, semi == std::string::npos ? std::string::npos : semi - pos);
                    size_t at = item.find('@');
                    int at_frame = at == std::string::npos ? 0 : atoi(item.substr(0, at).c_str());
                    std::string body = at == std::string::npos ? item : item.substr(at + 1);
                    int slot = 0, px = 0, py = 0, ord = 0; char name[128] = {0};
                    int nf = std::sscanf(body.c_str(), "%d:%127[^:]:%d:%d:%d", &slot, name, &px, &py, &ord);
                    if (nf >= 2) {
                        SceneObject o;
                        o.has_draw = true;
                        o.image = name;
                        o.has_image = true;
                        if (const Image* im = cmvs->fetch_image(name)) {
                            o.draw.words[4] = (uint32_t)im->width;
                            o.draw.words[5] = (uint32_t)im->height;
                        }
                        o.draw.words[8] = (uint32_t)px;
                        o.draw.words[9] = (uint32_t)py;
                        if (nf >= 5) o.draw.words[10] = (uint32_t)ord;
                        test_objs.push_back({at_frame, slot, o});
                    }
                    if (semi == std::string::npos) break;
                    pos = semi + 1;
                }
            }
            if (const char* tc = std::getenv("VG_TEST_CALL")) {
                // 调试用：在指定帧注入系统命令 "frame@cmd:arg0,arg1,...;..."（参数为 0x 十六进制或十进制）
                std::string s(tc);
                size_t pos = 0;
                while (pos < s.size()) {
                    size_t semi = s.find(';', pos);
                    std::string item = s.substr(pos, semi == std::string::npos ? std::string::npos : semi - pos);
                    size_t at = item.find('@');
                    size_t colon = item.find(':', at == std::string::npos ? 0 : at + 1);
                    if (colon != std::string::npos) {
                        int at_frame = at == std::string::npos ? 0 : atoi(item.substr(0, at).c_str());
                        uint16_t cmd = (uint16_t)strtoul(item.substr(at == std::string::npos ? 0 : at + 1,
                                                                  colon - (at == std::string::npos ? 0 : at + 1)).c_str(),
                                                         nullptr, 0);
                        std::vector<uint32_t> args;
                        std::string rest = item.substr(colon + 1);
                        size_t p2 = 0;
                        while (p2 <= rest.size() && !rest.empty()) {
                            size_t c2 = rest.find(',', p2);
                            std::string tok = rest.substr(p2, c2 == std::string::npos ? std::string::npos : c2 - p2);
                            if (!tok.empty()) args.push_back((uint32_t)strtoul(tok.c_str(), nullptr, 0));
                            if (c2 == std::string::npos) break;
                            p2 = c2 + 1;
                        }
                        test_calls.push_back({at_frame, cmd, std::move(args)});
                    }
                    if (semi == std::string::npos) break;
                    pos = semi + 1;
                }
            }
            // see vgemu::g_vg_frame
            const bool fast_click = std::getenv("VG_FASTCLICK") != nullptr;
            int fast_click_until = -1;  // VG_FASTCLICK_UNTIL=N：只在前 N 帧自动点击（之后停止，用于观察转场/特效）
            if (const char* u = std::getenv("VG_FASTCLICK_UNTIL")) fast_click_until = atoi(u);
            int auto_click_until = -1;  // VG_AUTOCLICK_UNTIL=N：第 N 帧起关闭 auto_click（模拟真实玩家输入）
            if (const char* u = std::getenv("VG_AUTOCLICK_UNTIL")) auto_click_until = atoi(u);
            int dump_from = -1, dump_to = -1, dump_step = 10;
            if (const char* d = std::getenv("VG_DUMP_FROM")) dump_from = atoi(d);
            if (const char* d = std::getenv("VG_DUMP_TO")) dump_to = atoi(d);
            if (const char* d = std::getenv("VG_DUMP_STEP")) dump_step = atoi(d);
            for (int i = 0; i < frames; ++i) {
                vgemu::set_vg_debug_frame(i);
                if (auto_click_until >= 0 && i >= auto_click_until) vm->auto_click = false;
                if (fast_click && (fast_click_until < 0 || i < fast_click_until)) { vm->press(0, true); vm->press(0, false); }
                for (const auto& to : test_objs) {
                    if (to.frame != i) continue;
                    vm->objects[to.slot] = to.obj;
                }
                for (const auto& tc : test_calls) {
                    if (tc.frame != i) continue;
                    for (auto it = tc.args.rbegin(); it != tc.args.rend(); ++it) vm->push_u32(*it);
                    uint32_t keep_pc = vm->pc;
                    vm->run_system(keep_pc, tc.cmd, keep_pc, (int)tc.args.size());
                    if (std::getenv("VG_TEST_CALL_LOG"))
                        std::fprintf(stderr, "[TESTCALL] frame=%d cmd=%#x sys0=%#x\n", i, (unsigned)tc.cmd, vm->sys_int[0]);
                }
                for (const auto& ev : fev) {
                    if (ev.frame != i) continue;
                    if (ev.mode == 'm') vm->set_pointer(ev.a, ev.b);
                    else if (ev.mode == 'b') { vm->press(ev.a, true); vm->press(ev.a, false); }
                    else if (ev.mode == 'p') vm->press(ev.a, true);
                    else if (ev.mode == 'r') vm->press(ev.a, false);
                    else if (ev.mode == 'k') vm->press_function_key(ev.a);
                }
                if (std::getenv("VG_TRACE_FRAME")) std::fprintf(stderr, "[frame] %d\n", i);
                if (!cmvs->step(frame, audio)) {
                    std::cerr << "step FAIL: " << cmvs->last_error() << "\n";
                    return 1;
                }
                if (std::getenv("VG_TRACE_CB") && (i % 10 == 0 || (std::getenv("VG_TRACE_CB_ALL") && i >= 1780))) {
                    std::fprintf(stderr, "[cb] frame=%d cb_en=%d cb_susp=%d popup=%d i6e=%d win7(vis=%d btn0=%d) gf0=%d gf24=%d gf28=%d gf8=%d gf12=%d gf16=%d gf20=%d gf44=%d gf88=%d held=%zu rel=%zu auto=%d skip=%d\n",
                                 i, (int)vm->callbacks_enabled, (int)vm->callbacks_suspended, (int)vm->popup_enabled, vm->get_int(0x6e),
                                 (int)vm->windows[7].visible, (int)(vm->windows[7].buttons[0].state_word & 0xffff),
                                 (int)(int32_t)vm->gesture_f[0], (int)(int32_t)vm->gesture_f[24], (int)(int32_t)vm->gesture_f[28],
                                 (int)(int32_t)vm->gesture_f[8], (int)(int32_t)vm->gesture_f[12], (int)(int32_t)vm->gesture_f[16],
                                 (int)(int32_t)vm->gesture_f[20], (int)(int32_t)vm->gesture_f[44], (int)(int32_t)vm->gesture_f[88],
                                 vm->input_held_set.size(), vm->input_released_set.size(),
                                 (int)vm->auto_advance, (int)vm->message_skip);
                }
                pcm_total += audio.pcm.size();
                for (int16_t v : audio.pcm) if (v) ++nonzero;
                if (dump_from >= 0 && i >= dump_from && i <= dump_to && ((i - dump_from) % dump_step == 0)) {
                    char path[256];
                    std::snprintf(path, sizeof(path), "C:/Temp/seq_%d.raw", i);
                    if (FILE* fp = std::fopen(path, "wb")) { std::fwrite(frame.rgba.data(), 1, frame.rgba.size(), fp); std::fclose(fp); }
                }
            }
            if (!write_png(out_png, frame)) {
                std::cerr << "write png failed\n";
                return 1;
            }
            if (std::getenv("VG_DUMP_VM")) {
                std::fprintf(stderr, "FRAME_DUMP waiting=%d slot=%d pc=%#x img0=%s img1=%s fade(ex=%d fin=%d op=%d) ptr=(%d,%d) auto=%d skip=%d objs=%zu texts=%zu sys0=%#x i8c2=%d\n", (int)vm->waiting, vm->slot, vm->pc,
                    vm->images[0] ? vm->images[0]->name.c_str() : "-", vm->images[1] ? vm->images[1]->name.c_str() : "-",
                    (int)vm->fade.exists, (int)vm->fade.finished, vm->fade.opacity, vm->pointer[0], vm->pointer[1], (int)vm->auto_advance, (int)vm->message_skip, vm->objects.size(), (size_t)12, vm->sys_int[0], vm->get_int(0x8c2));
                if (std::getenv("VG_DUMP_OBJS")) {
                    for (int wi = 0; wi < 8; ++wi) {
                        const auto& mw = vm->windows[wi];
                        if (!mw.exists) continue;
                        std::fprintf(stderr, " win[%d] exists=1 visible=%d hidden=%d text=%d shown=%d has_draw=%d op=%u\n", wi, (int)mw.visible,
                                     (int)mw.hidden, mw.text, (int)mw.object.shown, (int)mw.object.has_draw,
                                     mw.object.has_draw ? mw.object.draw.words[21] : 0u);
                        if (mw.text >= 0 && mw.text < 12) {
                            const auto& tx = vm->texts[mw.text];
                            std::fprintf(stderr, "   text[%d] exists=%d visible=%d cn=%d size=%d glyphs=%zu raw_len=%zu content='%s'\n", mw.text, (int)tx.exists,
                                         (int)tx.visible, (int)tx.cn, tx.glyph_size, tx.glyphs.size(), tx.raw.size(), tx.content.substr(0, 60).c_str());
                            if (std::getenv("VG_DBG_GLYPH") && !tx.glyphs.empty()) {
                                GlyphRaster gr = make_glyph_raster();
                                set_glyph_mode((int)tx.cn);
                                for (size_t gi = 0; gi < tx.glyphs.size() && gi < 4; ++gi) {
                                    const auto& g = tx.glyphs[gi];
                                    GlyphBitmap gb;
                                    bool ok = gr(g.code, g.size, gb);
                                    int first = -1, last = -1;
                                    for (int r = 0; r < gb.height; ++r) {
                                        bool ink = false;
                                        for (int c = 0; c < gb.width; ++c) if (gb.alpha[(size_t)r * gb.width + c] > 16) { ink = true; break; }
                                        if (ink) { if (first < 0) first = r; last = r; }
                                    }
                                    std::fprintf(stderr, "     glyph[%zu] code=%#x size=%d ok=%d bmp=%dx%d ink_rows=%d..%d x=%d y=%d\n", gi, g.code, g.size,
                                                 (int)ok, gb.width, gb.height, first, last, g.x, g.y);
                                }
                            }
                        }
                    }
                    auto fb = [](uint32_t b) { float f; std::memcpy(&f, &b, 4); return f; };
                    for (const auto& kv : vm->objects) {
                        const auto& o = kv.second;
                        if (!o.has_draw) {
                            std::fprintf(stderr, " obj[%d] shown=%d draw=0 flags=%#x img='%s' inline=%dx%d\n", kv.first, (int)o.shown, o.flags, o.image.c_str(), o.inline_img.width, o.inline_img.height);
                            continue;
                        }
                        const uint32_t* w = o.draw.words;
                        std::fprintf(stderr, " obj[%d] shown=%d flags=%#x img='%s' inline=%dx%d mode=%u src=(%d,%d,%d,%d) org=(%d,%d) pos=(%d,%d) layer=%d op=%u fade=%u scale=(%.3f,%.3f) rot=%d\n",
                                     kv.first, (int)o.shown, o.flags, o.image.c_str(), o.inline_img.width, o.inline_img.height, w[0],
                                     (int)(int16_t)w[2], (int)(int16_t)w[3], (int)(int16_t)w[4], (int)(int16_t)w[5],
                                     (int)(int16_t)w[6], (int)(int16_t)w[7], (int)(int32_t)w[8], (int)(int32_t)w[9], (int)(int32_t)w[10],
                                     w[17], w[21], fb(w[18]), fb(w[19]), (int)(int32_t)w[20]);
                    }
                    for (int s = 0; s < 4; ++s) {
                        const auto& fe = vm->fragment_effects[s];
                        if (!fe.exists) continue;
                        std::fprintf(stderr, " frag[%d] pool.shown=%d pool.draw=%d pool.img='%s' pool.inline=%dx%d frags=%zu elapsed=%u complete=%d\n",
                                     s, (int)fe.pool.shown, (int)fe.pool.has_draw, fe.pool.image.c_str(), fe.pool.inline_img.width,
                                     fe.pool.inline_img.height, fe.fragments.size(), fe.elapsed, (int)fe.complete);
                    }
                }
                for (int w = 0; w < 8; ++w) {
                    const auto& win = vm->windows[w];
                    if (!win.exists) continue;
                    std::fprintf(stderr, " win[%d] vis=%d hid=%d text=%d cursor_mode=%u off=(%d,%d) pos=(%d,%d) btnstate=", w, (int)win.visible, (int)win.hidden, win.text, win.cursor_mode, win.cursor_offset[0], win.cursor_offset[1], win.position[0], win.position[1]);
                    for (int bi = 0; bi < 6; ++bi) std::fprintf(stderr, "%d,", win.buttons[bi].state_word & 0xffff);
                    std::fprintf(stderr, "\n");
                    for (int id : {2, 3, 9}) {
                        auto it = win.object.children.find((uint16_t)id);
                        if (it == win.object.children.end()) continue;
                        const auto& ch = it->second;
                        std::fprintf(stderr, "  ch[%d] shown=%d draw=%d src=(%d,%d,%d,%d) pos=(%d,%d) flags=%#x\n", id, (int)ch.shown, (int)ch.has_draw,
                            (int)(int16_t)ch.draw.words[2], (int)(int16_t)ch.draw.words[3], (int)(int16_t)ch.draw.words[4], (int)(int16_t)ch.draw.words[5],
                            (int)(int32_t)ch.draw.words[8], (int)(int32_t)ch.draw.words[9], ch.flags);
                    }
                    int ti = win.text;
                    if (ti >= 0 && ti < 12) std::fprintf(stderr, "  text[%d] cursor=(%d,%d) pen=(%d,%d) area=(%d,%d,%d,%d)\n", ti, vm->texts[ti].cursor[0], vm->texts[ti].cursor[1], vm->texts[ti].pen[0], vm->texts[ti].pen[1], vm->texts[ti].area[0], vm->texts[ti].area[1], vm->texts[ti].area[2], vm->texts[ti].area[3]);
                }
            }
            if (std::getenv("VG_DUMP_VM")) {
                std::fprintf(stderr, "GEST_BIND:");
                for (int i = 0; i < 9; ++i) std::fprintf(stderr, " %d", vm->get_int(0xc80 + i));
                std::fprintf(stderr, "\n");
            }
            std::printf("frames=%d steps=%llu sys=%llu out=%s audio_pcm=%zu nonzero=%zu rate=%d ch=%d\n", frames,
                        (unsigned long long)vm->steps, (unsigned long long)vm->sys_calls, out_png.c_str(),
                        pcm_total, nonzero, audio.sample_rate, audio.channels);
        } else {
            uint64_t last_key = ~0ULL;
            int same = 0;
            bool seeded = false;
            int spin = 0;
            const char* tr = std::getenv("VG_TRACE_FROM");
            long long trace_from = tr ? atoll(tr) : -1;
            // VG_INPUT_AT="sys:mode:a:b,..." 脚本化输入（测试菜单点击用）：
            //   mode p=按下 action a；r=松开；b=按下+松开；k=功能键 a(1..12)；m=移动指针到 (a,b)
            struct ScriptEv { long long sys; char mode; int a; int b; bool done; };
            std::vector<ScriptEv> script_ev;
            if (const char* ienv = std::getenv("VG_INPUT_AT")) {
                std::string s(ienv);
                size_t pos = 0;
                while (pos < s.size()) {
                    size_t comma = s.find(',', pos);
                    std::string item = s.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
                    long long at = 0; char mode = 0; int a = 0, b = 0;
                    if (std::sscanf(item.c_str(), "%lld:%c:%d:%d", &at, &mode, &a, &b) >= 3)
                        script_ev.push_back({at, mode, a, b, false});
                    if (comma == std::string::npos) break;
                    pos = comma + 1;
                }
            }
            long long idle_streak = 0, max_idle = 0;
            if (const char* mi = std::getenv("VG_MAX_IDLE")) max_idle = atoll(mi);
            while ((long long)vm->sys_calls < max_sys) {
                const char* hw_env = std::getenv("VG_HOLD_WAIT");
                if (hw_env && (long long)vm->sys_calls >= atoll(hw_env)) {
                    // 调试：在指定系统调用之后不再注入自动点击，让对白停在等待状态
                    vm->input_released_set.erase(0);
                    vm->input_released_set.erase(20);
                }
                uint64_t sys_before = vm->sys_calls;
                if (!vm->pump_one(&err)) {
                    std::printf("VM ERROR slot=%d pc=%#x: %s\n", vm->slot, vm->pc, err.c_str());
                    return 1;
                }
                if (std::getenv("VG_CLEAR_EDGES") && vm->sys_calls == sys_before) vm->clear_input_edges();
                if (max_idle > 0 && (vm->masks[0].exists || vm->masks[1].exists || vm->strip.exists)) {
                    if (vm->sys_calls == sys_before) ++idle_streak;
                    else idle_streak = 0;
                    if (idle_streak >= max_idle) break;
                }
                for (auto& ev : script_ev) {
                    if (ev.done || (long long)vm->sys_calls < ev.sys) continue;
                    ev.done = true;
                    if (ev.mode == 'p') vm->press(ev.a, true);
                    else if (ev.mode == 'r') vm->press(ev.a, false);
                    else if (ev.mode == 'b') { vm->press(ev.a, true); vm->press(ev.a, false); }
                    else if (ev.mode == 'k') vm->press_function_key(ev.a);
                    else if (ev.mode == 'm') vm->set_pointer(ev.a, ev.b);
                }
                if (trace_from >= 0 && (long long)vm->sys_calls >= trace_from && vm->sys_calls != sys_before) {
                    std::fprintf(stderr, "T sys=%llu cmd=%#x nargs=%d slot=%d pc=%#x wait=%d\n",
                                 (unsigned long long)vm->sys_calls, vm->pending_cmd, vm->pending_nargs, vm->slot,
                                 vm->pending_pc, (int)vm->waiting);
                }
                if (seed && !seeded && vm->img() && vm->img()->name == story) {
                    for (int i = 0; i < 8; ++i) vm->set_int((uint32_t)(0xc8 + i * 0xa), -1);
                    seeded = true;
                }
                if (vm->quit_requested) {
                    std::printf("VM QUIT requested at sys=%llu slot=%d pc=%#x\n",
                                (unsigned long long)vm->sys_calls, vm->slot, vm->pc);
                    break;
                }
                if (vm->waiting) {
                    const char* hw = std::getenv("VG_HOLD_WAIT");
                    if (hw && (long long)vm->sys_calls >= atoll(hw)) break;  // 调试：停在等待帧（观察等待光标）
                    // 对白等待：自动点击推进（自动回调也会产生系统调用，不能只看 sys_calls 是否变化）
                    vm->input_released_set.insert(0);
                    vm->input_released_set.insert(20);
                    spin = 0;
                } else if (vm->sys_calls == sys_before) {
                    // 无系统调用推进：可能是脚本自身的等待循环（需要时间/输入推进），统计连续自旋
                    if (++spin > 2000000) {
                        std::printf("VM SPIN slot=%d pc=%#x waiting=%d steps=%llu img=%s\n", vm->slot, vm->pc,
                                    (int)vm->waiting, (unsigned long long)vm->steps,
                                    vm->img() ? vm->img()->name.c_str() : "?");
                        Ps2aImage* im = vm->img();
                        if (im) {
                            // 打印 pc 附近的指令，帮助定位脚本等待循环
                            for (const auto& ins : im->insns) {
                                if (ins.pc + 0x60 < vm->pc || ins.pc > vm->pc + 0x60) continue;
                                std::printf("  ins pc=%#x end=%#x kind=%d op=%#x a=%#x b=%#x\n", ins.pc, ins.end,
                                            (int)ins.kind, (unsigned)ins.op, ins.a, ins.b);
                            }
                        }
                        return 1;
                    }
                } else {
                    spin = 0;
                }
                if (vm->sys_calls != sys_before) {
                    uint64_t key = ((uint64_t)vm->slot << 40) ^ ((uint64_t)vm->pending_pc << 8) ^ vm->pending_cmd;
                    if (key == last_key) ++same; else { last_key = key; same = 1; }
                    if (same == 300) { vm->input_released_set.insert(0); vm->input_released_set.insert(20); same = 0; }
                }
            }
            Frame frame;
            render_frame_with_glyphs(*vm, 1280, 720, frame, [cmvs](const std::string& n) { return cmvs->fetch_image(n); });
            if (std::getenv("VG_DUMP_VM")) {
                std::fprintf(stderr, "VM auto_cb=%d suspended=%d resume=%d waiting=%d slot=%d pc=%#x cross=%zu stack=%zu\n",
                             (int)vm->callbacks_enabled, (int)vm->callbacks_suspended, (int)vm->resume_run,
                             (int)vm->waiting, vm->slot, vm->pc, vm->cross_calls.size(), vm->stack.size());
                for (auto& kv : vm->callbacks) {
                    std::fprintf(stderr, "  cb[%u] slot=%d target=%#x enabled=%d\n", kv.first, kv.second.slot,
                                 kv.second.target, (int)kv.second.enabled);
                }
                auto gi = [&](uint32_t idx) { return idx < vm->integers.size() ? vm->integers[idx] : -999; };
                std::fprintf(stderr, "  int[0x6e]=%d int[0x11]=%d int[0x8f8]=%d int[0x2bc]=%d\n", gi(0x6e), gi(0x11), gi(0x8f8), gi(0x2bc));
                std::fprintf(stderr, "  cfg ints: 0x8e8=%d 0x894=%d 0x893=%d 0x895=%d 0x896=%d 0x8a0=%d 0x8a3=%d 0x8c2=%d 0x916=%d 0xc00=%d 0xc1c=%d 0xc1d=%d 0xc1e=%d 0xc1f=%d 0xc20=%d\n",
                             gi(0x8e8), gi(0x894), gi(0x893), gi(0x895), gi(0x896), gi(0x8a0), gi(0x8a3), gi(0x8c2), gi(0x916), gi(0xc00), gi(0xc1c), gi(0xc1d), gi(0xc1e), gi(0xc1f), gi(0xc20));
                {
                    auto gs = [&](size_t i) -> const char* { return i < vm->strings.size() ? vm->strings[i].c_str() : "<oob>"; };
                    std::fprintf(stderr, "  cfg strs: [0x10]='%s' [0x11]='%s' [0x12]='%s' [0x13]='%s' [0x14]='%s'\n",
                                 gs(0x10), gs(0x11), gs(0x12), gs(0x13), gs(0x14));
                }
                std::fprintf(stderr, "  slots(0xc8+i*10):");
                for (int i = 0; i < 8; ++i) std::fprintf(stderr, " %d", gi((uint32_t)(0xc8 + i * 10)));
                std::fprintf(stderr, "\n  images:");
                for (int i = 0; i < 4; ++i)
                    std::fprintf(stderr, " [%d]=%s", i, vm->images[i] ? vm->images[i]->name.c_str() : "-");
                std::fprintf(stderr, "\n  windows:");
                for (int i = 0; i < 8; ++i) {
                    const MessageWindow& w = vm->windows[i];
                    if (!w.exists) continue;
                    std::fprintf(stderr, " [%d] vis=%d hid=%d text=%d pos=(%d,%d) size=(%d,%d)", i, (int)w.visible,
                                 (int)w.hidden, w.text, w.position[0], w.position[1], w.size[0], w.size[1]);
                    for (int b = 0; b < 32; ++b) {
                        const WindowButton& wb = w.buttons[b];
                        if (!wb.enabled) continue;
                        std::fprintf(stderr, "\n     btn[%d] hit=(%d,%d,%d,%d) state=%u", b, (int16_t)wb.hit[0],
                                     (int16_t)wb.hit[1], (int)wb.hit[2], (int)wb.hit[3], wb.state_word & 0xffff);
                    }
                    {
                        const SceneObject& o = w.object;
                        std::fprintf(stderr, "\n     wobj shown=%d img='%s' hasimg=%d draw=%d", (int)o.shown, o.image.c_str(),
                                     (int)o.has_image, (int)o.has_draw);
                        if (o.has_draw) {
                            const uint32_t* d = o.draw.words;
                            std::fprintf(stderr, " mode=%u src=(%d,%d,%d,%d) org=(%d,%d) pos=(%d,%d) layer=%d alpha=%u blend=%u anim=%d",
                                         d[0], (int16_t)d[2], (int16_t)d[3], (int16_t)d[4], (int16_t)d[5],
                                         (int16_t)d[6], (int16_t)d[7], (int32_t)d[8], (int32_t)d[9], (int32_t)d[10],
                                         d[17], d[1], (int)o.anim.playing);
                        }
                    }
                    if (!w.object.children.empty()) {
                        std::fprintf(stderr, "\n     wchildren=%zu", w.object.children.size());
                        int cc = 0;
                        for (const auto& ck : w.object.children) {
                            if (++cc > 20) { std::fprintf(stderr, " ..."); break; }
                            const SceneObject& c = ck.second;
                            std::fprintf(stderr, "\n       ch[%d] shown=%d img='%s' draw=%d", ck.first, (int)c.shown,
                                         c.image.c_str(), (int)c.has_draw);
                            if (c.has_draw) {
                                const uint32_t* d = c.draw.words;
                                std::fprintf(stderr, " mode=%u src=(%d,%d,%d,%d) org=(%d,%d) pos=(%d,%d) layer=%d alpha=%u blend=%u",
                                             d[0], (int16_t)d[2], (int16_t)d[3], (int16_t)d[4], (int16_t)d[5],
                                             (int16_t)d[6], (int16_t)d[7], (int32_t)d[8], (int32_t)d[9], (int32_t)d[10],
                                             d[17], d[1]);
                            }
                        }
                    }
                }
                std::fprintf(stderr, "\n  cross_calls:");
                for (int c : vm->cross_calls) std::fprintf(stderr, " %d", c);
                std::fprintf(stderr, "\n  button_groups:");
                for (int i = 0; i < 6; ++i) {
                    const auto& g = vm->button_groups[i];
                    if (!g.exists) continue;
                    std::fprintf(stderr, " [%d] obj=%d cur=%d n=%zu", i, g.object, g.current, g.buttons.size());
                    for (size_t b = 0; b < g.buttons.size(); ++b)
                        std::fprintf(stderr, "\n     gbtn[%zu] id=%u rect=(%d,%d,%d,%d) links=(%d,%d)", b, g.buttons[b].id,
                                     g.buttons[b].rect[0], g.buttons[b].rect[1], g.buttons[b].rect[2],
                                     g.buttons[b].rect[3], g.buttons[b].links[0], g.buttons[b].links[1]);
                }
                auto gi2 = [&](uint32_t idx) { return idx < vm->integers.size() ? vm->integers[idx] : -999; };
                std::fprintf(stderr, "\n  int[0x44]=%d int[0x62]=%d int[0x11]=%d int[0x890]=%d int[0x891]=%d ptr=(%d,%d)", gi2(0x44), gi2(0x62), gi2(0x11), gi2(0x890), gi2(0x891),
                             vm->pointer[0], vm->pointer[1]);
                if (vm->images[1]) {
                    const auto& dd = vm->images[1]->data;
                    auto dw = [&](size_t o) -> int32_t {
                        if (o + 4 > dd.size()) return -999;
                        int32_t v; std::memcpy(&v, &dd[o], 4); return v;
                    };
                    std::fprintf(stderr, "\n  intproc.data: [0]=%d [4]=%d [8]=%d [c]=%d [10]=%d [14]=%d [20]=%d [24]=%d", dw(0), dw(4),
                                 dw(8), dw(12), dw(16), dw(20), dw(32), dw(36));
                }
                std::fprintf(stderr, "\n  texts:");
                for (int i = 0; i < 12; ++i) {
                    const TextObject& t = vm->texts[i];
                    if (!t.exists) continue;
                    std::fprintf(stderr, " [%d] size=%d color=%#x pos=(%d,%d) cur=(%d,%d) area=(%d,%d,%d,%d) lsize=(%d,%d) layer=%d vis=%d raw=%zu '%s'",
                                 i, t.glyph_size, t.color, t.position[0], t.position[1], t.cursor[0], t.cursor[1],
                                 t.area[0], t.area[1], t.area[2], t.area[3], t.logical_size[0], t.logical_size[1],
                                 t.layer, (int)t.visible, t.raw.size(), t.content.c_str());
                    for (const auto& r : t.runs) std::fprintf(stderr, "\n      run(%d,%d) '%s'", r.x, r.y, r.raw.c_str());
                }
                std::fprintf(stderr, "\n  objects=%zu:\n", vm->objects.size());
                for (const auto& kv : vm->objects) {
                    const SceneObject& o = kv.second;
                    std::fprintf(stderr, "   obj[%d] shown=%d img=%s draw=%d", kv.first, (int)o.shown, o.image.c_str(),
                                 (int)o.has_draw);
                    if (o.has_draw) {
                        const uint32_t* d = o.draw.words;
                        std::fprintf(stderr, " mode=%u src=(%d,%d,%d,%d) org=(%d,%d) pos=(%d,%d) layer=%d alpha=%u blend=%u",
                                     d[0], (int16_t)d[2], (int16_t)d[3], (int16_t)d[4], (int16_t)d[5], (int16_t)d[6],
                                     (int16_t)d[7], (int32_t)d[8], (int32_t)d[9], (int32_t)d[10], d[17], d[1]);
                        {
                            float wx, wy, wz, wref, woff;
                            std::memcpy(&wx, &d[11], 4); std::memcpy(&wy, &d[12], 4); std::memcpy(&wz, &d[13], 4);
                            std::memcpy(&wref, &d[14], 4); std::memcpy(&woff, &d[15], 4);
                            float sx_, sy_;
                            std::memcpy(&sx_, &d[18], 4); std::memcpy(&sy_, &d[19], 4);
                            std::fprintf(stderr, " wxy=(%.1f,%.1f,%.1f) ref=%.1f off=%.1f scale=(%.2f,%.2f) rot=%d flags=%#x",
                                         wx, wy, wz, wref, woff, sx_, sy_, (int32_t)d[20], o.flags);
                        }
                        if (o.opacity.exists) {
                            const OpacityKey& k = o.opacity.keys[o.opacity.current & 7];
                            std::fprintf(stderr, " [op exists=1 play=%d base=%d cur=%u el=%u next=%d val=%d hold=%u dur=%u]",
                                         (int)o.opacity.playing, o.opacity.base, o.opacity.current, o.opacity.elapsed,
                                         k.next, k.value, k.hold, k.duration);
                        }
                    }
                    if (!o.children.empty()) {
                        std::fprintf(stderr, " children=%zu", o.children.size());
                        int shown_children = 0;
                        for (const auto& ck : o.children)
                            if (ck.second.shown) ++shown_children;
                        std::fprintf(stderr, "(shown=%d)", shown_children);
                    }
                    std::fprintf(stderr, "\n");
                    if (o.children.size() <= 8) {
                        for (const auto& ck : o.children) {
                            const SceneObject& c = ck.second;
                            std::fprintf(stderr, "     child[%d] shown=%d img=%s draw=%d", ck.first, (int)c.shown,
                                         c.image.c_str(), (int)c.has_draw);
                            if (c.has_draw) {
                                const uint32_t* d = c.draw.words;
                                std::fprintf(stderr, " mode=%u src=(%d,%d,%d,%d) org=(%d,%d) pos=(%d,%d) layer=%d alpha=%u",
                                             d[0], (int16_t)d[2], (int16_t)d[3], (int16_t)d[4], (int16_t)d[5],
                                             (int16_t)d[6], (int16_t)d[7], (int32_t)d[8], (int32_t)d[9], (int32_t)d[10],
                                             d[17]);
                            }
                            std::fprintf(stderr, "\n");
                        }
                    }
                }
                std::fprintf(stderr, "\n");
            }
            if (!write_png(out_png, frame)) {
                std::cerr << "write png failed\n";
                return 1;
            }
            std::printf("sys=%llu steps=%llu texts=%zu slot=%d pc=%#x [%s] out=%s\n",
                        (unsigned long long)vm->sys_calls, (unsigned long long)vm->steps, vm->text_log.size(),
                        vm->slot, vm->pc, vm->img() ? vm->img()->name.c_str() : "?", out_png.c_str());
        }
        if (dump) {
            for (int s = 0; s < 8; ++s) {
                const MessageWindow& w = vm->windows[s];
                if (!w.exists) continue;
                std::printf("win[%d] text=%d vis=%d hid=%d pos=(%d,%d) size=(%d,%d) obj shown=%d draw=%d img=%s flags=%#x logical=%ux%u\n",
                            s, w.text, (int)w.visible, (int)w.hidden, w.position[0], w.position[1], w.size[0], w.size[1],
                            (int)w.object.shown, (int)w.object.has_draw, w.object.image.c_str(), w.object.flags, w.object.logical_size[0], w.object.logical_size[1]);
                if (w.object.has_draw) {
                    const uint32_t* d = w.object.draw.words;
                    std::printf("   draw mode=%u src=(%d,%d,%d,%d) origin=(%d,%d) pos=(%d,%d) layer=%d alpha=%u scale=(%.2f,%.2f) blend=%u\n",
                                d[0], (int16_t)d[2], (int16_t)d[3], (int16_t)d[4], (int16_t)d[5], (int16_t)d[6], (int16_t)d[7],
                                (int32_t)d[8], (int32_t)d[9], (int32_t)d[10], d[17], *(float*)&d[18], *(float*)&d[19], d[1]);
                }
                for (auto& kv : w.object.children) {
                    const SceneObject& c = kv.second;
                    std::printf("   child[%d] shown=%d draw=%d img=%s flags=%#x", kv.first, (int)c.shown, (int)c.has_draw,
                                c.image.c_str(), c.flags);
                    if (c.has_draw) {
                        const uint32_t* d = c.draw.words;
                        std::printf(" src=(%d,%d,%d,%d) pos=(%d,%d) layer=%d alpha=%u blend=%u",
                                    (int16_t)d[2], (int16_t)d[3], (int16_t)d[4], (int16_t)d[5], (int32_t)d[8], (int32_t)d[9],
                                    (int32_t)d[10], d[17], d[1]);
                    }
                    std::printf("\n");
                }
                const TextObject& t = vm->texts[w.text];
                std::printf("   text exists=%d glyph=%d color=%06x delay=%d layer=%d visible=%d area=(%d,%d,%d,%d) cursor=(%d,%d) pos=(%d,%d) content=%s\n", (int)t.exists,
                            t.glyph_size, t.color, t.char_delay, t.layer, (int)t.visible,
                            t.area[0], t.area[1], t.area[2], t.area[3], t.cursor[0], t.cursor[1], t.position[0], t.position[1], t.content.c_str());
            }
            std::printf("scene objects=%zu clear=%06x\n", vm->objects.size(), vm->clear_color);
            for (auto& kv : vm->objects) {
                const SceneObject& o = kv.second;
                std::printf("  obj[%d] shown=%d draw=%d img=%s flags=%#x logical=%ux%u", kv.first, (int)o.shown, (int)o.has_draw,
                            o.image.c_str(), o.flags, o.logical_size[0], o.logical_size[1]);
                if (o.has_draw) {
                    const uint32_t* d = o.draw.words;
                    std::printf(" src=(%d,%d,%d,%d) origin=(%d,%d) pos=(%d,%d) layer=%d alpha=%u blend=%u scale=(%.3f,%.3f) rot=%d",
                                (int16_t)d[2], (int16_t)d[3], (int16_t)d[4], (int16_t)d[5], (int16_t)d[6], (int16_t)d[7],
                                (int32_t)d[8], (int32_t)d[9], (int32_t)d[10], d[17], d[1],
                                *(float*)&d[18], *(float*)&d[19], (int32_t)d[20]);
                }
                std::printf("\n");
            }
        }
        (void)quiet;
        return 0;
    }
    if (cmd == "ogg-info") {
        if (argc < 3) return 2;
        OggPcm pcm;
        if (!decode_ogg_file(argv[2], pcm)) { std::cout << "FAIL decode\n"; return 1; }
        double sec = pcm.sample_rate > 0 ? (double)pcm.frames() / pcm.sample_rate : 0.0;
        std::printf("OK rate=%d ch=%d frames=%zu pcm_samples=%zu dur=%.2fs\n", pcm.sample_rate, pcm.channels,
                    pcm.frames(), pcm.pcm.size(), sec);
        return 0;
    }
    if (cmd == "cmvs-img-png") {
        if (argc < 6) return 2;
        GameSource src = make_dir_source(argv[2]);
        auto eng = EngineRegistry::instance().create("cmvs");
        if (!eng) { std::cerr << "no cmvs engine registered\n"; return 1; }
        std::string err;
        if (!eng->start(src, &err)) { std::cerr << "FAIL start: " << err << "\n"; return 1; }
        auto* cmvs = static_cast<CmvsEngine*>(eng.get());
        Image img;
        if (!cmvs->load_image(argv[3], argv[4], img, &err)) { std::cout << "FAIL " << err << "\n"; return 1; }
        if (argc >= 9) {  // 可选滤镜参数：mode color extra（0x3b 调试）
            uint32_t fm = (uint32_t)strtoul(argv[6], nullptr, 0);
            uint32_t fc = (uint32_t)strtoul(argv[7], nullptr, 0);
            uint32_t fe = (uint32_t)strtoul(argv[8], nullptr, 0);
            if (!apply_image_filter(img, fm, fc, fe)) { std::cout << "FAIL filter mode " << fm << "\n"; return 1; }
        }
        Frame f;
        f.width = img.width;
        f.height = img.height;
        f.rgba.resize((size_t)img.width * img.height * 4);
        for (size_t i = 0, n = (size_t)img.width * img.height; i < n; i++) {
            const uint8_t* p = &img.bgra[i * 4];
            f.rgba[i * 4 + 0] = p[2];
            f.rgba[i * 4 + 1] = p[1];
            f.rgba[i * 4 + 2] = p[0];
            f.rgba[i * 4 + 3] = img.has_alpha ? p[3] : 255;
        }
        if (!write_png(argv[5], f)) { std::cerr << "write png failed\n"; return 1; }
        std::printf("OK %d %d -> %s\n", img.width, img.height, argv[5]);
        return 0;
    }
    if (cmd == "cmv-decode") {
        if (argc < 5) return 2;
        std::vector<uint8_t> data;
        if (!read_file_utf8(argv[2], data)) { std::cerr << "read failed\n"; return 1; }
        CmvIndex idx;
        std::string err;
        auto t0 = std::chrono::steady_clock::now();
        if (!idx.parse(data.data(), data.size(), true, &err)) { std::cout << "FAIL parse: " << err << "\n"; return 1; }
        uint32_t frame = (uint32_t)atoi(argv[3]);
        std::vector<uint8_t> rgba;
        auto t1 = std::chrono::steady_clock::now();
        if (!idx.decode_frame(data.data(), data.size(), frame, rgba, &err)) { std::cout << "FAIL decode: " << err << "\n"; return 1; }
        auto t2 = std::chrono::steady_clock::now();
        std::printf("timing parse=%.1fms decode=%.1fms\n", std::chrono::duration<double, std::milli>(t1 - t0).count(), std::chrono::duration<double, std::milli>(t2 - t1).count());
        {
            uint32_t aoff = 0, alen = 0;
            if (idx.audio_entry(data.data(), data.size(), aoff, alen)) {
                auto ta = std::chrono::steady_clock::now();
                OggPcm pcm;
                bool ok = decode_ogg(data.data() + aoff, alen, pcm);
                auto tb = std::chrono::steady_clock::now();
                std::printf("audio off=%u len=%u ok=%d dur=%.1fs decode=%.1fms\n", aoff, alen, (int)ok,
                            pcm.sample_rate ? (double)pcm.frames() / pcm.sample_rate : 0.0,
                            std::chrono::duration<double, std::milli>(tb - ta).count());
            }
        }
        Frame f;
        f.width = (int)idx.width;
        f.height = (int)idx.height;
        f.rgba = rgba;
        if (!write_png(argv[4], f)) { std::cerr << "write png failed\n"; return 1; }
        std::printf("OK frame=%u %ux%u alpha=%d -> %s\n", frame, idx.width, idx.height, (int)idx.alpha, argv[4]);
        return 0;
    }
    if (cmd == "zip-list") {
        if (argc < 3) return 2;
        ZipArchive z;
        std::string err;
        if (!z.open(argv[2], &err)) { std::cout << "FAIL " << err << "\n"; return 1; }
        std::printf("OK entries=%zu uncompressed=%llu encrypted=%d\n", z.size(),
                    (unsigned long long)z.total_uncompressed(), z.has_encrypted() ? 1 : 0);
        for (size_t i = 0; i < z.size(); ++i) {
            const ZipEntry& e = z.entries()[i];
            std::printf("%4zu %c %10llu %10llu m=%u%s%s  %s\n", i, e.is_dir ? 'd' : '-',
                        (unsigned long long)e.size, (unsigned long long)e.compressed_size, (unsigned)e.method,
                        e.encrypted ? " E" : "", e.supported ? "" : " U", e.name.c_str());
            if (!e.raw_name.empty() && e.raw_name != e.name) {
                std::printf("        raw:");
                for (unsigned char c : e.raw_name) std::printf(" %02x", c);
                std::printf("\n");
            }
        }
        return 0;
    }
    if (cmd == "zip-extract") {
        if (argc < 4) return 2;
        ZipArchive z;
        std::string err;
        if (!z.open(argv[2], &err)) { std::cout << "FAIL " << err << "\n"; return 1; }
        int files = 0;
        if (!z.extract_all(argv[3], &err, &files)) { std::cout << "FAIL " << err << "\n"; return 1; }
        std::printf("OK files=%d -> %s\n", files, argv[3]);
        return 0;
    }
    if (cmd == "import") {
        if (argc < 4) return 2;
        LibraryGame g;
        std::string err;
        std::string pwd = argc >= 5 ? argv[4] : std::string();
        ImportStatus st = import_archive(argv[2], argv[3], &g, &err, pwd);
        if (st != ImportStatus::Ok) {
            const char* tag = st == ImportStatus::NeedPassword ? "NEED_PASSWORD"
                              : st == ImportStatus::BadPassword ? "BAD_PASSWORD"
                              : st == ImportStatus::Unsupported ? "UNSUPPORTED" : "FAIL";
            std::cout << tag << " " << err << "\n";
            return 1;
        }
        std::printf("OK title=%s engine=%s score=%d path=%s\n", g.title.c_str(),
                    g.engine.empty() ? "(unknown)" : g.engine.c_str(), g.score, g.path.c_str());
        return 0;
    }
    if (cmd == "arc-info") {
        if (argc < 3) return 2;
        std::string pwd = argc >= 4 ? argv[3] : std::string();
        ArchiveProbe p;
        std::string err;
        ArchiveStatus st = archive_probe(argv[2], pwd, p, &err);
        std::printf("status=%d format=%s entries=%zu total=%llu encrypted=%d need_password=%d err=%s\n", (int)st,
                    archive_format_name(p.format), p.entries, (unsigned long long)p.total_size, (int)p.encrypted,
                    (int)p.need_password, err.c_str());
        return st == ArchiveStatus::Ok ? 0 : 1;
    }
    if (cmd == "arc-list") {
        if (argc < 3) return 2;
        std::string pwd = argc >= 4 ? argv[3] : std::string();
        std::vector<std::string> names;
        std::string err;
        ArchiveStatus st = archive_list(argv[2], pwd, names, &err);
        if (st != ArchiveStatus::Ok) {
            std::printf("FAIL status=%d %s\n", (int)st, err.c_str());
            return 1;
        }
        std::printf("OK entries=%zu\n", names.size());
        for (size_t i = 0; i < names.size() && i < 40; ++i) std::printf("  %s\n", names[i].c_str());
        return 0;
    }
    if (cmd == "arc-extract") {
        if (argc < 4) return 2;
        std::string pwd = argc >= 5 ? argv[4] : std::string();
        std::string err;
        int files = 0;
        ArchiveStatus st = archive_extract_all(argv[2], argv[3], pwd, &err, &files);
        std::printf("status=%d files=%d err=%s\n", (int)st, files, err.c_str());
        return st == ArchiveStatus::Ok ? 0 : 1;
    }
    if (cmd == "library-scan") {
        if (argc < 3) return 2;
        auto games = scan_library(argv[2]);
        std::printf("OK games=%zu\n", games.size());
        for (const auto& g : games) {
            std::printf("  [%s] score=%d title=%s path=%s\n", g.engine.empty() ? "unknown" : g.engine.c_str(),
                        g.score, g.title.c_str(), g.path.c_str());
        }
        return 0;
    }
    if (cmd == "jpeg-info") {
        if (argc < 3) return 2;
        std::vector<uint8_t> raw;
        if (!read_file_utf8(argv[2], raw)) { std::cout << "FAIL read\n"; return 1; }
        vgemu::Image img;
        std::string err;
        bool ok = false;
        if (raw.size() >= 8 && raw[0] == 0x89 && raw[1] == 'P' && raw[2] == 'N' && raw[3] == 'G')
            ok = vgemu::png_decode(raw.data(), raw.size(), img, &err);
        else if (vgemu::is_webp(raw.data(), raw.size()))
            ok = vgemu::webp_decode(raw.data(), raw.size(), img, &err);
        else
            ok = vgemu::jpeg_decode(raw.data(), raw.size(), img, &err);
        if (!ok) { std::cout << "FAIL " << err << "\n"; return 1; }
        unsigned long long sum = 0;
        for (size_t i = 0; i < img.bgra.size(); ++i) sum += img.bgra[i];
        std::printf("OK %dx%d bgra=%zu mean=%.2f\n", img.width, img.height, img.bgra.size(),
                    (double)sum / (double)(img.bgra.empty() ? 1 : img.bgra.size()));
        if (argc >= 4) write_file_utf8(argv[3], img.bgra.data(), img.bgra.size());
        return 0;
    }
    if (cmd == "krkr-boot" || cmd == "krkr-smoke") {
        if (argc < 3) return 2;
        int frames = 0;
        std::string out, err;
        struct ClickEv { int frame; int x, y; };
        std::vector<ClickEv> clicks;
        for (int i = 3; i < argc; ++i) {
            std::string a = argv[i];
            if (a.rfind("--frames=", 0) == 0) frames = std::atoi(a.c_str() + 9);
            if (a.rfind("--out=", 0) == 0) out = a.substr(6);
            if (a.rfind("--click=", 0) == 0) {
                int fr = 0, cx = 0, cy = 0;
                if (std::sscanf(a.c_str() + 8, "%d:%d:%d", &fr, &cx, &cy) == 3) clicks.push_back({fr, cx, cy});
            }
        }
        auto engine = EngineRegistry::instance().create("krkr");
        auto* krkr = dynamic_cast<KrkrEngine*>(engine.get());
        if (!krkr) return 1;
        if (std::getenv("VG_NO_GLYPH") == nullptr) krkr->set_glyph_raster(make_krkr_gdi_glyph_raster());
        auto src = make_dir_source(argv[2]);
        if (!engine->start(src, &err)) {
            std::printf("STARTUP FAIL: %s\n%s", err.c_str(), krkr->log_text().c_str());
            if (!krkr->status_text().empty()) std::printf("STATUS: %s\n", krkr->status_text().c_str());
            return 1;
        }
        std::printf("%sSTARTUP OK %s\n", krkr->log_text().c_str(), krkr->status_text().c_str());
        const std::string log_base = krkr->log_text();
        Frame f;
        AudioChunk audio;
        if (cmd == "krkr-smoke") {
            // 配合 tests/krkr_smoke/startup.tjs 验证多帧、指针坐标、按键和重启。
            auto check = [&](int r, int g, int b) {
                if (!engine->step(f, audio) || f.width != 32 || f.height != 18 || f.rgba.size() != 32 * 18 * 4)
                    return false;
                std::printf("pixel=%u,%u,%u,%u\n", f.rgba[0], f.rgba[1], f.rgba[2], f.rgba[3]);
                return f.rgba[0] == r && f.rgba[1] == g && f.rgba[2] == b && f.rgba[3] == 255 && audio.pcm.empty();
            };
            if (!check(16, 0, 0) || !check(32, 0, 0)) return 1;
            krkr->set_pointer(640, 360);
            for (int action : {0, 1, 6, 0x70}) {
                engine->input(action, true);
                engine->input(action, false);
            }
            if (!check(48, 16, 9) || !krkr->exited() || engine->step(f, audio) || !engine->last_error().empty()) return 1;
            if (!engine->start(src, &err) || krkr->exited() || !check(16, 0, 0)) return 1;
            std::puts("KRKR SMOKE OK");
            return 0;
        }
        int ran = 0;
        while (ran < frames && !krkr->exited()) {
            for (const auto& c : clicks) {
                if (c.frame == ran) {
                    krkr->set_pointer(c.x, c.y);
                    engine->input(0, true);
                    engine->input(0, false);
                }
            }
            if (!engine->step(f, audio)) {
                std::printf("STEP FAIL: %s\n", engine->last_error().c_str());
                return 1;
            }
            ++ran;
        }
        if (krkr->log_text().size() > log_base.size())
            std::printf("%s", krkr->log_text().c_str() + log_base.size());
        std::printf("frames=%d size=%dx%d exited=%d\n", ran, f.width, f.height, int(krkr->exited()));
        if (frames > 0 && !ran) {
            std::puts("STEP FAIL: script exited before the first frame");
            return 1;
        }
        if (!out.empty() && ran) {
            FILE* fp = open_file_utf8(out, "wb");
            if (!fp) return 1;
            bool ok = std::fprintf(fp, "P6\n%d %d\n255\n", f.width, f.height) > 0;
            for (size_t i = 0; ok && i + 3 < f.rgba.size(); i += 4)
                ok = std::fwrite(f.rgba.data() + i, 1, 3, fp) == 3;
            if (std::fclose(fp) || !ok) return 1;
        }
        return 0;
    }
    if (cmd == "ons-run" || cmd == "tyrano-run") {
        if (argc < 3) return 2;
        int frames = 30;
        std::string out;
        std::vector<ShellClick> clicks;
        std::vector<ShellShot> shots;
        bool auto_click = false;
        int maxw = 0;
        for (int i = 3; i < argc; ++i) {
            std::string a = argv[i];
            if (a.rfind("--frames=", 0) == 0) frames = std::atoi(a.c_str() + 9);
            else if (a.rfind("--out=", 0) == 0) out = a.substr(6);
            else if (a.rfind("--click=", 0) == 0) {
                int fr = 0, x = 0, y = 0;
                if (std::sscanf(a.c_str() + 8, "%d:%d:%d", &fr, &x, &y) == 3) clicks.push_back({fr, x, y});
            } else if (a.rfind("--shot=", 0) == 0) {
                std::string rest = a.substr(7);
                size_t c = rest.find(':');
                if (c != std::string::npos) shots.push_back({std::atoi(rest.substr(0, c).c_str()), rest.substr(c + 1)});
            } else if (a == "--auto") {
                auto_click = true;
            } else if (a.rfind("--maxw=", 0) == 0) {
                maxw = std::atoi(a.c_str() + 7);
            }
        }
        return run_shell_engine(cmd == "ons-run" ? "ons" : "tyrano", argv[2], frames, out, clicks, shots, auto_click, false, maxw);
    }
    if (cmd == "ons-smoke" || cmd == "tyrano-smoke") {
        if (argc < 3) return 2;
        return run_shell_engine(cmd == "ons-smoke" ? "ons" : "tyrano", argv[2], 360, "", {}, {}, false, true);
    }
    if (cmd == "artemis-run") {
        if (argc < 3) return 2;
        int frames = 60; std::string out; std::vector<ShellShot> shots;
        std::vector<ShellClick> clicks;
        bool auto_click = false; int maxw = 0;
        for (int i = 3; i < argc; ++i) {
            std::string a = argv[i];
            if (a.rfind("--frames=", 0) == 0) frames = std::atoi(a.c_str() + 9);
            else if (a.rfind("--out=", 0) == 0) out = a.substr(6);
            else if (a.rfind("--shot=", 0) == 0) {
                std::string rest = a.substr(7);
                size_t c = rest.find(':');
                if (c != std::string::npos) shots.push_back({std::atoi(rest.substr(0, c).c_str()), rest.substr(c + 1)});
            } else if (a.rfind("--click=", 0) == 0) {
                int fr = 0, cx = 0, cy = 0;
                if (std::sscanf(a.c_str() + 8, "%d:%d:%d", &fr, &cx, &cy) == 3) clicks.push_back({fr, cx, cy});
            } else if (a == "--auto") auto_click = true;
            else if (a.rfind("--maxw=", 0) == 0) maxw = std::atoi(a.c_str() + 7);
        }
        return run_artemis_engine(argv[2], frames, out, shots, auto_click, maxw, clicks);
    }
    if (cmd == "generic-run") {
        if (argc < 3) return 2;
        int frames = 60; std::string out; std::vector<ShellShot> shots;
        std::vector<ShellClick> clicks;
        bool auto_click = false; int maxw = 0;
        for (int i = 3; i < argc; ++i) {
            std::string a = argv[i];
            if (a.rfind("--frames=", 0) == 0) frames = std::atoi(a.c_str() + 9);
            else if (a.rfind("--out=", 0) == 0) out = a.substr(6);
            else if (a.rfind("--shot=", 0) == 0) {
                std::string rest = a.substr(7);
                size_t c = rest.find(':');
                if (c != std::string::npos) shots.push_back({std::atoi(rest.substr(0, c).c_str()), rest.substr(c + 1)});
            } else if (a.rfind("--click=", 0) == 0) {
                int fr = 0, cx = 0, cy = 0;
                if (std::sscanf(a.c_str() + 8, "%d:%d:%d", &fr, &cx, &cy) == 3) clicks.push_back({fr, cx, cy});
            } else if (a == "--auto") auto_click = true;
            else if (a.rfind("--maxw=", 0) == 0) maxw = std::atoi(a.c_str() + 7);
        }
        return run_generic_engine(argv[2], frames, out, shots, auto_click, maxw, clicks, false);
    }
    if (cmd == "generic-smoke") {
        if (argc < 3) return 2;
        return run_generic_engine(argv[2], 360, "", {}, true, 0, {}, true);
    }
    if (cmd == "video-decode") {
        // video-decode <file.mp4> [--frames=N] [--shot=N:path]
        if (argc < 3) return 2;
        int frames = 8;
        int down = 1;
        std::vector<ShellShot> shots;
        for (int i = 3; i < argc; ++i) {
            std::string a = argv[i];
            if (a.rfind("--frames=", 0) == 0) frames = std::atoi(a.c_str() + 9);
            else if (a.rfind("--down=", 0) == 0) down = std::max(1, std::atoi(a.c_str() + 7));
            else if (a.rfind("--shot=", 0) == 0) {
                std::string rest = a.substr(7);
                size_t c = rest.find(':');
                if (c != std::string::npos) shots.push_back({std::atoi(rest.substr(0, c).c_str()), rest.substr(c + 1)});
            }
        }
        Mp4VideoFile vf;
        std::string err;
        if (!vf.open_file(argv[2], &err)) { std::printf("OPEN FAIL: %s\n", err.c_str()); return 1; }
        std::printf("OK format=%s %dx%d fps=%.2f samples=%zu sync=%zu dur=%.0fms\n", vf.format().c_str(),
                    vf.width(), vf.height(), vf.fps(), vf.sample_count(), vf.sync_samples_hint(),
                    vf.duration_ms());
        int got = 0, tries = 0;
        while (got < frames && tries < frames * 6) {
            ++tries;
            if (!vf.decode_next(&err)) continue;
            if (!shots.empty()) {
                for (const auto& s : shots) {
                    if (s.frame != got) continue;
                    Frame f;
                    f.width = vf.width() / down;
                    f.height = vf.height() / down;
                    f.rgba.resize((size_t)f.width * f.height * 4);
                    const uint8_t* b = vf.frame_bgra();
                    const int sw = vf.width();
                    for (int yy = 0; yy < f.height; ++yy) {
                        for (int xx = 0; xx < f.width; ++xx) {
                            int r = 0, g = 0, bl = 0;
                            for (int dy = 0; dy < down; ++dy)
                                for (int dx = 0; dx < down; ++dx) {
                                    const uint8_t* q = b + ((size_t)(yy * down + dy) * sw + (xx * down + dx)) * 4;
                                    bl += q[0]; g += q[1]; r += q[2];
                                }
                            int cnt = down * down;
                            size_t o = ((size_t)yy * f.width + xx) * 4;
                            f.rgba[o + 0] = (uint8_t)(r / cnt);
                            f.rgba[o + 1] = (uint8_t)(g / cnt);
                            f.rgba[o + 2] = (uint8_t)(bl / cnt);
                            f.rgba[o + 3] = 255;
                        }
                    }
                    if (!write_png(s.path, f)) std::printf("write png failed: %s\n", s.path.c_str());
                    else std::printf("shot %d -> %s\n", got, s.path.c_str());
                }
            }
            ++got;
        }
        std::printf("decoded=%d tries=%d internal=%zu\n", got, tries, vf.decoded_count());
        return got > 0 ? 0 : 1;
    }
    if (cmd == "ogv-decode") {
        // ogv-decode <file.ogv> [--frames=N] [--down=N] [--shot=N:path]
        if (argc < 3) return 2;
        int frames = 8;
        int down = 1;
        std::vector<ShellShot> shots;
        for (int i = 3; i < argc; ++i) {
            std::string a = argv[i];
            if (a.rfind("--frames=", 0) == 0) frames = std::atoi(a.c_str() + 9);
            else if (a.rfind("--down=", 0) == 0) down = std::max(1, std::atoi(a.c_str() + 7));
            else if (a.rfind("--shot=", 0) == 0) {
                std::string rest = a.substr(7);
                size_t c = rest.find(':');
                if (c != std::string::npos) shots.push_back({std::atoi(rest.substr(0, c).c_str()), rest.substr(c + 1)});
            }
        }
        OgvVideoFile vf;
        std::string err;
        if (!vf.open_file(argv[2], &err)) { std::printf("OPEN FAIL: %s\n", err.c_str()); return 1; }
        std::printf("OK format=ogv/theora %dx%d fps=%.2f frames=%d\n", vf.width(), vf.height(), vf.fps(), vf.frame_count());
        int got = 0;
        while (got < frames && vf.decode_next()) {
            if (!shots.empty()) {
                for (const auto& s : shots) {
                    if (s.frame != got) continue;
                    Frame f;
                    f.width = vf.width() / down;
                    f.height = vf.height() / down;
                    f.rgba.resize((size_t)f.width * f.height * 4);
                    const uint8_t* b = vf.frame_bgra();
                    const int sw = vf.width();
                    for (int yy = 0; yy < f.height; ++yy) {
                        for (int xx = 0; xx < f.width; ++xx) {
                            int r = 0, g = 0, bl = 0;
                            for (int dy = 0; dy < down; ++dy)
                                for (int dx = 0; dx < down; ++dx) {
                                    const uint8_t* q = b + ((size_t)(yy * down + dy) * sw + (xx * down + dx)) * 4;
                                    bl += q[0]; g += q[1]; r += q[2];
                                }
                            int cnt = down * down;
                            size_t o = ((size_t)yy * f.width + xx) * 4;
                            f.rgba[o + 0] = (uint8_t)(r / cnt);
                            f.rgba[o + 1] = (uint8_t)(g / cnt);
                            f.rgba[o + 2] = (uint8_t)(bl / cnt);
                            f.rgba[o + 3] = 255;
                        }
                    }
                    if (!write_png(s.path, f)) std::printf("write png failed: %s\n", s.path.c_str());
                    else std::printf("shot %d -> %s\n", got, s.path.c_str());
                }
            }
            ++got;
        }
        std::printf("decoded=%d frames=%d\n", got, vf.frame_count());
        return got > 0 ? 0 : 1;
    }
    if (cmd == "pfs-info") {
        if (argc < 3) return 2;
        bool all = false;
        for (int i = 3; i < argc; ++i) if (std::string(argv[i]) == "-v") all = true;
        PfsArchive arc; std::string err;
        if (!arc.open(argv[2], &err)) { std::cout << "FAIL " << err << "\n"; return 1; }
        std::printf("OK entries=%zu format=%s index_size=%u key=%s\n", arc.count(),
                    arc.is_pf8() ? "pf8" : "pf6", arc.index_size(), arc.key_hex().c_str());
        size_t shown = 0;
        for (const auto& e : arc.entries()) {
            if (!all && shown >= 30) break;
            std::printf("  %10u %s%s\n", (unsigned)e.size, e.name.c_str(), e.encrypted ? "" : " [plain]");
            ++shown;
        }
        return 0;
    }
    if (cmd == "pfs-extract") {
        if (argc < 5) return 2;
        PfsArchive arc; std::string err;
        if (!arc.open(argv[2], &err)) { std::cout << "FAIL " << err << "\n"; return 1; }
        std::vector<uint8_t> data;
        if (!arc.read(argv[3], data, &err)) { std::cout << "FAIL " << err << "\n"; return 1; }
        if (!write_file_utf8(argv[4], data.data(), data.size())) { std::cout << "FAIL write\n"; return 1; }
        std::printf("OK %zu bytes -> %s\n", data.size(), argv[4]);
        return 0;
    }
    if (cmd == "tjs-run") {
        if (argc < 3) return 2;
        vgemu::tjs2::Vm vm;
        // 提供 Debug 桩（print 到 stderr）
        vm.set_global("Debug", vgemu::tjs2::Value::object(vm.make_object("Debug")));
        auto dbg = vm.get_global("Debug");
        vm.define_native_method(dbg.o, "message", [](vgemu::tjs2::Vm& v, const vgemu::tjs2::Value&, std::vector<vgemu::tjs2::Value>& a) {
            std::fprintf(stderr, "[Debug.message] %s\n", a.empty() ? "" : a[0].asString().c_str());
            return vgemu::tjs2::Value::void_();
        });
        vm.define_native_method(dbg.o, "print", [](vgemu::tjs2::Vm& v, const vgemu::tjs2::Value&, std::vector<vgemu::tjs2::Value>& a) {
            std::string out;
            for (auto& x : a) out += x.asString();
            std::printf("%s\n", out.c_str());
            return vgemu::tjs2::Value::void_();
        });
        // 支持 --eval "code" 或文件
        try {
            if (argc >= 4 && std::string(argv[2]) == "--eval") {
                vgemu::tjs2::Value r = vm.eval_script(argv[3], "<eval>");
                std::printf("OK result=%s\n", r.asString().c_str());
            } else {
                vgemu::tjs2::Value r = vm.eval_file(argv[2]);
                std::printf("OK result=%s\n", r.asString().c_str());
            }
            return 0;
        } catch (const vgemu::tjs2::ThrowSignal& ts) {
            std::printf("TJS ERROR: %s\n", vm.last_error.c_str());
            return 1;
        } catch (const std::exception& ex) {
            std::printf("C++ ERROR: %s\n", ex.what());
            return 1;
        }
    }
    if (cmd == "tjs-parse") {
        if (argc < 3) return 2;
        std::vector<uint8_t> raw;
        if (!read_file_utf8(argv[2], raw)) { std::cout << "FAIL read\n"; return 1; }
        try {
            std::string src = vgemu::tjs2::decode_script_text(raw);
            auto sc = vgemu::tjs2::parse_script(src);
            std::printf("OK tokens=%zu stmts=%zu nodes=%zu\n", sc.token_count, sc.body.size(), vgemu::tjs2::count_nodes(sc));
            return 0;
        } catch (const vgemu::tjs2::TjsError& e) {
            std::printf("FAIL line %d: %s\n", e.line, e.message.c_str());
            return 1;
        }
    }
    if (cmd == "tjs-dump") {
        if (argc < 3) return 2;
        std::vector<uint8_t> raw;
        if (!read_file_utf8(argv[2], raw)) { std::cout << "FAIL read\n"; return 1; }
        try {
            std::string src = vgemu::tjs2::decode_script_text(raw);
            auto sc = vgemu::tjs2::parse_script(src);
            std::string d = vgemu::tjs2::dump_ast(sc);
            if (argc >= 4) write_file_utf8(argv[3], (const uint8_t*)d.data(), d.size());
            else std::fwrite(d.data(), 1, d.size(), stdout);
            return 0;
        } catch (const vgemu::tjs2::TjsError& e) {
            std::printf("FAIL line %d: %s\n", e.line, e.message.c_str());
            return 1;
        }
    }
    if (cmd == "tjs-parse-xp3") {
        if (argc < 3) return 2;
        Xp3Archive arc;
        std::string err;
        if (!arc.open(argv[2], &err)) { std::cout << "FAIL " << err << "\n"; return 1; }
        int total = 0, ok = 0, fail = 0;
        for (size_t i = 0; i < arc.size(); ++i) {
            const Xp3Entry& e = arc.entries()[i];
            size_t dot = e.name.find_last_of('.');
            if (dot == std::string::npos) continue;
            std::string ext = e.name.substr(dot + 1);
            for (auto& c : ext) c = (char)std::tolower((unsigned char)c);
            if (ext != "tjs") continue;
            ++total;
            std::vector<uint8_t> raw;
            if (!arc.read(i, raw, &err)) { ++fail; std::printf("FAIL read %s: %s\n", e.name.c_str(), err.c_str()); continue; }
            try {
                std::string src = vgemu::tjs2::decode_script_text(raw);
                auto sc = vgemu::tjs2::parse_script(src);
                ++ok;
                if (argc >= 4 && std::string(argv[3]) == "-v") std::printf("OK %s stmts=%zu nodes=%zu\n", e.name.c_str(), sc.body.size(), vgemu::tjs2::count_nodes(sc));
            } catch (const vgemu::tjs2::TjsError& ex) {
                ++fail;
                std::printf("FAIL %s line %d: %s\n", e.name.c_str(), ex.line, ex.message.c_str());
            }
        }
        std::printf("tjs parse: total=%d ok=%d fail=%d\n", total, ok, fail);
        return fail == 0 ? 0 : 1;
    }
    if (cmd == "xp3-info") {
        if (argc < 3) return 2;
        bool all = false;
        std::string keys, names;
        for (int i = 3; i < argc; ++i) {
            std::string a = argv[i];
            if (a == "-v") all = true;
            else if (a.rfind("--hxv4-keys=", 0) == 0) keys = a.substr(12);
            else if (a.rfind("--hxv4-names=", 0) == 0) names = a.substr(13);
        }
        Xp3Archive arc;
        std::string err;
        if (!arc.open(argv[2], &err)) { std::cout << "FAIL " << err << "\n"; return 1; }
        std::printf("OK entries=%zu\n", arc.size());
        if (arc.is_hxv4()) {
            const auto& h = arc.hxv4();
            std::printf("Hxv4: payload_offset=%llu payload_size=%u flags=%u entry_base=%d\n",
                        (unsigned long long)h.payload_offset, (unsigned)h.payload_size, (unsigned)h.flags,
                        arc.hxv4_entry_base());
            if (!keys.empty()) {
                std::string ke;
                if (arc.load_hxv4_keys(keys, &ke)) {
                    std::printf("Hxv4 decrypted: protected=%zu entries\n", arc.hxv4_protected_count());
                    if (!names.empty()) {
                        size_t rn = arc.load_hxv4_names(names);
                        std::printf("Hxv4 names: renamed=%zu\n", rn);
                    }
                } else {
                    std::printf("Hxv4 keys FAIL: %s\n", ke.c_str());
                }
            }
        }
        size_t shown = 0;
        for (size_t i = 0; i < arc.size() && (all || shown < 30); ++i, ++shown) {
            const Xp3Entry& e = arc.entries()[i];
            std::printf("  %10llu %s%s%s\n", (unsigned long long)e.size, e.name.c_str(), e.encrypted ? " [enc]" : "",
                        e.hxv4_protected ? " [hxv4]" : "");
        }
        return 0;
    }
    if (cmd == "xp3-extract") {
        std::string keys, names;
        std::vector<std::string> pos;
        for (int i = 2; i < argc; ++i) {
            std::string a = argv[i];
            if (a.rfind("--hxv4-keys=", 0) == 0) keys = a.substr(12);
            else if (a.rfind("--hxv4-names=", 0) == 0) names = a.substr(13);
            else pos.push_back(a);
        }
        if (pos.size() < 3) return 2;
        Xp3Archive arc;
        std::string err;
        if (!arc.open(pos[0], &err)) { std::cout << "FAIL " << err << "\n"; return 1; }
        if (!keys.empty() && arc.is_hxv4()) {
            std::string ke;
            if (!arc.load_hxv4_keys(keys, &ke)) { std::cout << "FAIL " << ke << "\n"; return 1; }
            if (!names.empty()) arc.load_hxv4_names(names);
        }
        int idx = (!pos[1].empty() && pos[1][0] == '#') ? std::atoi(pos[1].c_str() + 1) : arc.find(pos[1]);
        if (idx < 0 || (size_t)idx >= arc.size()) { std::cout << "FAIL entry not found: " << pos[1] << "\n"; return 1; }
        std::vector<uint8_t> data;
        if (!arc.read((size_t)idx, data, &err)) { std::cout << "FAIL " << err << "\n"; return 1; }
        if (!write_file_utf8(pos[2], data.data(), data.size())) { std::cout << "FAIL write\n"; return 1; }
        std::printf("OK %zu bytes -> %s\n", data.size(), pos[2].c_str());
        return 0;
    }
    if (cmd == "probe" || cmd == "cmvs-image") {
        if (argc < 3) return 2;
        GameSource src = make_dir_source(argv[2]);
        if (cmd == "probe") {
            // 遍历所有已注册引擎，打印各自 probe 得分与最佳引擎的 start 结果
            std::string best_id;
            int best = 0;
            std::unique_ptr<IEngine> best_eng;
            for (const auto& id : EngineRegistry::instance().ids()) {
                auto e = EngineRegistry::instance().create(id);
                if (!e) continue;
                int sc = e->probe(src);
                std::printf("engine=%s probe=%d\n", id.c_str(), sc);
                if (sc > best) { best = sc; best_id = id; best_eng = std::move(e); }
            }
            if (!best_eng) { std::cout << "start=FAIL no engine matched\n"; return 1; }
            std::string err;
            bool ok = best_eng->start(src, &err);
            std::cout << "best=" << best_id << " probe=" << best << " start=" << (ok ? "OK" : "FAIL " + err) << "\n";
            if (ok) {
                Frame f; AudioChunk au;
                bool first = best_eng->step(f, au);
                std::cout << "step1=" << (first ? "frame" : "none") << (first ? " " + std::to_string(f.width) + "x" + std::to_string(f.height) : "") << "\n";
                bool second = best_eng->step(f, au);
                if (!second) std::cout << "step2=none last_error=" << best_eng->last_error() << "\n";
            }
            return ok ? 0 : 1;
        }
        auto eng = EngineRegistry::instance().create("cmvs");
        if (!eng) { std::cerr << "no cmvs engine registered\n"; return 1; }
        if (argc < 5) return 2;
        std::string err;
        if (!eng->start(src, &err)) { std::cerr << "FAIL start: " << err << "\n"; return 1; }
        auto* cmvs = static_cast<CmvsEngine*>(eng.get());
        Image img;
        if (!cmvs->load_image(argv[3], argv[4], img, &err)) { std::cout << "FAIL " << err << "\n"; return 1; }
        uint64_t h = fnv1a(img.bgra.data(), img.bgra.size());
        std::printf("OK %d %d %d %016llx\n", img.width, img.height, img.has_alpha ? 1 : 0,
                    (unsigned long long)h);
        return 0;
    }
    std::cerr << "unknown command " << cmd << "\n";
    return 2;
}

#ifdef _WIN32
// Windows 下用 wmain 拿 UTF-16 参数再转 UTF-8，避免中文/日文路径在命令行被转成 GBK
int wmain(int argc, wchar_t** wargv) {
    std::vector<std::string> storage;
    storage.reserve((size_t)argc);
    for (int i = 0; i < argc; ++i) {
        int n = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0, nullptr, nullptr);
        if (n <= 0) return 2;
        std::string s((size_t)n, '\0');
        if (WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, s.data(), n, nullptr, nullptr) != n)
            return 2;
        s.resize((size_t)n - 1);  // drop the null terminator included by WideCharToMultiByte
        storage.push_back(std::move(s));
    }
    std::vector<char*> args;
    args.reserve(storage.size() + 1);
    for (auto& s : storage) args.push_back(&s[0]);
    args.push_back(nullptr);
    return run_cli(argc, args.data());
}
#else
int main(int argc, char** argv) { return run_cli(argc, argv); }
#endif
