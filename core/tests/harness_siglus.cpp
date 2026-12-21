// VGEmu — Siglus 验收/演示 harness（纯 core API，不依赖 Win32 窗口）
//
// 两种模式：
//  A) 回归模式（默认，不带 --frames）：旧 Rewrite+ 流程 —— 标题 → 确认进入正文 → 同句对白切换字体像素差
//     → 逐次确认最多 --max-confirms 次，输出每句对白/背景/立绘/BGM 变化与旧版 summary。
//  B) 帧驱动自动模式（--frames N）：标题截图 → 确认进入正文 → set_auto_click(true) 自动推进 N 帧
//     （新 ABI 游戏默认开启逐字显示），统计 texts/bg/sprite/cg/bgm/scene/distinct，并按 --shot=N:path 截图。
//
// 编译（Git Bash）：
//   export PATH=/g/dev/w64devkit/bin:$PATH
//   cd /g/VGEmu/core && make -j8 BUILD=/g/VGEmuTmp/build_siglus all
//   # harness 不加入 vgplayer/vgtest；单独链接：
//   g++ -std=c++17 -O2 -I include tests/harness_siglus.cpp G:/VGEmuTmp/build_siglus/siglus_format.o \
//       G:/VGEmuTmp/build_siglus/siglus_engine.o G:/VGEmuTmp/build_siglus/engine.o G:/VGEmuTmp/build_siglus/fsutil.o \
//       G:/VGEmuTmp/build_siglus/audio.o G:/VGEmuTmp/build_siglus/stb_vorbis.o G:/VGEmuTmp/build_siglus/jpeg.o \
//       G:/VGEmuTmp/build_siglus/soft_surface.o G:/VGEmuTmp/build_siglus/pb3.o -o G:/VGEmuTmp/build_siglus/harness_siglus.exe -lgdi32 -lpowrprof
// 运行示例：
//   harness_siglus.exe --root <游戏目录> --out <输出目录> --frames 900 --shot=120:shots/a.png
//   harness_siglus.exe --root <罚抄_PLUS目录> --out <输出目录>            （旧回归流程）
#include "vgemu/engine.h"
#include "vgemu/siglus_engine.h"
#include "vgemu/fsutil.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <vector>

using namespace vgemu;

// ---------- 最小 PNG 写出（无压缩 deflate stored blocks；仅用于验收截图） ----------
static void put_be32(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back(uint8_t(v >> 24)); b.push_back(uint8_t(v >> 16)); b.push_back(uint8_t(v >> 8)); b.push_back(uint8_t(v));
}
static uint32_t crc_step(uint32_t crc, const uint8_t* p, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        crc ^= p[i];
        for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ (0xEDB88320u & uint32_t(0 - (crc & 1u)));
    }
    return crc;
}
static void png_chunk(std::vector<uint8_t>& out, const char type[4], const uint8_t* data, size_t n) {
    put_be32(out, uint32_t(n));
    size_t start = out.size();
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), data, data + n);
    uint32_t crc = crc_step(0xFFFFFFFFu, out.data() + start, out.size() - start) ^ 0xFFFFFFFFu;
    put_be32(out, crc);
}
static bool write_png(const std::string& path, const Frame& f) {
    if (f.width <= 0 || f.height <= 0 || f.rgba.size() < size_t(f.width) * f.height * 4) return false;
    std::vector<uint8_t> raw;
    raw.reserve(size_t(f.height) * (size_t(f.width) * 3 + 1));
    for (int y = 0; y < f.height; ++y) {
        raw.push_back(0);
        for (int x = 0; x < f.width; ++x) {
            const uint8_t* p = f.rgba.data() + (size_t(y) * f.width + x) * 4;
            raw.push_back(p[0]); raw.push_back(p[1]); raw.push_back(p[2]);
        }
    }
    std::vector<uint8_t> z;  // zlib + stored deflate
    z.push_back(0x78); z.push_back(0x01);
    size_t pos = 0;
    while (pos < raw.size()) {
        size_t n = std::min<size_t>(65535, raw.size() - pos);
        bool final = pos + n == raw.size();
        z.push_back(final ? 1 : 0);
        z.push_back(uint8_t(n & 255)); z.push_back(uint8_t(n >> 8));
        z.push_back(uint8_t(~n & 255)); z.push_back(uint8_t((~n >> 8) & 255));
        z.insert(z.end(), raw.begin() + pos, raw.begin() + pos + n);
        pos += n;
    }
    uint32_t a = 1, b = 0;
    for (uint8_t c : raw) { a = (a + c) % 65521; b = (b + a) % 65521; }
    put_be32(z, (b << 16) | a);
    std::vector<uint8_t> out = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    std::vector<uint8_t> ihdr;
    put_be32(ihdr, uint32_t(f.width)); put_be32(ihdr, uint32_t(f.height));
    ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0});  // 8-bit RGB
    png_chunk(out, "IHDR", ihdr.data(), ihdr.size());
    png_chunk(out, "IDAT", z.data(), z.size());
    png_chunk(out, "IEND", nullptr, 0);
    return write_file_utf8(path, out.data(), out.size());
}
static long diff_pixels(const Frame& a, const Frame& b) {
    if (a.width != b.width || a.height != b.height) return -1;
    long n = 0;
    for (size_t i = 0; i + 3 < a.rgba.size() && i + 3 < b.rgba.size(); i += 4)
        if (a.rgba[i] != b.rgba[i] || a.rgba[i + 1] != b.rgba[i + 1] || a.rgba[i + 2] != b.rgba[i + 2]) ++n;
    return n;
}
static uint64_t fnv1a(const Frame& f) {
    uint64_t h = 1469598103934665603ULL;
    for (uint8_t c : f.rgba) { h ^= c; h *= 1099511628211ULL; }
    return h;
}
static std::string flat(std::string s) {
    for (char& c : s) if (c == '\n' || c == '\r') c = ' ';
    return s;
}
struct Shot { int frame; std::string path; };
// 运行期诊断：聊天浮层/位图字形页（g01 消费计数）、滤镜、外置配置（game_config）
static void print_runtime_diag(SiglusEngine& engine, const char* tag) {
    std::printf("%s: chat_events=%d chat_count=%d chat_visible=%d chat_farcalls=%d font_pages=%d g01_pages_loaded=%d pages_drawn=%d g01_pages_drawn=%d glyphs_drawn=%llu markers=%llu filter_events=%d filter_active=%d filter_strength=%d cfg=[%s]\n",
                tag, engine.chat_message_events(), engine.chat_message_count(), engine.chat_visible() ? 1 : 0,
                engine.chat_farcall_count(), engine.chat_font_pages(), engine.chat_font_g01_pages_loaded(),
                engine.chat_font_pages_drawn(), engine.chat_font_g01_pages_drawn(),
                (unsigned long long)engine.chat_glyphs_drawn(), (unsigned long long)engine.chat_markers_parsed(),
                engine.filter_event_count(), engine.filter_active() ? 1 : 0, engine.filter_strength(),
                engine.config_diagnostics().c_str());
}

