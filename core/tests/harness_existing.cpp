// VGEmu — existing-dev 验收 harness（ONS / Tyrano / Artemis / CMVS 现有引擎）
// 自写 main，不修改 test_core.cpp。输出：逐帧 distinct 统计 + 截图 + 当前对白文本追踪。
// 用法:
//   harness_existing probe <dir>
//   harness_existing ons-run <dir> [--frames=N] [--auto] [--click=F:X:Y] [--key=F:ACTION]
//                       [--shot=F:path] [--out=path] [--maxw=W] [--trace=N]
//   harness_existing tyrano-run <dir> ... (同上)
//   harness_existing artemis-run <dir> ... (同上)
//   harness_existing cmvs-run <dir> [--frames=N] [--auto] [--click=F:X:Y] [--key=F:ACTION]
//                       [--shot=F:path] [--out=path] [--maxw=W] [--story=X.ps3] [--seed-slots]
//                       [--sys=N] [--text-tail=N]
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <set>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <direct.h>
#endif

#include "vgemu/artemis_engine.h"
#include "vgemu/cmvs_engine.h"
#include "vgemu/cmvs_render.h"
#include "vgemu/engine.h"
#include "vgemu/fsutil.h"
#include "vgemu/ons_engine.h"
#include "vgemu/ps2a_vm.h"
#include "vgemu/soft_surface.h"
#include "vgemu/tyrano_engine.h"

using namespace vgemu;
namespace vgemu { void ps2a_dump_ring(FILE* f); }

// ---------------- 字形光栅（Windows GDI，与 test_core.cpp 同实现） ----------------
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

// ---------------- 最小 PNG 写出（stored deflate） ----------------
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
    for (size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 1099511628211ULL; }
    return h;
}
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

struct ClickEv { int frame; int x, y; };
struct KeyEv { int frame; int action; bool down; };
struct ShotEv { int frame; std::string path; };

static std::string clean_line(std::string s) {
    for (auto& c : s) if (c == '\n' || c == '\r') c = ' ';
    return s;
}
// 按 UTF-8 码点边界截断（避免把多字节字符切成半个）
static std::string trunc_utf8(const std::string& s, size_t n) {
    if (s.size() <= n) return s;
    size_t k = n;
    while (k > 0 && ((unsigned char)s[k] & 0xC0) == 0x80) --k;
    return s.substr(0, k) + "...";
}

// ---------------- probe ----------------
static int cmd_probe(const std::string& dir) {
    auto src = make_dir_source(dir);
    auto ids = EngineRegistry::instance().ids();
    std::vector<std::pair<int, std::string>> scores;
    for (const auto& id : ids) {
        auto e = EngineRegistry::instance().create(id);
        if (!e) continue;
        int sc = e->probe(src);
        scores.push_back({sc, id});
    }
    std::sort(scores.begin(), scores.end(), [](const std::pair<int, std::string>& a, const std::pair<int, std::string>& b) { return a.first > b.first; });
    std::printf("probe %s\n", dir.c_str());
    for (auto& kv : scores) std::printf("  %-10s %d\n", kv.second.c_str(), kv.first);
    return 0;
}

