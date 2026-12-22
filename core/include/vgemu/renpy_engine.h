// VGEmu core — Ren'Py engine adapter (R7-11, newengine-renpy-dev).
//
// Scope (honest): data-only, read-only adapter for Ren'Py 6.99.11 (script
// version 5003000) distributions such as "Sakura Gamer":
//   * RPA-3.0 / RPA-2.0 archive index + member extraction (incl. 3-tuple
//     prefix members),
//   * RPYC v2 ("RENPY RPC2") slot decompression + a safe, inert pickle
//     reader (no code execution of pickled data) that reconstructs the
//     script AST (renpy.ast.*) as plain records,
//   * a script subset VM: Init/Define/Default, Label, Say, Translate
//     (tl/<language> translation blocks + translate strings), Scene, Show,
//     Hide, With, Call, Return, Jump, If, Menu, Python (simple assignment
//     subset), and the user statements used by the sample (window show/hide,
//     play/stop music, play sound, pause),
//   * software rendering of backgrounds / CGs / LiveComposite character
//     sprites / say textbox / native main-menu (title) and choice screens,
//     basic input (confirm/cancel/up/down + pointer),
//   * game_config consumption (load_vgemu_config, strict font override).
//
// R9 additions: PCM audio (Ogg Vorbis via core/audio + PCM WAV, audio-def loop ranges,
// BGM/SFX mixing, title music from config.main_menu_music, volume preferences), own-format
// save/load slots ("VGRP1" under VGEMU_SAVEDIR), native title sub-screens (gallery from
// gallery.rpyc g.button declarations, load, preferences, about, help), and crossfade
// rendering for `with <transition>` (dissolve/fade/wipe names).
// Not implemented (reported as PARTIAL): Python bytecode execution, full
// screen language (SL2) evaluation, real ATL animation blocks, MPEG movie
// backgrounds (gui/mm_bg.mpg), image-dissolve masks (approximated by crossfade),
// Ren'Py-format .save files (own VGRP1 slots are used instead), real Python
// semantics in arbitrary Python blocks.
//
// Format facts were derived from the game's shipped, MIT-licensed Ren'Py
// 6.99.11 Python sources (renpy/loader.py, renpy/script.py, renpy/ast.py,
// renpy/translation/__init__.py, renpy/common/00definitions.rpy):
//   Copyright 2004-2016 Tom Rothamel <pytom@bishoujo.us> and contributors.
//   Permission is hereby granted, free of charge, to any person obtaining a
//   copy of this software and associated documentation files (the
//   "Software"), to deal in the Software without restriction, including
//   without limitation the rights to use, copy, modify, merge, publish,
//   distribute, sublicense, and/or sell copies of the Software, and to
//   permit persons to whom the Software is furnished to do so, subject to
//   the following conditions: The above copyright notice and this
//   permission notice shall be included in all copies or substantial
//   portions of the Software. THE SOFTWARE IS PROVIDED "AS IS", WITHOUT
//   WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO
//   THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
//   NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE
//   LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION
//   OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION
//   WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
//
// No Ren'Py code is copied; this is an independent C++ implementation of
// the documented on-disk containers and a subset of script semantics.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "vgemu/audio.h"
#include "vgemu/engine.h"
#include "vgemu/soft_surface.h"

