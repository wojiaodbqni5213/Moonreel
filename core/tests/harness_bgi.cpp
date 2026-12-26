// Standalone BGI/Ethornell format/runtime harness (round 5).
// Usage: harness_bgi.exe <game_dir> [options]
//   --frames N --dump-prefix P      legacy frame loop (Enter at frames 1..2)
//   --inspect NAME                  read resource through overlay + decode summary
//   --dump-image NAME PATH          decode one BGI image to PNG
//   --lang xx                       select language pack (sc/tc/jp/en/kr)
//   --demo-dir DIR --demo-count N   scripted title/story tour saving PNGs
//   --save-test                     (with --demo) quick-save/Load round trip
//   --bp-test                       synthetic BP (._bp) core VM self-test
//   --bp-inspect NAME [budget] [exec]  decode/count real BP script (exec = trace VM)
//   --encoding-test                 per-string BGI/legacy encoding tests
#include "vgemu/bgi_engine.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "vgemu/engine.h"
#include "vgemu/fsutil.h"
#include "vgemu/overlay.h"

namespace {
std::string arg_utf8(const char* s) {
    if (!s) return {};
#ifdef _WIN32
    int n = MultiByteToWideChar(CP_ACP, 0, s, -1, nullptr, 0);
    if (n <= 1) return s;
    std::wstring w((size_t)n, L'\0'); MultiByteToWideChar(CP_ACP, 0, s, -1, w.data(), n);
    int m = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (m <= 1) return s;
    std::string out((size_t)m, '\0'); WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, out.data(), m, nullptr, nullptr);
    out.resize((size_t)m - 1); return out;
#else
    return s;
#endif
}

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
    out.insert(out.end(), type, type + 4); out.insert(out.end(), data.begin(), data.end());
    put_be32(out, crc32_bytes(out.data() + begin, out.size() - begin));
}
bool save_rgba_png(const std::string& path, int width, int height, const uint8_t* rgba) {
    if (width <= 0 || height <= 0 || !rgba) return false;
    std::vector<uint8_t> raw; raw.reserve((size_t)height * ((size_t)width * 3 + 1));
    for (int y = 0; y < height; ++y) {
        raw.push_back(0);
        for (int x = 0; x < width; ++x) {
            const uint8_t* px = rgba + ((size_t)y * width + x) * 4;
            raw.push_back(px[0]); raw.push_back(px[1]); raw.push_back(px[2]);
        }
    }
    std::vector<uint8_t> z = {0x78, 0x01}; size_t pos = 0;
    while (pos < raw.size()) {
        const size_t n = std::min<size_t>(65535, raw.size() - pos);
        z.push_back(pos + n == raw.size() ? 1 : 0);
        z.push_back((uint8_t)n); z.push_back((uint8_t)(n >> 8));
        z.push_back((uint8_t)~n); z.push_back((uint8_t)(~n >> 8));
        z.insert(z.end(), raw.begin() + pos, raw.begin() + pos + n); pos += n;
    }
    uint32_t a = 1, b = 0; for (uint8_t c : raw) { a = (a + c) % 65521; b = (b + a) % 65521; }
    put_be32(z, (b << 16) | a);
    std::vector<uint8_t> out = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
    std::vector<uint8_t> ihdr; put_be32(ihdr, (uint32_t)width); put_be32(ihdr, (uint32_t)height);
    ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0});
    png_chunk(out, "IHDR", ihdr); png_chunk(out, "IDAT", z); png_chunk(out, "IEND", {});
    return vgemu::write_file_utf8(path, out.data(), out.size());
}
void save_frame(const std::string& path, const vgemu::Frame& f) {
    if (f.width <= 0 || f.height <= 0 || f.rgba.size() < (size_t)f.width * f.height * 4) return;
    save_rgba_png(path, f.width, f.height, f.rgba.data());
}
bool decode_hex(const std::string& hex, std::vector<uint8_t>& out) {
    if (hex.size() % 2) return false;
    auto digit = [](char c) { if (c >= '0' && c <= '9') return c - '0'; if (c >= 'a' && c <= 'f') return c - 'a' + 10; if (c >= 'A' && c <= 'F') return c - 'A' + 10; return -1; };
    out.clear(); out.reserve(hex.size() / 2);
    for (size_t i = 0; i < hex.size(); i += 2) { const int hi = digit(hex[i]), lo = digit(hex[i + 1]); if (hi < 0 || lo < 0) return false; out.push_back((uint8_t)((hi << 4) | lo)); }
    return true;
}
int run_encoding_test() {
    struct Case { const char* name; const char* hex; const char* layer; const char* expected; } cases[] = {
        {"gbk_patch_ui", "BF AA CA BC D3 CE CF B7", "loose-patch:patch", "开始游戏"},
        {"gbk_patch_dialogue", "D7 DC B1 E0 CE AA CE D2 CD CB B8 DF C9 D5", "loose-patch:patch", "总编为我退高烧"},
        {"cp932_native", "94 AD 8F EE", "data02000.arc", "発情"},
        {"utf8_per_string", "E6 B5 8B E8 AF 95", "loose-patch:patch", "测试"},
        {"utf16le_bom", "FF FE 2D 4E 87 65 4B 6D D5 8B", "data02000.arc", "中文测试"},
        {"utf16be_bom", "FE FF 4E 2D 65 87", "loose-patch:patch", "中文"},
        {"utf16le_zero_extended", "41 00 42 00 43 00", "data02000.arc", "ABC"},
    };
    int failed = 0;
    for (const auto& c : cases) {
        std::string hex(c.hex); hex.erase(std::remove(hex.begin(), hex.end(), ' '), hex.end());
        std::vector<uint8_t> bytes; decode_hex(hex, bytes);
        const std::string actual = vgemu::bgi_decode_text(bytes.data(), bytes.size(), c.layer);
        const bool ok = actual == c.expected;
        if (!ok) ++failed;
        std::printf("ENCODING_TEST name=%s status=%s layer=%s expected=[%s] actual=[%s]\n", c.name, ok ? "PASS" : "FAIL",
                    c.layer, c.expected, actual.c_str());
    }
    std::printf("ENCODING_TEST_SUMMARY total=7 failed=%d\n", failed);
    return failed ? 1 : 0;
}

