// VGEmu core — BGI/Ethornell (BURiKO ARC20) engine adapter.
// The resource layer is deliberately overlay-first: every archive member and
// every loose patch file is resolved through OverlaySource before use.
//
// Runtime layers implemented here (round 5):
//   * ARC20 / BGI.hvl / DSC / BGI RAW / CompressedBG v1 image + BW/Ogg audio
//   * BSI localization tables (data07000.arc: sc/tc/jp/en/kr._bsi) — the
//     game's built-in multi-language text patch, looked up per message
//   * BCS scenario VM (BurikoCompiledScriptVer1.00, 32-bit stack machine):
//     executes real story scripts (e.g. riptrip_01) and drives message text,
//     speaker names, background / sprite layers, BGM / SE / voice calls
//   * BP (._bp system script) core interpreter: decoder for the full 8-bit
//     opcode table, stack/frame/memory/arithmetic/branch/call subset,
//     synthetic self-test and disassembly counters. The native selector
//     surface of the retail engine is NOT reimplemented, so title._bp /
//     ipl._bp are not executed end-to-end; the title menu below is an
//     adapter that composes the game's real title button sheets and the
//     real localized title logos.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "vgemu/engine.h"
#include "vgemu/overlay.h"
#include "vgemu/soft_surface.h"

