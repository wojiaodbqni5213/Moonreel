// VGEmu core — CRYSTALiA / Amuse Craft Sv20 script VM (SCRIPT.SRC) + TEXT.DAT decoder.
// Added round 5 (t-pac5). Only pac_* files are touched; implementation lives in pac_engine.cpp.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "vgemu/overlay.h"
#include "vgemu/soft_surface.h"

namespace vgemu {

struct VgemuConfig;
struct AudioChunk;

// Decrypt the "$..._LIST__" tables (File.dat/Text.dat/Mem.dat/Point.dat/graphic.dat).
// Mirrors the game's routine at mekurabe.exe 0x458440: per little-endian dword rotate the
// low byte left by (4 + index) & 7, then XOR the dword with 0xF7D5859D.
void pac_sv20_decrypt(uint8_t* data, size_t size);

struct Sv20Stats {
    bool loaded = false;
    std::string error;
    int script_bytes = 0;
    uint32_t entry_pc = 0;
    int points = 0;
    int text_entries = 0;
    int text_from_loose_patch = 0;
    int text_gbk = 0;
    int text_cp932 = 0;
    int text_decode_failed = 0;
    int mem_bytes = 0;
    int graphic_entries = 0;
    int file_entries = 0;
    int file_plain = 0;          // 1 when File.dat ships unencrypted (e.g. "_FILE_LIST__" builds)
    int point_entries = 0;
    uint64_t steps = 0;
    uint64_t invokes = 0;
    int distinct_invokes = 0;
    int halts = 0;
    std::string halt_reason;
    int text_calls = 0;
    int text_shown = 0;
    int wait_clicks = 0;
    int dialogue_lines = 0;
    bool halted = false;
    uint32_t pc = 0;
    uint32_t text_record = 0;   // last raw `text` record value (offset incl. 0x10 table header)
    uint32_t name_record = 0;
    std::string script_layer;
    std::string text_layer;
    int text_changed_vs_loose = 0;
    int chs_table_entries = 0;   // Red Moon CHS.TBL: 61,440 u16 entries (SJIS code -> GBK code)
    int text_chs_mapped = 0;     // Red Moon records decoded through CHS.TBL + GBK
    // R7-06 native runtime: title/button/sprite/audio/save counters.
    int buttons_registered = 0;
    int buttons_clicked = 0;
    int callback_points_run = 0;
    int sprites_loaded = 0;
    int bgm_plays = 0;
    int se_plays = 0;
    int voice_plays = 0;
    int saves_written = 0;
    int saves_read = 0;
    bool interactive = false;
    // R9-03 audio: Ogg Vorbis PCM mixing into AudioChunk.
    int bgm_decoded = 0;         // distinct BGM streams successfully decoded to PCM
    int voice_decoded = 0;       // distinct voice streams successfully decoded to PCM
    int se_decoded = 0;          // distinct SE streams successfully decoded to PCM
    int bgm_decode_failed = 0;
    int voice_decode_failed = 0;
    int se_decode_failed = 0;
    int bgm_pcm_frames = 0;      // length (frames) of the last decoded BGM clip
    int voice_pcm_frames = 0;    // length (frames) of the last decoded voice clip
    int audio_sample_rate = 0;   // output rate of mix_audio (44100)
    uint64_t audio_mixed_frames = 0;  // total stereo frames produced by mix_audio
    int audio_peak = 0;          // peak |sample| observed while mixing
    uint64_t audio_clipped = 0;  // samples that exceeded int16 range and were clamped
    // R10-09 PAL bitmap font (DEFAULT_FONT.DAT) wired into dialogue rendering.
    int pal_font_ready = 0;      // 1 when the CP932 glyph table loaded
    int pal_font_glyphs = 0;     // Unicode codepoints with a glyph
    int pal_font_texts = 0;      // dialogue/name draws rendered through the PAL font
};

class Sv20Vm {
public:
    Sv20Vm();
    ~Sv20Vm();
    Sv20Vm(const Sv20Vm&) = delete;
    Sv20Vm& operator=(const Sv20Vm&) = delete;

