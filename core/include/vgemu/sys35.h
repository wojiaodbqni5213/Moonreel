// VGEmu core — AliceSoft System 3.x / System39 (AINI) engine: "sys35"
// Reimplemented in C++ from format research (ALD/DRI, System39.ain AINI, S380 scenario VM,
// VSP/PMS/QNT CG decoding). Public API is the VGEmu IEngine contract.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "vgemu/engine.h"
#include "vgemu/soft_surface.h"

namespace vgemu {

// ---------------------------------------------------------------------------
// ALD / DRI archive (System 3.x): link table + 3-byte BE offset table
// ---------------------------------------------------------------------------
struct Sys35Ald {
    struct Entry {
        int vol = 0;         // 1-based volume index
        uint32_t offset = 0; // byte offset in volume
        uint32_t data_off = 0;
        uint32_t data_size = 0;
        std::string name;
    };
    std::vector<std::string> paths;
    std::vector<std::vector<uint8_t>> vols;
    std::vector<Entry> entries;
    int nr_files = 0;
    int maxno = -1;
    std::string err;

    bool open(const std::vector<std::string>& files);
    bool exists(int no) const { return no >= 0 && no < (int)entries.size() && entries[no].vol != 0; }
    const uint8_t* data(int no, uint32_t* size = nullptr) const;
    std::vector<uint8_t> read(int no, uint32_t* size = nullptr) const;
};

// ---------------------------------------------------------------------------
// System39.ain (AINI) metadata: DLL function tables, FUNC, VARI, MSGI
// Strings are kept as raw bytes (the CN builds store UTF-8 in MSGI/VARI).
// ---------------------------------------------------------------------------
struct Sys35Ain {
    struct DllFn {
        std::string name;
        std::vector<uint32_t> argv;
    };
    struct Dll {
        std::string name;
        std::vector<DllFn> fns;
    };
    struct Fnc {
        std::string name;
        uint16_t page = 0;
        uint32_t index = 0;
    };
    std::vector<Dll> dlls;
    std::vector<Fnc> fnc;
    std::vector<std::string> vars;
    std::vector<std::string> msgs;
    bool loaded = false;
    static bool decode(const uint8_t* raw, size_t len, std::vector<uint8_t>& out);
    bool parse(const uint8_t* raw, size_t len, std::string* err = nullptr);
    bool parse_file(const std::string& path, std::string* err = nullptr);
};

// ---------------------------------------------------------------------------
// Decoded CG image (System 3.x)
// ---------------------------------------------------------------------------
struct Sys35Cg {
    enum Kind { None, Indexed, RGB565, RGB24 } kind = None;
    int x = 0, y = 0, w = 0, h = 0;
    std::vector<uint8_t> pic;       // Indexed: 1B/px; RGB565: 2B/px; RGB24: 3B/px
    std::vector<uint8_t> alpha;     // optional w*h
    std::vector<uint32_t> pal;      // 256 entries RGB (only for Indexed)
    int vsp_bank = 0;
    int fmt = 0;  // 1=VSP 2=PMS8 3=PMS16 4=BMP8 5=RGB/bi-level
    int pms_bank = 0;
    bool has_alpha() const { return !alpha.empty(); }
};

// Decode a System 3.x CG blob (QNT/PMS8/PMS16/BMP/JPEG/VSP/PNG/JPEG/WebP)
bool sys35_decode_cg(const uint8_t* data, size_t size, Sys35Cg& out);

// ---------------------------------------------------------------------------
// Diagnostics snapshot (harness / logs)
// ---------------------------------------------------------------------------
struct Sys35Stats {
    std::string variant;      // "s39" (System39 ALD+AINI) | "dat" (System 3.0 .DAT)
    int sco_pages = 0;
    int cg_entries = 0;
    int wav_entries = 0;
    int bgm_entries = 0;
    int data_entries = 0;
    int ain_vars = 0, ain_msgs = 0, ain_dlls = 0, ain_fnc = 0;
    long long cmds = 0;
    long long texts = 0;
    long long cg_loads = 0, cg_fail = 0;
    long long unknown = 0;
    long long waits = 0;
    int page = -1;
    int index = 0;
    int width = 0, height = 0;
    std::string last_text;
    std::string last_cmd;
    int last_cg_w = 0, last_cg_h = 0;
};

// ---------------------------------------------------------------------------
// Engine
// ---------------------------------------------------------------------------
class Sys35Engine : public IEngine {
public:
    Sys35Engine();
    ~Sys35Engine() override;

