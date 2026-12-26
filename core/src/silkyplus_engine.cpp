// Moonreel core — Silky's PLUS engine adapter (implementation).
// Clean-room C++17 from retail-data analysis; see header for format facts.
#include "vgemu/silkyplus_engine.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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
std::string lower_ascii(std::string s) { for (char& c : s) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a'); return s; }
std::string trim_str(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}
std::string cp932_to_utf8(const uint8_t* data, size_t size) {
#ifdef _WIN32
    if (size == 0) return {};
    int wn = MultiByteToWideChar(932, 0, (const char*)data, (int)size, nullptr, 0);
    if (wn <= 0) return std::string((const char*)data, size);
    std::wstring w((size_t)wn, wchar_t(0));
    MultiByteToWideChar(932, 0, (const char*)data, (int)size, &w[0], wn);
    int un = WideCharToMultiByte(CP_UTF8, 0, w.data(), wn, nullptr, 0, nullptr, nullptr);
    if (un <= 0) return std::string((const char*)data, size);
    std::string out((size_t)un, char(0));
    WideCharToMultiByte(CP_UTF8, 0, w.data(), wn, &out[0], un, nullptr, nullptr);
    return out;
#else
    return std::string((const char*)data, size);
#endif
}

// ---------------------------------------------------------------------------
// LZSS (recovered from fuyukuru.exe decoder at 0x4af4c4)
// ---------------------------------------------------------------------------
constexpr uint32_t kRingSize = 4096;
constexpr uint32_t kRingMask = kRingSize - 1;
constexpr uint32_t kRingStart = 0xfee;

bool lzss_decode(const uint8_t* src, size_t n, uint8_t* dst, size_t out_size, size_t* used = nullptr) {
    uint8_t ring[kRingSize];
    memset(ring, 0, sizeof(ring));
    uint32_t r = kRingStart;
    size_t p = 0, o = 0;
    uint32_t flag = 0;
    while (o < out_size) {
        flag >>= 1;
        if ((flag & 0x100u) == 0) {
            if (p >= n) break;
            flag = 0xff00u | (uint32_t)src[p++];
        }
        if (p >= n) break;
        if (flag & 1u) {
            uint8_t b = src[p++];
            dst[o++] = b;
            ring[r] = b;
            r = (r + 1) & kRingMask;
        } else {
            if (p + 1 >= n) break;
            uint32_t b0 = src[p], b1 = src[p + 1];
            p += 2;
            uint32_t idx = ((b1 & 0xf0u) << 4) | b0;
            uint32_t len = (b1 & 0x0fu) + 3;
            for (uint32_t k = 0; k < len && o < out_size; ++k) {
                uint8_t ch = ring[(idx + k) & kRingMask];
                dst[o++] = ch;
                ring[r] = ch;
                r = (r + 1) & kRingMask;
            }
        }
    }
    if (used) *used = p;
    return o == out_size;
}

// ---------------------------------------------------------------------------
// CP932 text harvesting out of decoded .MES bytecode (heuristic, not a VM)
// ---------------------------------------------------------------------------
bool sjis_is_text(uint8_t a, uint8_t b) {
    if (a == 0x81 && b >= 0x40 && b <= 0xac) return true;   // punctuation / symbols
    if (a == 0x81 && b >= 0xb8 && b <= 0xfc) return true;   // more symbols
    if (a == 0x82 && b >= 0x4f && b <= 0xf1) return true;   // fullwidth digits/latin, hiragana
    if (a == 0x83 && b >= 0x40 && b <= 0x96) return true;   // katakana
    if (a == 0x83 && b >= 0x9f && b <= 0xf6) return true;   // katakana ext
    if (a == 0x84 && b >= 0x40 && b <= 0x91) return true;   // greek / cyrillic
    if (a == 0x85 && b >= 0x40 && b <= 0x86) return true;   // box drawing
    if (a == 0x87 && b >= 0x40 && b <= 0x8d) return true;
    if (a >= 0x88 && a <= 0x9f && b >= 0x40 && b <= 0xfc) return true;   // JIS level 1 kanji
    if (a >= 0xe0 && a <= 0xea && b >= 0x40 && b <= 0xfc) return true;   // JIS level 2 kanji
    return false;
}
bool is_ascii_sep(uint8_t c) { return c == 0x20 || c == 0x2e || c == 0x2c || c == 0x2d || c == 0x21 || c == 0x3f; }
bool is_inline_control(uint8_t c) {
    switch (c) {
        case 0x00: case 0x01: case 0x02: case 0x0a: case 0x0b: case 0x0c: case 0x0f:
        case 0x15: case 0x17: case 0x18: case 0x1a: case 0x1b: case 0x1c: case 0x1d:
        case 0x1e: case 0x1f: case 0x27: case 0x2b: case 0x49: case 0x4b: case 0x4c: case 0x52:
            return true;
        default: return false;
    }
}
bool starts_text(const uint8_t* d, size_t n, size_t i) {
    if (i >= n) return false;
    uint8_t c = d[i];
    if (is_ascii_sep(c)) return true;
    if (c >= 0xa1 && c <= 0xdf) return true;
    return i + 1 < n && sjis_is_text(c, d[i + 1]);
}

void harvest_text(const uint8_t* d, size_t n, std::vector<std::string>& out) {
    std::string cur;
    int text_chars = 0;
    auto flush = [&]() {
        if (text_chars >= 6 && !cur.empty()) {
            size_t a = 0;
            while (a <= cur.size()) {
                size_t b = cur.find('\n', a);
                if (b == std::string::npos) b = cur.size();
                std::string part = trim_str(cur.substr(a, b - a));
                if (!part.empty() && part.size() >= 2) out.push_back(part);
                if (b >= cur.size()) break;
                a = b + 1;
            }
        }
        cur.clear();
        text_chars = 0;
    };
    size_t i = 0;
    while (i < n) {
        uint8_t c = d[i];
        if (is_ascii_sep(c)) { cur.push_back((char)c); ++text_chars; ++i; continue; }
        if (c >= 0xa1 && c <= 0xdf) { cur += cp932_to_utf8(d + i, 1); ++text_chars; ++i; continue; }
        if (i + 1 < n && sjis_is_text(c, d[i + 1])) { cur += cp932_to_utf8(d + i, 2); ++text_chars; i += 2; continue; }
        if (text_chars >= 3 && is_inline_control(c) && starts_text(d, n, i + 1)) {
            if (c == 0x0a) cur.push_back('\n');
            ++i;
            continue;
        }
        flush();
        ++i;
    }
    flush();
}

// ---------------------------------------------------------------------------
// AKB texture tile
// ---------------------------------------------------------------------------
struct AkbImage {
    int w = 0, h = 0, ox = 0, oy = 0;
    bool rgb24 = false;
    std::vector<uint8_t> rgba;  // R,G,B,A; reconstructed (not mirrored)
    bool valid() const { return w > 0 && h > 0 && rgba.size() == (size_t)w * h * 4; }
};

bool decode_akb(const std::vector<uint8_t>& buf, AkbImage& img, std::string* why) {
    auto fail = [&](const char* m) { if (why) *why = m; return false; };
    if (buf.size() < 0x20) return fail("short header");
    int hdr = 0;
    if (memcmp(buf.data(), "AKB ", 4) == 0) hdr = 0x20;
    else if (memcmp(buf.data(), "AKB+", 4) == 0) hdr = 0x40;
    else return fail("bad magic");
    if ((int)buf.size() < hdr) return fail("short AKB+ header");
    uint32_t f8 = rd32le(buf.data() + 8);
    uint32_t f12 = rd32le(buf.data() + 12);
    int32_t l = (int32_t)rd32le(buf.data() + 0x10), t = (int32_t)rd32le(buf.data() + 0x14);
    int32_t r = (int32_t)rd32le(buf.data() + 0x18), b = (int32_t)rd32le(buf.data() + 0x1c);
    int w = r - l, h = b - t;
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096) return fail("bad rect");
    bool is24 = (f8 & 0x40000000u) != 0;
    size_t px = (size_t)w * (size_t)h;
    size_t raw_size = px * (is24 ? 3 : 4);
    std::vector<uint8_t> raw(raw_size);
    size_t payload = buf.size() - (size_t)hdr;
    size_t used = 0;
    if (!lzss_decode(buf.data() + hdr, payload, raw.data(), raw_size, &used)) return fail("lzss short output");
    img.w = w; img.h = h; img.ox = l; img.oy = t; img.rgb24 = is24;
    img.rgba.assign(px * 4, 0);
    uint8_t* dst = img.rgba.data();
    if (is24) {
        for (size_t i = 0; i < px; ++i) {
            dst[i * 4 + 0] = raw[i * 3 + 0];
            dst[i * 4 + 1] = raw[i * 3 + 1];
            dst[i * 4 + 2] = raw[i * 3 + 2];
            dst[i * 4 + 3] = 255;
        }
    } else {
        memcpy(dst, raw.data(), px * 4);
    }
    // vertical cumulative sum: rows y>=1 are deltas to the previous row
    size_t stride = (size_t)w * 4;
    for (int y = 1; y < h; ++y) {
        uint8_t* row = dst + (size_t)y * stride;
        const uint8_t* prev = row - stride;
        for (size_t x = 0; x < stride; ++x) row[x] = (uint8_t)(row[x] + prev[x]);
    }
    // 24-bit colour-key: f12 != 0 -> black is transparent (observed LOGO / caption tiles)
    if (is24 && f12 != 0) {
        for (size_t i = 0; i < px; ++i) {
            if (dst[i * 4 + 0] == 0 && dst[i * 4 + 1] == 0 && dst[i * 4 + 2] == 0) dst[i * 4 + 3] = 0;
        }
    }
    return true;
}