    // Loads Script.src / Text.dat / Mem.dat / Point.dat / graphic.dat / File.dat through the
    // layered overlay (loose patch > patch.pac > originals) and decrypts the tables.
    bool load(const OverlaySource& ov);
    void reset(uint32_t entry_pc = 0x31c);
    void reset_to_point(uint32_t point_id);   // direct entry: pc = 12 + Point.dat[count - point_id]
    bool step();
    void run(int max_steps);
    // Renders the current ADV line (name + body from the game's TEXT.DAT, UTF-8) onto a surface.
    // Returns false when no dialogue is visible.
    bool render_dialogue(SoftSurface& surface, const SoftGlyphRaster& glyph, int width, int height) const;
    // R7-06 native runtime: renders background sprites, button images and ADV dialogue.
    bool render_scene(SoftSurface& surface, const SoftGlyphRaster& glyph, int width, int height, bool* drew_anything = nullptr) const;

    // Native runtime controls (title -> button callback -> opening scene).
    void set_interactive(bool on);                       // block on wait_click(-1)/wait_sync_step
    void set_resource_loader(std::function<bool(const std::string&, std::vector<uint8_t>&)> loader);
    void tick_advance(uint32_t ms);
    // R11-08: run one per-frame slice of the native script thread (create_thread/exit_thread/suspend_thread).
    void thread_slice();
    void mouse_move(int x, int y);
    bool mouse_click(int x, int y);                      // returns true if a button callback was queued
    void mouse_release();
    void key_push(uint32_t bits);
    void clear_input_edges();
    void begin_frame();
    void set_save_dir(const std::string& dir);   // SoftPAL saveNNN.dat/system.dat/config.dat/hist*.dat directory
    bool save_slot_to(const std::string& dir, int slot);   // writes saveNNN.dat (+ system/config/hist best effort)
    bool load_slot_from(const std::string& dir, int slot); // restores a VGEmu snapshot; native files flagged read-only
    bool blocked() const;
    std::string buttons_summary() const;
    std::vector<std::string> resource_names;             // diagnostic: resolved File.dat names used by extcalls
    std::vector<std::string> audio_events;

    void set_config(const VgemuConfig* cfg);   // external encoding/font (game_config); optional
    // R9-03: mix active BGM/SE/voice Ogg Vorbis streams into an interleaved stereo 44.1 kHz
    // AudioChunk covering elapsed_ms of playback. Leaves the chunk empty when nothing plays.
    void mix_audio(AudioChunk& audio, uint32_t elapsed_ms);
    bool config_encoding_used() const;
    std::string text(uint32_t id) const;
    bool text_is_gbk(uint32_t id) const;
    const Sv20Stats& stats() const { return stats_; }
    // Diagnostic: extcall histogram sorted by descending count (cmd = 0xCCCCIIII).
    std::vector<std::pair<uint32_t, uint64_t>> invoke_histogram() const;
    uint32_t debug_var(uint32_t slot) const;
    // Queue a script callback (button point) to run as an interrupt before the next instruction.
    void queue_gosub(uint32_t point_id);
    uint32_t debug_pc() const;
    std::vector<uint32_t> debug_frames() const;
    uint32_t debug_tick() const;
    std::vector<uint32_t> debug_argstack() const;

    // Script side effects captured while tracing (UTF-8).
    std::vector<std::string> printf_log;    // 0x120009 formatted story/system messages
    std::vector<std::string> event_log;     // text_show / wait_click / etc.
    std::vector<uint32_t> text_shown_ids;   // text ids passed to text_show (when resolvable)

    // Current ADV dialogue (set by builtin 0x020002 `text`; shown by 0x020004 `text_show`).
    std::string cur_name, cur_text;
    bool text_visible = false;
    std::vector<std::string> dialogue_log;  // one entry per text_show: "NAME	TEXT"
    std::vector<std::string> scene_lines;   // one entry per `text` (0x020002) with non-empty body: "NAME	TEXT"
    bool wait_click_pending = false;        // a wait_click(-1) was reached while a text was visible

    // Raw decrypted tables (for coverage reports).
    std::vector<uint8_t> script_plain;
    std::vector<uint8_t> text_decrypted;
    std::vector<uint8_t> mem_decrypted;
    std::vector<uint8_t> point_decrypted;
    std::vector<uint8_t> graphic_decrypted;
    std::vector<uint8_t> file_decrypted;
    std::vector<uint32_t> point_table;
    std::vector<std::string> texts;
    std::vector<uint8_t> text_enc;          // 0 = cp932, 1 = gbk
    std::vector<uint8_t> text_from_loose;   // 1 if entry originated from loose patch layer

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    Sv20Stats stats_;
};

}  // namespace vgemu
