// Moonreel core — Silky's PLUS engine adapter (FLOWERS/フユキス系: FileInfo.xml + *.arc).
// Sample: D:/Fuyukara Kururu (script.arc / layer.arc / data.arc / effect.arc /
// movie.arc / music.arc / voice.arc).
//
// Clean-room C++17 from retail-data analysis (no GPL code used):
//   *.arc layout: u32le index_size; then records until 4+index_size:
//     u8 name_len, name bytes, then three BE u32: stored_size, unpacked_size,
//     absolute_offset.  Name obfuscation (recovered empirically, all names of
//     all archives decode): plain[i] = (raw[i] + name_len - i) & 0xff.
//   Encode=1 payloads (script.arc / data.arc) and the payloads of layer.arc
//   *.AKB entries are LZSS streams: 4096-byte ring initialised to 0, r0=0xfee,
//   flag byte LSB-first (1 = literal, 0 = match); match = 2 bytes
//   b0,b1 -> ring index ((b1&0xf0)<<4)|b0, length (b1&0x0f)+3.
//   AKB ('AKB '/'AKB+') = texture tile: header gives canvas (u16 w,h), flags,
//   key colour and used rect (l,t,r,b); LZSS output (w*h*3 if flags&0x40000000
//   else w*h*4 bytes) is delta-coded: row 0 holds seed values, rows y>=1 are
//   deltas to the previous row -> vertical cumulative sum reconstructs pixels.
//   Textures are stored horizontally mirrored and are flipped when blitted.
// Implemented: probe, FileInfo.xml, archives, LZSS decoding of Encode=1
// scripts/data, AKB decoding (24/32-bit), title screen composition from real
// AKB layers (TITLE_BG_00 + LOGO + TITLE_P), body-text page from CP932 text
// harvested out of the decoded .MES bytecode.  The MES stack VM itself is NOT
// executed (text extraction is a heuristic harvest) -> PARTIAL.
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
    int name_key = 0;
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
    // --- R10 additions ---
    int script_lzss_ok = 0;
    int script_lzss_failed = 0;
    uint64_t script_decoded_bytes = 0;
    int data_lzss_ok = 0;
    int data_lzss_failed = 0;
    int text_lines = 0;
    uint64_t text_chars = 0;
    int akb_decoded = 0;
    int akb_failed = 0;
    int title_bg_w = 0, title_bg_h = 0;
    int logo_w = 0, logo_h = 0;
    int title_p_w = 0, title_p_h = 0;
    int title_layers = 0;
    bool has_title = false;
    int frames = 0;
    std::string title_bg_name, logo_name, title_p_name;
    // --- end R10 ---
    // --- R11 additions: data.arc member semantics + AKB variant census ---
    int akb_plus_entries = 0;      // "AKB+" magic entries across archives (0 observed in this sample)
    int layer_akb_plain = 0;       // "AKB " magic entries in layer.arc
    int data_entries = 0;          // data.arc LZSS entries inspected
    int data_bin = 0, data_bin_ok = 0;        // 1280x720 8-bit full-screen maps
    int data_area = 0, data_area_ok = 0;      // u32 n + n*(id,x1,y1,x2,y2)
    int area_records = 0, area_records_valid = 0, area_alt_valid = 0;
    int data_hlg = 0, data_hlg_ok = 0;        // monotonic u32 offset list (help/line index)
    int data_vo = 0, data_vo_ok = 0, vo_named = 0;  // 800-byte voice descriptors (header sane; subset names "<name>.akb")
    int hlg_offsets = 0;                      // total monotonic offset entries across .HLG files
    std::vector<std::string> vo_names;        // sample target AKB names from .VO
    std::vector<std::string> data_sample_names;
    std::string area_shape;                   // chosen record interpretation
    std::vector<SilkyPlusArchiveStat> arcs;
    std::vector<std::string> sample_names;
    std::string note;
};

class SilkyPlusEngine : public IEngine {
public:
    SilkyPlusEngine();
    ~SilkyPlusEngine() override;

    const char* id() const override { return "silkyplus"; }
    const char* display_name() const override { return "Silky's PLUS (FileInfo.xml/ARC/AKB)"; }
    int probe(const GameSource& src) const override;
    bool start(const GameSource& src, std::string* err) override;
    bool step(Frame& frame, AudioChunk& audio) override;
    void input(int key, bool down) override;
    void set_pointer(int x, int y) override;
    std::string last_error() const override;
    void set_glyph_raster(SoftGlyphRaster raster);

    const SilkyPlusStats& stats() const;
    const std::string& log_text() const;
    // 0 = title (real AKB art), 1 = body text page (decoded MES text), 2 = info page
    int phase() const;
    bool exited() const;
    std::vector<std::string> debug_list_names(const std::string& arc_name, int limit = 40) const;
    // R10 helpers for harness/selftest.
    const std::vector<std::string>& debug_body_lines() const;
    std::string debug_decode_text(const std::string& arc_entry) const;

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

}  // namespace vgemu