struct SpEntry {
    uint8_t raw_name_len = 0;
    std::vector<uint8_t> raw_name;
    std::string name;       // decoded (CP932 → UTF-8)
    bool ascii_only = false;
    uint32_t stored = 0, unpacked = 0, offset = 0;
    std::string magic;
};
struct SpArchive {
    std::string file, path;
    int encode = -1;
    uint32_t index_size = 0;
    int key = 0;
    std::vector<SpEntry> entries;
};

std::vector<uint8_t> decode_name(const std::vector<uint8_t>& raw) {
    size_t n = raw.size();
    std::vector<uint8_t> d(n);
    for (size_t i = 0; i < n; ++i) d[i] = (uint8_t)((raw[i] + n - i) & 0xff);
    return d;
}

bool parse_arc(const std::string& path, SpArchive& arc, std::string* err) {
    FILE* f = open_file_utf8(path, "rb");
    if (!f) { if (err) *err = "cannot open"; return false; }
    uint8_t hdr[4];
    if (fread(hdr, 1, 4, f) != 4) { fclose(f); if (err) *err = "short header"; return false; }
    uint32_t isz = rd32le(hdr);
    arc.index_size = isz;
    if (isz < 8 || isz > 32u * 1024 * 1024) { fclose(f); if (err) *err = "bad index size"; return false; }
    std::vector<uint8_t> idx(isz);
    if (fread(idx.data(), 1, isz, f) != isz) { fclose(f); if (err) *err = "short index"; return false; }
    size_t pos = 0;
    while (pos < isz) {
        uint8_t nl = idx[pos];
        if (nl == 0 || pos + 1 + (size_t)nl + 12 > isz) { fclose(f); if (err) *err = "index record overrun"; return false; }
        SpEntry e;
        e.raw_name_len = nl;
        e.raw_name.assign(idx.begin() + (ptrdiff_t)pos + 1, idx.begin() + (ptrdiff_t)(pos + 1 + nl));
        const uint8_t* p = idx.data() + pos + 1 + nl;
        e.stored = rd32be(p); e.unpacked = rd32be(p + 4); e.offset = rd32be(p + 8);
        arc.entries.push_back(std::move(e));
        pos += 1 + (size_t)nl + 12;
    }
    for (auto& e : arc.entries) {
        std::vector<uint8_t> d = decode_name(e.raw_name);
        bool ascii = true;
        for (uint8_t c : d) if (c < 0x20 || c >= 0x7f) ascii = false;
        e.ascii_only = ascii;
        e.name = cp932_to_utf8(d.data(), d.size());
        if (arc.encode != 1) {
            if (seek64(f, (int64_t)e.offset) == 0) {
                uint8_t m[4] = {0, 0, 0, 0};
                size_t n = fread(m, 1, 4, f);
                if (n == 4) {
                    if (memcmp(m, "AKB ", 4) == 0 || memcmp(m, "AKB+", 4) == 0) e.magic = "AKB";
                    else if (memcmp(m, "OggS", 4) == 0) e.magic = "OGG";
                    else if (memcmp(m, "RIFF", 4) == 0) e.magic = "RIFF";
                    else { char hex[16]; snprintf(hex, sizeof(hex), "%02x%02x%02x%02x", m[0], m[1], m[2], m[3]); e.magic = hex; }
                }
            }
        }
    }
    fclose(f);
    arc.file = path.substr(path.find_last_of("/\\") + 1);
    arc.path = path;
    return true;
}

