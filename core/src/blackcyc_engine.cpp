// Moonreel core — Black Cyc engine adapter (implementation).
// Clean-room C++17; container facts from game data + GARbro MIT docs
// (ArcGPK.cs / ArcVPK.cs / ImageDWQ.cs, Copyright (C) 2015-2017 morkt).
#include "vgemu/blackcyc_engine.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <sstream>

#include "vgemu/audio.h"
#include "vgemu/audio_codecs.h"
#include "vgemu/fsutil.h"
#include "vgemu/game_store.h"
#include "vgemu/jpeg.h"
#include "vgemu/png.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace vgemu {
namespace {

constexpr int kScreenW = 1280;
constexpr int kScreenH = 720;

uint32_t rd32le(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
int32_t rdi32le(const uint8_t* p) { return (int32_t)rd32le(p); }
int seek64b(FILE* f, int64_t off) {
#ifdef _WIN32
    return _fseeki64(f, off, SEEK_SET);
#else
    return fseeko(f, (off_t)off, SEEK_SET);
#endif
}
bool str_ends_with(const std::string& s, const char* suf) {
    size_t n = strlen(suf);
    return s.size() >= n && s.compare(s.size() - n, n, suf) == 0;
}

std::string lower_ascii(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}
std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}
// CP932 -> UTF-8 (Win32); ASCII-safe fallback elsewhere.
std::string cp932_to_utf8(const uint8_t* data, size_t size) {
#ifdef _WIN32
    if (size == 0) return {};
    int wn = MultiByteToWideChar(932, 0, (const char*)data, (int)size, nullptr, 0);
    if (wn <= 0) return std::string((const char*)data, size);
    std::wstring w((size_t)wn, L'\0');
    MultiByteToWideChar(932, 0, (const char*)data, (int)size, &w[0], wn);
    int un = WideCharToMultiByte(CP_UTF8, 0, w.data(), wn, nullptr, 0, nullptr, nullptr);
    if (un <= 0) return std::string((const char*)data, size);
    std::string out((size_t)un, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), wn, &out[0], un, nullptr, nullptr);
    return out;
#else
    return std::string((const char*)data, size);
#endif
}

struct GtbIndex {
    std::vector<std::string> names;
    std::vector<uint32_t> data_offsets;
};

// GTB: i32 count; i32 name_off[count]; u32 data_off[count]; names at 8+count*8-4.
bool parse_gtb(const std::vector<uint8_t>& b, GtbIndex& out, std::string* err = nullptr) {
    if (b.size() < 12) { if (err) *err = "gtb too small"; return false; }
    int32_t count = rdi32le(b.data());
    if (count <= 0 || count > 200000) { if (err) *err = "gtb bad count"; return false; }
    size_t name_ofs_end = 4 + (size_t)count * 4;
    size_t data_ofs_end = 4 + (size_t)count * 8;
    if (data_ofs_end > b.size()) { if (err) *err = "gtb truncated table"; return false; }
    int64_t name_base = (int64_t)data_ofs_end;
    if (name_base < 0) name_base = 0;
    for (int i = 0; i < count; ++i) {
        int32_t no = rdi32le(b.data() + 4 + (size_t)i * 4);
        int64_t p = name_base + no;
        if (p < 0 || p >= (int64_t)b.size()) { if (err) *err = "gtb bad name offset"; return false; }
        size_t e = (size_t)p;
        while (e < b.size() && b[e] != 0 && e - (size_t)p < 128) ++e;
        out.names.push_back(std::string((const char*)b.data() + p, e - (size_t)p));
        out.data_offsets.push_back(rd32le(b.data() + 4 + (size_t)count * 4 + (size_t)i * 4));
    }
    (void)name_ofs_end;
    return true;
}

// DWQ wrapper: 0x40-byte header; ASCII "PACKTYPE=<n>[A]" at 0x30.
bool decode_dwq_payload(const uint8_t* data, size_t size, Image& img, int* pack_type = nullptr,
                        std::string* err = nullptr) {
    if (!data || size < 0x40) { if (err) *err = "dwq too small"; return false; }
    // direct PNG/JPEG/BMP?
    if (size > 8 && data[0] == 0x89 && data[1] == 'P') {
        std::string e;
        if (png_decode(data, size, img, &e)) { if (pack_type) *pack_type = 8; return true; }
        if (err) *err = e.empty() ? "png decode failed" : e;
        return false;
    }
    char hdr[17];
    memcpy(hdr, data + 0x30, 16);
    hdr[16] = 0;
    std::string hs(hdr);
    if (hs.rfind("PACKTYPE=", 0) != 0) { if (err) *err = "dwq bad signature: " + hs; return false; }
    int type = atoi(hs.c_str() + 9);
    bool atype = hs.find('A') != std::string::npos;
    if (pack_type) *pack_type = type;
    const uint8_t* payload = data + 0x40;
    size_t psz = size - 0x40;
    if (type == 8 || type == 5) {
        if (atype && type == 5) {
            uint32_t packed = rd32le(data + 0x20);
            if (packed > 0 && packed <= psz) psz = packed;
        }
        std::string e;
        bool ok = (type == 8) ? png_decode(payload, psz, img, &e) : jpeg_decode(payload, psz, img, &e);
        if (!ok && err) *err = (type == 8 ? "png: " : "jpeg: ") + e;
        return ok;
    }
    if (type == 0 || type == 2 || type == 1 || type == 3) {
        // BMP / masked variants: decode uncompressed 24/32bpp BMP from the payload.
        if (psz < 54) { if (err) *err = "bmp too small"; return false; }
        uint32_t off = rd32le(payload + 10);
        int32_t w = rdi32le(payload + 18);
        int32_t h = rdi32le(payload + 22);
        uint16_t bpp = (uint16_t)(payload[28] | (payload[29] << 8));
        if (w <= 0 || h == 0 || (bpp != 24 && bpp != 32) || abs(w) > 8192 || abs(h) > 8192) {
            if (err) *err = "unsupported bmp/compressed dwq type=" + std::to_string(type);
            return false;
        }
        int aw = w, ah = abs(h);
        img.width = aw; img.height = ah; img.has_alpha = (bpp == 32); img.bgra.assign((size_t)aw * ah * 4, 0);
        size_t stride = ((size_t)aw * (bpp / 8) + 3) & ~(size_t)3;
        if (off + stride * ah > psz) { if (err) *err = "bmp truncated"; return false; }
        for (int y = 0; y < ah; ++y) {
            int sy = (h > 0) ? (ah - 1 - y) : y;
            const uint8_t* src = payload + off + stride * (size_t)sy;
            for (int x = 0; x < aw; ++x) {
                uint8_t* d = &img.bgra[((size_t)y * aw + x) * 4];
                d[0] = src[x * (bpp / 8) + 0]; d[1] = src[x * (bpp / 8) + 1]; d[2] = src[x * (bpp / 8) + 2];
                d[3] = (bpp == 32) ? src[x * 4 + 3] : 255;
            }
        }
        return true;
    }
    if (err) *err = "unsupported dwq packtype=" + std::to_string(type);
    return false;
}

struct XtxFile {
    std::map<std::string, std::string> kv;
    std::string modename;
    int lines = 0;
};

bool parse_xtx(const std::string& raw_cp932, XtxFile& out) {
    std::string text = cp932_to_utf8((const uint8_t*)raw_cp932.data(), raw_cp932.size());
    std::istringstream is(text);
    std::string line;
    while (std::getline(is, line)) {
        ++out.lines;
        std::string t = trim(line);
        if (t.empty() || t[0] == '@' || t[0] == ';' || t[0] == '#') continue;
        size_t sp = t.find_first_of(" \t");
        if (sp == std::string::npos) continue;
        std::string k = lower_ascii(t.substr(0, sp));
        std::string v = trim(t.substr(sp + 1));
        if (k == "modename") out.modename = v;
        out.kv[k] = v;
    }
    return true;
}

const Image* find_button_image(const std::map<std::string, Image>& m, const std::string& n) {
    auto it = m.find(lower_ascii(n));
    return it == m.end() ? nullptr : &it->second;
}

