// VGEmu core — ESCUDE "Haison" engine adapter.
// Targets: 廃村少女 ～妖し惑ひの籠の郷～ (Haison) and 廃村少女［弐］ (Haison2).
//
// Independent C++17 re-implementation written from public format facts only:
//   * lunaswd/EscudeTools README + PackManager.cs / ScriptManager.cs / Utils.cs
//     (repository carries no license -> read-only format facts, no code copied);
//   * wxt01/EscudeTools docs/03-引擎技术笔记.md (MIT) — ESC-ARC2 / @mess / font facts;
//   * GARbro BitStream.cs (MIT, Copyright (C) 2015 morkt) — MSB bit-reader concept;
//   * engine C sources shipped inside the game's own haison.bin/haison2.bin/CN.bin
//     (read-only facts: mdb db_load, script.c / script.inc, text.c, sys/title.c).
// No third-party source code is copied into VGEmu; the container/decoder/script
// tracing code below is original. The engine never executes CN.exe / haison.exe /
// haison2.exe / haison2_ai.exe and never writes into the game directory: it only
// reads ESC-ARC2 .bin archives and renders frames/audio through VGEmu.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "vgemu/engine.h"
#include "vgemu/game_config.h"
#include "vgemu/pb3.h"
#include "vgemu/soft_surface.h"

namespace vgemu {

// ---- ESC-ARC2 container -----------------------------------------------------
// Layout facts (public): "ESC-ARC" + version byte '1'/'2' + little-endian seed.
// Each following u32 is XORed with the key stream: seed ^= 0x65AC9365;
// seed ^= (((seed>>1)^seed)>>3) ^ (((seed<<1)^seed)<<3).
// v2: count^key, names_size^key, count*12 index (name_off, offset, size, decrypted
//     as u32 words), names blob (Shift-JIS, NUL-terminated, names_size bytes).
// v1: count^key, count*0x88 index (0x80 name, u32 offset, u32 size), decrypted.
// Member payloads whose first 4 bytes are "acp\0" are MSB LZW streams:
// "acp\0" + big-endian u32 unpacked size + bitstream (9..24 bit tokens, 0x100 end,
// 0x101 widen, 0x102 reset dictionary, literals <0x100, references >=0x103).
struct HaisonArcEntry {
    std::string name;   // UTF-8 member name (archive uses '\' separators)
    uint32_t offset = 0;
    uint32_t size = 0;
};

class HaisonArchive {
public:
    HaisonArchive();
    ~HaisonArchive();
    HaisonArchive(HaisonArchive&&) noexcept;
    HaisonArchive& operator=(HaisonArchive&&) noexcept;
    HaisonArchive(const HaisonArchive&) = delete;
    HaisonArchive& operator=(const HaisonArchive&) = delete;

