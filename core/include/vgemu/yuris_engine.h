// VGEmu core — Yu-Ris (YS) engine support (R7-10).
//
// Ported format facts/logic (YPF archives, YSTB/YSCM/YSCF/YSTL/YSLB tables, YSMV header):
//   - Yuris-rs (https://github.com/Plastic-time/Yuris-rs), MIT OR Apache-2.0,
//     Copyright (c) Yuris-rs contributors. docs/formats/ypf.md / ybn.md / ymv.md and
//     crates/yuris-core/src/ypf*.rs, ybn/{script,tables}.rs, crates/yuris-host/src/ymv.rs.
//   - GARbro ArcFormats/YuRis/ArcYPF.cs (https://github.com/morkt/GARbro), MIT,
//     Copyright (C) 2014-2018 morkt (YPF swap-table / checksum conventions).
// Re-implemented in C++17 for VGEmu; no third-party source file is copied verbatim.
//
// Scope (honest): read-only archive/YSTB decoding + a scenario-text player
// (external scenario/*.txt tracks for YSTB 555 titles; R9: compiled-script macro walk for
// split-layout titles without scenario txt — euphoria HD 474 — giving per-line bg/bgm)
// with software rendering, keyboard/pointer input, backlog, BGM decode (Ogg Vorbis via
// core/audio), VGEMU_SAVEDIR save slots and R9 YSMV animation overlay playback.
// R9: YSTB parsing covers split (474/481/500/555) and interleaved (247/290) layouts and
// decodes every expression token stream; the full YSTB bytecode VM / E-ris system UI
// (IF/LOOP/LET/GO control flow, tasks, variables) is NOT executed here.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "vgemu/audio.h"
#include "vgemu/engine.h"
#include "vgemu/game_config.h"
#include "vgemu/soft_surface.h"

namespace vgemu {

struct YurisDialogue {
    std::string file;     // logical source (scenario/01.txt or data/script/userscript/...)
    std::string bg;       // background token from \BG(...)
    std::string bgm;      // desired BGM token ("" = unchanged)
    std::string speaker;  // raw \T(...) speaker code when present
    std::string text;     // primary text (UTF-8)
    std::string alt;      // secondary \LC/\LT text (UTF-8), when present
    int line_no = 0;
};

struct YurisStats {
    std::string engine = "yuris";
    std::string caption;
    std::string width_height;
    int width = 1280, height = 720;
    std::string exe_name;
    std::string yscfg_version;

    int archives_opened = 0, archives_skipped = 0, archive_entries = 0;
    int ymv_files = 0;
    std::string patch_layer;
    int patch_entries = 0;

    int ybn_files = 0, ybn_instructions = 0, ybn_words = 0;
    int ybn_key_ok = 0, ybn_key_none = 0, ybn_parse_failed = 0;
    int ybn_version = 0;
    // R9: layout coverage + decoded-object counters (split 474/481/500/555, interleaved 247/290).
    int ybn_split = 0, ybn_interleaved = 0;
    int ybn_expr_ok = 0, ybn_expr_bad = 0;   // expression token streams that decoded cleanly / failed
    int ybn_macros = 0;                       // constant macro GOSUB calls decoded by the script walker
    int ybn_bg_events = 0, ybn_ev_events = 0, ybn_bgm_events = 0, ybn_se_events = 0, ybn_voice_events = 0;
    int ymv_frames_decoded = 0;               // YMV frames decoded to RGBA for overlay playback
    std::string ymv_overlay;                  // active YMV overlay resource name ("" = none)
    int yscm_commands = 0, yslb_labels = 0, ystl_scripts = 0, yser_messages = 0;

    int scenario_files = 0, scenario_dialogues = 0;
    std::string track_source = "none";  // scenario | ybn-words | none
    std::string track_end;
    std::string encoding;
    int enc_cfg = 0, enc_cp932 = 0, enc_gbk = 0, enc_utf8 = 0, enc_utf16 = 0, enc_other = 0, enc_fail = 0;
    int cfg_decode_fail = 0;

    bool cfg_loaded = false, cfg_has_encoding = false, cfg_has_font = false;
    std::string cfg_error, font_path;