// ---- R10: Black Cyc .spt script text ------------------------------------------------
// .spt files are XOR-0xFF obfuscated. After decoding, the VM image holds a plaintext
// string heap (NUL-terminated CP932/ASCII strings; SDB_S01.spt of the English build is
// ASCII narrative + dialogue). The opcode dispatcher is NOT executed here: we harvest
// the string table (the story text) and step through it for the body-text page.
bool spt_text_candidate(const uint8_t* p, size_t n, std::string& utf8) {
    if (n < 4 || n > 200) return false;
    int letters = 0, chars = 0;
    for (size_t i = 0; i < n;) {
        uint8_t c = p[i];
        if (c < 0x20) return false;
        if (c >= 0xa1 && c <= 0xdf) return false;   // half-width kana garbage from binary
        if (c >= 0x80) {
            if (c >= 0xf0 || i + 1 >= n) return false;   // user-defined / truncated
            uint8_t t = p[i + 1];
            if (!((t >= 0x40 && t <= 0x7e) || (t >= 0x80 && t <= 0xfc))) return false;
            ++letters; ++chars; i += 2;
        } else {
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) ++letters;
            ++chars; ++i;
        }
    }
    if (letters < 3 || letters * 100 < chars * 45) return false;
    std::string low((const char*)p, n);
    for (char& c : low) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    if (low.compare(0, 9, "sptheader") == 0) return false;
    static const char* kExt[] = {".akb", ".ogg", ".xtx", ".gpk", ".vpk", ".wav", ".png", ".bmp", ".spt", ".dat", ".avi", ".mpg", ".wm"};
    for (const char* e : kExt) {
        size_t el = strlen(e);
        if (low.size() >= el && low.compare(low.size() - el, el, e) == 0) return false;
    }
    utf8 = cp932_to_utf8(p, n);
    return true;
}

// R12: SPT tagged-word statement walk (data layer, not execution).
// Word stream from +0x80: statements are [len][kind][...]; kind = 0x6666_0007 (command,
// next word 0x3333_00NN = command id), 0x6666_0002 (control, next word 0x5556_000N =
// keyword), 0x6666_0005/0006/0001/0003/0004 = expressions/data.  Verified from the exe
// comparisons: 0x5556_0005/06/0a/0b/0c/0e/13/15/16, 0x2222_0001..6, 0x3333_00NN (dispatch
// around 0x411a83 / 0x413847 / 0x413ad2 in SaDisticBlooD.exe), 0x1111_0001.
void census_spt_statements(const std::vector<uint8_t>& raw, BlackCycStats& st) {
    std::vector<uint8_t> dec(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) dec[i] = (uint8_t)(raw[i] ^ 0xff);
    if (dec.size() < 0x84) return;
    size_t nw = (dec.size() - 0x80) / 4;
    size_t p = 0; int recs = 0, cmd = 0, ctrl = 0;
    while (p + 2 <= nw) {
        uint32_t L = rd32le(&dec[0x80 + p * 4]);
        if (L < 2 || L > 4096 || p + L > nw) break;
        uint32_t k = rd32le(&dec[0x80 + (p + 1) * 4]);
        if ((k >> 16) == 0x6666 && (k & 0xffff) == 7) ++cmd;
        else if ((k >> 16) == 0x6666 && (k & 0xffff) == 2) ++ctrl;
        ++recs; p += L;
    }
    st.spt_stmt_records += recs; st.spt_stmt_cmd += cmd; st.spt_stmt_ctrl += ctrl;
}

void harvest_spt_strings(const std::vector<uint8_t>& raw, std::vector<std::string>& out) {
    std::vector<uint8_t> dec(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) dec[i] = (uint8_t)(raw[i] ^ 0xff);
    size_t start = 0;
    for (size_t i = 0; i <= dec.size(); ++i) {
        if (i < dec.size() && dec[i] != 0) continue;
        if (i > start) {
            std::string u;
            if (spt_text_candidate(dec.data() + start, i - start, u)) out.push_back(u);
        }
        start = i + 1;
    }
}

}  // namespace

struct BlackCycEngine::Impl {
    GameSource src;
    bool started = false;
    bool exited = false;
    std::string err, log, title;
    BlackCycStats stats;
    std::string phase_ = "title";
    int phase = 0;
    int frames = 0;
    int pointer_x = 0, pointer_y = 0;
    SoftGlyphRaster glyph;
    Image title_bg;
    bool have_bg = false;
    std::map<std::string, Image> button_imgs;
    OggPcm bgm;
    size_t bgm_pos = 0;
    bool have_bgm = false;
    int fade = 0;
    std::vector<std::string> story;
    size_t story_page = 0;
    // --- R11 additions: variable table, CG viewer, save/load ---
    std::vector<std::string> var_names;
    std::map<std::string, int> vars;
    Image cg_image;
    bool have_cg = false;
    std::string cg_name;
    std::vector<Image> cg_small;   // sc0 / sm0 samples for the CG page thumbnail strip
    std::vector<std::string> cg_small_names;
    GameStore store;
    std::string save_dir;
    // ---- R12: wgq/mml BGM, vaw SE, ta0 tachie bust ----
    OggPcm wgq_bgm, vaw_se; size_t wgq_pos = 0, se_pos = 0; bool have_wgq = false, have_se = false;
    Image bust_img; bool have_bust = false;

    void addlog(const std::string& s) { log += s; log += "\n"; }
    bool decode_vaw_file(const std::string& rel, OggPcm& pcm, std::string* why = nullptr) {
        std::vector<uint8_t> raw;
        if (!src.read_file("vaw/" + rel, raw) || raw.size() < 0x50) { if (why) *why = "short/missing"; return false; }
        size_t p0 = 0; bool found = false;
        for (size_t k = 0; k + 4 <= raw.size() && k < 0x100; ++k) if (memcmp(&raw[k], "RIFF", 4) == 0) { p0 = k; found = true; break; }
        if (!found || !decode_wav(raw.data() + p0, raw.size() - p0, pcm) || pcm.pcm.empty()) { if (why) *why = "not RIFF/WAVE"; return false; }
        return true;
    }
};

// ---------------------------------------------------------------------------
// R11: SPT image structure analysis (no opcode execution; see header).
//   decoded image: +0x00 u32 0x20 (code word offset *4 = 0x80)
//                  +0x04.. tagged words, +0x14/0x18/0x1c/0x20/0x24/0x28 entry pairs
//                  +0x30 "SPTHEADER0     \0"
//                  +0x40 16 x u32 table (word offsets, *4 -> records / string heap)
//   records use tagged u32 words: (u16 value, u16 tag) with tags 0x6666 / 0x5555 /
//   0x4444 / 0x3333 / 0x5655 / 0x2222 ; u32 values v with v*4 landing on a NUL-preceded
//   string are string-heap references.
// ---------------------------------------------------------------------------
void analyze_spt_image(const std::vector<uint8_t>& raw, BlackCycStats& st) {
    std::vector<uint8_t> dec(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) dec[i] = (uint8_t)(raw[i] ^ 0xff);
    if (dec.size() >= 0x40 && memcmp(dec.data() + 0x30, "SPTHEADER0", 10) == 0) ++st.spt_header_ok;
    if (dec.size() < 0x80) return;
    for (int i = 0; i < 16; ++i) {
        uint32_t v = rd32le(dec.data() + 0x40 + (size_t)i * 4);
        if (v != 0) ++st.spt_entry_words;
    }
    // tagged-word marker histogram over aligned u32 words from 0x80
    for (size_t o = 0x80; o + 4 <= dec.size(); o += 4) {
        ++st.spt_u32_words;
        uint16_t hi = (uint16_t)(dec[o + 2] | (dec[o + 3] << 8));
        switch (hi) {
            case 0x6666: ++st.spt_tag_6666; break;
            case 0x5555: ++st.spt_tag_5555; break;
            case 0x4444: ++st.spt_tag_4444; break;
            case 0x3333: ++st.spt_tag_3333; break;
            case 0x5655: ++st.spt_tag_5556; break;
            case 0x2222: ++st.spt_tag_2222; break;
            default: break;
        }
        // string-heap reference: u32 word offset v where v*4 points at a printable string
        // that is preceded by a NUL byte.
        if (o >= 0x40) {
            uint32_t v = rd32le(dec.data() + o);
            uint64_t at = (uint64_t)v * 4;
            if (v >= 0x10 && at + 4 < dec.size() && dec[(size_t)at - 1] == 0) {
                uint8_t c0 = dec[(size_t)at];
                bool printable = (c0 >= 0x20 && c0 < 0x7f) || (c0 >= 0x81 && c0 <= 0x9f) || (c0 >= 0xe0 && c0 <= 0xef);
                uint8_t c1 = dec[(size_t)at + 1];
                bool nz = (c1 >= 0x20 && c1 < 0x7f) || (c1 >= 0x81 && c1 <= 0xfc);
                if (printable && nz) ++st.spt_string_refs;
            }
        }
    }
}

// Decode one member of a GPK pack by index, reading only the needed byte range.
bool gpk_read_member(const std::string& dir, const std::string& stem, size_t index, std::vector<uint8_t>& out) {
    std::vector<uint8_t> gtb;
    std::string gtb_path = dir + "/dwq/" + stem + ".gtb";
    std::string gpk_path = dir + "/dwq/" + stem + ".gpk";
    if (!read_file_utf8(gtb_path, gtb)) return false;
    GtbIndex idx;
    if (!parse_gtb(gtb, idx)) return false;
    if (index >= idx.data_offsets.size()) return false;
    uint32_t a = idx.data_offsets[index];
    uint32_t b = (index + 1 < idx.data_offsets.size()) ? idx.data_offsets[index + 1] : 0;
    FILE* f = open_file_utf8(gpk_path, "rb");
    if (!f) return false;
    if (b == 0) { seek64b(f, 0); fseek(f, 0, SEEK_END); b = (uint32_t)ftell(f); }
    if (b <= a || b - a > 64u * 1024 * 1024) { fclose(f); return false; }
    out.resize(b - a);
    bool ok = seek64b(f, (int64_t)a) == 0 && fread(out.data(), 1, out.size(), f) == out.size();
    fclose(f);
    return ok;
}

