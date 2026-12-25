// Moonreel core — Black Cyc engine adapter (implementation).
// Clean-room C++17; container facts from game data + GARbro MIT docs
// (ArcGPK.cs / ArcVPK.cs / ImageDWQ.cs, Copyright (C) 2015-2017 morkt).
#include "vgemu/blackcyc_engine.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <sstream>

#include "vgemu/audio.h"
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

    void addlog(const std::string& s) { log += s; log += "\n"; }
};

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

    // ---- R10: .spt obfuscation = XOR 0xFF; harvest the string heap as story text ----
    p_->story.clear();
    p_->story_page = 0;
    {
        static const char* kSptFiles[] = {"spt/SDB_S01.spt", "spt/SDB_backscript.spt", "spt/sys.spt"};
        for (const char* rel : kSptFiles) {
            if (!p_->src.read_file(rel, buf) || buf.empty()) continue;
            ++p_->stats.spt_files_decoded;
            p_->stats.spt_bytes_decoded += buf.size();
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

void BlackCycEngine::input(int key, bool down) {
    if (!down) return;
    // key codes follow harness: 13/0x0d Enter, 27 Esc, 32 Space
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
    if (p_->have_bgm && !p_->bgm.pcm.empty()) {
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
            os << "Esc: back to title";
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
