// VGEmu — Siglus 验收/演示 harness（纯 core API，不依赖 Win32 窗口）
//
// 编译（Git Bash）：
//   export PATH=/g/dev/w64devkit/bin:$PATH
//   g++ -std=c++17 -O2 -I G:/VGEmu/core/include -c G:/VGEmu/core/src/siglus_format.cpp -o G:/VGEmuTmp/build_siglus/siglus_format.o
//   g++ -std=c++17 -O2 -I G:/VGEmu/core/include -c G:/VGEmu/core/src/siglus_engine.cpp -o G:/VGEmuTmp/build_siglus/siglus_engine.o
//   g++ -std=c++17 -O2 -I G:/VGEmu/core/include -c G:/VGEmu/core/tests/harness_siglus.cpp -o G:/VGEmuTmp/build_siglus/harness_siglus.o
//   g++ -std=c++17 -O2 -I G:/VGEmu/core/include G:/VGEmuTmp/build_siglus/siglus_format.o G:/VGEmuTmp/build_siglus/siglus_engine.o \
//       G:/VGEmuTmp/build_siglus/harness_siglus.o G:/VGEmu/core/build/engine.o G:/VGEmu/core/build/fsutil.o \
//       G:/VGEmu/core/build/audio.o G:/VGEmu/core/build/stb_vorbis.o G:/VGEmu/core/build/jpeg.o G:/VGEmu/core/build/soft_surface.o \
//       -o G:/VGEmuTmp/build_siglus/harness_siglus.exe -lgdi32 -lpowrprof
// 运行：
//   G:/VGEmuTmp/build_siglus/harness_siglus.exe --out G:/VGEmuTmp/siglus > G:/VGEmuTmp/siglus/v2_harness.log 2>&1
//   可选: --root <游戏目录> --font <字体名> --max-confirms N
#include "vgemu/engine.h"
#include "vgemu/siglus_engine.h"
#include "vgemu/fsutil.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::string root = "E:/新建文件夹 (16)/【PC】罚抄_PLUS/罚抄_PLUS";
    std::string out = "G:/VGEmuTmp/siglus";
    std::string font;
    int max_confirms = 70;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--root" && i + 1 < argc) root = argv[++i];
        else if (a == "--out" && i + 1 < argc) out = argv[++i];
        else if (a.rfind("--font=", 0) == 0) font = a.substr(7);
        else if (a == "--font" && i + 1 < argc) font = argv[++i];
        else if (a == "--max-confirms" && i + 1 < argc) max_confirms = std::atoi(argv[++i]);
    }
    ensure_dir_utf8(out);
    auto src = make_dir_source(root);
    SiglusEngine engine;
    int score = engine.probe(src);
    std::printf("probe=%d\n", score);
    std::string err;
    if (!engine.start(src, &err)) { std::printf("start=FAIL %s\n", err.c_str()); return 2; }
    std::printf("start=OK id=%s display=%s\n", engine.id(), engine.display_name());
    if (!font.empty()) engine.set_font_face(font);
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
    };
    // 1) 启动 → 标题
    pump(false);
    if (!engine.showing_title()) { std::printf("title=FAIL %s\n", engine.last_error().c_str()); return 3; }
    title_frame = frame;
    bool ok = write_png(out + "/v2_title.png", frame);
    std::printf("title frame: title=1 face=%s hash=%016llx png=%s\n", engine.current_font_face().c_str(),
                (unsigned long long)fnv1a(frame), ok ? "v2_title.png" : "WRITE_FAIL");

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
        // 字体切换期间对白/说话人不得变化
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
    std::printf("summary: frames=%d scene=%s bg=%s sprite=%s bgm=%s lines_shown=%d bg_changes=%d chr_changes=%d exited=%d error=[%s]\n",
                frames_done, engine.current_scene_name().c_str(), engine.current_background().c_str(),
                engine.current_sprite().c_str(), engine.current_bgm().c_str(), line_no, bg_changes, chr_changes,
                engine.exited() ? 1 : 0, engine.last_error().c_str());
    return (engine.showing_title() || !first_line_frame.width || bg_changes < 1 || chr_changes < 1) ? 6 : 0;
}
