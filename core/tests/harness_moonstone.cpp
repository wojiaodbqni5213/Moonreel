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
    bool selftest = false, quiet = false, auto_adv = false;
    std::vector<int> shot_frames;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string(); };
        if (a == "--frames") frames = atoi(next().c_str());
        else if (a == "--shots") { std::string s = next(); size_t p = 0; while (p < s.size()) { size_t q = s.find(',', p); if (q == std::string::npos) q = s.size(); shot_frames.push_back(atoi(s.substr(p, q - p).c_str())); p = q + 1; } }
        else if (a == "--dump-prefix") prefix = next();
        else if (a == "--out-dir") out_dir = next();
        else if (a == "--selftest") selftest = true;
        else if (a == "--auto") auto_adv = true;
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
    std::printf("R11 PNG passthrough=%d decoded=%d failed=%d title=%dx%d overlay=%dx%d(%dpx) cg=%dx%d bg=%dx%d evt=%d bg_mem=%d thum=%d bst=%d chip=%d mts=%d\n",
                st.png_passthrough_ok, st.png_decoded, st.png_decode_failed, st.title_w, st.title_h, st.title_overlay_w, st.title_overlay_h,
                st.title_overlay_px, st.cg_w, st.cg_h, st.bg_w, st.bg_h, st.evt_png_members, st.bg_png_members, st.thum_png_members,
                st.bst_png_members, st.chip_png_members, st.mts_files);
    {
        const MoonstoneVmStats& V = st.vm;
        std::printf("R11 VM scripts=%d labels=%d steps=%d pages=%d page_chars=%llu branches=%d taken=%d skipped=%d gotos=%d tail=%d calls=%d returns=%d vars=%d menus=%d cmds=%d noops=%d text=%d notes=%d bg_res=%d bg_miss=%d evt_res=%d evt_miss=%d bst=%d sym=%d errors=%d depth=%d done=%d steplimit=%d\n",
                    V.scripts_indexed, V.labels_indexed, V.steps, V.pages, (unsigned long long)V.page_chars, V.branches, V.branches_taken,
                    V.branches_skipped, V.gotos, V.tail_gotos, V.calls, V.returns, V.vars_assigned, V.menus, V.commands, V.engine_noops,
                    V.text_lines, V.notes, V.bg_resolved, V.bg_missing, V.evt_resolved, V.evt_missing, V.bst_refs, V.named_symbols,
                    V.errors, V.max_depth, V.done, V.step_limit_hits);
        std::printf("R11 VMSTATUS %s\n", st.vm_status.c_str());
        std::printf("R11 MENU n=%zu", eng.vm_menu().size());
        for (const auto& e : eng.vm_menu()) std::printf(" id=%d@%d,%d,%d,%d", e.id, e.x, e.y, e.w, e.h);
        std::printf("\n");
    }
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
        // ================= R11 additions =================
        auto contains = [](const std::string& hay, const char* needle) { return hay.find(needle) != std::string::npos; };
        const MoonstoneVmStats& V0 = eng.stats().vm;
        check(V0.scripts_indexed == 504, "R11 VM indexed 504 scripts");
        check(V0.labels_indexed >= 6000, "R11 VM indexed >= 6000 labels");
        check(st.png_passthrough_ok == st.png && st.png == 2069, "R11 PNG passthrough == all 2069 png members");
        check(st.evt_png_members == 359 && st.bg_png_members == 88 && st.bst_png_members == 801 && st.thum_png_members == 359 && st.chip_png_members == 213, "R11 PNG asset categories");
        check(st.mts_files == 0, "R11 .mts absent (not claimed)");
        // title frame (phase 0) already rendered into fr above: title.png + title_sel0.png overlay
        int title_colors = 0; { bool seen[4096] = {false}; for (size_t k = 0; k + 3 < fr.rgba.size(); k += 4) { int key = ((int)(fr.rgba[k] >> 4) << 8) | ((int)(fr.rgba[k + 1] >> 4) << 4) | (int)(fr.rgba[k + 2] >> 4); if (!seen[key]) { seen[key] = true; ++title_colors; } } }
        check(title_colors > 100, "R11 title frame colour-rich (rendered title.png)");
        check(st.title_ok && st.title_w == 800 && st.title_h == 600 && st.title_overlay_ok && st.title_overlay_px > 0, "R11 title.png + title_sel0.png overlay decoded");
        check(eng.vm_wait() == 2 && eng.vm_menu().size() == 4 && eng.phase() == 0, "R11 TITLE_START reached 4-entry menu wait");
        uint32_t title_hash = frame_hash(fr);
        // Enter on title: choose menu[0] = Start (id 1) -> $10=1 -> SCENARIO_LOAD2 -> 0001
        eng.input(13, true); eng.input(13, false);
        check(eng.phase() == 1 && eng.vm_wait() == 1, "R11 title Start -> story page wait");
        check(eng.vm_var("10") == 1, "R11 menu selection wrote $10=1");
        check(contains(eng.vm_script(), "0001") && contains(eng.vm_text(), "\xE3\x81\x9D\xE3\x81\xA3\xE3\x81\xA8\xE7\x9B\xAE\xE3\x82\x92\xE9\x96\x89\xE3\x81\x98\xE3\x82\x8B"), "R11 first page = 0001 'そっと目を閉じる'");
        Frame fs; AudioChunk as; bool gs = eng.step(fs, as);
        check(gs && fs.width == 1280 && fs.height == 720 && frame_hash(fs) != title_hash, "R11 story frame differs from title");
        // page 2: script 0001 loads real background #bg_07商店街、夕方 -> pic\bg\bg_07.png
        eng.vm_advance();
        Frame fs2; AudioChunk as2; bool gs2 = eng.step(fs2, as2);
        int story_colors = 0; { bool seen[4096] = {false}; for (size_t k = 0; k + 3 < fs2.rgba.size(); k += 4) { int key = ((int)(fs2.rgba[k] >> 4) << 8) | ((int)(fs2.rgba[k + 1] >> 4) << 4) | (int)(fs2.rgba[k + 2] >> 4); if (!seen[key]) { seen[key] = true; ++story_colors; } } }
        check(gs2 && story_colors > 60 && eng.stats().vm.bg_resolved >= 1, "R11 story page 2 rendered with real bg PNG");
        check(contains(eng.vm_text(), "\xE8\xA1\x97\xE7\x81\xAF"), "R11 page 2 text from 0001 (街灯)");
        // advance through the scenario, auto-answering any in-story SELECT menus
        int pages = 2, menus_answered = 0, max_iter = 400;
        std::string first_scripts = eng.vm_script();
        bool saw_later_script = false, saw_speaker = false, saw_cg = false, saw_bg = false;
        for (int it = 0; it < max_iter; ++it) {
            int w = eng.vm_wait();
            if (w == 1) { eng.vm_advance(); ++pages; }
            else if (w == 2) {
                const auto& m = eng.vm_menu();
                if (m.empty()) break;
                eng.vm_choose(m[0].id);
                ++menus_answered;
                if (eng.vm_wait() == 1) ++pages;
            } else break;
            if (!eng.vm_speaker().empty()) saw_speaker = true;
            if (!eng.vm_script().empty() && eng.vm_script() != first_scripts) saw_later_script = true;
            const MoonstoneVmStats& VV = eng.stats().vm;
            if (VV.bg_resolved > 0) saw_bg = true;
            if (VV.evt_resolved > 0) saw_cg = true;
        }
        const MoonstoneVmStats& V1 = eng.stats().vm;
        const int ret_before = V1.returns, skip_before = V1.branches_skipped;
        check(pages >= 100 && V1.page_chars > 3000, "R11 VM ran a long real scenario (>=100 pages)");
        check(saw_later_script && V1.tail_gotos > 0, "R11 cross-script tail GOTO chain followed");
        check(saw_speaker, "R11 speaker lines parsed during run");
        check(V1.branches_taken > 0 && V1.branches_skipped > 0 && V1.branches == V1.branches_taken + V1.branches_skipped, "R11 IF branches evaluated both ways");
        check(V1.vars_assigned > 0 && V1.calls > 0, "R11 vars + cross-script calls exercised");
        check(saw_bg && saw_cg, "R11 script symbols resolved to real bg + evt CG PNGs");
        check(V1.errors == 0, "R11 VM errors == 0");
        // save / load round trip in memory
        auto step_once = [&]() { int w = eng.vm_wait(); if (w == 1) eng.vm_advance(); else if (w == 2 && !eng.vm_menu().empty()) eng.vm_choose(eng.vm_menu()[0].id); };
        std::vector<uint8_t> blob;
        check(eng.vm_save_state(blob) && blob.size() > 32, "R11 vm_save_state produces blob");
        std::string text_at_save = eng.vm_text();
        int pc_at_save = eng.vm_pc();
        int wait_at_save = eng.vm_wait();
        std::string scr_at_save = eng.vm_script();
        step_once();
        std::string text_next = eng.vm_text();
        int pc_next = eng.vm_pc();
        step_once(); step_once();
        check(eng.vm_text() != text_at_save && eng.vm_pc() != pc_at_save, "R11 state advanced away from save point");
        check(eng.vm_load_state(blob), "R11 vm_load_state accepts blob");
        check(eng.vm_text() == text_at_save && eng.vm_pc() == pc_at_save && eng.vm_script() == scr_at_save && eng.vm_wait() == wait_at_save, "R11 load restores script/pc/wait/page text");
        Frame f2; AudioChunk a2; bool g2 = eng.step(f2, a2);
        check(g2 && f2.width == 1280 && f2.height == 720 && eng.vm_text() == text_at_save, "R11 frame after load renders restored page");
        step_once();
        check(eng.vm_text() == text_next && eng.vm_pc() == pc_next && !text_next.empty(), "R11 deterministic continuation after load matches");
        // disk slot round trip via GameStore
        std::string sdir = out_dir.empty() ? std::string("G:/VGEmuTmp/r11/R11-12/work/save") : out_dir + "/save";
        ensure_dir_utf8(sdir);
        eng.set_save_dir(sdir);
        bool saved = eng.save_to_slot(3);
        std::vector<uint8_t> blob2;
        eng.vm_save_state(blob2);
        step_once(); step_once();
        bool loaded = saved && eng.load_from_slot(3) && eng.has_slot(3);
        std::vector<uint8_t> blob3;
        eng.vm_save_state(blob3);
        check(loaded && blob2 == blob3, "R11 slot save/load (GameStore file) round-trip");
        // explicit RETURN test: global.txt *CURSOR_INIT ends with #RETURN -> script ends (wait=3)
        size_t save_blob_len = blob3.size();
        eng.vm_start("CURSOR_INIT");
        check(eng.vm_wait() == 3 && eng.stats().vm.returns > ret_before && save_blob_len > 32, "R11 #RETURN returns / ends script (global *CURSOR_INIT)");
        // alternate title branch: $10017=1 selects title.png branch and #LOADPNG title_sel0/1
        eng.vm_set_var("10017", 1);
        eng.vm_start("TITLE_START");
        check(eng.vm_wait() == 2 && eng.vm_menu().size() == 4 && eng.stats().vm.branches_skipped > skip_before, "R11 forced var takes skipped branch in VM");
        (void)menus_answered; (void)as; (void)as2; (void)a2;
        std::printf("R11 RUN pages=%d page_chars=%llu steps=%d branches=%d taken=%d skipped=%d gotos=%d tail=%d calls=%d returns=%d vars=%d menus=%d text=%d speakers=%d bg_res=%d evt_res=%d bg_miss=%d evt_miss=%d bst=%d sym=%d notes=%d depth=%d done=%d steplimit=%d err=%d\n",
                    pages, (unsigned long long)V1.page_chars, V1.steps, V1.branches, V1.branches_taken, V1.branches_skipped, V1.gotos, V1.tail_gotos,
                    V1.calls, V1.returns, V1.vars_assigned, V1.menus, V1.text_lines, V1.speaker_lines, V1.bg_resolved, V1.evt_resolved, V1.bg_missing, V1.evt_missing,
                    V1.bst_refs, V1.named_symbols, V1.notes, V1.max_depth, V1.done, V1.step_limit_hits, V1.errors);
        std::printf("SELFTEST pass=%d fail=%d\n", pass, fail);
        return fail == 0 ? 0 : 1;
    }
    int distinct = 0; uint32_t last_h = 0;
    for (int f = 0; f < frames; ++f) {
        if (auto_adv && f >= 2 && (f % 2 == 0)) { eng.input(13, true); eng.input(13, false); }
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
