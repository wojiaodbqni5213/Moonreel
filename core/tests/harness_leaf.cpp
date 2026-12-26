// WHITE ALBUM (Leaf/AQUAPLUS) harness: data layer + R12-17 minimal script VM (WA1 MES / WA2 LSCR).
// Usage: harness_leaf.exe <game_dir> [--frames N] [--shots f1,f2] [--dump-prefix P]
//        [--out-dir DIR] [--click-at F] [--click F ...] [--auto] [--savedir DIR]
//        [--save-at F:SLOT] [--load-at F:SLOT] [--script N] [--selftest] [--quiet-log]
//   --click-at F / --click F : press Enter (advance VM dialogue) at frame F (legacy --click-at kept)
//   --auto                   : auto-advance VM dialogue every 24 frames
//   --save-at F:SLOT / --load-at F:SLOT : save/load slot 0..2 at frame F
//   --savedir DIR            : GameStore dir for leaf_slot{0,1,2}.vgsv (omitted = in-memory slots)
//   --script N               : WA2 LSCR script index (default 0 = 1001.txt)
#include "vgemu/leaf_engine.h"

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
void put_be32(std::vector<uint8_t>& out, uint32_t v) { out.push_back((uint8_t)(v >> 24)); out.push_back((uint8_t)(v >> 16)); out.push_back((uint8_t)(v >> 8)); out.push_back((uint8_t)v); }
uint32_t crc32_bytes(const uint8_t* p, size_t n) {
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < n; ++i) { crc ^= p[i]; for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ (0xedb88320u & (uint32_t)(0u - (crc & 1u))); }
    return crc ^ 0xffffffffu;
}
void png_chunk(std::vector<uint8_t>& out, const char type[4], const std::vector<uint8_t>& data) {
    put_be32(out, (uint32_t)data.size()); const size_t begin = out.size(); out.insert(out.end(), type, type + 4); out.insert(out.end(), data.begin(), data.end()); put_be32(out, crc32_bytes(out.data() + begin, out.size() - begin));
}
bool save_rgba_png(const std::string& path, int width, int height, const uint8_t* rgba) {
    if (width <= 0 || height <= 0 || !rgba) return false;
    std::vector<uint8_t> raw; raw.reserve((size_t)height * ((size_t)width * 3 + 1));
    for (int y = 0; y < height; ++y) { raw.push_back(0); for (int x = 0; x < width; ++x) { const uint8_t* px = rgba + ((size_t)y * width + x) * 4; raw.push_back(px[0]); raw.push_back(px[1]); raw.push_back(px[2]); } }
    std::vector<uint8_t> z = {0x78, 0x01}; size_t pos = 0;
    while (pos < raw.size()) { const size_t n = std::min<size_t>(65535, raw.size() - pos); z.push_back(pos + n == raw.size() ? 1 : 0); z.push_back((uint8_t)n); z.push_back((uint8_t)(n >> 8)); z.push_back((uint8_t)~n); z.push_back((uint8_t)(~n >> 8)); z.insert(z.end(), raw.begin() + (ptrdiff_t)pos, raw.begin() + (ptrdiff_t)(pos + n)); pos += n; }
    uint32_t a = 1, b = 0; for (uint8_t c : raw) { a = (a + c) % 65521; b = (b + a) % 65521; } put_be32(z, (b << 16) | a);
    std::vector<uint8_t> out = {0x89, 'P', 'N', 'G', 13, 10, 26, 10}; std::vector<uint8_t> ihdr; put_be32(ihdr, (uint32_t)width); put_be32(ihdr, (uint32_t)height); ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0});
    png_chunk(out, "IHDR", ihdr); png_chunk(out, "IDAT", z); png_chunk(out, "IEND", {}); return vgemu::write_file_utf8(path, out.data(), out.size());
}
uint32_t frame_hash(const vgemu::Frame& f) { uint32_t h = 2166136261u; for (uint8_t c : f.rgba) { h ^= c; h *= 16777619u; } return h; }