namespace vgemu {

// ---------------------------------------------------------------------------
// RPA archives (RPA-3.0: "RPA-3.0 <16 hex index offset> <8 hex key>\n";
// RPA-2.0: "RPA-2.0 <hex index offset>\n"). The index is a zlib-compressed
// pickle dict: name -> list of (offset, length[, prefix]); RPA-3.0 offsets
// and lengths are XOR-ed with the header key, and the optional prefix bytes
// are prepended to the first (length - len(prefix)) bytes stored at offset.
// ---------------------------------------------------------------------------
struct RenpyRpaEntry {
    std::string name;      // UTF-8 member name
    uint64_t offset = 0;   // de-obfuscated absolute offset
    uint32_t length = 0;   // de-obfuscated byte length (incl. prefix)
    std::string prefix;    // RPA-3.0 start bytes (may be empty)
};

struct RenpyRpaInfo {
    std::string version;   // "RPA-3.0" or "RPA-2.0" (or "RPA-1.0" rpi unsupported)
    uint32_t key = 0;      // RPA-3.0 XOR key (0 for RPA-2.0)
    uint64_t index_offset = 0;
    uint64_t file_size = 0;
    uint64_t payload_bytes = 0;  // sum of member lengths
    std::vector<RenpyRpaEntry> entries;
    std::vector<std::string> warnings;
};

// `data` must contain the whole archive (header + compressed index).
bool renpy_rpa_parse(const uint8_t* data, size_t size, RenpyRpaInfo& out, std::string* err = nullptr);

// Extract one member. For the common single-range entry this is
// prefix + data[offset .. offset + length - prefix.size()).
bool renpy_rpa_read_member(const uint8_t* data, size_t size, const RenpyRpaEntry& e, std::vector<uint8_t>& out,
                           std::string* err = nullptr);

// zlib inflate helper (strict; no trailing-garbage rejection beyond the
// first complete stream, matching Python's zlib.decompress on trailing data
// tolerance is NOT kept: the whole input must be consumed or it is an error).
bool renpy_inflate(const uint8_t* data, size_t size, std::vector<uint8_t>& out, std::string* err = nullptr);

// RPYC v2 ("RENPY RPC2" + up to 3 x (slot, start, length) records) payload
// selection: prefers slot 2 (restructured statements), else slot 1; legacy
// files (no magic) are treated as a whole-file zlib stream of slot 1.
bool renpy_rpyc_payload(const uint8_t* data, size_t size, std::vector<uint8_t>& out, int* slot_out = nullptr,
                        std::string* err = nullptr);

// Ren'Py text markup subset: drops {tags} such as {i}/{/i}/{w}/{b}/{size=..}
// and unescapes "{{" / "}}" into literal braces.
std::string renpy_strip_markup(const std::string& text);

// R9: decode an audio resource to PCM (Ogg Vorbis via core/audio, or 8/16-bit PCM WAV).
// Used by the script runtime and exposed for harness self-tests.
bool renpy_decode_audio(const uint8_t* data, size_t size, OggPcm& out);

// One displayed dialogue line (for logs / harness).
struct RenpyDialogueLine {
    std::string id;        // Translate identifier (e.g. start_d6ed7888) or empty
    std::string who_var;   // Character variable name (n/c/s/...) or empty for narration
    std::string speaker;   // display name (Nekohime/Clover/...)
    std::string text;      // display text (markup stripped)
    std::string raw_text;  // text as stored (markup intact)
    bool translated = false;
    int line = 0;          // source line number when available
};

struct RenpyButton {
    std::string action;    // start/gallery/load/preferences/about/help/quit/language
    std::string label;     // displayed label
    int x = 0, y = 0, w = 0, h = 0;
};

struct RenpyChoice {
    int index = 0;
    std::string text;
    int x = 0, y = 0, w = 0, h = 0;
};

struct RenpyStats {
    std::string adapter = "vgemu-renpy/r7-11";
    std::string script_version = "5003000";
    // archives / scripts
    int archives = 0;
    int archive_entries = 0;
    uint64_t archive_bytes = 0;
    int rpyc_files = 0;
    int rpyc_failed = 0;
    int ast_nodes = 0;
    int image_defs = 0;
    int labels = 0;
    // init
    int init_blocks = 0;
    int init_python = 0;
    int init_python_lines_applied = 0;
    int init_python_lines_skipped = 0;
    int defines_parsed = 0;
    // program
    int instructions = 0;
    int say_total = 0;
    int say_seen = 0;
    int translated_total = 0;
    int string_translations = 0;
    int chantrans_total_main = 0;
    std::string language = "english";
    // execution counters
    int scene_cmds = 0, show_cmds = 0, hide_cmds = 0, with_cmds = 0;
    int python_cmds = 0, user_cmds = 0, call_cmds = 0, return_cmds = 0, jump_cmds = 0, if_cmds = 0;
    int menu_cmds = 0, choices_made = 0;
    int skipped_unknown = 0;
    int pc = 0;
    std::string last_label;
    std::string state = "init";   // init / splash / title / game / ended
    // rendering
    int frames = 0;
    int bg_draws = 0, sprite_draws = 0, cg_draws = 0, textbox_draws = 0, title_draws = 0, choice_draws = 0;
    int text_lines_drawn = 0;
    int images_decoded = 0, images_failed = 0, images_missing = 0;
    int buttons_drawn = 0;
    // audio bookkeeping
    std::string bgm;
    bool bgm_playing = false;
    int bgm_plays = 0, sfx_plays = 0;
    // R9: PCM audio decoding (Ogg Vorbis via core/audio, PCM WAV), save slots, screens, transition.
    int audio_decodes = 0, audio_fail = 0;
    int bgm_pcm_frames = 0;          // decoded BGM length (frames)
    long long audio_samples_out = 0; // interleaved samples handed to AudioChunk
    int audio_peak = 0, audio_clipped = 0;
    int sfx_decodes = 0, sfx_peak = 0;
    int saves = 0, loads = 0, save_fail = 0;
    std::string screen;              // "" (title root) / gallery / load / preferences / about / help
    int gallery_draws = 0, prefs_draws = 0, gallery_pages = 0, gallery_items = 0;
    double bgm_volume = 0.8, sfx_volume = 0.8;
    int transitions = 0;         // transitions started (dissolve/fade crossfade)
    int transition_frames = 0;   // dissolve/fade blend frames actually rendered
    // config / env
    bool config_consumed = false;
    bool config_present = false;
    std::string config_encoding;   // recorded explicit encoding (unicode text not re-decoded)
    std::string config_font;       // resolved font override path actually consumed
    std::vector<std::string> config_notes;
    // labels/notice
    std::string title_text;
    std::string notice;
    bool exited = false;
};

class RenpyEngine : public IEngine {
public:
    RenpyEngine();
    ~RenpyEngine() override;

