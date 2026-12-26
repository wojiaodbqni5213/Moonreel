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
    bool selftest = false, quiet = false, cg_view = false;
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
        else if (a == "--cg") cg_view = true;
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
    std::printf("R11 SPT header=%d entries=%d words=%llu tags=[%llu,%llu,%llu,%llu,%llu,%llu] strrefs=%d vars=%d cmds=%d funcs=%d\n",
                st.spt_header_ok, st.spt_entry_words, (unsigned long long)st.spt_u32_words, (unsigned long long)st.spt_tag_6666,
                (unsigned long long)st.spt_tag_5555, (unsigned long long)st.spt_tag_4444, (unsigned long long)st.spt_tag_3333,
                (unsigned long long)st.spt_tag_5556, (unsigned long long)st.spt_tag_2222, st.spt_string_refs, st.var_names, st.command_defs, st.function_defs);
    std::printf("R11 GPK ev0=%d sc0=%d sm0=%d bg0=%d ta0=%d cg_decoded=%d cg_failed=%d first=[%s] %dx%d\n", st.ev0_members, st.sc0_members,
                st.sm0_members, st.bg0_members, st.ta0_members, st.cg_decoded, st.cg_failed, st.cg_first_name.c_str(), st.cg_w, st.cg_h);
    for (size_t i = 0; i < st.var_sample.size() && i < 12; ++i) std::printf("R11VAR [%s]\n", st.var_sample[i].c_str());
    for (int i = 0; i < 4 && i < eng.debug_cg_count(); ++i) std::printf("R11CG %d [%s]\n", i, eng.debug_cg_name(i).c_str());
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
        // ================= R11 additions =================
        check(st.spt_header_ok == 3, "R11 SPTHEADER0 present in 3 decoded images");
        check(st.spt_entry_words > 0 && st.spt_u32_words > 100000, "R11 SPT entry table + word scan");
        check(st.spt_tag_6666 > 1000 && st.spt_tag_3333 > 1000 && st.spt_tag_2222 > 100 && st.spt_tag_4444 >= 1 && st.spt_string_refs > 1000, "R11 SPT tagged-word markers + string-heap refs");
        check(st.var_names >= 80 && st.var_sample.size() >= 10, "R11 var2.fxf variable table decoded (XOR 0xFF)");
        check(st.command_defs == 2 && st.function_defs >= 5, "R11 command.xtx/function.xtx tables");
        check(st.ev0_members == 354 && st.sc0_members == 21 && st.sm0_members == 13 && st.bg0_members == 94 && st.ta0_members == 384, "R11 GPK member inventory");
        check(st.cg_decoded >= 5 && st.cg_failed == 0 && st.cg_w > 0 && st.cg_h > 0, "R11 event CG PNG decoded from ev0.gpk");
        check(eng.debug_cg_count() == 354 && !eng.debug_cg_name(0).empty(), "R11 CG name list");
        int dw = 0, dh = 0;
        check(eng.debug_decode_cg(1, dw, dh) && dw > 0 && dh > 0, "R11 debug_decode_cg(1) by index");
        eng.input(67, true); eng.input(67, false);  // C: CG viewer page
        Frame fgc; AudioChunk agc; bool ggc = eng.step(fgc, agc);
        int cgcolors = 0; { bool seen[4096] = {false}; for (size_t k = 0; k + 3 < fgc.rgba.size(); k += 4) { int key = ((int)(fgc.rgba[k] >> 4) << 8) | ((int)(fgc.rgba[k + 1] >> 4) << 4) | (int)(fgc.rgba[k + 2] >> 4); if (!seen[key]) { seen[key] = true; ++cgcolors; } } }
        check(ggc && eng.phase() == 3 && cgcolors > 100, "R11 CG viewer page rendered (real ev0 CG)");
        eng.input(67, true); eng.input(67, false);
        check(eng.phase() == 0, "R11 C returns to title");
        std::vector<uint8_t> blob;
        check(eng.r11_save_state(blob) && blob.size() > 32, "R11 r11_save_state blob (BCYC1)");
        Frame fsave; AudioChunk asave; bool gsv = eng.step(fsave, asave);
        uint32_t hash_before = frame_hash(fsave);
        (void)gsv;
        eng.input(13, true); eng.input(13, false);
        check(eng.phase() != 0, "R11 state moved away from save point");
        check(eng.r11_load_state(blob) && eng.phase() == 0, "R11 r11_load_state restores phase");
        Frame fload; AudioChunk aload; bool gld = eng.step(fload, aload);
        check(gld && eng.phase() == 0 && frame_hash(fload) == hash_before, "R11 frame after load == saved frame");
        std::string sdir = out_dir.empty() ? std::string("G:/VGEmuTmp/r11/R11-11/work/save") : out_dir + "/save";
        ensure_dir_utf8(sdir);
        eng.set_save_dir(sdir);
        std::vector<uint8_t> b2;
        bool saved = eng.save_to_slot(2);
        eng.r11_save_state(b2);
        eng.input(13, true); eng.input(13, false); eng.input(13, true); eng.input(13, false);
        bool loaded = saved && eng.load_from_slot(2) && eng.has_slot(2);
        std::vector<uint8_t> b3;
        eng.r11_save_state(b3);
        check(loaded && b2 == b3, "R11 slot save/load (GameStore file) round-trip");
        // ================= R12 additions: wgq/mml BGM, vaw SE, ta0 tachie bust, SPT tagged-word statement census =================
        std::printf("R12 AUDIO wgq_files=%d wgq_decoded=%d wgq_failed=%d rate=%d ch=%d frames=%lld peak=%d | mml_files=%d mml_first=%s playlist=%d | vaw_files=%d vaw_ok=%d vaw_fail=%d se=%s frames=%lld peak=%d\n",
                    st.wgq_files, st.wgq_decoded, st.wgq_failed, st.wgq_rate, st.wgq_channels, st.wgq_frames, st.wgq_peak, st.mml_files, st.mml_first.c_str(), (int)eng.debug_mml_playlist().size(),
                    st.vaw_files, st.vaw_wav_ok, st.vaw_wav_failed, st.vaw_sample.c_str(), st.vaw_frames, st.vaw_peak);
        std::printf("R12 BUST member=%s %dx%d decoded=%d failed=%d | SPT stmts=%d cmd=%d ctrl=%d\n", st.bust_member.c_str(), st.bust_w, st.bust_h, st.ta0_decoded, st.ta0_failed, st.spt_stmt_records, st.spt_stmt_cmd, st.spt_stmt_ctrl);
        check(st.wgq_files >= 10 && st.wgq_decoded >= 1 && st.wgq_failed == 0 && st.wgq_peak > 0 && st.wgq_frames > 1000 && st.wgq_rate > 0, "R12 wgq BGM decoded (PACKTYPE=6 banner + Ogg Vorbis) to PCM");
        check(st.mml_files >= 10 && !st.mml_first.empty() && eng.debug_mml_playlist().size() >= 2 && eng.debug_mml_playlist()[0].find("bgm") != std::string::npos, "R12 mml playlist parsed (e.g. bgm02_1 [0: bgm02_2])");
        Frame fa; AudioChunk aa; bool ga = eng.step(fa, aa);
        int ap = 0; for (int16_t s2 : aa.pcm) { int v = s2 < 0 ? -s2 : s2; if (v > ap) ap = v; }
        check(ga && !aa.pcm.empty() && aa.sample_rate > 0 && aa.channels >= 1 && ap > 0, "R12 wgq BGM emitted as PCM audio chunk in step()");
        std::string wgq2 = "bgm03_1.wgq";
        check(eng.debug_play_wgq(wgq2) && st.wgq_decoded >= 2 && st.wgq_frames > 5000, "R12 second wgq (bgm03_1.wgq) decoded on demand");
        check(st.vaw_files >= 50 && st.vaw_wav_ok >= 1 && st.vaw_wav_failed == 0 && st.vaw_peak > 0 && st.vaw_frames > 100 && !st.vaw_sample.empty(), "R12 vaw SE decoded (banner + RIFF WAVE PCM)");
        bool se2 = eng.debug_play_vaw(st.vaw_sample);
        Frame fse; AudioChunk ase; bool gse = eng.step(fse, ase);
        check(se2 && gse && st.vaw_wav_ok >= 2 && st.se_steps >= 1 && !ase.pcm.empty(), "R12 vaw SE replayed and mixed into step audio");
        int bw2 = 0, bh2 = 0;
        check(st.ta0_decoded >= 1 && st.bust_w > 0 && st.bust_h > 0 && !st.bust_member.empty(), "R12 ta0.gpk tachie bust decoded at start (DWQ PACKTYPE=8A -> PNG)");
        check(eng.debug_decode_bust("ta01_000000n", bw2, bh2) && bw2 > 0 && bh2 > 0 && bw2 == st.bust_w, "R12 debug_decode_bust(ta01_000000n) by name");
        eng.input(13, true); eng.input(13, false);
        Frame fst; AudioChunk ast; bool gst = eng.step(fst, ast);
        check(gst && eng.phase() == 2 && fst.width == 1280 && fst.height == 720, "R12 story page renders with ta0 bust composited");
        check(st.spt_stmt_records > 10000 && st.spt_stmt_cmd > 1000 && st.spt_stmt_ctrl > 100, "R12 SPT tagged-word statement census (records [len][6666_0007 cmd / 6666_0002 ctrl]; data layer, VM not executed)");
        std::printf("R12 RUN wgq_decoded=%d wgq_frames=%lld mml_playlist=%d vaw_ok=%d vaw_peak=%d bust=%s %dx%d ta0_decoded=%d spt_stmts=%d\n",
                    st.wgq_decoded, st.wgq_frames, (int)eng.debug_mml_playlist().size(), st.vaw_wav_ok, st.vaw_peak, st.bust_member.c_str(), st.bust_w, st.bust_h, st.ta0_decoded, st.spt_stmt_records);
        std::printf("R11 RUN vars=%d cg_decoded=%d cg=%dx%d first=%s roundtrips=%d\n", st.var_names, st.cg_decoded, st.cg_w, st.cg_h, st.cg_first_name.c_str(), st.save_roundtrips);
        std::printf("SELFTEST pass=%d fail=%d\n", pass, fail);
        return fail == 0 ? 0 : 1;
    }

    int distinct = 0; uint32_t last_h = 0; int audio_steps = 0; int peak = 0;
    for (int f = 0; f < frames; ++f) {
        if (click_at == f) { eng.input(13, true); eng.input(13, false); }
        if (cg_view && f == 0) { eng.input(67, true); eng.input(67, false); }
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
