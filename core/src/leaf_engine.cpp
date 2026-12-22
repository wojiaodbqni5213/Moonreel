// Moonreel core — Leaf / AQUAPLUS engine adapter (implementation).
// Clean-room C++17; facts from GARbro Leaf (MIT, Copyright (C) morkt) and
// retail data analysis. No code copied.
#include "vgemu/leaf_engine.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <sstream>

#include "vgemu/fsutil.h"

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

uint32_t rd32le(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
uint32_t rd32be(const uint8_t* p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
int seek64(FILE* f, int64_t off) {
#ifdef _WIN32
    return _fseeki64(f, off, SEEK_SET);
#else
    return fseeko(f, (off_t)off, SEEK_SET);
#endif
}

std::string lower_ascii(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}
bool ends_with_ci(const std::string& s, const std::string& suf) {
    if (s.size() < suf.size()) return false;
    return lower_ascii(s.substr(s.size() - suf.size())) == lower_ascii(suf);
}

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

// GARbro LzssStream parameters: 0x1000 ring, initial pos 0xFEE, LSB-first flags.
bool lzss_unpack(const uint8_t* src, size_t n, std::vector<uint8_t>& out, size_t maxout) {
    out.clear();
    uint8_t frame[0x1000];
    memset(frame, 0, sizeof(frame));
    int fp = 0xFEE;
    size_t i = 0;
    while (i < n && out.size() < maxout) {
        uint8_t ctl = src[i++];
        for (int bit = 0; bit < 8 && i < n && out.size() < maxout; ++bit) {
            if (ctl & (1u << bit)) {
                uint8_t b = src[i++];
                frame[fp++ & 0xFFF] = b;
                out.push_back(b);
            } else {
                if (i + 1 >= n) return !out.empty();
                uint8_t lo = src[i], hi = src[i + 1]; i += 2;
                int off = ((hi & 0xF0) << 4) | lo;
                int cnt = 3 + (hi & 0x0F);
                for (int k = 0; k < cnt && out.size() < maxout; ++k) {
                    uint8_t v = frame[off++ & 0xFFF];
                    frame[fp++ & 0xFFF] = v;
                    out.push_back(v);
                }
            }
        }
    }
    return !out.empty();
}

bool has_wide(const std::string& utf8) {
    for (unsigned char c : utf8) if (c >= 0x80) return true;
    return false;
}

std::string trim_str(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n' || s[a] == 0)) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n' || s[b - 1] == 0)) --b;
    return s.substr(a, b - a);
}

// Strict decode a byte run with game_config (explicit encoding) or auto-detect.
#ifdef _WIN32
// Strict CP932 to UTF-8; returns false on any invalid sequence.
bool cp932_strict_utf8(const uint8_t* p, size_t n, std::string& out) {
    int wn = MultiByteToWideChar(932, MB_ERR_INVALID_CHARS, (const char*)p, (int)n, nullptr, 0);
    if (wn <= 0) return false;
    std::wstring w((size_t)wn, wchar_t(0));
    if (MultiByteToWideChar(932, MB_ERR_INVALID_CHARS, (const char*)p, (int)n, &w[0], wn) <= 0) return false;
    for (wchar_t c : w) if (c < 0x20 && c != 9 && c != 10 && c != 13) return false;
    int un = WideCharToMultiByte(CP_UTF8, 0, w.data(), wn, nullptr, 0, nullptr, nullptr);
    if (un <= 0) return false;
    out.assign((size_t)un, char(0));
    WideCharToMultiByte(CP_UTF8, 0, w.data(), wn, &out[0], un, nullptr, nullptr);
    return true;
}
#endif

bool decode_run(const VgemuConfig& cfg, const uint8_t* p, size_t n, std::string& out) {
    if (n < 4) return false;
    bool any_hi = false;
    for (size_t i = 0; i < n; ++i) if (p[i] >= 0x80) any_hi = true;
    if (!any_hi) return false;
    // Auto mode: WHITE ALBUM PC scripts are Shift-JIS (CP932); GBK also accepts
    // most SJIS byte pairs, so prefer strict CP932 when no encoding was configured.
    if (!cfg.text.has_encoding) {
#ifdef _WIN32
        std::string sj;
        if (cp932_strict_utf8(p, n, sj) && has_wide(sj)) { out.swap(sj); return true; }
#endif
    }
    TextEncoding used = TextEncoding::Unknown;
    std::string err;
    if (game_config_decode_text(cfg, p, n, out, &used, &err)) { if (has_wide(out)) return true; }
    return false;
}