BlackCycEngine::BlackCycEngine() : p_(new Impl()) {}
BlackCycEngine::~BlackCycEngine() = default;

void BlackCycEngine::set_glyph_raster(SoftGlyphRaster raster) { p_->glyph = std::move(raster); }
const BlackCycStats& BlackCycEngine::stats() const { return p_->stats; }
const std::string& BlackCycEngine::log_text() const { return p_->log; }
const std::string& BlackCycEngine::title_text() const { return p_->title; }
int BlackCycEngine::phase() const { return p_->phase; }
const std::vector<std::string>& BlackCycEngine::story_lines() const { return p_->story; }
bool BlackCycEngine::exited() const { return p_->exited; }
std::string BlackCycEngine::last_error() const { return p_->err; }

int BlackCycEngine::probe(const GameSource& src) const {
    std::vector<uint8_t> buf;
    int score = 0;
    bool hit = false;
    if (src.read_file("init/game.xtx", buf) && !buf.empty()) {
        std::string s((const char*)buf.data(), buf.size());
        std::string l = lower_ascii(s);
        if (l.find("companyname blackcyc") != std::string::npos) { score = 100; hit = true; }
        else if (l.find("blackcyc") != std::string::npos) { score = std::max(score, 85); hit = true; }
        else if (l.find("modename") != std::string::npos && l.find("gamename") != std::string::npos) { score = std::max(score, 40); hit = true; }
        else if (score > 0 && l.find("layer") != std::string::npos) score += 5;
    }
    if (!hit) return 0;
    bool has_gpk = src.read_file("dwq/bg0.gtb", buf) && !buf.empty();
    bool has_vtb = src.read_file("cdvaw/aa.vtb", buf) && !buf.empty();
    bool has_title = src.read_file("init/title.xtx", buf) && !buf.empty();
    if (has_gpk) score += 5;
    if (has_vtb) score += 3;
    if (has_title) score += 2;
    return std::min(100, score);
}

