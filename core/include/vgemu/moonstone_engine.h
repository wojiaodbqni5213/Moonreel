// Moonreel core — Moonstone engine adapter (DATA$TOP archives + script DSL VM).
//
// Sample: D:/那一天，去往何方 (doko_iku.exe string "MoonStone2_MtsFrame").
// Clean-room C++17 from retail-data analysis (tools in G:/VGEmuTmp/r10/R10-11/tools
// and G:/VGEmuTmp/r11/R11-12/work).
//
//   DATA$TOP (all of data.pak / bgm.pak / voice.pak / updata.pak / doko_iku_cn.pak):
//     +0x00 char[8]  "DATA$TOP"
//     +0x08..0x37    zero padding
//     +0x38 u64      n_plus_1 ; record count N = n_plus_1 - 1
//     +0x40 records[N], 0x40 bytes each:
//        +0x00 char[0x30] name (NUL padded, CP932, may contain '\' sub-dirs)
//        +0x30 u32 offset (relative to data_base == offset2)
//        +0x34 u32 offset2
//        +0x38 u32 size
//        +0x3c u32 zero
//     data_base = 0x40 + N*0x40 ; members are stored back-to-back at data_base+offset.
//   Members: PNG (89 50 4E 47) / OggS / RIFF pass through; the .txt members are plain
//   Shift-JIS (doko_iku_cn.pak overlay: GBK/CP936) Moonstone DSL scripts.
//
// R10 delivered: probe, index parse, classification, signature verification, .txt
// line harvest, info page.
//
// R11 (this revision) adds:
//   * Script DSL parser + VM (Moonstone "MtsFrame" script language, plaintext .txt):
//       *LABEL  label definition (6,089 labels across 504 scripts, globally unique)
//       #CMD[= ]args  engine command (GOTO / RETURN / IF .. ENDIF / NEXT / KEY_WAIT /
//                     RANDOM / SELECT_PARAM* / MENU_GO / SELECT_GO / SCRIPT_LOAD /
//                     SCREEN / LOADPNG / PNGLOAD / VOICE / EXIT / ...)
//       $var=expr     integer variable assignment (+ - * / % and parentheses)
//       【name】       speaker line; 「...」/narration lines = text; trailing '＠' kept
//       ％...          scenario-writer note (not displayed)
//       /... //...     disabled / comment lines
//       GOTO label     bare GOTO (also accepted with '#')
//     IF forms observed: $v=N  $v!N  $v>N  $v>$v  $v<$v (no ELSE/ELSEIF in data).
//     GOTO to a label in the same script = jump; to another script mid-script = call
//     (return address pushed); GOTO in tail position (only labels/notes/EOF after) =
//     tail jump (scenario chain 0001 -> 0108_01 -> 0108_02 ...); end of script = implicit
//     RETURN.  #SCRIPT_LOAD path[,slot] only registers resource scripts (the two
//     no-slot SCRIPT_LOADs in first.txt sit after an unconditional GOTO).
//     #SCENARIO_LOAD2 = computed jump to the default scenario label 0001.
//     #MENU_GO / #SELECT_GO block the VM (wait=2) until vm_choose(id) sets $10=id.
//     #NEXT / #KEY_WAIT block the VM (wait=1, a text page); vm_advance() resumes.
//   * PNG pass-through + composition: data.pak PNGs are decoded with core png_decode
//     (title.png, title_sel0/1.png from VM #SCREEN/#LOADPNG, pic\bg\*.png from
//     "#bg_NN..." symbols, pic\evt\*.png from event-CG symbols e.g. "#ao_01b").
//     Title frame = title.png + VM-loaded title_sel PNG alpha overlay.
//     Story frame = current bg/CG PNG + text box + speaker + page text.
//   * Save / load: VM state (current script, pc, call stack, vars, wait state, menu,
//     page text, current pictures) serialised to a byte blob; in-memory round-trip and
//     slot files via GameStore (set_save_dir) under prefix "moonstone".
//   * .mts: never observed on disk or inside any archive (re-checked R11) -> NOT
//     claimed, stats.mts_files stays 0.
//   Engine-command coverage is honest: commands that only drive rendering/audio/wait
//   in the original engine are recorded (counted, "no-op"), listed in stats.unknown_cmds
//   only when never seen in the vocabulary analysis.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "vgemu/engine.h"
#include "vgemu/soft_surface.h"

