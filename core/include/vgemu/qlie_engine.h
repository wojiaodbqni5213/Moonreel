// VGEmu core — QLIE engine adapter (R9 E-01).
//
// Targets the Navel / Will "QLIE" (ImoScripter / ImoAVG) titles whose data lives in
// GameData/data*.pack (FilePackVer3.0 / 3.1):
//   月に寄りそう乙女の作法 (近月1), 月に寄りそう乙女の作法2.1 / 2.2 (近月2.1/2.2),
//   乙女理論とその後の周辺 (少女1), 乙女理論とその周辺 -Ecole de Paris- (少女2),
//   SPIRAL!!  — 7 works in total.
//
// Format facts / ported logic (all MIT, notices retained):
//   - GARbro ArcFormats/Qlie/{ArcQLIE,Encryption,QlieMersenneTwister}.cs
//     (https://github.com/morkt/GARbro), MIT, Copyright (c) 2015-2017 morkt.
//     FilePackVer3.0/3.1 trailer, arc-key hash (PAddW hash), name XOR ciphers,
//     V3 Mersenne-Twister entry cipher, V3.1 table cipher, 1PC Huffman decompressor.
//   - chinatsu1124/galgame-renpy-port scripts/qlie/qlie_unpack_v3.py,
//     MIT, Copyright (c) chinatsu1124 contributors: 3.0 flow (RawName = decrypted
//     name bytes, pack_keyfile becomes the key file for later entries) and the
//     "last \x05TIcon payload in the exe" game-key heuristic.
// The implementation below is an original C++17 re-implementation; no third-party
// source file is copied verbatim. Archive data is only read, never written.
//
// Honest scope: full pack reader (index/decrypt/1PC) + ImoScript text decoder and a
// scenario *text track* player (linear dialogue reader, voice Ogg decode), plus a
// title adapter that renders the declarative script/title/layout*.s layout from the
// real ABMP (.b) / PNG assets. The ImoScript command VM itself is not executed.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "vgemu/audio.h"
#include "vgemu/engine.h"
#include "vgemu/game_config.h"
#include "vgemu/soft_surface.h"

namespace vgemu {

// ---------------------------------------------------------------- low level crypto
// QLIE PAddW/PAddD/PAddB/PSllD helpers are packed-lane (MMX-like) 64-bit ops.
uint64_t qlie_paddw(uint64_t a, uint64_t b);
uint64_t qlie_paddd(uint64_t a, uint64_t b);
uint64_t qlie_paddb(uint64_t a, uint64_t b);
uint64_t qlie_pslld(uint64_t a, int n);
uint64_t qlie_psrld(uint64_t a, int n);

// Arc-key hash from the 0x100-byte key block at file_end-0x41C (V3.0 / V3.1 variants).
uint32_t qlie_hash_v3(const uint8_t* data, size_t size);
uint32_t qlie_hash_v31(const uint8_t* data, size_t size);
// Modified 64-word Mersenne Twister used by the V3.0 entry cipher.
struct QlieMt {
    uint32_t mt[64];
    int mti = 64;
    explicit QlieMt(uint32_t seed);
    void xor_state(const uint8_t* data, size_t size);
    uint32_t rand();
    uint64_t rand64();
};

// 1PC ("1PC\xff") Huffman stream decompressor. Returns false when the signature or
// the decoded length does not match.
bool qlie_decompress_1pc(const uint8_t* data, size_t size, std::vector<uint8_t>& out);

// Entry ciphers (in-place on a mutable copy). `rawname` is the decrypted raw name
// bytes (CP932 for 3.0, UTF-16LE for 3.1; the 3.0 cipher hashes those bytes).
void qlie_decrypt_v2_entry(uint8_t* data, size_t size, uint32_t arc_key);
void qlie_decrypt_v3_entry(uint8_t* data, size_t size, const uint8_t* rawname, size_t rawname_len,
                           uint32_t arc_key, const std::vector<uint8_t>* keyfile,
                           const std::vector<uint8_t>* gamekey);
void qlie_decrypt_v31_entry(uint8_t* data, size_t size, const uint16_t* name16, size_t name_len, int32_t method,
                            uint32_t arc_key, const std::vector<uint8_t>* keyfile);
// Name ciphers: return the decrypted raw bytes.
std::vector<uint8_t> qlie_decrypt_name_v2(const uint8_t* raw, size_t len, uint32_t name_key);
std::vector<uint8_t> qlie_decrypt_name_v31(const uint8_t* raw, size_t len, uint32_t name_key);

// ---------------------------------------------------------------- archive layer
struct QliePackEntry {
    std::string name;              // normalized name ('/' separators, UTF-8)
    uint64_t offset = 0;
    uint32_t size = 0;             // stored size
    uint32_t unpacked = 0;
    bool packed = false;           // stored stream is 1PC compressed
    int32_t method = 0;            // EncryptionMethod
    uint32_t hash = 0;             // index hash field
    std::vector<uint8_t> rawname;  // decrypted raw name bytes (3.0 cipher input: CP932 bytes)
    std::vector<uint16_t> name16;  // decrypted UTF-16LE name code units (3.1 cipher input)
};

class QliePack {
public:
    QliePack();
    ~QliePack();
    QliePack(const QliePack&) = delete;
    QliePack& operator=(const QliePack&) = delete;