bool BlackCycEngine::start(const GameSource& src, std::string* err) {
    p_->src = src;
    p_->err.clear();
    p_->log.clear();
    p_->stats = BlackCycStats();
    p_->button_imgs.clear();
    p_->have_bg = false;
    p_->have_bgm = false;
    p_->phase = 0;
    p_->frames = 0;
    p_->fade = 0;

    // game_config: strict decode + font intent recorded (see log).
    VgemuConfig cfg;
    if (!load_vgemu_config(src.root, cfg)) {
        p_->err = std::string("vgemu_config: ") + cfg.error;
        if (err) *err = p_->err;
        return false;
    }
    p_->log += "[config] encoding=" + cfg.text.encoding_name + " strict=" + (cfg.text.has_encoding ? "1" : "0") + "\n";

    std::vector<uint8_t> buf;
    if (!src.read_file("init/game.xtx", buf) || buf.empty()) {
        p_->err = "missing init/game.xtx";
        if (err) *err = p_->err;
        return false;
    }
    XtxFile game;
    parse_xtx(std::string((const char*)buf.data(), buf.size()), game);
    p_->stats.game_name = game.kv["gamename"];
    p_->stats.game_id = game.kv["gamename"];
    p_->stats.company = game.kv["companyname"];
    if (p_->stats.game_name.empty()) p_->stats.game_name = "SaDisticBlooD";

    // mainControl.xtx: window title
    std::string window_title;
    if (src.read_file("init/mainControl.xtx", buf) && !buf.empty()) {
        XtxFile mc;
        parse_xtx(std::string((const char*)buf.data(), buf.size()), mc);
        window_title = mc.kv["windowtitle"];
    }
    p_->title = window_title.empty() ? "SaDisticBlooD" : window_title;

    // ---- init/*.xtx inventory -------------------------------------------------
    static const char* kModes[] = {"game", "mainControl", "logo", "opening", "title", "systemmenu", "config", "save", "load",
                                   "messageWindow", "backlog", "omake", "selectscene", "selectcg", "selectPlace", "printcg",
                                   "printmessage", "listenBGM", "minigame", "notice", "messageCursor", "quickLoadButton",
                                   "quickSaveButton", "optionButton", "selectmessage", "dataFile", "gameMouse", "nothing"};
    int xtx_lines = 0;
    for (const char* m : kModes) {
        std::string rel = std::string("init/") + m + ".xtx";
        if (src.read_file(rel, buf) && !buf.empty()) {
            ++p_->stats.xtx_files;
            XtxFile x;
            parse_xtx(std::string((const char*)buf.data(), buf.size()), x);
            if (!x.modename.empty() && x.modename != "game") p_->stats.mode_names.push_back(x.modename);
            xtx_lines += x.lines;
        }
    }
    p_->stats.xtx_lines = xtx_lines;
    p_->addlog("xtx_files=" + std::to_string(p_->stats.xtx_files) + " xtx_lines=" + std::to_string(xtx_lines));

    // ---- title.xtx layout -----------------------------------------------------
    XtxFile title_cfg;
    if (src.read_file("init/title.xtx", buf) && !buf.empty()) {
        parse_xtx(std::string((const char*)buf.data(), buf.size()), title_cfg);
    }

    // ---- GPK image pack (real background) ------------------------------------
    std::vector<uint8_t> gtb_buf, gpk_buf;
    GtbIndex ta0_idx, bg0_idx;
    bool have_ta0_gpk = false, have_bg0_gpk = false;
    auto load_gpk = [&](const std::string& gpk_rel, GtbIndex& idx, bool& have, std::vector<uint8_t>& gpk) {
        std::string gtb_rel = gpk_rel.substr(0, gpk_rel.size() - 4) + ".gtb";
        std::vector<uint8_t> gtb;
        if (!src.read_file(gtb_rel, gtb) || !src.read_file(gpk_rel, gpk)) return;
        std::string e;
        if (!parse_gtb(gtb, idx, &e)) { p_->err = gpk_rel + ": " + e; return; }
        have = true;
        ++p_->stats.gpk_packs;
        p_->stats.gpk_entries += (int)idx.names.size();
        p_->addlog("gpk " + gpk_rel + " entries=" + std::to_string(idx.names.size()));
    };
    std::vector<uint8_t> ta0_gpk;
    load_gpk("dwq/bg0.gpk", bg0_idx, have_bg0_gpk, gpk_buf);
    load_gpk("dwq/ta0.gpk", ta0_idx, have_ta0_gpk, ta0_gpk);

    auto gpk_member = [&](const GtbIndex& idx, const std::vector<uint8_t>& gpk, const std::string& member, std::vector<uint8_t>& out) -> bool {
        std::string want = lower_ascii(member);
        for (size_t i = 0; i < idx.names.size(); ++i) {
            if (lower_ascii(idx.names[i]) != want) continue;
            uint32_t a = idx.data_offsets[i];
            uint32_t b = (i + 1 < idx.data_offsets.size()) ? idx.data_offsets[i + 1] : (uint32_t)gpk.size();
            if (a >= gpk.size() || b < a || b > gpk.size()) return false;
            out.assign(gpk.begin() + a, gpk.begin() + b);
            return true;
        }
        return false;
    };

    // background: bg_title_bk01 in bg0.gpk (fallback: first member named *title*).
    std::vector<uint8_t> bg_name_guess = {0};
    std::string bg_member;
    if (have_bg0_gpk) {
        for (const std::string& n : bg0_idx.names) {
            std::string l = lower_ascii(n);
            if (l.find("title_bk") != std::string::npos || (l.find("title") != std::string::npos && l.find("bk") != std::string::npos)) { bg_member = n; break; }
        }
        if (bg_member.empty()) {
            for (const std::string& n : bg0_idx.names) if (lower_ascii(n).find("title") != std::string::npos) { bg_member = n; break; }
        }
    }
    if (!bg_member.empty()) {
        std::vector<uint8_t> raw;
        if (gpk_member(bg0_idx, gpk_buf, bg_member, raw)) {
            std::string e;
            if (decode_dwq_payload(raw.data(), raw.size(), p_->title_bg, nullptr, &e)) {
                p_->have_bg = true;
                p_->stats.title_bg_name = bg_member;
                p_->stats.title_bg_w = p_->title_bg.width;
                p_->stats.title_bg_h = p_->title_bg.height;
                ++p_->stats.gpk_images_decoded;
                p_->addlog("title bg: " + bg_member + " " + std::to_string(p_->title_bg.width) + "x" + std::to_string(p_->title_bg.height));
            } else {
                ++p_->stats.gpk_images_failed;
                p_->addlog("title bg decode failed: " + e);
            }
        }
    }

    // buttons from title.xtx layout
    for (int i = 1; i <= 8; ++i) {
        std::string pfx = "menu1button" + std::to_string(i);
        auto it = title_cfg.kv.find(pfx + "filename");
        if (it == title_cfg.kv.end() || it->second.empty()) continue;
        BlackCycButton b;
        b.name = it->second;
        auto num = [&](const std::string& k, int def) {
            auto f = title_cfg.kv.find(k);
            return f == title_cfg.kv.end() ? def : atoi(f->second.c_str());
        };
        b.x = num(pfx + "printx", 0); b.y = num(pfx + "printy", 0);
        b.w = num(pfx + "sizex", 0); b.h = num(pfx + "sizey", 0);
        if (b.w <= 0) b.w = 256;
        if (b.h <= 0) b.h = 120;
        ++p_->stats.title_buttons_wanted;
        // resolve from dwq/sys/<name>.dwq, then ta0.gpk
        std::vector<uint8_t> raw;
        bool got = src.read_file("dwq/sys/" + b.name + ".dwq", raw) && !raw.empty();
        if (!got && have_ta0_gpk) got = gpk_member(ta0_idx, ta0_gpk, b.name, raw);
        if (got) {
            Image img;
            std::string e;
            if (decode_dwq_payload(raw.data(), raw.size(), img, nullptr, &e)) {
                p_->button_imgs[lower_ascii(b.name)] = std::move(img);
                b.loaded = true;
                ++p_->stats.title_buttons_loaded;
                ++p_->stats.dwq_decoded;
            } else {
                ++p_->stats.dwq_failed;
                p_->addlog("button decode failed " + b.name + ": " + e);
            }
        } else {
            ++p_->stats.dwq_failed;
        }
        p_->stats.buttons.push_back(b);
    }

    // loose dwq/sys inventory: count + decode first 3 for evidence
    static const char* kSysProbe[] = {"ta_menu_bg01", "ta_meswin01", "ta_meswin_name01", "ta_back01"};
    for (const char* n : kSysProbe) {
        std::vector<uint8_t> raw;
        if (!src.read_file(std::string("dwq/sys/") + n + ".dwq", raw) || raw.empty()) continue;
        ++p_->stats.dwq_files;
        Image img;
        std::string e;
        if (decode_dwq_payload(raw.data(), raw.size(), img, nullptr, &e)) ++p_->stats.dwq_decoded;
        else { ++p_->stats.dwq_failed; p_->addlog(std::string("dwq fail ") + n + ": " + e); }
    }

    // ---- VPK audio pack: title BGM --------------------------------------------
    {
        std::vector<uint8_t> vtb, vpk;
        if (src.read_file("cdvaw/aa.vtb", vtb) && src.read_file("cdvaw/aa.vpk", vpk) && vtb.size() >= 12 && vpk.size() > 256) {
            int n = (int)(vtb.size() / 12) - 1;
            p_->stats.vpk_packs = 1;
            p_->stats.vpk_entries = n > 0 ? n : 0;
            if (n > 0) {
                std::vector<uint32_t> offs(n + 1, 0);
                for (int i = 0; i < n; ++i) offs[i] = rd32le(&vtb[(size_t)i * 12 + 8]);
                offs[n] = (uint32_t)vpk.size();
                // pick first entry whose payload contains OggS
                for (int i = 0; i < std::min(n, 3); ++i) {
                    uint32_t a = offs[i], b = offs[i + 1];
                    if (a >= vpk.size() || b <= a || b > vpk.size()) continue;
                    size_t p = a, e = b;
                    // skip 108-byte PACKTYPE==2 banner
                    for (size_t k = a; k + 4 <= b && k < a + 256; ++k) {
                        if (vpk[k] == 'O' && vpk[k + 1] == 'g' && vpk[k + 2] == 'g' && vpk[k + 3] == 'S') { p = k; break; }
                    }
                    OggPcm ogg;
                    if (decode_ogg(vpk.data() + p, e - p, ogg) && !ogg.pcm.empty()) {
                        p_->bgm = std::move(ogg);
                        p_->bgm_pos = 0;
                        p_->have_bgm = true;
                        ++p_->stats.vaw_ogg_decoded;
                        p_->stats.title_bgm_rate = p_->bgm.sample_rate;
                        p_->stats.title_bgm_channels = p_->bgm.channels;
                        p_->stats.title_bgm_samples = (int)p_->bgm.frames();
                        int peak = 0;
                        for (int16_t s : p_->bgm.pcm) peak = std::max(peak, abs((int)s));
                        p_->stats.title_bgm_peak = peak;
                        std::string nm((const char*)&vtb[(size_t)i * 12], 8);
                        p_->stats.bgm_name = nm.c_str();
                        p_->addlog("bgm " + p_->stats.bgm_name + " rate=" + std::to_string(p_->bgm.sample_rate) + " ch=" +
                                   std::to_string(p_->bgm.channels) + " frames=" + std::to_string(p_->bgm.frames()) + " peak=" + std::to_string(peak));
                        break;
                    } else {
                        ++p_->stats.vaw_failed;
                    }
                }
            }
        }
    }

    // ---- R11: variable table (spt/var2.fxf XOR 0xFF CSV grid) + command/function tables ----
    p_->var_names.clear(); p_->vars.clear(); p_->cg_small.clear(); p_->cg_small_names.clear(); p_->have_cg = false; p_->cg_image = Image();
    {
        std::vector<uint8_t> fxf;
        if (src.read_file("spt/var2.fxf", fxf) && !fxf.empty()) {
            std::string txt;
            txt.reserve(fxf.size());
            for (uint8_t c : fxf) txt.push_back((char)(c ^ 0xff));
            txt = cp932_to_utf8((const uint8_t*)txt.data(), txt.size());
            std::string tok;
            auto flush = [&]() { std::string t = trim(tok); if (!t.empty()) { p_->var_names.push_back(t); p_->vars[t] = 0; } tok.clear(); };
            for (char c : txt) { if (c == ',' || c == '\r' || c == '\n') flush(); else tok.push_back(c); }
            flush();
        }
        p_->stats.var_names = (int)p_->var_names.size();
        p_->stats.var_sample.clear();
        for (size_t i = 0; i < p_->var_names.size() && i < 12; ++i) p_->stats.var_sample.push_back(p_->var_names[i]);
        std::vector<uint8_t> t;
        auto count_nonempty_lines = [](const std::vector<uint8_t>& b) { int n = 0; bool line = false; for (uint8_t c : b) { if (c == '\r' || c == '\n') { if (line) ++n; line = false; } else if (c > ' ') line = true; } if (line) ++n; return n; };
        if (src.read_file("spt/command.xtx", t)) p_->stats.command_defs = count_nonempty_lines(t);
        if (src.read_file("spt/function.xtx", t)) p_->stats.function_defs = count_nonempty_lines(t);
        p_->addlog("r11 vars=" + std::to_string(p_->stats.var_names) + " commands=" + std::to_string(p_->stats.command_defs) + " functions=" + std::to_string(p_->stats.function_defs));
    }

    // ---- R11: GPK member counts + CG decode (ev0 event CG, sc0 / sm0 samples) ----
    p_->stats.cg_names.clear();
    p_->stats.bg0_members = (int)bg0_idx.names.size();
    p_->stats.ta0_members = (int)ta0_idx.names.size();
    {
        std::vector<uint8_t> gtb;
        auto count_pack = [&](const char* stem, int& dst, std::vector<std::string>* names) -> bool {
            if (!src.read_file(std::string("dwq/") + stem + ".gtb", gtb)) return false;
            GtbIndex idx;
            if (!parse_gtb(gtb, idx)) return false;
            dst = (int)idx.names.size();
            if (names) *names = idx.names;
            return true;
        };
        bool ev_ok = count_pack("ev0", p_->stats.ev0_members, &p_->stats.cg_names);
        int sc_n = 0, sm_n = 0;
        count_pack("sc0", sc_n, nullptr);
        count_pack("sm0", sm_n, nullptr);
        p_->stats.sc0_members = sc_n; p_->stats.sm0_members = sm_n;
        if (ev_ok && p_->stats.ev0_members > 0) {
            for (int i = 0; i < 3 && i < p_->stats.ev0_members; ++i) {
                std::vector<uint8_t> raw;
                Image img;
                std::string e;
                if (gpk_read_member(src.root, "ev0", (size_t)i, raw) && decode_dwq_payload(raw.data(), raw.size(), img, nullptr, &e)) {
                    ++p_->stats.cg_decoded;
                    if (!p_->have_cg) { p_->cg_image = img; p_->have_cg = true; p_->cg_name = p_->stats.cg_names[(size_t)i]; p_->stats.cg_w = img.width; p_->stats.cg_h = img.height; p_->stats.cg_first_name = p_->cg_name; }
                } else { ++p_->stats.cg_failed; p_->addlog("r11 cg decode failed idx=" + std::to_string(i) + ": " + e); }
            }
        }
        for (const char* stem : {"sc0", "sm0"}) {
            std::vector<uint8_t> raw; Image img; std::string e;
            if (gpk_read_member(src.root, stem, 0, raw) && decode_dwq_payload(raw.data(), raw.size(), img, nullptr, &e)) {
                ++p_->stats.cg_decoded;
                p_->cg_small.push_back(img);
                p_->cg_small_names.push_back(std::string(stem) + "#0 " + std::to_string(img.width) + "x" + std::to_string(img.height));
            } else { ++p_->stats.cg_failed; }
        }
        p_->addlog("r11 gpk ev0=" + std::to_string(p_->stats.ev0_members) + " sc0=" + std::to_string(sc_n) + " sm0=" + std::to_string(sm_n) +
                   " bg0=" + std::to_string(p_->stats.bg0_members) + " ta0=" + std::to_string(p_->stats.ta0_members) +
                   " cg_decoded=" + std::to_string(p_->stats.cg_decoded) + " failed=" + std::to_string(p_->stats.cg_failed) +
                   " first=" + p_->stats.cg_first_name + " " + std::to_string(p_->stats.cg_w) + "x" + std::to_string(p_->stats.cg_h));
    }

    // ---- R10: .spt obfuscation = XOR 0xFF; harvest the string heap as story text ----
    p_->story.clear();
    p_->story_page = 0;
    {
        static const char* kSptFiles[] = {"spt/SDB_S01.spt", "spt/SDB_backscript.spt", "spt/sys.spt"};
        for (const char* rel : kSptFiles) {
            if (!p_->src.read_file(rel, buf) || buf.empty()) continue;
            ++p_->stats.spt_files_decoded;
            p_->stats.spt_bytes_decoded += buf.size();
            analyze_spt_image(buf, p_->stats);
            std::vector<std::string> got;
            harvest_spt_strings(buf, got);
            p_->addlog(std::string("spt ") + rel + " xorff ok bytes=" + std::to_string(buf.size()) + " strings=" + std::to_string(got.size()));
            if (strcmp(rel, "spt/SDB_S01.spt") == 0) {
                p_->story = std::move(got);
                p_->stats.story_source = rel;
            }
        }
        uint64_t chars = 0;
        for (const auto& s : p_->story) chars += s.size();
        p_->stats.story_lines = (int)p_->story.size();
        p_->stats.story_chars = chars;
        p_->stats.spt_note = "SPT XOR-0xFF decoded; SDB_S01.spt string heap harvested: " + std::to_string(p_->stats.story_lines) +
                             " story strings / " + std::to_string(chars) + " chars; opcode dispatcher VM not executed -> PARTIAL (text layer only)";
        p_->addlog(p_->stats.spt_note);
        // R12: tagged-word statement census (SDB_S01.spt)
        if (p_->src.read_file("spt/SDB_S01.spt", buf) && !buf.empty()) census_spt_statements(buf, p_->stats);
    }

    // ---- R12: wgq/mml BGM, vaw SE, ta0 tachie bust ----
    p_->have_wgq = false; p_->wgq_bgm = OggPcm(); p_->wgq_pos = 0; p_->have_se = false; p_->vaw_se = OggPcm(); p_->se_pos = 0;
    p_->have_bust = false; p_->bust_img = Image();
    p_->stats.mml_playlist.clear();
    {
        std::vector<DirEntry> wl;
        if (list_dir_utf8(src.root + "/wgq", wl)) {
            std::vector<std::string> wgqs, mmls;
            for (const auto& d : wl) {
                if (d.is_dir) continue;
                std::string lo = lower_ascii(d.name);
                if (str_ends_with(lo, ".wgq")) wgqs.push_back(d.name);
                else if (str_ends_with(lo, ".mml")) mmls.push_back(d.name);
            }
            std::sort(wgqs.begin(), wgqs.end()); std::sort(mmls.begin(), mmls.end());
            p_->stats.wgq_files = (int)wgqs.size(); p_->stats.mml_files = (int)mmls.size();
            if (!mmls.empty()) {
                std::vector<uint8_t> mb;
                if (src.read_file("wgq/" + mmls[0], mb) && !mb.empty()) {
                    p_->stats.mml_first = mmls[0];
                    std::string s((const char*)mb.data(), mb.size());
                    std::string cur;
                    for (size_t i = 0; i <= s.size(); ++i) {
                        char c = i < s.size() ? s[i] : ' ';
                        if (std::isalnum((unsigned char)c) || c == '_') cur.push_back(c);
                        else { if (cur.size() >= 3) p_->stats.mml_playlist.push_back(cur); cur.clear(); }
                    }
                }
            }
            if (!wgqs.empty()) {
                std::vector<uint8_t> wb;
                if (src.read_file("wgq/" + wgqs[0], wb) && wb.size() > 0x40) {
                    size_t p0 = 0;
                    for (size_t k = 0; k + 4 <= wb.size() && k < 0x100; ++k) if (memcmp(&wb[k], "OggS", 4) == 0) { p0 = k; break; }
                    OggPcm pcm;
                    if (p0 && decode_ogg(wb.data() + p0, wb.size() - p0, pcm) && !pcm.pcm.empty()) {
                        int peak = 0; for (int16_t v : pcm.pcm) peak = std::max(peak, abs((int)v));
                        p_->wgq_bgm = pcm; p_->have_wgq = true; ++p_->stats.wgq_decoded;
                        p_->stats.wgq_rate = pcm.sample_rate; p_->stats.wgq_channels = pcm.channels; p_->stats.wgq_frames = (long long)pcm.frames(); p_->stats.wgq_peak = peak;
                        p_->stats.bgm_name = "wgq/" + wgqs[0] + "@" + std::to_string(p0);
                    } else ++p_->stats.wgq_failed;
                } else ++p_->stats.wgq_failed;
            }
        }
        std::vector<DirEntry> vl;
        if (list_dir_utf8(src.root + "/vaw/se", vl)) {
            std::vector<std::string> vs;
            for (const auto& d : vl) if (!d.is_dir && str_ends_with(lower_ascii(d.name), ".vaw")) vs.push_back(d.name);
            std::sort(vs.begin(), vs.end());
            p_->stats.vaw_files = (int)vs.size();
            OggPcm pcm;
            if (!vs.empty() && p_->decode_vaw_file("se/" + vs[0], pcm)) {
                int peak = 0; for (int16_t v : pcm.pcm) peak = std::max(peak, abs((int)v));
                p_->vaw_se = pcm; p_->have_se = true; p_->se_pos = 0;
                p_->stats.vaw_wav_ok = 1; p_->stats.vaw_peak = peak; p_->stats.vaw_frames = (long long)pcm.frames(); p_->stats.vaw_sample = "se/" + vs[0];
            } else ++p_->stats.vaw_wav_failed;
        }
        // ta0.gpk = 立ち絵 (tachie/bust) pack; decode a 01-character bust with DWQ (PACKTYPE=8A -> PNG)
        int bidx = -1;
        for (int i = 0; i < (int)ta0_idx.names.size(); ++i) if (ta0_idx.names[(size_t)i] == "ta01_000000n") { bidx = i; break; }
        if (bidx < 0) for (int i = 0; i < (int)ta0_idx.names.size(); ++i) if (ta0_idx.names[(size_t)i].rfind("ta01_", 0) == 0) { bidx = i; break; }
        if (bidx >= 0) {
            std::vector<uint8_t> raw; Image img; std::string e;
            if (gpk_read_member(src.root, "ta0", (size_t)bidx, raw) && decode_dwq_payload(raw.data(), raw.size(), img, nullptr, &e)) {
                p_->bust_img = img; p_->have_bust = true; ++p_->stats.ta0_decoded;
                p_->stats.bust_member = ta0_idx.names[(size_t)bidx]; p_->stats.bust_w = img.width; p_->stats.bust_h = img.height;
            } else ++p_->stats.ta0_failed;
        }
        p_->addlog("r12 wgq=" + std::to_string(p_->stats.wgq_files) + " decoded=" + std::to_string(p_->stats.wgq_decoded) + " frames=" + std::to_string(p_->stats.wgq_frames) + " peak=" + std::to_string(p_->stats.wgq_peak) +
                   " mml=" + std::to_string(p_->stats.mml_files) + " playlist=" + std::to_string(p_->stats.mml_playlist.size()) +
                   " vaw=" + std::to_string(p_->stats.vaw_files) + " se=" + p_->stats.vaw_sample + " peak=" + std::to_string(p_->stats.vaw_peak) +
                   " ta0_bust=" + p_->stats.bust_member + " " + std::to_string(p_->stats.bust_w) + "x" + std::to_string(p_->stats.bust_h) +
                   " spt_stmts=" + std::to_string(p_->stats.spt_stmt_records) + " cmd=" + std::to_string(p_->stats.spt_stmt_cmd) + " ctrl=" + std::to_string(p_->stats.spt_stmt_ctrl));
        p_->stats.r12_note = "R12: wgq (PACKTYPE=6 banner + Ogg Vorbis) BGM decoded; mml playlist parsed; vaw (banner + RIFF WAVE) SE decoded; ta0.gpk tachie bust decoded; SPT tagged-word statement census (no VM execution)";
    }
    p_->started = true;
    p_->stats.probe_score = 100;
    p_->phase = 0;
    if (err) err->clear();
    return true;
}