// Extract human-readable runs from binary script data (WA1 .MES.BIN).
void extract_runs(const VgemuConfig& cfg, const std::vector<uint8_t>& data, std::vector<std::string>& out, LeafStats& st, size_t max_lines) {
    size_t i = 0;
    std::vector<uint8_t> buf;
    auto flush = [&]() {
        if (buf.size() >= 4 && out.size() < max_lines) {
            std::string u;
            if (decode_run(cfg, buf.data(), buf.size(), u)) {
                std::string t = trim_str(u);
                if (t.size() >= 2) { out.push_back(t); ++st.text_lines; st.text_chars += (int)t.size(); }
            } else if (buf.size() >= 8) {
                // try trimming one leading binary byte and retry
                if (decode_run(cfg, buf.data() + 1, buf.size() - 1, u)) {
                    std::string t = trim_str(u);
                    if (t.size() >= 2) { out.push_back(t); ++st.text_lines; st.text_chars += (int)t.size(); }
                } else ++st.decode_failed;
            }
        }
        buf.clear();
    };
    for (; i < data.size() && out.size() < max_lines; ++i) {
        uint8_t c = data[i];
        if (c == 0 || c == 0x0A || c == 0x0D || c == 0x09 || c < 0x20 || c == 0x7F) { flush(); continue; }
        buf.push_back(c);
        if (buf.size() >= 600) flush();
    }
    flush();
}

// ---------------- WA1 "Filename" container -----------------------------------
struct Wa1Container {
    std::string path;
    std::vector<std::string> names;
    std::vector<uint32_t> offsets, sizes;
    uint64_t pack_pos = 0;
};

bool open_wa1(FILE* f, const std::string& path, Wa1Container& c, std::string* err) {
    uint8_t hdr[12];
    if (fread(hdr, 1, 12, f) != 12 || memcmp(hdr, "Filename", 8) != 0) { if (err) *err = "not Filename container"; return false; }
    // u32 at 0x08 = absolute end of names region; u32 at 0x0C = count*4 (offset of first name relative to 12)
    uint32_t names_end_abs = rd32be(hdr + 8);
    uint8_t first4[4];
    if (fread(first4, 1, 4, f) != 4) { if (err) *err = "short table"; return false; }
    uint32_t first = rd32be(first4);
    if (first == 0 || first % 4 != 0 || first > 64u * 1024 * 1024) { if (err) *err = "bad first offset"; return false; }
    uint32_t count = first / 4;
    if (count == 0 || count > 500000) { if (err) *err = "bad count"; return false; }
    std::vector<uint8_t> tbl((size_t)count * 4);
    memcpy(tbl.data(), first4, 4);
    if (fread(tbl.data() + 4, 1, tbl.size() - 4, f) != tbl.size() - 4) { if (err) *err = "short offset table"; return false; }
    (void)names_end_abs;
    std::vector<uint32_t> rel(count);
    uint32_t max_rel = 0;
    for (uint32_t i = 0; i < count; ++i) { rel[i] = rd32be(tbl.data() + (size_t)i * 4); max_rel = std::max(max_rel, rel[i]); }
    // names blob spans from rel[0] up to max_rel + name length; read generously.
    size_t names_len = max_rel + 512;
    std::vector<uint8_t> blob(names_len);
    if (seek64(f, 12) != 0) {}
    if (fread(blob.data(), 1, names_len, f) != names_len) { if (err) *err = "short name blob"; return false; }
    size_t names_end = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (rel[i] >= names_len) { if (err) *err = "name offset out of range"; return false; }
        size_t s = rel[i], e = s;
        while (e < names_len && blob[e] != 0) ++e;
        c.names.push_back(std::string((const char*)blob.data() + s, e - s));
        names_end = std::max(names_end, e + 1);
    }
    // locate "Pack    " right after the names blob
    FILE* pk = open_file_utf8(path, "rb");
    if (!pk) { if (err) *err = "reopen failed"; return false; }
    uint64_t pos = (uint64_t)12 + (names_end > 32 ? names_end - 32 : 0);
    if (seek64(pk, (int64_t)pos) != 0) { fclose(pk); if (err) *err = "seek failed"; return false; }
    std::vector<uint8_t> window((size_t)count * 8 + 96);
    size_t wn = fread(window.data(), 1, window.size(), pk);
    size_t found = std::string::npos;
    for (size_t i = 0; i + 16 <= wn; ++i) {
        if (memcmp(window.data() + i, "Pack    ", 8) != 0) continue;
        if (i + 16 + (size_t)count * 8 > wn) continue;
        uint32_t blob_off = rd32be(window.data() + i + 8), pcnt = rd32be(window.data() + i + 12);
        if (pcnt == count && blob_off >= 16) { found = pos + i; break; }
    }
    fclose(pk);
    if (found == std::string::npos) { if (err) *err = "Pack table not found"; return false; }
    c.pack_pos = found;
    c.offsets.resize(count); c.sizes.resize(count);
    if (seek64(f, (int64_t)(found + 16)) != 0) { if (err) *err = "seek pack failed"; return false; }
    std::vector<uint8_t> pairs((size_t)count * 8);
    if (fread(pairs.data(), 1, pairs.size(), f) != pairs.size()) { if (err) *err = "short pack table"; return false; }
    for (uint32_t i = 0; i < count; ++i) { c.offsets[i] = rd32be(pairs.data() + (size_t)i * 8); c.sizes[i] = rd32be(pairs.data() + (size_t)i * 8 + 4); }
    c.path = path;
    return true;
}

