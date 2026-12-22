// VGEmu core — WillPlus / AdvHD engine adapter.
//
// Read-only, overlay-first adapter for AdvHD (WillPlus "PackFile" .arc
// archives + ROR2-obfuscated WS2 scripts + PNAP layered images).
//
// Layers: root *.arc archives (priority 100+) are overridden by the official
// simplified-Chinese language pack under zh-CN/ (priority 200+, files
// Rio.arc -> NameTable.txt, RIO1.arc -> *.lng, Fonts.arc -> *.PTF).
// Every lookup goes through the shared OverlaySource so reads and shadowing
// are auditable.
//
// Format notes were derived from the shipped data files and from the
// MIT-licensed published layout documentation (VNTranslationTools AdvHd
// script operand layouts, Copyright (c) 2021 arcusmaximus; CrySirror
// crysirror-willplus PNAP/WS2 notes, MIT). No third-party code is copied and
// no protection/obfuscation of the original executable is bypassed: only
// plain data archives and scripts shipped with the game are parsed.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "vgemu/audio.h"
#include "vgemu/engine.h"
#include "vgemu/game_config.h"
#include "vgemu/overlay.h"
#include "vgemu/soft_surface.h"

namespace vgemu {

// ---------------------------------------------------------------------------
// AdvHD ARC ("PackFile") — data-only parser
// ---------------------------------------------------------------------------
struct AdvhdArcEntry {
    std::string name;      // UTF-8 member name (decoded from UTF-16LE)
    uint32_t size = 0;
    uint64_t offset = 0;   // absolute offset in the archive file (64-bit: >4GiB archives safe)
};

struct AdvhdArcInfo {
    std::string file;
    uint32_t index_size = 0;  // header dword 1 (directory extent)
    uint32_t first_size = 0;  // header dword 2 (size of the entry stored first)
    uint32_t data_base = 0;   // 16 + index_size - 8
    uint64_t file_size = 0;
    std::vector<AdvhdArcEntry> entries;
};

// `data` only needs to contain the 16-byte header and the directory
// (16 + index_size bytes is enough).
bool advhd_arc_parse(const uint8_t* data, size_t size, uint64_t file_size, AdvhdArcInfo& out,
                     std::string* err = nullptr);

// Whole-file byte ROR2 (the WS2/.lng script obfuscation).
void advhd_ror2(const uint8_t* in, size_t n, std::vector<uint8_t>& out);

// CP932 bytes (WS2 string operand) -> UTF-8.
std::string advhd_cp932_to_utf8(const std::string& bytes);
std::string advhd_utf16le_to_utf8(const uint8_t* data, size_t size);

// ---------------------------------------------------------------------------
// WS2 script decoding (operand layouts V1 / V2 / V3)
//   V3 = 2019+ AdvHD (Nightmare x Sisters 1.9); V2/V1 = older builds
//   (ARIA 2014 etc.). Layout facts from the MIT-licensed VNTranslationTools
//   (AdvHdDisassemblerV1/V2/V3.cs, Copyright (c) 2021 arcusmaximus).
// ---------------------------------------------------------------------------
struct AdvhdOperand {
    enum Kind { Byte, Short, Int, Float, Addr, Str, Array } kind = Byte;
    int64_t i = 0;
    float f = 0.0f;
    std::string s;                    // raw CP932 bytes for Str
    uint32_t off = 0;                 // Str: start offset of the NUL-terminated bytes in the decoded stream
    std::vector<AdvhdOperand> arr;    // for Array
    double num() const { return kind == Float ? (double)f : (double)i; }
};

struct AdvhdInstruction;
struct AdvhdChoice {
    std::vector<AdvhdOperand> ops;
    std::shared_ptr<AdvhdInstruction> continuation;
};

struct AdvhdInstruction {
    uint32_t pc = 0;
    uint32_t next = 0;
    uint8_t opcode = 0;
    std::vector<AdvhdOperand> ops;
    std::vector<AdvhdChoice> choices;
};

struct AdvhdProgram {
    std::vector<uint8_t> code;   // ROR2-decoded script bytes
    std::vector<AdvhdInstruction> ins;
    std::map<uint32_t, size_t> by_pc;
    uint32_t trailer = 0;        // first dword of the 8-byte WS2 trailer (ROR2 of raw tail count)
    uint32_t raw_tail_messages = 0;   // raw plaintext tail: 0x14 count
    uint32_t raw_tail_choices = 0;    // raw plaintext tail: sum of 0x0F choice entries
    int slot_count = 0;               // text slots in playback order = 0x14 count + sum(0x0F entries)
    std::vector<int> ins_slot;        // per instruction: first lng slot index, or -1
    bool has_lng = false;             // zh-CN .lng companion loaded and length-matched
    uint8_t lng_key = 0;              // XOR key detected for the companion .lng
    std::vector<std::string> lng_texts;  // decoded UTF-8 texts, slot order (0x14 / 0x0F entries)
    int ws2_version = 3;              // 1 / 2 / 3 operand-layout family that decoded this script
    // External legacy text patch (txt/ + idx/ folders, hook.dll era): text
    // operand offset in this script -> UTF-8 replacement (message / name / choice).
    std::unordered_map<uint32_t, std::string> text_override;
    std::string legacy_logical;       // logical script name (e.g. "AL_02") when legacy patch matched
    bool ok = false;
    std::string error;
};

// Decodes with one explicit layout family (1..3). The 3-arg wrapper auto-detects
// (V3 first, then V2/V1) for compatibility with existing callers.
bool advhd_ws2_decode_versioned(const uint8_t* raw, size_t size, AdvhdProgram& out, int version,
                                std::string* err = nullptr);
bool advhd_ws2_decode(const uint8_t* raw, size_t size, AdvhdProgram& out, std::string* err = nullptr);
const AdvhdInstruction* advhd_program_at(const AdvhdProgram& program, uint32_t pc);
const char* advhd_opcode_layout(uint8_t opcode);  // V3 operand template or nullptr
const char* advhd_opcode_layout_version(int version, uint8_t opcode);  // 1..3

// ---------------------------------------------------------------------------
// PNAP layered image container (SysGraphic.arc / Chip4.arc system graphics)
// ---------------------------------------------------------------------------
struct AdvhdPnaPart {
    int index = 0;            // record index in the file
    int id = 0;               // record id
    int x = 0, y = 0;         // canvas offset
    uint32_t w = 0, h = 0;
    double opacity = 1.0;
    int depth = 0;
    size_t png_offset = 0;
    size_t png_length = 0;
};

struct AdvhdPna {
    uint32_t header = 0;
    uint32_t canvas_w = 0, canvas_h = 0;
    std::vector<AdvhdPnaPart> parts;
};

bool advhd_pna_parse(const uint8_t* data, size_t size, AdvhdPna& out, std::string* err = nullptr);

// ---------------------------------------------------------------------------
// zh-CN language pack: .lng (translated scenario text container)
// ---------------------------------------------------------------------------
// AdvHD LNG text container (format facts from GalRev docs, no code copied):
//   u32 count; u16 length[count] (byte length incl. trailing UTF-16 NUL pair);
//   count UTF-16LE strings back-to-back; every payload byte XOR-ed with a
//   per-game single-byte key (0xE4 for Nightmare x Sisters, found by scan).
struct AdvhdLng {
    bool ok = false;
    uint32_t count = 0;
    std::vector<uint16_t> lengths;     // byte lengths incl. 2-byte NUL terminator
    uint8_t xor_key = 0;
    std::vector<std::string> texts;    // decoded UTF-8, NUL removed; size == count
    size_t payload_bytes = 0;
    std::string error;
};

bool advhd_lng_parse(const uint8_t* raw, size_t size, AdvhdLng& out, std::string* err = nullptr);

// PTF font container (Fonts.arc): [u32 unpacked size][LZSS stream]; the
// unpacked bytes are XOR-ed with the same per-game key -> OpenType/TrueType.
bool advhd_ptf_decode(const uint8_t* raw, size_t size, uint8_t xor_key, std::vector<uint8_t>& font_out,
                      uint32_t* declared_size = nullptr, std::string* err = nullptr);
std::string advhd_sfnt_family_name(const uint8_t* font, size_t size);

// ---------------------------------------------------------------------------
// Native save chain ("CCST"-family snapshot ring) — read-only research parser
// ---------------------------------------------------------------------------
// The 4-byte block magic is per-game (GameInfo.lua): "CCST" in MoeNovel
// builds, "NXSC" in Nightmare x Sisters. A save file is a ring of back-to-back
// blocks with no file header:
//   +0x00 char[4] magic
//   +0x04 u32 tick
//   +0x08 12 zero bytes
//   +0x14 u32 text_len (UTF-16 code units)
//   +0x18 UTF-16LE displayed message text
//   ...   runtime object graph (layer/EMote state, message history, flags...)
// Physical block 0 is the newest state; 1..N-1 are history old->new, so the
// tick sequence is monotonic only in ring order 1,2,...,N-1,0.
struct AdvhdCcstBlock {
    uint32_t offset = 0;
    uint32_t size = 0;
    uint32_t tick = 0;
    uint32_t text_len = 0;
    bool header_zero = false;
    std::string text;   // UTF-8 decoded displayed message
};

struct AdvhdCcstSave {
    bool ok = false;
    std::string error;
    std::string magic;
    std::vector<AdvhdCcstBlock> blocks;   // physical order (block 0 = newest)
    bool ring_monotonic = false;
    int ring_breaks = 0;
    int header_zero_blocks = 0;
    int distinct_texts = 0;
    uint32_t latest_tick = 0;
    std::string latest_text;
    std::string latest_scene;                   // best-effort scene-like token (e.g. S0_238)
    std::vector<std::string> latest_scene_tokens;
};

// Parses a native save file from memory. Never writes to the source directory.
bool advhd_ccst_parse(const uint8_t* data, size_t size, AdvhdCcstSave& out, std::string* err = nullptr);

// ---------------------------------------------------------------------------
// Engine
// ---------------------------------------------------------------------------
struct AdvhdStats {
    int arcs = 0;
    int patch_arcs = 0;
    int arc_entries = 0;
    int patch_entries = 0;
    int ws2_decoded = 0;
    int ws2_failed = 0;
    int ws2_instructions = 0;
    int images_requested = 0;
    int images_decoded = 0;
    int images_failed = 0;
    int pna_decoded = 0;
    int pna_failed = 0;
    int cg_changes = 0;
    int messages = 0;
    int transitions = 0;
    int bgm_plays = 0;
    int se_plays = 0;
    int voice_plays = 0;
    int audio_decode_fail = 0;
    int name_table_entries = 0;
    int name_table_applied = 0;
    int lng_files = 0;
    int lng_parsed = 0;
    int lng_messages_total = 0;
    int lng_xor_key = 0;
    int lng_loaded_scenes = 0;
    int lng_applied = 0;
    int lng_applied_choices = 0;
    int ptf_decoded = 0;
    int ptf_font_bytes = 0;
    int ptf_bytes = 0;
    int castoff_calls = 0;
    int castoff_resolved = 0;
    int castoff_unresolved = 0;
    int cfg_encoding_used = 0;
    int cfg_decode_failed = 0;
    int cfg_font_external = 0;
    int native_saves_parsed = 0;
    int native_blocks = 0;
    int gallery_cgs = 0;
    // Legacy external text patch (txt/ + idx/, hook.dll era; e.g. ARIA changxiang)
    int legacy_txt_files = 0;
    int legacy_idx_files = 0;
    int legacy_pairs = 0;
    int legacy_matched = 0;
    int legacy_lines = 0;
    int legacy_applied_messages = 0;
    int legacy_applied_names = 0;
    int legacy_applied_choices = 0;
    int width = 1280;
    int height = 720;
};

class AdvhdEngine : public IEngine {
public:
    enum class Phase { None, MainMenu, Title, Story };
    // Native menu state machine (equivalent UI layer; the original Lua 5.3
    // menu scripts in Script.arc are not executed). None = no overlay
    // (title root while phase()==Title, or plain story while phase()==Story).
    enum class MenuScreen { None, Config, Save, Load, Gallery, Pause };

