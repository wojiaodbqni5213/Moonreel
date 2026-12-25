// Standalone Moonstone harness (read-only).
// Usage: harness_moonstone.exe <game_dir> [--frames N] [--shots f1,f2] [--dump-prefix P]
//        [--out-dir DIR] [--selftest] [--quiet-log]
#include "vgemu/moonstone_engine.h"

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
            if (s_bmp) DeleteObject(s_bmp);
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

int run_cli(int argc, char** argv) {
    using namespace vgemu;
    std::string root, out_dir, prefix = "ms";
    int frames = 2;
    bool selftest = false, quiet = false;
    std::vector<int> shot_frames;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string(); };
        if (a == "--frames") frames = atoi(next().c_str());
        else if (a == "--shots") { std::string s = next(); size_t p = 0; while (p < s.size()) { size_t q = s.find(',', p); if (q == std::string::npos) q = s.size(); shot_frames.push_back(atoi(s.substr(p, q - p).c_str())); p = q + 1; } }
        else if (a == "--dump-prefix") prefix = next();
        else if (a == "--out-dir") out_dir = next();
        else if (a == "--selftest") selftest = true;
        else if (a == "--quiet-log") quiet = true;
        else if (root.empty() && !a.empty() && a[0] != '-') root = a;
    }
    if (root.empty()) { std::printf("usage: harness_moonstone <game_dir> [--frames N] ...\n"); return 2; }
    if (!out_dir.empty()) ensure_dir_utf8(out_dir);
    MoonstoneEngine eng;
    eng.set_glyph_raster(make_glyph_raster());
    GameSource src = make_dir_source(root);
    int probe = eng.probe(src);
    std::printf("PROBE=%d\n", probe);
    std::string err;
    if (!eng.start(src, &err)) { std::printf("START_FAIL %s\n", err.c_str()); return 1; }
    const MoonstoneStats& st = eng.stats();
    std::printf("START_OK found=[%s]\n", st.found_file.c_str());
    std::printf("STATS archives=%d records=%d png=%d txt=%d ogg=%d wav=%d other=%d sig_ok=%d script_files=%d script_lines=%llu script_chars=%llu overlay_files=%d overlay_lines=%llu overlay_chars=%llu\n",
                st.archives_opened, st.records, st.png, st.txt, st.ogg, st.wav, st.other, st.sig_verified, st.script_files,
                (unsigned long long)st.script_lines, (unsigned long long)st.script_chars, st.overlay_files,
                (unsigned long long)st.overlay_lines, (unsigned long long)st.overlay_chars);
    for (const auto& a : st.arcs) std::printf("ARC %s size=%llu count=%llu recs=%d png=%d txt=%d ogg=%d wav=%d pre=%d exe=%d other=%d sig_ok=%d contiguous=%d\n",
        a.file.c_str(), (unsigned long long)a.size, (unsigned long long)a.count_field, a.records, a.png, a.txt, a.ogg, a.wav, a.pre, a.exe, a.other, a.sig_ok, (int)a.contiguous);
    for (size_t i = 0; i < st.sample_names.size() && i < 12; ++i) std::printf("NAME %zu [%s]\n", i, st.sample_names[i].c_str());
    int shown = 0;
    for (const auto& l : st.sample_lines) { if (shown++ >= 10) break; std::printf("SAMPLE [%s]\n", l.c_str()); }
    if (!quiet) std::printf("%s", eng.log_text().c_str());
    if (selftest) {
        int pass = 0, fail = 0;
        auto check = [&](bool ok, const char* what) { if (ok) ++pass; else { ++fail; std::printf("FAIL %s\n", what); } };
        check(probe == 100, "probe 100 (DATA$TOP)");
        check(st.archives_opened >= 5, "5 DATA$TOP archives opened");
        check(st.records >= 15000, "records >= 15000 (data/bgm/voice/updata/cn)");
        check(st.png >= 2000 && st.txt >= 1000 && st.ogg > 12000 && st.wav >= 50, "member classification sane");
        bool all_contig = true; for (const auto& a : st.arcs) if (!a.contiguous) all_contig = false;
        check(all_contig, "all archives offset-contiguous");
        check(st.sig_verified >= st.records * 9 / 10, "signature verification > 90%");
        check(st.script_files >= 500 && st.script_lines > 5000 && st.script_chars > 50000, "script .txt harvested (lines/chars)");
        check(st.overlay_files >= 400 && st.overlay_lines > 3000, "cn overlay .txt harvested (GBK)");
        check(st.sample_lines.size() >= 5, "sample narration lines available");
        Frame fr; AudioChunk ac; bool got = eng.step(fr, ac);
        check(got && fr.width == 1280 && fr.height == 720, "frame 1280x720");
        int bright = 0; for (size_t k = 0; k + 3 < fr.rgba.size(); k += 4) if ((int)fr.rgba[k] + fr.rgba[k + 1] + fr.rgba[k + 2] > 180) ++bright;
        check(bright > 1500, "info page rendered with decoded text");
        std::printf("SELFTEST pass=%d fail=%d\n", pass, fail);
        return fail == 0 ? 0 : 1;
    }
    int distinct = 0; uint32_t last_h = 0;
    for (int f = 0; f < frames; ++f) {
        Frame fr; AudioChunk ac;
        bool got = eng.step(fr, ac);
        if (got) {
            uint32_t h = frame_hash(fr);
            if (h != last_h) { ++distinct; last_h = h; }
            for (int sf : shot_frames) if (sf == f) {
                std::string path = (out_dir.empty() ? "" : out_dir + "/") + prefix + "_" + std::to_string(f) + ".png";
                save_rgba_png(path, fr.width, fr.height, fr.rgba.data());
                std::printf("SHOT %d %s hash=%08x\n", f, path.c_str(), h);
            }
        }
    }
    std::printf("FRAMES=%d DISTINCT=%d\n", frames, distinct);
    return 0;
}

}  // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** wargv) {
    std::vector<std::string> args;
    for (int i = 0; i < argc; ++i) {
        int n = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0, nullptr, nullptr);
        std::string s((size_t)n, char(0));
        WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, s.data(), n, nullptr, nullptr);
        s.resize((size_t)n - 1);
        args.push_back(std::move(s));
    }
    std::vector<char*> av;
    for (auto& s : args) av.push_back(s.data());
    return run_cli((int)av.size(), av.data());
}
#endif
int main(int argc, char** argv) {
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
