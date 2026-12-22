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
// (no original art compositing yet). No script VM, saves or WMV playback.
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

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

}  // namespace vgemu