    AdvhdEngine();
    ~AdvhdEngine() override;

    const char* id() const override { return "advhd"; }
    const char* display_name() const override { return "WillPlus/AdvHD"; }
    int probe(const GameSource& src) const override;
    bool start(const GameSource& src, std::string* err) override;
    bool step(Frame& frame, AudioChunk& audio) override;
    void input(int key, bool down) override;
    void set_pointer(int x, int y) override;
    std::string last_error() const override { return err_; }

    // Platform hooks (same contract as the other VGEmu engines).
    void set_glyph_raster(SoftGlyphRaster raster) { glyph_ = std::move(raster); }
    bool exited() const { return exited_; }

    // Introspection for the player adapter / harness.
    const AdvhdStats& stats() const { return stats_; }
    const std::string& log_text() const { return log_; }
    const std::string& overlay_audit_text() const;
    const std::string& overlay_audit_json() const;
    bool read_resource(const std::string& path, std::vector<uint8_t>& out,
                       OverlayReadProvenance* provenance = nullptr) const;

    Phase phase() const { return phase_; }
    const std::string& scene() const { return scene_; }
    uint32_t pc() const { return pc_; }
    int frame_no() const { return frame_no_; }
    int messages_shown() const { return messages_shown_; }
    const std::string& speaker() const { return msg_.speaker; }
    const std::string& message_text() const { return msg_.text; }
    const std::string& last_text_log() const { return last_text_log_; }
    const std::string& text_history() const { return text_history_; }
    bool message_open() const { return msg_.open; }
    bool waiting_click() const { return wait_.kind == WaitKind::Text || wait_.kind == WaitKind::Attention; }
    bool language_patch_active() const { return lang_patch_; }
    bool legacy_patch_active() const { return legacy_.active; }
    const std::string& legacy_report() const { return legacy_report_; }
    int title_selection() const { return title_sel_; }

