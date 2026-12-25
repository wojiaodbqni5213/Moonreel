// Moonreel core — Moonstone engine adapter (DATA$TOP archives).
//
// Sample found in R10: D:/那一天，去往何方 (doko_iku.exe string "MoonStone2_MtsFrame").
// Clean-room C++17 from retail-data analysis (tools in G:/VGEmuTmp/r10/R10-11/tools):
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
//   Shift-JIS (doko_iku_cn.pak overlay: GBK/CP936) Moonstone DSL scripts (*LABEL,
//   #CMD=args, $var, bare lines = narration/dialogue).
// Implemented: probe (magic), index parse, classification, signature verification,
// script .txt text harvest (lines/chars), info page. NOT implemented: script VM
// execution, *011/*012/*010/*1--/*000 custom image/script blobs, title CG rendering,
// .mts (never observed on disk or in any archive) -> PARTIAL, no overclaim.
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
    std::string last_error() const override;
    const MoonstoneStats& stats() const;
    const std::string& log_text() const;
    void set_glyph_raster(SoftGlyphRaster raster);

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

}  // namespace vgemu
