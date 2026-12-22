// VGEmu core — ESCUDE "Haison" engine adapter (implementation).
// Clean-room C++17 from public format facts; see haison_engine.h header comment for
// the reference list and license notes (facts only; no third-party code copied).
#include "vgemu/haison_engine.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <set>
#include <unordered_map>

#include "vgemu/audio.h"
#include "vgemu/evb.h"
#include "vgemu/fsutil.h"
#include "vgemu/overlay.h"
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

#ifdef _WIN32
int haison_fseek64(std::FILE* f, int64_t off, int origin) { return _fseeki64(f, off, origin); }
#else
int haison_fseek64(std::FILE* f, int64_t off, int origin) { return fseeko(f, (off_t)off, origin); }
#endif

inline uint32_t rd32le(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
inline uint16_t rd16le(const uint8_t* p) { return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8)); }
inline uint16_t rd16be(const uint8_t* p) { return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]); }
inline uint32_t rd32be(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

std::string lower_ascii(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}

// Normalizes virtual member names: lowercase, '/' separators.
std::string norm_member(const std::string& name) {
    std::string out;
    out.reserve(name.size());
    for (char c : name) {
        if (c == '\\') out.push_back('/');
        else if (c >= 'A' && c <= 'Z') out.push_back((char)(c - 'A' + 'a'));
        else out.push_back(c);
    }
    return out;
}

std::string path_join(const std::string& a, const std::string& b) {
    if (a.empty()) return b;
    char last = a.back();
    if (last == '/' || last == '\\') return a + b;
    return a + "/" + b;
}

bool read_range_file(const std::string& path, uint64_t offset, uint64_t size, std::vector<uint8_t>& out,
                     std::string* err) {
    std::FILE* f = open_file_utf8(path, "rb");
    if (!f) {
        if (err) *err = "open failed: " + path;
        return false;
    }
    if (haison_fseek64(f, (int64_t)offset, SEEK_SET) != 0) {
        std::fclose(f);
        if (err) *err = "seek failed: " + path;
        return false;
    }
    out.resize((size_t)size);
    size_t got = size ? std::fread(out.data(), 1, (size_t)size, f) : 0;
    std::fclose(f);
    if (got != (size_t)size) {
        if (err) *err = "short read: " + path;
        out.clear();
        return false;
    }
    return true;
}

// ESC-ARC2 key stream (u32 wraps everywhere).
class ArcKeys {
public:
    explicit ArcKeys(uint32_t seed) : seed_(seed) {}
    uint32_t next() {
        uint32_t s = seed_ ^ 0x65AC9365u;
        uint32_t a = (((s >> 1) ^ s)) >> 3;
        uint32_t b = (((s << 1) ^ s)) << 3;
        seed_ = s ^ a ^ b;
        return seed_;
    }
    void reset(uint32_t seed) { seed_ = seed; }

private:
    uint32_t seed_;
};

void decrypt_words(std::vector<uint8_t>& data, ArcKeys& keys) {
    const size_t n = data.size() / 4;
    for (size_t i = 0; i < n; ++i) {
        uint32_t v = rd32le(data.data() + i * 4) ^ keys.next();
        data[i * 4] = (uint8_t)(v & 0xff);
        data[i * 4 + 1] = (uint8_t)((v >> 8) & 0xff);
        data[i * 4 + 2] = (uint8_t)((v >> 16) & 0xff);
        data[i * 4 + 3] = (uint8_t)((v >> 24) & 0xff);
    }
}

// MSB bit reader (concept: GARbro BitStream.cs, MIT (C) 2015 morkt; re-implemented).
class MsbBits {
public:
    MsbBits(const uint8_t* d, size_t n) : d_(d), n_(n) {}
    int get(int count) {
        while (cached_ < count) {
            if (pos_ >= n_) return -1;
            bits_ = (bits_ << 8) | d_[pos_++];
            cached_ += 8;
        }
        cached_ -= count;
        uint32_t mask = (1u << count) - 1u;
        return (int)((bits_ >> cached_) & mask);
    }

private:
    const uint8_t* d_;
    size_t n_;
    size_t pos_ = 0;
    uint32_t bits_ = 0;
    int cached_ = 0;
};

std::string cp932_to_utf8_or_raw(const uint8_t* p, size_t n) {
    std::string out;
    if (n == 0) return out;
    if (decode_text_strict(p, n, TextEncoding::Cp932, out, nullptr)) return out;
    return std::string((const char*)p, n);
}

}  // namespace

// ---- LZW "acp\0" ------------------------------------------------------------
bool haison_lzw_unpack(const uint8_t* data, size_t size, uint32_t out_size, std::vector<uint8_t>& out,
                       std::string* err) {
    if (!data) {
        if (err) *err = "null input";
        return false;
    }
    if (out_size == 0 || out_size > (1u << 28)) {
        if (err) *err = "bad unpacked size";
        return false;
    }
    MsbBits bs(data, size);
    out.assign((size_t)out_size, 0);
    std::vector<int> dict(0x8900, 0);
    int token_width = 9;
    int dict_pos = 0;
    size_t dst = 0;
    while (dst < out.size()) {
        int token = bs.get(token_width);
        if (token < 0) {
            if (err) *err = "unexpected end of LZW stream";
            return false;
        }
        if (token == 0x100) break;  // end of input
        if (token == 0x101) {       // widen token
            ++token_width;
            if (token_width > 24) {
                if (err) *err = "invalid LZW token width";
                return false;
            }
        } else if (token == 0x102) {  // reset dictionary
            token_width = 9;
            dict_pos = 0;
        } else {
            if (dict_pos >= (int)dict.size()) {
                if (err) *err = "LZW dictionary overflow";
                return false;
            }
            dict[dict_pos++] = (int)dst;
            if (token < 0x100) {
                out[dst++] = (uint8_t)token;
            } else {
                token -= 0x103;
                if (token < 0 || token >= dict_pos) {
                    if (err) *err = "invalid LZW reference";
                    return false;
                }
                int src = dict[token];
                int cnt = std::min<int>((int)(out.size() - dst), dict[token + 1] - src + 1);
                if (cnt < 0) {
                    if (err) *err = "invalid LZW copy length";
                    return false;
                }
                for (int k = 0; k < cnt; ++k) out[dst++] = out[(size_t)(src + k)];
            }
        }
    }
    out.resize(dst);
    return true;
}

// ---- HaisonArchive ----------------------------------------------------------
struct HaisonArchive::Impl {
    std::string path;
    char version = 0;
    uint32_t seed = 0;
    std::vector<HaisonArcEntry> entries;
    std::unordered_map<std::string, int> index;
    bool open = false;
};

HaisonArchive::HaisonArchive() : impl_(new Impl()) {}
HaisonArchive::~HaisonArchive() = default;
HaisonArchive::HaisonArchive(HaisonArchive&&) noexcept = default;
HaisonArchive& HaisonArchive::operator=(HaisonArchive&&) noexcept = default;

void HaisonArchive::close() {
    impl_->entries.clear();
    impl_->index.clear();
    impl_->open = false;
    impl_->path.clear();
    impl_->version = 0;
    impl_->seed = 0;
}

bool HaisonArchive::open(const std::string& path, std::string* err) {
    close();
    std::vector<uint8_t> head;
    if (!read_range_file(path, 0, 12, head, err)) return false;
    if (std::memcmp(head.data(), "ESC-ARC", 7) != 0) {
        if (err) *err = "not ESC-ARC archive";
        return false;
    }
    char ver = (char)head[7];
    if (ver != '1' && ver != '2') {
        if (err) *err = "unsupported ESC-ARC version";
        return false;
    }
    uint32_t seed = rd32le(head.data() + 8);
    ArcKeys keys(seed);
    std::vector<uint8_t> b4;
    if (!read_range_file(path, 12, 4, b4, err)) return false;
    uint32_t count = rd32le(b4.data()) ^ keys.next();
    if (count == 0 || count > 200000) {
        if (err) *err = "implausible entry count";
        return false;
    }
    uint64_t fsize = 0;
    if (!file_size_utf8(path, fsize)) fsize = 0;

    std::vector<HaisonArcEntry> entries;
    entries.reserve(count);
    if (ver == '2') {
        std::vector<uint8_t> b8;
        uint64_t pos = 16;
        if (!read_range_file(path, pos, 4, b8, err)) return false;
        uint32_t names_size = rd32le(b8.data()) ^ keys.next();
        pos += 4;
        if (names_size > (1u << 26)) {
            if (err) *err = "implausible names size";
            return false;
        }
        std::vector<uint8_t> idx, names;
        if (!read_range_file(path, pos, (uint64_t)count * 12, idx, err)) return false;
        pos += (uint64_t)count * 12;
        if (!read_range_file(path, pos, names_size, names, err)) return false;
        decrypt_words(idx, keys);
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t no = rd32le(idx.data() + (size_t)i * 12);
            uint32_t off = rd32le(idx.data() + (size_t)i * 12 + 4);
            uint32_t sz = rd32le(idx.data() + (size_t)i * 12 + 8);
            if (no >= names.size()) {
                if (err) *err = "bad name offset in index";
                return false;
            }
            size_t e = no;
            while (e < names.size() && names[e] != 0) ++e;
            HaisonArcEntry en;
            en.name = cp932_to_utf8_or_raw(names.data() + no, e - no);
            en.offset = off;
            en.size = sz;
            if (fsize && (uint64_t)off + (uint64_t)sz > fsize) {
                // Keep entry but clamp? Reject corrupted archive instead.
                if (err) *err = "entry outside archive bounds";
                return false;
            }
            entries.push_back(std::move(en));
        }
    } else {
        std::vector<uint8_t> idx;
        uint64_t pos = 16;
        if (!read_range_file(path, pos, (uint64_t)count * 0x88, idx, err)) return false;
        decrypt_words(idx, keys);
        for (uint32_t i = 0; i < count; ++i) {
            const uint8_t* r = idx.data() + (size_t)i * 0x88;
            size_t n = 0;
            while (n < 0x80 && r[n] != 0) ++n;
            HaisonArcEntry en;
            en.name = cp932_to_utf8_or_raw(r, n);
            en.offset = rd32le(r + 0x80);
            en.size = rd32le(r + 0x84);
            if (fsize && (uint64_t)en.offset + (uint64_t)en.size > fsize) {
                if (err) *err = "entry outside archive bounds";
                return false;
            }
            entries.push_back(std::move(en));
        }
    }
    impl_->path = path;
    impl_->version = ver;
    impl_->seed = seed;
    impl_->entries = std::move(entries);
    impl_->index.clear();
    impl_->index.reserve(impl_->entries.size() * 2 + 1);
    for (size_t i = 0; i < impl_->entries.size(); ++i) {
        std::string key = norm_member(impl_->entries[i].name);
        if (!impl_->index.count(key)) impl_->index[key] = (int)i;
    }
    impl_->open = true;
    return true;
}

bool HaisonArchive::is_open() const { return impl_->open; }
const std::string& HaisonArchive::path() const { return impl_->path; }
char HaisonArchive::version() const { return impl_->version; }
uint32_t HaisonArchive::seed() const { return impl_->seed; }
const std::vector<HaisonArcEntry>& HaisonArchive::entries() const { return impl_->entries; }

int HaisonArchive::find(const std::string& name) const {
    if (!impl_->open) return -1;
    auto it = impl_->index.find(norm_member(name));
    return it == impl_->index.end() ? -1 : it->second;
}

bool HaisonArchive::read_range(uint64_t offset, uint64_t size, std::vector<uint8_t>& out) const {
    return read_range_file(impl_->path, offset, size, out, nullptr);
}

bool HaisonArchive::read_entry(int idx, std::vector<uint8_t>& out, bool* was_lzw, std::string* err) const {
    if (was_lzw) *was_lzw = false;
    if (!impl_->open || idx < 0 || idx >= (int)impl_->entries.size()) {
        if (err) *err = "invalid archive entry";
        return false;
    }
    const HaisonArcEntry& e = impl_->entries[(size_t)idx];
    std::vector<uint8_t> raw;
    if (!read_range_file(impl_->path, e.offset, e.size, raw, err)) return false;
    if (raw.size() > 8 && std::memcmp(raw.data(), "acp\0", 4) == 0) {
        uint32_t usize = rd32be(raw.data() + 4);
        std::vector<uint8_t> dec;
        std::string lerr;
        if (!haison_lzw_unpack(raw.data() + 8, raw.size() - 8, usize, dec, &lerr)) {
            if (err) *err = "lzw: " + lerr;
            return false;
        }
        out.swap(dec);
        if (was_lzw) *was_lzw = true;
    } else {
        out.swap(raw);
    }
    return true;
}

