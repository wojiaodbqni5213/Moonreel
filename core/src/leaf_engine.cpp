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
#include "vgemu/game_store.h"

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

// ---------------- R12-17: minimal script VM data (see leaf_engine.h) ----------------
struct Wa1Node {
    uint16_t id = 0;
    uint32_t off = 0;   // offset in concatenated P*.MES.BIN stream
    uint32_t seg = 0;   // index into Wa1Seg
    std::string text;   // UTF-8, raw control codes (\n / \k kept literal)
};
struct Wa1Seg {
    std::string name;
    uint32_t start = 0, len = 0;
};
struct Wa2Line {
    std::string speaker;
    std::string text;   // raw with \n / \k / <R..|..> markup
    bool dialogue = false;
};
struct Wa2Script {
    std::string name;
    std::vector<Wa2Line> lines;
};

bool ends_with_ci2(const std::string& s, const std::string& suf) { return ends_with_ci(s, suf); }

// strict CP932 → UTF-8 for one MES text record (rejects control bytes except \t \r \n)
bool leaf_cp932_text(const uint8_t* p, size_t n, std::string& out) {
    if (n == 0 || n > 1500) return false;
#ifdef _WIN32
    return cp932_strict_utf8(p, n, out);
#else
    (void)p; (void)n; (void)out; return false;
#endif
}

// Parse the WA1 MES bytecode stream (P*.MES.BIN concatenated in name order) into
// text-record nodes. Record header: 0F 00 00 <id_hi> <id_lo> 00 <x> <y> + CP932
// string + NUL (padded to even). Ids are global and sequential (gaps ≤ 3).
bool build_wa1_vm(const std::string& path, std::vector<Wa1Node>& nodes, std::vector<Wa1Seg>& segs,
                  int& out_scripts, std::string* note) {
    nodes.clear(); segs.clear(); out_scripts = 0;
    FILE* f = open_file_utf8(path, "rb");
    if (!f) { if (note) *note = "open failed"; return false; }
    Wa1Container sc; std::string e;
    if (!open_wa1(f, path, sc, &e)) { fclose(f); if (note) *note = "parse: " + e; return false; }
    struct Ent { std::string name; uint32_t off, sz; };
    std::vector<Ent> es;
    for (size_t i = 0; i < sc.names.size(); ++i) {
        const std::string& n = sc.names[i];
        if (n.size() > 8 && (n[0] == 'P' || n[0] == 'p') && ends_with_ci2(n, ".mes.bin"))
            es.push_back({n, sc.offsets[i], sc.sizes[i]});
    }
    std::sort(es.begin(), es.end(), [](const Ent& a, const Ent& b) { return a.name < b.name; });
    std::vector<uint8_t> code;
    code.reserve(768 * 1024);
    for (const auto& en : es) {
        std::vector<uint8_t> d(en.sz);
        if (seek64(f, (int64_t)(sc.pack_pos + en.off)) != 0 || fread(d.data(), 1, d.size(), f) != d.size()) continue;
        segs.push_back({en.name, (uint32_t)code.size(), en.sz});
        code.insert(code.end(), d.begin(), d.end());
    }
    fclose(f);
    out_scripts = (int)segs.size();
    auto seg_of = [&](uint32_t off) -> uint32_t {
        for (size_t k = 0; k < segs.size(); ++k)
            if (off >= segs[k].start && off < segs[k].start + segs[k].len) return (uint32_t)k;
        return 0;
    };
    int last_id = -100; bool first = true;
    for (size_t i = 0; i + 8 <= code.size(); ) {
        if (code[i] == 0x0f && code[i + 1] == 0 && code[i + 2] == 0 && code[i + 5] == 0) {
            int id = ((int)code[i + 3] << 8) | (int)code[i + 4];
            size_t q = i + 8, z = code.size();
            for (size_t k = q; k < code.size() && k < q + 1500; ++k) if (code[k] == 0) { z = k; break; }
            std::string u;
            if (z > q && z < code.size() && z - q <= 1500 && leaf_cp932_text(&code[q], z - q, u)) {
                if (first || (id > last_id && id <= last_id + 4)) {
                    nodes.push_back({(uint16_t)id, (uint32_t)i, seg_of((uint32_t)i), u});
                    last_id = id; first = false; i = z + 1; continue;
                }
            }
        }
        ++i;
    }
    // The very first line of P00110 may carry a 4-byte prefix (`4a 00 08 00`) instead of
    // the full 8-byte header (id = first header id - 1).
    if (!nodes.empty() && nodes[0].off >= 8 && code.size() > 8) {
        size_t z = 0; bool nul = false;
        for (size_t k = 4; k < code.size() && k < 4 + 1500; ++k) if (code[k] == 0) { z = k; nul = true; break; }
        std::string u;
        if (nul && z > 4 && leaf_cp932_text(&code[4], z - 4, u)) {
            uint16_t pid = (uint16_t)(nodes[0].id - 1);
            nodes.insert(nodes.begin(), Wa1Node{pid, 0, 0, u});
        }
    }
    if (note) *note = "WA1 MES nodes=" + std::to_string(nodes.size()) + " segments=" + std::to_string(segs.size());
    return !nodes.empty();
}

