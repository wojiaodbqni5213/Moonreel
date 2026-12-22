// VGEmu core — CatSystem2 (cs2) 引擎：KIF 归档 + HG-3 图像 + CatScene 脚本的轻量播放器
// 目标游戏：いきなりあなたに恋している / 突然之间发现我已恋上你 (APP=ikikoi)，并兼容汉化补丁 (UPDATE*.int / GBK)
//   - probe：version.pak APP=ikikoi + KIF 归档指纹
//   - 标题：SYS_TITLE.HG3 帧 1(背景)+3(版权)+2(Logo)+菜单按钮帧(100..700)，点击/确认进入正文
//   - 正文：CatScene(.cst) 解释器子集（文本/名字/点击、bg/cg/eg 图层、scale/pos/move/fade、wait、next/call）
//   - 文本：HF-3 消息窗帧 2/3 + GDI 字形（Windows 内置光栅，无需平台注入；也可 set_glyph_raster 覆盖）
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "vgemu/cs2_format.h"
#include "vgemu/audio.h"
#include "vgemu/engine.h"
#include "vgemu/soft_surface.h"
#include "vgemu/game_config.h"

namespace vgemu {

using cs2::CstLine;
using cs2::CstScene;

struct Cs2ImageData;

struct Cs2Stats {
    int archives = 0;
    int encrypted_archives = 0;
    int entries = 0;
    int scenes = 0;          // 进入过的 .cst 场景数（含切换）
    int messages = 0;        // 显示过的非空文本条数
    int clicks = 0;          // 等待并收到的点击次数
    int bg_switches = 0;     // bg 换图次数
    int cg_switches = 0;     // cg 换图次数
    int images_decoded = 0;
    int images_failed = 0;
    int title_frames = 0;
    int frames = 0;
    int width = 1024, height = 576;
    std::string title, first_scene;
    // 音频（R9）：CatSystem2 的 bgm / se / pcm(voice) 命令从 .int 归档读 OGG/WAV 解码进 AudioChunk
    int audio_bgm_plays = 0;   // 成功开始的 BGM 次数
    int audio_se_plays = 0;    // 成功开始的 SE 次数
    int audio_pcm_plays = 0;   // 成功开始的语音（pcm）次数
    int audio_failed = 0;      // 找不到/解码失败次数
    long long audio_samples = 0;  // 输出总采样数（交错 int16 个数）
    int audio_peak = 0;        // 输出峰值绝对值
    int audio_clipped = 0;     // 限幅样本数
};

class Cs2Engine : public IEngine {
public:
    Cs2Engine();
    ~Cs2Engine() override;

    const char* id() const override { return "cs2"; }
    const char* display_name() const override { return "CatSystem2 (cs2)"; }
    int probe(const GameSource& src) const override;
    bool start(const GameSource& src, std::string* err) override;
    bool step(Frame& frame, AudioChunk& audio) override;
    void input(int key, bool down) override;
    void set_pointer(int x, int y) override;
    std::string last_error() const override { return err_; }

    void set_glyph_raster(SoftGlyphRaster r) { glyph_ = std::move(r); }
    void set_auto_click(bool v) { auto_ = v; }
    bool exited() const { return state_ == State::Ended; }
    const Cs2Stats& stats() const { return stats_; }
    const std::string& status_text() const { return status_; }
    const std::string& log_text() const { return log_; }
    const std::string& current_message() const { return msg_text_; }
    const std::string& current_speaker() const { return msg_name_; }
    bool waiting_click() const { return blocked_click_; }
    bool in_story() const { return state_ == State::Story; }
    void log_line(const std::string& s);