    // Debug / test entry points.
    void debug_start_story(const std::string& scene);
    void debug_click();                    // equivalent to confirm press+release
    void debug_set_auto_click(int frames) { auto_click_frames_ = frames; }
    void debug_dump_overlay_audit(const std::string& dir) const;  // writes audit.txt/.json
    bool debug_patch_report(std::string& out) const;              // text report
    bool debug_decode_ptf(std::vector<uint8_t>& font_out, std::string* info = nullptr) const;  // decoded zh-CN font
    bool debug_save_state(const std::string& path);   // VGEmu-owned VGADV1 snapshot at a text wait
    bool debug_load_state(const std::string& path);

    // Native UI / save directories / external config helpers.
    void set_save_dir(const std::string& dir) { save_dir_ = dir; save_dir_explicit_ = true; }
    void set_native_save_dir(const std::string& dir) { native_save_dir_ = dir; native_save_dir_explicit_ = true; }
    void debug_set_auto_choice(int index) { auto_choice_ = index; }
    MenuScreen menu_screen() const { return menu_; }
    const std::string& save_dir() const { return save_dir_; }
    const std::string& native_save_dir() const { return native_save_dir_; }
    const std::string& external_font_path() const { return external_font_path_; }
    const VgemuConfig& game_config() const { return game_cfg_; }
    std::string ui_state() const;
    bool debug_save_slot(int zero_based_slot);
    bool debug_load_slot(int zero_based_slot);

private:
    enum class WaitKind { None, Until, Text, Select, Attention };
    struct WaitState {
        WaitKind kind = WaitKind::None;
        double deadline = 0.0;
        bool click_skip = false;
    };
    struct ChoiceItem {
        int16_t id = 0;
        std::string text;
        bool enabled = true;
    };
    struct TweenTrack {
        int group = 0, mode = 0;
        float target[4] = {0, 0, 0, 0};
        double seconds = 0.0, delay = 0.0;
    };
    struct Tween {
        std::string layer, queue;
        std::vector<TweenTrack> tracks;
        size_t index = 0;
        bool has_from = false;
        float from[4] = {0, 0, 0, 0};
        double start = 0.0;
        int loops = 0;  // -1 = infinite
        bool done = false;
    };
    struct PnaPartImage {
        int id = 0, x = 0, y = 0, w = 0, h = 0;
        double opacity = 1.0;
        bool ok = false;
        Image image;
    };
    struct PnaDecoded {
        bool ok = false;
        int canvas_w = 0, canvas_h = 0;
        std::vector<PnaPartImage> parts;  // indexed by record index (empty slots allowed)
    };
    struct Layer {
        int id = 0;
        enum Src { Empty, ImageSrc, PnaSrc } src = Empty;
        std::string asset;                 // image resource or PNA file
        std::shared_ptr<Image> image;
        std::shared_ptr<PnaDecoded> pna;
        std::vector<int> pna_indexes;      // record indexes from 0x39
        float pos[4] = {0, 0, 0, 0};
        float offset[4] = {0, 0, 0, 0};
        float rot[4] = {0, 0, 0, 0};
        float scale[4] = {1, 1, 1, 0};
        float color[4] = {1, 1, 1, 1};
        std::string mask;
        std::vector<int> attributes;
    };
    struct MessageState {
        bool open = false;
        std::string speaker_raw, speaker;
        std::string raw;                  // last raw decoded text
        std::string text;                 // current visible segment
        std::vector<std::string> segments;
        size_t seg_index = 0;
        int id = -1;
    };
    struct AudioTrack {
        std::string slot;
        OggPcm pcm;
        double cursor = 0.0;
        double gain = 1.0;
        bool loop = false;
        bool active = false;
    };
    struct ProgramEntry {
        std::shared_ptr<AdvhdProgram> program;
    };

