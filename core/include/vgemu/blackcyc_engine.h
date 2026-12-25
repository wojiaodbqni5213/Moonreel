// Moonreel core — Black Cyc engine adapter (SaDistic BlooD / 狂之血).
//
// Clean-room C++17 implementation written from format facts observed in the
// game data and from GARbro's MIT-licensed documentation of the containers
// (Copyright (C) 2015-2017 morkt, ArcGPK.cs / ArcVPK.cs / ImageDWQ.cs — facts
// only, no code copied).
//
// Supported (data layer, read-only):
//   * dwq/*.gtb + *.gpk   image packs (GTB index -> .dwq members)
//   * cdvaw/*.vtb + *.vpk audio packs (VTB index -> .vaw members; Ogg Vorbis
//                         payloads prefixed by a 108-byte "PACKTYPE==2" banner)
//   * dwq/sys/*.dwq       loose image resources
//   * init/*.xtx          Shift-JIS key/value UI configuration (title layout)
//   * "DWQ" wrapper       PACKTYPE=8/5/0/1 -> PNG / JPEG / BMP(/MASK) decode
// Title screen: real background + button textures composed with the layout
// read from init/title.xtx; title BGM decoded from cdvaw/aa.vpk into PCM.
// The .spt story bytecode VM (init/*.xtx mode scripts + SPT_S01.spt) is NOT
// implemented: probe/start/title are real, story playback is PARTIAL.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "vgemu/engine.h"
#include "vgemu/game_config.h"
#include "vgemu/soft_surface.h"

namespace vgemu {

struct BlackCycButton {
    std::string name;   // resource stem from title.xtx (ta_title01_bt ...)
    int x = 0, y = 0, w = 0, h = 0;
    bool loaded = false;
};

struct BlackCycStats {
    int probe_score = 0;
    std::string company;
    std::string game_name;
    std::string game_id;
    int xtx_files = 0;
    int xtx_lines = 0;
    int gpk_packs = 0;
    int gpk_entries = 0;
    int gpk_images_decoded = 0;
    int gpk_images_failed = 0;
    int dwq_files = 0;
    int dwq_decoded = 0;
    int dwq_failed = 0;
    int vpk_packs = 0;
    int vpk_entries = 0;
    int vaw_ogg_decoded = 0;
    int vaw_failed = 0;
    int title_bg_w = 0, title_bg_h = 0;
    int title_buttons_wanted = 0;
    int title_buttons_loaded = 0;
    int title_bgm_rate = 0;
    int title_bgm_channels = 0;
    int title_bgm_samples = 0;
    int title_bgm_peak = 0;
    int audio_steps = 0;
    int frames = 0;
    std::string title_bg_name;
    std::string bgm_name;
    std::vector<std::string> mode_names;   // modename lines from init/*.xtx
    std::vector<BlackCycButton> buttons;
    std::string spt_note;                  // story VM status (honest)
    // --- R10 additions: SPT script decoding / story text ---
    int spt_files_decoded = 0;
    uint64_t spt_bytes_decoded = 0;
    int story_lines = 0;
    uint64_t story_chars = 0;
    std::string story_source;
};

class BlackCycEngine : public IEngine {
public:
    BlackCycEngine();
    ~BlackCycEngine() override;

    const char* id() const override { return "blackcyc"; }
    const char* display_name() const override { return "Black Cyc (GPK/VPK/DWQ)"; }
    int probe(const GameSource& src) const override;
    bool start(const GameSource& src, std::string* err) override;
    bool step(Frame& frame, AudioChunk& audio) override;
    void input(int key, bool down) override;
    void set_pointer(int x, int y) override;
    std::string last_error() const override;
    void set_glyph_raster(SoftGlyphRaster raster);

    const BlackCycStats& stats() const;
    const std::string& log_text() const;
    const std::string& title_text() const;
    // 0 = title, 1 = info screen, 2 = story text page (harvested from decoded SPT string table)
    int phase() const;
    bool exited() const;
    const std::vector<std::string>& story_lines() const;

    // Inspection helpers for the harness.
    bool debug_read_gpk_image(const std::string& gpk_rel, const std::string& member, std::vector<uint8_t>& png_out);
    bool debug_read_vaw_ogg(const std::string& vpk_rel, int index, std::vector<uint8_t>& ogg_out);
    std::string debug_index_report() const;

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

}  // namespace vgemu