const vgemu::BgiHotZone* find_zone(const std::vector<vgemu::BgiHotZone>& z, const std::string& id) {
    for (const auto& x : z) if (x.id == id) return &x;
    return nullptr;
}
void print_stats(const vgemu::BgiEngine& engine, const char* tag) {
    const auto& s = engine.stats();
    std::printf("%s lang=%s scenes=%d messages=%d localized=%d fallback=%d names_localized=%d bcs_instructions=%d bcs_yields=%d bcs_unsupported=%d voices=%d se=%d bgm_tracks=%d movies_skipped=%d images_decoded=%d images_failed=%d images_evicted=%d layers_drawn=%d localizations_loaded=%d bp_tests=%d bp_decoded=%d bp_executed=%d story_done=%d exited=%d\n",
                tag, s.language.c_str(), s.scenes, s.messages, s.text_localized, s.text_fallback, s.names_localized,
                s.bcs_instructions, s.bcs_yields, s.bcs_unsupported, s.voices_decoded, s.se_decoded, s.bgm_tracks,
                s.movies_skipped, s.images_decoded, s.images_failed, s.images_evicted, s.layers_drawn,
                s.localizations_loaded, s.bp_tests_run, s.bp_decoded_ops, s.bp_executed, engine.story_done() ? 1 : 0,
                engine.exited() ? 1 : 0);
    std::printf("%s_R6 chapters=%d/%d chapter=%s saves_written=%d saves_loaded=%d slots_found=%d otf_fonts=%d font_face=[%s] glyphs=%d halfwidth=%d kinsoku=%d bp_abi=%d bp_sel_calls=%d\n",
                tag, s.chapters_completed, s.chapters_total, s.current_chapter.c_str(), s.saves_written, s.saves_loaded,
                s.save_slots_found, s.otf_fonts_loaded, s.font_face.c_str(), s.glyphs_rasterized, s.halfwidth_chars,
                s.kinsoku_moves, s.bp_selectors_abi, s.bp_selector_calls);
    std::printf("%s_CFG present=%d enc=[%s] enc_src=%s decode_override=%d decode_fallback=%d font_src=%s font=[%s] font_applied=%d external_raster=%d\n",
                tag, s.cfg_present ? 1 : 0, s.cfg_encoding.c_str(), s.cfg_encoding_source.c_str(), s.cfg_decode_override,
                s.cfg_decode_fallback, s.cfg_font_source.c_str(), s.cfg_font_path.c_str(), s.cfg_font_applied ? 1 : 0,
                s.external_raster ? 1 : 0);
    std::printf("%s_R12 bp_title_frames=%d bp_title_executed=%d bp_title_bitmaps=%d bp_title_blits=%d bp_title_sprites=%d bp_title_windows=%d bp_title_items=%d bp_title_polls=%d bp_title_events=%d bp_title_clicks=%d bp_title_start_hits=%d bp_title_visible=%d movies_played=%d movie_frames=%d movie=%s movie_size=%dx%d\n",
                tag, s.bp_title_frames, s.bp_title_executed, s.bp_title_bitmaps, s.bp_title_blits, s.bp_title_sprites,
                s.bp_title_windows, s.bp_title_items, s.bp_title_polls, s.bp_title_events, s.bp_title_clicks,
                s.bp_title_start_hits, s.bp_title_visible ? 1 : 0, s.movies_played, s.movie_frames, s.movie_name.c_str(),
                s.movie_width, s.movie_height);
}
void print_zone(const char* tag, const vgemu::BgiHotZone* z) {
    if (!z) { std::printf("%s MISSING\n", tag); return; }
    std::printf("%s id=%s x=%d y=%d w=%d h=%d center=%d,%d\n", tag, z->id.c_str(), z->x, z->y, z->w, z->h,
                z->x + z->w / 2, z->y + z->h / 2);
}
}  // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** wargv) {
    std::vector<std::string> args;
    for (int i = 0; i < argc; ++i) {
        int n = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0, nullptr, nullptr);
        std::string s((size_t)n, '\0'); WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, s.data(), n, nullptr, nullptr);
        s.resize((size_t)n - 1); args.push_back(std::move(s));
    }
    std::vector<char*> argv; for (auto& s : args) argv.push_back(s.data());
    argc = (int)argv.size();
