// VGEmu core — KiriKiri (krkr / XP3) 引擎实现
#include "vgemu/krkr_engine.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>

#include <exception>
#include <unordered_set>

#include "vgemu/fsutil.h"
#include "vgemu/krkr_host.h"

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

KrkrEngine::KrkrEngine() = default;
KrkrEngine::~KrkrEngine() = default;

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
    running_ = false;
    host_.reset();
    elapsed_ms_ = 0;
    pointer_x_ = pointer_y_ = 0;
    packs_.clear();
    mounts_.clear();
    stats_ = Stats{};
    status_.clear();
    err_.clear();
    hxv4_protected_ = false;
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
    uint64_t loose_size = 0;
    if (packs_.empty() && !file_size_utf8(src.root + "/startup.tjs", loose_size)) {
        err_ = "未找到可用的 XP3 资源包（data.xp3 等）";
        if (err) *err = err_;
        return false;
    }
    // 统计（同名以最后挂载的包为准）
    std::unordered_set<std::string> seen;
    seen.reserve(4096);
    for (auto it = packs_.rbegin(); it != packs_.rend(); ++it) {
        for (const auto& en : (*it)->entries()) {
            std::string low = lower_copy(en.name);
            if (!seen.insert(low).second) continue;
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
    for (const auto& p : packs_) {
        if (p->is_hxv4()) {
            hxv4_protected_ = true;
            ++stats_.hxv4;
        }
    }
    // Hxv4 解密：游戏目录下放 drip_program.json（Key）与可选 hxnames.lst（档名对照表）即可自动启用
    if (hxv4_protected_) {
        const std::string keys_path = src.root + "/drip_program.json";
        const std::string names_path = src.root + "/hxnames.lst";
        uint64_t ksz = 0;
        if (file_size_utf8(keys_path, ksz) && ksz > 0) {
            for (auto& p : packs_) {
                if (!p->is_hxv4()) continue;
                std::string ke;
                if (p->load_hxv4_keys(keys_path, &ke)) {
                    ++stats_.hxv4_decrypted;
                    p->load_hxv4_names(names_path);
                }
            }
        }
    }
    std::vector<std::pair<std::string, Xp3Archive*>> mounts;
    for (size_t i = 0; i < packs_.size(); ++i) mounts.emplace_back(mounts_[i], packs_[i].get());
    host_ = std::make_unique<KrkrHost>();
    if (glyph_raster_) host_->set_glyph_raster(glyph_raster_);
    try {
        running_ = host_->init(src.root, mounts, &err_) && host_->run_startup(&err_);
    } catch (const tjs2::ThrowSignal& ts) {
        err_ = "startup.tjs: " + ts.v.asString();
    } catch (const std::exception& ex) {
        err_ = std::string("startup.tjs: ") + ex.what();
    }
    if (!running_ && hxv4_protected_ && err_.find("字节码") != std::string::npos) {
        // Wamsoft Hxv4 / CxdecV2（KrkrZ）：脚本编译为 TJS2 字节码，归档含 Hxv4 加密映射表与内容过滤器
        err_ = "Hxv4/CxdecV2（KrkrZ）加密游戏：脚本为 TJS2 字节码，归档为 Hxv4 加密，当前 krkr 引擎不支持";
    }
    if (err) *err = err_;
    status_ = "KiriKiri (XP3): " + std::to_string(packs_.size()) + " packs, " +
              std::to_string(stats_.files) + " files, startup.tjs " + (running_ ? "OK" : "failed");
    if (hxv4_protected_)
        status_ += ", Hxv4/CxdecV2 protected (" + std::to_string(stats_.hxv4) + " packs)";
    if (stats_.hxv4_decrypted)
        status_ += ", Hxv4 decrypted (" + std::to_string(stats_.hxv4_decrypted) + " packs)";
    return running_;
}

bool KrkrEngine::exited() const { return host_ && host_->exited(); }
std::string KrkrEngine::log_text() const { return host_ ? host_->log_text() : std::string{}; }

void KrkrEngine::set_glyph_raster(KrkrGlyphRaster r) {
    glyph_raster_ = std::move(r);
    if (host_) host_->set_glyph_raster(glyph_raster_);
}

bool KrkrEngine::step(Frame& frame, AudioChunk& audio) {
    audio = AudioChunk{};
    if (!running_) {
        if (err_.empty() && !exited()) err_ = "krkr engine not started";
        return false;
    }
    try {
        if (!exited()) {
            constexpr unsigned step_ms = 16;
            host_->tick(elapsed_ms_ += step_ms);
            if (!exited()) host_->mix_audio(step_ms, audio);
        }
        host_->render(frame);
        // iOS 在成功取帧后查询退出标志，保留终帧。
        if (exited()) running_ = false;
        return true;
    } catch (const tjs2::ThrowSignal& ts) {
        err_ = "krkr tick: " + ts.v.asString();
    } catch (const std::exception& ex) {
        err_ = std::string("krkr step: ") + ex.what();
    }
    running_ = false;
    return false;
}

void KrkrEngine::set_pointer(int x, int y) {
    if (!running_ || exited()) return;
    pointer_x_ = int(int64_t(std::clamp(x, 0, 1279)) * host_->width() / 1280);
    pointer_y_ = int(int64_t(std::clamp(y, 0, 719)) * host_->height() / 720);
    host_->mouse_move(pointer_x_, pointer_y_);
}

void KrkrEngine::input(int action, bool down) {
    if (!running_ || exited()) return;
    if (action == 0 || action == 1) {
        if (down) host_->mouse_down(pointer_x_, pointer_y_, action);
        else host_->mouse_up(pointer_x_, pointer_y_, action);
        return;
    }
    // 平台 action 6 是右键的 CMVS 别名，不能重复派发。
    int vk;
    switch (action) {
        case 2: vk = 0x26; break;  // Up
        case 3: vk = 0x28; break;  // Down
        case 8: vk = 0x41; break;  // A (KAG toggle auto mode)
        default:
            // Raw virtual-key codes for letter keys allow history etc. in tests/UI.
            if (action >= 0x41 && action <= 0x5a) vk = action;
            else if (action >= 0x70 && action <= 0x7b) vk = action;
            else return;
    }
    if (down) host_->key_down(vk);
    else host_->key_up(vk);
}

}  // namespace vgemu

using vgemu::KrkrEngine;
REGISTER_ENGINE(KrkrEngine, "krkr", "KiriKiri (XP3)")