namespace vgemu {

struct MoonstoneArchiveStat {
    std::string file;
    uint64_t size = 0;
    uint64_t count_field = 0;
    int records = 0;
    int png = 0, txt = 0, ogg = 0, wav = 0, pre = 0, exe = 0, other = 0;
    int sig_ok = 0;
    int bad_offsets = 0;
    uint64_t text_lines = 0, text_chars = 0;
    bool contiguous = false;
};

struct MoonstoneMenuEntry {
    int id = 0;
    int x = 0, y = 0, w = 0, h = 0;
    std::string label;
};

struct MoonstoneVmStats {
    int scripts_indexed = 0;
    int labels_indexed = 0;
    int steps = 0;          // instructions executed across all runs
    int instructions = 0;   // same as steps (alias, clearer in reports)
    int pages = 0;          // #NEXT / #KEY_WAIT text pages reached
    uint64_t page_chars = 0;
    int branches = 0, branches_taken = 0, branches_skipped = 0;
    int gotos = 0, tail_gotos = 0, calls = 0, returns = 0;
    int vars_assigned = 0;
    int menus = 0;
    int commands = 0;
    int engine_noops = 0;       // recognised engine commands w/o VM effect
    int unknown_cmds = 0;       // names outside the analysed vocabulary
    int distinct_cmds = 0;
    int wait_next = 0, wait_menu = 0;
    int blocks = 0;
    int text_lines = 0, notes = 0, speaker_lines = 0;
    int bg_resolved = 0, bg_missing = 0, evt_resolved = 0, evt_missing = 0;
    int bst_refs = 0, named_symbols = 0;
    int errors = 0;
    int max_depth = 0;
    int step_limit_hits = 0;
    int done = 0;               // 1 = script ended (wait=3)
    std::string last_error;
};

struct MoonstoneStats {
    int probe_score = 0;
    std::string found_file;
    std::string note;
    int archives_opened = 0;
    int records = 0;
    int png = 0, txt = 0, ogg = 0, wav = 0, other = 0;
    int sig_verified = 0;
    int script_files = 0;
    uint64_t script_lines = 0, script_chars = 0;
    int overlay_files = 0;
    uint64_t overlay_lines = 0, overlay_chars = 0;
    int title_lines = 0;
    std::vector<MoonstoneArchiveStat> arcs;
    std::vector<std::string> sample_names;
    std::vector<std::string> sample_lines;   // narration lines harvested from txt\0001.txt etc.
    // --- R11 additions ---
    MoonstoneVmStats vm;
    int png_passthrough_ok = 0;   // PNG members with valid signature (all classified .png)
    int png_decoded = 0;          // successful png_decode() calls on archive members
    int png_decode_failed = 0;
    bool title_ok = false;
    int title_w = 0, title_h = 0;
    bool title_overlay_ok = false;
    int title_overlay_w = 0, title_overlay_h = 0;
    int title_overlay_px = 0;     // pixels with alpha>0 in overlay
    bool cg_ok = false;
    int cg_w = 0, cg_h = 0;
    bool bg_ok = false;
    int bg_w = 0, bg_h = 0;
    int evt_png_members = 0, bg_png_members = 0, thum_png_members = 0, bst_png_members = 0, chip_png_members = 0;
    int mts_files = 0;            // .mts members/files observed (0: none exist)
    std::string title_png_name, cg_png_name, bg_png_name, win_png_name;
    std::string vm_status;
    int save_roundtrips = 0;
    // --- R12 additions: bst busts / Ogg-WAV audio / presentation effects ---
    int bst_refs = 0;             // bst symbols executed by the VM (ＢＳＴ_… / 基本素体…)
    int bst_resolved = 0;         // refs mapped to a real pic\bst\*.png member
    int bst_missing = 0;
    int bst_decoded = 0, bst_failed = 0;
    int bst_w = 0, bst_h = 0;
    int bst_anchor = 0;           // -1 left, 0 center, 1 right (from _left/_center/_right suffix)
    std::string bst_last_symbol, bst_last_member;
    int bgm_decoded = 0, bgm_failed = 0, bgm_rate = 0, bgm_channels = 0;
    long long bgm_frames = 0; int bgm_peak = 0;
    int se_decoded = 0, se_failed = 0, se_peak = 0; long long se_frames = 0;
    int audio_steps = 0;
    std::string bgm_member, se_member;
    int fx_commands = 0;          // effect commands seen by the VM (fade/shake/flash/wait/mask/...)
    int fx_active = 0;            // effects currently animating on the story frame
    int fx_rendered_frames = 0;
    std::string fx_last;
    std::vector<std::string> fx_seen;
};

class MoonstoneEngine : public IEngine {
public:
    MoonstoneEngine();
    ~MoonstoneEngine() override;
    const char* id() const override { return "moonstone"; }
    const char* display_name() const override { return "Moonstone (DATA$TOP)"; }
    int probe(const GameSource& src) const override;
    bool start(const GameSource& src, std::string* err) override;
    bool step(Frame& frame, AudioChunk& audio) override;
    void input(int key, bool down) override;
    void set_pointer(int x, int y) override;
    std::string last_error() const override;
    const MoonstoneStats& stats() const;
    const std::string& log_text() const;
    void set_glyph_raster(SoftGlyphRaster raster);