bool wa2_is_ascii(const std::string& s) {
    for (unsigned char c : s) if (c >= 0x80) return false;
    return true;
}
bool wa2_starts_quote(const std::string& s) { return s.size() >= 3 && (s.compare(0, 3, "\xE3\x80\x8C") == 0 || s.compare(0, 3, "\xE3\x80\x8E") == 0); }
// speaker candidate: short, no sentence punctuation (allow "？？？" unknown-speaker marker)
bool wa2_speaker_like(const std::string& s) {
    if (s.empty() || s.size() > 30) return false;
    if (s.find("、") != std::string::npos || s.find("。") != std::string::npos || s.find("…") != std::string::npos) return false;
    if (s.find("！") != std::string::npos || s.find("？") != std::string::npos) {
        // only allow the pure "？？？" style marker
        bool all_q = true;
        for (size_t i = 0; i < s.size();) {
            if (s.compare(i, 3, "\xEF\xBC\x9F") == 0) { i += 3; continue; }
            all_q = false; break;
        }
        if (!all_q) return false;
    }
    if (s.find("\n") != std::string::npos || s.find("　") != std::string::npos) return false;
    return true;
}

// Parse WA2 LSCR scripts (KCAP + LZSS .txt, CP932, comma-separated tokens).
bool build_wa2_vm(const std::string& path, std::vector<Wa2Script>& scripts, std::string* note) {
    scripts.clear();
    KcapArchive arc;
    if (!open_kcap(path, arc)) { if (note) *note = "open KCAP failed: " + path; return false; }
    FILE* f = open_file_utf8(path, "rb");
    if (!f) { if (note) *note = "open failed"; return false; }
    int ntok_total = 0;
    for (const auto& e : arc.entries) {
        if (!ends_with_ci2(e.name, ".txt")) continue;
        std::vector<uint8_t> raw(e.size);
        bool ok = seek64(f, (int64_t)e.off) == 0 && (e.size == 0 || fread(raw.data(), 1, e.size, f) == e.size);
        if (!ok || raw.size() < 8) continue;
        uint32_t hdr_unp = rd32le(raw.data() + 4);
        std::vector<uint8_t> plain;
        size_t maxout = hdr_unp > 0 && hdr_unp < 16 * 1024 * 1024 ? hdr_unp : 8 * 1024 * 1024;
        if (e.packed) { if (!lzss_unpack(raw.data() + 8, raw.size() - 8, plain, maxout)) continue; }
        else plain.assign(raw.begin() + 8, raw.end());
        std::string utf8 = cp932_to_utf8(plain.data(), plain.size());
        Wa2Script sc; sc.name = e.name;
        std::vector<std::string> toks; size_t pos = 0;
        while (pos <= utf8.size()) {
            size_t q = utf8.find(',', pos);
            if (q == std::string::npos) q = utf8.size();
            toks.push_back(trim_str(utf8.substr(pos, q - pos)));
            if (q == utf8.size()) break;
            pos = q + 1;
        }
        std::string pending;
        for (size_t i = 0; i < toks.size(); ++i) {
            const std::string& t = toks[i];
            if (t.empty()) continue;
            if (wa2_is_ascii(t)) { pending.clear(); continue; }  // command token (mv01 / sepia.AMP / ...)
            if (!wa2_starts_quote(t) && wa2_speaker_like(t)) {
                size_t j = i + 1;
                while (j < toks.size() && toks[j].empty()) ++j;
                if (j < toks.size() && wa2_starts_quote(toks[j])) { pending = t; i = j - 1; continue; }
            }
            Wa2Line l;
            l.speaker = pending; pending.clear();
            l.text = t;
            l.dialogue = wa2_starts_quote(t);
            sc.lines.push_back(std::move(l));
            ++ntok_total;
        }
        scripts.push_back(std::move(sc));
    }
    fclose(f);
    if (note) *note = "WA2 LSCR scripts=" + std::to_string(scripts.size()) + " text tokens=" + std::to_string(ntok_total);
    return !scripts.empty();
}