#else
int main(int argc, char** argv) {
#endif
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--encoding-test") == 0) return run_encoding_test();
        if (std::strcmp(argv[i], "--bp-test") == 0) {
            std::string rep; int checks = 0;
            const int failed = vgemu::BgiEngine::bp_self_test(&rep, &checks);
            std::printf("%sBP_TEST checks=%d failed=%d\n", rep.c_str(), checks, failed);
            return failed ? 1 : 0;
        }
    }
    if (argc < 2) {
        std::fprintf(stderr, "usage: harness_bgi <game_dir> [options]\n");
        return 2;
    }
    const std::string root = arg_utf8(argv[1]);
    int max_frames = 120, frames = 0;
    std::string dump_prefix, lang, demo_dir, demo_script, save_dir;
    int demo_count = 0;
    bool save_test = false, demo_all = false, disk_write = false, disk_load = false, no_auto_next = false, no_shots = false;
    bool disk3_write = false, disk3_load = false;
    bool title_flow = false;
    std::string title_flow_dir, movie_test, movie_dir;
    int title_flow_frames = 3, movie_frames = 45, movie_every = 10;
    int auto_play_frames = 0, auto_play_movie_frames = 30;
    std::vector<std::string> inspect;
    std::vector<std::pair<std::string, std::string>> dump_images;
    std::vector<std::pair<std::string, std::string>> extracts;
    std::vector<std::pair<std::string, std::pair<int, bool>>> bp_inspects;  // name -> (budget, exec)
    for (int i = 2; i < argc; ++i) {
        if (std::strcmp(argv[i], "--frames") == 0 && i + 1 < argc) max_frames = std::max(1, std::atoi(argv[++i]));
        else if (std::strcmp(argv[i], "--dump-prefix") == 0 && i + 1 < argc) dump_prefix = arg_utf8(argv[++i]);
        else if (std::strcmp(argv[i], "--lang") == 0 && i + 1 < argc) lang = arg_utf8(argv[++i]);
        else if (std::strcmp(argv[i], "--inspect") == 0 && i + 1 < argc) inspect.push_back(arg_utf8(argv[++i]));
        else if (std::strcmp(argv[i], "--dump-image") == 0 && i + 2 < argc) {
            const std::string image_name = arg_utf8(argv[++i]);
            const std::string image_path = arg_utf8(argv[++i]);
            dump_images.emplace_back(image_name, image_path);
        } else if (std::strcmp(argv[i], "--extract") == 0 && i + 2 < argc) {
            const std::string res_name = arg_utf8(argv[++i]);
            const std::string res_path = arg_utf8(argv[++i]);
            extracts.emplace_back(res_name, res_path);
        } else if (std::strcmp(argv[i], "--demo-dir") == 0 && i + 1 < argc) demo_dir = arg_utf8(argv[++i]);
        else if (std::strcmp(argv[i], "--demo-count") == 0 && i + 1 < argc) demo_count = std::max(1, std::atoi(argv[++i]));
        else if (std::strcmp(argv[i], "--script") == 0 && i + 1 < argc) demo_script = arg_utf8(argv[++i]);
        else if (std::strcmp(argv[i], "--save-test") == 0) save_test = true;
        else if (std::strcmp(argv[i], "--demo-all") == 0) demo_all = true;
        else if (std::strcmp(argv[i], "--save-dir") == 0 && i + 1 < argc) save_dir = arg_utf8(argv[++i]);
        else if (std::strcmp(argv[i], "--disk-write") == 0) disk_write = true;
        else if (std::strcmp(argv[i], "--disk-load") == 0) disk_load = true;
        else if (std::strcmp(argv[i], "--disk3-write") == 0) disk3_write = true;
        else if (std::strcmp(argv[i], "--disk3-load") == 0) disk3_load = true;
        else if (std::strcmp(argv[i], "--no-auto-next") == 0) no_auto_next = true;
        else if (std::strcmp(argv[i], "--no-shots") == 0) no_shots = true;
        else if (std::strcmp(argv[i], "--title-flow") == 0) { title_flow = true; if (i + 1 < argc && argv[i + 1][0] != '-') title_flow_dir = arg_utf8(argv[++i]); }
        else if (std::strcmp(argv[i], "--title-flow-frames") == 0 && i + 1 < argc) title_flow_frames = std::max(0, std::atoi(argv[++i]));
        else if (std::strcmp(argv[i], "--movie-test") == 0 && i + 1 < argc) movie_test = arg_utf8(argv[++i]);
        else if (std::strcmp(argv[i], "--movie-frames") == 0 && i + 1 < argc) movie_frames = std::max(1, std::atoi(argv[++i]));
        else if (std::strcmp(argv[i], "--movie-every") == 0 && i + 1 < argc) movie_every = std::max(0, std::atoi(argv[++i]));
        else if (std::strcmp(argv[i], "--movie-dir") == 0 && i + 1 < argc) movie_dir = arg_utf8(argv[++i]);
        else if (std::strcmp(argv[i], "--auto-play") == 0 && i + 1 < argc) auto_play_frames = std::max(0, std::atoi(argv[++i]));
        else if (std::strcmp(argv[i], "--auto-play-movie-frames") == 0 && i + 1 < argc) auto_play_movie_frames = std::max(1, std::atoi(argv[++i]));
        else if (std::strcmp(argv[i], "--bp-inspect") == 0 && i + 1 < argc) {
            std::string name = arg_utf8(argv[++i]); int budget = 20000; bool exec = false;
            if (i + 1 < argc && argv[i + 1][0] >= '0' && argv[i + 1][0] <= '9') budget = std::atoi(argv[++i]);
            if (i + 1 < argc && std::strcmp(argv[i + 1], "exec") == 0) { exec = true; ++i; }
            bp_inspects.push_back({name, {budget, exec}});
        }
    }
    vgemu::GameSource src = vgemu::make_dir_source(root);
    vgemu::BgiEngine engine;
    int probe = engine.probe(src);
    std::printf("PROBE %d\n", probe);
    std::string err;
    if (!engine.start(src, &err)) { std::printf("START FAIL %s\n", err.c_str()); return 1; }
    std::printf("START OK title=%s archives=%d entries=%d scripts=%d hvl_archives=%d size=%dx%d\n",
                engine.stats().game_title.c_str(), engine.stats().archives, engine.stats().entries,
                engine.stats().scripts, engine.stats().hvl_ordered_archives, engine.stats().width, engine.stats().height);
    if (!lang.empty()) { if (!engine.set_language(lang)) { std::printf("LANG invalid: %s\n", lang.c_str()); return 2; } }
    std::printf("LANG %s\n", engine.language().c_str());
    if (!save_dir.empty()) engine.set_save_dir(save_dir);
    if (no_auto_next) engine.set_auto_chapters(false);
    for (const auto& item : bp_inspects) {
        const vgemu::BgiBpResult r = engine.bp_inspect(item.first, item.second.first, item.second.second);
        std::printf("BP_INSPECT script=%s ok=%d bytes=%d header=%d code_end=%d instructions=%d natives=%d selector_known=%d executed=%d unsupported=%d stopped_unsupported=%d stopped_budget=%d clean_ret=%d yielded=%d loops=%d threads=%d calls=%d rets=%d yields_seen=%d modules=%d modules_called=%d sentences=%d namespaces=%d messages=%d utf8_mode=%d error=[%s]\n",
                    item.first.c_str(), r.ok ? 1 : 0, r.bytes, r.header_size, r.code_end, r.instructions, r.natives, r.selector_known,
                    r.executed, r.unsupported, r.stopped_on_unsupported ? 1 : 0, r.stopped_on_budget ? 1 : 0,
                    r.halted_clean ? 1 : 0, r.yielded ? 1 : 0, r.loops_detected, r.threads_started,
                    r.code_calls, r.code_rets, r.yields_seen, r.modules_loaded, r.modules_called, r.sentences_registered,
                    r.namespaces_registered, r.messages_seen, r.native_utf8_mode, r.error.c_str());
        std::printf("BP_SCHED script=%s passes=%d resumes=%d switches=%d preemptions=%d threads_active=%d threads_done=%d tick=%d msg_enq=%d msg_deq=%d\n",
                    item.first.c_str(), r.sim_passes, r.sim_resumes, r.sim_switches, r.sim_preemptions, r.threads_active,
                    r.threads_done, r.sim_tick, r.msg_enqueued, r.msg_dequeued);
        if (!r.selector_hits.empty()) std::printf("BP_SELECTOR_HITS script=%s hits=%s\n", item.first.c_str(), r.selector_hits.c_str());
        if (!r.trace.empty()) std::printf("BP_TRACE_BEGIN\n%sBP_TRACE_END\n", r.trace.c_str());
        if (!r.tail.empty()) std::printf("BP_TAIL script=%s tail=%s\n", item.first.c_str(), r.tail.c_str());
        if (!r.observations.empty()) std::printf("BP_OBSERVATIONS_BEGIN script=%s\n%sBP_OBSERVATIONS_END\n", item.first.c_str(), r.observations.c_str());
    }
    for (const auto& name : inspect) {
        std::vector<uint8_t> raw; vgemu::OverlayReadProvenance origin;
        if (!engine.read_resource(name, raw, &origin)) { std::printf("INSPECT %s read=MISS\n", name.c_str()); continue; }
        std::printf("INSPECT %s read=OK bytes=%zu layer=%s priority=%d\n", name.c_str(), raw.size(), origin.layer.c_str(), origin.priority);
        bool printable = !raw.empty() && raw.size() <= 256;
        for (uint8_t byte : raw) if (byte < 0x20 || byte > 0x7e) { printable = false; break; }
        if (printable) std::printf("INSPECT_ASCII %s text=%.*s\n", name.c_str(), (int)raw.size(), (const char*)raw.data());
        vgemu::BgiImage image; std::string image_error;
        if (vgemu::bgi_image_decode(raw.data(), raw.size(), image, &image_error)) {
            int alpha_min = 255, alpha_max = 0;
            for (size_t i = 3; i < image.rgba.size(); i += 4) { alpha_min = std::min(alpha_min, (int)image.rgba[i]); alpha_max = std::max(alpha_max, (int)image.rgba[i]); }
            std::printf("INSPECT_IMAGE %s status=OK size=%dx%d bpp=%d alpha_range=%d..%d\n", name.c_str(), image.width, image.height, image.bpp, alpha_min, alpha_max);
        } else
            std::printf("INSPECT_IMAGE %s status=UNSUPPORTED reason=%s\n", name.c_str(), image_error.c_str());
    }
    for (const auto& item : dump_images) {
        std::vector<uint8_t> raw; vgemu::OverlayReadProvenance origin;
        vgemu::BgiImage image; std::string image_error;
        if (!engine.read_resource(item.first, raw, &origin) ||
            !vgemu::bgi_image_decode(raw.data(), raw.size(), image, &image_error)) {
            std::printf("DUMP_IMAGE %s status=FAIL reason=%s\n", item.first.c_str(), image_error.c_str());
            continue;
        }
        const bool ok = save_rgba_png(item.second, image.width, image.height, image.rgba.data());
        std::printf("DUMP_IMAGE %s status=%s path=%s size=%dx%d bpp=%d\n", item.first.c_str(), ok ? "OK" : "WRITE_FAIL",
                    item.second.c_str(), image.width, image.height, image.bpp);
    }
    for (const auto& item : extracts) {
        std::vector<uint8_t> raw; vgemu::OverlayReadProvenance origin;
        if (!engine.read_resource(item.first, raw, &origin)) { std::printf("EXTRACT %s status=MISS\n", item.first.c_str()); continue; }
        const bool ok = vgemu::write_file_utf8(item.second, raw.data(), raw.size());
        std::printf("EXTRACT %s status=%s bytes=%zu layer=%s path=%s\n", item.first.c_str(), ok ? "OK" : "WRITE_FAIL", raw.size(), origin.layer.c_str(), item.second.c_str());
    }
    if (auto_play_frames > 0) {
        // Round 12: auto player — click START on the title, advance scenario messages,
        // and let scenario-triggered MPEG-1 movies run N frames before skipping.
        vgemu::Frame frame; vgemu::AudioChunk audio;
        if (!movie_dir.empty()) vgemu::ensure_dir_utf8(movie_dir);
        bool started_story = false, in_movie = false;
        int shown_movie_frames = 0, movie_start_count = 0, last_msg = -1, frames_run = 0;
        for (int f = 0; f < auto_play_frames; ++f) {
            const bool ok = engine.step(frame, audio);
            if (!ok) break;
            ++frames_run;
            if (f == 0) {
                auto zones = engine.hotzones();
                const vgemu::BgiHotZone* zs = find_zone(zones, "menu:start");
                if (zs) engine.set_pointer(zs->x + zs->w / 2, zs->y + zs->h / 2);
            }
            if (f == 1) engine.input(0, true);
            if (f == 2) engine.input(0, false);
            if (f == 3) {
                started_story = engine.in_story();
                std::printf("AUTOPLAY start_click in_story=%d title_bp_visible=%d status=%s\n", started_story ? 1 : 0, engine.title_bp_visible() ? 1 : 0, engine.status_text().c_str());
            }
            if (f <= 3) continue;
            if (engine.movie_active()) {
                if (!in_movie) { in_movie = true; ++movie_start_count; shown_movie_frames = 0; std::printf("AUTOPLAY movie_begin n=%d resource=%s at_frame=%d\n", movie_start_count, engine.stats().movie_name.c_str(), f); }
                ++shown_movie_frames;
                if (shown_movie_frames == 1 || shown_movie_frames % 10 == 0) {
                    int w = 0, h = 0, dec = 0; engine.movie_frame_info(w, h, dec);
                    size_t nb = 0; const size_t npx = (size_t)frame.width * (size_t)frame.height;
                    for (size_t p = 0; p < npx; ++p) { const uint8_t* px = &frame.rgba[p * 4]; if (px[0] || px[1] || px[2]) ++nb; }
                    std::printf("AUTOPLAY movie_frame n=%d shown=%d src=%dx%d decoded=%d nonblack=%.4f status=%s\n", movie_start_count, shown_movie_frames, w, h, dec, (double)nb / (double)std::max<size_t>(1, npx), engine.status_text().c_str());
                    if (!movie_dir.empty()) { char nm[64]; std::snprintf(nm, sizeof nm, "story_movie%d_%03d.png", movie_start_count, shown_movie_frames); save_frame(movie_dir + "/" + nm, frame); }
                }
                if (shown_movie_frames >= auto_play_movie_frames) { engine.input(0, true); engine.input(0, false); std::printf("AUTOPLAY movie_skip_click n=%d at_shown=%d\n", movie_start_count, shown_movie_frames); }
            } else {
                if (in_movie) {
                    in_movie = false;
                    std::printf("AUTOPLAY movie_end n=%d shown_frames=%d stats_movie_frames=%d stats_movies_played=%d messages=%d\n", movie_start_count, shown_movie_frames, engine.stats().movie_frames, engine.stats().movies_played, engine.stats().messages);
                }
                if (engine.in_story()) { engine.input(0, true); engine.input(0, false); }
                const int m = engine.stats().messages;
                if (m != last_msg) { last_msg = m; std::printf("AUTOPLAY msg n=%d speaker=[%s] text=[%s]\n", m, engine.current_speaker().c_str(), engine.current_message().c_str()); }
            }
        }
        if (!movie_dir.empty()) save_frame(movie_dir + "/autoplay_last.png", frame);
        print_stats(engine, "AUTOPLAY_STATS");
        std::printf("AUTOPLAY_SUMMARY frames_run=%d in_story=%d messages=%d movies_played=%d movie_frames=%d movie_starts=%d game_movies_skipped=%d\n",
                    frames_run, engine.in_story() ? 1 : 0, engine.stats().messages, engine.stats().movies_played, engine.stats().movie_frames, movie_start_count, engine.stats().movies_skipped);
        return 0;
    }
    if (title_flow) {
        // Round 12: title._bp live flow — live BP title VM -> visible title from its own
        // window/sprite graph -> click on its icon-input item -> story正文.
        vgemu::Frame frame; vgemu::AudioChunk audio;
        engine.set_pointer(0, 0);
        bool ok = engine.step(frame, audio);
        std::printf("TITLE_BP %s\n", engine.title_bp_summary().c_str());
        std::printf("TITLE_VISIBLE_FROM_BP %d stepped=%d status=%s\n", engine.title_bp_visible() ? 1 : 0, ok ? 1 : 0, engine.status_text().c_str());
        auto zones = engine.hotzones();
        std::printf("TITLE_ZONES count=%zu source=adapter_layout (title._bp icon-input items parsed=%d; their rects reference unallocated internal bitmap slots 0x4xx)\n",
                    zones.size(), engine.stats().bp_title_items);
        for (const auto& z : zones) std::printf("TITLE_ZONE id=%s x=%d y=%d w=%d h=%d\n", z.id.c_str(), z.x, z.y, z.w, z.h);
        if (!title_flow_dir.empty()) { vgemu::ensure_dir_utf8(title_flow_dir); save_frame(title_flow_dir + "/title_bp_before_click.png", frame); }
        const vgemu::BgiHotZone* zs = find_zone(zones, "menu:start");
        if (!zs) { std::printf("TITLE_FLOW FAIL no menu:start zone in title._bp item table\n"); return 1; }
        const int cx = zs->x + zs->w / 2, cy = zs->y + zs->h / 2;
        engine.set_pointer(cx, cy);
        engine.step(frame, audio);
        if (!title_flow_dir.empty()) save_frame(title_flow_dir + "/title_bp_hover_start.png", frame);
        engine.input(0, true);
        engine.input(0, false);
        const bool stepped = engine.step(frame, audio);
        if (!title_flow_dir.empty()) save_frame(title_flow_dir + "/title_bp_after_click.png", frame);
        std::printf("TITLE_CLICK at=%d,%d stepped=%d in_story=%d status=%s speaker=[%s] text=[%s]\n", cx, cy, stepped ? 1 : 0,
                    engine.in_story() ? 1 : 0, engine.status_text().c_str(), engine.current_speaker().c_str(), engine.current_message().c_str());
        for (int i = 0; i < title_flow_frames && engine.in_story(); ++i) {
            engine.input(0, true); engine.input(0, false); engine.step(frame, audio);
            const int idx = engine.message_log().empty() ? -1 : engine.message_log().back().index;
            std::printf("TITLE_STORY msg=%d speaker=[%s] text=[%s]\n", idx, engine.current_speaker().c_str(), engine.current_message().c_str());
        }
        if (!title_flow_dir.empty()) save_frame(title_flow_dir + "/title_bp_story.png", frame);
        std::printf("TITLE_BP_AFTER %s\n", engine.title_bp_summary().c_str());
        print_stats(engine, "TITLE_FLOW_STATS");
        std::printf("TITLE_FLOW_RESULT in_story=%d messages=%d localized=%d bp_title_visible=%d clicks=%d start_hits=%d\n",
                    engine.in_story() ? 1 : 0, engine.stats().messages, engine.stats().text_localized, engine.title_bp_visible() ? 1 : 0,
                    engine.stats().bp_title_clicks, engine.stats().bp_title_start_hits);
        return engine.in_story() ? 0 : 1;
    }
    if (movie_test.empty() && !movie_dir.empty() && false) {}
    if (!movie_test.empty()) {
        // Round 12: MPEG-1 Program Stream from the overlay through core mpeg_video
        // (pl_mpeg). Each engine frame advances the source at fps/30 and blits BGRA.
        vgemu::Frame frame; vgemu::AudioChunk audio;
        if (!movie_dir.empty()) vgemu::ensure_dir_utf8(movie_dir);
        const bool started = engine.play_movie(movie_test);
        std::printf("MOVIE_START resource=%s ok=%d movie_active=%d\n", movie_test.c_str(), started ? 1 : 0, engine.movie_active() ? 1 : 0);
        if (!started) { print_stats(engine, "MOVIE_STATS"); return 1; }
        int shown = 0, last_decoded = 0, max_w = 0, max_h = 0, nonblack_frames = 0;
        uint64_t distinct = 1469598103934665603ULL;
        for (int i = 0; i < movie_frames && engine.movie_active(); ++i) {
            if (!engine.step(frame, audio)) break;
            ++shown;
            uint64_t dh = 1469598103934665603ULL;
            size_t nb = 0;
            const size_t npx = (size_t)frame.width * (size_t)frame.height;
            for (size_t p = 0; p < npx; ++p) { const uint8_t* px = &frame.rgba[p * 4]; if (px[0] || px[1] || px[2]) ++nb; }
            for (uint8_t byte : frame.rgba) { dh ^= byte; dh *= 1099511628211ULL; distinct ^= byte; distinct *= 1099511628211ULL; }
            int w = 0, h = 0, dec = 0;
            const bool info = engine.movie_frame_info(w, h, dec);
            if (info) { max_w = std::max(max_w, w); max_h = std::max(max_h, h); last_decoded = dec; }
            const bool nonblack = nb > npx / 100;
            if (nonblack) ++nonblack_frames;
            if (i == 0 || (movie_every > 0 && (i % movie_every) == 0) || !engine.movie_active()) {
                std::printf("MOVIE frame=%d size=%dx%d src=%dx%d decoded=%d nonblack=%.4f frame_hash=%016llx status=%s\n", i, frame.width, frame.height,
                            w, h, dec, (double)nb / (double)std::max<size_t>(1, npx), (unsigned long long)dh, engine.status_text().c_str());
                if (!movie_dir.empty()) { char nm[64]; std::snprintf(nm, sizeof nm, "movie_%04d.png", i); save_frame(movie_dir + "/" + nm, frame); }
            }
        }
        print_stats(engine, "MOVIE_STATS");
        std::printf("MOVIE_SUMMARY resource=%s played=1 shown_frames=%d src_frames_decoded=%d src_size=%dx%d nonblack_frames=%d distinct=%016llx still_active=%d\n",
                    movie_test.c_str(), shown, last_decoded, max_w, max_h, nonblack_frames, (unsigned long long)distinct, engine.movie_active() ? 1 : 0);
        return (shown > 0 && nonblack_frames > 0) ? 0 : 1;
    }
    if (disk3_write || disk3_load) {
        // Round 7: 3-slot disk save round trip (slot 0/1/2 saved at messages
        // idx 2/3/4 in one process, loaded back in a fresh process).
        vgemu::Frame frame; vgemu::AudioChunk audio;
        if (disk3_write) {
            const std::string script = demo_script.empty() ? "riptrip_01" : demo_script;
            if (!engine.start_story(script)) { std::printf("DISK3_WRITE start_story FAIL\n"); return 1; }
            engine.step(frame, audio);
            bool all_ok = true;
            for (int s = 0; s < 3; ++s) {
                int guard = 0;
                while (engine.in_story() && guard++ < 2000) {
                    if (!engine.message_log().empty() && engine.message_log().back().index >= 2 + s) break;
                    engine.input(0, true); engine.input(0, false); engine.step(frame, audio);
                }
                if (engine.message_log().empty()) { all_ok = false; break; }
                const int idx = engine.message_log().back().index;
                const bool saved = engine.save_to_slot(s);
                std::printf("DISK3_WRITE slot=%d saved=%d idx=%d speaker=[%s] text=[%s]\n", s, saved ? 1 : 0, idx,
                            engine.current_speaker().c_str(), engine.current_message().c_str());
                all_ok = all_ok && saved;
            }
            for (const auto& sl : engine.save_slots())
                std::printf("DISK3_SLOT slot=%d exists=%d script=%s idx=%d layers=%d bytes=%llu path=%s\n", sl.slot,
                            sl.exists ? 1 : 0, sl.script.c_str(), sl.message_index, sl.layers,
                            (unsigned long long)sl.bytes, sl.path.c_str());
            print_stats(engine, "DISK3_WRITE_STATS");
            return all_ok ? 0 : 1;
        } else {
            bool all_ok = true;
            for (const auto& sl : engine.save_slots())
                std::printf("DISK3_PROBE slot=%d exists=%d script=%s idx=%d bytes=%llu path=%s\n", sl.slot,
                            sl.exists ? 1 : 0, sl.script.c_str(), sl.message_index, (unsigned long long)sl.bytes, sl.path.c_str());
            for (int s = 0; s < 3; ++s) {
                const bool ok = engine.load_from_slot(s);
                const bool stepped = engine.step(frame, audio);
                const int idx = engine.message_log().empty() ? -1 : engine.message_log().back().index;
                const std::string text = engine.current_message();
                const std::string spk = engine.current_speaker();
                bool next_ok = false; int next_idx = -1;
                if (ok && engine.in_story()) {
                    engine.input(0, true); engine.input(0, false); engine.step(frame, audio);
                    next_idx = engine.message_log().empty() ? -1 : engine.message_log().back().index;
                    next_ok = next_idx == idx + 1;
                }
                std::printf("DISK3_LOAD slot=%d ok=%d stepped=%d in_story=%d idx=%d next_ok=%d next_idx=%d speaker=[%s] text=[%s]\n",
                            s, ok ? 1 : 0, stepped ? 1 : 0, engine.in_story() ? 1 : 0, idx, next_ok ? 1 : 0, next_idx,
                            spk.c_str(), text.c_str());
                all_ok = all_ok && ok && next_ok;
            }
            print_stats(engine, "DISK3_LOAD_STATS");
            return all_ok ? 0 : 1;
        }
    }
    if (disk_write || disk_load) {
        vgemu::Frame frame; vgemu::AudioChunk audio;
        auto show_slots = [&]() {
            const auto slots = engine.save_slots();
            for (const auto& sl : slots)
                if (sl.exists || disk_load) std::printf("SLOT slot=%d exists=%d script=%s idx=%d page=%d layers=%d bytes=%llu path=%s\n", sl.slot, sl.exists ? 1 : 0, sl.script.c_str(), sl.message_index, sl.page, sl.layers, (unsigned long long)sl.bytes, sl.path.c_str());
        };
        if (disk_write) {
            const std::string script = demo_script.empty() ? "riptrip_01" : demo_script;
            const bool started = engine.start_story(script);
            engine.step(frame, audio);
            for (int c = 0; c < 3 && engine.in_story(); ++c) { engine.input(0, true); engine.input(0, false); engine.step(frame, audio); }
            const int idx = engine.message_log().empty() ? -1 : engine.message_log().back().index;
            const bool saved = started && engine.save_to_slot(2);
            std::printf("DISK_WRITE script=%s saved=%d slot=2 idx=%d speaker=[%s] text=[%s]\n", script.c_str(), saved ? 1 : 0, idx, engine.current_speaker().c_str(), engine.current_message().c_str());
            show_slots();
            print_stats(engine, "DISK_WRITE_STATS");
            return saved ? 0 : 1;
        } else {
            show_slots();
            const bool ok = engine.load_from_slot(2);
            const bool stepped = engine.step(frame, audio);
            if (!demo_dir.empty() && stepped) save_frame(demo_dir + "/disk_loaded.png", frame);
            const int idx = engine.message_log().empty() ? -1 : engine.message_log().back().index;
            std::printf("DISK_LOAD ok=%d in_story=%d idx=%d speaker=[%s] text=[%s]\n", ok ? 1 : 0, engine.in_story() ? 1 : 0, idx, engine.current_speaker().c_str(), engine.current_message().c_str());
            bool next_ok = false; int next_idx = -1; std::string next_text;
            if (ok && engine.in_story()) {
                engine.input(0, true); engine.input(0, false); engine.step(frame, audio);
                next_idx = engine.message_log().empty() ? -1 : engine.message_log().back().index;
                next_text = engine.current_message(); next_ok = next_idx == idx + 1;
            }
            std::printf("DISK_LOAD_NEXT ok=%d idx=%d text=[%s]\n", next_ok ? 1 : 0, next_idx, next_text.c_str());
            print_stats(engine, "DISK_LOAD_STATS");
            return (ok && next_ok) ? 0 : 1;
        }
    }
    if (!demo_dir.empty()) {
        vgemu::Frame frame; vgemu::AudioChunk audio;
        auto step_save = [&](const std::string& name) -> bool {
            const bool ok = engine.step(frame, audio);
            if (!name.empty()) save_frame(demo_dir + "/" + name, frame);
            return ok;
        };
        // 1) title in every language (real logo resources).
        engine.set_pointer(0, 0);
        for (const char* l : {"sc", "tc", "jp", "en", "kr"}) {
            engine.set_language(l);
            step_save(std::string("title_") + l + ".png");
            std::printf("DEMO title lang=%s status=%s\n", l, engine.status_text().c_str());
        }
        engine.set_language("sc"); step_save("");
        // 2) hover highlight on START.
        auto zones = engine.hotzones();
        const vgemu::BgiHotZone* zs = find_zone(zones, "menu:start");
        print_zone("ZONE menu:start", zs);
        for (const auto& z : zones) if (z.id == "menu:load" || z.id == "menu:exit" || z.id == "menu:config" || z.id.rfind("lang:", 0) == 0) print_zone("ZONE", &z);
        if (zs) { engine.set_pointer(zs->x + zs->w / 2, zs->y + zs->h / 2); step_save("title_hover_start.png"); }
        // 3) language button click: tc then back to sc.
        if (const auto* zt = find_zone(engine.hotzones(), "lang:tc")) {
            engine.set_pointer(zt->x + zt->w / 2, zt->y + zt->h / 2); step_save("title_hover_lang_tc.png");
            engine.input(0, true); engine.input(0, false); step_save("title_after_click_tc.png");
            std::printf("DEMO lang_click_tc -> lang=%s\n", engine.language().c_str());
            if (const auto* zsc = find_zone(engine.hotzones(), "lang:sc")) {
                engine.set_pointer(zsc->x + zsc->w / 2, zsc->y + zsc->h / 2);
                engine.input(0, true); engine.input(0, false); step_save("");
                std::printf("DEMO lang_click_sc -> lang=%s\n", engine.language().c_str());
            }
        }
        // 4) EXIT confirmation dialog (SGDialog990000_<lang>) then cancel with Back.
        if (const auto* ze = find_zone(engine.hotzones(), "menu:exit")) {
            engine.set_pointer(ze->x + ze->w / 2, ze->y + ze->h / 2);
            engine.input(0, true); engine.input(0, false); step_save("title_exit_confirm.png");
            std::printf("DEMO exit_confirm status=%s\n", engine.status_text().c_str());
            engine.input(1, true); engine.input(1, false); step_save("title_exit_cancelled.png");
            std::printf("DEMO exit_cancelled status=%s\n", engine.status_text().c_str());
        }
        // 5) click START.
        zones = engine.hotzones();
        zs = find_zone(zones, "menu:start");
        if (zs || !demo_script.empty()) {
            bool ok = false;
            if (!demo_script.empty()) {
                ok = engine.start_story(demo_script); step_save("");
            } else {
                engine.set_pointer(zs->x + zs->w / 2, zs->y + zs->h / 2);
                engine.input(0, true); engine.input(0, false);
                ok = step_save("");
            }
            std::printf("DEMO start_click ok=%d in_story=%d status=%s\n", ok ? 1 : 0, engine.in_story() ? 1 : 0, engine.status_text().c_str());
            std::string saved_text; int saved_index = -1; bool did_save = false, did_load = false;
            const int total_clicks = demo_all ? 2000 : demo_count;
            for (int i = 0; i < total_clicks; ++i) {
                if (i > 0) {
                    engine.input(0, true); engine.input(0, false);
                    step_save("");
                }
                if (!engine.in_story()) {
                    std::printf("DEMO reached END after clicks=%d messages=%d chapters_completed=%d story_done=%d status=%s\n", i,
                                engine.stats().messages, engine.stats().chapters_completed, engine.story_done() ? 1 : 0, engine.status_text().c_str());
                    save_frame(demo_dir + "/story_end_title.png", frame);
                    break;
                }
                {
                    static std::string last_ch;
                    const std::string cs = engine.message_log().empty() ? std::string() : engine.message_log().back().script;
                    if (!cs.empty() && cs != last_ch) { last_ch = cs; std::printf("DEMO chapter_enter script=%s\n", cs.c_str()); }
                }
                int idx = engine.message_log().empty() ? -1 : engine.message_log().back().index;
                char nm[64]; std::snprintf(nm, sizeof nm, "story_%03d.png", idx < 0 ? 0 : idx);
                if (!no_shots && (!demo_all || idx < 10 || (idx % 20) == 0)) save_frame(demo_dir + "/" + nm, frame);
                std::printf("DEMO msg n=%d idx=%d in_story=%d speaker=[%s] text=[%s]\n", i, idx, engine.in_story() ? 1 : 0,
                            engine.current_speaker().c_str(), engine.current_message().c_str());
                if (save_test && !did_save && i == 3) {
                    saved_text = engine.current_message(); saved_index = idx;
                    engine.input(2, true); engine.input(2, false);  // quick save slot 0
                    did_save = true; std::printf("DEMO quick_save idx=%d\n", idx);
                }
                if (save_test && did_save && !did_load && i == 5) {
                    engine.input(1, true); engine.input(1, false); step_save("title_after_back.png");
                    std::printf("DEMO back_to_title in_story=%d status=%s\n", engine.in_story() ? 1 : 0, engine.status_text().c_str());
                    if (const auto* zl = find_zone(engine.hotzones(), "menu:load")) {
                        engine.set_pointer(zl->x + zl->w / 2, zl->y + zl->h / 2);
                        engine.input(0, true); engine.input(0, false); step_save("story_after_load.png");
                    }
                    const bool match = engine.in_story() && engine.current_message() == saved_text;
                    std::printf("SAVE_TEST saved_idx=%d now_idx=%d in_story=%d match=%d text=[%s]\n", saved_index,
                                engine.message_log().empty() ? -1 : engine.message_log().back().index, engine.in_story() ? 1 : 0,
                                match ? 1 : 0, engine.current_message().c_str());
                    did_load = true;
                }
            }
        }
        print_stats(engine, "DEMO_STATS");
        std::printf("LOG BEGIN\n%sLOG END\n", engine.log_text().c_str());
        return 0;
    }
    std::printf("OVERLAY AUDIT BEGIN\n%sOVERLAY AUDIT END\n", engine.overlay_audit_text().c_str());
    vgemu::Frame frame; vgemu::AudioChunk audio;
    int audio_chunks = 0; size_t audio_samples = 0; uint64_t distinct = 1469598103934665603ULL;
    for (; frames < max_frames; ++frames) {
        if (!engine.step(frame, audio)) break;
        if (frames == 0 && !dump_prefix.empty()) save_frame(dump_prefix + "_title.png", frame);
        if (!audio.pcm.empty()) { ++audio_chunks; audio_samples += audio.pcm.size(); }
        for (uint8_t byte : frame.rgba) { distinct ^= byte; distinct *= 1099511628211ULL; }
        if (frames == 1) engine.input(0, true);
        if (frames == 2) engine.input(0, false);
        if (frames == 3 && !dump_prefix.empty()) save_frame(dump_prefix + "_story.png", frame);
    }
    std::printf("SUMMARY frames=%d images=%d image_fail=%d audio_rate=%d audio_channels=%d audio_chunks=%d audio_samples=%zu distinct=%016llx in_story=%d story_done=%d exited=%d\n",
                frames, engine.stats().images_decoded, engine.stats().images_failed, engine.stats().sample_rate,
                engine.stats().channels, audio_chunks, audio_samples, (unsigned long long)distinct,
                engine.in_story() ? 1 : 0, engine.story_done() ? 1 : 0, engine.exited() ? 1 : 0);
    print_stats(engine, "STATS");
    std::printf("STATUS %s\nLOG BEGIN\n%sLOG END\n", engine.status_text().c_str(), engine.log_text().c_str());
    return 0;
}