// ---------------- ONS / Tyrano ----------------
static int run_shell(const std::string& id, const std::string& dir, int frames, const std::string& out,
                     const std::vector<ClickEv>& clicks, const std::vector<KeyEv>& keys, const std::vector<ShotEv>& shots,
                     bool auto_click, int maxw, int trace, const std::string& save_dir = std::string()) {
    auto engine = EngineRegistry::instance().create(id);
    if (!engine) { std::printf("no %s engine registered\n", id.c_str()); return 1; }
    auto* ons = dynamic_cast<OnsEngine*>(engine.get());
    auto* ty = dynamic_cast<TyranoEngine*>(engine.get());
    if (!ons && !ty) { std::printf("engine %s has unexpected type\n", id.c_str()); return 1; }
    auto src = make_dir_source(dir);
    int score = engine->probe(src);
    std::printf("engine=%s probe=%d\n", id.c_str(), score);
    if (ons) ons->set_glyph_raster(make_unicode_glyph_raster());
    if (ty) ty->set_glyph_raster(make_unicode_glyph_raster());
    if (ons && !save_dir.empty()) ons->set_save_dir(save_dir);  // R9: 通用 store 保存目录（显式；不写游戏目录）
    if (ty && !save_dir.empty()) ty->set_save_dir(save_dir);    // R10-13: Tyrano 存档/设置（同一通用 store）
    std::string err;
    auto t0 = std::chrono::steady_clock::now();
    if (!engine->start(src, &err)) {
        std::printf("STARTUP FAIL: %s\n", err.c_str());
        if (ons) std::printf("%s", ons->log_text().c_str());
        if (ty) std::printf("%s", ty->log_text().c_str());
        return 1;
    }
    auto t1 = std::chrono::steady_clock::now();
    std::printf("STARTUP OK %s\n", (ons ? ons->status_text() : ty->status_text()).c_str());
    if (auto_click) { if (ons) ons->set_auto_click(true); else ty->set_auto_click(true); }
    Frame f;
    AudioChunk audio;
    std::set<uint64_t> hashes;
    double best_ratio = 0.0;
    int distinct = 0, ran = 0;
    std::string last_text;
    for (ran = 0; ran < frames; ++ran) {
        for (const auto& c : clicks)
            if (c.frame == ran) {
                engine->set_pointer(c.x, c.y);
                engine->input(0, true);
                engine->input(0, false);
            }
        for (const auto& k : keys)
            if (k.frame == ran) engine->input(k.action, k.down);
        bool ok = engine->step(f, audio);
        for (const auto& s : shots)
            if (s.frame == ran && ok) { Frame sf = scale_frame_maxw(f, maxw); if (!write_png(s.path, sf)) std::printf("[warn] shot write failed f=%d %s\n", ran, s.path.c_str()); }
        if (!ok) {
            if (ons ? ons->exited() : ty->exited()) break;
            std::printf("STEP FAIL at frame %d: %s\n", ran, engine->last_error().c_str());
            if (ons) std::printf("%s", ons->log_text().c_str());
            if (ty) std::printf("%s", ty->log_text().c_str());
            return 1;
        }
        double ratio = frame_nonblack_ratio(f);
        if (ratio > best_ratio) best_ratio = ratio;
        if (hashes.insert(fnv1a(f.rgba.data(), f.rgba.size())).second) ++distinct;
        if (trace > 0 && ran % trace == 0) {
            if (ons) {
                std::string t = clean_line(ons->page_text());
                std::printf("[trace] f=%d %dx%d distinct=%d texts=%d page=\"%s\"\n", ran, f.width, f.height, distinct,
                            ons->stats().texts, trunc_utf8(t, 120).c_str());
            } else {
                std::printf("[trace] f=%d %dx%d distinct=%d text=\"%s\"\n", ran, f.width, f.height, distinct,
                            trunc_utf8(clean_line(ty->status_text()), 120).c_str());
            }
        }
    }
    auto t2 = std::chrono::steady_clock::now();
    const bool exited = ons ? ons->exited() : ty->exited();
    std::printf("frames=%d size=%dx%d exited=%d distinct=%d max_nonblack=%.3f start_ms=%.0f run_ms=%.0f\n", ran,
                f.width, f.height, (int)exited, distinct, best_ratio,
                std::chrono::duration<double, std::milli>(t1 - t0).count(),
                std::chrono::duration<double, std::milli>(t2 - t1).count());
    if (ons) {
        const auto& st = ons->stats();
        std::printf("stats: lines=%d labels=%d cmds=%d images=%d failed=%d unsupported=%d videos=%d musics=%d texts=%d enc=%s script=%s title=%s\n",
                    st.lines, st.labels, st.commands, st.images_loaded, st.images_failed, st.unsupported,
                    st.videos, st.musics_played, st.texts, st.encoding.c_str(), st.script_name.c_str(), st.title.c_str());
    }
    if (ty) {
        auto& st = ty->stats();
        std::printf("stats: tokens=%d tags=%d labels=%d images=%d failed=%d unsupported=%d title=%s first=%s\n",
                    st.lines, st.tags, st.labels, st.images_loaded, st.images_failed, st.unsupported,
                    st.title.c_str(), st.first_script.c_str());
    }
    if (!out.empty() && ran > 0) {
        Frame sf = scale_frame_maxw(f, maxw);
        if (!write_png(out, sf)) { std::printf("write png failed: %s\n", out.c_str()); return 1; }
    }
    if (ons) std::printf("%s", ons->log_text().c_str());
    if (ty) std::printf("%s", ty->log_text().c_str());
    return 0;
}