// Process control codes into display pages.
//   WA1: \n newline, \k page break, \m ignored.   WA2: <Rbase|ruby> → base, \n, \k.
std::vector<std::string> leaf_pages(const std::string& raw, bool wa2) {
    std::string cur, base; bool in_ruby = false;
    auto flush_page = [&]() { cur.clear(); };
    std::vector<std::string> out;
    (void)flush_page;
    for (size_t i = 0; i < raw.size(); ++i) {
        char c = raw[i];
        if (wa2 && c == '<' && i + 1 < raw.size() && raw[i + 1] == 'R') {
            size_t gt = raw.find('>', i + 2);
            if (gt != std::string::npos) {
                std::string inner = raw.substr(i + 2, gt - (i + 2));
                size_t bar = inner.find('|');
                cur += bar == std::string::npos ? inner : inner.substr(0, bar);
                i = gt;
                continue;
            }
        }
        if (c == '\\' && i + 1 < raw.size()) {
            char n = raw[i + 1];
            if (n == 'n') { cur += '\n'; ++i; continue; }
            if (n == 'k') { out.push_back(cur); cur.clear(); ++i; continue; }
            if (n == 'm') { ++i; continue; }
            cur += c; continue;
        }
        cur += c;
    }
    (void)in_ruby; (void)base;
    out.push_back(cur);
    while (out.size() > 1 && out.back().empty()) out.pop_back();  // trailing \k: page already complete
    if (out.empty()) out.push_back(std::string());
    return out;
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

    // ---- R12-17 minimal VM state ----
    GameStore store;
    std::string save_dir;
    std::vector<Wa1Node> w1_nodes;
    std::vector<Wa1Seg> w1_segs;
    std::vector<Wa2Script> w2_scripts;
    int vm_kind = 0;            // 1 = WA1 MES, 2 = WA2 LSCR
    int w1_idx = 0;
    int w2_script = 0, w2_line = 0;
    int page = 0;
    std::vector<std::string> pages;
    bool auto_click = false;
    int auto_interval = 24;
    int last_auto_frame = -1000;
    std::map<int, std::pair<std::string, std::string>> mem_slots;

    void log_line(const std::string& s) { log += s; log += "\n"; }

    void enter_line(bool keep_page = false) {
        if (vm_kind == 1) {
            if (w1_nodes.empty()) { pages.assign(1, std::string()); stats.vm_speaker.clear(); return; }
            if (w1_idx < 0) w1_idx = 0;
            if (w1_idx >= (int)w1_nodes.size()) w1_idx = (int)w1_nodes.size() - 1;
            const Wa1Node& n = w1_nodes[(size_t)w1_idx];
            pages = leaf_pages(n.text, false);
            stats.vm_script = w1_segs.empty() ? std::string() : w1_segs[n.seg].name;
            stats.vm_speaker.clear();
        } else if (vm_kind == 2) {
            if (w2_scripts.empty()) { pages.assign(1, std::string()); stats.vm_speaker.clear(); return; }
            if (w2_script < 0) w2_script = 0;
            if (w2_script >= (int)w2_scripts.size()) w2_script = (int)w2_scripts.size() - 1;
            const Wa2Script& sc = w2_scripts[(size_t)w2_script];
            if (w2_line < 0) w2_line = 0;
            if (w2_line >= (int)sc.lines.size()) { w2_script = (w2_script + 1) % (int)w2_scripts.size(); w2_line = 0; }
            const Wa2Line& l = w2_scripts[(size_t)w2_script].lines[(size_t)w2_line];
            pages = leaf_pages(l.text, true);
            stats.vm_script = w2_scripts[(size_t)w2_script].name;
            stats.vm_speaker = l.speaker;
        } else {
            pages.assign(1, std::string());
            return;
        }
        if (!keep_page || page < 0 || page >= (int)pages.size()) page = 0;
        stats.vm_lines_shown++;
        std::string cur = pages[(size_t)page];
        for (auto& ch : cur) if (ch == '\n') ch = ' ';
        if (vm_kind == 1) {
            const Wa1Node& n = w1_nodes[(size_t)w1_idx];
            log_line("[vm] WA1 id=" + std::to_string(n.id) + " idx=" + std::to_string(w1_idx) + " script=" + stats.vm_script +
                     " text=\"" + cur + "\"");
        } else if (vm_kind == 2) {
            log_line("[vm] WA2 script=" + stats.vm_script + " item=" + std::to_string(w2_line) + " speaker=" + stats.vm_speaker +
                     " text=\"" + cur + "\"");
        }
    }

    bool advance() {
        if (vm_kind == 0) return false;
        stats.vm_advances++;
        if (page + 1 < (int)pages.size()) { page++; return true; }
        if (vm_kind == 1) {
            if (w1_idx + 1 < (int)w1_nodes.size()) w1_idx++;
            else { /* stay on last node */ }
        } else if (vm_kind == 2) {
            if (w2_scripts.empty()) return true;
            const Wa2Script& sc = w2_scripts[(size_t)w2_script];
            if (w2_line + 1 < (int)sc.lines.size()) w2_line++;
            else { w2_script = (w2_script + 1) % (int)w2_scripts.size(); w2_line = 0; }
        }
        enter_line();
        return true;
    }

    std::string cur_text() const {
        if (pages.empty()) return std::string();
        int p = page < 0 ? 0 : (page >= (int)pages.size() ? (int)pages.size() - 1 : page);
        return pages[(size_t)p];
    }
    int cur_index() const { return vm_kind == 1 ? w1_idx : (vm_kind == 2 ? w2_line : -1); }

    std::string blob() const {
        std::string b = "LEAFVM1";
        b.push_back((char)vm_kind);
        uint32_t f[5] = {0, 0, (uint32_t)page, (uint32_t)stats.vm_advances, 0};
        if (vm_kind == 1) {
            f[0] = (uint32_t)w1_idx;
            f[1] = w1_nodes.empty() ? 0u : (uint32_t)w1_nodes[(size_t)w1_idx].seg;
            f[4] = w1_nodes.empty() ? 0u : (uint32_t)w1_nodes[(size_t)w1_idx].id;
        } else if (vm_kind == 2) {
            f[0] = (uint32_t)w2_script;
            f[1] = (uint32_t)w2_line;
            f[4] = w2_scripts.empty() ? 0u : (uint32_t)w2_scripts[(size_t)w2_script].lines.size();
        }
        for (uint32_t v : f) for (int k = 0; k < 4; ++k) b.push_back((char)((v >> (8 * k)) & 0xff));
        return b;
    }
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
        // R12-17: minimal LSCR script VM — parse script.pak (preferred) .txt scripts into speaker/text lines
        {
            std::string vm_pak = path_exists_utf8(src.root + "/script.pak") ? src.root + "/script.pak" : script_pak;
            std::string n;
            if (!vm_pak.empty() && build_wa2_vm(vm_pak, p_->w2_scripts, &n)) {
                p_->vm_kind = 2;
                p_->stats.vm_scripts = (int)p_->w2_scripts.size();
                p_->stats.vm_nodes = 0;
                for (const auto& s : p_->w2_scripts) p_->stats.vm_nodes += (int)s.lines.size();
                p_->log += "vm: " + n + " pak=" + vm_pak + " (LSCR, CP932, <R..|..> ruby, \\k page)\n";
                p_->w1_idx = 0; p_->w2_script = 0; p_->w2_line = 0; p_->page = 0;
                p_->enter_line();
            } else {
                p_->log += "vm: WA2 LSCR build failed: " + n + "\n";
            }
        }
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
        // R12-17: minimal MES script VM — index text records from Script.sdat (clean CP932; Script_c.sdat
        // uses a borrowed-glyph CHS mapping that is not decoded), P*.MES.BIN concatenated in name order.
        {
            std::string vmpath = path_exists_utf8(base + "/Script.sdat") ? base + "/Script.sdat" : script_path;
            std::string n;
            if (build_wa1_vm(vmpath, p_->w1_nodes, p_->w1_segs, p_->stats.vm_scripts, &n)) {
                p_->vm_kind = 1;
                p_->stats.vm_nodes = (int)p_->w1_nodes.size();
                p_->log += "vm: " + n + " container=" + vmpath + " (MES 0F-record stream, \\k page)\n";
                p_->w1_idx = 0; p_->page = 0;
                p_->enter_line();
            } else {
                p_->log += "vm: WA1 MES build failed: " + n + "\n";
            }
        }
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
    if (p_->vm_kind != 0) {
        // VM 模式：点击/Enter/Space 推进；Esc 无效（留给宿主返回）
        if (key == 0 || key == 13 || key == 32 || key == 10) p_->advance();
        return;
    }
    if (key == 13 || key == 32 || key == 10) p_->phase = 1 - p_->phase;
    else if (key == 27) p_->phase = 0;
}
void LeafEngine::set_pointer(int x, int y) { p_->pointer_x = x; p_->pointer_y = y; }