vgemu::SoftGlyphRaster make_glyph_raster() {
#ifdef _WIN32
    return [](uint32_t cp, int size, vgemu::SoftGlyph& out) -> bool {
        if (cp == 0 || cp > 0xFFFF || size <= 0) return false;
        static HDC s_dc = CreateCompatibleDC(nullptr);
        static HFONT s_font = nullptr; static int s_sz = -1;
        if (!s_font || s_sz != size) { if (s_font) DeleteObject(s_font); s_font = CreateFontW(-size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei"); s_sz = size; }
        static void* s_bits = nullptr; static HDC s_mem = CreateCompatibleDC(s_dc); static HBITMAP s_bmp = nullptr; static int s_w = 0, s_h = 0;
        BITMAPINFO bi = {}; bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER); bi.bmiHeader.biWidth = size + 8; bi.bmiHeader.biHeight = -(size + 8); bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        if (s_w != size + 8 || !s_bmp) { if (s_bmp) DeleteObject(s_bmp); s_bmp = CreateDIBSection(s_mem, &bi, DIB_RGB_COLORS, &s_bits, nullptr, 0); if (!s_bmp || !s_bits) return false; s_w = size + 8; s_h = size + 8; }
        HGDIOBJ ob = SelectObject(s_mem, s_bmp); HFONT of = (HFONT)SelectObject(s_mem, s_font);
        RECT rc = {0, 0, size + 8, size + 8}; HBRUSH black = (HBRUSH)GetStockObject(BLACK_BRUSH); FillRect(s_mem, &rc, black);
        SetBkMode(s_mem, TRANSPARENT); SetTextColor(s_mem, RGB(255, 255, 255)); wchar_t wc = (wchar_t)cp; TextOutW(s_mem, 0, 0, &wc, 1); GdiFlush();
        out.width = size; out.height = size; out.alpha.assign((size_t)size * size, 0); const uint8_t* px = (const uint8_t*)s_bits;
        for (int y = 0; y < size; ++y) for (int x = 0; x < size; ++x) out.alpha[(size_t)y * size + x] = px[((size_t)y * (size + 8) + x) * 4];
        SelectObject(s_mem, of); SelectObject(s_mem, ob); return true;
    };
#else
    return vgemu::SoftGlyphRaster();
#endif
}
}  // namespace