// WA2 KCAP v2
struct KcapEntry { std::string name; int packed = 0; uint32_t unp = 0, off = 0, size = 0; };
struct KcapArchive { std::string path; uint32_t base = 0; std::vector<KcapEntry> entries; };

bool open_kcap(const std::string& path, KcapArchive& arc) {
    std::vector<uint8_t> file;
    if (!read_file_utf8(path, file) || file.size() < 0x40) return false;
    if (memcmp(file.data(), "KCAP", 4) != 0) return false;
    uint32_t count = 0, idxoff = 0, esz = 0, base = 0;
    // v2: count@0x0C, index@0x10, entries 0x2C, first payload at 0x10+count*0x2C
    uint32_t c2 = rd32le(file.data() + 0x0C), first2 = rd32le(file.data() + 0x34);
    if (c2 > 0 && c2 < 2000000 && (uint64_t)c2 * 0x2C + 0x10 == first2) { count = c2; idxoff = 0x10; esz = 0x2C; }
    else {
        uint32_t c0 = rd32le(file.data() + 4), f0 = rd32le(file.data() + 0x20);
        if (c0 > 0 && c0 < 2000000 && (uint64_t)c0 * 0x20 + 8 == f0) { count = c0; idxoff = 8; esz = 0x20; }
        else return false;
    }
    arc.path = path;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* p = file.data() + idxoff + (size_t)i * esz;
        KcapEntry e;
        if (esz == 0x2C) {
            e.packed = rd32le(p) != 0;
            size_t nl = 0; while (nl < 24 && p[4 + nl]) ++nl;
            e.name = std::string((const char*)p + 4, nl);
            e.unp = rd32le(p + 0x20); e.off = rd32le(p + 0x24); e.size = rd32le(p + 0x28);
        } else {
            e.packed = 1;
            size_t nl = 0; while (nl < 24 && p[nl]) ++nl;
            e.name = std::string((const char*)p, nl);
            e.off = rd32le(p + 0x18); e.size = rd32le(p + 0x1C); e.unp = 0;
        }
        arc.entries.push_back(e);
    }
    (void)base; (void)rd32le;
    return true;
}

}  // namespace

struct LeafEngine::Impl {
    std::string root;
    bool started = false, exited = false;
    std::string err, log;
    LeafStats stats;
    VgemuConfig cfg;
    std::vector<std::string> lines;
    SoftGlyphRaster glyph;
    int phase = 0, frames = 0;
    int pointer_x = 0, pointer_y = 0;
};

LeafEngine::LeafEngine() : p_(new Impl()) {}
LeafEngine::~LeafEngine() = default;
void LeafEngine::set_glyph_raster(SoftGlyphRaster raster) { p_->glyph = std::move(raster); }
const LeafStats& LeafEngine::stats() const { return p_->stats; }
const std::string& LeafEngine::log_text() const { return p_->log; }
const std::vector<std::string>& LeafEngine::text_lines() const { return p_->lines; }
int LeafEngine::phase() const { return p_->phase; }
bool LeafEngine::exited() const { return p_->exited; }
std::string LeafEngine::last_error() const { return p_->err; }

