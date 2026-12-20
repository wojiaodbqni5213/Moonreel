// VGEmu core — CRYSTALiA / Amuse Craft Sv20 script VM (SCRIPT.SRC) + TEXT.DAT decoder.
// Added round 5 (t-pac5). Only pac_* files are touched; implementation lives in pac_engine.cpp.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "vgemu/overlay.h"
#include "vgemu/soft_surface.h"

namespace vgemu {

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

    std::string text(uint32_t id) const;
    bool text_is_gbk(uint32_t id) const;
    const Sv20Stats& stats() const { return stats_; }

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