// ---------------- Artemis ----------------
static int run_artemis(const std::string& dir, int frames, const std::string& out,
                       const std::vector<ClickEv>& clicks, const std::vector<KeyEv>& keys,
                       const std::vector<ShotEv>& shots, bool auto_click, int maxw, int trace) {
    auto engine = EngineRegistry::instance().create("artemis");
    if (!engine) { std::printf("no artemis engine registered\n"); return 1; }
    auto* ar = dynamic_cast<ArtemisEngine*>(engine.get());
    auto src = make_dir_source(dir);
    int score = engine->probe(src);
    std::printf("engine=artemis probe=%d\n", score);
    ar->set_glyph_raster(make_unicode_glyph_raster());
    std::string err;
    auto t0 = std::chrono::steady_clock::now();
    if (!engine->start(src, &err)) {
        std::printf("STARTUP FAIL: %s\n", err.c_str());
        std::printf("%s", ar->log_text().c_str());
        return 1;
    }
    auto t1 = std::chrono::steady_clock::now();
    std::printf("STARTUP OK %s\n", ar->status_text().c_str());
    if (auto_click) ar->set_auto_click(true);
    Frame f;
    AudioChunk audio;
    std::set<uint64_t> hashes;
    double best_ratio = 0.0;
    int distinct = 0, ran = 0;
    std::string last_text;
    int text_changes = 0;
    long long pcm_total = 0, pcm_nonzero = 0, pcm_chunks = 0;
    int pcm_maxabs = 0;
    for (ran = 0; ran < frames; ++ran) {
        for (const auto& c : clicks)
            if (c.frame == ran) {
                engine->set_pointer(c.x, c.y);
                engine->input(0, true);
                engine->input(0, false);
            }
        for (const auto& k : keys)
            if (k.frame == ran) engine->input(k.action, k.down);
        bool ok = engine->step(f, audio);
        if (!audio.pcm.empty()) {
            ++pcm_chunks;
            pcm_total += (long long)audio.pcm.size();
            for (int16_t smp : audio.pcm) {
                int a = smp < 0 ? -smp : smp;
                if (a) { ++pcm_nonzero; if (a > pcm_maxabs) pcm_maxabs = a; }
            }
        }
        for (const auto& s : shots)
            if (s.frame == ran && ok) { Frame sf = scale_frame_maxw(f, maxw); if (!write_png(s.path, sf)) std::printf("[warn] shot write failed f=%d %s\n", ran, s.path.c_str()); }
        if (!ok) {
            if (ar->exited()) break;
            std::printf("STEP FAIL at frame %d: %s\n", ran, engine->last_error().c_str());
            std::printf("%s", ar->log_text().c_str());
            return 1;
        }
        if (ar->current_text() != last_text) {
            last_text = ar->current_text();
            ++text_changes;
            std::printf("[text] f=%d #%d \"%s\"\n", ran, text_changes, clean_line(last_text).substr(0, 160).c_str());
        }
        double ratio = frame_nonblack_ratio(f);
        if (ratio > best_ratio) best_ratio = ratio;
        if (hashes.insert(fnv1a(f.rgba.data(), f.rgba.size())).second) ++distinct;
        if (trace > 0 && ran % trace == 0) {
            std::printf("[trace] f=%d %dx%d distinct=%d text_changes=%d pc=%zu\n", ran, f.width, f.height, distinct,
                        text_changes, ar->pc());
        }
    }
    auto t2 = std::chrono::steady_clock::now();
    const auto& st = ar->stats();
    std::printf("frames=%d size=%dx%d exited=%d distinct=%d max_nonblack=%.3f text_changes=%d start_ms=%.0f run_ms=%.0f\n",
                ran, f.width, f.height, (int)ar->exited(), distinct, best_ratio, text_changes,
                std::chrono::duration<double, std::milli>(t1 - t0).count(),
                std::chrono::duration<double, std::milli>(t2 - t1).count());
    std::printf("stats: cmds=%d texts=%d images=%d failed=%d unsupported=%d faces=%d mwfaces=%d waits=%d audios=%d scripts=%d selects=%d events=%d title=%s script=%s\n",
                st.commands, st.texts, st.images_loaded, st.images_failed, st.unsupported,
                st.faces, st.mw_faces, st.waits, st.audios, st.scripts, st.selects, st.events,
                st.title.c_str(), st.script.c_str());
    std::printf("audio: chunks=%lld samples=%lld nonzero=%lld max_abs=%d\n", pcm_chunks, pcm_total, pcm_nonzero, pcm_maxabs);
    if (!out.empty() && ran > 0) {
        Frame sf = scale_frame_maxw(f, maxw);
        if (!write_png(out, sf)) { std::printf("write png failed: %s\n", out.c_str()); return 1; }
    }
    std::printf("%s", ar->log_text().c_str());
    return 0;
}

