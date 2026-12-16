// VGEmu core — KiriKiri (krkr / XP3) 引擎骨架实现
#include "vgemu/krkr_engine.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>

#include "vgemu/fsutil.h"

namespace vgemu {

namespace {

// 按优先级从低到高挂载：data → 附加包 → patch（后挂载的覆盖先挂载的）
const char* kXp3Candidates[] = {
    "data.xp3",     "data2.xp3",  "data3.xp3",   "bgimage.xp3", "fgimage.xp3", "image.xp3",  "scn.xp3",
    "voice.xp3",    "sound.xp3",  "audio.xp3",   "video.xp3",   "movie.xp3",   "rule.xp3",   "extra.xp3",
    "steam.xp3",    "vol1.xp3",   "vol2.xp3",    "patch.xp3",   "patch2.xp3",  "patch3.xp3", "patch4.xp3",
    "patch5.xp3",   "patch6.xp3", "patch7.xp3",  "patch8.xp3",  "patch9.xp3",  "patch10.xp3",
};

std::string lower_copy(const std::string& s) {
    std::string o = s;
    for (auto& c : o) c = (char)std::tolower((unsigned char)c);
    return o;
}

std::string ext_of(const std::string& name) {
    size_t dot = name.find_last_of('.');
    if (dot == std::string::npos) return "";
    return lower_copy(name.substr(dot + 1));
}

}  // namespace

int KrkrEngine::probe(const GameSource& src) const {
    if (!src.file_size) return 0;
    uint64_t sz = 0;
    // 标准 KiriKiri 游戏：根目录有 data.xp3（常见还有 patch*.xp3 / bgimage.xp3 / voice.xp3 等）
    if (src.file_size("data.xp3", sz) && sz >= 0x20) {
        int score = 92;
        uint64_t s2 = 0;
        if (src.file_size("patch.xp3", s2) || src.file_size("patch2.xp3", s2) || src.file_size("bgimage.xp3", s2) ||
            src.file_size("voice.xp3", s2) || src.file_size("image.xp3", s2))
            score = 96;
        return score;
    }
    // 没有 data.xp3：只有若干附加 xp3 的情况（少见）
    int extra = 0;
    for (const char* n : kXp3Candidates) {
        if (std::strcmp(n, "data.xp3") == 0) continue;
        uint64_t s = 0;
        if (src.file_size(n, s) && s >= 0x20) ++extra;
    }
    if (extra >= 2) return 60;
    if (extra == 1) return 45;
    return 0;
}

bool KrkrEngine::start(const GameSource& src, std::string* err) {
    packs_.clear();
    mounts_.clear();
    stats_ = Stats{};
    status_.clear();
    err_.clear();
    started_ = false;
    emitted_placeholder_ = false;
    if (src.root.empty()) {
        err_ = "empty game root";
        if (err) *err = err_;
        return false;
    }
    std::string e;
    auto mount = [&](const std::string& rel) {
        std::string path = src.root + "/" + rel;
        uint64_t sz = 0;
        if (!file_size_utf8(path, sz) || sz < 0x20) return;
        auto arc = std::make_unique<Xp3Archive>();
        if (!arc->open(path, &e)) {
            // 不是合法 XP3（例如某些游戏把 exe 改名）就跳过
            return;
        }
        mounts_.push_back(rel);
        packs_.push_back(std::move(arc));
    };
    for (const char* n : kXp3Candidates) mount(n);
    // 语音/附加资源包常放在子目录（如 sys/voice01.xp3 ... sys/voice07.xp3）
    for (int i = 1; i <= 20; ++i) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "sys/voice%02d.xp3", i);
        mount(buf);
    }
    for (const char* sub : {"sys/se.xp3", "sys/bgm.xp3", "sys/patch.xp3", "sys/patch2.xp3", "sys/data.xp3"}) mount(sub);
    if (packs_.empty()) {
        err_ = "未找到可用的 XP3 资源包（data.xp3 等）";
        if (err) *err = err_;
        return false;
    }
    // 统计（同名以最后挂载的包为准）
    std::vector<std::string> seen;
    seen.reserve(4096);
    for (auto it = packs_.rbegin(); it != packs_.rend(); ++it) {
        for (const auto& en : (*it)->entries()) {
            std::string low = lower_copy(en.name);
            bool dup = false;
            for (const auto& s : seen)
                if (s == low) {
                    dup = true;
                    break;
                }
            if (dup) continue;
            seen.push_back(low);
            ++stats_.files;
            std::string ext = ext_of(en.name);
            if (ext == "tjs") ++stats_.tjs;
            else if (ext == "ks") ++stats_.ks;
            else if (ext == "png" || ext == "jpg" || ext == "jpeg" || ext == "bmp" || ext == "tlg" || ext == "webp" || ext == "psd")
                ++stats_.images;
            else if (ext == "ogg" || ext == "wav" || ext == "mp3" || ext == "opus" || ext == "m4a") ++stats_.audio;
            else ++stats_.other;
        }
    }
    // 脚本识别：startup.tjs（KiriKiri 启动入口）
    std::string startup_kind = "缺失";
    for (auto it = packs_.rbegin(); it != packs_.rend(); ++it) {
        int idx = (*it)->find("startup.tjs");
        if (idx < 0) continue;
        std::vector<uint8_t> data;
        if ((*it)->read((size_t)idx, data, &e)) {
            if (data.size() >= 4 && std::memcmp(data.data(), "TJS2", 4) == 0)
                startup_kind = "TJS2 字节码(" + std::to_string(data.size()) + "B)";
            else if (data.size() >= 2 && data[0] == 0xFF && data[1] == 0xFE)
                startup_kind = "UTF-16LE 文本(" + std::to_string(data.size()) + "B)";
            else if (data.size() >= 3 && data[0] == 0xEF && data[1] == 0xBB && data[2] == 0xBF)
                startup_kind = "UTF-8 文本(" + std::to_string(data.size()) + "B)";
            else
                startup_kind = "文本(" + std::to_string(data.size()) + "B)";
        } else {
            startup_kind = "读取失败(" + e + ")";
        }
        break;
    }
    char buf[512];
    std::snprintf(buf, sizeof(buf),
                  "KiriKiri (XP3) 已识别：挂载 %zu 个包（%s），共 %zu 个文件（.tjs %zu / .ks %zu / 图片 %zu / 音频 %zu），startup.tjs=%s。"
                  "TJS2 脚本虚拟机与 KAG3 场景解释尚未实现，暂不能运行游戏。",
                  packs_.size(), [&]() {
                      std::string j;
                      for (size_t i = 0; i < mounts_.size() && i < 6; ++i) {
                          if (i) j += ",";
                          j += mounts_[i];
                      }
                      return j;
                  }().c_str(),
                  stats_.files, stats_.tjs, stats_.ks, stats_.images, stats_.audio, startup_kind.c_str());
    status_ = buf;
    started_ = true;
    if (err) err->clear();
    return true;
}