// ---------------- R12-17: minimal script VM public controls ----------------
void LeafEngine::set_save_dir(const std::string& dir) {
    p_->save_dir = dir;
    p_->store.set_dir(dir);
}
const std::string& LeafEngine::save_dir() const { return p_->save_dir; }
void LeafEngine::set_auto_click(bool on) { p_->auto_click = on; }
void LeafEngine::set_script(int index) {
    if (p_->vm_kind != 2 || p_->w2_scripts.empty()) return;
    if (index < 0) index = 0;
    p_->w2_script = index % (int)p_->w2_scripts.size();
    p_->w2_line = 0; p_->page = 0;
    p_->enter_line();
}
std::string LeafEngine::current_text() const { return p_->cur_text(); }
int LeafEngine::vm_index() const { return p_->vm_kind == 1 ? p_->w1_idx : (p_->vm_kind == 2 ? p_->w2_line : -1); }
std::string LeafEngine::status_text() const {
    std::ostringstream os;
    if (p_->vm_kind == 0) return std::string("no vm");
    os << "mode=" << (p_->vm_kind == 1 ? "WA1" : "WA2") << " script=" << p_->stats.vm_script;
    if (p_->vm_kind == 1) os << " id=" << (p_->w1_nodes.empty() ? 0 : (int)p_->w1_nodes[(size_t)p_->w1_idx].id) << " idx=" << p_->w1_idx;
    else os << " item=" << p_->w2_line << " speaker=" << p_->stats.vm_speaker;
    os << " page=" << (p_->page + 1) << "/" << p_->pages.size() << " advances=" << p_->stats.vm_advances
       << " lines=" << p_->stats.vm_lines_shown << " saves=" << p_->stats.vm_saves << " loads=" << p_->stats.vm_loads;
    return os.str();
}