int LeafEngine::probe(const GameSource& src) const {
    std::vector<uint8_t> b;
    if (src.read_file("Data/Game/Script.sdat", b) && b.size() > 16 && memcmp(b.data(), "Filename", 8) == 0) return 100;
    if (src.read_file("Script.sdat", b) && b.size() > 16 && memcmp(b.data(), "Filename", 8) == 0) return 100;
    if (src.read_file("grp.pak", b) && b.size() > 0x40 && memcmp(b.data(), "KCAP", 4) == 0) return 100;
    // textual containers only (e.g. Data/Game/AMP.pck) → lower confidence
    if (src.read_file("Data/Game/AMP.pck", b) && b.size() > 16 && memcmp(b.data(), "Filename", 8) == 0) return 70;
    return 0;
}

bool LeafEngine::start(const GameSource& src, std::string* err) {
    p_->root = src.root; p_->err.clear(); p_->log.clear(); p_->stats = LeafStats(); p_->lines.clear(); p_->phase = 0; p_->frames = 0;
    if (!load_vgemu_config(src.root, p_->cfg)) { p_->err = std::string("vgemu_config: ") + p_->cfg.error; if (err) *err = p_->err; return false; }
    p_->stats.encoding = p_->cfg.text.encoding_name.empty() ? "auto(GBK/CP932)" : p_->cfg.text.encoding_name;
    p_->log += "[config] encoding=" + p_->stats.encoding + " strict=" + (p_->cfg.text.has_encoding ? "1" : "0") + "\n";

    // ---- WA2 (KCAP) -----------------------------------------------------------
    KcapArchive grp;
    std::string grp_path = src.root + "/grp.pak";
    if (path_exists_utf8(grp_path) && open_kcap(grp_path, grp)) {
        p_->stats.mode = "WA2";
        p_->stats.title = "WHITE ALBUM2";
        std::vector<DirEntry> list;
        list_dir_utf8(src.root, list);
        std::vector<std::string> paks;
        for (const auto& d : list) if (!d.is_dir && ends_with_ci(d.name, ".pak")) paks.push_back(d.name);
        int total_entries = 0;
        std::string script_pak;
        for (const auto& n : paks) {
            std::string path = src.root + "/" + n;
            KcapArchive a;
            bool ok = (n == "grp.pak") ? (a = grp, true) : open_kcap(path, a);
            if (!ok) { p_->log += "skip non-KCAP " + n + "\n"; continue; }
            ++p_->stats.containers;
            total_entries += (int)a.entries.size();
            int n_txt = 0, n_tga = 0, n_bmp = 0, n_audio = 0;
            for (const auto& e : a.entries) {
                if (ends_with_ci(e.name, ".txt")) ++n_txt;
                else if (ends_with_ci(e.name, ".tga")) { ++n_tga; ++p_->stats.tga_headers; }
                else if (ends_with_ci(e.name, ".bmp")) ++n_bmp;
                else if (ends_with_ci(e.name, ".ogg") || ends_with_ci(e.name, ".wav")) ++n_audio;
            }
            p_->stats.audio_entries += n_audio;
            if (n_txt > 0) { script_pak = path; p_->stats.script_entries += n_txt; }
            p_->log += "KCAP " + n + " entries=" + std::to_string(a.entries.size()) + " txt=" + std::to_string(n_txt) + " tga=" + std::to_string(n_tga) + " bmp=" + std::to_string(n_bmp) + " audio=" + std::to_string(n_audio) + "\n";
        }
        p_->stats.entries = total_entries;
        // decode LSCR text scripts
        if (!script_pak.empty()) {
            KcapArchive sp;
            if (open_kcap(script_pak, sp)) {
                int decoded_entries = 0;
                for (const auto& e : sp.entries) {
                    if (!ends_with_ci(e.name, ".txt")) continue;
                    if (p_->lines.size() >= 4000) break;
                    FILE* f = open_file_utf8(sp.path, "rb");
                    if (!f) break;
                    std::vector<uint8_t> raw(e.size);
                    bool ok = seek64(f, (int64_t)e.off) == 0 && fread(raw.data(), 1, e.size, f) == e.size;
                    fclose(f);
                    if (!ok || raw.size() < 8) { ++p_->stats.decode_failed; continue; }
                    uint32_t hdr_unp = rd32le(raw.data() + 4), hdr_sz = rd32le(raw.data());
                    (void)hdr_sz;
                    std::vector<uint8_t> plain;
                    size_t maxout = hdr_unp > 0 && hdr_unp < 16 * 1024 * 1024 ? hdr_unp : 8 * 1024 * 1024;
                    if (e.packed) { if (!lzss_unpack(raw.data() + 8, raw.size() - 8, plain, maxout)) { ++p_->stats.decode_failed; continue; } }
                    else plain.assign(raw.begin() + 8, raw.end());
                    ++decoded_entries;
                    std::string utf8 = cp932_to_utf8(plain.data(), plain.size());
                    // split on ',' and newlines; keep tokens with wide characters (real dialogue/names)
                    size_t pos = 0;
                    while (pos < utf8.size() && p_->lines.size() < 4000) {
                        size_t q = utf8.find_first_of(",\n\r", pos);
                        if (q == std::string::npos) q = utf8.size();
                        std::string tok = trim_str(utf8.substr(pos, q - pos));
                        if (tok.size() >= 2 && has_wide(tok)) {
                            // strip surrounding control chars / markers
                            p_->lines.push_back(tok);
                            ++p_->stats.text_lines;
                            p_->stats.text_chars += (int)tok.size();
                        }
                        pos = q + 1;
                    }
                }
                p_->stats.text_entries = decoded_entries;
            }
        }
        p_->log += "text entries=" + std::to_string(p_->stats.text_entries) + " lines=" + std::to_string(p_->stats.text_lines) + " chars=" + std::to_string(p_->stats.text_chars) + " failed=" + std::to_string(p_->stats.decode_failed) + "\n";
    } else {
        // ---- WA1 ("Filename" container) ---------------------------------------
        std::string base = src.root + "/Data/Game";
        if (!path_exists_utf8(base + "/Script.sdat")) base = src.root;
        if (!path_exists_utf8(base + "/Script.sdat")) { p_->err = "no Leaf data found (Script.sdat / grp.pak)"; if (err) *err = p_->err; return false; }
        p_->stats.mode = "WA1";
        p_->stats.title = "WHITE ALBUM";
        std::string script_path = path_exists_utf8(base + "/Script_c.sdat") ? base + "/Script_c.sdat" : base + "/Script.sdat";
        bool patched_cn = script_path != base + "/Script.sdat";
        p_->log += std::string("script container: ") + (patched_cn ? "Script_c.sdat (CHS)" : "Script.sdat") + "\n";

        // inventory all Filename containers in Data/Game
        std::vector<DirEntry> list;
        list_dir_utf8(base, list);
        for (const auto& d : list) {
            if (d.is_dir) continue;
            if (!ends_with_ci(d.name, ".sdat") && !ends_with_ci(d.name, ".pck")) continue;
            std::string path = base + "/" + d.name;
            FILE* f = open_file_utf8(path, "rb");
            if (!f) continue;
            Wa1Container c; std::string e;
            if (open_wa1(f, path, c, &e)) {
                ++p_->stats.containers;
                p_->stats.entries += (int)c.names.size();
                p_->log += "container " + d.name + " entries=" + std::to_string(c.names.size()) + "\n";
            }
            fclose(f);
        }
        // movie listing (record only): Data/Movie/*.pam
        std::vector<DirEntry> mlist;
        if (list_dir_utf8(src.root + "/Data/Movie", mlist)) {
            for (const auto& d : mlist) if (!d.is_dir && ends_with_ci(d.name, ".pam")) ++p_->stats.movie_files;
        }
        p_->log += "movies(.pam)=" + std::to_string(p_->stats.movie_files) + "\n";

        // decode Script.mes entries
        FILE* f = open_file_utf8(script_path, "rb");
        if (!f) { p_->err = "cannot open script container"; if (err) *err = p_->err; return false; }
        Wa1Container sc; std::string e;
        if (!open_wa1(f, script_path, sc, &e)) { fclose(f); p_->err = "Script parse: " + e; if (err) *err = p_->err; return false; }
        int mes_total = 0, mes_decoded = 0;
        for (size_t i = 0; i < sc.names.size(); ++i) {
            if (!ends_with_ci(sc.names[i], ".mes.bin")) continue;
            ++mes_total;
            if (p_->lines.size() >= 4000) continue;
            uint64_t abs = sc.pack_pos + sc.offsets[i];
            std::vector<uint8_t> data(sc.sizes[i]);
            if (seek64(f, (int64_t)abs) != 0 || fread(data.data(), 1, data.size(), f) != data.size()) { ++p_->stats.decode_failed; continue; }
            size_t before = p_->lines.size();
            extract_runs(p_->cfg, data, p_->lines, p_->stats, 4000);
            if (p_->lines.size() > before) ++mes_decoded;
        }
        fclose(f);
        p_->stats.script_entries = mes_total;
        p_->stats.text_entries = mes_decoded;
        p_->log += "MES.BIN=" + std::to_string(mes_total) + " decoded=" + std::to_string(mes_decoded) + " lines=" + std::to_string(p_->stats.text_lines) + " chars=" + std::to_string(p_->stats.text_chars) + " decode_failed=" + std::to_string(p_->stats.decode_failed) + "\n";
    }
    for (size_t i = 0; i < p_->lines.size() && i < 8; ++i) p_->stats.text_sample.push_back(p_->lines[i]);
    p_->started = true;
    if (err) err->clear();
    return true;
}