struct XmlArchive { std::string file; int encode = -1; std::string title; };

std::vector<XmlArchive> parse_fileinfo(const std::string& xml) {
    std::vector<XmlArchive> out;
    size_t pos = 0;
    while (true) {
        size_t a = xml.find('<', pos);
        if (a == std::string::npos) break;
        size_t b = xml.find('>', a);
        if (b == std::string::npos) break;
        std::string tag = xml.substr(a + 1, b - a - 1);
        if (tag.size() > 7 && tag.substr(tag.size() - 7) == "Archive") {
            size_t close = xml.find("</" + tag + ">", b);
            if (close == std::string::npos) { pos = b + 1; continue; }
            std::string body = xml.substr(b + 1, close - b - 1);
            XmlArchive xa;
            auto tagval = [&](const std::string& t) -> std::string {
                size_t ta = body.find("<" + t + ">");
                if (ta == std::string::npos) return {};
                size_t tb = body.find("</" + t + ">", ta);
                if (tb == std::string::npos) return {};
                return trim_str(body.substr(ta + t.size() + 2, tb - ta - t.size() - 2));
            };
            xa.file = tagval("File");
            std::string enc = tagval("Encode");
            if (!enc.empty()) xa.encode = atoi(enc.c_str());
            if (!xa.file.empty()) out.push_back(xa);
            pos = close + tag.size() + 3;
        } else pos = b + 1;
    }
    return out;
}

}  // namespace