// ---- text helpers -----------------------------------------------------------
std::string haison_strip_markup(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        if (s[i] != '<') {
            out.push_back(s[i++]);
            continue;
        }
        size_t close = s.find('>', i + 1);
        if (close == std::string::npos) {
            out.append(s, i, std::string::npos);
            break;
        }
        std::string tag = s.substr(i + 1, close - i - 1);
        std::string head;
        for (char c : tag) {
            if (c == ' ' || c == '\t' || c == '/' || c == '=') break;
            head.push_back((char)(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c));
        }
        if (head == "r" || head == "br") out.push_back('\n');
        i = close + 1;
    }
    return out;
}

std::string haison_sfnt_family_name(const std::vector<uint8_t>& font) {
    if (font.size() < 12) return {};
    uint32_t tag = rd32be(font.data());
    if (tag != 0x00010000u && tag != 0x4F54544Fu /*OTTO*/ && tag != 0x74727565u /*true*/ &&
        tag != 0x74746366u /*ttcf*/)
        return {};
    if (tag == 0x74746366u) return {};  // TTC not parsed here
    uint16_t num_tables = rd16be(font.data() + 4);
    const uint8_t* name_tab = nullptr;
    uint32_t name_len = 0;
    for (uint16_t i = 0; i < num_tables; ++i) {
        size_t rec = 12 + (size_t)i * 16;
        if (rec + 16 > font.size()) break;
        if (rd32be(font.data() + rec) == 0x6E616D65u /*name*/) {
            uint32_t off = rd32be(font.data() + rec + 8);
            uint32_t len = rd32be(font.data() + rec + 12);
            if ((uint64_t)off + len <= font.size()) {
                name_tab = font.data() + off;
                name_len = len;
            }
            break;
        }
    }
    if (!name_tab || name_len < 6) return {};
    uint16_t count = rd16be(name_tab + 2);
    uint16_t str_off = rd16be(name_tab + 4);
    std::string best;
    int best_score = -1;
    for (uint16_t i = 0; i < count; ++i) {
        size_t rec = 6 + (size_t)i * 12;
        if (rec + 12 > name_len) break;
        uint16_t plat = rd16be(name_tab + rec);
        uint16_t enc = rd16be(name_tab + rec + 2);
        uint16_t lang = rd16be(name_tab + rec + 4);
        uint16_t nid = rd16be(name_tab + rec + 6);
        uint16_t len = rd16be(name_tab + rec + 8);
        uint16_t off = rd16be(name_tab + rec + 10);
        if ((nid != 1 && nid != 16) || (size_t)str_off + off + len > name_len) continue;
        const uint8_t* p = name_tab + str_off + off;
        std::string name;
        if (plat == 3 || plat == 0) {
            for (uint16_t k = 0; k + 1 < len; k += 2) {
                uint16_t c = rd16be(p + k);
                if (c < 0x80) name.push_back((char)c);
                else if (c < 0x800) {
                    name.push_back((char)(0xC0 | (c >> 6)));
                    name.push_back((char)(0x80 | (c & 0x3F)));
                } else {
                    name.push_back((char)(0xE0 | (c >> 12)));
                    name.push_back((char)(0x80 | ((c >> 6) & 0x3F)));
                    name.push_back((char)(0x80 | (c & 0x3F)));
                }
            }
        } else if (plat == 1 && enc == 0) {
            name.assign((const char*)p, len);
        }
        if (name.empty()) continue;
        int score = 1;
        if (nid == 1) score += 2;
        if (plat == 3 && lang == 0x0409) score += 4;
        else if (plat == 3) score += 2;
        if (score > best_score) {
            best_score = score;
            best = name;
        }
    }
    return best;
}

}  // namespace vgemu
namespace vgemu {
namespace {

// ---- mdb ("mdb\0") database reader -----------------------------------------
struct RawCell {
    bool is_str = false;
    std::string s;
    int64_t n = 0;
};
struct RawSheet {
    std::string name;
    std::vector<std::string> cols;
    std::vector<std::vector<RawCell>> rows;
};
struct RawMdb {
    std::vector<std::string> order;
    std::map<std::string, RawSheet> sheets;
};

bool parse_mdb(const std::vector<uint8_t>& d, RawMdb& out, std::string* err) {
    if (d.size() < 4 || std::memcmp(d.data(), "mdb\0", 4) != 0) {
        if (err) *err = "not mdb";
        return false;
    }
    size_t p = 4;
    while (p + 4 <= d.size()) {
        uint32_t sheet_size = rd32le(d.data() + p);
        if (sheet_size == 0) break;
        size_t sp = p + 4;
        if (sp + sheet_size > d.size() || sheet_size < 8) {
            if (err) *err = "truncated mdb sheet header";
            return false;
        }
        auto cstr = [&](size_t text_off, size_t text_size, uint32_t off) -> std::string {
            if (off >= text_size) return {};
            size_t s = text_off + off;
            size_t e = s;
            while (e < text_off + text_size && d[e] != 0) ++e;
            return std::string((const char*)d.data() + s, e - s);
        };
        RawSheet sh;
        // Defer name resolution until the text pool is known.
        uint32_t name_off = rd32le(d.data() + sp);
        uint32_t cols = rd32le(d.data() + sp + 4);
        if (8 + (size_t)cols * 8 > sheet_size) {
            if (err) *err = "bad mdb column table";
            return false;
        }
        struct ColDef { uint16_t type, size; uint32_t name_off; };
        std::vector<ColDef> defs;
        defs.reserve(cols);
        for (uint32_t i = 0; i < cols; ++i) {
            const uint8_t* c = d.data() + sp + 8 + (size_t)i * 8;
            defs.push_back({rd16le(c), rd16le(c + 2), rd32le(c + 4)});
        }
        p = sp + sheet_size;
        if (p + 4 > d.size()) { if (err) *err = "truncated data size"; return false; }
        uint32_t data_size = rd32le(d.data() + p);
        size_t data_off = p + 4;
        p = data_off + data_size;
        if (p + 4 > d.size()) { if (err) *err = "truncated text size"; return false; }
        uint32_t text_size = rd32le(d.data() + p);
        size_t text_off = p + 4;
        p = text_off + text_size;
        if (p > d.size()) { if (err) *err = "truncated text pool"; return false; }

        auto cstr_u8 = [&](uint32_t off) -> std::string {
            std::string raw = cstr(text_off, text_size, off);
            return cp932_to_utf8_or_raw((const uint8_t*)raw.data(), raw.size());
        };
        sh.name = cstr_u8(name_off);
        size_t row_size = 0;
        sh.cols.reserve(defs.size());
        for (const auto& cd : defs) {
            sh.cols.push_back(cstr_u8(cd.name_off));
            row_size += cd.size;
        }
        if (row_size == 0) continue;
        size_t nrows = data_size / row_size;
        sh.rows.reserve(nrows);
        for (size_t r = 0; r < nrows; ++r) {
            size_t o = data_off + r * row_size;
            std::vector<RawCell> row;
            row.reserve(defs.size());
            for (const auto& cd : defs) {
                RawCell cell;
                if (cd.type == 4 && cd.size == 4) {
                    uint32_t off = rd32le(d.data() + o);
                    cell.is_str = true;
                    cell.s = cstr(text_off, text_size, off);
                } else if (cd.type == 1) {
                    if (cd.size == 1) cell.n = (int8_t)d[o];
                    else if (cd.size == 2) cell.n = (int16_t)rd16le(d.data() + o);
                    else if (cd.size == 4) cell.n = (int32_t)rd32le(d.data() + o);
                }
                row.push_back(std::move(cell));
                o += cd.size;
            }
            sh.rows.push_back(std::move(row));
        }
        out.order.push_back(sh.name);
        out.sheets[sh.name] = std::move(sh);
    }
    return true;
}

const RawCell* mdb_cell(const RawMdb& m, const std::string& sheet, size_t row, const char* col) {
    auto it = m.sheets.find(sheet);
    if (it == m.sheets.end() || row >= it->second.rows.size()) return nullptr;
    const RawSheet& sh = it->second;
    for (size_t c = 0; c < sh.cols.size(); ++c) {
        if (sh.cols[c] == col && c < sh.rows[row].size()) return &sh.rows[row][c];
    }
    // Prefix match fallback (column names can contain truncated UTF-8 in some DBs).
    size_t clen = std::strlen(col);
    for (size_t c = 0; c < sh.cols.size(); ++c) {
        if (sh.cols[c].compare(0, clen, col) == 0 && c < sh.rows[row].size()) return &sh.rows[row][c];
    }
    return nullptr;
}
std::string mdb_str(const RawMdb& m, const std::string& sheet, size_t row, const char* col) {
    const RawCell* c = mdb_cell(m, sheet, row, col);
    return (c && c->is_str) ? c->s : std::string();
}
int64_t mdb_num(const RawMdb& m, const std::string& sheet, size_t row, const char* col) {
    const RawCell* c = mdb_cell(m, sheet, row, col);
    return c ? c->n : 0;
}
size_t mdb_rows(const RawMdb& m, const std::string& sheet) {
    auto it = m.sheets.find(sheet);
    return it == m.sheets.end() ? 0 : it->second.rows.size();
}

// ---- script bytecode opcodes (misc/script.inc facts) -----------------------
int haison_param_count(uint8_t op) {
    switch (op) {
        case 2: case 4: case 5: case 7: case 8: case 9: case 10: case 11: case 12:
        case 13: case 15: case 16: case 17: case 40: case 41: case 44: case 45:
            return 1;
        case 43:
            return 2;  // INST_OPTION: mess_id, target_pc
        default:
            return 0;
    }
}

struct BgInfo { std::string id, file, option; };
struct RawName { std::string text, face; uint32_t color = 0, char_id = 0, group = 0; };
struct RawScript { std::string id, file, title; };
struct RawBg { std::string id, file, option; };
struct RawBgm { std::string id, file, title; };

}  // namespace

// ---- engine implementation --------------------------------------------------
struct HaisonEngine::Impl {
    GameSource src;
    VgemuConfig cfg;
    std::string err_, log_;
    HaisonStats stats;

    std::vector<HaisonArchive> archives_;
    std::unordered_map<std::string, int> arc_idx_;
    std::vector<std::string> arc_names_;
    std::vector<std::shared_ptr<EvbArchive>> evbs_;
    std::vector<std::string> evb_names_;

    // raw (undecoded) DB rows
    std::vector<RawScript> raw_scripts_;
    std::vector<RawName> raw_names_;
    std::vector<RawBg> raw_bgs_;
    std::vector<RawBgm> raw_bgms_;
    std::vector<std::pair<std::string, std::string>> raw_localize_;

    // decoded
    std::vector<std::string> names_;       // decoded speaker labels ("" when empty)
    std::vector<std::string> name_faces_;
    std::map<std::string, std::string> localize_;
    std::vector<BgInfo> bgs_;
    std::vector<std::string> bgm_ids_, bgm_files_;
    TextEncoding dataset_enc_ = TextEncoding::Unknown;
    int log_fail_decode_ = 2;

    // script traces
    std::vector<HaisonScriptTrace> traces_;
    std::vector<int> story_order_;
    size_t story_order_pos_ = 0;
    int line_idx_ = 0;
    int total_lines_ = 0;
    std::string cur_speaker_, cur_text_;
    int cur_line_no_ = 0, cur_mess_id_ = 0;
    bool line_dirty_ = true;

