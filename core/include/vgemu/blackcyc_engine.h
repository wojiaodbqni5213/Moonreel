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
    // --- R11 additions ---
    // SPT image structure (XOR 0xFF decoded): header + tagged-word markers. The opcode
    // dispatcher is NOT decoded/executed yet (honest: VM still PARTIAL).
    int spt_header_ok = 0;          // "SPTHEADER0" at +0x30
    int spt_entry_words = 0;        // non-zero u32 entries in the +0x40 table (word offsets, *4)
    uint64_t spt_u32_words = 0;     // u32 words scanned
    uint64_t spt_tag_6666 = 0, spt_tag_5555 = 0, spt_tag_4444 = 0, spt_tag_3333 = 0, spt_tag_5556 = 0, spt_tag_2222 = 0;
    int spt_string_refs = 0;        // u32 word-offsets v where v*4 lands on a NUL-preceded string
    // spt\var2.fxf (XOR 0xFF, CSV grid) -> variable name table + spt\command.xtx / function.xtx
    int var_names = 0;
    std::vector<std::string> var_sample;
    int command_defs = 0, function_defs = 0;
    // GPK image packs used for CG / sprites (ev0 = event CG, sc0 = scene CG, sm0 = small ev, bg0, ta0)
    int ev0_members = 0, sc0_members = 0, sm0_members = 0, bg0_members = 0, ta0_members = 0;
    int cg_decoded = 0, cg_failed = 0;
    int cg_w = 0, cg_h = 0;
    std::string cg_first_name;
    std::vector<std::string> cg_names;
    // Save / load (GameStore slots, prefix "blackcyc")
    int save_roundtrips = 0;
    // --- R12 additions: wgq/mml BGM, vaw SE, ta0 tachie busts, SPT tagged-word statement census ---
    int wgq_files = 0, wgq_decoded = 0, wgq_failed = 0;
    int wgq_rate = 0, wgq_channels = 0; long long wgq_frames = 0; int wgq_peak = 0;
    int mml_files = 0; std::string mml_first; std::vector<std::string> mml_playlist;
    int vaw_files = 0, vaw_wav_ok = 0, vaw_wav_failed = 0; int vaw_peak = 0; long long vaw_frames = 0; std::string vaw_sample;
    int ta0_decoded = 0, ta0_failed = 0; int bust_w = 0, bust_h = 0; std::string bust_member;
    int se_steps = 0;
    int spt_stmt_records = 0, spt_stmt_cmd = 0, spt_stmt_ctrl = 0;   // tagged-word statement walk (SDB_S01)
    std::string r12_note;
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
    // --- R11: CG viewer / variable table / save-load ---
    int phase_count() const;
    int debug_cg_count() const;
    std::string debug_cg_name(int index) const;
    bool debug_decode_cg(int index, int& w, int& h);   // decodes ev0.gpk member #index (PNG payload)
    const std::vector<std::string>& debug_var_names() const;
    bool r11_save_state(std::vector<uint8_t>& out) const;
    bool r11_load_state(const std::vector<uint8_t>& in);
    void set_save_dir(const std::string& dir);
    bool save_to_slot(int slot);
    bool load_from_slot(int slot);
    bool has_slot(int slot) const;
    // --- R12: wgq/mml BGM, vaw SE, ta0 tachie busts ---
    bool debug_decode_bust(const std::string& member, int& w, int& h);   // ta0.gpk tachie member -> Image
    bool debug_play_wgq(const std::string& wgq_name, std::string* err = nullptr);   // wgq/*.wgq -> Ogg Vorbis PCM
    bool debug_play_vaw(const std::string& rel_under_vaw, std::string* err = nullptr);  // vaw/se|sys/*.vaw -> WAV PCM
    const std::vector<std::string>& debug_mml_playlist() const;

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

}  // namespace vgemu