// 自动登记 `out/auto_XX_<tag>.png` 供 verifier 查看（最多 per_kind 张）
static std::string save_auto(const std::string& out, const std::string& tag, int index, const Frame& frame) {
    std::string p = out + "/" + tag + "_" + (index < 10 ? "0" : "") + std::to_string(index) + ".png";
    return write_png(p, frame) ? p : std::string("WRITE_FAIL");
}

// ---------------- 模式 B：帧驱动自动推进 ----------------
static int run_frames(SiglusEngine& engine, const std::string& out, int frames, bool auto_on,
                      bool tw_off, const std::vector<Shot>& shots, int max_msgs,
                      int select_index, int saveload_at, const std::string& saveload_path, int title_wait) {
    Frame frame, title_frame, last_frame;
    AudioChunk audio;
    bool audio_logged = false;
    auto pump = [&]() {
        if (!engine.step(frame, audio)) return false;
        if (!audio_logged && !audio.pcm.empty()) {
            audio_logged = true;
            std::printf("audio: sample_rate=%d channels=%d first_chunk_samples=%zu (real decoded PCM)\n",
                        audio.sample_rate, audio.channels, audio.pcm.size());
        }
        return true;
    };
    engine.set_auto_choice(select_index);
    if (tw_off) engine.set_typewriter(false);
    // 1) 标题（首帧）
    pump();
    bool title_ok = engine.showing_title();
    std::printf("title: shown=%d canvas=%dx%d face=%s hash=%016llx png=%s\n", title_ok ? 1 : 0,
                frame.width, frame.height, engine.current_font_face().c_str(), (unsigned long long)fnv1a(frame),
                write_png(out + "/auto_title.png", frame) ? "auto_title.png" : "WRITE_FAIL");
    title_frame = frame;
    // 可选标题动画观测：再推进 title_wait 帧并输出各阶段哈希（第 0 帧 / 中间 / 末尾）
    if (title_wait > 0 && title_ok) {
        uint64_t h0 = fnv1a(frame), hlast = h0; int changes = 0;
        for (int i = 0; i < title_wait; ++i) {
            pump();
            uint64_t h = fnv1a(frame);
            if (h != hlast) { ++changes; hlast = h; }
            if (i == 0 || i + 1 == title_wait || i + 1 == title_wait / 2) {
                std::string png = out + "/auto_title_wait_" + std::to_string(i + 1) + ".png";
                write_png(png, frame);
                std::printf("title_anim: step=%d hash=%016llx png=%s\n", i + 1, (unsigned long long)h, png.c_str());
            }
        }
        std::printf("title_anim: frames=%d frame_hash_changes=%d first=%016llx last=%016llx\n", title_wait, changes,
                    (unsigned long long)h0, (unsigned long long)hlast);
    }
    if (!title_ok) {
        std::printf("ERROR: not at title after first step: err=%s\n", engine.last_error().c_str());
        return 3;
    }
    // 2) 确认进入正文，随后开启自动推进
    engine.input(0, true);
    if (auto_on) engine.set_auto_click(true);

    std::set<uint64_t> frame_hashes;
    frame_hashes.insert(fnv1a(frame));
    int texts = 0, bg_sw = 0, chr_sw = 0, cg_sw = 0, bgm_sw = 0, scene_sw = 0, choice_event_base = engine.choice_event_count();
    int movie_sw = 0; std::string last_movie;
    int chat_seen = engine.chat_message_events(), saved_chat = 0, chat_shots = 0;
    int choice_seen = 0, saved_choice = 0;
    int saved_bg = 0, saved_chr = 0, saved_cg = 0, saved_text = 0;
    bool sl_saved = false, sl_done = false, sl_equal = false; int sl_hold_frame = -1; uint64_t sl_hash = 0;
    std::string sl_scene, sl_text;
    std::string last_full, last_bg = engine.current_background(), last_spr = engine.current_sprite(),
                last_cg = engine.current_cg(), last_bgm = engine.current_bgm(), last_scene = engine.current_scene_name();
    bool left_title = false;
    int typing_seen = 0;
    for (int f = 0; f < frames; ++f) {
        pump();
        if (engine.showing_title()) continue;
        if (!left_title) {
            left_title = true;
            last_bg = engine.current_background(); last_spr = engine.current_sprite();
            last_cg = engine.current_cg(); last_bgm = engine.current_bgm(); last_scene = engine.current_scene_name();
            std::printf("enter story: scene=%s canvas=%dx%d bg=%s sprite=%s cg=%s bgm=%s tw=%d\n",
                        engine.current_scene_name().c_str(), frame.width, frame.height,
                        last_bg.c_str(), last_spr.c_str(), last_cg.c_str(), last_bgm.c_str(),
                        engine.typewriter_enabled() ? 1 : 0);
        }
        if (engine.text_typing()) ++typing_seen;
        std::string full = engine.current_full_text();
        if (!full.empty() && full != last_full) {
            last_full = full; ++texts;
            if (texts <= max_msgs) {
                std::printf("text %03d f=%d scene=%s speaker=[%s] text=[%s]\n", texts, f,
                            engine.current_scene_name().c_str(), engine.current_speaker().c_str(), flat(full).c_str());
            }
        }
        if (full.empty()) last_full.clear();
        if (saved_text == 0 && texts > 0 && !full.empty() && !engine.text_typing()) {
            saved_text = 1;
            std::printf("shot: first_text (typed) -> %s\n", save_auto(out, "auto_text", 1, frame).c_str());
        }
        if (engine.current_scene_name() != last_scene) {
            last_scene = engine.current_scene_name(); ++scene_sw;
            std::printf("scene #%d -> %s (f=%d)\n", scene_sw, last_scene.c_str(), f);
        }
        if (engine.current_background() != last_bg) {
            last_bg = engine.current_background(); ++bg_sw;
            std::string png = saved_bg < 6 ? save_auto(out, "auto_bg", ++saved_bg, frame) : std::string("(not saved)");
            std::printf("bg #%d -> [%s] (f=%d png=%s)\n", bg_sw, last_bg.c_str(), f, png.c_str());
        }
        if (engine.current_sprite() != last_spr) {
            last_spr = engine.current_sprite(); ++chr_sw;
            std::string png = saved_chr < 6 ? save_auto(out, "auto_chr", ++saved_chr, frame) : std::string("(not saved)");
            std::printf("sprite #%d -> [%s] (f=%d png=%s)\n", chr_sw, last_spr.c_str(), f, png.c_str());
        }
        if (engine.current_cg() != last_cg) {
            last_cg = engine.current_cg(); ++cg_sw;
            std::string png = saved_cg < 6 ? save_auto(out, "auto_cg", ++saved_cg, frame) : std::string("(not saved)");
            std::printf("cg #%d -> [%s] (f=%d png=%s)\n", cg_sw, last_cg.c_str(), f, png.c_str());
        }
        if (engine.current_bgm() != last_bgm) {
            last_bgm = engine.current_bgm(); ++bgm_sw;
            std::printf("bgm #%d -> [%s] (f=%d)\n", bgm_sw, last_bgm.c_str(), f);
        }
        if (engine.current_movie() != last_movie) {
            last_movie = engine.current_movie();
            if (!last_movie.empty()) { ++movie_sw; std::printf("movie #%d -> [%s] (f=%d)\n", movie_sw, last_movie.c_str(), f); }
        }
        // 手机聊天浮层（_00_mess / _00effects_smh）：消息加入时立即截图（画面含位图字形内联标记）
        if (engine.chat_message_events() != chat_seen) {
            chat_seen = engine.chat_message_events();
            ++chat_shots;
            if (saved_chat < 6) {
                ++saved_chat;
                std::string png = save_auto(out, "auto_chat", saved_chat, frame);
                std::printf("chat #%d f=%d visible=%d count=%d events=%d text=[%s] png=%s\n", chat_shots, f,
                            engine.chat_visible() ? 1 : 0, engine.chat_message_count(), chat_seen,
                            flat(engine.chat_last_text()).c_str(), png.c_str());
            }
        }
        if (engine.in_choices()) {
            int ev = engine.choice_event_count() - choice_event_base;
            if (ev != choice_seen && saved_choice < 4) {
                choice_seen = ev; ++saved_choice;
                std::printf("choices #%d count=%d:", saved_choice, engine.choice_count());
                for (const auto& c : engine.choices()) std::printf(" [%s]", flat(c).c_str());
                std::printf(" (f=%d png=%s)\n", f, save_auto(out, "auto_choice", saved_choice, frame).c_str());
            }
        }
        frame_hashes.insert(fnv1a(frame));
        last_frame = frame;
        for (const auto& s : shots) {
            if (s.frame == f) {
                bool ok = write_png(s.path, frame);
                std::printf("shot: frame=%d -> %s (%s)\n", f, s.path.c_str(), ok ? "ok" : "WRITE_FAIL");
            }
        }
        // 存读档回归：到达第 N 句完整显示时保存，继续 90 帧后读档并比对画面/场景/文本
        if (saveload_at > 0) {
            if (!sl_saved && texts >= saveload_at && !engine.text_typing() && !engine.in_choices() && !full.empty()) {
                sl_hash = fnv1a(frame); sl_scene = engine.current_scene_name(); sl_text = engine.current_full_text();
                bool ok = engine.save_state(saveload_path);
                sl_saved = ok; sl_hold_frame = f;
                std::printf("saveload: save f=%d ok=%d texts=%d scene=%s hash=%016llx path=%s\n", f, ok ? 1 : 0,
                            texts, sl_scene.c_str(), (unsigned long long)sl_hash, saveload_path.c_str());
            } else if (sl_saved && !sl_done && f >= sl_hold_frame + 90) {
                bool ok = engine.load_state(saveload_path);
                bool seq2 = (engine.current_scene_name() == sl_scene), teq = (engine.current_full_text() == sl_text);
                // 不推进 VM，仅按恢复出的状态重绘一帧，与存档时帧逐像素比较
                engine.redraw(frame);
                last_scene = engine.current_scene_name(); last_full = engine.current_full_text();
                last_bg = engine.current_background(); last_spr = engine.current_sprite();
                last_cg = engine.current_cg(); last_bgm = engine.current_bgm();
                uint64_t h = fnv1a(frame);
                bool heq = (h == sl_hash);
                sl_done = true; sl_equal = ok && heq && seq2 && teq;
                std::printf("saveload: load f=%d ok=%d hash_equal=%d scene_equal=%d text_equal=%d state_equal=%d "
                            "hash=%016llx saved_hash=%016llx scene=%s\n", f, ok ? 1 : 0, heq ? 1 : 0, seq2 ? 1 : 0, teq ? 1 : 0,
                            sl_equal ? 1 : 0, (unsigned long long)h, (unsigned long long)sl_hash, engine.current_scene_name().c_str());
                last_frame = frame; frame_hashes.insert(h);
            }
        }
        if (engine.last_error().size() && engine.exited() && full.empty()) {
            std::printf("note: engine stopped at f=%d error=[%s]\n", f, engine.last_error().c_str());
            break;
        }
    }
    if (last_frame.width > 0) write_png(out + "/auto_final.png", last_frame);
    int distinct = int(frame_hashes.size());
    int choices_total = engine.choice_event_count() - choice_event_base;
    int transitions = engine.transition_count();
    int scene_hops = engine.scene_hop_count();
    bool ok = left_title && texts > 0;
    std::printf("summary: mode=frames frames=%d canvas=%dx%d scene=%s texts=%d bg_switches=%d sprite_switches=%d "
                "cg_switches=%d bgm_switches=%d scene_switches=%d scene_hops=%d choices=%d transitions=%d distinct=%d typing_frames=%d "
                "saveload_state_equal=%d tw=%d movies=%d movie_events=%d exited=%d error=[%s] result=%s\n",
                frames, frame.width, frame.height, engine.current_scene_name().c_str(), texts, bg_sw, chr_sw, cg_sw,
                bgm_sw, scene_sw, scene_hops, choices_total, transitions, distinct, typing_seen,
                sl_equal ? 1 : (saveload_at > 0 ? 0 : -1), engine.typewriter_enabled() ? 1 : 0,
                movie_sw, engine.movie_event_count(), engine.exited() ? 1 : 0, engine.last_error().c_str(), ok ? "OK" : "FAIL");
    std::printf("chat: shots=%d msgs_added=%d visible=%d farcalls=%d font_pages=%d g01_pages_loaded=%d pages_drawn=%d g01_pages_drawn=%d glyphs_drawn=%llu markers=%llu\n",
                chat_shots, engine.chat_message_events(), engine.chat_visible() ? 1 : 0, engine.chat_farcall_count(),
                engine.chat_font_pages(), engine.chat_font_g01_pages_loaded(), engine.chat_font_pages_drawn(),
                engine.chat_font_g01_pages_drawn(), (unsigned long long)engine.chat_glyphs_drawn(),
                (unsigned long long)engine.chat_markers_parsed());
    std::printf("filter: events=%d active=%d strength=%d\n", engine.filter_event_count(), engine.filter_active() ? 1 : 0, engine.filter_strength());
    return ok ? 0 : 6;
}