    // rendering / state
    int phase_ = -1;
    int variant_ = 0;  // 1 = Haison, 2 = Haison2
    int forced_tz_ = 0;
    int pointer_x_ = 0, pointer_y_ = 0;
    bool pending_confirm_ = false, pending_cancel_ = false;
    bool auto_click_ = false;
    int auto_frames_ = 0;
    bool exited_ = false;
    SoftSurface surface_, title_surface_, story_bg_;
    bool title_ready_ = false, story_bg_ready_ = false;
    SoftGlyphRaster glyph_;
    bool glyph_from_caller_ = false;
    std::unordered_map<std::string, Image> img_cache_;
    std::string story_bg_name_;
    // audio
    OggPcm bgm_pcm_;
    size_t bgm_pos_ = 0;
    bool bgm_ready_ = false;
#ifdef _WIN32
    std::wstring private_font_path_;
#endif

    void log_line(const std::string& s) {
        log_ += s;
        if (log_.empty() || log_.back() != '\n') log_ += "\n";
    }

    int find_archive(const std::string& stem) const {
        auto it = arc_idx_.find(lower_ascii(stem));
        return it == arc_idx_.end() ? -1 : it->second;
    }

    std::string decode_auto_bytes(const uint8_t* p, size_t n) {
        if (n == 0) return {};
        if (cfg.text.has_encoding) return decode_bytes(p, n);
        std::string out, derr;
        TextEncoding used = TextEncoding::Unknown;
        if (decode_text_auto_strict(p, n, TextEncoding::Unknown, out, &used, &derr)) return out;
        return {};
    }
    std::string decode_auto_str(const std::string& s) {
        return decode_auto_bytes((const uint8_t*)s.data(), s.size());
    }

    std::string decode_bytes(const uint8_t* p, size_t n) {
        if (n == 0) return {};
        if (cfg.text.has_encoding) {
            std::string out, derr;
            TextEncoding used = TextEncoding::Unknown;
            if (game_config_decode_text(cfg, p, n, out, &used, &derr)) {
                stats.config_encoding_used++;
                return out;
            }
            stats.text_decode_failed++;
            if (log_fail_decode_ > 0) {
                --log_fail_decode_;
                log_line("[decode] explicit encoding strict decode failed: " + derr);
            }
            return {};
        }
        std::string out, derr;
        if (dataset_enc_ != TextEncoding::Unknown && decode_text_strict(p, n, dataset_enc_, out, &derr))
            return out;
        TextEncoding used = TextEncoding::Unknown;
        if (decode_text_auto_strict(p, n, TextEncoding::Unknown, out, &used, &derr)) return out;
        stats.text_decode_failed++;
        if (log_fail_decode_ > 0) {
            --log_fail_decode_;
            log_line("[decode] auto strict decode failed: " + derr);
        }
        return {};
    }
    std::string decode_str(const std::string& s) { return decode_bytes((const uint8_t*)s.data(), s.size()); }

    int timezone() const {
        if (forced_tz_ >= 1 && forced_tz_ <= 3) return forced_tz_;
        std::time_t t = std::time(nullptr);
        std::tm tmv{};
#ifdef _WIN32
        localtime_s(&tmv, &t);
#else
        localtime_r(&t, &tmv);
#endif
        if (tmv.tm_hour >= 6 && tmv.tm_hour < 17) return 1;
        if (tmv.tm_hour >= 17 && tmv.tm_hour < 18) return 2;
        return 3;
    }

    // -- archive scan -------------------------------------------------------
    void scan_archives() {
        std::vector<DirEntry> list;
        if (!list_dir_utf8(src.root, list)) return;
        std::vector<std::string> names;
        for (const auto& e : list) {
            if (e.is_dir) continue;
            std::string low = lower_ascii(e.name);
            if (low.size() > 4 && low.compare(low.size() - 4, 4, ".bin") == 0) names.push_back(e.name);
        }
        std::sort(names.begin(), names.end());
        for (const auto& n : names) {
            HaisonArchive arc;
            std::string aerr;
            if (!arc.open(path_join(src.root, n), &aerr)) continue;
            std::string stem = n.substr(0, n.size() - 4);
            int idx = (int)archives_.size();
            stats.archives++;
            stats.archive_entries += (int)arc.entries().size();
            arc_idx_[lower_ascii(stem)] = idx;
            arc_names_.push_back(lower_ascii(stem));
            log_line("[archive] " + n + " v" + std::string(1, arc.version()) + " seed=" +
                     std::to_string(arc.seed()) + " entries=" + std::to_string(arc.entries().size()));
            archives_.push_back(std::move(arc));
        }
    }

    // Read-only Enigma Virtual Box patch data layer (external "EVB\0" container such as
    // haison2_ai.dll). Only data files are read; protected launchers are never executed.
    bool read_evb(const std::string& name, std::vector<uint8_t>& out) const {
        for (size_t i = 0; i < evbs_.size(); ++i) {
            int idx = evbs_[i]->find(name);
            if (idx < 0) continue;
            std::string e;
            if (evbs_[i]->read((size_t)idx, out, &e)) return true;
        }
        return false;
    }

    void scan_evb_patch() {
        std::vector<DirEntry> list;
        if (!list_dir_utf8(src.root, list)) return;
        for (const auto& e : list) {
            if (e.is_dir) continue;
            std::string low = lower_ascii(e.name);
            bool cand = low.size() > 4 && (low.compare(low.size() - 4, 4, ".dll") == 0 ||
                                           low.compare(low.size() - 4, 4, ".evb") == 0 ||
                                           low.compare(low.size() - 4, 4, ".box") == 0);
            if (!cand) continue;
            std::vector<uint8_t> magic;
            if (!read_range_file(path_join(src.root, e.name), 0, 4, magic, nullptr)) continue;
            if (magic.size() < 4 || magic[0] != 'E' || magic[1] != 'V' || magic[2] != 'B' || magic[3] != 0) continue;
            auto ev = std::make_shared<EvbArchive>();
            std::string err;
            if (!ev->open(path_join(src.root, e.name), &err)) {
                log_line("[evb] open failed " + e.name + ": " + err);
                continue;
            }
            stats.evb_containers++;
            stats.evb_entries += (int)ev->size();
            evbs_.push_back(ev);
            evb_names_.push_back(e.name);
            log_line("[evb] patch container=" + e.name + " entries=" + std::to_string(ev->size()) +
                     " folders=" + std::to_string(ev->info().folder_count) + " (read-only overlay; not executed)");
        }
    }

    bool read_member(const std::string& stem, const std::string& member, std::vector<uint8_t>& out) {
        int ai = find_archive(stem);
        if (ai < 0) return false;
        int ei = archives_[(size_t)ai].find(member);
        if (ei < 0) return false;
        std::string e;
        return archives_[(size_t)ai].read_entry(ei, out, nullptr, &e);
    }

    // -- database load ------------------------------------------------------
    void parse_databases() {
        int di = find_archive("data");
        if (di < 0) {
            log_line("[db] data archive missing");
            return;
        }
        const HaisonArchive& arc = archives_[(size_t)di];
        stats.data_entries = (int)arc.entries().size();
        for (int i = 0; i < (int)arc.entries().size(); ++i) {
            std::string low = lower_ascii(norm_member(arc.entries()[(size_t)i].name));
            size_t slash = low.find_last_of('/');
            std::string base = slash == std::string::npos ? low : low.substr(slash + 1);
            if (base.rfind("db_", 0) != 0 || base.size() < 8 || base.compare(base.size() - 4, 4, ".bin") != 0)
                continue;
            std::vector<uint8_t> data;
            std::string e;
            bool from_evb = read_evb("data/" + base, data);
            if (from_evb) {
                stats.evb_db_overrides++;
                log_line("[evb] override data/" + base + " (" + std::to_string(data.size()) + "B)");
            } else if (!arc.read_entry(i, data, nullptr, &e)) {
                log_line("[db] read failed: " + base + " " + e);
                continue;
            }
            RawMdb m;
            if (!parse_mdb(data, m, &e)) {
                log_line("[db] parse failed: " + base + " " + e);
                continue;
            }
            stats.db_sheets += (int)m.order.size();
            log_line("[db] " + base + " sheets=" + std::to_string(m.order.size()));
            if (base == "db_scripts.bin") {
                for (size_t r = 0; r < mdb_rows(m, "スクリプト"); ++r) {
                    RawScript s;
                    s.id = mdb_str(m, "スクリプト", r, "ID");
                    s.file = mdb_str(m, "スクリプト", r, "ファイル");
                    s.title = mdb_str(m, "スクリプト", r, "タイトル");
                    raw_scripts_.push_back(std::move(s));
                }
                for (size_t r = 0; r < mdb_rows(m, "登場人物"); ++r) {
                    RawName n;
                    n.text = mdb_str(m, "登場人物", r, "名前");
                    n.color = (uint32_t)mdb_num(m, "登場人物", r, "文字色");
                    n.char_id = (uint32_t)mdb_num(m, "登場人物", r, "キャラID");
                    n.group = (uint32_t)mdb_num(m, "登場人物", r, "音声グループ");
                    n.face = mdb_str(m, "登場人物", r, "顔画像");
                    raw_names_.push_back(std::move(n));
                }
            } else if (base == "db_localize.bin") {
                for (size_t r = 0; r < mdb_rows(m, "TEXT"); ++r) {
                    raw_localize_.emplace_back(mdb_str(m, "TEXT", r, "ID"), mdb_str(m, "TEXT", r, "Text"));
                }
            } else if (base == "db_graphics.bin") {
                for (size_t r = 0; r < mdb_rows(m, "背景"); ++r) {
                    RawBg b;
                    b.id = mdb_str(m, "背景", r, "ID");
                    b.file = mdb_str(m, "背景", r, "ファイル");
                    b.option = mdb_str(m, "背景", r, "オプション");
                    raw_bgs_.push_back(std::move(b));
                }
            } else if (base == "db_sounds.bin") {
                // Sheet name "ＢＧＭ" (fullwidth). Match by first sheet if literal lookup fails.
                size_t rows = mdb_rows(m, "ＢＧＭ");
                std::string sheet = "ＢＧＭ";
                if (rows == 0 && !m.order.empty()) {
                    sheet = m.order.front();
                    rows = mdb_rows(m, sheet);
                }
                for (size_t r = 0; r < rows; ++r) {
                    RawBgm b;
                    b.id = mdb_str(m, sheet, r, "ID");
                    b.file = mdb_str(m, sheet, r, "ファイル");
                    b.title = mdb_str(m, sheet, r, "曲名");
                    raw_bgms_.push_back(std::move(b));
                }
            }
        }
    }

    // -- dataset encoding detection ----------------------------------------
    void collect_mess_samples(std::vector<std::string>& samples, size_t want) const {
        int si = find_archive("script");
        if (si < 0) return;
        const HaisonArchive& arc = archives_[(size_t)si];
        int files = 0;
        for (int i = 0; i < (int)arc.entries().size() && samples.size() < want && files < 4; ++i) {
            std::string nm = norm_member(arc.entries()[(size_t)i].name);
            if (nm.size() < 4 || nm.compare(nm.size() - 4, 4, ".001") != 0) continue;
            ++files;
            std::vector<uint8_t> d;
            if (!read_evb("script/" + nm, d)) {
                if (!arc.read_entry(i, d, nullptr, nullptr)) continue;
            }
            if (d.size() < 16 || std::memcmp(d.data(), "@mess:__", 8) != 0) continue;
            uint32_t count = rd32le(d.data() + 8);
            uint32_t size = rd32le(d.data() + 12);
            if (count > 100000 || (uint64_t)16 + (uint64_t)count * 4 + size > d.size()) continue;
            size_t body_off = 16 + (size_t)count * 4;
            std::vector<uint8_t> body(d.begin() + (ptrdiff_t)body_off, d.begin() + (ptrdiff_t)(body_off + size));
            for (auto& b : body) b = (uint8_t)(b ^ 0x55);
            for (uint32_t k = 0; k < count && samples.size() < want; ++k) {
                uint32_t off = rd32le(d.data() + 16 + (size_t)k * 4);
                if (off >= size) continue;
                size_t e = off;
                while (e < size && body[e] != 0) ++e;
                if (e - off >= 10) samples.emplace_back((const char*)body.data() + off, e - off);
            }
        }
    }