    // 0 = title (title.png + title_sel overlay), 1 = story page (VM), 2 = info page
    int phase() const;

    // --- R11: script VM -----------------------------------------------------
    // Reset VM state and jump to a label (default "TITLE_START" in first.txt).
    bool vm_start(const std::string& label = "TITLE_START");
    bool vm_goto_label(const std::string& label);
    // Run until the next blocking point. wait(): 0 runnable, 1 text page (#NEXT), 2 menu, 3 ended.
    bool vm_run(int max_steps = 400000);
    bool vm_advance();                 // leave a text-page wait and run to the next wait
    bool vm_choose(int id);            // answer a MENU_GO / SELECT_GO wait with choice id
    bool vm_menu_active() const;
    const std::vector<MoonstoneMenuEntry>& vm_menu() const;
    const std::string& vm_text() const;
    const std::string& vm_speaker() const;
    const std::string& vm_script() const;   // current script resource name
    int vm_pc() const;
    int vm_wait() const;
    int vm_var(const std::string& name) const;
    void vm_set_var(const std::string& name, int value);
    std::string vm_last_command() const;
    // Run a scenario label in isolation (for tests); stops after max_pages pages or done.
    int debug_run_label(const std::string& label, int max_pages);
    // Decode a PNG member from the archives (overlay first) and report its size.
    bool debug_decode_png(const std::string& member, int& w, int& h);
    bool debug_raw_member(const std::string& member, std::vector<uint8_t>& out) const;
    bool debug_has_member(const std::string& member) const;
    int debug_member_count() const;
    std::string debug_member_name(int index) const;
    // --- R11: save / load ---------------------------------------------------
    bool vm_save_state(std::vector<uint8_t>& out) const;
    bool vm_load_state(const std::vector<uint8_t>& in);
    void set_save_dir(const std::string& dir);
    bool save_to_slot(int slot);
    bool load_from_slot(int slot);
    bool has_slot(int slot) const;
    // --- R12: bst busts / audio / effects ----------------------------------
    const std::vector<std::string>& debug_bst_names() const;            // pic\bst\*.png members
    bool debug_decode_bst(const std::string& member, int& w, int& h);   // decode a bst PNG (also sets current bust)
    void debug_set_bust_pose(int anchor, float zoom, bool mirror);      // pos/zoom/mirror for composition
    bool debug_play_audio(const std::string& member, bool as_bgm);      // Ogg/WAV member -> PCM (loops in step()); false=unsupported
    void debug_trigger_fx(const std::string& name);                     // fade/shake/flash/wait/mask for tests
    int debug_audio_steps() const;

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

}  // namespace vgemu