bool BlackCycEngine::debug_read_gpk_image(const std::string& gpk_rel, const std::string& member, std::vector<uint8_t>& png_out) {
    std::vector<uint8_t> gtb, gpk;
    std::string gtb_rel = gpk_rel.substr(0, gpk_rel.size() - 4) + ".gtb";
    if (!p_->src.read_file(gtb_rel, gtb) || !p_->src.read_file(gpk_rel, gpk)) return false;
    GtbIndex idx;
    if (!parse_gtb(gtb, idx)) return false;
    for (size_t i = 0; i < idx.names.size(); ++i) {
        if (lower_ascii(idx.names[i]) != lower_ascii(member)) continue;
        uint32_t a = idx.data_offsets[i];
        uint32_t b = (i + 1 < idx.data_offsets.size()) ? idx.data_offsets[i + 1] : (uint32_t)gpk.size();
        if (a >= gpk.size() || b < a || b > gpk.size()) return false;
        png_out.assign(gpk.begin() + a, gpk.begin() + b);
        return true;
    }
    return false;
}

bool BlackCycEngine::debug_read_vaw_ogg(const std::string& vpk_rel, int index, std::vector<uint8_t>& ogg_out) {
    std::string vtb_rel = vpk_rel.substr(0, vpk_rel.size() - 4) + ".vtb";
    std::vector<uint8_t> vtb, vpk;
    if (!p_->src.read_file(vtb_rel, vtb) || !p_->src.read_file(vpk_rel, vpk) || vtb.size() < 24) return false;
    int n = (int)(vtb.size() / 12) - 1;
    if (index < 0 || index >= n) return false;
    uint32_t a = rd32le(&vtb[(size_t)index * 12 + 8]);
    uint32_t b = (index + 1 < n) ? rd32le(&vtb[(size_t)(index + 1) * 12 + 8]) : (uint32_t)vpk.size();
    if (a >= vpk.size() || b <= a || b > vpk.size()) return false;
    size_t p = a, e = b;
    for (size_t k = a; k + 4 <= b && k < a + 256; ++k)
        if (vpk[k] == 'O' && vpk[k + 1] == 'g' && vpk[k + 2] == 'g' && vpk[k + 3] == 'S') { p = k; break; }
    if (p + 4 > e || memcmp(&vpk[p], "OggS", 4) != 0) return false;
    ogg_out.assign(vpk.begin() + p, vpk.begin() + e);
    return true;
}