// ---------------- CMVS ----------------
struct HoldEv { int frame, x, y, hold; };
static int run_cmvs(const std::string& dir, int frames, const std::string& out,
                    const std::vector<ClickEv>& clicks, const std::vector<KeyEv>& keys,
                    const std::vector<ShotEv>& shots, bool auto_click, int maxw,
                    const std::string& story, bool seed, int text_tail,
                    const std::vector<HoldEv>& holds, bool no_cn, const std::string& save_dir) {
    GameSource src = make_dir_source(dir);
    auto eng = EngineRegistry::instance().create("cmvs");
    if (!eng) { std::printf("no cmvs engine registered\n"); return 1; }
    auto* cmvs = static_cast<CmvsEngine*>(eng.get());
    int score = cmvs->probe(src);
    std::printf("engine=cmvs probe=%d story_override=%s\n", score, story.empty() ? "(none)" : story.c_str());
    if (!story.empty()) cmvs->set_story_override(story, seed);
    if (no_cn) cmvs->set_cn_patch(false);
    long long glyph_calls = 0, glyph_ok = 0;
    {
        GlyphRaster base = make_glyph_raster();
        cmvs->set_glyph_raster([&glyph_calls, &glyph_ok, base](uint32_t code, int size, GlyphBitmap& out) -> bool {
            ++glyph_calls;
            if (!base) return false;
            bool r = base(code, size, out);
            if (r) ++glyph_ok;
            return r;
        });
    }
    std::string err;
    auto t0 = std::chrono::steady_clock::now();
    if (!cmvs->start(src, &err)) {
        std::printf("STARTUP FAIL: %s\n", err.c_str());
        return 1;
    }
    auto t1 = std::chrono::steady_clock::now();
    std::printf("STARTUP OK cmvs\n");
    if (!cmvs->cn_map_note().empty()) std::printf("[cmvs] %s\n", cmvs->cn_map_note().c_str());
    Ps2aVm* vm = cmvs->vm();
    if (!vm) { std::printf("no vm\n"); return 1; }
    vm->auto_click = auto_click;
    if (!save_dir.empty()) {
        // 存档重定向到证据目录（不写游戏目录）：<savedir>/cmvs
        std::string sd = save_dir;  // 调用方给每个游戏独立的目录（避免 system.dat 串用）
#ifdef _WIN32
        CreateDirectoryA(save_dir.c_str(), nullptr);
        CreateDirectoryA(sd.c_str(), nullptr);
#else
        mkdir(save_dir.c_str(), 0755);
        mkdir(sd.c_str(), 0755);
#endif
        vm->save_dir = sd;
        std::printf("savedir=%s\n", sd.c_str());
    }
    if (const char* di = std::getenv("VG_DUMP_IMGS")) {
        // 调试：把指定图像解码后写成 PNG（VG_DUMP_IMG_DIR 指定输出目录；逗号分隔名字）
        const char* dd = std::getenv("VG_DUMP_IMG_DIR");
        std::string dirp = dd ? dd : ".";
        std::string list = di;
        size_t p = 0;
        while (p <= list.size()) {
            size_t q = list.find(',', p);
            std::string nm = list.substr(p, q == std::string::npos ? std::string::npos : q - p);
            if (!nm.empty()) {
                const Image* im = cmvs->fetch_image(nm);
                if (im && im->width > 0 && im->height > 0) {
                    Frame df;
                    df.width = im->width;
                    df.height = im->height;
                    df.rgba.assign((size_t)df.width * df.height * 4, 255);
                    for (size_t i = 0; i < (size_t)df.width * df.height; ++i) {
                        const uint8_t* s = im->bgra.data() + i * 4;
                        uint8_t* d = df.rgba.data() + i * 4;
                        d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = 255;
                    }
                    std::string fn = dirp + "/" + nm;
                    for (auto& c : fn) if (c == '\\' || c == ':' || c == '/') c = '_';
                    fn += ".png";
                    bool w = write_png(fn, df);
                    std::printf("[dump-img] %s %dx%d -> %s %s\n", nm.c_str(), im->width, im->height, fn.c_str(), w ? "ok" : "FAIL");
                } else {
                    std::printf("[dump-img] %s missing\n", nm.c_str());
                }
            }
            if (q == std::string::npos) break;
            p = q + 1;
        }
    }
    Frame f;
    AudioChunk audio;
    std::set<uint64_t> hashes;
    double best_ratio = 0.0;
    int distinct = 0, ran = 0;
    size_t text_seen = 0;
    size_t pcm_total = 0, pcm_nonzero = 0;
    // 存档往返测试状态（--savetest=F:SLOT[:GAP]）
    bool savetest_active = false;
    int save_frame = -1, save_slot_id = 0, save_gap = 240;
    std::string saved_state;
    uint64_t saved_hash = 0;
    uint32_t saved_pc = 0;
    int saved_slot = 0;
    size_t saved_texts = 0;
    if (const char* svt = std::getenv("VG_CMVS_SAVETEST")) {
        int f = 0, sl = 0, gp = 240;
        int nn = std::sscanf(svt, "%d:%d:%d", &f, &sl, &gp);
        if (nn >= 2) {
            savetest_active = true;
            save_frame = f;
            save_slot_id = sl;
            if (nn >= 3 && gp > 0) save_gap = gp;
        }
    }
    for (ran = 0; ran < frames; ++ran) {
        set_vg_debug_frame(ran);  // 让 VM 的调试日志（VG_TRACE_CHOICE 等）带帧号
        if (!auto_click) vm->auto_click = auto_click;
        for (const auto& c : clicks)
            if (c.frame == ran) {
                eng->set_pointer(c.x, c.y);  // 走 IEngine::set_pointer（玩家同路径；CVNS 会按 800x600 换算）
                eng->input(0, true);
                eng->input(0, false);
            }
        for (const auto& k : keys)
            if (k.frame == ran) eng->input(k.action, k.down);
        for (const auto& h : holds) {
            if (h.frame == ran) { eng->set_pointer(h.x, h.y); eng->input(0, true); }
            if (ran == h.frame + std::max(1, h.hold)) eng->input(0, false);
        }
        bool ok = eng->step(f, audio);
        for (const auto& s : shots)
            if (s.frame == ran && ok) { Frame sf = scale_frame_maxw(f, maxw); if (!write_png(s.path, sf)) std::printf("[warn] shot write failed f=%d %s\n", ran, s.path.c_str()); }
        if (!ok) {
            if (cmvs->exited()) break;
            std::printf("STEP FAIL at frame %d: %s\n", ran, eng->last_error().c_str());
            return 1;
        }
        if (vm->text_log.size() > text_seen) {
            for (size_t i = text_seen; i < vm->text_log.size(); ++i)
                std::printf("[text] f=%d win=%d \"%s\"\n", ran, vm->text_log[i].first,
                            trunc_utf8(clean_line(vm->text_log[i].second), 160).c_str());
            text_seen = vm->text_log.size();
        }
        pcm_total += audio.pcm.size();
        for (int16_t s : audio.pcm) if (s) ++pcm_nonzero;
        if (std::getenv("VG_DBG_BTNS")) {
            // 调试：选择支/按钮组状态追踪
            static std::string last_btn_sig;
            std::string sig;
            for (int gi = 0; gi < 6; ++gi) {
                const auto& g = vm->button_groups[gi];
                if (!g.exists || g.buttons.empty()) continue;
                char b[64];
                std::snprintf(b, sizeof(b), "g%d[obj=%d cur=%d n=%zu]:", gi, g.object, g.current, g.buttons.size());
                sig += b;
                for (const auto& bt : g.buttons) {
                    std::snprintf(b, sizeof(b), " id=%u%s(%d,%d,%d,%d)", bt.id, bt.enabled ? "" : "x", bt.rect[0], bt.rect[1],
                                  bt.rect[2], bt.rect[3]);
                    sig += b;
                }
                sig += ";";
            }
            if (sig != last_btn_sig) {
                last_btn_sig = sig;
                if (!sig.empty()) std::printf("[btns] f=%d %s\n", ran, sig.c_str());
            }
        }
        if (savetest_active) {
            // 存档往返测试：SAVE_F 帧写档；SAVE_F+GAP 帧前的状态哈希对比 → 读档 → 比较恢复后的状态哈希
            if (ran == save_frame) {
                saved_state = vm->serialize_vm_state();
                saved_hash = fnv1a((const uint8_t*)saved_state.data(), saved_state.size());
                saved_pc = vm->pc;
                saved_slot = vm->slot;
                saved_texts = vm->text_log.size();
                vm->captured_snapshot.clear();  // 直接 API 写档：用当前 VM 状态（脚本流程里由 0x2b2 预捕获）
                if (std::getenv("VG_DBG_CB")) {
                    std::printf("[cb] f=%d SAVE n=%zu enabled=%d susp=%d:", ran, vm->callbacks.size(), (int)vm->callbacks_enabled, (int)vm->callbacks_suspended);
                    for (const auto& kv : vm->callbacks) std::printf(" %u{s=%d,t=%#x,en=%d,p=%u,%u,%u}", kv.first, kv.second.slot, kv.second.target, (int)kv.second.enabled, kv.second.params[0], kv.second.params[1], kv.second.params[2]);
                    std::printf("\n");
                }
                bool wok = vm->write_save_slot(save_slot_id);
                uint64_t fsz = 0;
                std::string fpath = vm->save_dir + "/save" + (save_slot_id < 10 ? "00" : save_slot_id < 100 ? "0" : "") +
                                    std::to_string(save_slot_id) + ".dat";
                std::vector<uint8_t> fb;
                if (read_file_utf8(fpath, fb)) fsz = fb.size();
                std::printf("[savetest] f=%d SAVE slot=%d ok=%d file=%s bytes=%llu state_bytes=%zu hash=%016llx pc=%#x slot=%d texts=%zu\n",
                            ran, save_slot_id, (int)wok, fpath.c_str(), (unsigned long long)fsz, saved_state.size(),
                            (unsigned long long)saved_hash, saved_pc, saved_slot, saved_texts);
            } else if (ran == save_frame + save_gap) {
                std::string cur_state = vm->serialize_vm_state();
                uint64_t cur_hash = fnv1a((const uint8_t*)cur_state.data(), cur_state.size());
                if (std::getenv("VG_DBG_CB")) {
                    std::printf("[cb] f=%d PRELOAD n=%zu enabled=%d susp=%d:", ran, vm->callbacks.size(), (int)vm->callbacks_enabled, (int)vm->callbacks_suspended);
                    for (const auto& kv : vm->callbacks) std::printf(" %u{s=%d,t=%#x,en=%d,p=%u,%u,%u}", kv.first, kv.second.slot, kv.second.target, (int)kv.second.enabled, kv.second.params[0], kv.second.params[1], kv.second.params[2]);
                    std::printf("\n");
                }
                bool lok = vm->load_save_slot(save_slot_id);
                vm->snapshot_loaded = false;  // 非 0x2b5 路径调用：清掉给 run_system 的一次性标记
                if (std::getenv("VG_DBG_CB")) {
                    std::printf("[cb] f=%d POSTLOAD n=%zu enabled=%d susp=%d:", ran, vm->callbacks.size(), (int)vm->callbacks_enabled, (int)vm->callbacks_suspended);
                    for (const auto& kv : vm->callbacks) std::printf(" %u{s=%d,t=%#x,en=%d,p=%u,%u,%u}", kv.first, kv.second.slot, kv.second.target, (int)kv.second.enabled, kv.second.params[0], kv.second.params[1], kv.second.params[2]);
                    std::printf("\n");
                }
                std::string after = vm->serialize_vm_state();
                uint64_t after_hash = fnv1a((const uint8_t*)after.data(), after.size());
                if (std::getenv("VG_DBG_CB")) {
                    // 调试：落盘往返前后的序列化状态，便于逐字节定位 first_diff
                    std::string p1 = vm->save_dir + "/roundtrip_saved.bin", p2 = vm->save_dir + "/roundtrip_after.bin";
                    write_file_utf8(p1, (const uint8_t*)saved_state.data(), saved_state.size());
                    write_file_utf8(p2, (const uint8_t*)after.data(), after.size());
                }
                size_t doff = std::string::npos;
                for (size_t k = 0; k < std::min(saved_state.size(), after.size()); ++k)
                    if (saved_state[k] != after[k]) { doff = k; break; }
                std::printf("[savetest] f=%d before-load state hash=%016llx pc=%#x slot=%d texts=%zu | LOAD ok=%d | after: hash=%016llx pc=%#x slot=%d texts=%zu state_equal=%d text_equal=%d pc_equal=%d saved_bytes=%zu after_bytes=%zu first_diff=%zd\n",
                            ran, (unsigned long long)cur_hash, vm->pc, vm->slot, vm->text_log.size(), (int)lok,
                            (unsigned long long)after_hash, vm->pc, vm->slot, vm->text_log.size(),
                            (int)(after_hash == saved_hash), (int)(vm->text_log.size() == saved_texts), (int)(vm->pc == saved_pc),
                            saved_state.size(), after.size(), doff == std::string::npos ? (ssize_t)-1 : (ssize_t)doff);
            }
        }
        if (std::getenv("VG_DBG_TEXTS")) {
            // 调试：文本对象变化追踪（每帧对比签名，变化即打印）
            static std::vector<std::string> last_sig;
            bool first = last_sig.empty();
            if (first) last_sig.assign(12, std::string());
            for (int ti = 0; ti < 12; ++ti) {
                const TextObject& t = vm->texts[ti];
                uint64_t h = 1469598103934665603ULL;
                for (unsigned char c : t.raw) { h ^= c; h *= 1099511628211ULL; }
                uint64_t hc = 1469598103934665603ULL;
                for (unsigned char c : t.content) { hc ^= c; hc *= 1099511628211ULL; }
                char sig[256];
                std::snprintf(sig, sizeof(sig), "ex=%d vis=%d raw=%zu/%llx content=%zu/%llx runs=%zu glyphs=%zu pos=%d,%d area=%d,%d,%d,%d cur=%d,%d pen=%d,%d size=%d cn=%d",
                              (int)t.exists, (int)t.visible, t.raw.size(), (unsigned long long)h, t.content.size(), (unsigned long long)hc,
                              t.runs.size(), t.glyphs.size(), t.position[0], t.position[1], t.area[0], t.area[1], t.area[2], t.area[3],
                              t.cursor[0], t.cursor[1], t.pen[0], t.pen[1], t.glyph_size, (int)t.cn);
                if (last_sig[ti] != sig) {
                    last_sig[ti] = sig;
                    if (t.exists || !first) std::printf("[texts-chg] f=%d ti=%d %s\n", ran, ti, sig);
                }
            }
        }
        double ratio = frame_nonblack_ratio(f);
        if (ratio > best_ratio) best_ratio = ratio;
        if (hashes.insert(fnv1a(f.rgba.data(), f.rgba.size())).second) ++distinct;
    }
    auto t2 = std::chrono::steady_clock::now();
    std::printf("frames=%d size=%dx%d exited=%d distinct=%d max_nonblack=%.3f texts=%zu pcm=%zu nonzero=%zu start_ms=%.0f run_ms=%.0f\n",
                ran, f.width, f.height, (int)cmvs->exited(), distinct, best_ratio, vm->text_log.size(),
                pcm_total, pcm_nonzero,
                std::chrono::duration<double, std::milli>(t1 - t0).count(),
                std::chrono::duration<double, std::milli>(t2 - t1).count());
    std::printf("vm: pc=%#x slot=%d waiting=%d img=%s\n", vm->pc, vm->slot, (int)vm->waiting,
                vm->img() ? vm->img()->name.c_str() : "-");
    {
        const auto& ps = cmvs->patch_stats();
        std::printf("patch: script mai=%d pkp=%d longinus=%d base=%d | img mai=%d pkp=%d longinus=%d base=%d\n",
                    ps.script_mai, ps.script_pkp, ps.script_longinus, ps.script_base,
                    ps.img_mai, ps.img_pkp, ps.img_longinus, ps.img_base);
    }
    if (std::getenv("VG_DBG_TEXTS")) std::printf("[glyph] calls=%lld ok=%lld\n", glyph_calls, glyph_ok);
    if (std::getenv("VG_DUMP_RING")) ps2a_dump_ring(stderr);
    if (text_tail > 0) {
        std::printf("---- text_log tail (last %d of %zu) ----\n", text_tail, vm->text_log.size());
        size_t start = vm->text_log.size() > (size_t)text_tail ? vm->text_log.size() - (size_t)text_tail : 0;
        for (size_t i = start; i < vm->text_log.size(); ++i)
            std::printf("  [%zu] win=%d \"%s\"\n", i, vm->text_log[i].first, clean_line(vm->text_log[i].second).c_str());
    }
    if (!out.empty() && ran > 0) {
        Frame sf = scale_frame_maxw(f, maxw);
        if (!write_png(out, sf)) { std::printf("write png failed: %s\n", out.c_str()); return 1; }
    }
    return 0;
}