namespace vgemu {

struct BgiStats {
    int archives = 0;
    int entries = 0;
    int scripts = 0;
    int images = 0;
    int audio = 0;
    int scenes = 0;
    int messages = 0;
    int images_decoded = 0;
    int images_failed = 0;
    int sample_rate = 0;
    int channels = 0;
    int width = 1920;
    int height = 1080;
    std::string game_title;
    std::string initial_resource;
    int hvl_ordered_archives = 0;
    // ---- round 5 ----
    std::string language;          // sc / tc / jp / en / kr
    int localizations_loaded = 0;  // *_._bsi packs parsed
    int text_localized = 0;        // message strings replaced by BSI table
    int text_fallback = 0;         // message strings kept from the script
    int bcs_instructions = 0;      // scenario VM instructions executed
    int bcs_yields = 0;            // message yields
    int bcs_unsupported = 0;       // unknown scenario opcodes encountered
    int names_localized = 0;       // speaker names mapped through [name]
    int layers_drawn = 0;          // layer compose operations
    int images_evicted = 0;        // cache evictions
    int bgm_tracks = 0;            // BGM loads/switches
    int voices_decoded = 0;        // voice streams decoded
    int se_decoded = 0;            // sound effects decoded
    int movies_skipped = 0;        // .mpg / .bm movie calls (not played)
    int bp_tests_run = 0;
    int bp_decoded_ops = 0;
    int bp_executed = 0;
    // ---- round 6 ----
    int chapters_total = 0;        // ordered story chapters registered by `main`
    int chapters_completed = 0;    // chapters finished in this session
    std::string current_chapter;   // script name currently/last played
    int saves_written = 0;         // save_to_slot() successes
    int saves_loaded = 0;          // load_from_slot() successes
    int save_slots_found = 0;      // existing save files discovered on disk
    int otf_fonts_loaded = 0;      // system.arc CJK OTF faces registered (+rasterised)
    std::string font_face;         // face name used by the default glyph raster
    int glyphs_rasterized = 0;     // glyph raster calls served (all faces)
    int halfwidth_chars = 0;       // half-width cells laid out (ASCII + U+FF61..FF9F)
    int kinsoku_moves = 0;         // punctuation pushed to the next line by wrap
    int bp_selectors_abi = 0;      // selectors with known argc/outputs contract in the ABI table
    int bp_selector_calls = 0;     // stubbed native selector invocations during traces
    // ---- round 7 ----
    bool cfg_present = false;      // vgemu_config.json parsed at start
    std::string cfg_encoding;      // explicit text encoding name ("" = auto)
    std::string cfg_encoding_source = "auto";  // auto | config | env
    std::string cfg_font_source = "none";      // none | config | env
    std::string cfg_font_path;     // resolved external font file path ("" = none)
    bool cfg_font_applied = false; // external font became the default glyph raster
    int cfg_decode_override = 0;   // strings decoded through the explicit config encoding
    int cfg_decode_fallback = 0;   // explicit encoding strict failures that used the built-in detector
    bool external_raster = false;  // platform injected set_glyph_raster() before start
    // ---- round 12: live title BP runtime + MPEG-1 movies ----
    int bp_title_frames = 0;       // engine frames pumped through the live title._bp VM
    int bp_title_executed = 0;     // BP instructions executed by the live title VM
    int bp_title_bitmaps = 0;      // GraphLoadBitmap requests served with real decoded size
    int bp_title_blits = 0;        // GraphBlitBitmap requests recorded
    int bp_title_sprites = 0;      // CreateSpriteObject handles live
    int bp_title_windows = 0;      // CreateWindowObject handles live
    int bp_title_items = 0;        // icon-input items parsed from 91:BA descriptors
    int bp_title_polls = 0;        // PopIconInputEvent polls answered
    int bp_title_events = 0;       // icon-input events popped by title._bp
    int bp_title_clicks = 0;       // pointer clicks routed through the title BP input model
    int bp_title_start_hits = 0;   // clicks selecting the START item of title._bp
    bool bp_title_visible = false; // visible title composed from title._bp's own window/sprite graph
    int movies_played = 0;         // MPEG-1 movies started (pl_mpeg)
    int movie_frames = 0;          // frames decoded through the engine movie path
    std::string movie_name;        // last movie resource
    int movie_width = 0, movie_height = 0;
};

struct BgiImage {
    int width = 0;
    int height = 0;
    int bpp = 0;
    bool alpha = false;
    std::vector<uint8_t> rgba;
};

// BURiKO ARC20 / legacy BGI helpers, exposed for format-level tests.
struct BgiArchiveEntry {
    std::string path;           // decoded UTF-8 member name
    uint32_t offset = 0;        // relative to data area
    uint32_t size = 0;
};

bool bgi_arc20_parse(const std::vector<uint8_t>& header, uint64_t file_size,
                     std::vector<BgiArchiveEntry>& entries, uint64_t& data_offset,
                     std::string* err = nullptr, bool prefer_gbk_names = false);
bool bgi_dsc_decode(const uint8_t* data, size_t size, std::vector<uint8_t>& out,
                    std::string* err = nullptr);
bool bgi_image_decode(const uint8_t* data, size_t size, BgiImage& out,
                      std::string* err = nullptr);
// Decode one BGI/legacy string. Explicit UTF-8/UTF-16 BOMs always win; GBK
// vs CP932 is chosen per string from bytes and the logical source layer.
std::string bgi_decode_text(const uint8_t* bytes, size_t size, const std::string& source_layer);

// One executed dialogue line (evidence / harness inspection).
struct BgiMessageRecord {
    std::string script;
    int index = 0;            // 0-based ordinal of msg_::f_140 in the script
    std::string speaker;
    std::string original;     // text as stored in the scenario script (CP932)
    std::string text;         // text actually shown (localized if available)
    std::string lang;         // language pack that supplied `text`
    bool localized = false;
};

// One save slot on disk (custom VGEmu BGI save format, see bgi_engine.cpp).
struct BgiSaveSlotInfo {
    int slot = 0;
    bool exists = false;
    std::string script;
    int message_index = -1;
    int page = 0;
    int layers = 0;
    uint64_t bytes = 0;
    std::string text;   // shown dialogue line at save time (UTF-8)
    std::string path;
};

// Clickable rectangle (title menu / language buttons / dialogs), in script coords.
struct BgiHotZone {
    std::string id;  // menu:start, lang:sc, dialog:yes ...
    int x = 0, y = 0, w = 0, h = 0;
};

// BP (._bp) decoder / core interpreter summary.
struct BgiBpResult {
    bool ok = false;
    std::string script;
    int bytes = 0;
    int header_size = 0;
    int instructions = 0;      // decoded instructions (linear pass)
    int code_end = 0;
    int executed = 0;          // instructions executed by the core VM
    int natives = 0;           // subop/native calls seen
    int selector_known = 0;    // native calls whose (argc, outputs) contract is known
    int unsupported = 0;       // opcodes outside the core subset
    bool stopped_on_unsupported = false;
    bool stopped_on_budget = false;
    std::string trace;         // first N executed instructions (mnemonic)
    std::string tail;          // last executed instructions "addr:op[/sub]" (ring, round 7)
    std::string selector_hits; // "group:sub xN known=1 ..." sorted by count
    bool halted_clean = false; // reached ret with empty call stack (round 7)
    bool yielded = false;      // stopped at a modelled wait/yield native (round 7)
    int loops_detected = 0;    // backward/self branches taken (polling loops)
    int threads_started = 0;   // 80:44 LoadProgramThread calls (round 7)
    // ---- round 7: end-to-end BP execution evidence ----
    int code_calls = 0;        // BP->BP call instructions executed
    int code_rets = 0;         // BP->BP ret instructions executed
    int yields_seen = 0;       // 80:5c/80:5f cooperative waits reached
    int modules_loaded = 0;    // 80:40/80:44 module loads (recorded, entry stubbed)
    int modules_called = 0;    // pseudo module handles invoked via call()
    int sentences_registered = 0;  // 81:d8 sentence-table registrations accepted
    int namespaces_registered = 0; // 80:da string namespaces registered
    int messages_seen = 0;     // 0x79 message() + b0:80 ShowMessage texts
    int native_utf8_mode = -1; // 81:00 argument observed (-1 = never called)
    // ---- round 9: cooperative threads / waits / message pump ----
    int sim_passes = 0;        // scheduler passes (each pass ~ one engine frame)
    int sim_resumes = 0;       // wait procedures resumed (80:5C / 80:5A deadline or input)
    int sim_switches = 0;      // 80:5E SwitchThread calls accepted
    int sim_preemptions = 0;   // per-thread time-slice preemptions of polling loops
    int threads_active = 0;    // threads that executed at least one instruction
    int threads_done = 0;      // threads that returned from their entry cleanly
    int sim_tick = 0;          // simulated engine clock at stop (ms)
    int msg_enqueued = 0;      // 80:48/4A/4C messages queued
    int msg_dequeued = 0;      // 80:49/4B messages delivered
    std::string observations;  // newline separated evidence: modules, file queries, tables, messages
    std::string error;
};

class BgiEngine : public IEngine {
public:
    BgiEngine();
    ~BgiEngine() override;