    // setup
    bool scan_directory_layers(std::string* err);
    bool load_name_table();
    void scan_language_pack();
    void scan_legacy_patch();
    bool attach_legacy_texts(const std::string& file_key, AdvhdProgram& prog);
    void draw_legacy_title(SoftSurface& surface);
    std::shared_ptr<AdvhdProgram> program_for(const std::string& scene);
    std::shared_ptr<Image> load_image(const std::string& resource, std::string* resolved = nullptr);
    std::shared_ptr<PnaDecoded> load_pna(const std::string& resource);
    void preload_flag_order();

    // VM
    void step_vm(double now);
    void exec_instruction(const AdvhdProgram& program, const AdvhdInstruction& ins, double now);
    bool push_scene(const std::string& scene);
    std::string layer_name(const std::string& raw) const;
    Layer* layer_mut(const std::string& raw);
    void put_image_layer(const std::string& raw_name, const std::string& file);
    void put_pna_layer(const std::string& raw_name, const std::string& file);
    void erase_layer(const std::string& raw_name);
    float* group_ptr(Layer& layer, int group, bool tween);
    void tick_tweens(double now);
    bool tweens_pending(const std::string& name) const;
    double var(int index) const;
    void set_var(int index, double value);
    bool flag(int16_t index) const;

    // messages / choices
    void show_message(int32_t id, const std::string& raw, bool already_utf8);
    void show_speaker(const std::string& raw_cp932);
    void close_message();
    std::string clean_message_text(const std::string& raw_utf8) const;
    static std::string strip_alignment(const std::string& raw_utf8);