int run_cli(int argc, char** argv) {
    using namespace vgemu;
    std::string root, out_dir, prefix = "shot", save_dir;
    int frames = 30, click_at = -1, script_sel = -1; bool selftest = false, quiet = false, auto_click = false;
    std::vector<int> shot_frames, click_frames;
    std::vector<std::pair<int, int>> save_at, load_at;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string(); };
        auto pair_fs = [](const std::string& s, int& f, int& sl) { return std::sscanf(s.c_str(), "%d:%d", &f, &sl) == 2; };
        if (a == "--frames") frames = atoi(next().c_str());
        else if (a.rfind("--frames=", 0) == 0) frames = atoi(a.c_str() + 9);
        else if (a == "--shots" || a.rfind("--shots=", 0) == 0) { std::string s = a == "--shots" ? next() : a.substr(8); size_t p = 0; while (p < s.size()) { size_t q = s.find(',', p); if (q == std::string::npos) q = s.size(); shot_frames.push_back(atoi(s.substr(p, q - p).c_str())); p = q + 1; } }
        else if (a == "--click-at") click_at = atoi(next().c_str());
        else if (a == "--click") click_frames.push_back(atoi(next().c_str()));
        else if (a.rfind("--click=", 0) == 0) click_frames.push_back(atoi(a.c_str() + 8));
        else if (a == "--auto") auto_click = true;
        else if (a == "--savedir") save_dir = next();
        else if (a.rfind("--savedir=", 0) == 0) save_dir = a.substr(10);
        else if (a == "--save-at" || a.rfind("--save-at=", 0) == 0) { int f = 0, sl = 0; if (pair_fs(a == "--save-at" ? next() : a.substr(10), f, sl)) save_at.push_back({f, sl}); }
        else if (a == "--load-at" || a.rfind("--load-at=", 0) == 0) { int f = 0, sl = 0; if (pair_fs(a == "--load-at" ? next() : a.substr(10), f, sl)) load_at.push_back({f, sl}); }
        else if (a == "--script") script_sel = atoi(next().c_str());
        else if (a.rfind("--script=", 0) == 0) script_sel = atoi(a.c_str() + 9);
        else if (a == "--dump-prefix") prefix = next();
        else if (a.rfind("--dump-prefix=", 0) == 0) prefix = a.substr(14);
        else if (a == "--out-dir") out_dir = next();
        else if (a.rfind("--out-dir=", 0) == 0) out_dir = a.substr(10);
        else if (a == "--selftest") selftest = true;
        else if (a == "--quiet-log") quiet = true;
        else if (root.empty() && !a.empty() && a[0] != '-') root = a;
    }
    if (root.empty()) { std::printf("usage: harness_leaf <game_dir> [--frames N] ...\n"); return 2; }
    if (!out_dir.empty()) vgemu::ensure_dir_utf8(out_dir);
    LeafEngine eng; eng.set_glyph_raster(make_glyph_raster());
    if (!save_dir.empty()) eng.set_save_dir(save_dir);
    GameSource src = make_dir_source(root);
    int probe = eng.probe(src);
    std::printf("PROBE=%d\n", probe);
    std::string err;
    if (!eng.start(src, &err)) { std::printf("START_FAIL %s\n", err.c_str()); return 1; }
    if (script_sel >= 0) eng.set_script(script_sel);
    const LeafStats& st = eng.stats();
    std::printf("START_OK mode=[%s] title=[%s] encoding=[%s]\n", st.mode.c_str(), st.title.c_str(), st.encoding.c_str());
    std::printf("STATS containers=%d entries=%d script_entries=%d text_entries=%d text_lines=%d text_chars=%d decode_failed=%d tga=%d audio=%d movies=%d\n",
                st.containers, st.entries, st.script_entries, st.text_entries, st.text_lines, st.text_chars, st.decode_failed, st.tga_headers, st.audio_entries, st.movie_files);
    std::printf("VM scripts=%d nodes=%d status=[%s]\n", st.vm_scripts, st.vm_nodes, eng.status_text().c_str());
    for (size_t i = 0; i < st.text_sample.size() && i < 6; ++i) std::printf("SAMPLE %zu [%s]\n", i, st.text_sample[i].c_str());
    if (!quiet) std::printf("%s", eng.log_text().c_str());
    size_t log_printed = quiet ? eng.log_text().size() : eng.log_text().size();
    if (auto_click) eng.set_auto_click(true);
    if (selftest) {
        int pass = 0, fail = 0;
        auto check = [&](bool ok, const char* what) { if (ok) ++pass; else { ++fail; std::printf("FAIL %s\n", what); } };
        auto has_wide = [](const std::string& s) { for (unsigned char c : s) if (c >= 0x80) return true; return false; };
        check(probe == 100, "probe 100");
        bool wa2 = st.mode == "WA2";
        check(st.containers >= (wa2 ? 4 : 4), "containers parsed");
        check(st.entries > (wa2 ? 1000 : 1000), "entries indexed");
        check(st.text_lines >= 100 && st.text_chars >= 1000, "text lines extracted");
        check(st.text_entries >= 1 && st.text_lines >= 100, "text entries decoded");
        Frame fr; AudioChunk ac; bool got = eng.step(fr, ac);
        check(got && fr.width == 1280 && fr.height == 720, "frame 1280x720");
        bool nonblack = false; for (size_t k = 0; k + 3 < fr.rgba.size(); k += 4) if (fr.rgba[k] + fr.rgba[k + 1] + fr.rgba[k + 2] > 30) { nonblack = true; break; }
        check(nonblack, "frame non-black");
        // ---- R12-17: minimal script VM checks (WA1 MES / WA2 LSCR) ----
        check(wa2 ? st.vm_scripts >= 100 : st.vm_scripts >= 400, "vm scripts");
        check(wa2 ? st.vm_nodes >= 1000 : st.vm_nodes >= 10000, "vm text nodes indexed");
        std::string t0 = eng.current_text();
        check(!t0.empty() && has_wide(t0), "vm first text non-empty");
        int i0 = eng.vm_index();
        eng.input(13, true); eng.input(13, false);
        Frame f2; AudioChunk a2; bool g2 = eng.step(f2, a2);
        check(g2 && f2.width == 1280 && f2.height == 720, "vm frame after advance");
        std::string t1 = eng.current_text();
        check(t1 != t0 || eng.vm_index() != i0, "vm advance changes text");
        // save -> advance -> load roundtrip (in-memory slot when no savedir)
        std::string saved_text = t1; int saved_idx = eng.vm_index(); int saved_page = eng.stats().vm_advances;
        bool sok = eng.save_slot(0);
        eng.input(13, true); eng.input(13, false); eng.step(f2, a2);
        eng.input(13, true); eng.input(13, false); eng.step(f2, a2);
        bool lok = eng.load_slot(0);
        std::string t2 = eng.current_text();
        check(sok && lok, "vm save/load ok");
        check(t2 == saved_text && eng.vm_index() == saved_idx && eng.stats().vm_advances == saved_page, "vm load restores text/position");
        check(st.vm_saves >= 1 && st.vm_loads >= 1, "vm save/load counters");
        std::printf("SELFTEST pass=%d fail=%d\n", pass, fail);
        return fail == 0 ? 0 : 1;
    }
    int distinct = 0; uint32_t last_h = 0; int audio_steps = 0; int peak = 0;
    for (int f = 0; f < frames; ++f) {
        if (click_at == f) { eng.input(13, true); eng.input(13, false); }
        for (int cf : click_frames) if (cf == f) { eng.input(13, true); eng.input(13, false); }
        for (const auto& sv : save_at) if (sv.first == f) eng.save_slot(sv.second);
        for (const auto& ld : load_at) if (ld.first == f) eng.load_slot(ld.second);
        Frame fr; AudioChunk ac; bool got = eng.step(fr, ac);
        if (!ac.pcm.empty()) { ++audio_steps; for (int16_t s : ac.pcm) peak = std::max(peak, abs((int)s)); }
        if (got) {
            uint32_t h = frame_hash(fr); if (h != last_h) { ++distinct; last_h = h; }
            for (int sf : shot_frames) if (sf == f) { std::string path = (out_dir.empty() ? "" : out_dir + "/") + prefix + "_" + std::to_string(f) + ".png"; save_rgba_png(path, fr.width, fr.height, fr.rgba.data()); std::printf("SHOT %d %s hash=%08x phase=%d\n", f, path.c_str(), h, eng.phase()); }
        }
        const std::string& lg = eng.log_text();
        if (lg.size() > log_printed) { std::printf("%s", lg.c_str() + log_printed); log_printed = lg.size(); }
    }
    std::printf("FRAMES=%d DISTINCT=%d AUDIO_STEPS=%d AUDIO_PEAK=%d PHASE=%d VM=[%s]\n", frames, distinct, audio_steps, peak, eng.phase(), eng.status_text().c_str());
    return 0;
}

#ifdef _WIN32
int wmain(int argc, wchar_t** wargv) {
    std::vector<std::string> args;
    for (int i = 0; i < argc; ++i) {
        int n = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0, nullptr, nullptr);
        std::string s((size_t)n, '\0'); WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, s.data(), n, nullptr, nullptr); s.resize((size_t)n - 1); args.push_back(std::move(s));
    }
    std::vector<char*> av; for (auto& s : args) av.push_back(s.data());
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
