// Standalone ESCUDE Haison harness (read-only; game_config aware).
// Usage: harness_haison.exe <game_dir> [--frames N] [--auto-click K] [--click-frames f1,f2]
//        [--story] [--shots f1,f2,...] [--dump-prefix P] [--out-dir DIR] [--dump-texts FILE]
//        [--patch-report] [--timezone N] [--voice-test] [--show-lines N] [--no-glyph]
//        [--selftest] [--quiet-log]
#include "vgemu/haison_engine.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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

vgemu::SoftGlyphRaster make_unicode_glyph_raster() {
#ifdef _WIN32
    struct GdiState {
        HDC dc = nullptr;
        HFONT font = nullptr;
        HBITMAP bmp = nullptr;
        void* bits = nullptr;
        int size = -1, w = 0, h = 0;
    };
    static GdiState st;
    return [](uint32_t cp, int size, vgemu::SoftGlyph& out) -> bool {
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
    return vgemu::SoftGlyphRaster();
#endif
}

bool has_cjk(const std::string& s) {
    for (uint32_t cp : vgemu::utf8_codepoints(s))
        if ((cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0x3040 && cp <= 0x30FF)) return true;
    return false;
}

int run_selftest(const std::string& root) {
    int pass = 0, fail = 0;
    auto report = [&](const char* name, bool ok, const std::string& detail) {
        std::printf("HAISON_SELFTEST %-24s %s %s\n", name, ok ? "PASS" : "FAIL", detail.c_str());
        if (ok) ++pass; else ++fail;
    };
    // 1) markup cleanup (facts from engine text.c / wxt01 notes)
    {
        std::string s = "<ruby text='かな'>漢字</ruby><r>next<br>line";
        std::string out = vgemu::haison_strip_markup(s);
        report("strip_markup", out == "漢字\nnext\nline", "len=" + std::to_string(out.size()));
    }
    // 2) LZW unpack synthetic (reference vector produced by our Python LZW reference)
    {
        // "acp\0" fake-compress of literal bytes "ABC": tokens 9-bit: 0x041,0x042,0x043,0x100
        // bits: 001000001 001000010 001000011 100000000 -> bytes 0x20 0x90 0x21 0x08 0x38 0x00 ...
        std::vector<uint8_t> out;
        std::string err;
        // Build the bitstream programmatically (MSB first, 9-bit tokens).
        std::vector<int> toks = {0x41, 0x42, 0x43, 0x100};
        std::vector<uint8_t> bits;
        uint32_t acc = 0; int nb = 0;
        for (int t : toks) {
            acc = (acc << 9) | (uint32_t)t; nb += 9;
            while (nb >= 8) { nb -= 8; bits.push_back((uint8_t)((acc >> nb) & 0xff)); }
        }
        if (nb > 0) bits.push_back((uint8_t)((acc << (8 - nb)) & 0xff));
        bool ok = vgemu::haison_lzw_unpack(bits.data(), bits.size(), 3, out, &err) && out.size() == 3 &&
                  out[0] == 'A' && out[1] == 'B' && out[2] == 'C';
        report("lzw_synthetic", ok, "out=" + std::to_string(out.size()) + (ok ? "" : " err=" + err));
    }
    if (!root.empty()) {
        vgemu::GameSource src = vgemu::make_dir_source(root);
        // 3) direct archive parse: prefer haison.bin (87 entries), else haison2.bin (118 entries)
        {
            vgemu::HaisonArchive arc;
            std::string err;
            std::string p = root + "/haison.bin";
            bool haison1 = vgemu::path_exists_utf8(p);
            if (!haison1) p = root + "/haison2.bin";
            bool opened = arc.open(p, &err);
            int want = haison1 ? 87 : 118;
            bool entry_ok = false, lzw_flag = false;
            if (opened) {
                int idx = arc.find(haison1 ? "misc/text.c" : "adv/adv.c");
                if (idx < 0) idx = 0;
                std::vector<uint8_t> d;
                if (arc.read_entry(idx, d, &lzw_flag, &err)) {
                    std::string text((const char*)d.data(), std::min<size_t>(d.size(), 200000));
                    entry_ok = text.find("main(") != std::string::npos || text.find("put_char") != std::string::npos ||
                               text.find("#include") != std::string::npos;
                }
            }
            report("archive_index", opened && (int)arc.entries().size() == want && entry_ok,
                   "arc=" + p + " v" + std::string(1, arc.version()) + " entries=" +
                       std::to_string(arc.entries().size()) + " want=" + std::to_string(want) +
                       " lzw=" + (lzw_flag ? "1" : "0") + (opened ? "" : " err=" + err));
        }
        // 4) probe + start + data/trace/frame/audio closed loop
        vgemu::HaisonEngine eng;
        eng.set_glyph_raster(make_unicode_glyph_raster());
        int probe = eng.probe(src);
        report("probe", probe == 100, "probe=" + std::to_string(probe));
        std::string err;
        bool started = eng.start(src, &err);
        report("start", started, started ? "ok" : ("err=" + err));
        if (started) {
            const auto& st = eng.stats();
            report("archives", st.archives >= 8 && st.scripts_loaded >= 200 && st.mess_lines >= 30000,
                   "archives=" + std::to_string(st.archives) + " entries=" + std::to_string(st.archive_entries) +
                       " scripts=" + std::to_string(st.scripts_loaded) + "/" + std::to_string(st.scripts_total) +
                       " mess_lines=" + std::to_string(st.mess_lines));
            report("db_tables", st.db_sheets >= 10 && st.name_entries >= 100 && st.bgm_entries >= 15,
                   "sheets=" + std::to_string(st.db_sheets) + " names=" + std::to_string(st.name_entries) +
                       " bg=" + std::to_string(st.bg_entries) + " bgm=" + std::to_string(st.bgm_entries));
            bool enc_ok = st.encoding == "GBK" || st.encoding == "CP932";
            report("encoding_decided", enc_ok && st.text_decode_failed == 0,
                   "encoding=" + st.encoding + " decode_failed=" + std::to_string(st.text_decode_failed) +
                       " cfg_decodes=" + std::to_string(st.config_encoding_used));
            // first playable script sample
            std::string first_id, first_text, first_speaker;
            int first_lines = 0, cjk_lines = 0;
            for (const auto& tr : eng.script_traces()) {
                if (tr.file.rfind("z_", 0) == 0 || tr.lines.empty()) continue;
                std::string f = tr.file;
                if (f.find("staff") != std::string::npos) continue;
                first_id = tr.id;
                first_lines = (int)tr.lines.size();
                for (size_t i = 0; i < tr.lines.size() && i < 12; ++i)
                    if (has_cjk(tr.lines[i].text)) ++cjk_lines;
                first_text = tr.lines[0].text;
                first_speaker = tr.lines[0].speaker;
                break;
            }
            bool zh = has_cjk(first_text) && (st.encoding == "GBK" ? (first_text.find("走着") != std::string::npos || first_text.find("红色") != std::string::npos) : true);
            report("script_trace", !first_id.empty() && first_lines > 0 && cjk_lines >= 5 && zh,
                   "script=" + first_id + " lines=" + std::to_string(first_lines) + " cjk12=" + std::to_string(cjk_lines) +
                       " first=[" + first_text + "]");
            // title frame -> story frame, hash change, audio PCM
            vgemu::Frame f1, f2;
            vgemu::AudioChunk a1, a2;
            eng.step(f1, a1);
            uint32_t h1 = f1.rgba.empty() ? 0 : frame_hash(f1);
            bool title_ok = f1.width == 1280 && f1.height == 720 && st.title_bg_loaded > 0 && st.title_images >= 3;
            report("title_frame", title_ok, "hash=" + std::to_string(h1) + " title_images=" +
                                              std::to_string(st.title_images) + " title_bg=" + std::to_string(st.title_bg_loaded));
            bool story_started = eng.debug_set_story(true);
            eng.step(f2, a2);
            uint32_t h2 = f2.rgba.empty() ? 0 : frame_hash(f2);
            report("story_frame", story_started && h2 != 0 && h2 != h1 && eng.stats().text_shown >= 1 &&
                                      eng.stats().story_frames >= 1 && !eng.message_text().empty(),
                   "hash=" + std::to_string(h2) + " text_shown=" + std::to_string(eng.stats().text_shown) +
                       " first_len=" + std::to_string(eng.message_text().size()));
            bool bgm_ok = eng.stats().title_bgm_plays >= 1 && !a1.pcm.empty() && eng.stats().audio_steps >= 1 &&
                          eng.stats().audio_peak > 0;
            report("audio_bgm", bgm_ok, "bgm=[" + eng.stats().title_bgm + "] rate=" + std::to_string(a1.sample_rate) +
                                            " ch=" + std::to_string(a1.channels) + " samples=" +
                                            std::to_string(a1.pcm.size()) + " peak=" + std::to_string(eng.stats().audio_peak));
            std::vector<int16_t> vpcm;
            int vrate = 0, vch = 0;
            bool vok = eng.debug_play_voice_test(&vpcm, &vrate, &vch);
            report("audio_voice", vok && !vpcm.empty(), "rate=" + std::to_string(vrate) + " ch=" + std::to_string(vch) +
                                                             " samples=" + std::to_string(vpcm.size()));
            std::string rep = eng.patch_report();
            report("patch_report", rep.find("HAISON_PATCH_AUDIT") != std::string::npos && !rep.empty(),
                   "bytes=" + std::to_string(rep.size()));
        }
    } else {
        std::printf("HAISON_SELFTEST note: no game root supplied; real-data checks skipped\n");
    }
    std::printf("HAISON_SELFTEST_SUMMARY pass=%d fail=%d\n", pass, fail);
    return fail ? 1 : 0;
}

void split_ints(const std::string& s, std::vector<int>& out) {
    size_t p = 0;
    while (p < s.size()) {
        size_t c = s.find(',', p);
        std::string item = s.substr(p, c == std::string::npos ? std::string::npos : c - p);
        if (!item.empty()) out.push_back(std::atoi(item.c_str()));
        if (c == std::string::npos) break;
        p = c + 1;
    }
}

}  // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** wargv) {
    std::vector<std::string> args;
    for (int i = 0; i < argc; ++i) {
        int n = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0, nullptr, nullptr);
        std::string s((size_t)n, '\0');
        WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, s.data(), n, nullptr, nullptr);
        s.resize((size_t)n - 1);
        args.push_back(std::move(s));
    }
    std::vector<char*> argv;
    for (auto& s : args) argv.push_back(s.data());
    argc = (int)argv.size();