bool KrkrEngine::step(Frame& frame, AudioChunk& audio) {
    audio = AudioChunk{};
    if (!started_) {
        err_ = "krkr engine not started";
        return false;
    }
    if (!emitted_placeholder_) {
        // 输出一帧占位画面（深色渐变 + 顶部细条），随后由上层显示状态文字
        const int w = 1280, h = 720;
        frame.width = w;
        frame.height = h;
        frame.rgba.assign((size_t)w * h * 4, 0);
        for (int y = 0; y < h; ++y) {
            float t = (float)y / (float)(h - 1);
            uint8_t r = (uint8_t)(14 + 22 * t);
            uint8_t g = (uint8_t)(10 + 10 * t);
            uint8_t b = (uint8_t)(24 + 30 * t);
            uint8_t* row = &frame.rgba[(size_t)y * w * 4];
            for (int x = 0; x < w; ++x) {
                row[x * 4 + 0] = r;
                row[x * 4 + 1] = g;
                row[x * 4 + 2] = b;
                row[x * 4 + 3] = 255;
            }
        }
        emitted_placeholder_ = true;
        return true;
    }
    // 尚未实现脚本 VM：返回 false，上层显示 last_error
    err_ = status_.empty() ? "KiriKiri 引擎尚未实现" : status_;
    return false;
}

}  // namespace vgemu

using vgemu::KrkrEngine;
REGISTER_ENGINE(KrkrEngine, "krkr", "KiriKiri (XP3)")