    // 诊断：按文件名从归档读原始（已解密）字节
    bool read_file(const std::string& name, std::vector<uint8_t>& out) const;
    int find_file(const std::string& name) const;
    int archive_count() const { return (int)archives_.size(); }
    int entry_count(int archive_idx) const;

private:
    enum class State { Title, Story, Ended };
    struct Loc {
        int archive = -1;
        int entry = -1;
    };
    struct Picture {
        bool active = false;
        bool is_color = false;
        uint8_t cr = 0, cg = 0, cb = 0;
        std::string file;
        std::shared_ptr<Cs2ImageData> img;
        double x = 0, y = 0;          // 基准点在屏幕上的位置
        double scale_x = 1.0, scale_y = 1.0;
        double alpha = 1.0;           // 0..1
        // 动画
        bool moving = false;
        double mv_sx = 0, mv_sy = 0, mv_ex = 0, mv_ey = 0;
        int mv_total = 0, mv_t = 0;
        bool fading = false;
        double fd_from = 1.0, fd_to = 1.0;
        int fd_total = 0, fd_t = 0;
    };
    struct CallFrame {
        std::string name;
        std::shared_ptr<CstScene> scene;
        size_t pc = 0;
        size_t msg_index = 0;
    };

    void reset_story();
    void enter_scene(const std::string& name, bool push);
    void run_until_block();
    void execute_command(const std::string& line);
    void handle_audio_command(const std::vector<std::string>& w, const std::string& verb);
    bool load_audio_asset(const std::string& name, OggPcm& out);
    void pump_audio(AudioChunk& audio);
    void advance_animations();
    void handle_confirm();
    std::shared_ptr<Cs2ImageData> get_image(const std::string& name);
    void render_title();
    void render_story();
    void blit_rgba(const uint8_t* src, int sw, int sh, double dx, double dy, double scale_x, double scale_y,
                   double alpha, bool flip_y = false);
    void draw_picture(const Picture& p);
    void init_default_glyph();
    bool glyph_cached(uint32_t cp, int size, SoftGlyph& out);

    GameSource src_;
    std::vector<std::unique_ptr<cs2::KifArchive>> archives_;
    std::map<std::string, Loc> index_;
    int width_ = 1024, height_ = 576;
    std::string err_, status_, log_;
    Cs2Stats stats_;
    State state_ = State::Title;
    uint32_t vcode_key_ = 0;
    std::string vcode_, game_title_;

    // 归档图像缓存
    std::map<std::string, std::shared_ptr<Cs2ImageData>> img_cache_;
    std::map<std::string, bool> img_failed_;

    // 标题
    std::map<int, cs2::Hg3Frame> title_frames_;
    bool hover_start_ = false;

    // 消息窗
    std::map<int, cs2::Hg3Frame> mw_frames_;
    bool mw_ok_ = false;

    // 场景状态
    std::map<int, Picture> bg_;
    std::map<int, Picture> cg_;
    std::map<int, Picture> eg_;
    std::vector<CallFrame> stack_;
    std::string msg_name_, msg_text_, pending_name_;
    bool blocked_click_ = false;
    bool clicked_ = false;
    bool has_message_ = false;
    int wait_frames_ = 0;
    bool confirm_down_ = false;
    bool auto_ = false;
    int auto_timer_ = 0;
    int pointer_x_ = 0, pointer_y_ = 0;

    // 输入/渲染
    SoftGlyphRaster glyph_;
    SoftGlyphRaster glyph_cached_fn_;
    std::map<uint64_t, SoftGlyph> glyph_cache_;
    SoftSurface surface_;
    VgemuConfig game_cfg_;  // R7-09: vgemu_config.json + 外置 env（编码/字体辅助）

    // 音频（R9）：BGM 双通道循环、SE 多通道一次性、PCM 语音一次性
    struct AudioTrack {
        OggPcm pcm;
        double pos = 0.0;        // 当前采样帧（含重采样小数步进）
        bool active = false;
        bool loop = false;
        double gain = 1.0;       // 当前增益
        double gain_to = 1.0;    // 淡入淡出目标
        double gain_from = 1.0;
        int fade_total = 0, fade_t = 0;
        bool stop_after_fade = false;
    };
    std::map<int, AudioTrack> bgm_tracks_;
    std::map<int, AudioTrack> se_tracks_;
    AudioTrack voice_track_;
};

}  // namespace vgemu
