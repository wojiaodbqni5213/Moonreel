// Moonreel core — TanukiSoft TArc1.10 engine adapter (少女波子汽水 / 幼女汽水汉化版).
//
// Clean-room C++17 implementation from format facts:
//   * GARbro ArcTAC.cs (MIT, Copyright (C) 2017 morkt) — TArc1.00/1.10 index
//     layout, Blowfish-ECB index/entry encryption (little-endian word blocks),
//     per-entry key "<decimal hash>_tlib_secure_" (verified against retail data);
//   * GARbro ImageAF.cs (MIT) — AMAP bitmap facts (not decoded here);
//   * standard Blowfish (Bruce Schneier's public specification; P/S pi constants
//     reused from VGEmu's own cs2_format.cpp).
// Read-only: opens *.tac with streaming wide-char FILE*, never writes to the
// game directory. Entry names are hashed (tanuki.lst unavailable), so resources
// are addressed by hash and classified by decrypted magic.
//
// Supported: TArc index + per-entry decrypt, PNG/JPEG images, WAV (RIFF PCM)
// BGM/SE, Ogg Vorbis voice, zlib-packed CP932 text entries.
// Title: largest decoded image as backdrop + real extracted text lines.
// Engine script VM (bytecode), input flow and saves are NOT implemented.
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

struct TanukiStats {
    std::string encoding;
    int archives = 0;
    int entries = 0;
    int packed = 0;
    int unpacked = 0;
    int kind_png = 0, kind_jpeg = 0, kind_amap = 0, kind_ogg = 0, kind_wav = 0, kind_text = 0, kind_other = 0;
    int png_decoded = 0, jpeg_decoded = 0, decode_failed = 0;
    int text_entries = 0, text_lines = 0, text_chars = 0;
    int bg_w = 0, bg_h = 0;
    std::string bg_hash;
    int wav_rate = 0, wav_channels = 0, wav_samples = 0, wav_peak = 0;
    std::string wav_hash;
    int voice_ogg_decoded = 0, voice_frames = 0, voice_peak = 0;
    int audio_steps = 0, frames = 0;
    std::string title;
};

class TanukiEngine : public IEngine {
public:
    TanukiEngine();
    ~TanukiEngine() override;

    const char* id() const override { return "tanuki"; }
    const char* display_name() const override { return "TanukiSoft TArc1.10"; }
    int probe(const GameSource& src) const override;
    bool start(const GameSource& src, std::string* err) override;
    bool step(Frame& frame, AudioChunk& audio) override;
    void input(int key, bool down) override;
    void set_pointer(int x, int y) override;
    std::string last_error() const override;
    void set_glyph_raster(SoftGlyphRaster raster);

    const TanukiStats& stats() const;
    const std::string& log_text() const;
    const std::vector<std::string>& text_lines() const;
    int phase() const;
    bool exited() const;
    // Inspection helpers.
    bool debug_read_raw(const std::string& archive_name, uint64_t hash, std::vector<uint8_t>& out, std::string* kind = nullptr);
    std::string debug_index_report() const;

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

}  // namespace vgemu