bool LeafEngine::save_slot(int slot) {
    if (p_->vm_kind == 0) {
        p_->log_line("[save] slot " + std::to_string(slot) + " FAIL: no vm");
        return false;
    }
    std::string blob = p_->blob();
    std::string cur = p_->cur_text();
    for (auto& c : cur) if (c == '\n') c = ' ';
    std::string meta = (p_->vm_kind == 1 ? "WA1 " : "WA2 ") + p_->stats.vm_script + " " + std::to_string(p_->cur_index()) +
                       " page=" + std::to_string(p_->page) + " " + cur.substr(0, 120);
    std::string err;
    bool ok = false;
    if (p_->store.enabled()) ok = p_->store.save_slot("leaf", slot, meta, blob, &err);
    else { p_->mem_slots[slot] = {meta, blob}; ok = true; }
    if (ok) {
        p_->stats.vm_saves++;
        p_->log_line("[save] slot " + std::to_string(slot) + " ok " + meta + (p_->store.enabled() ? "" : " (mem)"));
    } else {
        p_->log_line("[save] slot " + std::to_string(slot) + " FAIL: " + err);
    }
    return ok;
}

bool LeafEngine::has_slot(int slot) const {
    if (p_->store.enabled()) return p_->store.has_slot("leaf", slot);
    return p_->mem_slots.count(slot) != 0;
}

