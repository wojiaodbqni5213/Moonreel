// VGEmu core — CRYSTALiA / Amuse Craft PAC engine (read-only archives + patch overlays).
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "vgemu/audio.h"
#include "vgemu/engine.h"
#include "vgemu/game_config.h"
#include "vgemu/overlay.h"
#include "vgemu/pac_sv20.h"
#include "vgemu/soft_surface.h"

namespace vgemu {

struct PacEntry {
    std::string name;       // decoded UTF-8 member name
    uint32_t size = 0;
    uint32_t offset = 0;    // absolute offset in PAC file
};

// PAC/AMUSE archive reader: "PAC " + count@0x08 + 0x804 index,
// fixed 32-byte names and two little-endian uint32 fields per entry.
class PacArchive {
public:
    PacArchive();
    ~PacArchive();
    PacArchive(const PacArchive&) = delete;
    PacArchive& operator=(const PacArchive&) = delete;

    bool open(const std::string& path, std::string* err = nullptr);
    void close();
    bool is_open() const;
    const std::string& path() const;
    const std::vector<PacEntry>& entries() const;
    bool read(size_t index, std::vector<uint8_t>& out) const;
    int find(const std::string& name) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

struct PacImageInfo {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    int method = 0;       // GE: 1/2/3; incremental PGD3/PGD2: 43/42
    bool incremental = false;
};

// Lookup callback used by incremental PGD3/PGD2 images to fetch their GE base.
using PacResourceLookup = std::function<bool(const std::string&, std::vector<uint8_t>&)>;

// Decode CRYSTALiA PGD (Softpal/AMUSE GE header, plus PGD3/PGD2 incremental with lookup)
// into VGEmu's BGRA Image.
bool pac_pgd_decode(const uint8_t* data, size_t size, Image& out, PacImageInfo* info = nullptr,
                   std::string* err = nullptr);
bool pac_pgd_decode_ex(const uint8_t* data, size_t size, const PacResourceLookup& lookup, Image& out,
                       PacImageInfo* info = nullptr, std::string* err = nullptr);

struct PacStats {
    int archives = 0;
    int archive_entries = 0;
    int scripts = 0;
    int images = 0;
    int image_decoded = 0;
    int image_failed = 0;
    int audio = 0;
    int patch_archives = 0;
    int patch_entries = 0;
    int loose_patch_files = 0;
    int loose_patch_entries = 0;
    int patch_overrides = 0;
    int width = 1280;
    int height = 720;
    std::string title;
    std::string initial_resource;
};

class PacEngine : public IEngine {
public:
    PacEngine();
    ~PacEngine() override;

    const char* id() const override { return "pac"; }
    const char* display_name() const override { return "CRYSTALiA PAC"; }
    int probe(const GameSource& src) const override;
    bool start(const GameSource& src, std::string* err) override;
    bool step(Frame& frame, AudioChunk& audio) override;
    void input(int key, bool down) override;
    void set_pointer(int x, int y) override;
    std::string last_error() const override { return err_; }
    void set_glyph_raster(SoftGlyphRaster raster) { glyph_ = std::move(raster); }
    bool exited() const { return exited_; }

    const PacStats& stats() const { return stats_; }
    const std::string& log_text() const { return log_; }
    const std::string& current_resource() const { return current_resource_; }
    const std::string& overlay_audit_text() const;
    bool read_resource(const std::string& path, std::vector<uint8_t>& out,
                       OverlayReadProvenance* provenance = nullptr) const;
    bool preview_image(const std::string& path, Image& image, PacImageInfo* info = nullptr,
                       OverlayReadProvenance* provenance = nullptr);
    // Sv20 script VM (SCRIPT.SRC) loaded through the same layered overlay.
    Sv20Vm& sv20() { return *sv20_; }
    const Sv20Vm& sv20() const { return *sv20_; }
    bool sv20_loaded() const { return sv20_ && sv20_->stats().loaded; }
    // R7-06: drive the Sv20 VM natively from the title screen (click -> button callback -> opening).
    // Enabled by default when Script.src is present; harness preview modes may disable it.
    void set_vm_runtime(bool on) { vm_runtime_ = on; }
    bool vm_runtime() const { return vm_runtime_; }
    bool vm_scene_active() const { return vm_scene_active_; }
    // game_config external text/font overrides (json > env > auto; game explicit settings stay first)
    const VgemuConfig& game_config() const { return game_cfg_; }
    const std::string& configured_font_path() const { return font_path_; }
    bool config_encoding_used() const { return config_encoding_used_; }

private:
    struct ArchiveLayer;
    bool load_archives(std::string* err);
    bool register_loose_patch(const std::string& dir, const std::string& name, int priority,
                              std::string* err);
    bool fetch_image(const std::string& path, Image& image, PacImageInfo* info = nullptr,
                     OverlayReadProvenance* provenance = nullptr);
    void render_title();
    void render_resource_gallery();
    void step_vm_runtime();
    void log_line(const std::string& text);

    GameSource src_;
    std::unique_ptr<OverlaySource> overlay_;
    std::vector<std::shared_ptr<ArchiveLayer>> archives_;
    std::vector<std::string> gallery_;
    std::string err_, log_, current_resource_;
    mutable std::string audit_cache_;
    PacStats stats_;
    SoftSurface surface_;
    SoftGlyphRaster glyph_;
    int pointer_x_ = 0, pointer_y_ = 0;
    int frame_no_ = 0;
    size_t gallery_index_ = 0;
    bool confirm_down_ = false;
    bool clicked_ = false;
    bool in_gallery_ = false;
    bool exited_ = false;
    bool vm_runtime_ = false;
    bool vm_scene_active_ = false;
    bool vm_release_pending_ = false;
    bool vm_halt_logged_ = false;
    VgemuConfig game_cfg_;
    std::string font_path_;
    bool config_encoding_used_ = false;
    SoftSurface title_base_;
    std::unique_ptr<Sv20Vm> sv20_;
};

}  // namespace vgemu