    const char* id() const override { return "bgi"; }
    const char* display_name() const override { return "BGI/Ethornell (BURiKO)"; }
    int probe(const GameSource& src) const override;
    bool start(const GameSource& src, std::string* err) override;
    bool step(Frame& frame, AudioChunk& audio) override;
    void input(int key, bool down) override;
    void set_pointer(int x, int y) override;

    const BgiStats& stats() const { return stats_; }
    const std::string& log_text() const { return log_; }
    const std::string& status_text() const { return status_; }
    const std::string& current_message() const { return message_; }
    const std::string& current_speaker() const { return speaker_; }
    std::string last_error() const override { return err_; }
    bool waiting_click() const { return waiting_click_; }
    bool exited() const { return exited_; }
    void set_glyph_raster(SoftGlyphRaster raster) { glyph_ = std::move(raster); glyph_is_default_ = false; }
    bool read_resource(const std::string& path, std::vector<uint8_t>& out,
                       OverlayReadProvenance* provenance = nullptr) const;
    std::string overlay_audit_text() const;

    // ---- round 5 public helpers (harness / iOS bridge optional) ----
    static const std::vector<std::string>& languages();
    bool set_language(const std::string& lang);  // sc/tc/jp/en/kr; keeps title logo in sync
    const std::string& language() const { return stats_.language; }
    const std::vector<BgiMessageRecord>& message_log() const { return message_log_; }
    std::vector<BgiHotZone> hotzones() const;
    bool start_story(const std::string& script = "riptrip_01");
    bool in_story() const;
    bool story_done() const;
    // BP (._bp) decoder + core VM: disassemble/count a real script, optionally
    // execute it on the core subset (never touches the title adapter state).
    BgiBpResult bp_inspect(const std::string& script, int budget = 20000, bool execute = true);
    // Synthetic BP core self-test; returns number of failed checks.
    static int bp_self_test(std::string* report = nullptr, int* checks_out = nullptr);
    // ---- round 12: live title._bp runtime + MPEG-1 movies ----
    std::string title_bp_summary() const;   // title._bp live VM state (bitmaps/objects/items/events)
    bool title_bp_visible() const;          // visible title is composed from title._bp's own graph
    bool title_bp_click_at(int x, int y);   // raw pointer click (returns true if an item was hit and activated)
    bool play_movie(const std::string& resource);  // start an MPEG-1 PS movie from the overlay (pl_mpeg)
    bool movie_active() const;              // a movie is currently being presented by step()
    bool movie_frame_info(int& w, int& h, int& decoded) const;

    // ---- round 6: disk saves (custom format, 3 slots), chapters, fonts ----
    bool set_save_dir(const std::string& dir);          // "" = memory-only (default)
    const std::string& save_dir() const;
    std::vector<BgiSaveSlotInfo> save_slots() const;     // probe slots 0..2 on disk (+memory)
    bool save_to_slot(int slot);                         // story only; memory + disk if dir set
    bool load_from_slot(int slot);                       // restores code from overlay, state from slot
    const std::string& chapter_list_text() const;        // comma separated chapter order
    void set_auto_chapters(bool on);                     // default true: follow main's chapter order after END
    bool has_otf_font() const { return stats_.otf_fonts_loaded > 0; }

private:
    struct Archive;
    struct Resource;
    struct Impl;
    bool load_archives(std::string* err);
    void discover_resources();
    void log_line(const std::string& line);

    std::unique_ptr<Impl> impl_;
    GameSource src_;
    std::unique_ptr<OverlaySource> overlay_;
    std::vector<std::shared_ptr<Archive>> archives_;
    std::vector<Resource> resources_;
    std::string err_, log_, status_, message_, speaker_;
    BgiStats stats_;
    SoftSurface surface_;
    SoftGlyphRaster glyph_;
    int frame_no_ = 0;
    int pointer_x_ = 0, pointer_y_ = 0;
    bool confirm_down_ = false;
    bool waiting_click_ = false;
    bool exited_ = false;
    bool glyph_is_default_ = false;  // true while glyph_ is our internal GDI/OTF raster
    std::vector<BgiMessageRecord> message_log_;
};

}  // namespace vgemu