bool LeafEngine::load_slot(int slot) {
    std::string meta, blob, err;
    bool got = false;
    if (p_->store.enabled()) got = p_->store.load_slot("leaf", slot, meta, blob, &err);
    else {
        auto it = p_->mem_slots.find(slot);
        if (it != p_->mem_slots.end()) { meta = it->second.first; blob = it->second.second; got = true; }
        else err = "empty slot";
    }
    auto fail = [&](const std::string& why) {
        p_->stats.vm_errors++;
        p_->log_line("[load] slot " + std::to_string(slot) + " FAIL: " + why);
        return false;
    };
    if (!got) return fail(err.empty() ? std::string("empty slot") : err);
    if (blob.size() != 7 + 1 + 20 || blob.compare(0, 7, "LEAFVM1") != 0) return fail("bad state magic");
    int kind = (unsigned char)blob[7];
    uint32_t f[5];
    for (int k = 0; k < 5; ++k) {
        const unsigned char* q = (const unsigned char*)blob.data() + 8 + k * 4;
        f[k] = (uint32_t)q[0] | ((uint32_t)q[1] << 8) | ((uint32_t)q[2] << 16) | ((uint32_t)q[3] << 24);
    }
    if (kind != p_->vm_kind) return fail("state mode mismatch");
    if (kind == 1) {
        if (f[0] >= p_->w1_nodes.size()) return fail("state node out of range");
        if ((uint32_t)p_->w1_nodes[(size_t)f[0]].id != f[4]) return fail("state id mismatch");
        p_->w1_idx = (int)f[0];
    } else if (kind == 2) {
        if (f[0] >= p_->w2_scripts.size()) return fail("state script out of range");
        if (f[1] >= p_->w2_scripts[(size_t)f[0]].lines.size()) return fail("state line out of range");
        p_->w2_script = (int)f[0];
        p_->w2_line = (int)f[1];
    } else return fail("bad state kind");
    p_->page = (int)f[2];
    p_->stats.vm_advances = f[3];
    p_->enter_line(true);
    p_->stats.vm_loads++;
    std::string cur = p_->cur_text();
    for (auto& c : cur) if (c == '\n') c = ' ';
    p_->log_line("[load] slot " + std::to_string(slot) + " ok " + std::string(kind == 1 ? "WA1" : "WA2") + " script=" +
                 p_->stats.vm_script + " idx=" + std::to_string(p_->cur_index()) + " page=" + std::to_string(p_->page) +
                 (p_->stats.vm_speaker.empty() ? std::string() : (" speaker=" + p_->stats.vm_speaker)) + " text=\"" + cur + "\"");
    return true;
}