    void detect_dataset_encoding() {
        if (cfg.text.has_encoding) {
            dataset_enc_ = cfg.text.encoding;
            stats.encoding = cfg.text.encoding_name.empty() ? text_encoding_canonical_name(dataset_enc_)
                                                           : cfg.text.encoding_name;
            log_line("[encoding] explicit from game_config: " + stats.encoding + " (" + cfg.text.encoding_source + ")");
            return;
        }
        std::vector<std::string> samples;
        collect_mess_samples(samples, 60);
        static const uint32_t kSimp[] = {0x7684,0x4e86,0x662f,0x6211,0x4f60,0x4ed6,0x5728,0x6709,0x8fd9,0x4eec,
            0x4e2a,0x5979,0x5417,0x5462,0x4e48,0x4e3a,0x548c,0x5c31,0x90fd,0x800c,0x53ca,0x4e0e,0x7740,0x8fc7,
            0x4e5f,0x5f88,0x5230,0x8bf4,0x8981,0x4f1a,0x53ef,0x6ca1,0x597d,0x81ea,0x5df1,0x8fd8,0x540e,0x91cc,
            0x65f6,0x4f46,0x88ab,0x628a,0x4ec0,0x500d,0x4e0d,0x4e00,0x4e0a,0x4e0b,0x6765,0x53bb};
        int gbk_score = 0, cp_score = 0, utf8_ok = 0;
        for (const auto& s : samples) {
            std::string out;
            if (decode_text_strict((const uint8_t*)s.data(), s.size(), TextEncoding::Gbk, out, nullptr)) {
                int simp = 0, han = 0;
                for (uint32_t cp : utf8_codepoints(out)) {
                    if (cp >= 0x4E00 && cp <= 0x9FFF) {
                        ++han;
                        for (uint32_t k : kSimp)
                            if (cp == k) { ++simp; break; }
                    }
                }
                gbk_score += simp * 5 + han;
            }
            if (decode_text_strict((const uint8_t*)s.data(), s.size(), TextEncoding::Cp932, out, nullptr)) {
                int kana = 0, han = 0;
                for (uint32_t cp : utf8_codepoints(out)) {
                    if (cp >= 0x3040 && cp <= 0x30FF) ++kana;
                    else if (cp >= 0x4E00 && cp <= 0x9FFF) ++han;
                }
                cp_score += kana * 5 + han;
            }
            if (decode_text_strict((const uint8_t*)s.data(), s.size(), TextEncoding::Utf8, out, nullptr)) ++utf8_ok;
        }
        if (samples.empty()) {
            dataset_enc_ = TextEncoding::Cp932;
        } else if (utf8_ok == (int)samples.size() && cp_score == 0) {
            dataset_enc_ = TextEncoding::Utf8;
        } else if (gbk_score > cp_score) {
            dataset_enc_ = TextEncoding::Gbk;
        } else if (cp_score > 0) {
            dataset_enc_ = TextEncoding::Cp932;
        } else {
            dataset_enc_ = gbk_score > 0 ? TextEncoding::Gbk : TextEncoding::Cp932;
        }
        stats.encoding = text_encoding_canonical_name(dataset_enc_);
        log_line("[encoding] auto dataset encoding=" + stats.encoding + " samples=" + std::to_string(samples.size()) +
                 " gbk_score=" + std::to_string(gbk_score) + " cp932_score=" + std::to_string(cp_score));
    }

    void decode_metadata() {
        for (const auto& r : raw_scripts_) {
            HaisonScriptTrace t;
            t.id = decode_str(r.id);
            t.file = decode_str(r.file);
            t.title = decode_auto_str(r.title);
            traces_.push_back(std::move(t));
        }
        stats.scripts_total = (int)traces_.size();
        names_.reserve(raw_names_.size());
        name_faces_.reserve(raw_names_.size());
        for (const auto& n : raw_names_) {
            names_.push_back(decode_str(n.text));
            name_faces_.push_back(decode_auto_str(n.face));
        }
        stats.name_entries = (int)raw_names_.size();
        for (const auto& l : raw_localize_) {
            // Interface text table stays Shift-JIS in both releases (even when the
            // machine-translation patch rewrites script.bin/data.bin names): prefer CP932.
            std::string key = decode_auto_str(l.first);
            std::string val = decode_configure(l.second);
            if (!key.empty()) localize_[key] = val;
        }
        for (const auto& b : raw_bgs_) {
            BgInfo info;
            info.id = decode_str(b.id);
            info.file = decode_str(b.file);
            info.option = decode_auto_str(b.option);
            bgs_.push_back(std::move(info));
        }
        stats.bg_entries = (int)bgs_.size();
        for (const auto& b : raw_bgms_) {
            bgm_ids_.push_back(decode_str(b.id));
            bgm_files_.push_back(decode_str(b.file));
        }
        stats.bgm_entries = (int)bgm_ids_.size();
        auto it = localize_.find("LT_SYS_PRODUCT");
        if (it != localize_.end() && !it->second.empty()) stats.title = it->second;
    }

    // -- script trace -------------------------------------------------------
    bool parse_mess(const std::vector<uint8_t>& d, std::vector<std::string>& mess, bool& xor55,
                    std::vector<std::string>& raw_lines_unused) {
        (void)raw_lines_unused;
        mess.clear();
        xor55 = false;
        if (d.size() >= 8 && std::memcmp(d.data(), "@mess:__", 8) == 0) {
            xor55 = true;
            if (d.size() < 16) return false;
            uint32_t count = rd32le(d.data() + 8);
            uint32_t size = rd32le(d.data() + 12);
            uint64_t body_off = 16ull + (uint64_t)count * 4ull;
            if (count > 200000 || body_off + size > d.size()) return false;
            std::vector<uint8_t> body(d.begin() + (ptrdiff_t)body_off, d.begin() + (ptrdiff_t)(body_off + size));
            for (auto& b : body) b = (uint8_t)(b ^ 0x55);
            mess.resize(count);
            for (uint32_t i = 0; i < count; ++i) {
                uint32_t off = rd32le(d.data() + 16 + (size_t)i * 4);
                if (off >= size) continue;
                size_t e = off;
                while (e < size && body[e] != 0) ++e;
                mess[i].assign((const char*)body.data() + off, e - off);
            }
            return true;
        }
        // Plaintext variant (engine load_script_mess non-scrambled path): newline separated.
        std::string cur;
        for (uint8_t c : d) {
            if (c == '\r') continue;
            if (c == '\n') {
                mess.push_back(cur);
                cur.clear();
            } else {
                cur.push_back((char)c);
            }
        }
        if (!cur.empty()) mess.push_back(cur);
        return true;
    }

    void load_all_scripts() {
        int si = find_archive("script");
        int loaded = 0, with_mess = 0, mismatch = 0, total_mess = 0, total_text = 0, total_opt = 0;
        for (size_t t = 0; t < traces_.size(); ++t) {
            HaisonScriptTrace& tr = traces_[t];
            if (tr.file.empty() || si < 0) continue;
            std::string file = tr.file;
            for (char& c : file)
                if (c == '\\') c = '/';
            const HaisonArchive& arc = archives_[(size_t)si];
            std::vector<uint8_t> bin_data, mess_data;
            bool have_bin = false, have_mess = false;
            int bi = arc.find(file + ".bin");
            int mi = arc.find(file + ".001");
            if (read_evb("script/" + file + ".bin", bin_data)) have_bin = true;
            else if (bi >= 0) have_bin = arc.read_entry(bi, bin_data, nullptr, nullptr);
            if (read_evb("script/" + file + ".001", mess_data)) {
                have_mess = true;
                stats.evb_script_overrides++;
            } else if (mi >= 0) have_mess = arc.read_entry(mi, mess_data, nullptr, nullptr);

            std::vector<std::string> mess_raw;
            bool xor55 = false;
            std::vector<std::string> unused;
            bool mess_ok = have_mess && parse_mess(mess_data, mess_raw, xor55, unused);
            tr.mess_ok = mess_ok;
            tr.mess_xor55 = xor55;
            if (mess_ok) {
                tr.mess_count = (int)mess_raw.size();
                total_mess += tr.mess_count;
                ++with_mess;
            }
            if (have_bin && bin_data.size() >= 24 && std::memcmp(bin_data.data(), "@code:__", 8) == 0) {
                uint32_t code_size = rd32le(bin_data.data() + 8);
                uint32_t hdr_mess = rd32le(bin_data.data() + 20);
                if ((uint64_t)24 + code_size > bin_data.size()) code_size = (uint32_t)(bin_data.size() - 24);
                if (!mess_ok) tr.mess_count = (int)hdr_mess;
                const uint8_t* code = bin_data.data() + 24;
                size_t pc = 0;
                int cur_name = 0, cur_line = 0, text_ops = 0, opt_ops = 0;
                auto decode_at = [&](int idx) -> std::string {
                    if (idx < 0 || idx >= (int)mess_raw.size()) return {};
                    return decode_str(mess_raw[(size_t)idx]);
                };
                while (pc < code_size) {
                    uint8_t op = code[pc++];
                    int nparam = haison_param_count(op);
                    if (pc + (size_t)nparam * 4 > code_size) break;
                    int32_t a0 = nparam > 0 ? (int32_t)rd32le(code + pc) : 0;
                    int32_t a1 = nparam > 1 ? (int32_t)rd32le(code + pc + 4) : 0; (void)a1;
                    pc += (size_t)nparam * 4;
                    if (op == 40) {
                        cur_name = (int)a0;
                    } else if (op == 45) {
                        cur_line = (int)a0;
                    } else if (op == 41) {
                        ++text_ops;
                        HaisonLine ln;
                        ln.is_option = false;
                        ln.line = cur_line;
                        ln.name_id = cur_name;
                        ln.mess_id = (int)a0;
                        if (cur_name >= 0 && cur_name < (int)names_.size()) ln.speaker = names_[(size_t)cur_name];
                        ln.raw = decode_at((int)a0);
                        ln.text = haison_strip_markup(ln.raw);
                        tr.lines.push_back(std::move(ln));
                    } else if (op == 43) {
                        ++opt_ops;
                        HaisonLine ln;
                        ln.is_option = true;
                        ln.line = cur_line;
                        ln.name_id = 0;
                        ln.mess_id = (int)a0;
                        ln.raw = decode_at((int)a0);
                        ln.text = haison_strip_markup(ln.raw);
                        tr.lines.push_back(std::move(ln));
                    }
                }
                tr.bin_ok = true;
                tr.text_ops = text_ops;
                tr.option_ops = opt_ops;
                total_text += text_ops;
                total_opt += opt_ops;
                ++loaded;
                if (mess_ok && text_ops != tr.mess_count) ++mismatch;
            }
        }
        stats.scripts_loaded = loaded;
        stats.scripts_with_mess = with_mess;
        stats.mess_lines = total_mess;
        stats.text_instructions = total_text;
        stats.option_instructions = total_opt;
        stats.scripts_mismatch = mismatch;
        total_lines_ = 0;
        for (size_t i = 0; i < traces_.size(); ++i) {
            const HaisonScriptTrace& tr = traces_[i];
            if (!tr.mess_ok || tr.lines.empty()) continue;
            std::string f = lower_ascii(tr.file);
            if (f.rfind("z_", 0) == 0) continue;
            if (f.find("staff") != std::string::npos) continue;
            story_order_.push_back((int)i);
            total_lines_ += (int)tr.lines.size();
        }
        log_line("[script] rows=" + std::to_string(stats.scripts_total) + " loaded=" + std::to_string(loaded) +
                 " with_mess=" + std::to_string(with_mess) + " mess_lines=" + std::to_string(total_mess) +
                 " text_ops=" + std::to_string(total_text) + " option_ops=" + std::to_string(total_opt) +
                 " mismatch=" + std::to_string(mismatch));
    }

