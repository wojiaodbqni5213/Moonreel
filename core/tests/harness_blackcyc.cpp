// Standalone Black Cyc harness (read-only, game_config aware).
// Usage: harness_blackcyc.exe <game_dir> [--frames N] [--shots f1,f2] [--dump-prefix P]
//        [--out-dir DIR] [--click-at F] [--selftest] [--quiet-log]
#include "vgemu/blackcyc_engine.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "vgemu/engine.h"
#include "vgemu/fsutil.h"

namespace {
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
        z.insert(z.end(), raw.begin() + (ptrdiff_t)pos, raw.begin() + (ptrdiff_t)(pos + n));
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
uint32_t frame_hash(const vgemu::Frame& f) {
    uint32_t h = 2166136261u;
    for (uint8_t c : f.rgba) { h ^= c; h *= 16777619u; }
    return h;
}

vgemu::SoftGlyphRaster make_glyph_raster() {
#ifdef _WIN32
    const wchar_t* faces[] = {L"Microsoft YaHei", L"SimHei", L"MS Gothic", L"SimSun"};
    struct Gdi { HDC dc; HBITMAP bmp; HFONT font; HGDIOBJ oldbmp, oldfont; } ;
    return [faces](uint32_t cp, int size, vgemu::SoftGlyph& out) -> bool {
        if (cp == 0 || cp > 0xFFFF || size <= 0) return false;
        static HDC s_dc = CreateCompatibleDC(nullptr);
        if (!s_dc) return false;
        static HFONT s_font = nullptr; static int s_sz = -1;
        if (!s_font || s_sz != size) {
            if (s_font) DeleteObject(s_font);
            s_font = CreateFontW(-size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS,
                                 CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, faces[0]);
            s_sz = size;
        }
        BITMAPINFO bi = {};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = size + 8; bi.bmiHeader.biHeight = -(size + 8);
        bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        static void* s_bits = nullptr;
        static HDC s_mem = CreateCompatibleDC(s_dc);
        static HBITMAP s_bmp = nullptr; static int s_w = 0, s_h = 0;
        if (s_w != size + 8 || s_h != size + 8 || !s_bmp) {
            if (s_bmp) DeleteObject(s_bmp);  // deselected after each TextOut below
            s_bmp = CreateDIBSection(s_mem, &bi, DIB_RGB_COLORS, &s_bits, nullptr, 0);
            if (!s_bmp || !s_bits) return false;
            s_w = size + 8; s_h = size + 8;
        }
        void* bits = s_bits;
        HGDIOBJ ob = SelectObject(s_mem, s_bmp);
        HFONT of = (HFONT)SelectObject(s_mem, s_font);
        RECT rc = {0, 0, size + 8, size + 8};
        HBRUSH black = (HBRUSH)GetStockObject(BLACK_BRUSH);
        FillRect(s_mem, &rc, black);
        SetBkMode(s_mem, TRANSPARENT);
        SetTextColor(s_mem, RGB(255, 255, 255));
        wchar_t wc = (wchar_t)cp; TextOutW(s_mem, 0, 0, &wc, 1);
        GdiFlush();
        out.width = size; out.height = size;
        out.alpha.assign((size_t)size * size, 0);
        const uint8_t* px = (const uint8_t*)bits;
        for (int y = 0; y < size; ++y)
            for (int x = 0; x < size; ++x)
                out.alpha[(size_t)y * size + x] = px[((size_t)y * (size + 8) + x) * 4];
        SelectObject(s_mem, of); SelectObject(s_mem, ob);
        return true;
    };
#else
    return vgemu::SoftGlyphRaster();
#endif
}
}  // namespace