bool LeafEngine::step(Frame& frame, AudioChunk& audio) {
    if (!p_->started) return false;
    ++p_->frames;
    audio = AudioChunk();
    if (p_->vm_kind != 0 && p_->auto_click && p_->frames - p_->last_auto_frame >= p_->auto_interval) {
        p_->last_auto_frame = p_->frames;
        p_->advance();
    }
    SoftSurface s; s.reset(kScreenW, kScreenH);
    // WHITE ALBUM themed gradient-like bands (no art decoder yet)
    s.clear(16, 22, 40, 255);
    s.fill_rect(0, 0, kScreenW, 96, 28, 42, 78, 255);
    s.fill_rect(64, 110, kScreenW - 128, 2, 220, 226, 240, 255);
    if (p_->glyph) {
        SoftTextStyle h; h.size = 40; h.r = 245; h.g = 248; h.b = 255; h.shadow = true;
        std::string title = p_->stats.title + "  [" + p_->stats.mode + " / Leaf" + (p_->vm_kind ? " VM" : "") + "]";
        soft_draw_text(s, p_->glyph, title, 72, 28, kScreenW - 144, h, 1);
        if (p_->vm_kind != 0) {
            // VM dialogue view: status line + speaker + wrapped pages of the current text record
            SoftTextStyle sm; sm.size = 20; sm.r = 170; sm.g = 190; sm.b = 220;
            soft_draw_text(s, p_->glyph, status_text(), 72, 116, kScreenW - 144, sm, 1);
            soft_draw_text(s, p_->glyph, "nodes=" + std::to_string(p_->stats.vm_nodes) + " scripts=" + std::to_string(p_->stats.vm_scripts) +
                           "  (click / Enter: next)", 72, 144, kScreenW - 144, sm, 1);
            s.fill_rect(56, 400, kScreenW - 112, 270, 8, 12, 24, 190);
            s.fill_rect(56, 400, kScreenW - 112, 2, 200, 210, 230, 255);
            if (!p_->stats.vm_speaker.empty()) {
                SoftTextStyle sp; sp.size = 30; sp.r = 255; sp.g = 214; sp.b = 140; sp.shadow = true;
                soft_draw_text(s, p_->glyph, p_->stats.vm_speaker, 88, 414, kScreenW - 176, sp, 1);
            }
            SoftTextStyle st; st.size = 28; st.r = 236; st.g = 240; st.b = 248; st.line_height = 42; st.shadow = true;
            std::string body = p_->cur_text();
            soft_draw_text(s, p_->glyph, body, 88, 466, kScreenW - 176, st, 5);
            SoftTextStyle hint; hint.size = 18; hint.r = 150; hint.g = 170; hint.b = 200;
            std::string hs = "page " + std::to_string(p_->page + 1) + "/" + std::to_string(p_->pages.size()) +
                             "   advances=" + std::to_string(p_->stats.vm_advances) +
                             "   saves=" + std::to_string(p_->stats.vm_saves) + " loads=" + std::to_string(p_->stats.vm_loads);
            soft_draw_text(s, p_->glyph, hs, 88, 686, kScreenW - 176, hint, 1);
        } else {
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
    }
    s.to_frame(frame);
    return true;
}

}  // namespace vgemu

#include "vgemu/engine.h"
namespace vgemu {
REGISTER_ENGINE(LeafEngine, "leaf", "Leaf / AQUAPLUS (WHITE ALBUM)");
}  // namespace vgemu