std::string BlackCycEngine::debug_index_report() const {
    std::ostringstream os;
    os << "title=" << p_->title << "\n";
    os << "bg=" << p_->stats.title_bg_name << " " << p_->stats.title_bg_w << "x" << p_->stats.title_bg_h << "\n";
    for (const auto& b : p_->stats.buttons) os << "button " << b.name << " @" << b.x << "," << b.y << " " << b.w << "x" << b.h << (b.loaded ? " ok" : " missing") << "\n";
    os << "bgm=" << p_->stats.bgm_name << " rate=" << p_->stats.title_bgm_rate << " ch=" << p_->stats.title_bgm_channels << " frames=" << p_->stats.title_bgm_samples << " peak=" << p_->stats.title_bgm_peak << "\n";
    os << "spt: " << p_->stats.spt_note << "\n";
    return os.str();
}

// ===========================================================================
// R11: CG viewer / variable table / save-load
// ===========================================================================
int BlackCycEngine::debug_cg_count() const { return p_->stats.ev0_members; }
std::string BlackCycEngine::debug_cg_name(int index) const {
    if (index < 0 || index >= (int)p_->stats.cg_names.size()) return {};
    return p_->stats.cg_names[(size_t)index];
}
bool BlackCycEngine::debug_decode_cg(int index, int& w, int& h) {
    std::vector<uint8_t> raw;
    Image img;
    std::string e;
    if (!gpk_read_member(p_->src.root, "ev0", (size_t)index, raw)) return false;
    if (!decode_dwq_payload(raw.data(), raw.size(), img, nullptr, &e)) return false;
    p_->cg_image = img; p_->have_cg = true;
    if (index >= 0 && index < (int)p_->stats.cg_names.size()) p_->cg_name = p_->stats.cg_names[(size_t)index];
    w = img.width; h = img.height;
    return true;
}
const std::vector<std::string>& BlackCycEngine::debug_var_names() const { return p_->var_names; }

bool BlackCycEngine::r11_save_state(std::vector<uint8_t>& out) const {
    out.clear();
    auto u32 = [&](uint32_t v) { out.push_back((uint8_t)v); out.push_back((uint8_t)(v >> 8)); out.push_back((uint8_t)(v >> 16)); out.push_back((uint8_t)(v >> 24)); };
    auto str = [&](const std::string& s) { u32((uint32_t)s.size()); out.insert(out.end(), s.begin(), s.end()); };
    const char* magic = "BCYC1";
    out.insert(out.end(), magic, magic + 5);
    u32(1);
    u32((uint32_t)p_->phase);
    u32((uint32_t)p_->frames);
    u32((uint32_t)p_->story_page);
    u32((uint32_t)p_->bgm_pos);
    u32((uint32_t)p_->fade);
    str(p_->title);
    str(p_->cg_name);
    u32((uint32_t)p_->vars.size());
    for (const auto& kv : p_->vars) { str(kv.first); u32((uint32_t)kv.second); }
    str(p_->story.empty() ? std::string() : p_->story[std::min(p_->story_page * 12, p_->story.size() - 1)]);
    uint32_t h = 2166136261u;
    for (uint8_t c : out) { h ^= c; h *= 16777619u; }
    u32(h);
    return true;
}

bool BlackCycEngine::r11_load_state(const std::vector<uint8_t>& in) {
    if (in.size() < 12 || memcmp(in.data(), "BCYC1", 5) != 0) return false;
    uint32_t want = rd32le(&in[in.size() - 4]);
    uint32_t h = 2166136261u;
    for (size_t i = 0; i + 4 < in.size(); ++i) { h ^= in[i]; h *= 16777619u; }
    if (h != want) return false;
    size_t pos = 5;
    auto u32 = [&](uint32_t& v) -> bool { if (pos + 4 > in.size() - 4) return false; v = rd32le(&in[pos]); pos += 4; return true; };
    auto gstr = [&](std::string& s) -> bool { uint32_t n = 0; if (!u32(n) || pos + n > in.size() - 4) return false; s.assign((const char*)&in[pos], n); pos += n; return true; };
    uint32_t ver = 0, ph = 0, fr = 0, sp = 0, bp = 0, fd = 0;
    std::string title, cgname, pagetext;
    if (!u32(ver) || ver != 1 || !u32(ph) || !u32(fr) || !u32(sp) || !u32(bp) || !u32(fd) || !gstr(title) || !gstr(cgname)) return false;
    uint32_t nv = 0;
    if (!u32(nv) || nv > 100000) return false;
    std::map<std::string, int> vs;
    for (uint32_t i = 0; i < nv; ++i) { std::string k; uint32_t v = 0; if (!gstr(k) || !u32(v)) return false; vs[k] = (int)v; }
    if (!gstr(pagetext)) return false;
    p_->phase = (int)ph; p_->frames = (int)fr; p_->story_page = sp; p_->bgm_pos = bp; p_->fade = (int)fd;
    p_->title = title; p_->cg_name = cgname; p_->vars = std::move(vs);
    ++p_->stats.save_roundtrips;
    return true;
}

void BlackCycEngine::set_save_dir(const std::string& dir) { p_->save_dir = dir; p_->store.set_dir(dir); }
bool BlackCycEngine::save_to_slot(int slot) {
    std::vector<uint8_t> blob;
    r11_save_state(blob);
    std::ostringstream meta;
    meta << "title=" << p_->title << " phase=" << p_->phase << " story_page=" << p_->story_page << " frames=" << p_->frames;
    std::string e;
    return p_->store.save_slot("blackcyc", slot, meta.str(), std::string((const char*)blob.data(), blob.size()), &e);
}
bool BlackCycEngine::load_from_slot(int slot) {
    std::string meta, blob, e;
    if (!p_->store.load_slot("blackcyc", slot, meta, blob, &e)) return false;
    std::vector<uint8_t> b(blob.begin(), blob.end());
    return r11_load_state(b);
}
bool BlackCycEngine::has_slot(int slot) const { return p_->store.has_slot("blackcyc", slot); }