struct SilkyPlusEngine::Impl {
    std::string root;
    bool started = false;
    std::string err, log;
    SilkyPlusStats stats;
    std::vector<SpArchive> arcs;
    AkbImage title_bg, logo, title_p;
    std::vector<std::string> body_lines;
    SoftGlyphRaster glyph;
    int phase = 0, frames = 0;
    int pointer_x = 0, pointer_y = 0;
};

SilkyPlusEngine::SilkyPlusEngine() : p_(new Impl()) {}
SilkyPlusEngine::~SilkyPlusEngine() = default;
void SilkyPlusEngine::set_glyph_raster(SoftGlyphRaster raster) { p_->glyph = std::move(raster); }
const SilkyPlusStats& SilkyPlusEngine::stats() const { return p_->stats; }
const std::string& SilkyPlusEngine::log_text() const { return p_->log; }
int SilkyPlusEngine::phase() const { return p_->phase; }
bool SilkyPlusEngine::exited() const { return false; }
std::string SilkyPlusEngine::last_error() const { return p_->err; }
const std::vector<std::string>& SilkyPlusEngine::debug_body_lines() const { return p_->body_lines; }

int SilkyPlusEngine::probe(const GameSource& src) const {
    std::vector<uint8_t> b;
    if (!src.read_file("FileInfo.xml", b) || b.empty()) return 0;
    std::string x((const char*)b.data(), b.size());
    int score = 0;
    if (x.find("<GameFile>") != std::string::npos) score += 30;
    if (x.find("<ScriptArchive>") != std::string::npos) score += 30;
    if (x.find("<LayerArchive>") != std::string::npos) score += 30;
    if (x.find("<DataArchive>") != std::string::npos) score += 10;
    return std::min(100, score);
}

