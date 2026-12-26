// Standalone Black Cyc harness (read-only, game_config aware).

// Usage: harness_silkyplus.exe <game_dir> [--frames N] [--shots f1,f2] [--dump-prefix P]

//        [--out-dir DIR] [--click-at F] [--selftest] [--quiet-log]

#include "vgemu/silkyplus_engine.h"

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

    if (root.empty()) { std::printf("usage: harness_silkyplus <game_dir> [--frames N] ...\n"); return 2; }

    if (!out_dir.empty()) vgemu::ensure_dir_utf8(out_dir);

    SilkyPlusEngine eng;

    eng.set_glyph_raster(make_glyph_raster());

    GameSource src = make_dir_source(root);

    int probe = eng.probe(src);

    std::printf("PROBE=%d\n\n", probe);

    std::string err;

    if (!eng.start(src, &err)) { std::printf("START_FAIL %s\n\n", err.c_str()); return 1; }

    const SilkyPlusStats& st = eng.stats();

    std::printf("START_OK title=[%s]\n\n", st.title.c_str());

    std::printf("STATS xml_archives=%d opened=%d entries=%d akb=%d ascii_names=%d script_entries=%d voice_entries=%d\n\n", st.xml_archives, st.archives_opened, st.entries, st.akb_entries, st.ascii_names, st.script_entries, st.voice_entries);

    std::printf("R10 lzss_script=%d/%d fail=%d decoded_bytes=%llu data_ok=%d text_lines=%d text_chars=%llu akb_decoded=%d akb_failed=%d title_bg=%dx%d logo=%dx%d title_p=%dx%d layers=%d has_title=%d\n\n", st.script_lzss_ok, st.script_entries, st.script_lzss_failed, (unsigned long long)st.script_decoded_bytes, st.data_lzss_ok, st.text_lines, (unsigned long long)st.text_chars, st.akb_decoded, st.akb_failed, st.title_bg_w, st.title_bg_h, st.logo_w, st.logo_h, st.title_p_w, st.title_p_h, st.title_layers, (int)st.has_title);

    std::printf("R11 data.arc entries=%d bin=%d/%d area=%d/%d recs=%d/%d shape=%s hlg=%d/%d vo=%d/%d | layer.arc AKB=%d AKB+=%d\n",
                st.data_entries, st.data_bin_ok, st.data_bin, st.data_area_ok, st.data_area, st.area_records_valid, st.area_records, st.area_shape.c_str(),
                st.data_hlg_ok, st.data_hlg, st.data_vo_ok, st.data_vo, st.layer_akb_plain, st.akb_plus_entries);
    std::printf("R11 VO named=%d hlg_offsets=%d\n", st.vo_named, st.hlg_offsets);
    for (size_t i = 0; i < st.vo_names.size() && i < 6; ++i) std::printf("R11VO [%s]\n", st.vo_names[i].c_str());
    for (size_t i = 0; i < st.data_sample_names.size() && i < 8; ++i) std::printf("R11DATA [%s]\n", st.data_sample_names[i].c_str());
    for (const auto& bl : eng.debug_body_lines()) if (&bl - &eng.debug_body_lines()[0] < 8) std::printf("BODY [%s]\n\n", bl.c_str());

    for (const auto& a : st.arcs) std::printf("ARC %s entries=%d key=%d encode=%d index_size=%u ascii=%d first=%s\n\n", a.file.c_str(), a.entries, a.name_key, a.encode, a.index_size, a.ascii_names, a.first_magic.c_str());

    for (size_t i = 0; i < st.sample_names.size() && i < 12; ++i) std::printf("NAME %zu [%s]\n\n", i, st.sample_names[i].c_str());

    if (!quiet) std::printf("%s", eng.log_text().c_str());

    if (selftest) {

        int pass = 0, fail = 0;

        auto check = [&](bool ok, const char* what) { if (ok) ++pass; else { ++fail; std::printf("FAIL %s\n\n", what); } };

        check(probe == 100, "probe 100");

        check(st.xml_archives >= 5 && st.archives_opened >= 5, "FileInfo archives opened");

        check(st.entries > 4000, "entries > 4000");

        check(st.akb_entries > 1000, "AKB payloads detected");

        auto ln = eng.debug_list_names("layer.arc", 20);

        check(ln.size() >= 3, "ascii layer names recovered");

        bool found_akb = false; for (const auto& n : ln) if (n.find(".AKB") != std::string::npos) found_akb = true;

        check(found_akb, "AKB extension recovered");

        Frame fr; AudioChunk ac; bool got = eng.step(fr, ac);

        check(got && fr.width == 1280 && fr.height == 720, "frame 1280x720");

        bool nonblack = false; for (size_t k = 0; k + 3 < fr.rgba.size(); k += 4) if (fr.rgba[k] + fr.rgba[k + 1] + fr.rgba[k + 2] > 30) { nonblack = true; break; }

        check(nonblack, "frame non-black");

        check(st.script_lzss_ok == st.script_entries && st.script_entries >= 50, "Encode=1 script LZSS decoded all");

        check(st.data_lzss_ok >= 200, "data.arc LZSS decoded");

        check(st.text_lines > 1000 && st.text_chars > 5000, "MES text harvested");

        check(st.has_title && st.title_bg_w == 1280 && st.title_bg_h == 720, "title background AKB decoded");

        check(st.title_layers >= 3 && st.logo_w > 0 && st.title_p_w > 0, "title AKB layers decoded");

        int distinct_colors = 0; { bool seen[4096] = {false}; for (size_t k = 0; k + 3 < fr.rgba.size(); k += 4) { int key = ((int)(fr.rgba[k] >> 4) << 8) | ((int)(fr.rgba[k + 1] >> 4) << 4) | (int)(fr.rgba[k + 2] >> 4); if (!seen[key]) { seen[key] = true; ++distinct_colors; } } }

        check(distinct_colors > 100, "title frame colour-rich (real AKB art)");

        eng.input(13, true); eng.input(13, false);

        check(eng.phase() == 1, "enter body phase");

        Frame fr2; AudioChunk ac2; bool got2 = eng.step(fr2, ac2);

        int bright2 = 0; for (size_t k = 0; k + 3 < fr2.rgba.size(); k += 4) if ((int)fr2.rgba[k] + fr2.rgba[k + 1] + fr2.rgba[k + 2] > 180) ++bright2;

        check(got2 && fr2.width == 1280 && fr2.height == 720 && bright2 > 1500, "body text page rendered");

        auto dl = eng.debug_body_lines();

        check(dl.size() >= 5, "body lines available");
        // ================= R11 additions =================
        check(st.data_entries == 214 && st.data_bin == 9 && st.data_area == 15 && st.data_hlg == 8 && st.data_vo == 182, "R11 data.arc semantics inventory BIN/AREA/HLG/VO");
        check(st.data_bin_ok == 9, "R11 all 9 BIN are 1280x720 8-bit maps");
        check(st.data_area_ok == 15 && st.area_records > 0 && st.area_records_valid == st.area_records, "R11 AREA count+5-word records geometry-valid");
        check(st.data_hlg_ok == 8 && st.hlg_offsets >= 100, "R11 HLG increasing u32 offset lists + text tail");
        check(st.data_vo_ok >= 180 && st.vo_named >= 180 && st.data_vo == 182 && st.vo_names.size() >= 4 && st.vo_names[0].find(".akb") != std::string::npos, "R11 VO ~800B descriptors (hdr sane + name -> <name>.akb, 180/182; 2 special)");
        check(st.layer_akb_plain == 1573 && st.akb_plus_entries == 0, "R11 layer.arc census: AKB=1573, AKB+=0 observed (no overclaim)");
        std::printf("R11 RUN data_semantics=%d vo_sample=[%s] area_shape=%s\n", st.data_entries, st.vo_names.empty() ? "" : st.vo_names[0].c_str(), st.area_shape.c_str());


        std::printf("SELFTEST pass=%d fail=%d\n\n", pass, fail);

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
