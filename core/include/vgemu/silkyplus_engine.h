// Moonreel core — Silky's PLUS engine adapter (FLOWERS/フユキス系: FileInfo.xml + *.arc).
// Sample: D:/Fuyukara Kururu (script.arc / layer.arc / data.arc / effect.arc /
// movie.arc / music.arc / voice.arc, 4 GB total).
//
// Clean-room C++17 from retail-data analysis (no GPL code used):
//   *.arc layout: u32le index_size; then records until 4+index_size:
//     u8 name_len, name bytes (obfuscated: plain[i] = byte - K - i, K is a
//     per-archive constant — 239 layer.arc / 247 script.arc / 250 data.arc,
//     recovered automatically by scoring decoded names), then three BE u32:
//     stored_size, unpacked_size, absolute_offset.
//   layer.arc entries are raw (first payload "AKB " = layered bitmap container).
//   script.arc / data.arc have Encode=1 in FileInfo.xml (payload transform not
//   implemented yet).
// Implemented: probe, FileInfo.xml, archive index/name recovery, entry
// classification. NOT implemented: Encode=1 payload decoding (script text),
// AKB image decoding, engine VM/rendering. Informational screen only.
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

struct SilkyPlusArchiveStat {
    std::string file;
    int encode = -1;
    uint32_t index_size = 0;
    int entries = 0;
    int name_key = -1;
    int ascii_names = 0;
    uint64_t first_payload_offset = 0;
    std::string first_magic;
};

struct SilkyPlusStats {
    std::string title;
    int xml_archives = 0;
    int archives_opened = 0;
    int entries = 0;
    int akb_entries = 0;
    int ascii_names = 0;
    int script_entries = 0;
    int voice_entries = 0;
    std::vector<SilkyPlusArchiveStat> arcs;
    std::vector<std::string> sample_names;
    std::string note;
};

class SilkyPlusEngine : public IEngine {
public:
    SilkyPlusEngine();
    ~SilkyPlusEngine() override;

    const char* id() const override { return "silkyplus"; }
    const char* display_name() const override { return "Silky's PLUS (FileInfo.xml/ARC)"; }
    int probe(const GameSource& src) const override;
    bool start(const GameSource& src, std::string* err) override;
    bool step(Frame& frame, AudioChunk& audio) override;
    void input(int key, bool down) override;
    void set_pointer(int x, int y) override;
    std::string last_error() const override;
    void set_glyph_raster(SoftGlyphRaster raster);

    const SilkyPlusStats& stats() const;
    const std::string& log_text() const;
    int phase() const;
    bool exited() const;
    std::vector<std::string> debug_list_names(const std::string& arc_name, int limit = 40) const;

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

}  // namespace vgemu