// ---------------- 模式 A：旧 Rewrite+ 回归流程 ----------------
static int run_legacy(SiglusEngine& engine, const std::string& out, int max_confirms,
                      const std::vector<Shot>& shots) {
    Frame frame, title_frame, first_line_frame, font_before;
    AudioChunk audio;
    int frames_done = 0;
    bool audio_logged = false;
    auto pump = [&](bool confirm) {
        if (confirm) engine.input(0, true);
        if (engine.step(frame, audio)) ++frames_done;
        if (!audio_logged && !audio.pcm.empty()) {
            audio_logged = true;
            std::printf("audio: sample_rate=%d channels=%d first_chunk_samples=%zu (real decoded BGM PCM)\n",
                        audio.sample_rate, audio.channels, audio.pcm.size());
        }
        for (const auto& s : shots) {
            if (s.frame == frames_done - 1) {
                bool ok = write_png(s.path, frame);
                std::printf("shot: frame=%d -> %s (%s)\n", s.frame, s.path.c_str(), ok ? "ok" : "WRITE_FAIL");
            }
        }
    };
    // 1) 启动 → 标题
    pump(false);
    if (!engine.showing_title()) { std::printf("title=FAIL %s\n", engine.last_error().c_str()); return 3; }
    title_frame = frame;
    bool ok = write_png(out + "/v2_title.png", frame);
    std::printf("title frame: title=1 canvas=%dx%d face=%s hash=%016llx png=%s\n", frame.width, frame.height,
                engine.current_font_face().c_str(), (unsigned long long)fnv1a(frame), ok ? "v2_title.png" : "WRITE_FAIL");

    // 2) 真实确认键进入正文（seen01001 来自 Scene.chs 字节码）
    pump(true);
    std::printf("after confirm: title=%d scene=%s bg=%s sprite=%s bgm=%s face=%s\n",
                engine.showing_title() ? 1 : 0, engine.current_scene_name().c_str(),
                engine.current_background().c_str(), engine.current_sprite().c_str(),
                engine.current_bgm().c_str(), engine.current_font_face().c_str());
    std::printf("line 01 speaker=[%s] text=[%s]\n", engine.current_speaker().c_str(), flat(engine.current_text()).c_str());
    write_png(out + "/v2_story_line01.png", frame);
    first_line_frame = frame;

    // 3) 到第二句（较长中文旁白），同一句对白切换字体前后截图
    pump(true);
    std::string line2 = engine.current_text();
    std::printf("line 02 speaker=[%s] text=[%s]\n", engine.current_speaker().c_str(), flat(line2).c_str());
    if (line2.empty()) { std::printf("ERROR: no second line\n"); return 4; }
    font_before = frame;
    write_png(out + "/v2_same_dialogue_01_" + engine.current_font_face() + ".png", frame);
    Frame prev = frame;
    std::string prev_face = engine.current_font_face();
    for (int k = 0; k < 3; ++k) {
        engine.input(9, true);  // action 9 = cycle_font
        pump(false);            // 不确认，只重绘同一句对白
        std::string face = engine.current_font_face();
        long dp = diff_pixels(prev, frame);
        std::printf("font switch: %s -> %s | same_dialogue=[%s] | differing_pixels=%ld | hash=%016llx | png=v2_same_dialogue_0%d_%s.png\n",
                    prev_face.c_str(), face.c_str(), flat(engine.current_text()).c_str(), dp,
                    (unsigned long long)fnv1a(frame), k + 2, face.c_str());
        write_png(out + "/v2_same_dialogue_0" + std::to_string(k + 2) + "_" + face + ".png", frame);
        prev = frame;
        prev_face = face;
    }
    if (engine.current_speaker() != "" || engine.current_text() != line2) {
        std::printf("ERROR: dialogue changed during font switch\n"); return 5;
    }

    // 4) 继续用确认键推进，记录多句真实中文对白 + BG/立绘/BGM 变化
    std::string last_text = engine.current_text(), last_bg = engine.current_background();
    std::string last_chr = engine.current_sprite(), last_bgm = engine.current_bgm(), last_scene = engine.current_scene_name();
    int line_no = 2, bg_changes = 0, chr_changes = 0, saved_bg = 0, saved_chr = 0;
    for (int c = 0; c < max_confirms && !engine.exited(); ++c) {
        pump(true);
        if (engine.current_scene_name() != last_scene) {
            std::printf("scene change: %s -> %s\n", last_scene.c_str(), engine.current_scene_name().c_str());
            last_scene = engine.current_scene_name();
        }
        if (engine.current_background() != last_bg) {
            last_bg = engine.current_background(); ++bg_changes;
            if (saved_bg < 4) {
                ++saved_bg;
                std::string p = out + "/v2_bg_0" + std::to_string(saved_bg) + "_" + last_bg + ".png";
                write_png(p, frame);
                std::printf("background change #%d -> %s (png=v2_bg_0%d_%s.png)\n", bg_changes, last_bg.c_str(), saved_bg, last_bg.c_str());
            }
        }
        if (engine.current_sprite() != last_chr) {
            last_chr = engine.current_sprite(); ++chr_changes;
            if (saved_chr < 4) {
                ++saved_chr;
                std::string p = out + "/v2_chr_0" + std::to_string(saved_chr) + "_" + last_chr + ".png";
                write_png(p, frame);
                std::printf("sprite change #%d -> %s (png=v2_chr_0%d_%s.png)\n", chr_changes, last_chr.c_str(), saved_chr, last_chr.c_str());
            }
        }
        if (engine.current_bgm() != last_bgm) {
            last_bgm = engine.current_bgm();
            std::printf("bgm change -> %s\n", last_bgm.c_str());
        }
        std::string t = engine.current_text();
        if (!t.empty() && t != last_text) {
            last_text = t; ++line_no;
            std::printf("line %02d scene=%s speaker=[%s] text=[%s]\n", line_no, engine.current_scene_name().c_str(),
                        engine.current_speaker().c_str(), flat(t).c_str());
            if (line_no == 13) write_png(out + "/v2_story_line13.png", frame);
        }
        if (engine.last_error().size()) break;
    }
    std::printf("summary: mode=legacy frames=%d canvas=%dx%d scene=%s bg=%s sprite=%s bgm=%s lines_shown=%d "
                "bg_changes=%d chr_changes=%d exited=%d error=[%s]\n",
                frames_done, frame.width, frame.height, engine.current_scene_name().c_str(), engine.current_background().c_str(),
                engine.current_sprite().c_str(), engine.current_bgm().c_str(), line_no, bg_changes, chr_changes,
                engine.exited() ? 1 : 0, engine.last_error().c_str());
    return (engine.showing_title() || !first_line_frame.width || bg_changes < 1 || chr_changes < 1) ? 6 : 0;
}

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::string root = "E:/新建文件夹 (16)/【PC】罚抄_PLUS/罚抄_PLUS";
    std::string out = "G:/VGEmuTmp/siglus";
    std::string font;
    int max_confirms = 70;
    int frames = -1;
    bool auto_on = true, tw_off = false;
    int max_msgs = 40;
    int select_index = 0, saveload_at = -1, title_wait = 0;
    std::string saveload_path;
    std::string title_test, movie_test, scene_test, sfx_test;
    int movie_frames = 90;
    bool g01_selftest = false;
    std::vector<Shot> shots;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--root" && i + 1 < argc) root = argv[++i];
        else if (a == "--out" && i + 1 < argc) out = argv[++i];
        else if (a.rfind("--font=", 0) == 0) font = a.substr(7);
        else if (a == "--font" && i + 1 < argc) font = argv[++i];
        else if (a == "--max-confirms" && i + 1 < argc) max_confirms = std::atoi(argv[++i]);
        else if (a == "--frames" && i + 1 < argc) frames = std::atoi(argv[++i]);
        else if (a == "--max-messages" && i + 1 < argc) max_msgs = std::atoi(argv[++i]);
        else if (a.rfind("--select=", 0) == 0) select_index = std::atoi(a.substr(9).c_str());
        else if (a.rfind("--title-wait=", 0) == 0) title_wait = std::atoi(a.substr(13).c_str());
        else if (a.rfind("--saveload-test=", 0) == 0) {
            std::string v = a.substr(16);
            size_t c = v.find(':');
            if (c != std::string::npos) { saveload_at = std::atoi(v.substr(0, c).c_str()); saveload_path = v.substr(c + 1); }
            else { saveload_at = std::atoi(v.c_str()); saveload_path = out + "/state.sav"; }
        }
        else if (a.rfind("--title-test=", 0) == 0) title_test = a.substr(13);
        else if (a.rfind("--movie=", 0) == 0) movie_test = a.substr(8);
        else if (a.rfind("--movie-frames=", 0) == 0) movie_frames = std::atoi(a.substr(15).c_str());
        else if (a.rfind("--start-scene=", 0) == 0) scene_test = a.substr(14);
        else if (a.rfind("--sfx-test=", 0) == 0) sfx_test = a.substr(11);
        else if (a == "--g01-selftest") g01_selftest = true;
        else if (a == "--no-auto") auto_on = false;
        else if (a == "--no-tw") tw_off = true;
        else if (a.rfind("--shot=", 0) == 0) {
            std::string v = a.substr(7);
            size_t c = v.find(':');
            if (c != std::string::npos) shots.push_back({std::atoi(v.substr(0, c).c_str()), v.substr(c + 1)});
        }
    }
    ensure_dir_utf8(out);
    auto src = make_dir_source(root);
    SiglusEngine engine;
    int score = engine.probe(src);
    std::printf("probe=%d root=%s\n", score, root.c_str());
    std::string err;
    if (!engine.start(src, &err)) { std::printf("start=FAIL %s\n", err.c_str()); return 2; }
    std::printf("start=OK id=%s display=%s canvas=%dx%d\n", engine.id(), engine.display_name(),
                engine.canvas_width(), engine.canvas_height());
    if (!font.empty()) engine.set_font_face(font);
    // ---- 专项自测：g00 补丁覆盖（EVB .g01/.chs 走引擎真实查找路径 + 解码 cut0）----
    if (g01_selftest) {
        auto r = engine.g00_patch_selftest();
        size_t ok = 0, fail = 0, g01 = 0;
        std::string dump = "status\tentry\tdims\n";
        for (const auto& l : r) {
            dump += l; dump += "\n";
            if (l.rfind("OK\t", 0) == 0) ++ok; else ++fail;
            if (l.find(".g01\t") != std::string::npos) ++g01;
        }
        write_file_utf8(out + "/g01_selftest.tsv", dump.data(), dump.size());
        std::printf("g01_selftest: total=%zu g01=%zu ok=%zu fail=%zu file=%s/g01_selftest.tsv\n", r.size(), g01, ok, fail, out.c_str());
        auto ov2 = engine.patch_overlay_files();
        std::printf("g01_selftest: overlay_hit_list=%zu (g01_hits listed below)\n", ov2.size());
        for (const auto& s : ov2) if (s.find(".g01") != std::string::npos) std::printf("g01_hit: %s\n", s.c_str());
        return (fail == 0 && ok > 0) ? 0 : 6;
    }
    // ---- 专项自测：标题多按钮（键盘/指针/面板）----
    if (!title_test.empty()) {
        Frame fr; AudioChunk au;
        auto pump = [&]() { engine.step(fr, au); };
        pump(); pump();
        std::string ids;
        for (const auto& id : engine.title_button_ids()) { ids += (ids.empty() ? "" : ",") + id; }
        std::printf("title: buttons=%zu [%s] panel=%s showing=%d\n", engine.title_button_ids().size(), ids.c_str(),
                    engine.title_panel().c_str(), engine.showing_title() ? 1 : 0);
        for (const auto& id : engine.title_button_ids()) {
            int cx = 0, cy = 0;
            if (engine.title_button_center(id, cx, cy)) std::printf("title_button: %s center=(%d,%d)\n", id.c_str(), cx, cy);
        }
        write_png(out + "/title_root.png", fr);
        std::string target = title_test;
        bool by_key = false;
        if (target.rfind("key:", 0) == 0) { by_key = true; target = target.substr(4); }
        int ti = -1;
        auto idv = engine.title_button_ids();
        for (size_t i = 0; i < idv.size(); ++i) if (idv[i] == target) ti = int(i);
        if (ti < 0) { std::printf("title: unknown button [%s]\n", target.c_str()); return 6; }
        if (by_key) {
            for (int k = 0; k < ti; ++k) { engine.input(3, true); pump(); }  // ↓ 移动焦点
            write_png(out + "/title_hover_" + target + ".png", fr);
            std::printf("title: keyboard down x%d -> focus index=%d, sending Enter\n", ti, ti);
            engine.input(0, true); pump();
        } else {
            int cx = 0, cy = 0;
            engine.title_button_center(target, cx, cy);
            engine.set_pointer(cx, cy); pump(); pump();
            write_png(out + "/title_hover_" + target + ".png", fr);
            std::printf("title: pointer click [%s] at (%d,%d)\n", target.c_str(), cx, cy);
            engine.input(0, true); pump();
        }
        std::printf("title: after activate [%s] showing_title=%d panel=%s scene=%s exited=%d\n", target.c_str(),
                    engine.showing_title() ? 1 : 0, engine.title_panel().c_str(), engine.current_scene_name().c_str(),
                    engine.exited() ? 1 : 0);
        write_png(out + "/title_after_" + target + ".png", fr);
        if (target != "start" && target != "quit" && engine.showing_title()) {
            engine.input(1, true); pump(); pump();  // Esc 关闭面板
            std::printf("title: after Esc panel=%s showing_title=%d\n", engine.title_panel().c_str(), engine.showing_title() ? 1 : 0);
            write_png(out + "/title_back_root.png", fr);
        }
        return 0;
    }
    // ---- 专项自测：OMV 过场/特效动画（mov/<name>.omv → Ogg Theora）----
    if (!movie_test.empty()) {
        Frame fr; AudioChunk au;
        engine.step(fr, au); engine.step(fr, au);       // 标题首帧
        if (engine.showing_title()) { engine.input(0, true); engine.step(fr, au); }  // 进入正文（动画叠加在正文画面上）
        bool okp = engine.play_movie(movie_test);
        std::printf("movie: play [%s] ok=%d\n", movie_test.c_str(), okp ? 1 : 0);
        uint64_t last = 0; int changes = 0;
        int shot_mid = movie_frames / 2;
        for (int f = 0; f < movie_frames; ++f) {
            engine.step(fr, au);
            uint64_t h = fnv1a(fr);
            if (f == 0) { last = h; write_png(out + "/movie_" + movie_test + "_f000.png", fr); }
            else if (h != last) { ++changes; last = h; }
            if (f == shot_mid) write_png(out + "/movie_" + movie_test + "_mid.png", fr);
            if (f == movie_frames - 1) write_png(out + "/movie_" + movie_test + "_end.png", fr);
        }
        std::printf("movie: after %d frames current=[%s] events=%d frames_shown=%d frame_changes=%d canvas=%dx%d\n",
                    movie_frames, engine.current_movie().c_str(), engine.movie_event_count(), engine.movie_frames_shown(),
                    changes, fr.width, fr.height);
        return okp && changes > 0 ? 0 : 6;
    }
    // ---- 专项自测：直接进入指定场景（真实字节码；观察 _00bgv/NWA/SE/电影等触发）----
    if (!scene_test.empty()) {
        Frame fr; AudioChunk au;
        bool ok = engine.start_scene_direct(scene_test);
        std::printf("scene_test: start [%s] ok=%d scene=%s\n", scene_test.c_str(), ok ? 1 : 0, engine.current_scene_name().c_str());
        if (!ok) return 6;
        if (tw_off) engine.set_typewriter(false);
        engine.set_auto_click(true);
        int texts = 0; std::string last_full;
        int chat_seen = 0, chat_shots = 0;
        int nframes = frames >= 0 ? frames : movie_frames;
        for (int f = 0; f < nframes; ++f) {
            if (!engine.step(fr, au)) break;
            std::string full = engine.current_full_text();
            if (!full.empty() && full != last_full) {
                last_full = full; ++texts;
                if (texts <= 6) std::printf("text %03d f=%d scene=%s text=[%s]\n", texts, f, engine.current_scene_name().c_str(), flat(full).c_str());
            }
            if (full.empty()) last_full.clear();
            if (f == 10) write_png(out + "/scene_early.png", fr);
            if (engine.chat_message_events() != chat_seen) {
                chat_seen = engine.chat_message_events();
                ++chat_shots;
                if (chat_shots <= 6) {
                    std::string png = save_auto(out, "scene_chat", chat_shots, fr);
                    std::printf("scene_chat #%d f=%d visible=%d events=%d text=[%s] png=%s\n", chat_shots, f,
                                engine.chat_visible() ? 1 : 0, chat_seen, flat(engine.chat_last_text()).c_str(), png.c_str());
                }
            }
        }
        write_png(out + "/scene_final.png", fr);
        std::printf("scene_test: summary scene=%s frames=%d texts=%d koe=%d se=%d pcm=%d nwa_decodes=%d koe_frames=%llu mixed_voice_samples=%llu voice_peak=%d mixed_sfx_samples=%llu sfx_peak=%d clipped=%llu exited=%d error=[%s]\n",
                    engine.current_scene_name().c_str(), nframes, texts, engine.koe_event_count(), engine.se_event_count(), engine.pcm_event_count(),
                    engine.nwa_decode_count(), (unsigned long long)engine.koe_decoded_frames(), (unsigned long long)engine.mix_voice_samples(),
                    int(engine.mix_voice_peak()), (unsigned long long)engine.mix_sfx_samples(), int(engine.mix_sfx_peak()),
                    (unsigned long long)engine.mix_clipped_samples(), engine.exited() ? 1 : 0, engine.last_error().c_str());
        auto ov = engine.patch_overlay_files();
        std::printf("patch: overlay_hits=%zu face=%s\n", ov.size(), engine.current_font_face().c_str());
        for (const auto& l : ov) std::printf("patch_overlay: %s\n", l.c_str());
        print_runtime_diag(engine, "scene_diag");
        return 0;
    }
    // ---- 专项自测：按资源名播放 wav/ 下 SE（含 .nwa 解码；用于验证 NWA 真实文件解码/混音）----
    if (!sfx_test.empty()) {
        Frame fr; AudioChunk au;
        size_t pos = 0;
        int played = 0;
        while (pos <= sfx_test.size()) {
            size_t c = sfx_test.find(',', pos);
            std::string nm = sfx_test.substr(pos, c == std::string::npos ? std::string::npos : c - pos);
            if (!nm.empty()) {
                bool ok = engine.play_sfx_by_name(nm);
                std::printf("sfx_test: play [%s] ok=%d\n", nm.c_str(), ok ? 1 : 0);
                if (ok) ++played;
            }
            if (c == std::string::npos) break;
            pos = c + 1;
        }
        int nframes = frames >= 0 ? frames : 20;
        for (int f = 0; f < nframes; ++f) engine.step(fr, au);
        std::printf("sfx_test: played=%d frames=%d nwa_decodes=%d se_events=%d mixed_sfx_samples=%llu sfx_peak=%d clipped=%llu\n",
                    played, nframes, engine.nwa_decode_count(), engine.se_event_count(), (unsigned long long)engine.mix_sfx_samples(),
                    int(engine.mix_sfx_peak()), (unsigned long long)engine.mix_clipped_samples());
        return played > 0 ? 0 : 6;
    }
    int rc = 6;
    if (frames >= 0) rc = run_frames(engine, out, frames, auto_on, tw_off, shots, max_msgs, select_index, saveload_at, saveload_path, title_wait);
    else rc = run_legacy(engine, out, max_confirms, shots);
    {
        auto ov = engine.patch_overlay_files();
        auto ff = engine.patch_font_files();
        std::printf("patch: overlay_hits=%zu font_files=%zu face=%s\n", ov.size(), ff.size(), engine.current_font_face().c_str());
        for (const auto& s : ov) std::printf("patch_overlay: %s\n", s.c_str());
        for (const auto& s : ff) std::printf("patch_font: %s\n", s.c_str());
        // EVB 只读补丁覆盖层审计：完整清单（READ/UNUSED × size/offset）落盘便于验收核对
        std::string evb = engine.patch_evb_container();
        auto manifest = engine.patch_evb_manifest();
        if (!evb.empty()) {
            std::string dump = "status\tpath\tsize\toffset\n";
            size_t rd = 0; uint64_t rd_bytes = 0, total = 0;
            for (const auto& l : manifest) {
                dump += l; dump += "\n";
                if (l.rfind("READ\t", 0) == 0) ++rd;
                size_t a = l.find('\t'), b = l.find('\t', a + 1);
                if (a != std::string::npos && b != std::string::npos) {
                    uint64_t sz = std::strtoull(l.c_str() + b + 1, nullptr, 10);
                    total += sz; if (l.rfind("READ\t", 0) == 0) rd_bytes += sz;
                }
            }
            std::string mf = out + "/evb_manifest.tsv";
            write_file_utf8(mf, dump.data(), dump.size());
            std::printf("patch_evb: container=%s entries=%zu read=%zu unused=%zu read_bytes=%llu total_bytes=%llu manifest=%s\n",
                        evb.c_str(), manifest.size(), rd, manifest.size() - rd,
                        (unsigned long long)rd_bytes, (unsigned long long)total, mf.c_str());
            for (const auto& l : manifest)
                if (l.rfind("UNUSED\t", 0) == 0) { std::printf("patch_evb_unused: %s\n", l.c_str() + 7); break; }
        } else {
            std::printf("patch_evb: none\n");
        }
        std::printf("audio_events: koe=%d se=%d pcm=%d nwa_decodes=%d koe_frames=%llu mixed_voice_samples=%llu voice_peak=%d mixed_sfx_samples=%llu sfx_peak=%d clipped=%llu current_voice=[%s]\n",
                    engine.koe_event_count(), engine.se_event_count(), engine.pcm_event_count(), engine.nwa_decode_count(),
                    (unsigned long long)engine.koe_decoded_frames(), (unsigned long long)engine.mix_voice_samples(),
                    int(engine.mix_voice_peak()), (unsigned long long)engine.mix_sfx_samples(), int(engine.mix_sfx_peak()),
                    (unsigned long long)engine.mix_clipped_samples(), engine.current_voice().c_str());
    }
    print_runtime_diag(engine, "diag");
    return rc;
}