bool SilkyPlusEngine::start(const GameSource& src, std::string* err) {
    p_->root = src.root; p_->err.clear(); p_->log.clear(); p_->stats = SilkyPlusStats(); p_->arcs.clear(); p_->phase = 0; p_->frames = 0;
    p_->body_lines.clear();
    p_->title_bg = AkbImage(); p_->logo = AkbImage(); p_->title_p = AkbImage();
    VgemuConfig cfg;
    if (!load_vgemu_config(src.root, cfg)) { p_->err = std::string("vgemu_config: ") + cfg.error; if (err) *err = p_->err; return false; }
    std::vector<uint8_t> xb;
    if (!src.read_file("FileInfo.xml", xb) || xb.empty()) { p_->err = "missing FileInfo.xml"; if (err) *err = p_->err; return false; }
    std::string xml((const char*)xb.data(), xb.size());
    std::vector<XmlArchive> xa = parse_fileinfo(xml);
    p_->stats.xml_archives = (int)xa.size();
    int i_layer_arc = -1;
    for (const auto& x : xa) {
        std::string path = src.root + "/" + x.file;
        p_->log += "xml arc " + x.file + " encode=" + std::to_string(x.encode) + "\n";
        if (!path_exists_utf8(path)) { p_->log += "  missing on disk\n"; continue; }
        SpArchive arc; arc.encode = x.encode; std::string e;
        if (!parse_arc(path, arc, &e)) { p_->log += "  parse failed: " + e + "\n"; continue; }
        ++p_->stats.archives_opened;
        SilkyPlusArchiveStat st;
        st.file = x.file; st.encode = x.encode; st.index_size = arc.index_size; st.entries = (int)arc.entries.size(); st.name_key = arc.key;
        for (const auto& en : arc.entries) {
            if (en.ascii_only) ++st.ascii_names;
            if (en.magic == "AKB") ++p_->stats.akb_entries;
            if (lower_ascii(x.file).find("script") != std::string::npos) ++p_->stats.script_entries;
            if (lower_ascii(x.file).find("voice") != std::string::npos) ++p_->stats.voice_entries;
            if (en.ascii_only && p_->stats.sample_names.size() < 24) p_->stats.sample_names.push_back(en.name);
        }
        p_->stats.entries += (int)arc.entries.size();
        p_->stats.ascii_names += st.ascii_names;
        if (!arc.entries.empty()) {
            st.first_payload_offset = arc.entries[0].offset;
            st.first_magic = arc.entries[0].magic.empty() ? "(encode=1 payload)" : arc.entries[0].magic;
        }
        p_->stats.arcs.push_back(st);
        p_->log += "  " + x.file + " entries=" + std::to_string(arc.entries.size()) + " ascii_names=" + std::to_string(st.ascii_names) + " first_magic=" + st.first_magic + "\n";
        p_->arcs.push_back(std::move(arc));
        if (lower_ascii(x.file) == "layer.arc") i_layer_arc = (int)p_->arcs.size();
    }

    // ---- LZSS-decode Encode=1 archives (script.arc => text, data.arc => count) ----
    for (auto& arc : p_->arcs) {
        std::string lf = lower_ascii(arc.file);
        bool is_script = lf == "script.arc";
        bool is_data = lf == "data.arc";
        if (!is_script && !is_data) continue;
        FILE* f = open_file_utf8(arc.path, "rb");
        if (!f) { p_->log += "  cannot reopen " + arc.file + " for LZSS\n"; continue; }
        int ok = 0, failc = 0;
        std::vector<std::string> lines;
        for (auto& e : arc.entries) {
            std::vector<uint8_t> comp(e.stored);
            if (e.stored == 0 || e.unpacked == 0 || e.unpacked > 128u * 1024 * 1024 || seek64(f, (int64_t)e.offset) != 0 ||
                fread(comp.data(), 1, comp.size(), f) != comp.size()) { ++failc; continue; }
            std::vector<uint8_t> dec(e.unpacked);
            size_t used = 0;
            if (!lzss_decode(comp.data(), comp.size(), dec.data(), dec.size(), &used)) { ++failc; continue; }
            ++ok;
            if (is_script) {
                p_->stats.script_decoded_bytes += dec.size();
                lines.clear();
                harvest_text(dec.data(), dec.size(), lines);
                p_->stats.text_lines += (int)lines.size();
                for (const auto& s : lines) p_->stats.text_chars += s.size();
                if (e.name == "FK001.MES" || (p_->body_lines.empty() && lines.size() > 20)) {
                    for (const auto& s : lines) { if (p_->body_lines.size() < 24) p_->body_lines.push_back(s); else break; }
                }
            } else {
                // R11: data.arc member semantics (BIN / AREA / HLG / VO)
                std::string nm = e.name; size_t dot = nm.find_last_of('.');
                std::string ext = dot == std::string::npos ? std::string() : lower_ascii(nm.substr(dot));
                ++p_->stats.data_entries;
                if (p_->stats.data_sample_names.size() < 16) p_->stats.data_sample_names.push_back(nm);
                if (ext == ".bin") {
                    ++p_->stats.data_bin;
                    if (dec.size() == 1280u * 720u) ++p_->stats.data_bin_ok;
                } else if (ext == ".area") {
                    ++p_->stats.data_area;
                    if (dec.size() >= 4) {
                        uint32_t n = rd32le(dec.data());
                        if ((uint64_t)dec.size() == 4 + (uint64_t)n * 20) {
                            ++p_->stats.data_area_ok;
                            for (uint32_t k = 0; k < n; ++k) {
                                const uint8_t* q = dec.data() + 4 + (size_t)k * 20;
                                int a = (int)rd32le(q), b = (int)rd32le(q + 4), c = (int)rd32le(q + 8), d = (int)rd32le(q + 12), f5 = (int)rd32le(q + 16);
                                ++p_->stats.area_records;
                                // A: (id, x1, y1, x2, y2)
                                if (b < d && c < f5 && d <= 1280 && f5 <= 1280 && b >= 0 && c >= 0) ++p_->stats.area_records_valid;  // scrollable pages reach y<=1280
                                // B: (x1, y1, x2, y2, id)
                                if (a < c && b < d && c <= 1280 && d <= 720 && a >= 0 && b >= 0) ++p_->stats.area_alt_valid;
                            }
                        }
                    }
                } else if (ext == ".hlg") {
                    ++p_->stats.data_hlg;
                    // u32[0] = base ; strictly increasing u32 offset list follows, then help text bytes
                    size_t words = dec.size() / 4;
                    size_t k = 2;
                    while (k < words && rd32le(dec.data() + k * 4) > rd32le(dec.data() + (k - 1) * 4)) ++k;
                    if (k >= 8) { ++p_->stats.data_hlg_ok; p_->stats.hlg_offsets += (int)(k - 1); }
                } else if (ext == ".vo") {
                    ++p_->stats.data_vo;
                    if (dec.size() >= 0x80 && dec.size() <= 2048) {
                        uint32_t h0 = rd32le(dec.data()), h1 = rd32le(dec.data() + 4), h2 = rd32le(dec.data() + 8), h3 = rd32le(dec.data() + 12);
                        bool hdr_ok = h0 >= 1 && h0 <= 3 && h1 <= 1 && h2 == 1 && (h3 == 0xffffffffu || h3 == 1);
                        // name offset: 0x14 for group h1==0, 0x1c (2 extra u32 words) for h1==1 (observed 182/182)
                        size_t name_off = (h1 == 1) ? 0x1c : 0x14;
                        const uint8_t* nm2 = dec.data() + name_off;
                        size_t nl = 0; while (name_off + nl + 1 < dec.size() && nm2[nl] != 0) ++nl;
                        bool name_ok = nl >= 8 && name_off + nl + 1 < dec.size();
                        for (size_t k = 0; k < nl && name_ok; ++k) if (nm2[k] < 0x20 || nm2[k] >= 0x7f) name_ok = false;
                        std::string sv((const char*)nm2, nl);
                        if (hdr_ok) ++p_->stats.data_vo_ok;   // header sane (all descriptors)
                        if (name_ok && sv.size() > 4 && lower_ascii(sv.substr(sv.size() - 4)) == ".akb") {
                            ++p_->stats.vo_named;
                            if (p_->stats.vo_names.size() < 8) p_->stats.vo_names.push_back(sv);
                        }
                    }
                }
            }
        }
        fclose(f);
        if (is_script) { p_->stats.script_lzss_ok = ok; p_->stats.script_lzss_failed = failc; }
        else {
            p_->stats.data_lzss_ok = ok; p_->stats.data_lzss_failed = failc;
            p_->stats.area_shape = p_->stats.area_records_valid >= p_->stats.area_alt_valid ? "id,x1,y1,x2,y2" : "x1,y1,x2,y2,id";
            if (p_->stats.area_shape == "x1,y1,x2,y2,id") p_->stats.area_records_valid = p_->stats.area_alt_valid;
        }
        p_->log += std::string(is_script ? "script LZSS ok=" : "data LZSS ok=") + std::to_string(ok) + " failed=" + std::to_string(failc) + "\n";
    }

    // ---- R11: AKB / AKB+ magic census in layer.arc (this sample: all plain "AKB ") ----
    for (const auto& arc : p_->arcs) {
        if (lower_ascii(arc.file) != "layer.arc") continue;
        FILE* f = open_file_utf8(arc.path, "rb");
        if (!f) break;
        for (const auto& e : arc.entries) {
            uint8_t m4[4] = {0, 0, 0, 0};
            if (seek64(f, (int64_t)e.offset) == 0 && fread(m4, 1, 4, f) == 4) {
                if (memcmp(m4, "AKB+", 4) == 0) ++p_->stats.akb_plus_entries;
                else if (memcmp(m4, "AKB ", 4) == 0) ++p_->stats.layer_akb_plain;
            }
        }
        fclose(f);
    }

    // ---- AKB title layers ----
    if (i_layer_arc > 0 && i_layer_arc <= (int)p_->arcs.size()) {
        SpArchive& la = p_->arcs[(size_t)(i_layer_arc - 1)];
        auto load_layer = [&](const char* want, AkbImage& img) -> bool {
            for (const auto& e : la.entries) {
                if (lower_ascii(e.name) != lower_ascii(want)) continue;
                FILE* f = open_file_utf8(la.path, "rb");
                if (!f) return false;
                std::vector<uint8_t> buf(e.stored);
                bool rdok = seek64(f, (int64_t)e.offset) == 0 && fread(buf.data(), 1, buf.size(), f) == buf.size();
                fclose(f);
                if (!rdok) return false;
                std::string why;
                if (!decode_akb(buf, img, &why)) { ++p_->stats.akb_failed; p_->log += std::string("AKB fail ") + want + ": " + why + "\n"; return false; }
                ++p_->stats.akb_decoded;
                p_->log += std::string("AKB ") + want + " " + std::to_string(img.w) + "x" + std::to_string(img.h) + " at " + std::to_string(img.ox) + "," + std::to_string(img.oy) + "\n";
                return true;
            }
            return false;
        };
        bool bg_ok = load_layer("TITLE_BG_00.AKB", p_->title_bg);
        if (!bg_ok) bg_ok = load_layer("TITLE_BG_01.AKB", p_->title_bg);
        bool logo_ok = load_layer("LOGO.AKB", p_->logo);
        bool tp_ok = load_layer("TITLE_P.AKB", p_->title_p);
        p_->stats.title_bg_w = p_->title_bg.w; p_->stats.title_bg_h = p_->title_bg.h;
        p_->stats.logo_w = p_->logo.w; p_->stats.logo_h = p_->logo.h;
        p_->stats.title_p_w = p_->title_p.w; p_->stats.title_p_h = p_->title_p.h;
        p_->stats.title_layers = (bg_ok ? 1 : 0) + (logo_ok ? 1 : 0) + (tp_ok ? 1 : 0);
        p_->stats.has_title = bg_ok;
        if (bg_ok) p_->stats.title_bg_name = "TITLE_BG_00.AKB";
        if (logo_ok) p_->stats.logo_name = "LOGO.AKB";
        if (tp_ok) p_->stats.title_p_name = "TITLE_P.AKB";
    }

    // title from GameExe name or folder name heuristic
    p_->stats.title = "Silky's PLUS";
    size_t sl = src.root.find_last_of("/\\");
    if (sl != std::string::npos && sl + 1 < src.root.size()) p_->stats.title += " — " + src.root.substr(sl + 1);
    p_->stats.note = "LZSS(Encode=1)+AKB decoded; title from real AKB layers; text harvested from decoded .MES bytecode (no VM) -> PARTIAL";
    p_->log += p_->stats.note + "\n";
    p_->started = true;
    if (err) err->clear();
    return true;
}