    // -- image cache / composition -----------------------------------------
    const Image* load_cached(const std::string& stem, const std::string& member) {
        std::string key = lower_ascii(stem) + "|" + norm_member(member);
        auto it = img_cache_.find(key);
        if (it != img_cache_.end()) {
            if (it->second.width > 0) return &it->second;
            return nullptr;
        }
        Image img;
        bool ok = false;
        int ai = find_archive(stem);
        if (ai >= 0) {
            int ei = archives_[(size_t)ai].find(member);
            if (ei >= 0) {
                std::vector<uint8_t> data;
                std::string e;
                if (archives_[(size_t)ai].read_entry(ei, data, nullptr, &e) && !data.empty()) {
                    static const uint8_t kPng[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
                    if (data.size() >= 8 && std::memcmp(data.data(), kPng, 8) == 0) {
                        std::string perr;
                        ok = png_decode(data.data(), data.size(), img, &perr);
                        if (!ok) log_line("[image] png decode failed: " + member + " " + perr);
                    } else {
                        log_line("[image] not png: " + member);
                    }
                } else {
                    log_line("[image] read failed: " + member + " " + e);
                }
            } else {
                log_line("[image] member missing: " + member);
            }
        }
        if (ok && img.width > 0 && img.height > 0) {
            stats.images_decoded++;
            img_cache_[key] = std::move(img);
            return &img_cache_[key];
        }
        stats.images_failed++;
        img_cache_[key] = Image();
        return nullptr;
    }

    static void blit_onto(Image& dst, const Image& src, int sx, int sy, int sw, int sh, int dx, int dy,
                          uint8_t opacity) {
        if (dst.width <= 0 || dst.height <= 0 || dst.bgra.empty()) return;
        if (src.width <= 0 || src.height <= 0 || src.bgra.empty()) return;
        int x0 = std::max(0, sx), y0 = std::max(0, sy);
        int x1 = std::min(src.width, sx + sw), y1 = std::min(src.height, sy + sh);
        for (int yy = y0; yy < y1; ++yy) {
            int ty = dy + (yy - sy);
            if (ty < 0 || ty >= dst.height) continue;
            for (int xx = x0; xx < x1; ++xx) {
                int tx = dx + (xx - sx);
                if (tx < 0 || tx >= dst.width) continue;
                const uint8_t* s = &src.bgra[((size_t)yy * src.width + xx) * 4];
                uint32_t a = src.has_alpha ? (uint32_t)s[3] * opacity / 255 : opacity;
                if (!a) continue;
                uint8_t* d = &dst.bgra[((size_t)ty * dst.width + tx) * 4];
                if (a >= 255) {
                    d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = 255;
                } else {
                    uint32_t inv = 255 - a;
                    d[0] = (uint8_t)((s[0] * a + d[0] * inv + 127) / 255);
                    d[1] = (uint8_t)((s[1] * a + d[1] * inv + 127) / 255);
                    d[2] = (uint8_t)((s[2] * a + d[2] * inv + 127) / 255);
                    d[3] = 255;
                }
            }
        }
    }
    static void blit_onto(Image& dst, const Image& src, int dx, int dy, uint8_t opacity = 255) {
        blit_onto(dst, src, 0, 0, src.width, src.height, dx, dy, opacity);
    }
    static Image make_canvas(int w, int h) {
        Image img;
        img.width = w;
        img.height = h;
        img.has_alpha = true;
        img.bgra.assign((size_t)w * (size_t)h * 4, 0);
        return img;
    }

    // -- title composition (layout facts: sys/title.c) ----------------------
    void build_title() {
        title_surface_.reset(kScreenW, kScreenH);
        title_surface_.clear(0, 0, 0, 255);
        title_ready_ = false;
        const int tz = timezone();
        stats.title_images = 0;
        bool any = false;
        if (variant_ == 1) {
            std::string bgm = "0/bg_title_base0" + std::to_string(tz) + ".png";
            const Image* bg = load_cached("bg", bgm);
            if (!bg) {
                bgm = "0/bg_title_base01.png";
                bg = load_cached("bg", bgm);
            }
            if (bg) {
                title_surface_.blit_bgra(*bg, (kScreenW - bg->width) / 2, (kScreenH - bg->height) / 2);
                stats.title_bg_loaded = 1;
                any = true;
                log_line("[title] bg=" + bgm + " " + std::to_string(bg->width) + "x" + std::to_string(bg->height));
            }
            const Image* shadow = load_cached("gfx", "sys/title/logo_shadow.png");
            const Image* base = load_cached("gfx", "sys/title/logo_base.png");
            const Image* text = load_cached("gfx", "sys/title/logo_text.png");
            const Image* copyright = load_cached("gfx", "sys/title/copyright.png");
            const Image* menu = load_cached("gfx", "sys/title/menu_text.png");
            const Image* light = load_cached("gfx", "sys/title/light.png");
            stats.title_images = (shadow ? 1 : 0) + (base ? 1 : 0) + (text ? 1 : 0) + (copyright ? 1 : 0) +
                                 (menu ? 1 : 0) + (light ? 1 : 0);
            if (shadow) { title_surface_.blit_bgra(*shadow, 656 - 108, 320 - 290); any = true; }
            if (base) { title_surface_.blit_bgra(*base, 656 - 91, 320 - 273); any = true; }
            if (text) { title_surface_.blit_bgra(*text, 656 - 84, 320 - 257); any = true; }
            if (copyright) { title_surface_.blit_bgra(*copyright, 640 - 178, 704 - 7); any = true; }
            if (menu) {
                // menu_text.png: 1148x232, 4 rows of 58px (row0 dark/disabled, row1 enabled/pink).
                struct MItem { int sx, sw; bool enabled; };
                static const MItem items[7] = {
                    {0, 196, false},    // CONTINUE (no save data)
                    {196, 194, true},   // NEW GAME
                    {390, 108, false},  // LOAD
                    {498, 144, true},   // CONFIG
                    {642, 135, false},  // EXTRA (game_clear == 0)
                    {777, 262, true},   // OFFICIAL SITE
                    {1039, 109, true},  // QUIT
                };
                for (int i = 0; i < 7; ++i) {
                    int sy = items[i].enabled ? 58 : 0;
                    int dx = 1256 - items[i].sw;
                    int dy = 246 + i * 59 - 34;
                    title_surface_.blit_bgra_rect(*menu, items[i].sx, sy, items[i].sw, 58, dx, dy, 255);
                }
                any = true;
            }
        } else {
            char tzstr[8];
            std::snprintf(tzstr, sizeof(tzstr), "%02d", tz);
            std::string bgm = std::string("sys/title/") + tzstr + "/bg.png";
            const Image* bg = load_cached("gfx", bgm);
            if (!bg) {
                bgm = "sys/title/01/bg.png";
                bg = load_cached("gfx", bgm);
            }
            if (bg) {
                title_surface_.blit_bgra(*bg, (kScreenW - bg->width) / 2, (kScreenH - bg->height) / 2);
                stats.title_bg_loaded = 1;
                any = true;
                log_line("[title] bg=" + bgm + " " + std::to_string(bg->width) + "x" + std::to_string(bg->height));
            }
            const Image* thicket = load_cached("gfx", std::string("sys/title/") + tzstr + "/thicket.png");
            if (!thicket) thicket = load_cached("gfx", "sys/title/01/thicket.png");
            if (thicket) {
                title_surface_.blit_bgra(*thicket, (kScreenW - thicket->width) / 2, (kScreenH - thicket->height) / 2);
                any = true;
            }
            const Image* b0 = load_cached("gfx", "sys/title/logo_base00.png");
            const Image* b1 = load_cached("gfx", "sys/title/logo_base01.png");
            const Image* b2 = load_cached("gfx", "sys/title/logo_base02.png");
            const Image* d0 = load_cached("gfx", "sys/title/logo_deco00.png");
            const Image* d1 = load_cached("gfx", "sys/title/logo_deco01.png");
            const Image* t0 = load_cached("gfx", "sys/title/logo_text00.png");
            const Image* t1 = load_cached("gfx", "sys/title/logo_text01.png");
            const Image* s0 = load_cached("gfx", "sys/title/logo_sub00.png");
            const Image* s1 = load_cached("gfx", "sys/title/logo_sub01.png");
            const Image* menu = load_cached("gfx", "sys/title/menu_button.png");
            const Image* copyright = load_cached("gfx", "sys/title/copyright.png");
            stats.title_images = (b0 ? 1 : 0) + (b1 ? 1 : 0) + (b2 ? 1 : 0) + (d0 ? 1 : 0) + (d1 ? 1 : 0) +
                                 (t0 ? 1 : 0) + (t1 ? 1 : 0) + (s0 ? 1 : 0) + (s1 ? 1 : 0) + (menu ? 1 : 0) +
                                 (copyright ? 1 : 0);
            // Assemble logo base canvas (291x578) and text canvas (247x625) per title.c gcopy offsets.
            Image base_canvas = make_canvas(291, 578);
            if (b0) blit_onto(base_canvas, *b0, 0, 0);
            if (b1) blit_onto(base_canvas, *b1, 9, 10);
            if (b2) blit_onto(base_canvas, *b2, 188, 10);
            if (b0 || b1 || b2) {
                title_surface_.blit_bgra(base_canvas, 640 - 172, 360 - 314);
                any = true;
            }
            Image text_canvas = make_canvas(247, 625);
            if (d0) blit_onto(text_canvas, *d0, 0, 118);
            if (d1) blit_onto(text_canvas, *d1, 12, 38);
            if (t0) blit_onto(text_canvas, *t0, 26, 0);
            if (t1) blit_onto(text_canvas, *t1, 42, 15);
            if (s0) blit_onto(text_canvas, *s0, 72, 470);
            if (s1) blit_onto(text_canvas, *s1, 18, 55, 72, 68, 102, 510, 255);
            if (d0 || d1 || t0 || t1 || s0 || s1) {
                title_surface_.blit_bgra(text_canvas, 640 - 139, 360 - 302);
                any = true;
            }
            if (menu) {
                // menu_button.png: 1045x244, 4 rows of 61px. Row1 = enabled, row0 = disabled.
                struct BItem { int cx, sx, sw, oy; bool enabled; };
                static const BItem items[7] = {
                    {92, 0, 185, -92, false},     // CONTINUE
                    {90, 185, 181, -28, true},    // NEW GAME
                    {51, 366, 103, 36, false},    // LOAD
                    {107, 469, 215, 100, false},  // FLOWCHART
                    {69, 684, 138, 164, true},    // CONFIG
                    {62, 822, 125, 228, false},   // EXTRA
                    {49, 947, 98, 292, true},     // QUIT
                };
                for (int i = 0; i < 7; ++i) {
                    int sy = items[i].enabled ? 61 : 0;
                    int dx = 640 + 476 - items[i].cx;
                    int dy = 360 + items[i].oy - 33;
                    title_surface_.blit_bgra_rect(*menu, items[i].sx, sy, items[i].sw, 61, dx, dy, 255);
                }
                any = true;
            }
            if (copyright) {
                title_surface_.blit_bgra(*copyright, 455, 696);
                any = true;
            }
        }
        if (!any) {
            for (int y = 0; y < kScreenH; ++y) {
                int r = 10 + y * 24 / kScreenH, g = 14 + y * 30 / kScreenH, b = 24 + y * 40 / kScreenH;
                title_surface_.fill_rect(0, y, kScreenW, 1, (uint8_t)r, (uint8_t)g, (uint8_t)b, 255);
            }
            log_line("[title] no title assets available; gradient fallback");
        }
        title_ready_ = true;
    }

    void build_story_bg() {
        story_bg_.reset(kScreenW, kScreenH);
        story_bg_.clear(8, 12, 16, 255);
        story_bg_ready_ = false;
        stats.bg_layers_loaded = 0;
        std::string member;
        const Image* img = nullptr;
        if (variant_ == 1) {
            member = "0/bg_01_001.png";
            img = load_cached("bg", member);
        }
        if (!img) {
            int bi = find_archive("bg");
            if (bi >= 0) {
                for (const auto& e : archives_[(size_t)bi].entries()) {
                    std::string n = norm_member(e.name);
                    if (n.size() > 8 && n.compare(n.size() - 8, 8, "_001.png") == 0 && n.rfind("0/", 0) == 0) {
                        if (load_cached("bg", e.name)) {
                            img = load_cached("bg", e.name);
                            member = e.name;
                            break;
                        }
                    }
                }
            }
        }
        if (img) {
            story_bg_.blit_bgra(*img, (kScreenW - img->width) / 2, (kScreenH - img->height) / 2);
            stats.bg_layers_loaded = 1;
            story_bg_name_ = member;
            log_line("[story] bg layer=" + member + " " + std::to_string(img->width) + "x" + std::to_string(img->height) +
                     " (first LSF layer; full layer composite not executed)");
        } else {
            log_line("[story] no bg layer decoded; dark backdrop");
        }
        story_bg_ready_ = true;
    }

    // -- audio --------------------------------------------------------------
    void start_title_bgm() {
        std::string file;
        for (size_t i = 0; i < bgm_ids_.size(); ++i) {
            if (bgm_ids_[i] == "sys_title") { file = bgm_files_[i]; break; }
        }
        if (file.empty()) {
            for (size_t i = 1; i < bgm_files_.size(); ++i) {
                if (!bgm_files_[i].empty()) { file = bgm_files_[i]; break; }
            }
        }
        if (file.empty()) {
            log_line("[audio] no BGM table entry");
            return;
        }
        std::vector<uint8_t> data;
        if (!read_member("snd", "bgm/" + file + ".ogg", data)) {
            log_line("[audio] BGM member missing: bgm/" + file + ".ogg");
            stats.audio_decode_failed++;
            return;
        }
        OggPcm pcm;
        if (!decode_ogg(data.data(), data.size(), pcm) || pcm.pcm.empty() || pcm.channels <= 0) {
            log_line("[audio] ogg decode failed: " + file);
            stats.audio_decode_failed++;
            return;
        }
        bgm_pcm_ = std::move(pcm);
        bgm_pos_ = 0;
        bgm_ready_ = true;
        stats.title_bgm = file;
        stats.title_bgm_plays++;
        log_line("[audio] title bgm=" + file + " ogg=" + std::to_string(data.size()) + "B rate=" +
                 std::to_string(bgm_pcm_.sample_rate) + " ch=" + std::to_string(bgm_pcm_.channels) + " frames=" +
                 std::to_string(bgm_pcm_.frames()));
    }

    void fill_audio(AudioChunk& audio) {
        if (!bgm_ready_ || bgm_pcm_.channels <= 0 || bgm_pcm_.pcm.empty()) return;
        size_t ch = (size_t)bgm_pcm_.channels;
        size_t frames = bgm_pcm_.frames();
        if (!frames) return;
        size_t want = (size_t)std::max(256, bgm_pcm_.sample_rate / 30);
        if (bgm_pos_ >= frames) bgm_pos_ = 0;  // loop title BGM
        size_t n = std::min(want, frames - bgm_pos_);
        audio.sample_rate = bgm_pcm_.sample_rate;
        audio.channels = bgm_pcm_.channels;
        audio.pcm.assign(bgm_pcm_.pcm.begin() + (ptrdiff_t)(bgm_pos_ * ch),
                         bgm_pcm_.pcm.begin() + (ptrdiff_t)((bgm_pos_ + n) * ch));
        bgm_pos_ += n;
        stats.audio_steps++;
        int peak = 0;
        for (int16_t s : audio.pcm) {
            int v = s < 0 ? -(int)s : (int)s;
            if (v > peak) peak = v;
        }
        if (peak > stats.audio_peak) stats.audio_peak = peak;
    }

    // -- glyph raster -------------------------------------------------------
#ifdef _WIN32
    static std::wstring utf8_to_wide(const std::string& s) {
        if (s.empty()) return {};
        int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
        if (n <= 0) return {};
        std::wstring w((size_t)n, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
        return w;
    }
    static SoftGlyphRaster make_gdi_raster(const std::string& family) {
        struct GdiState {
            HDC dc = nullptr;
            HFONT font = nullptr;
            HBITMAP bmp = nullptr;
            void* bits = nullptr;
            int size = -1, w = 0, h = 0;
            std::wstring face;
        };
        auto st = std::make_shared<GdiState>();
        st->face = utf8_to_wide(family);
        return [st](uint32_t cp, int size, SoftGlyph& out) -> bool {
            if (cp == 0 || cp > 0xFFFF || size <= 0) return false;
            if (!st->dc) st->dc = CreateCompatibleDC(nullptr);
            if (!st->dc) return false;
            if (st->size != size || !st->bmp || !st->font) {
                if (st->bmp) { DeleteObject(st->bmp); st->bmp = nullptr; }
                if (st->font) { DeleteObject(st->font); st->font = nullptr; }
                std::vector<std::wstring> faces;
                if (!st->face.empty()) faces.push_back(st->face);
                for (const wchar_t* f : {L"Microsoft YaHei", L"SimHei", L"MS Gothic", L"SimSun"}) faces.push_back(f);
                for (const auto& face : faces) {
                    st->font = CreateFontW(-size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                           OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                           DEFAULT_PITCH | FF_DONTCARE, face.c_str());
                    if (st->font) break;
                }
                if (!st->font) return false;
                int tm_h = size;
                TEXTMETRICW tm{};
                HGDIOBJ of = SelectObject(st->dc, st->font);
                GetTextMetricsW(st->dc, &tm);
                SelectObject(st->dc, of);
                if ((int)tm.tmHeight > tm_h) tm_h = (int)tm.tmHeight;
                st->w = size + 4;
                st->h = tm_h + 4;
                BITMAPINFO bi;
                std::memset(&bi, 0, sizeof(bi));
                bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bi.bmiHeader.biWidth = st->w;
                bi.bmiHeader.biHeight = -st->h;
                bi.bmiHeader.biPlanes = 1;
                bi.bmiHeader.biBitCount = 32;
                bi.bmiHeader.biCompression = BI_RGB;
                st->bmp = CreateDIBSection(st->dc, &bi, DIB_RGB_COLORS, &st->bits, nullptr, 0);
                st->size = size;
            }
            if (!st->bmp || !st->bits) return false;
            wchar_t wc[2] = {(wchar_t)cp, 0};
            HGDIOBJ oldbmp = SelectObject(st->dc, st->bmp);
            HGDIOBJ oldfont = SelectObject(st->dc, st->font);
            RECT rc = {0, 0, st->w, st->h};
            HBRUSH black = (HBRUSH)GetStockObject(BLACK_BRUSH);
            FillRect(st->dc, &rc, black);
            SetBkMode(st->dc, TRANSPARENT);
            SetTextColor(st->dc, RGB(255, 255, 255));
            TextOutW(st->dc, 2, 2, wc, 1);
            GdiFlush();
            out.width = st->w;
            out.height = st->h;
            out.alpha.assign((size_t)st->w * (size_t)st->h, 0);
            const uint8_t* px = (const uint8_t*)st->bits;
            for (int i = 0; i < st->w * st->h; ++i) out.alpha[(size_t)i] = px[i * 4 + 1];
            SelectObject(st->dc, oldfont);
            SelectObject(st->dc, oldbmp);
            return true;
        };
    }
#endif
    void setup_glyph() {
#ifdef _WIN32
        if (cfg.text.has_font_file) {
            std::string font_path, ferr;
            if (game_config_resolve_font(cfg, src.root, font_path, &ferr)) {
                std::vector<uint8_t> fb;
                std::string fam;
                if (read_file_utf8(font_path, fb)) fam = haison_sfnt_family_name(fb);
                if (fam.empty()) {
                    size_t sl = font_path.find_last_of("/\\");
                    fam = sl == std::string::npos ? font_path : font_path.substr(sl + 1);
                    size_t dot = fam.find_last_of('.');
                    if (dot != std::string::npos) fam = fam.substr(0, dot);
                }
                std::wstring wpath = utf8_to_wide(font_path);
                if (!wpath.empty() && AddFontResourceExW(wpath.c_str(), FR_PRIVATE, nullptr)) {
                    private_font_path_ = wpath;
                    glyph_ = make_gdi_raster(fam);
                    stats.config_font_used = 1;
                    log_line("[font] vgemu_config font applied family=[" + fam + "] path=" + font_path + " src=" +
                             cfg.text.font_source);
                } else {
                    log_line("[vgemu_config] font registration failed, keeping default raster: " + font_path);
                }
            } else {
                log_line("[vgemu_config] font ignored: " + ferr);
            }
        }
        if (!glyph_) {
            glyph_ = make_gdi_raster(std::string());
            log_line("[font] default GDI glyph raster (Microsoft YaHei/SimHei/MS Gothic/SimSun)");
        }
#else
        if (!glyph_) log_line("[font] no glyph raster injected (set_glyph_raster) and config font not rasterizable here");
        else if (cfg.text.has_font_file) log_line("[font] VGEMU_FONT_FILE resolved; using injected glyph raster");
#endif
    }

    // -- story playback -----------------------------------------------------
    const HaisonLine* current_line() const {
        if (phase_ != 1 || story_order_pos_ >= story_order_.size()) return nullptr;
        const HaisonScriptTrace& tr = traces_[(size_t)story_order_[story_order_pos_]];
        if (line_idx_ < 0 || line_idx_ >= (int)tr.lines.size()) return nullptr;
        return &tr.lines[(size_t)line_idx_];
    }
    void sync_current() {
        const HaisonLine* ln = current_line();
        if (ln) {
            cur_speaker_ = ln->is_option ? std::string() : ln->speaker;
            cur_text_ = ln->is_option ? ("◇ " + ln->text) : ln->text;
            cur_line_no_ = ln->line;
            cur_mess_id_ = ln->mess_id;
        } else {
            cur_speaker_.clear();
            cur_text_.clear();
            cur_line_no_ = 0;
            cur_mess_id_ = 0;
        }
        line_dirty_ = false;
    }
    void count_line_shown() {
        const HaisonLine* ln = current_line();
        stats.text_shown++;
        if (ln && ln->is_option) stats.choices_shown++;
    }
    bool enter_story() {
        if (story_order_.empty()) {
            log_line("[story] no playable scripts");
            return false;
        }
        phase_ = 1;
        story_order_pos_ = 0;
        line_idx_ = 0;
        auto_frames_ = 0;
        pending_confirm_ = false;
        sync_current();
        const HaisonLine* ln = current_line();
        log_line("[story] start script=" + current_trace_id() + " lines=" +
                 std::to_string(traces_[(size_t)story_order_[0]].lines.size()) + " speaker=[" + cur_speaker_ +
                 "] text=[" + cur_text_ + "]");
        if (ln) count_line_shown();
        return true;
    }
    std::string current_trace_id() const {
        if (story_order_pos_ >= story_order_.size()) return {};
        return traces_[(size_t)story_order_[story_order_pos_]].id;
    }
    void advance_story() {
        if (phase_ != 1 || story_order_.empty()) return;
        size_t tr_idx = (size_t)story_order_[story_order_pos_];
        ++line_idx_;
        if (line_idx_ >= (int)traces_[tr_idx].lines.size()) {
            ++story_order_pos_;
            if (story_order_pos_ >= story_order_.size()) {
                story_order_pos_ = 0;  // loop the linear story playlist for unattended demo
                log_line("[story] end of playlist; wrapped to first script");
            }
            line_idx_ = 0;
            log_line("[story] script=" + current_trace_id() + " lines=" +
                     std::to_string(traces_[(size_t)story_order_[story_order_pos_]].lines.size()));
        }
        sync_current();
        count_line_shown();
        if (stats.text_shown <= 40) {
            log_line("[text] " + current_trace_id() + " line=" + std::to_string(cur_line_no_) + " mess=" +
                     std::to_string(cur_mess_id_) + " name=[" + cur_speaker_ + "] text=[" + cur_text_ + "]");
        }
    }

    // -- rendering ----------------------------------------------------------
    void render_story_frame() {
        if (!story_bg_ready_) build_story_bg();
        surface_.reset(kScreenW, kScreenH);
        surface_.rgba = story_bg_.rgba;
        const HaisonLine* ln = current_line();
        bool is_opt = ln && ln->is_option;
        // dialogue window
        surface_.fill_rect(36, 476, kScreenW - 72, 218, 8, 10, 16, 190);
        surface_.fill_rect(48, 488, kScreenW - 96, 194, 16, 18, 28, 215);
        surface_.fill_rect(48, 488, kScreenW - 96, 3, 226, 186, 116, 255);
        surface_.fill_rect(48, 679, kScreenW - 96, 3, 226, 186, 116, 255);
        if (!glyph_) return;
        if (!cur_speaker_.empty() || is_opt) {
            SoftTextStyle nst;
            nst.size = 28;
            nst.r = 255; nst.g = 222; nst.b = 142; nst.a = 255;
            nst.shadow = true;
            const std::string& label = is_opt ? cur_text_ : cur_speaker_;
            int w = soft_text_width(label, 28);
            if (w > 0) {
                surface_.fill_rect(70, 450, w + 40, 46, 26, 22, 30, 225);
                surface_.fill_rect(70, 450, 4, 46, 226, 186, 116, 255);
            }
            soft_draw_text(surface_, glyph_, label, 88, 458, kScreenW - 200, nst, 1);
        }
        SoftTextStyle st;
        st.size = 30;
        st.r = 242; st.g = 242; st.b = 246; st.a = 255;
        st.line_height = 42;
        st.shadow = true;
        if (is_opt) {
            st.r = 255; st.g = 230; st.b = 150;
            soft_draw_text(surface_, glyph_, (ln ? ln->text : std::string()), 100, 520, kScreenW - 220, st, 4);
        } else {
            soft_draw_text(surface_, glyph_, cur_text_, 82, 520, kScreenW - 164, st, 4);
        }
    }

    // -- patch / protection audit ------------------------------------------
    std::string file_desc(const std::string& rel) const {
        uint64_t sz = 0;
        std::string p = path_join(src.root, rel);
        if (!path_exists_utf8(p)) return rel + ": absent";
        if (file_size_utf8(p, sz)) return rel + ": present (" + std::to_string(sz) + " bytes)";
        return rel + ": present";
    }

    std::string patch_report() const {
        std::string r;
        r += "HAISON_PATCH_AUDIT variant=" + std::to_string(variant_) + " product=[" + stats.product + "]\n";
        r += "data encoding (auto dataset / strict decode): " + stats.encoding + "\n";
        int cn = find_archive("cn");
        if (cn >= 0) {
            r += "CN.bin: ESC-ARC2 archive with " + std::to_string(archives_[(size_t)cn].entries().size()) +
                 " entries = Chinese-build engine script override (facts: differs from haison.bin only in "
                 "misc/text.c default_font=FT_USER/SimHei and lib/string.h ISKANJI x>=0x81). Not executed; "
                 "our engine reads only the data archives.\n";
        }
        bool gbk_active = dataset_enc_ == TextEncoding::Gbk ||
                          (cfg.text.has_encoding && cfg.text.encoding == TextEncoding::Gbk);
        if (gbk_active && stats.evb_script_overrides > 0) {
            r += "text layer: GBK strict decode in effect; AI translation patch data layer CONSUMED through "
                 "read-only EVB overlay (script .001 overrides=" + std::to_string(stats.evb_script_overrides) +
                 ", db overrides=" + std::to_string(stats.evb_db_overrides) + ", configure.cfg override=" +
                 (stats.evb_configure ? "1" : "0") + ").\n";
            r += "patch mode: AI translation patch (EVB container " + (evb_names_.empty() ? std::string("?") : evb_names_[0]) +
                 ") data layer ACTIVE: translated script/*.001 (GBK strict), data/db_scripts + db_localize + db_sounds "
                 "(GBK), configure.cfg; protected launcher haison2_ai.exe never executed -> data-layer PASS.\n";
        } else if (gbk_active) {
            r += "text layer: GBK strict decode in effect (machine-translation patch data layer in game root is "
                 "consumed: script.bin @mess bodies and data.bin names are GBK); cfg_decodes=" +
                 std::to_string(stats.config_encoding_used) + "\n";
            r += "patch mode: Chinese machine-translation patch (GPT-3.5 style) ACTIVE as loose root files "
                 "(script.bin/data.bin/CN.bin/CN.exe); strict decoding, no fallback.\n";
        } else {
            r += "text layer: " + stats.encoding + " strict decode in effect (original Japanese data; no translated "
                 "script layer consumed).\n";
        }
        if (stats.evb_containers > 0) {
            r += "EVB patch container:";
            for (const auto& n : evb_names_) r += " [" + n + "]";
            r += " entries=" + std::to_string(stats.evb_entries) +
                 " (external Enigma Virtual Box data package, EVB\\0 magic; parsed read-only via core evb.h; "
                 "never executed).\n";
        }
        if (variant_ == 2 || path_exists_utf8(path_join(src.root, "haison2_ai.exe"))) {
            r += "protected launcher: haison2_ai.exe PE has .detour/.enigma1/.enigma2 (Enigma Protector / Virtual Box) "
                 "-> bypassable per user authorization, NOT executed or injected; haison2_chs.dll is a 38KB detour "
                 "hook (unused). Data layer is consumed via EVB only when haison2_ai.dll (EVB\\0) is present.\n";
        }
        r += file_desc("haison.exe") + "\n";
        r += file_desc("CN.exe") + "\n";
        r += file_desc("haison2.exe") + "\n";
        r += file_desc("haison2_ai.exe") + "\n";
        r += file_desc("haison2_ai.dll") + "\n";
        r += file_desc("haison2_chs.dll") + "\n";
        // Report sub-folders that look like patch/backup payloads (name only, never opened).
        std::vector<DirEntry> list;
        if (list_dir_utf8(src.root, list)) {
            for (const auto& e : list) {
                if (!e.is_dir) continue;
                std::string low = lower_ascii(e.name);
                if (low.find("ai") != std::string::npos || e.name.find("\xE8\xA1\xA5\xE4\xB8\x81") != std::string::npos ||
                    e.name.find("\xE6\x9C\xBA\xE7\xBF\xBB") != std::string::npos ||
                    e.name.find("\xE7\xBF\xBB\xE8\xAF\x91") != std::string::npos ||
                    e.name.find("\xE5\xAD\x98\xE6\xA1\xA3") != std::string::npos) {
                    r += "patch/backup folder present: [" + e.name + "] (read-only, not extracted by engine)\n";
                }
            }
        }
        r += "font assist: " + std::string(cfg.text.has_font_file ? (stats.config_font_used ? "applied" : "configured-not-applied") : "none") + "\n";
        r += "encoding assist: " + std::string(cfg.text.has_encoding ? ("explicit " + cfg.text.encoding_name + " src=" + cfg.text.encoding_source) : "auto") + "\n";
        return r;
    }

    std::string dump_all_texts() const {
        std::string out;
        out.reserve(4u << 20);
        for (const auto& tr : traces_) {
            for (const auto& ln : tr.lines) {
                if (ln.text.empty() && ln.speaker.empty()) continue;
                out += tr.id;
                out.push_back('\t');
                out += std::to_string(ln.line);
                out.push_back('\t');
                out += std::to_string(ln.name_id);
                out.push_back('\t');
                for (char c : ln.speaker) out.push_back(c == '\t' || c == '\n' ? ' ' : c);
                out.push_back('\t');
                out += std::to_string(ln.mess_id);
                out.push_back('\t');
                if (ln.is_option) out += "[opt] ";
                for (char c : ln.text) out.push_back(c == '\t' || c == '\n' ? ' ' : c);
                out.push_back('\n');
            }
        }
        return out;
    }

    static std::string decode_configure(const std::string& raw) {
        if (raw.empty()) return {};
        const uint8_t* p = (const uint8_t*)raw.data();
        std::string cp, gbk, u8;
        bool ok_cp = decode_text_strict(p, raw.size(), TextEncoding::Cp932, cp, nullptr);
        bool ok_gbk = decode_text_strict(p, raw.size(), TextEncoding::Gbk, gbk, nullptr);
        bool ok_u8 = decode_text_strict(p, raw.size(), TextEncoding::Utf8, u8, nullptr);
        if (ok_u8) {
            int han = 0, kana = 0;
            for (uint32_t c : utf8_codepoints(u8)) {
                if (c >= 0x4E00 && c <= 0x9FFF) ++han;
                else if (c >= 0x3040 && c <= 0x30FF) ++kana;
            }
            if (han > 0 || kana > 0) return u8;
        }
        if (ok_cp && ok_gbk) {
            int full_kana_cp = 0, half_kana_cp = 0, han_gbk = 0, kana_gbk = 0;
            for (uint32_t c : utf8_codepoints(cp)) {
                if (c >= 0x3040 && c <= 0x30FF) ++full_kana_cp;
                else if (c >= 0xFF61 && c <= 0xFF9F) ++half_kana_cp;
            }
            for (uint32_t c : utf8_codepoints(gbk)) {
                if (c >= 0x4E00 && c <= 0x9FFF) ++han_gbk;
                else if (c >= 0x3040 && c <= 0x30FF) ++kana_gbk;
            }
            if (full_kana_cp > 0) return cp;
            if (half_kana_cp >= 2 && han_gbk > 0) return gbk;
            if (kana_gbk > 0) return gbk;
            if (han_gbk > 0 && half_kana_cp == 0) return cp;
        }
        if (ok_cp) return cp;
        if (ok_gbk) return gbk;
        return raw;
    }

    bool debug_play_voice_test(std::vector<int16_t>* pcm, int* rate, int* ch) {
        int vi = find_archive("voc");
        if (vi < 0) return false;
        const HaisonArchive& arc = archives_[(size_t)vi];
        for (int i = 0; i < (int)arc.entries().size(); ++i) {
            std::string nm = norm_member(arc.entries()[(size_t)i].name);
            if (nm.size() <= 4 || nm.compare(nm.size() - 4, 4, ".ogg") != 0) continue;
            std::vector<uint8_t> data;
            if (!arc.read_entry(i, data, nullptr, nullptr)) continue;
            OggPcm p;
            if (!decode_ogg(data.data(), data.size(), p) || p.pcm.empty()) continue;
            stats.voice_decoded++;
            log_line("[audio] voice sample decoded: " + arc.entries()[(size_t)i].name + " rate=" +
                     std::to_string(p.sample_rate) + " ch=" + std::to_string(p.channels) + " frames=" +
                     std::to_string(p.frames()));
            if (pcm) *pcm = p.pcm;
            if (rate) *rate = p.sample_rate;
            if (ch) *ch = p.channels;
            return true;
        }
        return false;
    }

    // -- start --------------------------------------------------------------
    bool begin(const GameSource& in_src, std::string* err) {
        src = in_src;
        if (!load_vgemu_config(src.root, cfg)) {
            err_ = "vgemu_config: " + cfg.error;
            log_line(err_);
            if (err) *err = err_;
            return false;
        }
        for (const auto& n : cfg.notes) log_line("[vgemu_config] " + n);
        if (cfg.text.has_encoding)
            log_line("[vgemu_config] encoding=" + cfg.text.encoding_name + " source=" + cfg.text.encoding_source);
        if (cfg.text.has_font_file)
            log_line("[vgemu_config] font_file=" + cfg.text.font_file + " source=" + cfg.text.font_source);
        if (src.root.empty()) {
            err_ = "empty game root";
            if (err) *err = err_;
            return false;
        }
        // configure.cfg (INI; Shift-JIS in retail, GBK in the Chinese EVB patch layer, CRLF)
        scan_evb_patch();
        std::vector<uint8_t> cfgb;
        std::string raw_product, raw_title;
        bool have_cfg = read_file_utf8(path_join(src.root, "configure.cfg"), cfgb);
        if (read_evb("configure.cfg", cfgb)) {
            have_cfg = true;
            stats.evb_configure = true;
            log_line("[evb] override configure.cfg");
        }
        if (have_cfg) {
            size_t i = 0;
            while (i < cfgb.size()) {
                size_t e = i;
                while (e < cfgb.size() && cfgb[e] != '\n') ++e;
                size_t le = e;
                while (le > i && cfgb[le - 1] == '\r') --le;
                std::string line((const char*)cfgb.data() + i, le - i);
                if (line.rfind("Product=", 0) == 0) raw_product = line.substr(8);
                else if (line.rfind("Title=", 0) == 0) raw_title = line.substr(6);
                i = e < cfgb.size() ? e + 1 : e;
            }
        }
        stats.product = decode_configure(raw_product);
        stats.title = decode_configure(raw_title);
        log_line("[cfg] Product=[" + stats.product + "] Title=[" + stats.title + "]");
        scan_archives();
        if (archives_.empty()) {
            err_ = "no ESC-ARC2 archives found in game root: " + src.root;
            log_line(err_);
            if (err) *err = err_;
            return false;
        }
        std::string prodlow = lower_ascii(stats.product);
        if (prodlow.find("haison2") != std::string::npos || find_archive("haison2") >= 0 ||
            find_archive("haidon2") >= 0)
            variant_ = 2;
        else if (prodlow.find("haison") != std::string::npos || find_archive("haison") >= 0 ||
                 find_archive("haidon") >= 0)
            variant_ = 1;
        else
            variant_ = 1;
        parse_databases();
        detect_dataset_encoding();
        decode_metadata();
        if (stats.title.empty() && !raw_title.empty()) stats.title = decode_configure(raw_title);
        load_all_scripts();
        setup_glyph();
        start_title_bgm();
        phase_ = 0;
        title_ready_ = false;
        story_bg_ready_ = false;
        pending_confirm_ = false;
        exited_ = false;
        log_line("[start] variant=" + std::to_string(variant_) + " archives=" + std::to_string(stats.archives) +
                 " entries=" + std::to_string(stats.archive_entries) + " scripts=" + std::to_string(stats.scripts_total) +
                 " loaded=" + std::to_string(stats.scripts_loaded) + " mess_lines=" + std::to_string(stats.mess_lines) +
                 " encoding=" + stats.encoding + " playable_scripts=" + std::to_string(story_order_.size()) +
                 " story_lines=" + std::to_string(total_lines_));
        return true;
    }
};

namespace {

std::string probe_read_product(const std::string& root) {
    std::vector<uint8_t> cfgb;
    if (!read_file_utf8(path_join(root, "configure.cfg"), cfgb)) return {};
    std::string raw;
    size_t i = 0;
    while (i < cfgb.size()) {
        size_t e = i;
        while (e < cfgb.size() && cfgb[e] != '\n') ++e;
        size_t le = e;
        while (le > i && cfgb[le - 1] == '\r') --le;
        if (le - i > 8 && std::memcmp(cfgb.data() + i, "Product=", 8) == 0) raw.assign((const char*)cfgb.data() + i + 8, le - i - 8);
        i = e < cfgb.size() ? e + 1 : e;
    }
    if (raw.empty()) return {};
    std::string s;
    if (decode_text_strict((const uint8_t*)raw.data(), raw.size(), TextEncoding::Cp932, s, nullptr)) return s;
    return raw;
}

int haison_probe_root(const std::string& root) {
    if (root.empty()) return 0;
    std::string product = lower_ascii(probe_read_product(root));
    bool product_hit = product.find("haison") != std::string::npos;
    std::vector<DirEntry> list;
    if (!list_dir_utf8(root, list)) return 0;
    int esc = 0;
    bool src_hit = false, script_hit = false, data_hit = false, gfx_hit = false;
    for (const auto& e : list) {
        if (e.is_dir) continue;
        std::string low = lower_ascii(e.name);
        if (low.size() <= 4 || low.compare(low.size() - 4, 4, ".bin") != 0) continue;
        std::vector<uint8_t> head;
        if (!read_range_file(path_join(root, e.name), 0, 8, head, nullptr)) continue;
        if (head.size() < 8 || std::memcmp(head.data(), "ESC-ARC", 7) != 0 || (head[7] != '1' && head[7] != '2')) continue;
        ++esc;
        std::string stem = low.substr(0, low.size() - 4);
        if (stem == "haison" || stem == "haison2" || stem == "cn") src_hit = true;
        if (stem == "script") script_hit = true;
        if (stem == "data") data_hit = true;
        if (stem == "gfx") gfx_hit = true;
    }
    if (esc == 0) return 0;
    if (product_hit && esc >= 2) return 100;
    if (src_hit && script_hit && data_hit) return 95;
    if (esc >= 3 && script_hit && data_hit && gfx_hit) return 85;
    if (esc >= 3) return 60;
    return 25;
}

}  // namespace

// ---- public HaisonEngine facade --------------------------------------------
HaisonEngine::HaisonEngine() : p_(new Impl()) {}
HaisonEngine::~HaisonEngine() {
#ifdef _WIN32
    if (p_ && !p_->private_font_path_.empty())
        RemoveFontResourceExW(p_->private_font_path_.c_str(), FR_PRIVATE, nullptr);
#endif
}

int HaisonEngine::probe(const GameSource& src) const {
    std::string root = src.root;
    if (root.empty()) return 0;
    return haison_probe_root(root);
}

bool HaisonEngine::start(const GameSource& src, std::string* err) {
    SoftGlyphRaster saved;
    bool from_caller = false;
    if (p_) {
        saved = std::move(p_->glyph_);
        from_caller = p_->glyph_from_caller_;
    }
    p_.reset(new Impl());
    p_->glyph_ = std::move(saved);
    p_->glyph_from_caller_ = from_caller;
    bool ok = p_->begin(src, err);
    if (err) *err = p_->err_;
    return ok;
}

bool HaisonEngine::step(Frame& frame, AudioChunk& audio) {
    if (!p_ || p_->phase_ < 0) return false;
    Impl& I = *p_;
    I.stats.frames_total++;
    if (I.phase_ == 0) {
        if (!I.title_ready_) I.build_title();
        I.surface_.reset(kScreenW, kScreenH);
        I.surface_.rgba = I.title_surface_.rgba;
        // Title light-sweep animation (approximates the logo light pass in sys/title.c):
        // a soft diagonal highlight band crosses the title once every ~3.2 s (192 frames @60fps).
        {
            const int period = kScreenW + 520;
            int bx = (int)((I.stats.title_frames * 14) % period) - 260;
            for (int dx = -90; dx <= 90; ++dx) {
                int a = 52 - (abs(dx) * 52) / 92;
                if (a <= 0) continue;
                int x = bx + dx;
                if (x < 0 || x >= kScreenW) continue;
                for (int y = 120; y < 520; ++y) {
                    int sx = x + (y - 120) / 2;
                    if (sx < 0 || sx >= kScreenW) continue;
                    I.surface_.blend_pixel(sx, y, 255, 240, 214, (uint8_t)a);
                }
            }
        }
        I.stats.title_frames++;
        bool confirm = I.pending_confirm_;
        if (I.auto_click_ && ++I.auto_frames_ >= 18) confirm = true;
        if (confirm) {
            I.pending_confirm_ = false;
            I.auto_frames_ = 0;
            I.enter_story();
        }
    } else {
        I.stats.story_frames++;
        if (!I.story_bg_ready_) I.build_story_bg();
        if (I.line_dirty_) I.sync_current();
        I.render_story_frame();
        bool confirm = I.pending_confirm_;
        if (I.auto_click_ && ++I.auto_frames_ >= 18) confirm = true;
        if (confirm) {
            I.pending_confirm_ = false;
            I.auto_frames_ = 0;
            I.advance_story();
        }
    }
    I.surface_.to_frame(frame);
    I.fill_audio(audio);
    return !I.exited_;
}

void HaisonEngine::input(int key, bool down) {
    if (!p_ || !down) return;
    if (key == 8) {
        p_->auto_click_ = true;
        return;
    }
    if (key == 0 || key == 13 || key == 32) {
        p_->pending_confirm_ = true;
        return;
    }
    if (key == 1 || key == 27) {
        if (p_->phase_ == 1) {
            p_->phase_ = 0;
            p_->line_dirty_ = true;
        } else {
            p_->pending_cancel_ = true;
        }
    }
}
void HaisonEngine::set_pointer(int x, int y) {
    if (!p_) return;
    p_->pointer_x_ = x;
    p_->pointer_y_ = y;
}
std::string HaisonEngine::last_error() const { return p_ ? p_->err_ : std::string(); }
void HaisonEngine::set_glyph_raster(SoftGlyphRaster raster) {
    if (!p_) return;
    p_->glyph_ = std::move(raster);
    p_->glyph_from_caller_ = true;
}
bool HaisonEngine::exited() const { return p_ ? p_->exited_ : true; }
const HaisonStats& HaisonEngine::stats() const { return p_->stats; }
const std::string& HaisonEngine::log_text() const { return p_->log_; }
const std::string& HaisonEngine::speaker() const { return p_->cur_speaker_; }
const std::string& HaisonEngine::message_text() const { return p_->cur_text_; }
const std::string& HaisonEngine::current_script() const {
    static const std::string empty;
    if (!p_ || p_->story_order_.empty() || p_->story_order_pos_ >= p_->story_order_.size()) return empty;
    return p_->traces_[(size_t)p_->story_order_[p_->story_order_pos_]].id;
}
const std::string& HaisonEngine::title_text() const { return p_->stats.title; }
const std::string& HaisonEngine::product() const { return p_->stats.product; }
int HaisonEngine::phase() const { return p_ ? p_->phase_ : -1; }
int HaisonEngine::message_index() const { return p_ ? p_->line_idx_ : 0; }
int HaisonEngine::total_messages() const { return p_ ? p_->total_lines_ : 0; }
int HaisonEngine::current_line_no() const { return p_ ? p_->cur_line_no_ : 0; }
int HaisonEngine::current_mess_id() const { return p_ ? p_->cur_mess_id_ : 0; }
const HaisonScriptTrace* HaisonEngine::current_trace() const {
    if (!p_ || p_->phase_ != 1 || p_->story_order_.empty() || p_->story_order_pos_ >= p_->story_order_.size())
        return nullptr;
    return &p_->traces_[(size_t)p_->story_order_[p_->story_order_pos_]];
}
const std::vector<HaisonScriptTrace>& HaisonEngine::script_traces() const { return p_->traces_; }
std::string HaisonEngine::dump_all_texts() const { return p_->dump_all_texts(); }
std::string HaisonEngine::patch_report() const { return p_->patch_report(); }
bool HaisonEngine::debug_set_story(bool story) {
    if (!p_) return false;
    if (!story) {
        p_->phase_ = 0;
        p_->line_dirty_ = true;
        return true;
    }
    if (p_->phase_ < 0) return false;
    return p_->enter_story();
}
bool HaisonEngine::debug_load_script(const std::string& name) {
    if (!p_) return false;
    std::string want = lower_ascii(name);
    for (size_t i = 0; i < p_->traces_.size(); ++i) {
        if (lower_ascii(p_->traces_[i].id) == want || lower_ascii(p_->traces_[i].file) == want) {
            if (p_->traces_[i].lines.empty()) return false;
            p_->story_order_.insert(p_->story_order_.begin(), (int)i);
            p_->phase_ = 1;
            p_->story_order_pos_ = 0;
            p_->line_idx_ = 0;
            p_->pending_confirm_ = false;
            p_->sync_current();
            p_->log_line("[debug] load script=" + p_->traces_[i].id + " lines=" +
                         std::to_string(p_->traces_[i].lines.size()));
            return true;
        }
    }
    return false;
}
void HaisonEngine::debug_set_timezone(int tz) {
    if (!p_) return;
    p_->forced_tz_ = tz;
    p_->title_ready_ = false;
}
void HaisonEngine::debug_click() {
    if (p_) p_->pending_confirm_ = true;
}
void HaisonEngine::debug_set_auto(bool enabled) {
    if (p_) p_->auto_click_ = enabled;
}
bool HaisonEngine::debug_play_voice_test(std::vector<int16_t>* pcm, int* rate, int* ch) {
    return p_ ? p_->debug_play_voice_test(pcm, rate, ch) : false;
}
bool HaisonEngine::debug_read_member(const std::string& archive_stem, const std::string& member,
                                     std::vector<uint8_t>& out) {
    return p_ ? p_->read_member(archive_stem, member, out) : false;
}
bool HaisonEngine::debug_has_archive(const std::string& stem) const { return p_ && p_->find_archive(stem) >= 0; }
const HaisonArchive* HaisonEngine::debug_archive(const std::string& stem) const {
    if (!p_) return nullptr;
    int i = p_->find_archive(stem);
    return i < 0 ? nullptr : &p_->archives_[(size_t)i];
}
const VgemuConfig& HaisonEngine::config() const {
    static const VgemuConfig empty;
    return p_ ? p_->cfg : empty;
}

REGISTER_ENGINE(HaisonEngine, "haison", "ESCUDE Haison")

}  // namespace vgemu