// ===========================================================================
// R12: wgq/mml BGM, vaw SE, ta0 tachie busts
// ===========================================================================
bool BlackCycEngine::debug_decode_bust(const std::string& member, int& w, int& h) {
    std::vector<uint8_t> raw; Image img; std::string e;
    // member may be a name ("ta01_000000n") or an index in decimal
    size_t idx = std::string::npos;
    std::vector<uint8_t> gtb;
    if (p_->src.read_file("dwq/ta0.gtb", gtb)) {
        GtbIndex gi;
        if (parse_gtb(gtb, gi)) for (size_t i = 0; i < gi.names.size(); ++i) if (lower_ascii(gi.names[i]) == lower_ascii(member)) { idx = i; break; }
    }
    if (idx == std::string::npos) { ++p_->stats.ta0_failed; return false; }
    if (!gpk_read_member(p_->src.root, "ta0", idx, raw) || !decode_dwq_payload(raw.data(), raw.size(), img, nullptr, &e)) { ++p_->stats.ta0_failed; return false; }
    p_->bust_img = img; p_->have_bust = true; ++p_->stats.ta0_decoded;
    p_->stats.bust_member = member; p_->stats.bust_w = img.width; p_->stats.bust_h = img.height;
    w = img.width; h = img.height;
    return true;
}
bool BlackCycEngine::debug_play_wgq(const std::string& wgq_name, std::string* err) {
    std::vector<uint8_t> wb;
    if (!p_->src.read_file("wgq/" + wgq_name, wb) || wb.size() < 0x40) { if (err) *err = "missing/short wgq"; ++p_->stats.wgq_failed; return false; }
    size_t p0 = 0; for (size_t k = 0; k + 4 <= wb.size() && k < 0x100; ++k) if (memcmp(&wb[k], "OggS", 4) == 0) { p0 = k; break; }
    OggPcm pcm;
    if (!p0 || !decode_ogg(wb.data() + p0, wb.size() - p0, pcm) || pcm.pcm.empty()) { if (err) *err = "not an Ogg stream after banner"; ++p_->stats.wgq_failed; return false; }
    int peak = 0; for (int16_t v : pcm.pcm) peak = std::max(peak, abs((int)v));
    p_->wgq_bgm = pcm; p_->wgq_pos = 0; p_->have_wgq = true; ++p_->stats.wgq_decoded;
    p_->stats.wgq_rate = pcm.sample_rate; p_->stats.wgq_channels = pcm.channels; p_->stats.wgq_frames = (long long)pcm.frames(); p_->stats.wgq_peak = peak;
    p_->stats.bgm_name = "wgq/" + wgq_name + "@" + std::to_string(p0);
    return true;
}
bool BlackCycEngine::debug_play_vaw(const std::string& rel_under_vaw, std::string* err) {
    OggPcm pcm;
    if (!p_->decode_vaw_file(rel_under_vaw, pcm, err)) { ++p_->stats.vaw_wav_failed; return false; }
    int peak = 0; for (int16_t v : pcm.pcm) peak = std::max(peak, abs((int)v));
    p_->vaw_se = pcm; p_->se_pos = 0; p_->have_se = true;
    ++p_->stats.vaw_wav_ok; p_->stats.vaw_peak = peak; p_->stats.vaw_frames = (long long)pcm.frames(); p_->stats.vaw_sample = rel_under_vaw;
    return true;
}
const std::vector<std::string>& BlackCycEngine::debug_mml_playlist() const { return p_->stats.mml_playlist; }

void BlackCycEngine::input(int key, bool down) {
    if (!down) return;
    // key codes follow harness: 13/0x0d Enter, 27 Esc, 32 Space, 67/'C' CG viewer
    if (key == 67 || key == 99) {
        if (p_->phase == 3) { p_->phase = 0; p_->story_page = 0; if (p_->vars.count("cg_index")) ++p_->vars["cg_index"]; }
        else { p_->phase = 3; }
        return;
    }
    if (p_->phase == 3 && (key == 27 || key == 13 || key == 10 || key == 32)) { p_->phase = 0; return; }
    if (key == 13 || key == 10) {
        if (p_->phase == 0) p_->phase = 2;        // title -> story text page
        else if (p_->phase == 2) p_->phase = 1;   // story -> info
        else p_->phase = 0;                       // info -> title
    } else if (key == 32) {
        if (p_->phase == 2 && !p_->story.empty()) {
            size_t pages = (p_->story.size() + 11) / 12;
            p_->story_page = (p_->story_page + 1) % pages;
        }
    } else if (key == 27) {
        p_->phase = 0;
    }
}
void BlackCycEngine::set_pointer(int x, int y) { p_->pointer_x = x; p_->pointer_y = y; }