std::vector<std::string> SilkyPlusEngine::debug_list_names(const std::string& arc_name, int limit) const {
    std::vector<std::string> out;
    for (const auto& a : p_->arcs) {
        if (lower_ascii(a.file) != lower_ascii(arc_name)) continue;
        for (const auto& e : a.entries) {
            if ((int)out.size() >= limit) break;
            if (e.ascii_only) out.push_back(e.name);
        }
    }
    return out;
}

std::string SilkyPlusEngine::debug_decode_text(const std::string& arc_entry) const {
    for (const auto& a : p_->arcs) {
        if (lower_ascii(a.file) != "script.arc") continue;
        for (const auto& e : a.entries) {
            if (e.name != arc_entry) continue;
            FILE* f = open_file_utf8(a.path, "rb");
            if (!f) return {};
            std::vector<uint8_t> comp(e.stored);
            bool rdok = seek64(f, (int64_t)e.offset) == 0 && fread(comp.data(), 1, comp.size(), f) == comp.size();
            fclose(f);
            if (!rdok) return {};
            std::vector<uint8_t> dec(e.unpacked);
            if (!lzss_decode(comp.data(), comp.size(), dec.data(), dec.size(), nullptr)) return {};
            std::vector<std::string> lines;
            harvest_text(dec.data(), dec.size(), lines);
            std::string out;
            for (size_t i = 0; i < lines.size() && i < 6; ++i) { out += lines[i]; out += "\n"; }
            return out;
        }
    }
    return {};
}