int run_cli(int argc, char** argv) {
    using namespace vgemu;
    std::string root, out_dir, prefix = "shot";
    int frames = 30, click_at = -1;
    bool selftest = false, quiet = false;
    std::vector<int> shot_frames;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string(); };
        if (a == "--frames") frames = atoi(next().c_str());
        else if (a == "--shots") { std::string s = next(); size_t p = 0; while (p < s.size()) { size_t q = s.find(',', p); if (q == std::string::npos) q = s.size(); shot_frames.push_back(atoi(s.substr(p, q - p).c_str())); p = q + 1; } }
        else if (a == "--click-at") click_at = atoi(next().c_str());
        else if (a == "--dump-prefix") prefix = next();
        else if (a == "--out-dir") out_dir = next();
        else if (a == "--selftest") selftest = true;
        else if (a == "--quiet-log") quiet = true;
        else if (root.empty() && !a.empty() && a[0] != '-') root = a;
    }
    if (root.empty()) { std::printf("usage: harness_blackcyc <game_dir> [--frames N] ...\n"); return 2; }
    if (!out_dir.empty()) vgemu::ensure_dir_utf8(out_dir);
    BlackCycEngine eng;
    eng.set_glyph_raster(make_glyph_raster());
    GameSource src = make_dir_source(root);
    int probe = eng.probe(src);
    std::printf("PROBE=%d\n", probe);
    std::string err;
    if (!eng.start(src, &err)) { std::printf("START_FAIL %s\n", err.c_str()); return 1; }
    std::printf("START_OK title=[%s] company=[%s]\n", eng.title_text().c_str(), eng.stats().company.c_str());
    const BlackCycStats& st = eng.stats();
    std::printf("STATS xtx_files=%d xtx_lines=%d gpk_packs=%d gpk_entries=%d dwq_decoded=%d dwq_failed=%d vpk_packs=%d vpk_entries=%d vaw_ogg=%d vaw_failed=%d\n",
                st.xtx_files, st.xtx_lines, st.gpk_packs, st.gpk_entries, st.dwq_decoded, st.dwq_failed, st.vpk_packs, st.vpk_entries, st.vaw_ogg_decoded, st.vaw_failed);
    std::printf("TITLE bg=[%s] %dx%d buttons=%d/%d bgm=[%s] rate=%d ch=%d frames=%d peak=%d\n", st.title_bg_name.c_str(), st.title_bg_w, st.title_bg_h,
                st.title_buttons_loaded, st.title_buttons_wanted, st.bgm_name.c_str(), st.title_bgm_rate, st.title_bgm_channels, st.title_bgm_samples, st.title_bgm_peak);
    if (!quiet) std::printf("%s\n", eng.log_text().c_str());
    std::printf("R10 spt_files=%d spt_bytes=%llu story_lines=%d story_chars=%llu story_src=%s\n", st.spt_files_decoded, (unsigned long long)st.spt_bytes_decoded, st.story_lines, (unsigned long long)st.story_chars, st.story_source.c_str());
    { const auto& sl = eng.story_lines(); for (size_t i = 0; i < sl.size() && i < 6; ++i) std::printf("STORY [%s]\n", sl[i].c_str()); }
    if (!selftest && !quiet) std::printf("%s", eng.debug_index_report().c_str());

    if (selftest) {
        int pass = 0, fail = 0;
        auto check = [&](bool ok, const char* what) { if (ok) ++pass; else { ++fail; std::printf("FAIL %s\n", what); } };
        check(probe >= 95, "probe 100");
        check(st.title_bg_w > 0 && st.title_bg_h > 0, "title background decoded");
        check(st.title_buttons_wanted >= 3 && st.title_buttons_loaded == st.title_buttons_wanted, "title buttons decoded");
        check(st.gpk_entries > 100 && st.gpk_packs >= 2, "gpk packs indexed");
        check(st.title_bgm_rate > 0 && st.title_bgm_samples > 1000 && st.title_bgm_peak > 0, "title bgm ogg decoded");
        std::vector<uint8_t> png;
        bool r = eng.debug_read_gpk_image("dwq/bg0.gpk", st.title_bg_name, png);
        check(r && png.size() > 0x40 && png[0x40] == 0x89 && png[0x41] == 'P', "gpk member is DWQ/PNG");
        std::vector<uint8_t> ogg;
        bool r2 = eng.debug_read_vaw_ogg("cdvaw/aa.vpk", 0, ogg);
        check(r2 && ogg.size() > 1000 && ogg[0] == 'O', "vpk entry is Ogg");
        Frame fr; AudioChunk ac;
        bool got = eng.step(fr, ac);
        check(got && fr.width == 1280 && fr.height == 720, "frame 1280x720");
        bool nonblack = false; for (size_t k = 0; k + 3 < fr.rgba.size(); k += 4) if (fr.rgba[k] + fr.rgba[k + 1] + fr.rgba[k + 2] > 30) { nonblack = true; break; }
        check(nonblack, "frame non-black");
        check(!ac.pcm.empty() && ac.sample_rate > 0, "audio chunk emitted");
        check(st.spt_files_decoded >= 3 && st.spt_bytes_decoded >= 1900000, "spt xorff decoded");
        check(st.story_lines > 1000 && st.story_chars > 50000, "spt story text harvested");
        auto story = eng.story_lines();
        check(story.size() == (size_t)st.story_lines && story.size() >= 10, "story lines available");
        eng.input(13, true); eng.input(13, false);
        check(eng.phase() == 2, "enter story phase");
        Frame fr3; AudioChunk ac3; bool got3 = eng.step(fr3, ac3);
        int bright3 = 0; for (size_t k = 0; k + 3 < fr3.rgba.size(); k += 4) if ((int)fr3.rgba[k] + fr3.rgba[k + 1] + fr3.rgba[k + 2] > 150) ++bright3;
        check(got3 && fr3.width == 1280 && fr3.height == 720 && bright3 > 1500, "story text page rendered");
        eng.input(32, true); eng.input(32, false);
        Frame fr4; AudioChunk ac4; bool got4 = eng.step(fr4, ac4);
        bool page_changed = got4 && !ac4.pcm.empty() && fr4.rgba != fr3.rgba;
        check(page_changed, "space advances story page");
        std::printf("SELFTEST pass=%d fail=%d\n", pass, fail);
        return fail == 0 ? 0 : 1;
    }

    int distinct = 0; uint32_t last_h = 0; int audio_steps = 0; int peak = 0;
    for (int f = 0; f < frames; ++f) {
        if (click_at == f) { eng.input(13, true); eng.input(13, false); }
        Frame fr; AudioChunk ac;
        bool got = eng.step(fr, ac);
        if (!ac.pcm.empty()) { ++audio_steps; for (int16_t s : ac.pcm) peak = std::max(peak, abs((int)s)); }
        if (got) {
            uint32_t h = frame_hash(fr);
            if (h != last_h) { ++distinct; last_h = h; }
            for (int sf : shot_frames) {
                if (sf == f) {
                    std::string path = (out_dir.empty() ? "" : out_dir + "/") + prefix + "_" + std::to_string(f) + ".png";
                    save_rgba_png(path, fr.width, fr.height, fr.rgba.data());
                    std::printf("SHOT %d %s hash=%08x phase=%d\n", f, path.c_str(), h, eng.phase());
                }
            }
        }
    }
    std::printf("FRAMES=%d DISTINCT=%d AUDIO_STEPS=%d AUDIO_PEAK=%d PHASE=%d\n", frames, distinct, audio_steps, peak, eng.phase());
    return 0;
}