bool BlackCycEngine::step(Frame& frame, AudioChunk& audio) {
    if (!p_->started) return false;
    ++p_->frames;
    ++p_->stats.frames;
    audio = AudioChunk();
    // R12: prefer wgq BGM (PACKTYPE=6 banner + Ogg Vorbis), else R10 vpk BGM
    if (p_->have_wgq && !p_->wgq_bgm.pcm.empty()) {
        int ch = p_->wgq_bgm.channels > 0 ? p_->wgq_bgm.channels : 1;
        size_t total_frames = p_->wgq_bgm.frames();
        const size_t chunk_frames = 2205;
        audio.sample_rate = p_->wgq_bgm.sample_rate; audio.channels = ch;
        audio.pcm.assign(chunk_frames * (size_t)ch, 0);
        for (size_t i = 0; i < chunk_frames; ++i) {
            size_t srcf = (p_->wgq_pos + i) % total_frames;
            for (int c = 0; c < ch; ++c) audio.pcm[i * ch + c] = p_->wgq_bgm.pcm[srcf * ch + c];
        }
        p_->wgq_pos = (p_->wgq_pos + chunk_frames) % total_frames;
        ++p_->stats.audio_steps;
    } else if (p_->have_bgm && !p_->bgm.pcm.empty()) {
        int ch = p_->bgm.channels > 0 ? p_->bgm.channels : 1;
        size_t total_frames = p_->bgm.frames();
        // loop the BGM
        size_t chunk_frames = 2205;  // ~50ms at 44100
        audio.sample_rate = p_->bgm.sample_rate;
        audio.channels = ch;
        audio.pcm.resize(chunk_frames * ch);
        for (size_t i = 0; i < chunk_frames; ++i) {
            size_t srcf = (p_->bgm_pos + i) % total_frames;
            for (int c = 0; c < ch; ++c) audio.pcm[i * ch + c] = p_->bgm.pcm[srcf * ch + c];
        }
        p_->bgm_pos = (p_->bgm_pos + chunk_frames) % total_frames;
        ++p_->stats.audio_steps;
    }
    // R12: one-shot vaw SE (banner + RIFF WAVE) mixed on top
    if (p_->have_se && !p_->vaw_se.pcm.empty()) {
        int ch = p_->vaw_se.channels > 0 ? p_->vaw_se.channels : 1;
        size_t total = p_->vaw_se.frames();
        if (audio.pcm.empty()) { audio.sample_rate = p_->vaw_se.sample_rate; audio.channels = ch; audio.pcm.assign(2205 * (size_t)ch, 0); }
        size_t n = std::min<size_t>(2205, total - p_->se_pos);
        int ach = audio.channels > 0 ? audio.channels : 1;
        for (size_t i = 0; i < n; ++i) for (int c = 0; c < ach; ++c) {
            int mix = audio.pcm[i * ach + c] + p_->vaw_se.pcm[(p_->se_pos + i) * ch + std::min(c, ch - 1)];
            audio.pcm[i * ach + c] = (int16_t)std::max(-32768, std::min(32767, mix));
        }
        p_->se_pos += n;
        ++p_->stats.se_steps;
        if (p_->se_pos >= total) { p_->have_se = false; p_->se_pos = 0; }
    }

    SoftSurface s;
    s.reset(kScreenW, kScreenH);
    if (p_->phase == 0) {
        s.clear(8, 4, 6, 255);
        if (p_->have_bg && !p_->title_bg.bgra.empty()) {
            int dw = p_->title_bg.width, dh = p_->title_bg.height;
            // full-screen background: scale to 1280x720 if needed
            if (dw == kScreenW && dh == kScreenH) s.blit_bgra(p_->title_bg, 0, 0, 255);
            else s.blit_bgra_scaled(p_->title_bg, 0, 0, kScreenW, kScreenH, 255);
        }
        for (const auto& b : p_->stats.buttons) {
            if (!b.loaded) continue;
            const Image* img = find_button_image(p_->button_imgs, b.name);
            if (!img) continue;
            s.blit_bgra_scaled(*img, b.x, b.y, b.w, b.h, 255);
        }
        // Fade-in from black over first 12 frames (gives real frame progression).
        if (p_->frames < 12) {
            p_->fade = p_->frames;
            int f = std::max(0, std::min(255, p_->frames * 21));
            for (size_t i = 0; i + 3 < s.rgba.size(); i += 4) {
                s.rgba[i] = (uint8_t)(s.rgba[i] * f / 255);
                s.rgba[i + 1] = (uint8_t)(s.rgba[i + 1] * f / 255);
                s.rgba[i + 2] = (uint8_t)(s.rgba[i + 2] * f / 255);
            }
        }
        if (p_->glyph) {
            SoftTextStyle st; st.size = 22; st.r = 255; st.g = 240; st.b = 230; st.shadow = true;
            soft_draw_text(s, p_->glyph, p_->title + "  [Black Cyc]  Enter: story text", 24, kScreenH - 34, kScreenW - 48, st, 1);
        }
    } else if (p_->phase == 2) {
        s.clear(10, 8, 12, 255);
        // R12: ta0.gpk tachie (bust) composited at the right side of the story page
        if (p_->have_bust && p_->bust_img.width > 0 && !p_->bust_img.bgra.empty()) {
            int dh = 560, dw = (int)((int64_t)p_->bust_img.width * dh / p_->bust_img.height);
            if (dw > 520) { dw = 520; dh = (int)((int64_t)p_->bust_img.height * dw / p_->bust_img.width); }
            s.blit_bgra_scaled(p_->bust_img, kScreenW - dw - 16, kScreenH - dh - 6, dw, dh, 170);
        }
        s.fill_rect(0, 0, kScreenW, 64, 56, 14, 18, 255);
        s.fill_rect(48, 82, kScreenW - 96, 2, 200, 70, 70, 255);
        if (p_->glyph) {
            SoftTextStyle h; h.size = 30; h.r = 250; h.g = 228; h.b = 210; h.shadow = true;
            soft_draw_text(s, p_->glyph, p_->title + " — SPT decoded story text (" + p_->stats.story_source + ")", 56, 16, kScreenW - 112, h, 1);
            size_t base = p_->story_page * 12;
            std::string body;
            for (size_t i = base; i < p_->story.size() && i < base + 12; ++i) { body += p_->story[i]; body += "\n"; }
            SoftTextStyle st; st.size = 22; st.r = 240; st.g = 232; st.b = 224; st.line_height = 36;
            soft_draw_text(s, p_->glyph, body, 64, 100, kScreenW - 128, st, 13);
            std::ostringstream fs;
            fs << "page " << (p_->story_page + 1) << "/" << ((p_->story.size() + 11) / 12)
               << "  strings=" << p_->stats.story_lines << "  chars=" << p_->stats.story_chars
               << "   [Space] next  [Enter] info  [Esc] title";
            SoftTextStyle f; f.size = 18; f.r = 210; f.g = 190; f.b = 190;
            soft_draw_text(s, p_->glyph, fs.str(), 56, kScreenH - 32, kScreenW - 112, f, 1);
        }
    } else if (p_->phase == 3) {
        // ---- R11: CG viewer: real event CG (ev0.gpk, PACKTYPE=8A PNG) + sc0/sm0 thumbnails ----
        s.clear(4, 4, 4, 255);
        if (p_->have_cg && p_->cg_image.width > 0 && !p_->cg_image.bgra.empty()) {
            int dw = p_->cg_image.width, dh = p_->cg_image.height;
            int tw = dw, th = dh;
            if ((int64_t)dw * kScreenH >= (int64_t)dh * kScreenW) th = (int)((int64_t)dh * kScreenW / dw);
            else tw = (int)((int64_t)dw * kScreenH / dh);
            if (tw > kScreenW) { tw = kScreenW; }
            if (th > kScreenH) { th = kScreenH; }
            s.blit_bgra_scaled(p_->cg_image, (kScreenW - tw) / 2, (kScreenH - th) / 2 - 12, tw, th, 255);
        } else {
            for (int y = 0; y < kScreenH; ++y) s.fill_rect(0, y, kScreenW, 1, 40, 8, 12, 255);
        }
        // thumbnail strip: decoded sc0/sm0 samples
        for (size_t i = 0; i < p_->cg_small.size() && i < 2; ++i) {
            const Image& im = p_->cg_small[i];
            int tw = 160, th = 120;
            int dx = kScreenW - (int)(i + 1) * (tw + 8) - 8, dy = 8;
            s.fill_rect(dx - 2, dy - 2, tw + 4, th + 4, 230, 230, 230, 255);
            s.blit_bgra_scaled(im, dx, dy, tw, th, 255);
        }
        if (p_->glyph) {
            std::ostringstream cs;
            cs << "CG " << p_->cg_name << "  " << p_->stats.cg_w << "x" << p_->stats.cg_h << "   ev0=" << p_->stats.ev0_members
               << " sc0=" << p_->stats.sc0_members << " sm0=" << p_->stats.sm0_members << "   decoded=" << p_->stats.cg_decoded << " failed=" << p_->stats.cg_failed;
            SoftTextStyle st; st.size = 22; st.r = 255; st.g = 236; st.b = 220; st.shadow = true;
            soft_draw_text(s, p_->glyph, cs.str(), 24, kScreenH - 42, kScreenW - 48, st, 1);
            SoftTextStyle h2; h2.size = 18; h2.r = 210; h2.g = 190; h2.b = 190;
            soft_draw_text(s, p_->glyph, "[C] back to title  (real ev0.gpk CG via DWQ PACKTYPE=8A/PNG)", 24, kScreenH - 20, kScreenW - 48, h2, 1);
        }
    } else {
        s.clear(22, 14, 16, 255);
        s.fill_rect(60, 60, kScreenW - 120, 3, 190, 60, 60, 255);
        if (p_->glyph) {
            SoftTextStyle h; h.size = 40; h.r = 250; h.g = 225; h.b = 200; h.shadow = true;
            soft_draw_text(s, p_->glyph, p_->title, 80, 86, kScreenW - 160, h, 1);
            SoftTextStyle st; st.size = 24; st.r = 235; st.g = 225; st.b = 220; st.line_height = 38;
            std::ostringstream os;
            os << "\xE2\x96\xB6 " << p_->title << " / " << p_->stats.company << "\n";
            os << "GPK: " << p_->stats.gpk_packs << " packs, " << p_->stats.gpk_entries << " entries\n";
            os << "VPK: " << p_->stats.vpk_packs << " packs, " << p_->stats.vpk_entries << " entries, BGM peak " << p_->stats.title_bgm_peak << "\n";
            os << "Xtx configs: " << p_->stats.xtx_files << " files, " << p_->stats.xtx_lines << " lines\n";
            os << "SPT: xorFF decoded " << p_->stats.spt_files_decoded << " files/" << p_->stats.spt_bytes_decoded
               << " B, story strings " << p_->stats.story_lines << " chars " << p_->stats.story_chars << " (VM not executed)\n";
            os << "SPT image: header=" << p_->stats.spt_header_ok << "/" << p_->stats.spt_files_decoded << " entries=" << p_->stats.spt_entry_words
               << " tags[6666,5555,4444,3333,5556,2222]=" << p_->stats.spt_tag_6666 << "," << p_->stats.spt_tag_5555 << "," << p_->stats.spt_tag_4444 << ","
               << p_->stats.spt_tag_3333 << "," << p_->stats.spt_tag_5556 << "," << p_->stats.spt_tag_2222 << " strrefs=" << p_->stats.spt_string_refs << "\n";
            os << "R11 vars=" << p_->stats.var_names << " cmds=" << p_->stats.command_defs << " funcs=" << p_->stats.function_defs
               << " | GPK ev0=" << p_->stats.ev0_members << " sc0=" << p_->stats.sc0_members << " sm0=" << p_->stats.sm0_members
               << " bg0=" << p_->stats.bg0_members << " ta0=" << p_->stats.ta0_members << " cg_decoded=" << p_->stats.cg_decoded << "\n";
            os << "R12: wgq=" << p_->stats.wgq_files << " decoded=" << p_->stats.wgq_decoded << " frames=" << p_->stats.wgq_frames << " peak=" << p_->stats.wgq_peak
               << " | mml=" << p_->stats.mml_files << " playlist=" << p_->stats.mml_playlist.size()
               << " | vaw=" << p_->stats.vaw_files << " se=" << p_->stats.vaw_sample << " peak=" << p_->stats.vaw_peak
               << " | ta0_bust=" << p_->stats.bust_member << " " << p_->stats.bust_w << "x" << p_->stats.bust_h
               << " | spt_stmts=" << p_->stats.spt_stmt_records << " cmd=" << p_->stats.spt_stmt_cmd << " ctrl=" << p_->stats.spt_stmt_ctrl << "\n";
            os << "[C] CG viewer  Esc: back to title";
            soft_draw_text(s, p_->glyph, os.str(), 84, 150, kScreenW - 180, st, 12);
        }
    }
    s.to_frame(frame);
    return true;
}

}  // namespace vgemu

#include "vgemu/engine.h"
namespace vgemu {
REGISTER_ENGINE(BlackCycEngine, "blackcyc", "Black Cyc (SaDistic BlooD)");
}  // namespace vgemu