void SilkyPlusEngine::input(int key, bool down) {
    if (!down) return;
    if (key == 13 || key == 32 || key == 10) p_->phase = (p_->phase + 1) % 3;
    else if (key == 27) p_->phase = 0;
    else if (key == 37 || key == 38) p_->phase = (p_->phase + 2) % 3;
    else if (key == 39 || key == 40) p_->phase = (p_->phase + 1) % 3;
}
void SilkyPlusEngine::set_pointer(int x, int y) { p_->pointer_x = x; p_->pointer_y = y; }

namespace {
void blit_akb(SoftSurface& s, const AkbImage& img, bool flip) {
    if (!img.valid()) return;
    for (int y = 0; y < img.h; ++y) {
        int dy = img.oy + y;
        if (dy < 0 || dy >= s.height) continue;
        for (int x = 0; x < img.w; ++x) {
            int dx = img.ox + (flip ? (img.w - 1 - x) : x);
            if (dx < 0 || dx >= s.width) continue;
            const uint8_t* p = &img.rgba[((size_t)y * img.w + x) * 4];
            uint8_t a = p[3];
            if (a == 0) continue;
            uint8_t* d = &s.rgba[((size_t)dy * s.width + dx) * 4];
            if (a == 255) {
                d[0] = p[0]; d[1] = p[1]; d[2] = p[2]; d[3] = 255;
            } else {
                int ia = 255 - a;
                d[0] = (uint8_t)((p[0] * a + d[0] * ia) / 255);
                d[1] = (uint8_t)((p[1] * a + d[1] * ia) / 255);
                d[2] = (uint8_t)((p[2] * a + d[2] * ia) / 255);
                d[3] = 255;
            }
        }
    }
}
}  // namespace