#ifdef _WIN32
int wmain(int argc, wchar_t** wargv) {
    std::vector<std::string> args;
    for (int i = 0; i < argc; ++i) {
        int n = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0, nullptr, nullptr);
        std::string s((size_t)n, ' ');
        WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, s.data(), n, nullptr, nullptr);
        s.resize((size_t)n - 1);
        args.push_back(std::move(s));
    }
    std::vector<char*> av;
    for (auto& s : args) av.push_back(s.data());
    return run_cli((int)av.size(), av.data());
}
#endif
#ifndef _WIN32
int main(int argc, char** argv) { return run_cli(argc, argv); }
#else
// ANSI fallback entry (used when linked without -municode; wmain is used otherwise).
int main(int argc, char** argv) {
    // ANSI fallback entry (linked without -municode): convert ACP args to UTF-8.
    std::vector<std::string> args;
    for (int i = 0; i < argc; ++i) {
        int wn = MultiByteToWideChar(CP_ACP, 0, argv[i], -1, nullptr, 0);
        std::wstring w((size_t)(wn > 0 ? wn : 1), wchar_t(0));
        if (wn > 0) MultiByteToWideChar(CP_ACP, 0, argv[i], -1, &w[0], wn);
        int un = WideCharToMultiByte(CP_UTF8, 0, w.data(), -1, nullptr, 0, nullptr, nullptr);
        std::string u((size_t)(un > 0 ? un : 1), char(0));
        if (un > 0) WideCharToMultiByte(CP_UTF8, 0, w.data(), -1, &u[0], un, nullptr, nullptr);
        args.push_back(std::string(u.c_str()));
    }
    std::vector<char*> av;
    for (auto& a : args) av.push_back(a.data());
    return run_cli((int)av.size(), av.data());
}
#endif
