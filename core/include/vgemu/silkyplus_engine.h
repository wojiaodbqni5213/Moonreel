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

// R12: MES stack VM reconstructed from fuyukuru.exe.
//   Dispatch: main loop fetches a byte; 0x81..0x9f / 0xe0..0xef + control
//   0x0a/0x0b/0x1c are inline CP932 text (one VM "step" = one glyph / text
//   run); otherwise the opcode (0x00..0xff) is mapped through a 0x44-byte
//   remap table at 0x457214 into a 48-entry handler table at 0x457154
//   (opcodes 0x1d..0x31 share one "unused" handler). 0xfa returns, 0xfb..0xff
//   have a 5-entry sub table at 0x457258.  Operand-bearing ops verified from
//   the handlers: 0x32 imm32 BE, 0x33 cstr, 0x14/0x15/0x16/0x19/0x1a/0x1b
//   u32 BE.  File layout: u32 n_entries, u32 flags, n_entries*u32 offsets
//   (relative to code base), code base = 8 + 4*n + 4*flags, jumps relative
//   to code base.  59/59 scripts (incl. LIBLARY.LIB, _SAMPLE.MES) validate.
//   Engine behaviour: title (AKB) -> body pages produced by executing
//   FK001.MES on the VM (no longer harvested text) -> info.  data.arc
//   semantics wired: .AREA -> pointer hit-testable page regions (advance /
//   option), .HLG -> button help strings, .VO -> voice descriptor shown with
//   the current page.  AKB+ remains unobserved (0 entries) -> not claimed.
struct SilkyPlusAreaRec { int id = 0, x1 = 0, y1 = 0, x2 = 0, y2 = 0; };
struct SilkyPlusMesStats {
    int files = 0, valid = 0, with_text = 0;
    uint64_t insns = 0, text_runs = 0, text_chars = 0;
    int op_distinct = 0;
    int dispatch_handlers = 48;
    int run_steps = 0, run_pages = 0, run_insns = 0;
    int run_branches = 0, run_taken = 0, run_not_taken = 0;
    int run_jmps = 0, run_calls = 0, run_msgs = 0, run_text_runs = 0;
    int run_max_stack = 0, run_errors = 0;
    std::string run_script;
    std::vector<std::string> pages;   // VM-executed text pages (UTF-8)
    std::string note;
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
    // --- R12 additions: MES VM + data.arc semantics wired into behaviour ---
    SilkyPlusMesStats mes;
    int area_clickable = 0;          // AREA records wired to pointer hit-test
    int area_hits = 0;               // pointer hits on an AREA record (option/advance)
    int last_area_id = -1;           // id of the last hit AREA record
    int help_entries = 0;            // HLG help strings split out
    std::string help_sample;         // first help string (UTF-8)
    int vo_pages_linked = 0;         // pages shown with a VO descriptor name
    std::string cur_vo_name;         // VO target shown for current page
    std::string cur_help;            // HLG help shown for current page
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
    // R12: MES VM stats + helpers.
    const SilkyPlusMesStats& mes_stats() const;
    const std::vector<SilkyPlusAreaRec>& debug_areas() const;   // data.arc .AREA records (page regions)
    // Re-run the VM on one decoded script (page cap), returns pages produced.
    std::vector<std::string> debug_vm_run(const std::string& script, int max_steps, int seed_slot, int seed_value, int* steps_out = nullptr, int* taken_out = nullptr);

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

// R12 selftest / debug helper: run the MES VM on an in-memory MES image.
// Returns the text pages the VM produced (UTF-8). seed_slot >= 0 seeds variable
// bank A[seed_slot] = seed_value before the run (to steer conditional branches).
std::vector<std::string> silkyplus_mes_run_image(const std::vector<uint8_t>& image, int max_steps, int seed_slot, int seed_value,
                                                 int* steps_out = nullptr, int* taken_out = nullptr, int* err_out = nullptr);

}  // namespace vgemu