#else
int main(int argc, char** argv) {
#endif
    std::string root, dump_prefix, out_dir, dump_texts;
    int frames = 200, auto_click = 0, timezone = 0, show_lines = 6;
    std::vector<int> shots, click_frames;
    bool selftest = false, patch_report = false, quiet_log = false, no_glyph = false, story = false, voice_test = false;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string(); };
        if (a == "--frames") frames = std::atoi(next().c_str());
        else if (a == "--auto-click") auto_click = std::atoi(next().c_str());
        else if (a == "--click-frames") split_ints(next(), click_frames);
        else if (a == "--shots") split_ints(next(), shots);
        else if (a == "--dump-prefix") dump_prefix = next();
        else if (a == "--out-dir") out_dir = next();
        else if (a == "--dump-texts") dump_texts = next();
        else if (a == "--timezone") timezone = std::atoi(next().c_str());
        else if (a == "--show-lines") show_lines = std::atoi(next().c_str());
        else if (a == "--selftest") selftest = true;
        else if (a == "--patch-report") patch_report = true;
        else if (a == "--quiet-log") quiet_log = true;
        else if (a == "--no-glyph") no_glyph = true;
        else if (a == "--story") story = true;
        else if (a == "--voice-test") voice_test = true;
        else if (a == "--help" || a == "-h") {
            std::printf("usage: harness_haison <game_dir> [--frames N] [--auto-click K] [--click-frames f1,f2] [--story]\n"
                        "       [--shots f1,f2] [--dump-prefix P] [--out-dir DIR] [--dump-texts FILE] [--patch-report]\n"
                        "       [--timezone 1..3] [--voice-test] [--show-lines N] [--no-glyph] [--selftest] [--quiet-log]\n");
            return 0;
        } else if (root.empty()) root = a;
    }
    if (selftest) return run_selftest(root);
    if (root.empty()) {
        std::fprintf(stderr, "usage: harness_haison <game_dir> [options]\n");
        return 2;
    }
    vgemu::GameSource src = vgemu::make_dir_source(root);
    vgemu::HaisonEngine eng;
    if (!no_glyph) eng.set_glyph_raster(make_unicode_glyph_raster());
    int probe = eng.probe(src);
    std::printf("PROBE=%d\n", probe);
    std::string err;
    if (!eng.start(src, &err)) {
        std::printf("START_FAIL %s\n", err.c_str());
        return 1;
    }
    if (timezone > 0) eng.debug_set_timezone(timezone);
    const auto& st0 = eng.stats();
    std::printf("START_OK product=[%s] title=[%s] encoding=[%s] archives=%d scripts=%d/%d mess_lines=%d\n",
                eng.product().c_str(), eng.title_text().c_str(), st0.encoding.c_str(), st0.archives,
                st0.scripts_loaded, st0.scripts_total, st0.mess_lines);
    if (story) {
        bool ok = eng.debug_set_story(true);
        std::printf("DEBUG_STORY ok=%d script=[%s] lines=%d speaker=[%s] text=[%s]\n", ok ? 1 : 0,
                    eng.current_script().c_str(), eng.current_trace() ? (int)eng.current_trace()->lines.size() : 0,
                    eng.speaker().c_str(), eng.message_text().c_str());
    }
    if (voice_test) {
        std::vector<int16_t> vpcm;
        int vr = 0, vc = 0;
        bool ok = eng.debug_play_voice_test(&vpcm, &vr, &vc);
        int pk = 0;
        for (int16_t s : vpcm) { int v = s < 0 ? -s : s; if (v > pk) pk = v; }
        std::printf("VOICE_TEST ok=%d rate=%d ch=%d samples=%d peak=%d\n", ok ? 1 : 0, vr, vc, (int)vpcm.size(), pk);
    }
    if (!dump_texts.empty()) {
        std::string all = eng.dump_all_texts();
        bool wr = vgemu::write_file_utf8(dump_texts, all.data(), all.size());
        std::printf("TEXTS_DUMP file=%s wrote=%d bytes=%d lines=%d\n", dump_texts.c_str(), wr ? 1 : 0, (int)all.size(),
                    (int)std::count(all.begin(), all.end(), '\n'));
    }
    if (show_lines > 0) {
        int shown = 0;
        for (const auto& tr : eng.script_traces()) {
            if (tr.file.rfind("z_", 0) == 0 || tr.lines.empty() || tr.file.find("staff") != std::string::npos) continue;
            std::printf("SCRIPT_SAMPLE id=[%s] file=[%s] mess=%d lines=%d\n", tr.id.c_str(), tr.file.c_str(), tr.mess_count,
                        (int)tr.lines.size());
            for (size_t i = 0; i < tr.lines.size() && shown < show_lines; ++i, ++shown) {
                std::printf("  SAMPLE line=%d name_id=%d speaker=[%s] mess=%d%s text=[%s]\n", tr.lines[i].line,
                            tr.lines[i].name_id, tr.lines[i].speaker.c_str(), tr.lines[i].mess_id,
                            tr.lines[i].is_option ? " (opt)" : "", tr.lines[i].text.c_str());
            }
            break;
        }
    }
    std::vector<int> shot_hashes;
    int steps_with_audio = 0, audio_peak = 0;
    uint32_t prev_hash = 0;
    int distinct_frames = 0;
    bool exited = false;
    for (int f = 1; f <= frames; ++f) {
        if (std::find(click_frames.begin(), click_frames.end(), f) != click_frames.end()) eng.debug_click();
        if (auto_click > 0 && f % auto_click == 0) eng.debug_click();
        vgemu::Frame frame;
        vgemu::AudioChunk audio;
        bool rc = eng.step(frame, audio);
        uint32_t h = frame.rgba.empty() ? 0 : frame_hash(frame);
        if (h != prev_hash) { ++distinct_frames; prev_hash = h; }
        if (!audio.pcm.empty()) {
            int pk = 0;
            for (int16_t s : audio.pcm) { int v = s < 0 ? -s : s; if (v > pk) pk = v; }
            if (pk > 0) { ++steps_with_audio; if (pk > audio_peak) audio_peak = pk; }
        }
        for (int s : shots) {
            if (s == f) {
                std::string path = (dump_prefix.empty() ? ("shot_" + std::to_string(f)) : dump_prefix + "_" + std::to_string(f)) + ".png";
                bool ok = save_rgba_png(path, frame.width, frame.height, frame.rgba.data());
                std::printf("SHOT frame=%d path=%s %s hash=%08x phase=%d\n", f, path.c_str(), ok ? "SAVED" : "FAIL", h,
                            eng.phase());
            }
        }
        if (!rc) { exited = true; std::printf("EXITED frame=%d\n", f); break; }
    }
    const auto& st = eng.stats();
    std::printf("FRAMES=%d DISTINCT_FRAMES=%d EXITED=%d\n", frames, distinct_frames, exited ? 1 : 0);
    std::printf("FINAL phase=%d script=[%s] message_index=%d line=%d mess=%d speaker=[%s] text=[%s]\n", eng.phase(),
                eng.current_script().c_str(), eng.message_index(), eng.current_line_no(), eng.current_mess_id(),
                eng.speaker().c_str(), eng.message_text().c_str());
    std::printf("STATS_ARCHIVES archives=%d entries=%d data_entries=%d db_sheets=%d\n", st.archives, st.archive_entries,
                st.data_entries, st.db_sheets);
    std::printf("STATS_DB scripts_total=%d name_entries=%d bg_entries=%d bgm_entries=%d\n", st.scripts_total,
                st.name_entries, st.bg_entries, st.bgm_entries);
    std::printf("STATS_SCRIPTS loaded=%d with_mess=%d mismatch=%d mess_lines=%d text_instructions=%d options=%d encoding=%s\n",
                st.scripts_loaded, st.scripts_with_mess, st.scripts_mismatch, st.mess_lines, st.text_instructions,
                st.option_instructions, st.encoding.c_str());
    std::printf("STATS_TEXT shown=%d choices=%d decode_failed=%d cfg_decodes=%d config_font_used=%d\n", st.text_shown,
                st.choices_shown, st.text_decode_failed, st.config_encoding_used, st.config_font_used);
    std::printf("STATS_IMAGES decoded=%d failed=%d title_images=%d title_bg=%d bg_layers=%d\n", st.images_decoded,
                st.images_failed, st.title_images, st.title_bg_loaded, st.bg_layers_loaded);
    std::printf("STATS_AUDIO title_bgm=[%s] plays=%d decode_failed=%d steps=%d peak=%d voice_decoded=%d\n",
                st.title_bgm.c_str(), st.title_bgm_plays, st.audio_decode_failed, st.audio_steps, st.audio_peak,
                st.voice_decoded);
    std::printf("STATS_PATCH evb_containers=%d evb_entries=%d evb_db_overrides=%d evb_script_overrides=%d evb_configure=%d\n", st.evb_containers, st.evb_entries, st.evb_db_overrides, st.evb_script_overrides, st.evb_configure ? 1 : 0);
    std::printf("STATS_FRAMES total=%d title=%d story=%d\n", st.frames_total, st.title_frames, st.story_frames);
    std::printf("AUDIO_HARNESS steps_with_audio=%d peak=%d\n", steps_with_audio, audio_peak);
    std::string rep = eng.patch_report();
    if (patch_report) {
        std::printf("---- PATCH REPORT ----\n%s", rep.c_str());
    }
    if (!out_dir.empty()) {
        vgemu::ensure_dir_utf8(out_dir);
        const std::string& log = eng.log_text();
        vgemu::write_file_utf8(out_dir + "/run.log", log.data(), log.size());
        vgemu::write_file_utf8(out_dir + "/patch_report.txt", rep.data(), rep.size());
        std::string all = eng.dump_all_texts();
        vgemu::write_file_utf8(out_dir + "/dump_texts.tsv", all.data(), all.size());
    }
    if (!quiet_log) {
        std::printf("---- LOG (tail) ----\n");
        const std::string& log = eng.log_text();
        size_t start = log.size() > 8000 ? log.size() - 8000 : 0;
        std::printf("%s", log.substr(start).c_str());
    }
    return 0;
}
