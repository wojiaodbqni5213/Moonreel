// Moonreel core — Leaf / AQUAPLUS engine adapter (WHITE ALBUM 1 & 2 PC data layer).
//
// Clean-room C++17 from format facts (GARbro Leaf/*.cs MIT, Copyright (C) morkt
// — ArcPAK.cs KCAP layout + LzssStream frame parameters; facts only, no code
// copied). Two containers are handled:
//
//   WA1 ("Filename" container, Data/Game/*.pck, *.sdat):
//     "Filename" + BE32 first_off (count = first_off/4) + BE32 name_off[count]
//     (relative to byte 12) + NUL-terminated names + "Pack    " + u32 blob_off
//     + u32 count + (u32 offset,u32 size)[count] relative to "Pack" position.
//     Script.sdat/*_c.sdat entries (.MES.BIN) hold CP932 / GBK(patched) lines.
//
//   WA2 (KCAP v2 *.pak):
//     "KCAP" + ... count@0x0C, index@0x10, 0x2C-byte entries
//     (is_packed, name[24], crc, unpacked, offset, size); packed payloads are
//     LZSS (0x1000-byte ring, initial pos 0xFEE, LSB-first flag byte).
//     ck-gal.pak / script.pak *.txt = LSCR text scripts (u32 packed, u32 raw,
//     LZSS stream), CP932 dialogue.
//
// Rendering: text screen with the title + real extracted dialogue lines
// (no original art compositing yet). R12-17 adds a minimal script VM:
//   - WA1: .MES.BIN bytecode stream (P*.MES.BIN concatenated) — text records
//     `0F 00 00 <id_hi> <id_lo> 00 <x> <y>` + CP932 string NUL (padded) are indexed
//     as nodes (10,108 records, ids 330..10669); the VM walks nodes on click,
//     pages split at `\k`, `\n` = newline; save/load = node index + id (+ page).
//   - WA2: LSCR .txt scripts (script.pak, KCAP+LZSS, CP932, comma-separated
//     tokens) — speaker / 「dialogue」 / narration / commands (`mv01`, `bg.AMP`, ...)
//     classified; `<Rbase|ruby>` → base; `\n` newline, `\k` page. Save/load =
//     script index + token index (+ page).
//   Saves use the shared GameStore (`<savedir>/leaf_slot{0,1,2}.vgsv`); when no
//   save dir is configured slots are kept in memory.
// Still not done: choice branches, flags/conditions, TGA/.tex/PAM/WMV, audio,
// WA1 Script_c.sdat CHS borrowed-glyph text (VM runs original Script.sdat JP).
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

struct LeafStats {
    std::string mode;            // "WA1" | "WA2"
    std::string title;
    std::string encoding;
    int containers = 0;
    int entries = 0;
    int script_entries = 0;
    int text_entries = 0;
    int text_lines = 0;
    int text_chars = 0;
    int decode_failed = 0;
    int tga_headers = 0;
    int audio_entries = 0;
    int movie_files = 0;
    std::vector<std::string> text_sample;
    // R12-17: minimal script VM (see header comment)
    int vm_nodes = 0;          // WA1: indexed MES text records; WA2: classified text tokens
    int vm_scripts = 0;        // WA1: P*.MES.BIN segments; WA2: LSCR .txt scripts
    int vm_lines_shown = 0;    // dialogue lines entered so far
    int vm_advances = 0;       // click/page advances
    int vm_saves = 0;
    int vm_loads = 0;
    int vm_errors = 0;
    std::string vm_script;     // current script name (WA1 segment / WA2 .txt)
    std::string vm_speaker;    // current speaker (WA2; empty for narration/unknown)
};

class LeafEngine : public IEngine {
public:
    LeafEngine();
    ~LeafEngine() override;

    const char* id() const override { return "leaf"; }
    const char* display_name() const override { return "Leaf / AQUAPLUS (WHITE ALBUM)"; }
    int probe(const GameSource& src) const override;
    bool start(const GameSource& src, std::string* err) override;
    bool step(Frame& frame, AudioChunk& audio) override;
    void input(int key, bool down) override;
    void set_pointer(int x, int y) override;
    std::string last_error() const override;
    void set_glyph_raster(SoftGlyphRaster raster);

    const LeafStats& stats() const;
    const std::string& log_text() const;
    const std::vector<std::string>& text_lines() const;
    int phase() const;
    bool exited() const;
    // Dump every extracted text line as UTF-8 to a file (TSV: source \t text).
    std::string debug_text_report() const;

    // R12-17: minimal script VM controls (generic store: explicit save dir only).
    void set_save_dir(const std::string& dir);
    const std::string& save_dir() const;
    bool save_slot(int slot);
    bool load_slot(int slot);
    bool has_slot(int slot) const;
    int slot_count() const { return 3; }
    void set_auto_click(bool on);  // 自动推进（验收用；默认关）
    void set_script(int index);    // WA2: 选择 LSCR 脚本（默认 0 = 1001.txt）；WA1 忽略
    std::string current_text() const;   // 当前显示的一页正文（含换行）
    std::string status_text() const;    // script/idx/speaker 摘要（trace/日志用）
    int vm_index() const;               // WA1 node idx / WA2 token idx

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

}  // namespace vgemu