    // `keyfile` / `gamekey` may be null. Only the trailer + index are read here.
    bool open(const std::string& path, const std::vector<uint8_t>* keyfile,
              const std::vector<uint8_t>* gamekey, std::string* err = nullptr);
    void close();
    bool is_open() const;
    int major() const;
    int minor() const;
    uint32_t arc_key() const;
    const std::string& path() const;
    const std::vector<QliePackEntry>& entries() const;
    // Reads + decrypts + (if needed) 1PC-decompresses one entry.
    bool read_entry(size_t index, std::vector<uint8_t>& out, std::string* err = nullptr) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Game-key heuristic (galgame-renpy-port MIT): the last "\x05TIcon" payload inside an
// exe: 256 bytes at marker+6. Returns false when the marker is absent.
bool qlie_find_game_key(const uint8_t* exe, size_t size, std::vector<uint8_t>& key);

// Layered VFS over GameData/*.pack (highest numeric pack overrides lower ones).
class QlieVfs {
public:
    QlieVfs();
    ~QlieVfs();
    bool open(const std::string& game_root, std::string* err = nullptr);
    void close();
    bool is_open() const;
    const std::string& root() const;
    const std::string& game_key_source() const;
    int pack_count() const;
    int entry_count() const;
    const std::vector<QliePackEntry>& pack_entries(int pack) const;
    const std::string& pack_path(int pack) const;
    int pack_major(int pack) const, pack_minor(int pack) const;
    // Normalizes '\\x5c' -> '/', ASCII lower-case.
    static std::string normalize(const std::string& name);
    // Case-insensitive lookup. Returns false when absent.
    bool find(const std::string& name, int* pack_index = nullptr, size_t* entry_index = nullptr) const;
    bool exists(const std::string& name) const;
    bool read(const std::string& name, std::vector<uint8_t>& out, std::string* err = nullptr) const;
    // Lists every distinct logical name (normalized), optionally filtered by suffix.
    std::vector<std::string> names() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ---------------------------------------------------------------- script layer
struct QlieDialogue {
    std::string file;      // logical scenario file name
    std::string speaker;   // 【name】 line (UTF-8), may be empty
    std::string text;      // dialogue text (UTF-8, [n] -> newline, ruby stripped to base)
    std::string voice;     // voice id from the preceding full-width % line (e.g. "v_sta0001")
    int line_no = 0;
};

// Decodes an ImoScript (.s) file to UTF-8 using per-game config strict decoding first
// (BOM / configured encoding / strict auto-detect) and a lax fallback for unconfigured
// titles. `enc_name` receives the encoding label that succeeded.
bool qlie_decode_script(const VgemuConfig& cfg, const uint8_t* raw, size_t size, std::string& out_utf8,
                        std::string* enc_name = nullptr);

// Extracts dialogue lines from one decoded ImoScript text.
void qlie_parse_dialogues(const std::string& file, const std::string& text,
                          std::vector<QlieDialogue>& out, int* voice_lines = nullptr);

// ---------------------------------------------------------------- title adapter
struct QlieTitleObject {
    std::string name;       // object name (\scp,NAME)
    std::string load;       // \l,"file.b"
    std::vector<std::pair<int, std::string>> list_images;  // \li,index,"Name"
    int x = 0, y = 0, z = 0;
    bool has_pos = false;
    std::string handler;    // \us,"@@!Start"
};
// Parses a declarative layout script (\scp / \l / \li / \p / \us). Returns objects in
// creation order. \li lines without an index argument are ignored.
std::vector<QlieTitleObject> qlie_parse_title_layout(const std::string& text);

// One leaf image found inside an ABMP (.b) container.
struct QlieAbmpImage {
    std::string name;
    int type = 0;            // 0 bmp / 1 jpg / 2,3 png / 5 argb ...
    std::vector<uint8_t> data;  // payload (may itself be a nested "abmp" container)
};
// Walks an ABMP container (abmp10..12, abimage10/abdata wrapper). Non-recursive:
// nested "abmp" payloads are returned as images whose data starts with "abmp".
bool qlie_abmp_parse(const uint8_t* data, size_t size, std::vector<QlieAbmpImage>& out);

// ---------------------------------------------------------------- stats / engine
struct QlieStats {
    std::string caption;
    int width = 1280, height = 720;
    int packs = 0;
    int entries = 0;
    int entry_packed = 0, entry_encrypted = 0, entry_plain = 0;
    std::string game_key;         // "exe-icon" | "none"
    int keyfile_bytes = 0;
    int script_files = 0, script_ok = 0, script_fail = 0;
    int enc_cfg = 0, enc_cp932 = 0, enc_utf16 = 0, enc_utf8 = 0, enc_gbk = 0, enc_other = 0;
    int dialogues = 0, voices_linked = 0;
    int title_objects = 0, title_images_decoded = 0, title_images_failed = 0;
    std::string title_layout, title_background;
    int frame_w = 0, frame_h = 0;
    int frames = 0, advances = 0, clicks = 0;
    int voice_plays = 0, voice_fail = 0, audio_samples = 0, audio_peak = 0, audio_clipped = 0;
    int saves = 0, loads = 0;
    bool cfg_loaded = false, cfg_has_encoding = false, cfg_has_font = false;
    std::string cfg_error, font_path;
};

class QlieEngine : public IEngine {
public:
    QlieEngine();
    ~QlieEngine() override;

    const char* id() const override { return "qlie"; }
    const char* display_name() const override { return "QLIE (Warmth/Ko-Ta)"; }
    int probe(const GameSource& src) const override;
    bool start(const GameSource& src, std::string* err) override;
    bool step(Frame& frame, AudioChunk& audio) override;
    void input(int action, bool down) override;
    void set_pointer(int x, int y) override;
    std::string last_error() const override;

    void set_glyph_raster(SoftGlyphRaster raster);
    void set_auto_click(bool v);
    void set_skip_title(bool v);
    const QlieStats& stats() const;
    const std::string& log_text() const;
    const VgemuConfig& config() const;
    size_t dialogue_count() const;
    const QlieDialogue* dialogue_at(size_t i) const;
    const QlieDialogue* current_dialogue() const;
    int current_index() const;
    bool in_title() const;
    bool finished() const;
    // VGEMU_SAVEDIR slot saves ("VGQL1" own format; never writes into the game dir).
    bool save_slot(int slot, std::string* err = nullptr);
    bool load_slot(int slot, std::string* err = nullptr);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace vgemu
