// VGEmu core — KiriKiri (krkr / XP3) 引擎骨架
// 当前阶段：引擎指纹识别 + XP3 资源包挂载/读取 + 资源统计 + 首帧占位画面。
// TJS2 脚本虚拟机 / KAG3 场景解释 / 图形层 尚未实现，step() 在输出一帧后返回 false 并给出状态说明。
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "vgemu/engine.h"
#include "vgemu/xp3.h"

namespace vgemu {

class KrkrEngine : public IEngine {
public:
    KrkrEngine() = default;
    const char* id() const override { return "krkr"; }
    const char* display_name() const override { return "KiriKiri (XP3)"; }
    int probe(const GameSource& src) const override;
    bool start(const GameSource& src, std::string* err) override;
    bool step(Frame& frame, AudioChunk& audio) override;
    std::string last_error() const override { return err_; }

    struct Stats {
        size_t files = 0;
        size_t tjs = 0;     // .tjs 脚本
        size_t ks = 0;      // .ks 场景脚本（KAG）
        size_t images = 0;  // png/jpg/bmp/tlg/webp
        size_t audio = 0;   // ogg/wav/mp3
        size_t other = 0;
    };
    const Stats& stats() const { return stats_; }
    const std::vector<std::string>& mounts() const { return mounts_; }
    // 状态说明（启动后可用）：例如 "data.xp3: 1234 files ..."
    const std::string& status_text() const { return status_; }
    const Xp3Archive* pack(size_t i) const { return i < packs_.size() ? packs_[i].get() : nullptr; }
    size_t pack_count() const { return packs_.size(); }

private:
    std::vector<std::unique_ptr<Xp3Archive>> packs_;  // 后面的包覆盖前面的（patch 覆盖 data）
    std::vector<std::string> mounts_;
    Stats stats_;
    std::string status_;
    std::string err_;
    bool started_ = false;
    bool emitted_placeholder_ = false;
};

}  // namespace vgemu