    // Reads only the header/index of the archive (files can be ~1 GB).
    bool open(const std::string& path, std::string* err = nullptr);
    void close();
    bool is_open() const;
    const std::string& path() const;
    char version() const;
    uint32_t seed() const;
    const std::vector<HaisonArcEntry>& entries() const;
    // Case-insensitive, '/' and '\' are equivalent.
    int find(const std::string& name) const;
    // Reads one member; transparently unpacks "acp\0" LZW payloads.
    bool read_entry(int idx, std::vector<uint8_t>& out, bool* was_lzw = nullptr,
                    std::string* err = nullptr) const;
    bool read_range(uint64_t offset, uint64_t size, std::vector<uint8_t>& out) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// MSB LZW unpack used by ESC-ARC2 "acp\0" payloads.
bool haison_lzw_unpack(const uint8_t* data, size_t size, uint32_t out_size, std::vector<uint8_t>& out,
                       std::string* err = nullptr);

// Script markup cleanup: <r>/<br> -> newline, <ruby text='...'>base</ruby> -> base,
// all other <...> tags dropped.
std::string haison_strip_markup(const std::string& utf8);

// Minimal OpenType/TrueType 'name' table reader (family name, UTF-8). Used for
// the optional VGEMU_FONT_FILE / vgemu_config.json font helper.
std::string haison_sfnt_family_name(const std::vector<uint8_t>& font);

// One displayable script event extracted from @code bytecode + @mess table.
struct HaisonLine {
    bool is_option = false;
    int line = 0;       // INST_LINE source line
    int name_id = 0;    // INST_NAME parameter (登場人物 row), persists until changed
    int mess_id = 0;    // INST_TEXT / INST_OPTION __mess index
    std::string speaker;  // decoded UTF-8 speaker label ("" when none)
    std::string raw;      // decoded UTF-8 message incl. markup
    std::string text;     // markup stripped, ready for rendering
};

struct HaisonScriptTrace {
    std::string id;      // db_scripts "スクリプト".ID
    std::string file;    // db_scripts "スクリプト".ファイル
    std::string title;   // db_scripts "スクリプト".タイトル
    bool bin_ok = false;    // @code:__ parsed
    bool mess_ok = false;   // @mess:__ parsed (or plaintext mess)
    bool mess_xor55 = false;
    int mess_count = 0;
    int text_ops = 0;       // INST_TEXT count in linear bytecode
    int option_ops = 0;     // INST_OPTION count
    std::vector<HaisonLine> lines;
};

struct HaisonStats {
    int archives = 0;          // ESC-ARC2 archives opened from game root
    int archive_entries = 0;   // total members across archives
    int data_entries = 0;      // members of data.bin (db_* + credit)
    int db_sheets = 0;         // mdb sheets parsed from data.bin
    int scripts_total = 0;     // db_scripts script table rows
    int scripts_loaded = 0;    // scripts whose .bin parsed
    int scripts_with_mess = 0; // scripts whose .001 decoded
    int scripts_mismatch = 0;  // text_ops != mess_count
    int mess_lines = 0;        // total @mess lines across scripts
    int text_instructions = 0; // total INST_TEXT
    int option_instructions = 0;
    int name_entries = 0;      // 登場人物 rows
    int bg_entries = 0;        // 背景 rows
    int bgm_entries = 0;       // BGM rows
    int text_decode_failed = 0;
    std::string product;       // configure.cfg Product
    std::string title;         // decoded title (configure.cfg / LT_SYS_PRODUCT)
    std::string encoding;      // dataset encoding used for auto mode ("GBK"/"CP932"/...)
    int images_decoded = 0;
    int images_failed = 0;
    int title_images = 0;      // title sprites decoded for composition
    int title_bg_loaded = 0;
    int bg_layers_loaded = 0;
    int title_bgm_plays = 0;
    int audio_decode_failed = 0;
    int audio_steps = 0;
    int audio_peak = 0;
    int voice_decoded = 0;
    int frames_total = 0;
    int title_frames = 0;
    int story_frames = 0;
    int text_shown = 0;        // story lines displayed at least once
    int choices_shown = 0;
    std::string title_bgm;
    int config_encoding_used = 0;  // lines decoded through game_config explicit encoding
    int config_font_used = 0;      // vgemu_config font helper applied
    bool plain_script = false;     // script.bin without ESC-ARC2 container (not used by retail data)
    // read-only Enigma Virtual Box patch overlay (EVB\0 external container, e.g. haison2_ai.dll)
    int evb_containers = 0;
    int evb_entries = 0;
    int evb_db_overrides = 0;
    int evb_script_overrides = 0;
    bool evb_configure = false;
};

class HaisonEngine : public IEngine {
public:
    HaisonEngine();
    ~HaisonEngine() override;

    const char* id() const override { return "haison"; }
    const char* display_name() const override { return "ESCUDE Haison"; }
    int probe(const GameSource& src) const override;
    bool start(const GameSource& src, std::string* err) override;
    bool step(Frame& frame, AudioChunk& audio) override;
    void input(int key, bool down) override;
    void set_pointer(int x, int y) override;
    std::string last_error() const override;
    void set_glyph_raster(SoftGlyphRaster raster);
    bool exited() const;

    const HaisonStats& stats() const;
    const std::string& log_text() const;
    const std::string& speaker() const;
    const std::string& message_text() const;
    const std::string& current_script() const;
    const std::string& title_text() const;
    const std::string& product() const;
    // 0 = title screen, 1 = story text playback, -1 = before start / exited
    int phase() const;
    int message_index() const;   // index inside current script trace lines
    int total_messages() const;  // total displayable lines across all traced scripts
    int current_line_no() const;
    int current_mess_id() const;
    const HaisonScriptTrace* current_trace() const;
    const std::vector<HaisonScriptTrace>& script_traces() const;
    // TSV dump of every traced line: script \t line \t name_id \t speaker \t mess_id \t text
    std::string dump_all_texts() const;
    // Per-game patch / protection audit text (read-only facts).
    std::string patch_report() const;

    // Harness / bridge inspection helpers.
    bool debug_set_story(bool story);
    bool debug_load_script(const std::string& name);
    void debug_set_timezone(int tz);
    void debug_click();
    void debug_set_auto(bool enabled);
    bool debug_play_voice_test(std::vector<int16_t>* pcm = nullptr, int* rate = nullptr, int* ch = nullptr);
    bool debug_read_member(const std::string& archive_stem, const std::string& member,
                           std::vector<uint8_t>& out);
    bool debug_has_archive(const std::string& stem) const;
    const HaisonArchive* debug_archive(const std::string& stem) const;
    const VgemuConfig& config() const;

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

}  // namespace vgemu