    const char* id() const override { return "sys35"; }
    const char* display_name() const override { return "AliceSoft System35/39"; }
    int probe(const GameSource& src) const override;
    bool start(const GameSource& src, std::string* err) override;
    bool step(Frame& frame, AudioChunk& audio) override;
    void input(int key, bool down) override;
    void set_pointer(int x, int y) override;
    std::string last_error() const override { return error_; }

    // Glyph rasterizer (platform provided). Empty -> built-in bitmap/optional conversion.
    void set_glyph_raster(SoftGlyphRaster r) { glyph_raster_ = std::move(r); }
    // Harness: execute at most max_cmds VM commands per step; 0 = run until a wait/input (default 60000).
    void set_cmd_budget(int n) { cmd_budget_ = n; }
    // Harness: auto-advance waits/text (like holding click) when true.
    void set_auto_click(bool v);

    // --- diagnostics / harness hooks ---
    int cur_page() const { return sl_page_; }
    int cur_index() const { return sl_index_; }
    bool exited() const { return quit_; }
    bool restarted() const { return restart_; }
    long long exec_count() const { return exec_count_; }
    const std::string& log() const { return logbuf_; }
    void set_log_enabled(bool v) { log_enabled_ = v; }
    const std::string& title() const { return title_; }
    const Sys35Stats& stats() const { return st_; }
    // Low level test helpers
    bool load_resources(const std::string& dir, std::string* err);
    void run_slice(int max_cmds);
    // Dump current world as RGBA (same as step output); returns false if no world yet.
    bool snapshot_rgba(std::vector<uint8_t>& rgba, int* w, int* h) const;
    // Supply text for the System3 Y27 input dialog (consumed by the next dialog; UTF-8).
    void set_text_input(const std::string& s);
    // Self-test hooks (evidence): exercise S3 fade/cursor/dialog/verb-obj/save-load round trip on the live VM.
    std::string s3_selftest(const std::string& which);
    // FM synth self-test hooks (ymfm YM2608 + original MML adapter; see sys35_fm.h):
    // "fmrender" renders the built-in MML demo and reports stats; "fmplay" also feeds it to the
    // live Sys35Audio mixer as BGM (id 777).
    std::string fm_selftest(const std::string& which);
    // Audio diagnostics (mixer stats as "key=value" lines).
    std::string audio_stats_text() const;
    std::string sact_stats_text() const;
    // External config (vgemu_config.json / VGEMU_TEXT_ENCODING / VGEMU_FONT_FILE) diagnostics.
    std::string config_stats_text() const;
    // Resolved external font path / family name (for platform glyph rasters that choose to honour
    // the per-game font_file setting; empty when not configured). Game-internal assets remain default.
    std::string config_font_path() const;
    std::string config_font_family() const;
    // Debug: force-run the VM ignoring wait states for N commands.
    void debug_text_stub() {}
    // Last executed S380 commands ("page:idx:c0" separated by spaces).
    std::string debug_history(int n) const;

public:
    struct Impl;  // internal runtime state (see sys35_impl.h)
private:
    std::unique_ptr<Impl> impl_;
    // flattened engine-facing state
    int sl_page_ = -1;
    int sl_index_ = 0;
    long long exec_count_ = 0;
    bool quit_ = false;
    bool restart_ = false;
    bool started_ = false;
    std::string error_, logbuf_, title_;
    bool log_enabled_ = false;
    Sys35Stats st_;
    SoftGlyphRaster glyph_raster_;
    int cmd_budget_ = 60000;
    bool auto_click_ = false;
    std::string root_;
};

}  // namespace vgemu