    // input / flow
    void handle_confirm();
    void start_story(const std::string& scene);
    void update_title_selection(int delta);

    // native UI state machine
    void open_menu(MenuScreen screen);
    void menu_back();
    void handle_menu_key(int key);
    void handle_menu_confirm();
    void title_confirm();
    void adjust_config(int dir);
    void apply_settings_save();
    void load_settings();
    void save_settings();
    bool continue_latest();
    std::string resolve_save_dir() const;
    std::string resolve_native_save_dir() const;
    std::string slot_path(int zero_based) const;
    void refresh_slots();
    void scan_native_saves();
    void ensure_gallery_entries();
    void build_menu_backdrop();
    void draw_title_backdrop(SoftSurface& surface);
    void draw_title_screen(SoftSurface& surface);
    void draw_menu_backdrop(SoftSurface& surface, double now);
    void draw_pause_screen(SoftSurface& surface);
    void draw_config_screen(SoftSurface& surface);
    void draw_save_screen(SoftSurface& surface);
    void draw_gallery_screen(SoftSurface& surface);
    void draw_gallery_viewer(SoftSurface& surface);
    std::string current_scene_tokens() const;

    // audio
    bool play_track(AudioTrack& track, const std::string& slot, const std::string& file, bool loop, double gain);
    void stop_track(AudioTrack& track);
    void mix_audio(AudioChunk& audio);
    bool any_audio_active() const;