bool SilkyPlusEngine::step(Frame& frame, AudioChunk& audio) {
    if (!p_->started) return false;
    ++p_->frames;
    ++p_->stats.frames;
    audio = AudioChunk();
    SoftSurface s; s.reset(kScreenW, kScreenH);

    if (p_->phase == 0 && p_->stats.has_title && p_->title_bg.valid()) {
        // Real title screen: background tile (opaque), title parts sheet, logo on top.
        if (p_->title_bg.w == kScreenW && p_->title_bg.h == kScreenH) {
            for (int y = 0; y < kScreenH; ++y) {
                for (int x = 0; x < kScreenW; ++x) {
                    const uint8_t* p = &p_->title_bg.rgba[((size_t)y * kScreenW + (kScreenW - 1 - x)) * 4];
                    uint8_t* d = &s.rgba[((size_t)y * kScreenW + x) * 4];
                    d[0] = p[0]; d[1] = p[1]; d[2] = p[2]; d[3] = 255;
                }
            }
        } else {
            s.clear(0, 0, 0, 255);
            for (int y = 0; y < p_->title_bg.h && y < kScreenH; ++y)
                for (int x = 0; x < p_->title_bg.w && x < kScreenW; ++x) {
                    const uint8_t* p = &p_->title_bg.rgba[((size_t)y * p_->title_bg.w + x) * 4];
                    s.blend_pixel(x, y, p[0], p[1], p[2], 255);
                }
        }
        blit_akb(s, p_->title_p, true);
        blit_akb(s, p_->logo, true);
        if (p_->glyph) {
            SoftTextStyle sty; sty.size = 16; sty.r = 255; sty.g = 255; sty.b = 255; sty.line_height = 22;
            soft_draw_text(s, p_->glyph, "Silky's PLUS  [Enter] 正文  [Enter] 信息", 24, kScreenH - 34, kScreenW - 48, sty, 1);
        }
        s.to_frame(frame);
        return true;
    }

    if (p_->phase == 1) {
        s.clear(16, 18, 28, 255);
        s.fill_rect(0, 0, kScreenW, 64, 40, 30, 64, 255);
        s.fill_rect(48, 80, kScreenW - 96, 560, 26, 28, 44, 255);
        s.fill_rect(48, 80, kScreenW - 96, 2, 190, 170, 235, 255);
        if (p_->glyph) {
            SoftTextStyle h; h.size = 30; h.r = 245; h.g = 240; h.b = 255; h.shadow = true;
            soft_draw_text(s, p_->glyph, "Silky's PLUS — decoded MES text (FK001.MES)", 56, 16, kScreenW - 112, h, 1);
            SoftTextStyle sty; sty.size = 24; sty.r = 240; sty.g = 236; sty.b = 250; sty.line_height = 40;
            std::string body;
            for (size_t i = 0; i < p_->body_lines.size() && i < 12; ++i) { body += p_->body_lines[i]; body += "\n"; }
            if (body.empty()) body = "(no text harvested)";
            soft_draw_text(s, p_->glyph, body, 76, 104, kScreenW - 152, sty, 12);
            SoftTextStyle f; f.size = 18; f.r = 200; f.g = 200; f.b = 220;
            soft_draw_text(s, p_->glyph, "[Enter] next  [Esc] title", 56, kScreenH - 32, kScreenW - 112, f, 1);
        }
        s.to_frame(frame);
        return true;
    }

    // info page
    s.clear(24, 18, 34, 255);
    s.fill_rect(0, 0, kScreenW, 90, 44, 32, 66, 255);
    s.fill_rect(64, 104, kScreenW - 128, 2, 200, 180, 240, 255);
    if (p_->glyph) {
        SoftTextStyle h; h.size = 38; h.r = 245; h.g = 240; h.b = 255; h.shadow = true;
        soft_draw_text(s, p_->glyph, p_->stats.title, 72, 26, kScreenW - 144, h, 1);
        SoftTextStyle sty; sty.size = 22; sty.r = 232; sty.g = 226; sty.b = 245; sty.line_height = 34;
        std::ostringstream os;
        os << "FileInfo.xml archives=" << p_->stats.xml_archives << " opened=" << p_->stats.archives_opened << " entries=" << p_->stats.entries << "\n";
        os << "layer AKB entries=" << p_->stats.akb_entries << "  ascii names recovered=" << p_->stats.ascii_names << "\n";
        os << "LZSS: script ok=" << p_->stats.script_lzss_ok << "/" << p_->stats.script_entries << " fail=" << p_->stats.script_lzss_failed
           << " decoded=" << p_->stats.script_decoded_bytes << " B   data ok=" << p_->stats.data_lzss_ok << "\n";
        os << "text: lines=" << p_->stats.text_lines << " chars=" << p_->stats.text_chars << "\n";
        os << "AKB: decoded=" << p_->stats.akb_decoded << " failed=" << p_->stats.akb_failed
           << " title=" << p_->stats.title_bg_w << "x" << p_->stats.title_bg_h << " logo=" << p_->stats.logo_w << "x" << p_->stats.logo_h
           << " parts=" << p_->stats.title_p_w << "x" << p_->stats.title_p_h << "\n\n";
        for (const auto& a : p_->stats.arcs) {
            os << a.file << "  entries=" << a.entries << "  encode=" << a.encode << "  first=" << a.first_magic << "\n";
        }
        os << "data.arc: BIN " << p_->stats.data_bin_ok << "/" << p_->stats.data_bin << " (1280x720 8-bit maps)  AREA " << p_->stats.data_area_ok << "/" << p_->stats.data_area
           << " (recs " << p_->stats.area_records_valid << "/" << p_->stats.area_records << " " << p_->stats.area_shape << ")  HLG " << p_->stats.data_hlg_ok << "/" << p_->stats.data_hlg
           << "  VO " << p_->stats.data_vo_ok << "/" << p_->stats.data_vo << "\n";
        os << "layer.arc AKB=" << p_->stats.layer_akb_plain << "  AKB+=" << p_->stats.akb_plus_entries << " (AKB+ not observed in sample)\n";
        os << "\n" << p_->stats.note << "\n[Enter] title  [Esc] title";
        soft_draw_text(s, p_->glyph, os.str(), 72, 128, kScreenW - 144, sty, 16);
    }
    s.to_frame(frame);
    return true;
}

}  // namespace vgemu

#include "vgemu/engine.h"
namespace vgemu {
REGISTER_ENGINE(SilkyPlusEngine, "silkyplus", "Silky's PLUS (FileInfo.xml/ARC/AKB)");
}  // namespace vgemu