std::string LeafEngine::debug_text_report() const {
    std::ostringstream os;
    os << "# " << p_->stats.mode << " " << p_->stats.title << " lines=" << p_->lines.size() << "\n";
    for (size_t i = 0; i < p_->lines.size() && i < 400; ++i) os << i << "\t" << p_->lines[i] << "\n";
    return os.str();
}

void LeafEngine::input(int key, bool down) {
    if (!down) return;
    if (key == 13 || key == 32 || key == 10) p_->phase = 1 - p_->phase;
    else if (key == 27) p_->phase = 0;
}
void LeafEngine::set_pointer(int x, int y) { p_->pointer_x = x; p_->pointer_y = y; }

bool LeafEngine::step(Frame& frame, AudioChunk& audio) {
    if (!p_->started) return false;
    ++p_->frames;
    audio = AudioChunk();
    SoftSurface s; s.reset(kScreenW, kScreenH);
    // WHITE ALBUM themed gradient-like bands (no art decoder yet)
    s.clear(16, 22, 40, 255);
    s.fill_rect(0, 0, kScreenW, 96, 28, 42, 78, 255);
    s.fill_rect(64, 110, kScreenW - 128, 2, 220, 226, 240, 255);
    if (p_->glyph) {
        SoftTextStyle h; h.size = 40; h.r = 245; h.g = 248; h.b = 255; h.shadow = true;
        std::string title = p_->stats.title + "  [" + p_->stats.mode + " / Leaf]";
        soft_draw_text(s, p_->glyph, title, 72, 28, kScreenW - 144, h, 1);
        SoftTextStyle st; st.size = 24; st.r = 232; st.g = 236; st.b = 245; st.line_height = 38;
        if (p_->phase == 0) {
            std::ostringstream os;
            os << "containers=" << p_->stats.containers << "  entries=" << p_->stats.entries << "  script_entries=" << p_->stats.script_entries << "\n";
            os << "text_entries=" << p_->stats.text_entries << "  text_lines=" << p_->stats.text_lines << "  chars=" << p_->stats.text_chars << "  decode_failed=" << p_->stats.decode_failed << "\n";
            os << "tga/BMP images=" << p_->stats.tga_headers << "  audio entries=" << p_->stats.audio_entries << "  movies(.pam)=" << p_->stats.movie_files << "\n\n";
            for (size_t i = 0; i < p_->lines.size() && i < 4; ++i) { os << p_->lines[i]; os << "\n"; }
            os << "\nEnter: 正文文本  Esc: 返回";
            soft_draw_text(s, p_->glyph, os.str(), 72, 140, kScreenW - 144, st, 12);
        } else {
            std::string body;
            for (size_t i = 0; i < p_->lines.size() && i < 13; ++i) { body += p_->lines[i]; body += "\n"; }
            soft_draw_text(s, p_->glyph, body, 72, 132, kScreenW - 144, st, 13);
        }
    }
    s.to_frame(frame);
    return true;
}

}  // namespace vgemu

#include "vgemu/engine.h"
namespace vgemu {
REGISTER_ENGINE(LeafEngine, "leaf", "Leaf / AQUAPLUS (WHITE ALBUM)");
}  // namespace vgemu