    // drawing
    void compose(SoftSurface& surface, double now);
    void blit_layer(SoftSurface& surface, const Layer& layer, double now);
    void draw_message_overlay(SoftSurface& surface);
    void draw_title_overlay(SoftSurface& surface);
    void draw_select_overlay(SoftSurface& surface);
    void build_title_base();
    void draw_notice(SoftSurface& surface, const std::string& text, int y, int size, uint8_t r, uint8_t g, uint8_t b);

    void log_line(const std::string& line);
    void update_frame(double now, Frame& frame, AudioChunk& audio);

    GameSource src_;
    std::unique_ptr<OverlaySource> overlay_;
    struct ArcLayer;
    std::vector<std::shared_ptr<ArcLayer>> arc_layers_;
    std::vector<std::string> patch_manifest_;
    std::string err_, log_;
    mutable std::string audit_text_cache_, audit_json_cache_;
    AdvhdStats stats_;
    SoftSurface surface_;
    SoftGlyphRaster glyph_;

    // language pack state
    bool lang_patch_ = false;
    std::map<std::string, std::string> name_table_;  // raw key -> raw value
    std::string ptf_info_;
    std::string lng_report_;
    uint8_t lng_key_ = 0;
    bool lng_key_known_ = false;
    std::string ptf_family_;

