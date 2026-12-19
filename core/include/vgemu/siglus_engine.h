#pragma once

#include <memory>
#include <string>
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
    std::string current_text() const;
    std::string current_speaker() const;
    std::string current_font_face() const;
    std::string current_bgm() const;
    std::string current_background() const;
    std::string current_sprite() const;

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

}  // namespace vgemu