static int run_cli(int argc, char** argv) {
    if (argc < 3) {
        std::cerr << "usage: harness_existing probe <dir>\n"
                     "       harness_existing ons-run|tyrano-run|artemis-run|cmvs-run <dir> [options]\n";
        return 2;
    }
    std::string cmd = argv[1];
    std::string dir = argv[2];
    if (cmd == "probe") return cmd_probe(dir);
    int frames = 60;
    std::string out;
    std::vector<ClickEv> clicks;
    std::vector<KeyEv> keys;
    std::vector<ShotEv> shots;
    std::vector<HoldEv> holds;
    bool auto_click = false, seed = false, no_cn = false;
    int maxw = 0, trace = 0, text_tail = 0;
    std::string story, save_dir;
    for (int i = 3; i < argc; ++i) {
        std::string a = argv[i];
        if (a.rfind("--frames=", 0) == 0) frames = std::atoi(a.c_str() + 9);
        else if (a.rfind("--out=", 0) == 0) out = a.substr(6);
        else if (a.rfind("--click=", 0) == 0) {
            int fr = 0, x = 0, y = 0;
            if (std::sscanf(a.c_str() + 8, "%d:%d:%d", &fr, &x, &y) == 3) clicks.push_back({fr, x, y});
        } else if (a.rfind("--hold=", 0) == 0) {
            int fr = 0, x = 0, y = 0, hd = 2;
            int nn = std::sscanf(a.c_str() + 7, "%d:%d:%d:%d", &fr, &x, &y, &hd);
            if (nn >= 3) holds.push_back({fr, x, y, hd});
        } else if (a.rfind("--key=", 0) == 0) {
            int fr = 0, act = 0;
            if (std::sscanf(a.c_str() + 6, "%d:%d", &fr, &act) == 2) { keys.push_back({fr, act, true}); keys.push_back({fr, act, false}); }
        } else if (a.rfind("--shot=", 0) == 0) {
            std::string rest = a.substr(7);
            size_t c = rest.find(':');
            if (c != std::string::npos) shots.push_back({std::atoi(rest.substr(0, c).c_str()), rest.substr(c + 1)});
        } else if (a == "--auto") auto_click = true;
        else if (a.rfind("--maxw=", 0) == 0) maxw = std::atoi(a.c_str() + 7);
        else if (a.rfind("--trace=", 0) == 0) trace = std::atoi(a.c_str() + 8);
        else if (a.rfind("--story=", 0) == 0) story = a.substr(8);
        else if (a.rfind("--savedir=", 0) == 0) save_dir = a.substr(10);
        else if (a == "--seed-slots") seed = true;
        else if (a == "--no-cn") no_cn = true;
        else if (a.rfind("--savetest=", 0) == 0) {
#ifdef _WIN32
            _putenv_s("VG_CMVS_SAVETEST", a.substr(11).c_str());
#else
            setenv("VG_CMVS_SAVETEST", a.substr(11).c_str(), 1);
#endif
        }
        else if (a.rfind("--text-tail=", 0) == 0) text_tail = std::atoi(a.c_str() + 12);
    }
    if (!save_dir.empty()) {
#ifdef _WIN32
        _putenv_s("VGEMU_SAVEDIR", save_dir.c_str());
#else
        setenv("VGEMU_SAVEDIR", save_dir.c_str(), 1);
#endif
    }
    if (cmd == "ons-run") return run_shell("ons", dir, frames, out, clicks, keys, shots, auto_click, maxw, trace, save_dir);
    if (cmd == "tyrano-run") return run_shell("tyrano", dir, frames, out, clicks, keys, shots, auto_click, maxw, trace, save_dir);
    if (cmd == "artemis-run") return run_artemis(dir, frames, out, clicks, keys, shots, auto_click, maxw, trace);
    if (cmd == "cmvs-run") return run_cmvs(dir, frames, out, clicks, keys, shots, auto_click, maxw, story, seed, text_tail, holds, no_cn, save_dir);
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
        if (WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, s.data(), n, nullptr, nullptr) != n) return 2;
        s.resize((size_t)n - 1);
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