    // VM state
    Phase phase_ = Phase::None;
    std::string scene_;
    uint32_t pc_ = 0;
    std::vector<std::pair<std::string, uint32_t>> stack_;
    std::unordered_map<uint16_t, double> vars_;
    std::set<uint16_t> flags_;
    std::unordered_map<std::string, double> timers_;
    std::vector<std::string> order_;
    std::unordered_map<std::string, std::string> keys_;
    std::unordered_map<std::string, ProgramEntry> programs_;
    WaitState wait_;
    std::shared_ptr<AdvhdInstruction> pending_exec_;
    bool halted_ = false;
    bool mainmenu_runs_ = 0;
    bool bracket_active_ = false;
    int attention_count_ = 0;
    int title_voice_marks_ = 0;
    // select
    std::vector<ChoiceItem> select_items_;
    int select_sel_ = 0;
    uint32_t select_pc_ = 0;
    std::string select_scene_;
    // layers
    std::unordered_map<std::string, Layer> layers_;
    std::map<std::string, std::shared_ptr<Image>> image_cache_;
    std::map<std::string, std::shared_ptr<PnaDecoded>> pna_cache_;
    std::vector<Tween> tweens_;
    std::vector<std::pair<std::string, std::vector<TweenTrack>>> queued_tracks_;
    int next_layer_id_ = 1;
    // transition
    bool has_prev_ = false;
    std::vector<uint8_t> prev_rgba_;
    std::vector<uint8_t> last_scene_rgba_;
    bool transition_active_ = false;
    double transition_start_ = 0.0, transition_duration_ = 0.0;
    std::string transition_rule_;
    // message
    MessageState msg_;
    std::string last_text_log_;
    int messages_shown_ = 0;
    std::string text_history_;  // append-only log of spoken lines (for coverage evidence)
    // title
    int title_sel_ = 0;
    int title_items_ = 6;
    std::shared_ptr<Image> dialog_overlay_;
    bool dialog_overlay_tried_ = false;
    std::vector<uint8_t> title_base_rgba_;
    bool title_base_built_ = false;
    // native UI / settings / saves / gallery
    struct Settings {
        int bgm_vol = 10;      // 0..10
        int se_vol = 10;       // 0..10
        int voice_vol = 10;    // 0..10
        int text_size = 27;    // 20..38 px
        bool auto_play = false;
        int auto_speed = 5;    // 1..10
        int last_slot = 0;     // zero-based last written/loaded VGADV slot
    };
    struct SaveSlotInfo {
        bool exists = false;
        bool valid = false;
        uint32_t mtime = 0;
        std::string file;
        std::string scene;
        uint32_t pc = 0;
        int messages = 0;
        std::string text;
    };
    struct NativeSaveInfo {
        std::string file;
        AdvhdCcstSave ccst;
    };
    struct GalleryEntry {
        std::string arc;
        std::string name;
    };
    VgemuConfig game_cfg_;
    std::string external_font_path_;
    // Legacy txt/ + idx/ text patch (hook.dll-era fan translation; read-only overlay).
    struct LegacyEntry {
        std::string logical;               // e.g. "AL_02"
        std::vector<uint32_t> offsets;     // text operand offsets (ws2 decoded stream)
        std::vector<std::string> lines;    // UTF-8 replacement lines (same order)
    };
    struct LegacyPatch {
        bool active = false;
        std::vector<LegacyEntry> entries;
        std::unordered_map<std::string, std::string> logical_to_file;  // "AL_02" -> "AL_01"
        std::unordered_map<std::string, size_t> file_to_entry;         // "AL_01" -> entry index
    };
    LegacyPatch legacy_;
    std::string legacy_report_;
    std::string save_dir_, native_save_dir_, save_status_;
    bool save_dir_explicit_ = false, native_save_dir_explicit_ = false;
    Settings settings_;
    MenuScreen menu_ = MenuScreen::None;
    MenuScreen menu_parent_ = MenuScreen::None;
    int menu_sel_ = 0;        // pause menu selection
    int config_sel_ = 0;
    int slot_sel_ = 0;
    std::vector<SaveSlotInfo> save_slots_;      // 8 VGADV1 slots
    std::vector<NativeSaveInfo> native_saves_;  // read-only CCST/NXSC previews
    std::vector<GalleryEntry> gallery_entries_;
    bool gallery_entries_loaded_ = false;
    int gallery_sel_ = 0;
    int gallery_page_ = 0;
    bool gallery_viewer_ = false;
    bool gallery_base_built_ = false;
    std::vector<uint8_t> gallery_base_rgba_;
    bool menu_bg_built_ = false;
    std::vector<uint8_t> menu_bg_rgba_;
    int auto_choice_ = -1;
    int auto_text_frames_ = 0;
    int auto_last_msg_ = -1;
    // time / input
    double now_ms_ = 0.0;
    int frame_no_ = 0;
    int pointer_x_ = 0, pointer_y_ = 0;
    bool confirm_down_ = false;
    bool confirm_press_ = false;
    int auto_click_frames_ = 0;
    bool exited_ = false;
    // audio
    AudioTrack bgm_, voice_, se_;
    int last_audio_peak_ = 0;
    int audio_nonzero_steps_ = 0;
    std::string audio_fail_log_;
    bool image_resolve_missing_logged_ = false;
};

}  // namespace vgemu