    const char* id() const override { return "renpy"; }
    const char* display_name() const override { return "Ren'Py"; }
    int probe(const GameSource& src) const override;
    bool start(const GameSource& src, std::string* err) override;
    bool step(Frame& frame, AudioChunk& audio) override;
    void input(int key, bool down) override;
    void set_pointer(int x, int y) override;
    std::string last_error() const override { return err_; }

    // Host glyph raster (GDI on Windows, CoreText on iOS). Required for text.
    void set_glyph_raster(SoftGlyphRaster raster) { glyph_ = std::move(raster); }

    // Options (set before start()).
    void set_language(const std::string& lang) { language_ = lang; }  // "english" | "chinese"
    void set_skip_splash(bool v) { skip_splash_ = v; }
    void set_splash_frames(int n) { splash_frames_ = n; }
    void set_auto_click(bool v) { auto_click_ = v; }

    // State / statistics snapshots (defined in renpy_engine.cpp).
    const RenpyStats& stats() const;
    const std::string& state() const;
    bool waiting_say() const;
    bool choice_active() const;
    bool exited() const;
    const std::string& current_speaker() const;
    const std::string& current_text() const;
    const std::vector<RenpyDialogueLine>& dialogue_log() const;
    const std::vector<RenpyButton>& buttons() const;
    const std::vector<RenpyChoice>& choices() const;
    const std::string& log_text() const;
    const std::string& font_override_path() const;
    const std::string& title_text() const;

    // Convenience for host/tests (all go through the same state machine).
    bool click_button(const std::string& action);  // title button by action name
    bool choose(int index);                        // choose a visible menu option
    void confirm();                                // simulate confirm key down+up
    void toggle_language();

    // Read an arbitrary resource through the layered loader (loose game file
    // first, then archives in index order). Exposed for tests/diagnostics.
    bool read_resource(const std::string& rel, std::vector<uint8_t>& out) const;

    // R9: own-format save slots ("VGRP1", under VGEMU_SAVEDIR; memory-only when unset).
    bool save_slot(int slot, std::string* err = nullptr);
    bool load_slot(int slot, std::string* err = nullptr);
    // R9: open a title sub-screen directly ("gallery"/"load"/"preferences"/"about"/"help"/"").
    bool open_screen(const std::string& name);
    friend bool renpy_decode_audio(const uint8_t* data, size_t size, OggPcm& out);

private:
    friend struct RenpyImplAccess;
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::string err_;
    SoftGlyphRaster glyph_;
    std::string language_;
    bool skip_splash_ = false;
    int splash_frames_ = 20;
    bool auto_click_ = false;
};

}  // namespace vgemu
