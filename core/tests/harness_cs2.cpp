// VGEmu — cs2 引擎独立自测 harness（自写 main）
// 用法: harness_cs2.exe <game_dir> [out_dir] [--max-messages N] [--max-frames N] [--extract archive entry out_file]
// 流程: probe → start → 标题截图 → 点击「スタート」进入正文 → 自动点击推进对白，
//       保存每条/每个背景切换的截图(PNG)与日志，打印统计。
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "vgemu/cs2_engine.h"
#include "vgemu/cs2_format.h"
#include "vgemu/engine.h"
#include "vgemu/fsutil.h"
#include "../third_party/miniz.h"

using namespace vgemu;

#ifdef _WIN32
#include <windows.h>
#endif

static std::string to_utf8(const std::wstring& w) {
#ifdef _WIN32
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string s((size_t)(n > 0 ? n - 1 : 0), '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &s[0], n, nullptr, nullptr);
    return s;
#else
    return std::string(w.begin(), w.end());
#endif
}

static void put_be32(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back((uint8_t)(v >> 24));
    b.push_back((uint8_t)(v >> 16));
    b.push_back((uint8_t)(v >> 8));
    b.push_back((uint8_t)v);
}
static void put_chunk(std::vector<uint8_t>& b, const char* type, const std::vector<uint8_t>& data) {
    put_be32(b, (uint32_t)data.size());
    b.insert(b.end(), type, type + 4);
    b.insert(b.end(), data.begin(), data.end());
    uint32_t crc = (uint32_t)mz_crc32(MZ_CRC32_INIT, b.data() + b.size() - data.size() - 4, data.size() + 4);
    put_be32(b, crc);
}

static bool save_png(const std::string& path, int w, int h, const std::vector<uint8_t>& rgba) {
    if (w <= 0 || h <= 0 || rgba.size() < (size_t)w * h * 4) return false;
    std::vector<uint8_t> raw((size_t)h * (w * 4 + 1));
    for (int y = 0; y < h; ++y) {
        uint8_t* row = raw.data() + (size_t)y * (w * 4 + 1);
        row[0] = 0;
        std::memcpy(row + 1, rgba.data() + (size_t)y * w * 4, (size_t)w * 4);
    }
    mz_ulong bound = mz_compressBound((mz_ulong)raw.size());
    std::vector<uint8_t> z(bound);
    if (mz_compress2(z.data(), &bound, raw.data(), (mz_ulong)raw.size(), 4) != MZ_OK) return false;
    z.resize(bound);
    std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    std::vector<uint8_t> ihdr;
    put_be32(ihdr, (uint32_t)w);
    put_be32(ihdr, (uint32_t)h);
    ihdr.push_back(8);
    ihdr.push_back(6);
    ihdr.push_back(0);
    ihdr.push_back(0);
    ihdr.push_back(0);
    put_chunk(png, "IHDR", ihdr);
    put_chunk(png, "IDAT", z);
    put_chunk(png, "IEND", {});
    return write_file_utf8(path, png.data(), png.size());
}

static uint64_t frame_hash(const vgemu::Frame& f) {
    uint64_t h = 1469598103934665603ull;
    size_t step = 97;
    for (size_t i = 0; i < f.rgba.size(); i += step) {
        h ^= f.rgba[i];
        h *= 1099511628211ull;
    }
    return h;
}

static int count_nonblack(const vgemu::Frame& f) {
    int c = 0;
    for (size_t i = 0; i + 3 < f.rgba.size(); i += 4 * 17) {
        if (f.rgba[i] > 8 || f.rgba[i + 1] > 8 || f.rgba[i + 2] > 8) ++c;
    }
    return c;
}

int wmain(int argc, wchar_t** argv) {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
#endif
    std::vector<std::string> args;
    for (int i = 0; i < argc; ++i) args.push_back(to_utf8(argv[i]));
    if (args.size() < 2) {
        std::fprintf(stderr, "usage: harness_cs2 <game_dir> [out_dir] [--max-messages N] [--max-frames N] [--extract archive entry out]\n");
        return 2;
    }
    std::string game_dir = args[1];
    std::string out_dir = argc >= 3 && args[2][0] != '-' ? args[2] : "G:/VGEmuTmp/cs2/out";
    int max_messages = 14;
    int max_frames = 60000;
    for (size_t i = 2; i < args.size(); ++i) {
        if (args[i] == "--max-messages" && i + 1 < args.size()) max_messages = std::atoi(args[i + 1].c_str());
        if (args[i] == "--max-frames" && i + 1 < args.size()) max_frames = std::atoi(args[i + 1].c_str());
    }

    // 独立格式自检：KIF 列表/读取 + 指定条目导出（可用于人工检查）
    vgemu::GameSource src = vgemu::make_dir_source(game_dir);
    if (args.size() >= 6 && args[2] == "--extract") {
        // --extract archive entry out
        std::string arc = game_dir + "/" + args[3];
        vgemu::cs2::KifArchive k;
        std::string e;
        if (!k.open(arc, 0, &e)) {
            std::fprintf(stderr, "open failed: %s\n", e.c_str());
            return 1;
        }
        int idx = k.find(args[4]);
        if (idx < 0) {
            std::fprintf(stderr, "entry not found: %s\n", args[4].c_str());
            return 1;
        }
        std::vector<uint8_t> data;
        if (!k.read(idx, data)) {
            std::fprintf(stderr, "read failed\n");
            return 1;
        }
        write_file_utf8(args[5], data.data(), data.size());
        std::string nm = k.entries()[idx].name;
        std::printf("extracted %s -> %s (%zu bytes, encrypted=%d)\n", nm.c_str(), args[5].c_str(), data.size(), (int)k.encrypted());
        return 0;
    }

    ensure_dir_utf8(out_dir);
    std::string log;
    auto L = [&](const std::string& s) {
        log += s;
        log += "\n";
        std::printf("%s\n", s.c_str());
    };

    vgemu::Cs2Engine eng;
    int score = eng.probe(src);
    {
        char b[128];
        std::snprintf(b, sizeof(b), "probe=%d", score);
        L(b);
    }
    // 顺带打印注册表里各引擎的 probe 作为对照
    auto& reg = vgemu::EngineRegistry::instance();
    for (const auto& id : reg.ids()) {
        auto e = reg.create(id);
        int sc = e ? e->probe(src) : -1;
        char b[128];
        std::snprintf(b, sizeof(b), "  registry probe: %s = %d", id.c_str(), sc);
        L(b);
    }

    std::string err;
    if (!eng.start(src, &err)) {
        L("start FAIL: " + err);
        write_file_utf8(out_dir + "/harness.log", log.data(), log.size());
        return 1;
    }
    L(eng.log_text());
    vgemu::Frame frame;
    vgemu::AudioChunk audio;
    eng.step(frame, audio);
    if (!save_png(out_dir + "/01_title.png", frame.width, frame.height, frame.rgba)) L("save title failed");
    {
        char b[160];
        std::snprintf(b, sizeof(b), "title frame: %dx%d nonblack=%d hash=%016llx", frame.width, frame.height,
                      count_nonblack(frame), (unsigned long long)frame_hash(frame));
        L(b);
    }
    // 鼠标移到「スタート」按钮上，验证 hover 状态
    eng.set_pointer(336, 488);
    eng.step(frame, audio);
    save_png(out_dir + "/02_title_hover.png", frame.width, frame.height, frame.rgba);

    // 点击进入正文
    eng.input(0, true);
    eng.input(0, false);

    int saved_shots = 0;
    int distinct = 0;
    uint64_t last_hash = 0;
    int last_msg_count = 0;
    int last_bg_sw = -1, last_cg_sw = -1;
    int total_frames = 0;
    int clicks_done = 0;
    int idle_after_click = 0;
    std::vector<std::string> transcript;
    std::map<std::string, int> bg_seen;

    for (int i = 0; i < max_frames && eng.in_story(); ++i) {
        eng.step(frame, audio);
        ++total_frames;
        uint64_t h = frame_hash(frame);
        if (h != last_hash) {
            ++distinct;
            last_hash = h;
        }
        const auto& st = eng.stats();
        bool waiting = eng.waiting_click();
        if (waiting && st.messages >= last_msg_count) {
            std::string msg = eng.current_message();
            std::string spk = eng.current_speaker();
            bool new_msg = st.messages != last_msg_count;
            bool new_bg = st.bg_switches != last_bg_sw || st.cg_switches != last_cg_sw;
            if (new_msg || new_bg) {
                char b[256];
                std::snprintf(b, sizeof(b), "msg#%02d [bg_sw=%d cg_sw=%d imgs=%d fail=%d] speaker=\"%s\" text=\"%s\"", st.messages,
                              st.bg_switches, st.cg_switches, st.images_decoded, st.images_failed, spk.c_str(), msg.c_str());
                transcript.push_back(b);
                if ((int)transcript.size() <= max_messages || new_bg) {
                    char fn[128];
                    std::snprintf(fn, sizeof(fn), "/shot_%02d_msg%02d_bg%d_cg%d.png", ++saved_shots, st.messages, st.bg_switches,
                                  st.cg_switches);
                    save_png(out_dir + fn, frame.width, frame.height, frame.rgba);
                }
                last_msg_count = st.messages;
                last_bg_sw = st.bg_switches;
                last_cg_sw = st.cg_switches;
            }
            if ((int)transcript.size() >= max_messages && st.bg_switches >= 2) break;
            // 点击推进
            eng.input(0, true);
            eng.input(0, false);
            ++clicks_done;
            idle_after_click = 0;
        }
    }
    const auto& st = eng.stats();
    for (const auto& t : transcript) L(t);
    {
        char b[512];
        std::snprintf(b, sizeof(b),
                      "SUMMARY probe=%d archives=%d encrypted=%d entries=%d scenes=%d messages=%d clicks=%d bg_switches=%d "
                      "cg_switches=%d images_decoded=%d images_failed=%d frames=%d distinct=%d shots=%d state=%s",
                      score, st.archives, st.encrypted_archives, st.entries, st.scenes, st.messages, st.clicks, st.bg_switches,
                      st.cg_switches, st.images_decoded, st.images_failed, total_frames, distinct, saved_shots,
                      eng.exited() ? "ended" : (eng.in_story() ? "story" : "title"));
        L(b);
    }
    L(eng.log_text());
    write_file_utf8(out_dir + "/harness.log", log.data(), log.size());
    bool ok = st.messages >= 3 && st.bg_switches >= 2 && st.images_decoded >= 3 && st.images_failed == 0 && saved_shots >= 3;
    std::printf("HARNESS %s\n", ok ? "OK" : "FAIL");
    return ok ? 0 : 1;
}

#ifndef _WIN32
int main(int argc, char** argv) {
    std::vector<std::wstring> w;
    for (int i = 0; i < argc; ++i) w.emplace_back(argv[i], argv[i] + std::strlen(argv[i]));
    std::vector<wchar_t*> p;
    for (auto& s : w) p.push_back(&s[0]);
    return wmain(argc, p.data());
}
#endif