    int bg_images_decoded = 0, bg_images_failed = 0, bg_missing = 0, bg_cache_hits = 0;
    int bgm_loads = 0, bgm_fail = 0;
    int real_saves = 0, real_saves_yssd = 0;

    int frames = 0, advances = 0, clicks = 0, saves = 0, loads = 0;
    bool title_adapter = true;
};

struct YurisYmvInfo {
    int frames = 0;
    int width = 0;
    int height = 0;
    int fps = 0;
    int alpha_mode = 0;
    bool valid = false;
};

// Standalone YSMV (.ymv) header/frame-table reader (obfuscated JPEG planes; XOR 0x10 + (i & 15)).
bool yuris_ymv_parse(const uint8_t* data, size_t size, YurisYmvInfo& out);
bool yuris_ymv_frame_planes(const uint8_t* data, size_t size, int index, std::vector<uint8_t>& color,
                            std::vector<uint8_t>& alpha);
// R9: decode one YSMV frame to BGRA pixels (color JPEG + grayscale alpha JPEG when alpha_mode != 0).
// `out.bgra` is BGRA8; alpha byte = grayscale mask (opaque when alpha_mode == 0).
bool yuris_ymv_decode_frame(const uint8_t* data, size_t size, int index, Image& out, std::string* err = nullptr);

// R9 YSTB layout probe / expression helpers (also used by harness self-tests).
// Layout kinds reported by yuris_ystb_layout(): 0 = unknown, 1 = split (474/481/500/555),
// 2 = interleaved (247/290).
int yuris_ystb_layout(const uint8_t* data, size_t size);

struct YurisYstbInfo {
    int layout = 0;            // 1 split, 2 interleaved
    uint32_t version = 0, key = 0;
    int instructions = 0, words = 0, expr_ok = 0, expr_bad = 0;
    bool parsed = false, key_ok = false, key_none = false;
    std::string err;
    std::string first_word;    // first WORD argument slice (raw bytes)
};
// Full decode probe: parses YSCM + YSTB (split or interleaved), verifies the XOR key, decodes
// every expression argument and gathers WORD slices. No files, no execution of script code.
bool yuris_ystb_inspect(const uint8_t* data, size_t size, const uint8_t* yscm, size_t yscm_size, YurisYstbInfo& out);

class YurisEngine : public IEngine {
public:
    YurisEngine();
    ~YurisEngine() override;

    const char* id() const override { return "yuris"; }
    const char* display_name() const override { return "Yu-Ris (YS)"; }
    int probe(const GameSource& src) const override;
    bool start(const GameSource& src, std::string* err) override;
    bool step(Frame& frame, AudioChunk& audio) override;
    void input(int action, bool down) override;
    void set_pointer(int x, int y) override;
    std::string last_error() const override;

    // Platform glyph raster (GDI on Windows / CoreText or external raster on iOS).
    void set_glyph_raster(SoftGlyphRaster raster);
    void set_source(const GameSource& src);  // optional: before start(), used by ymv_probe()
    void set_auto_click(bool v);
    void set_skip_title(bool v);
    bool exited() const;
    const YurisStats& stats() const;
    const std::string& log_text() const;
    const std::string& resolved_font_path() const;
    const VgemuConfig& config() const;

    size_t dialogue_count() const;
    const YurisDialogue* dialogue_at(size_t i) const;
    const YurisDialogue* current_dialogue() const;
    int current_index() const;
    bool in_title() const;
    bool in_backlog() const;

    // VGEMU_SAVEDIR save slots ("VGYS1" own format; original YSSD snapshots are not rewritten).
    bool save_slot(int slot, std::string* err = nullptr);
    bool load_slot(int slot, std::string* err = nullptr);

    // Read pac/<rel> (e.g. "ym0003.ymv") as a YSMV container.
    bool ymv_probe(const std::string& rel, YurisYmvInfo& out) const;
    // R9: play a YSMV animation as an overlay over the story screen (frames advance at fps/60).
    // `rel` is a resource name under the YPF overlay (e.g. "ym0003.ymv" or "ym0003"); -1 = centered.
    bool ymv_play(const std::string& rel, int x = -1, int y = -1, std::string* err = nullptr);
    void ymv_stop();

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

}  // namespace vgemu
