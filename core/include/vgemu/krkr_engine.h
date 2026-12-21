// VGEmu core — KiriKiri (XP3) 引擎与 TJS2 宿主
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "vgemu/engine.h"
#include "vgemu/game_config.h"
#include "vgemu/krkr_host.h"
#include "vgemu/overlay.h"
#include "vgemu/xp3.h"

namespace vgemu {

class KrkrEngine : public IEngine {
public:
    KrkrEngine();
    ~KrkrEngine() override;
    void input(int action, bool down) override;
    void set_pointer(int x, int y) override;  // 平台逻辑坐标 1280×720
    void set_glyph_raster(KrkrGlyphRaster r);  // 字形光栅器（可在 start 前或之后设置）
    bool exited() const;
    std::string log_text() const;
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
        size_t hxv4 = 0;    // 使用 Hxv4/CxdecV2 加密的归档数（KrkrZ 保护）
        size_t hxv4_decrypted = 0;  // 已加载 drip_program.json 并完成映射表解密的 Hxv4 归档数
    };
    const Stats& stats() const { return stats_; }
    bool hxv4_protected() const { return hxv4_protected_; }
    const std::vector<std::string>& mounts() const { return mounts_; }
    // Per-pack metadata-only audit (entry names/counts only; payloads are not read by the audit).
    // 状态说明（启动后可用）：例如 "data.xp3: 1234 files ..."
    const std::string& status_text() const { return status_; }
    const std::string& overlay_audit_text() const;
    const std::string& overlay_audit_json() const;
    bool write_overlay_audit(const std::string& text_path, const std::string& json_path,
                             std::string* err = nullptr) const;
    const Xp3Archive* pack(size_t i) const { return i < packs_.size() ? packs_[i].get() : nullptr; }
    size_t pack_count() const { return packs_.size(); }

private:
    std::vector<std::unique_ptr<Xp3Archive>> packs_;  // 后面的包覆盖前面的（patch 覆盖 data）
    std::vector<std::string> mounts_;
    OverlaySource pack_overlay_;
    std::vector<OverlayLayerAudit> pack_audit_;
    std::string overlay_audit_text_;
    std::string overlay_audit_json_;
    Stats stats_;
    std::string status_;
    std::string err_;
    // 宿主借用 packs_ 的指针，须先于归档销毁。
    std::unique_ptr<KrkrHost> host_;
    KrkrGlyphRaster glyph_raster_;
    VgemuConfig game_cfg_;              // per-game 外置编码/字体（json > env > auto；不改写游戏文件）
    std::string game_font_family_;      // 外置字体注册后解析出的家族名（GDI 字形回退候选）
    uint64_t elapsed_ms_ = 0;
    int pointer_x_ = 0, pointer_y_ = 0;
    bool running_ = false;
    bool hxv4_protected_ = false;
    std::vector<int> pack_priorities_;
    std::vector<size_t> pack_unaddressable_entries_;
    // source entry index -> OverlaySource detail index; SIZE_MAX means unaddressable.
    std::vector<std::vector<size_t>> pack_source_to_audit_entry_;
    void refresh_pack_audit(const std::string& game_root);
    void update_pack_audit_reports();
};

}  // namespace vgemu
