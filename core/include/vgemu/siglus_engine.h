#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include "vgemu/engine.h"
#include "vgemu/soft_surface.h"

namespace vgemu {

using SiglusFontRaster = std::function<bool(const std::string& face_utf8, uint32_t codepoint,
                                           int size, SoftGlyph& out)>;

// Siglus scene-player subset, presently targeted at Rewrite+.
class SiglusEngine final : public IEngine {
public:
    SiglusEngine();
    ~SiglusEngine() override;
    const char* id() const override { return "siglus"; }
    const char* display_name() const override { return "SiglusEngine"; }
    int probe(const GameSource& src) const override;
    bool start(const GameSource& src, std::string* err) override;
    bool step(Frame& frame, AudioChunk& audio) override;
    void input(int key, bool down) override;
    void set_pointer(int x, int y) override;
    std::string last_error() const override;
    void set_font_raster(SiglusFontRaster raster);
    void set_glyph_raster(SoftGlyphRaster raster);
    void set_font_face(const std::string& face_utf8);
    void cycle_font();
    void set_auto_click(bool enabled);
    bool exited() const;
    // 诊断/验收用只读状态（不参与播放器主流程）
    bool showing_title() const;
    std::string current_scene_name() const;
    std::string current_text() const;      // 当前已显示出来的文字（逐字效果下为已显示部分）
    std::string current_full_text() const; // 当前整页文本
    std::string current_speaker() const;
    std::string current_font_face() const;
    std::string current_bgm() const;
    std::string current_background() const;
    std::string current_sprite() const;
    std::string current_cg() const;
    int canvas_width() const;
    int canvas_height() const;
    bool text_waiting() const;    // 当前停留在等待确认（显示对白）
    bool text_typing() const;     // 逐字显示尚未完成
    bool in_choices() const;      // 当前显示选择支等待选择
    int choice_count() const;
    std::vector<std::string> choices() const;
    void set_typewriter(bool enabled);
    bool typewriter_enabled() const;
    // 运行时存读档（默认写入游戏目录 savedata/vgemu_slot0.sav）；
    // 播放器未要求时不自动调用，harness 可用于回归验证。
    bool save_state(const std::string& path = {});
    bool load_state(const std::string& path = {});
    void set_auto_choice(int index);     // 自动推进遇到选择支时选的分支序号（默认 0）
    int transition_count() const;        // wipe/转场触发次数
    int choice_event_count() const;      // 累计出现的选择支次数
    int scene_hop_count() const;         // 连续场景自动切换/返回次数
    void redraw(Frame& frame);           // 仅重绘当前状态（不推进 VM），供读档后像素一致性校验
    // 补丁覆盖审计：本实例启动以来实际命中的 .chs 覆盖资源（去重，按首次读取顺序）与字体补丁文件
    std::vector<std::string> patch_overlay_files() const;
    std::vector<std::string> patch_font_files() const;
    // EVB 补丁覆盖层审计：容器 exe 路径（未挂载为空）与逐条清单 "READ|UNUSED\t<path>\t<size>\t<offset>"
    std::string patch_evb_container() const;
    std::vector<std::string> patch_evb_manifest() const;
    // 在月/SSR 标题多按钮（真实素材 _mm00_start/continue/config/extra/quit）：id、中心坐标、当前面板
    std::vector<std::string> title_button_ids() const;
    bool title_button_center(const std::string& id, int& x, int& y) const;
    std::string title_panel() const;  // "root" / "config" / "extra" / "continue"
    // OMV 过场/特效动画（mov/<name>.omv → Ogg Theora）：手动触发/诊断（脚本 STAGE op 121 也会触发）
    bool play_movie(const std::string& name);
    int movie_event_count() const;
    std::string current_movie() const;
    int movie_frames_shown() const;
    // g00 补丁覆盖自测：按引擎真实资源解析路径读取逻辑名并解码 cut0；返回 {"<used_path>\t<w>x<h>", ...}
    std::vector<std::string> g00_patch_selftest();
    // 音频诊断（OVK 语音 / NWA 音效解码与混音证据）
    int koe_event_count() const;
    int se_event_count() const;
    int pcm_event_count() const;
    int nwa_decode_count() const;
    uint64_t koe_decoded_frames() const;
    uint64_t mix_voice_samples() const;
    int32_t mix_voice_peak() const;
    uint64_t mix_sfx_samples() const;
    int32_t mix_sfx_peak() const;
    std::string current_voice() const;
    uint64_t mix_clipped_samples() const;
    // 诊断/验收辅助：直接进入指定场景（跳过标题/自动续接启发式）；按资源名播放 wav/ 下 SE（含 .nwa 解码）
    bool start_scene_direct(const std::string& name);
    bool play_sfx_by_name(const std::string& name);
    // 手机聊天浮层（_00_mess / _00effects_smh）+ 位图字形内联标记 `_mj_SE<size>_<page>(0,0,<cut>)|` 运行期诊断
    int chat_message_count() const;          // 当前会话消息数
    int chat_message_events() const;         // 累计加入的消息数
    int chat_farcall_count() const;
    int chat_font_pages() const;             // 枚举的字形页总数（如 在月 57+388=445）
    int chat_font_g01_pages_loaded() const;  // 经 .g01 覆盖层读入的页数（补丁位图字形页运行期消费）
    int chat_font_pages_drawn() const;       // 实际解码并绘制过字形的页数
    int chat_font_g01_pages_drawn() const;   // 其中 .g01 覆盖页数
    uint64_t chat_glyphs_drawn() const;
    uint64_t chat_markers_parsed() const;
    bool chat_visible() const;
    std::string chat_last_text() const;
    // OMV/全屏滤镜与抖动/闪光（$$set_filter_color/$$create_movie_filter/$$delete_movie_filter_animation 等）
    bool filter_active() const;
    int filter_strength() const;
    int filter_event_count() const;
    // 外置辅助配置（game_config）诊断：present/encoding/font 与各计数
    std::string config_diagnostics() const;

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

}  // namespace vgemu
