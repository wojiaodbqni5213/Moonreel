// VGEmu core — KrkrZ（Wamsoft/Laplacian，Hxv4/CxdecV2 加密 + KAG-scrambled 脚本 + PSB 场景）引擎
// 目标游戏：何度目かのはじめまして（lapla.exe）。
// 运行链路：XP3(Hxv4) 解密读取 → start.ks/title.ks（FE FE 01 FF FE 头，bit-swap 解扰的 KAG 脚本）
//   → 游戏正文是 *.txt.scn（PSB 场景，{name, scenes:[{label,lines,texts,title}]}），
//   按 PSB lines 指令推进：envupdate 换背景/立绘、text 行显示对白、crossfade 转场等。
// 不执行 TJS2 字节码（startup.tjs 仅为引导，逻辑在此引擎内直接驱动 start.ks 的场景调用约定）。
#pragma once

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "vgemu/audio.h"
#include "vgemu/engine.h"
#include "vgemu/game_config.h"
#include "vgemu/krkrz_psb.h"
#include "vgemu/xp3.h"

namespace vgemu {

class KrkrzEngine : public IEngine {
public:
    KrkrzEngine();
    ~KrkrzEngine() override;

    const char* id() const override { return "krkrz"; }
    const char* display_name() const override { return "KrkrZ (TJS2 bytecode / Hxv4)"; }
    int probe(const GameSource& src) const override;
    bool start(const GameSource& src, std::string* err) override;
    bool step(Frame& frame, AudioChunk& audio) override;
    void input(int key, bool down) override;
    void set_pointer(int x, int y) override { (void)x; (void)y; }
    std::string last_error() const override { return err_; }
    bool exited() const { return exited_; }
    std::string log_text() const;

    struct Stats {
        size_t packs = 0;          // 挂载的 xp3 数
        size_t files = 0;          // 去重后条目数
        size_t renamed = 0;        // 已还原真实名的条目数
        size_t ks = 0;             // .ks 脚本
        size_t scenes = 0;         // .txt.scn 场景
        size_t images = 0;         // png/jpg/tlg
        size_t audio = 0;          // ogg
        size_t hxv4_decrypted = 0; // 完成映射表解密的包数
        size_t scene_lines = 0;    // 当前场景指令数
        size_t scene_texts = 0;    // 当前场景文本数
        size_t text_shown = 0;     // 已显示的对白数
        size_t bg_changes = 0;     // 背景切换次数
    };
    const Stats& stats() const { return stats_; }
    const std::string& status_text() const { return status_; }

    // 平台字形光栅注入（桌面 GDI / iOS CoreText）；未设置时文本按估算宽度留空
    struct Glyph {
        int width = 0, height = 0;
        int advance = 0;
        std::vector<uint8_t> alpha;  // width*height 覆盖度
    };
    using GlyphRaster = std::function<bool(uint32_t codepoint, int size, Glyph&)>;
    void set_glyph_raster(GlyphRaster r) { glyph_raster_ = std::move(r); }

private:
    struct SceneState;  // PSB 场景解释状态
    friend struct SceneState;

    // 归档层
    std::vector<std::unique_ptr<Xp3Archive>> packs_;
    std::vector<std::string> mounts_;
    std::map<std::string, size_t> by_name_;   // 小写名 → (pack index<<32 | entry index) 简化为全局线性查找辅助
    struct NamedEntry {
        Xp3Archive* arc;
        size_t index;
    };
    std::map<std::string, NamedEntry> files_;  // 小写路径 → 条目（后挂载覆盖）

    // 脚本层
    std::map<std::string, std::string> ks_cache_;  // 解扰后的 .ks 文本（小写名 → 内容）

    // 场景层
    std::unique_ptr<SceneState> scene_;

    // 渲染层
    int win_w_ = 1280, win_h_ = 720;
    std::vector<uint8_t> bg_bgra_;  // 当前背景 BGRA
    int bg_w_ = 0, bg_h_ = 0;
    std::string bg_name_;
    std::vector<uint8_t> bg_prev_bgra_;  // 转场前背景
    int bg_prev_w_ = 0, bg_prev_h_ = 0;
    int fade_ms_ = 0, fade_elapsed_ = 0;  // crossfade
    std::vector<uint8_t> ev_bgra_;        // 事件图叠层 BGRA（全屏叠加）
    int ev_w_ = 0, ev_h_ = 0;
    std::string ev_name_;
    std::string title_text_;               // 标题（title.ks *init| 后文本）
    std::string game_title_;               // 场景 title（如 プロローグ）
    std::string speaker_, dialog_;         // 当前对白
    std::vector<std::string> dialog_history_;
    uint64_t frame_no_ = 0;
    uint64_t last_advance_frame_ = 0;
    bool running_ = false;
    bool exited_ = false;
    bool started_ = false;   // 已进入正文场景（title 之后）
    std::string err_;
    std::string status_;
    std::vector<std::string> logs_;
    Stats stats_{};
    GlyphRaster glyph_raster_;
    VgemuConfig game_cfg_;   // per-game 外置编码/字体（json > env > auto）
    const GameSource* src_ = nullptr;
    std::string root_;
    // 音频：BGM（循环）与 voice（一次性）
    struct AudioTrack {
        OggPcm pcm;
        size_t cursor = 0;   // 源采样帧位置
        bool playing = false;
        bool loop = false;
        int loops_left = 0;  // loop 模式下的剩余循环次数（<0 无限）
    };
    AudioTrack bgm_;
    AudioTrack voice_;
    std::string bgm_name_, voice_name_;
    void mix_audio_into(AudioChunk& audio);
    bool start_audio_track(AudioTrack& t, const std::string& storage, bool loop);
    void stop_audio_track(AudioTrack& t) { t.playing = false; t.pcm.pcm.clear(); t.cursor = 0; }

    bool read_file(const std::string& name, std::vector<uint8_t>& out);
    bool read_ks(const std::string& name, std::string& out);          // .ks 解扰
    bool load_scene_psb(const std::string& name, KrkrzPsb& psb);      // 场景 PSB
    bool decode_image_bytes(const std::vector<uint8_t>& raw, std::vector<uint8_t>& bgra, int& w, int& h,
                            std::string* err);
    void draw_background();
    void draw_text_ui();
    void push_log(const std::string& s);
    bool advance_scene();  // 推进场景直到需要等待（对白/转场）
};

}  // namespace vgemu
