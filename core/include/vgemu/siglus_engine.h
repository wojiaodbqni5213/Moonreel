#pragma once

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

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

}  // namespace vgemu
