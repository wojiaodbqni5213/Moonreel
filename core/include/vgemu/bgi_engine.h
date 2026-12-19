// VGEmu core — BGI/Ethornell (BURiKO ARC20) engine adapter.
// The resource layer is deliberately overlay-first: every archive member and
// every loose patch file is resolved through OverlaySource before use.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "vgemu/engine.h"
#include "vgemu/overlay.h"
#include "vgemu/soft_surface.h"

namespace vgemu {

struct BgiStats {
    int archives = 0;
    int entries = 0;
    int scripts = 0;
    int images = 0;
    int audio = 0;
    int scenes = 0;
    int messages = 0;
    int images_decoded = 0;
    int images_failed = 0;
    int sample_rate = 0;
    int channels = 0;
    int width = 1920;
    int height = 1080;
    std::string game_title;
    std::string initial_resource;
    int hvl_ordered_archives = 0;
};

struct BgiImage {
    int width = 0;
    int height = 0;
    int bpp = 0;
    bool alpha = false;
    std::vector<uint8_t> rgba;
};

// BURiKO ARC20 / legacy BGI helpers, exposed for format-level tests.
struct BgiArchiveEntry {
    std::string path;           // decoded UTF-8 member name
    uint32_t offset = 0;        // relative to data area
    uint32_t size = 0;
};

bool bgi_arc20_parse(const std::vector<uint8_t>& header, uint64_t file_size,
                     std::vector<BgiArchiveEntry>& entries, uint64_t& data_offset,
                     std::string* err = nullptr, bool prefer_gbk_names = false);
bool bgi_dsc_decode(const uint8_t* data, size_t size, std::vector<uint8_t>& out,
                    std::string* err = nullptr);
bool bgi_image_decode(const uint8_t* data, size_t size, BgiImage& out,
                      std::string* err = nullptr);
// Decode one BGI/legacy string. Explicit UTF-8/UTF-16 BOMs always win; GBK
// vs CP932 is chosen per string from bytes and the logical source layer.
std::string bgi_decode_text(const uint8_t* bytes, size_t size, const std::string& source_layer);

class BgiEngine : public IEngine {
public:
    BgiEngine();
    ~BgiEngine() override;

    const char* id() const override { return "bgi"; }
    const char* display_name() const override { return "BGI/Ethornell (BURiKO)"; }
    int probe(const GameSource& src) const override;
    bool start(const GameSource& src, std::string* err) override;
    bool step(Frame& frame, AudioChunk& audio) override;
    void input(int key, bool down) override;
    void set_pointer(int x, int y) override;

    const BgiStats& stats() const { return stats_; }
    const std::string& log_text() const { return log_; }
    const std::string& status_text() const { return status_; }
    const std::string& current_message() const { return message_; }
    const std::string& current_speaker() const { return speaker_; }
    std::string last_error() const override { return err_; }
    bool waiting_click() const { return waiting_click_; }
    bool exited() const { return exited_; }
    void set_glyph_raster(SoftGlyphRaster raster) { glyph_ = std::move(raster); }
    bool read_resource(const std::string& path, std::vector<uint8_t>& out,
                       OverlayReadProvenance* provenance = nullptr) const;
    std::string overlay_audit_text() const;

private:
    struct Archive;
    struct Resource;
    bool load_archives(std::string* err);
    void discover_resources();
    void render_title();
    void render_story();
    void log_line(const std::string& line);
    void advance();
    bool show_resource_image(const std::string& resource, bool clear_surface = true);
    bool try_load_audio(const std::string& resource);

    GameSource src_;
    std::unique_ptr<OverlaySource> overlay_;
    std::vector<std::shared_ptr<Archive>> archives_;
    std::vector<Resource> resources_;
    std::string err_, log_, status_, message_, speaker_;
    BgiStats stats_;
    SoftSurface surface_;
    SoftGlyphRaster glyph_;
    AudioChunk bgm_audio_;
    size_t bgm_cursor_ = 0;
    int pointer_x_ = 0, pointer_y_ = 0;
    int frame_no_ = 0;
    int page_ = 0;
    bool confirm_down_ = false;
    bool clicked_ = false;
    bool waiting_click_ = true;
    bool exited_ = false;
    bool in_story_ = false;
};

}  // namespace vgemu
