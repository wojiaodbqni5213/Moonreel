// VGEmu core — Ren'Py engine adapter implementation (R7-11).
// Independent C++17 implementation of the RPA/RPYC containers and a subset
// of Ren'Py 6.99.11 script semantics. Layout facts were derived from the
// game's shipped MIT-licensed Ren'Py Python sources (Copyright 2004-2016
// Tom Rothamel and contributors; see the full notice in renpy_engine.h).
// No Ren'Py code is copied and no GPL/AGPL/MPL source is used here.
#include "vgemu/renpy_engine.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "vgemu/fsutil.h"
#include "vgemu/game_config.h"
#include "vgemu/image_io.h"

#ifndef MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#endif
#include "../third_party/miniz.h"

namespace vgemu {

// ===========================================================================
// Section 1: small helpers + zlib
// ===========================================================================
namespace {

inline uint32_t rd32le(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
inline uint16_t rd16le(const uint8_t* p) { return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8)); }

bool starts_with(const std::string& s, const char* p) {
    size_t n = std::strlen(p);
    return s.size() >= n && s.compare(0, n, p) == 0;
}
bool ends_with(const std::string& s, const char* p) {
    size_t n = std::strlen(p);
    return s.size() >= n && s.compare(s.size() - n, n, p) == 0;
}
std::string trim_copy(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (unsigned char)s[a] <= ' ') ++a;
    while (b > a && (unsigned char)s[b - 1] <= ' ') --b;
    return s.substr(a, b - a);
}
std::string lower_copy(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}
void append_utf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) {
        out.push_back((char)cp);
    } else if (cp < 0x800) {
        out.push_back((char)(0xC0 | (cp >> 6)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back((char)(0xE0 | (cp >> 12)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else {
        out.push_back((char)(0xF0 | (cp >> 18)));
        out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    }
}
bool parse_double_full(const std::string& s, double& out) {
    if (s.empty()) return false;
    const char* begin = s.c_str();
    char* end = nullptr;
    double v = std::strtod(begin, &end);
    if (end == begin) return false;
    while (*end && (unsigned char)*end <= ' ') ++end;
    if (*end) return false;
    out = v;
    return true;
}
int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
// Minimal Python-style backslash unescape for str()/repr() payloads.
std::string unescape_py(const std::string& s, bool raw_unicode) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (c != '\\' || i + 1 >= s.size()) {
            out.push_back(c);
            continue;
        }
        char n = s[i + 1];
        if (raw_unicode && (n == 'u' || n == 'U')) {
            int digits = (n == 'u') ? 4 : 8;
            if (i + 2 + (size_t)digits <= s.size()) {
                uint32_t cp = 0;
                bool ok = true;
                for (int k = 0; k < digits; ++k) {
                    int h = hex_val(s[i + 2 + (size_t)k]);
                    if (h < 0) { ok = false; break; }
                    cp = (cp << 4) | (uint32_t)h;
                }
                if (ok) {
                    append_utf8(out, cp);
                    i += 1 + (size_t)digits;
                    continue;
                }
            }
        }
        if (n == 'x' && i + 3 < s.size()) {
            int h1 = hex_val(s[i + 2]), h2 = hex_val(s[i + 3]);
            if (h1 >= 0 && h2 >= 0) {
                out.push_back((char)((h1 << 4) | h2));
                i += 3;
                continue;
            }
        }
        if (n >= '0' && n <= '7') {
            int v = 0, cnt = 0;
            size_t j = i + 1;
            while (j < s.size() && cnt < 3 && s[j] >= '0' && s[j] <= '7') {
                v = v * 8 + (s[j] - '0');
                ++j;
                ++cnt;
            }
            out.push_back((char)(v & 0xFF));
            i = j - 1;
            continue;
        }
        ++i;
        switch (n) {
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case 'a': out.push_back('\a'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'v': out.push_back('\v'); break;
            case '0': out.push_back('\0'); break;
            case '\\': out.push_back('\\'); break;
            case '\'': out.push_back('\''); break;
            case '"': out.push_back('"'); break;
            case '\n': break;  // line continuation
            default: out.push_back(n); break;  // "\d" -> "d"
        }
    }
    return out;
}
// Parse a Python repr string literal line (including the surrounding quotes).
std::string parse_repr_string(const std::string& line) {
    std::string l = trim_copy(line);
    if (l.size() >= 2 && (l[0] == '\'' || l[0] == '"') && l.back() == l[0]) return unescape_py(l.substr(1, l.size() - 2), false);
    return unescape_py(l, false);
}
std::string strip_quotes(const std::string& raw) {
    std::string s = trim_copy(raw);
    if (s.size() >= 2 && ((s.front() == '\'' && s.back() == '\'') || (s.front() == '"' && s.back() == '"')))
        return unescape_py(s.substr(1, s.size() - 2), false);
    return s;
}
// Extract all double-quoted or single-quoted literal contents (no escapes complexity).
std::vector<std::string> extract_quoted(const std::string& s) {
    std::vector<std::string> out;
    for (size_t i = 0; i < s.size(); ++i) {
        char q = s[i];
        if (q != '"' && q != '\'') continue;
        size_t j = i + 1;
        while (j < s.size() && s[j] != q) {
            if (s[j] == '\\' && j + 1 < s.size()) ++j;
            ++j;
        }
        if (j >= s.size()) break;
        out.push_back(unescape_py(s.substr(i + 1, j - i - 1), false));
        i = j;
    }
    return out;
}
std::string first_quoted(const std::string& s) {
    auto v = extract_quoted(s);
    return v.empty() ? std::string() : v[0];
}

}  // namespace

bool renpy_inflate(const uint8_t* data, size_t size, std::vector<uint8_t>& out, std::string* err) {
    out.clear();
    if (!data || size == 0) {
        if (err) *err = "zlib: empty input";
        return false;
    }
    size_t out_len = 0;
    void* heap = tinfl_decompress_mem_to_heap(data, size, &out_len, TINFL_FLAG_PARSE_ZLIB_HEADER);
    if (!heap) {
        if (err) *err = "zlib: inflate failed";
        return false;
    }
    out.assign((const uint8_t*)heap, (const uint8_t*)heap + out_len);
    free(heap);
    return true;
}

// ===========================================================================
// Section 2: inert pickle reader (protocol 0..2 subset used by Ren'Py 6.99)
// No code execution: GLOBAL/NEWOBJ/REDUCE/BUILD only create plain records.
// ===========================================================================
namespace {

enum class PK : uint8_t { NIL, BOOL, INT, FLOAT, BYTES, STR, TUPLE, LIST, DICT, GLOBAL, OBJ };
struct PV;
using P = std::shared_ptr<PV>;
struct PV {
    PK kind = PK::NIL;
    bool b = false;
    int64_t i = 0;
    double f = 0.0;
    std::string s;                 // bytes/str payload, global name, or OBJ class name
    std::vector<P> arr;            // tuple/list items or OBJ constructor args
    std::vector<std::pair<P, P>> map;  // dict entries (insertion order)
    P state;                       // OBJ build state
};
P make_pv(PK k) {
    P p = std::make_shared<PV>();
    p->kind = k;
    return p;
}

const PV* dict_find(const PV* d, const char* key) {
    if (!d || d->kind != PK::DICT) return nullptr;
    for (const auto& kv : d->map) {
        if (!kv.first) continue;
        const std::string& k = kv.first->s;
        if ((kv.first->kind == PK::STR || kv.first->kind == PK::BYTES) && k == key) return kv.second.get();
    }
    return nullptr;
}
std::string pv_text(const PV* p);
bool pv_bool(const PV* p) {
    if (!p) return false;
    switch (p->kind) {
        case PK::BOOL: return p->b;
        case PK::INT: return p->i != 0;
        case PK::FLOAT: return p->f != 0.0;
        case PK::STR: case PK::BYTES: return p->s == "True" || p->s == "1";
        case PK::OBJ:
            if (ends_with(p->s, ".PyExpr")) return p->arr.empty() ? false : pv_bool(p->arr[0].get());
            return false;
        default: return false;
    }
}
int64_t pv_int(const PV* p) {
    if (!p) return 0;
    switch (p->kind) {
        case PK::INT: return p->i;
        case PK::BOOL: return p->b ? 1 : 0;
        case PK::FLOAT: return (int64_t)p->f;
        case PK::STR: case PK::BYTES: return std::strtoll(p->s.c_str(), nullptr, 10);
        case PK::OBJ:
            if (ends_with(p->s, ".PyExpr")) return p->arr.empty() ? 0 : pv_int(p->arr[0].get());
            return 0;
        default: return 0;
    }
}
std::string pv_text(const PV* p) {
    if (!p) return {};
    switch (p->kind) {
        case PK::STR: case PK::BYTES: case PK::GLOBAL: return p->s;
        case PK::INT: return std::to_string(p->i);
        case PK::BOOL: return p->b ? "True" : "False";
        case PK::FLOAT: {
            char b[64];
            std::snprintf(b, sizeof(b), "%g", p->f);
            return b;
        }
        case PK::OBJ: {
            if (ends_with(p->s, ".PyExpr")) return p->arr.empty() ? std::string() : pv_text(p->arr[0].get());
            if (ends_with(p->s, ".PyCode")) {
                const PV* st = p->state.get();
                if (st && (st->kind == PK::TUPLE || st->kind == PK::LIST) && st->arr.size() >= 2) return pv_text(st->arr[1].get());
                if (st && st->kind == PK::DICT) return pv_text(dict_find(st, "source"));
                return {};
            }
            return {};
        }
        default: return {};
    }
}

void dict_set(const P& d, const P& k, const P& v) {
    if (!d || !k || !v) return;
    for (auto& kv : d->map) {
        if (!kv.first) continue;
        if ((kv.first->kind == PK::STR || kv.first->kind == PK::BYTES) && (k->kind == PK::STR || k->kind == PK::BYTES) &&
            kv.first->s == k->s) {
            kv.second = v;
            return;
        }
        if (kv.first.get() == k.get()) {
            kv.second = v;
            return;
        }
    }
    d->map.emplace_back(k, v);
}

P apply_reduce(const P& fn, const P& args) {
    std::string name = (fn && (fn->kind == PK::GLOBAL || fn->kind == PK::OBJ)) ? fn->s : std::string();
    auto bare = [&](const char* suf) { return ends_with(name, suf); };
    if (bare(".set") || bare(".frozenset") || name == "set" || name == "frozenset") {
        P out = make_pv(PK::LIST);
        if (args->arr.size() == 1 && args->arr[0] && (args->arr[0]->kind == PK::LIST || args->arr[0]->kind == PK::TUPLE ||
                                                       args->arr[0]->kind == PK::DICT)) {
            if (args->arr[0]->kind == PK::DICT) {
                for (const auto& kv : args->arr[0]->map) out->arr.push_back(kv.first);
            } else {
                out->arr = args->arr[0]->arr;
            }
        } else {
            out->arr = args->arr;
        }
        return out;
    }
    if (bare("._reconstructor") || bare(".__newobj__")) {
        P out = make_pv(PK::OBJ);
        if (!args->arr.empty() && args->arr[0] && (args->arr[0]->kind == PK::GLOBAL || args->arr[0]->kind == PK::OBJ))
            out->s = args->arr[0]->s;
        if (args->arr.size() >= 3) out->state = args->arr[2];
        return out;
    }
    if (bare(".unicode") || bare(".str") || bare(".bytes")) {
        P out = make_pv(PK::STR);
        if (!args->arr.empty()) out->s = pv_text(args->arr[0].get());
        return out;
    }
    if (bare(".tuple")) {
        P out = make_pv(PK::TUPLE);
        if (!args->arr.empty() && args->arr[0] && (args->arr[0]->kind == PK::LIST || args->arr[0]->kind == PK::TUPLE)) out->arr = args->arr[0]->arr;
        return out;
    }
    if (bare(".list")) {
        P out = make_pv(PK::LIST);
        if (!args->arr.empty() && args->arr[0] && (args->arr[0]->kind == PK::LIST || args->arr[0]->kind == PK::TUPLE)) out->arr = args->arr[0]->arr;
        return out;
    }
    // Inert record for any other callable (e.g. classes instantiated via REDUCE).
    P out = make_pv(PK::OBJ);
    out->s = name;
    if (args && (args->kind == PK::TUPLE || args->kind == PK::LIST)) out->arr = args->arr;
    else if (args) out->arr.push_back(args);
    return out;
}

class PickleReader {
public:
    PickleReader(const uint8_t* d, size_t n) : d_(d), n_(n) {}
    P load(std::string* err) {
        P v;
        if (!run(v, err)) return nullptr;
        return v;
    }

private:
    const uint8_t* d_;
    size_t n_;
    size_t pos_ = 0;
    std::vector<P> st_;
    std::vector<size_t> marks_;
    std::vector<P> memo_;

    bool fail(std::string* err, const std::string& m) {
        if (err) *err = m + " @" + std::to_string(pos_);
        return false;
    }
    bool u8(uint8_t& v) {
        if (pos_ >= n_) return false;
        v = d_[pos_++];
        return true;
    }
    bool u32(uint32_t& v) {
        if (pos_ + 4 > n_) return false;
        v = rd32le(d_ + pos_);
        pos_ += 4;
        return true;
    }
    bool take(size_t len, std::string& out) {
        if (len > n_ || pos_ + len > n_) return false;
        out.assign((const char*)d_ + pos_, len);
        pos_ += len;
        return true;
    }
    bool line(std::string& out) {
        size_t start = pos_;
        while (pos_ < n_ && d_[pos_] != '\n') ++pos_;
        if (pos_ >= n_) return false;
        out.assign((const char*)d_ + start, pos_ - start);
        ++pos_;
        if (!out.empty() && out.back() == '\r') out.pop_back();
        return true;
    }
    P pop() {
        if (st_.empty()) return nullptr;
        P v = st_.back();
        st_.pop_back();
        return v;
    }
    P pop_mark_list() {
        if (marks_.empty()) return nullptr;
        size_t m = marks_.back();
        marks_.pop_back();
        if (m > st_.size()) m = st_.size();
        P v = make_pv(PK::LIST);
        v->arr.assign(st_.begin() + (std::ptrdiff_t)m, st_.end());
        st_.resize(m);
        return v;
    }
    bool push_long_from_bytes(size_t len, std::string* err) {
        if (len > n_ || pos_ + len > n_) return fail(err, "pickle: truncated LONG");
        uint64_t v = 0;
        for (size_t k = 0; k < len && k < 8; ++k) v |= (uint64_t)d_[pos_ + k] << (8 * k);
        if (len > 0 && len < 8 && (d_[pos_ + len - 1] & 0x80)) v |= ~(((uint64_t)1 << (8 * len)) - 1);
        pos_ += len;
        P x = make_pv(PK::INT);
        x->i = (int64_t)v;
        st_.push_back(x);
        return true;
    }

    bool run(P& out, std::string* err) {
        while (true) {
            if (pos_ >= n_) return fail(err, "pickle: unexpected end");
            uint8_t op = d_[pos_++];
            switch (op) {
                case 0x80: {  // PROTO
                    uint8_t v;
                    if (!u8(v)) return fail(err, "PROTO");
                    break;
                }
                case '.': {  // STOP
                    if (st_.size() != 1) return fail(err, "STOP with stack size " + std::to_string(st_.size()));
                    out = st_.back();
                    return true;
                }
                case '(': marks_.push_back(st_.size()); break;
                case '}': st_.push_back(make_pv(PK::DICT)); break;
                case ']': st_.push_back(make_pv(PK::LIST)); break;
                case ')': st_.push_back(make_pv(PK::TUPLE)); break;
                case '0': if (!pop()) return fail(err, "POP"); break;
                case '1': { P t = pop_mark_list(); if (!t) return fail(err, "POP_MARK"); break; }
                case '2': if (st_.empty()) return fail(err, "DUP"); st_.push_back(st_.back()); break;
                case 'N': st_.push_back(make_pv(PK::NIL)); break;
                case 0x88: { P v = make_pv(PK::BOOL); v->b = true; st_.push_back(v); break; }
                case 0x89: { P v = make_pv(PK::BOOL); v->b = false; st_.push_back(v); break; }
                case 'I': {
                    std::string l;
                    if (!line(l)) return fail(err, "INT");
                    l = trim_copy(l);
                    if (l == "00" || l == "01") { P v = make_pv(PK::BOOL); v->b = (l == "01"); st_.push_back(v); }
                    else { P v = make_pv(PK::INT); v->i = std::strtoll(l.c_str(), nullptr, 10); st_.push_back(v); }
                    break;
                }
                case 'J': {
                    uint32_t v;
                    if (!u32(v)) return fail(err, "BININT");
                    P x = make_pv(PK::INT);
                    x->i = (int32_t)v;
                    st_.push_back(x);
                    break;
                }
                case 'K': {
                    uint8_t v;
                    if (!u8(v)) return fail(err, "BININT1");
                    P x = make_pv(PK::INT);
                    x->i = v;
                    st_.push_back(x);
                    break;
                }
                case 'M': {
                    if (pos_ + 2 > n_) return fail(err, "BININT2");
                    P x = make_pv(PK::INT);
                    x->i = rd16le(d_ + pos_);
                    pos_ += 2;
                    st_.push_back(x);
                    break;
                }
                case 'L': {
                    std::string l;
                    if (!line(l)) return fail(err, "LONG");
                    l = trim_copy(l);
                    if (!l.empty() && (l.back() == 'L' || l.back() == 'l')) l.pop_back();
                    P x = make_pv(PK::INT);
                    x->i = std::strtoll(l.c_str(), nullptr, 10);
                    st_.push_back(x);
                    break;
                }
                case 0x8a: {  // LONG1
                    uint8_t len;
                    if (!u8(len)) return fail(err, "LONG1");
                    if (!push_long_from_bytes(len, err)) return false;
                    break;
                }
                case 0x8b: {  // LONG4
                    uint32_t len;
                    if (!u32(len)) return fail(err, "LONG4");
                    if (len > (1u << 20)) return fail(err, "LONG4 too large");
                    if (!push_long_from_bytes(len, err)) return false;
                    break;
                }
                case 'F': {
                    std::string l;
                    if (!line(l)) return fail(err, "FLOAT");
                    P x = make_pv(PK::FLOAT);
                    x->f = std::atof(l.c_str());
                    st_.push_back(x);
                    break;
                }
                case 'G': {
                    if (pos_ + 8 > n_) return fail(err, "BINFLOAT");
                    uint8_t b[8];
                    for (int k = 0; k < 8; ++k) b[k] = d_[pos_ + 7 - (size_t)k];
                    double dv;
                    std::memcpy(&dv, b, 8);
                    pos_ += 8;
                    P x = make_pv(PK::FLOAT);
                    x->f = dv;
                    st_.push_back(x);
                    break;
                }
                case 'S': {
                    std::string l;
                    if (!line(l)) return fail(err, "STRING");
                    P v = make_pv(PK::BYTES);
                    v->s = parse_repr_string(l);
                    st_.push_back(v);
                    break;
                }
                case 'T': {
                    uint32_t len;
                    if (!u32(len)) return fail(err, "BINSTRING");
                    if (len > (64u << 20)) return fail(err, "BINSTRING too large");
                    std::string s;
                    if (!take(len, s)) return fail(err, "BINSTRING data");
                    P v = make_pv(PK::BYTES);
                    v->s = std::move(s);
                    st_.push_back(v);
                    break;
                }
                case 'U': {
                    uint8_t len;
                    if (!u8(len)) return fail(err, "SHORT_BINSTRING");
                    std::string s;
                    if (!take(len, s)) return fail(err, "SHORT_BINSTRING data");
                    P v = make_pv(PK::BYTES);
                    v->s = std::move(s);
                    st_.push_back(v);
                    break;
                }
                case 'V': {
                    std::string l;
                    if (!line(l)) return fail(err, "UNICODE");
                    P v = make_pv(PK::STR);
                    v->s = unescape_py(l, true);
                    st_.push_back(v);
                    break;
                }
                case 'X': {
                    uint32_t len;
                    if (!u32(len)) return fail(err, "BINUNICODE");
                    if (len > (64u << 20)) return fail(err, "BINUNICODE too large");
                    std::string s;
                    if (!take(len, s)) return fail(err, "BINUNICODE data");
                    P v = make_pv(PK::STR);
                    v->s = std::move(s);
                    st_.push_back(v);
                    break;
                }
                case 'c': {  // GLOBAL
                    std::string mod, nm;
                    if (!line(mod) || !line(nm)) return fail(err, "GLOBAL");
                    P v = make_pv(PK::GLOBAL);
                    v->s = mod + "." + nm;
                    st_.push_back(v);
                    break;
                }
                case 'i': {  // INST
                    std::string mod, nm;
                    if (!line(mod) || !line(nm)) return fail(err, "INST");
                    P args = pop_mark_list();
                    if (!args) return fail(err, "INST args");
                    P v = make_pv(PK::OBJ);
                    v->s = mod + "." + nm;
                    v->arr = args->arr;
                    st_.push_back(v);
                    break;
                }
                case 'o': {  // OBJ
                    P args = pop_mark_list();
                    if (!args || args->arr.empty()) return fail(err, "OBJ");
                    P cls = args->arr[0];
                    P v = make_pv(PK::OBJ);
                    if (cls && (cls->kind == PK::GLOBAL || cls->kind == PK::OBJ)) v->s = cls->s;
                    v->arr.assign(args->arr.begin() + 1, args->arr.end());
                    st_.push_back(v);
                    break;
                }
                case 0x81: {  // NEWOBJ
                    P args = pop();
                    P cls = pop();
                    if (!args || !cls) return fail(err, "NEWOBJ");
                    P v = make_pv(PK::OBJ);
                    if (cls->kind == PK::GLOBAL || cls->kind == PK::OBJ) v->s = cls->s;
                    if (args->kind == PK::TUPLE || args->kind == PK::LIST) v->arr = args->arr;
                    st_.push_back(v);
                    break;
                }
                case 'R': {  // REDUCE
                    P args = pop();
                    P fn = pop();
                    if (!args || !fn) return fail(err, "REDUCE");
                    st_.push_back(apply_reduce(fn, args));
                    break;
                }
                case 'b': {  // BUILD
                    P state = pop();
                    if (!state || st_.empty()) return fail(err, "BUILD");
                    st_.back()->state = state;
                    break;
                }
                case 'a': {  // APPEND
                    P v = pop();
                    if (!v || st_.empty()) return fail(err, "APPEND");
                    st_.back()->arr.push_back(v);
                    break;
                }
                case 'e': {  // APPENDS
                    P items = pop_mark_list();
                    if (!items || st_.empty()) return fail(err, "APPENDS");
                    st_.back()->arr.insert(st_.back()->arr.end(), items->arr.begin(), items->arr.end());
                    break;
                }
                case 's': {  // SETITEM
                    P v = pop();
                    P k = pop();
                    if (!v || !k || st_.empty()) return fail(err, "SETITEM");
                    dict_set(st_.back(), k, v);
                    break;
                }
                case 'u': {  // SETITEMS
                    P items = pop_mark_list();
                    if (!items || st_.empty()) return fail(err, "SETITEMS");
                    for (size_t j = 0; j + 1 < items->arr.size(); j += 2) dict_set(st_.back(), items->arr[j], items->arr[j + 1]);
                    break;
                }
                case 'd': {  // DICT
                    P items = pop_mark_list();
                    if (!items) return fail(err, "DICT");
                    P c = make_pv(PK::DICT);
                    for (size_t j = 0; j + 1 < items->arr.size(); j += 2) dict_set(c, items->arr[j], items->arr[j + 1]);
                    st_.push_back(c);
                    break;
                }
                case 'l': {  // LIST
                    P items = pop_mark_list();
                    if (!items) return fail(err, "LIST");
                    st_.push_back(items);
                    break;
                }
                case 't': {  // TUPLE
                    P items = pop_mark_list();
                    if (!items) return fail(err, "TUPLE");
                    items->kind = PK::TUPLE;
                    st_.push_back(items);
                    break;
                }
                case 0x85:  // TUPLE1
                case 0x86:  // TUPLE2
                case 0x87: {  // TUPLE3
                    size_t k = (size_t)(op - 0x84);
                    if (st_.size() < k) return fail(err, "TUPLE1/2/3");
                    P t = make_pv(PK::TUPLE);
                    t->arr.assign(st_.end() - (std::ptrdiff_t)k, st_.end());
                    st_.resize(st_.size() - k);
                    st_.push_back(t);
                    break;
                }
                case 'g': {
                    std::string l;
                    if (!line(l)) return fail(err, "GET");
                    int idx = std::atoi(trim_copy(l).c_str());
                    if (idx < 0 || idx >= (int)memo_.size() || !memo_[(size_t)idx]) return fail(err, "GET bad memo");
                    st_.push_back(memo_[(size_t)idx]);
                    break;
                }
                case 'h': {
                    uint8_t idx;
                    if (!u8(idx)) return fail(err, "BINGET");
                    if ((size_t)idx >= memo_.size() || !memo_[idx]) return fail(err, "BINGET bad memo");
                    st_.push_back(memo_[idx]);
                    break;
                }
                case 'j': {
                    uint32_t idx;
                    if (!u32(idx)) return fail(err, "LONG_BINGET");
                    if ((size_t)idx >= memo_.size() || !memo_[(size_t)idx]) return fail(err, "LONG_BINGET bad memo");
                    st_.push_back(memo_[(size_t)idx]);
                    break;
                }
                case 'p': {
                    std::string l;
                    if (!line(l)) return fail(err, "PUT");
                    int idx = std::atoi(trim_copy(l).c_str());
                    if (idx < 0 || st_.empty()) return fail(err, "PUT bad");
                    if ((int)memo_.size() <= idx) memo_.resize((size_t)idx + 1);
                    memo_[(size_t)idx] = st_.back();
                    break;
                }
                case 'q': {
                    uint8_t idx;
                    if (!u8(idx)) return fail(err, "BINPUT");
                    if (st_.empty()) return fail(err, "BINPUT empty");
                    if (memo_.size() <= idx) memo_.resize((size_t)idx + 1);
                    memo_[idx] = st_.back();
                    break;
                }
                case 'r': {
                    uint32_t idx;
                    if (!u32(idx)) return fail(err, "LONG_BINPUT");
                    if (st_.empty()) return fail(err, "LONG_BINPUT empty");
                    if (memo_.size() <= (size_t)idx) memo_.resize((size_t)idx + 1);
                    memo_[(size_t)idx] = st_.back();
                    break;
                }
                case 'P': {
                    std::string l;
                    if (!line(l)) return fail(err, "PERSID");
                    st_.push_back(make_pv(PK::NIL));
                    break;
                }
                case 'Q': {
                    P k = pop();
                    if (!k) return fail(err, "BINPERSID");
                    st_.push_back(make_pv(PK::NIL));
                    break;
                }
                case 0x82: { uint8_t a; if (!u8(a)) return fail(err, "EXT1"); break; }
                case 0x83: { if (pos_ + 2 > n_) return fail(err, "EXT2"); pos_ += 2; break; }
                case 0x84: { uint32_t a; if (!u32(a)) return fail(err, "EXT4"); break; }
                default:
                    return fail(err, "pickle: unsupported opcode 0x" + std::to_string((int)op));
            }
        }
    }
};

// ---------------------------------------------------------------------------
// AST accessors over PV records
// ---------------------------------------------------------------------------
std::string cls_tail(const PV* n) {
    if (!n || n->kind != PK::OBJ) return {};
    size_t dot = n->s.rfind('.');
    return dot == std::string::npos ? n->s : n->s.substr(dot + 1);
}
bool cls_ends(const PV* n, const char* suffix) {
    if (!n || n->kind != PK::OBJ) return false;
    return ends_with(n->s, suffix);
}
const PV* field(const PV* obj, const char* key) {
    if (!obj || obj->kind != PK::OBJ || !obj->state) return nullptr;
    const PV* st = obj->state.get();
    if (st->kind == PK::DICT) return dict_find(st, key);
    if ((st->kind == PK::TUPLE || st->kind == PK::LIST) && st->arr.size() == 2) {
        const PV* a = st->arr[0].get();
        const PV* b = st->arr[1].get();
        if (a && a->kind == PK::DICT) {
            if (const PV* r = dict_find(a, key)) return r;
        }
        if (b && b->kind == PK::DICT) return dict_find(b, key);
    }
    if ((st->kind == PK::TUPLE || st->kind == PK::LIST) && st->arr.size() == 1) {
        const PV* b = st->arr[0].get();
        if (b && b->kind == PK::DICT) return dict_find(b, key);
    }
    return nullptr;
}
std::string field_text(const PV* obj, const char* key) { return pv_text(field(obj, key)); }
bool field_bool(const PV* obj, const char* key) { return pv_bool(field(obj, key)); }

// List view over a PV that may be LIST or TUPLE; returns nullptr otherwise.
const std::vector<P>* pv_list(const PV* p) {
    if (!p || (p->kind != PK::LIST && p->kind != PK::TUPLE)) return nullptr;
    return &p->arr;
}

}  // namespace

std::string renpy_strip_markup(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        char c = text[i];
        if (c == '{') {
            if (i + 1 < text.size() && text[i + 1] == '{') {
                out.push_back('{');
                ++i;
                continue;
            }
            size_t j = text.find('}', i + 1);
            if (j == std::string::npos) continue;  // drop unterminated tag
            i = j;
            continue;
        }
        if (c == '}' && i + 1 < text.size() && text[i + 1] == '}') {
            out.push_back('}');
            ++i;
            continue;
        }
        out.push_back(c);
    }
    return out;
}

// ===========================================================================
// Section 3: RPA-3.0 / RPA-2.0 archive parsing
// ===========================================================================
bool renpy_rpa_parse(const uint8_t* data, size_t size, RenpyRpaInfo& out, std::string* err) {
    out = RenpyRpaInfo{};
    out.file_size = size;
    if (!data || size < 24) {
        if (err) *err = "rpa: file too small";
        return false;
    }
    size_t nl = std::string::npos;
    const size_t scan = std::min<size_t>(size, 128);
    for (size_t i = 0; i < scan; ++i) {
        if (data[i] == '\n') {
            nl = i;
            break;
        }
    }
    if (nl == std::string::npos) {
        if (err) *err = "rpa: missing header newline";
        return false;
    }
    std::string line((const char*)data, nl);
    std::vector<std::string> toks;
    {
        std::istringstream iss(line);
        std::string t;
        while (iss >> t) toks.push_back(t);
    }
    auto hex64 = [](const std::string& s, uint64_t& v) -> bool {
        if (s.empty()) return false;
        v = 0;
        for (char c : s) {
            int h = hex_val(c);
            if (h < 0) return false;
            v = (v << 4) | (uint64_t)h;
        }
        return true;
    };
    uint64_t index_off = 0;
    uint32_t key = 0;
    if (!toks.empty() && toks[0] == "RPA-3.0") {
        out.version = "RPA-3.0";
        uint64_t k = 0;
        if (toks.size() < 3 || !hex64(toks[1], index_off) || !hex64(toks[2], k)) {
            if (err) *err = "rpa: bad RPA-3.0 header";
            return false;
        }
        key = (uint32_t)k;
    } else if (!toks.empty() && toks[0] == "RPA-2.0") {
        out.version = "RPA-2.0";
        if (toks.size() < 2 || !hex64(toks[1], index_off)) {
            if (err) *err = "rpa: bad RPA-2.0 header";
            return false;
        }
    } else {
        if (err) *err = "rpa: unknown archive version (" + (toks.empty() ? std::string("?") : toks[0]) + ")";
        return false;
    }
    out.key = key;
    out.index_offset = index_off;
    if (index_off >= size) {
        if (err) *err = "rpa: index offset beyond file";
        return false;
    }
    std::vector<uint8_t> raw;
    std::string zerr;
    if (!renpy_inflate(data + index_off, size - (size_t)index_off, raw, &zerr)) {
        if (err) *err = "rpa: index " + zerr;
        return false;
    }
    PickleReader pr(raw.data(), raw.size());
    std::string perr;
    P index = pr.load(&perr);
    if (!index || index->kind != PK::DICT) {
        if (err) *err = "rpa: index pickle " + (perr.empty() ? std::string("is not a dict") : perr);
        return false;
    }
    for (const auto& kv : index->map) {
        if (!kv.first || !kv.second) continue;
        std::string name = pv_text(kv.first.get());
        const std::vector<P>* ranges = pv_list(kv.second.get());
        if (!ranges) {
            out.warnings.push_back("entry '" + name + "' is not a list");
            continue;
        }
        for (const auto& rp : *ranges) {
            const std::vector<P>* t = pv_list(rp.get());
            if (!t || t->size() < 2) {
                out.warnings.push_back("entry '" + name + "' has malformed range");
                continue;
            }
            RenpyRpaEntry e;
            e.name = name;
            e.offset = (uint64_t)pv_int(t->at(0).get()) ^ (uint64_t)key;
            e.length = (uint32_t)((uint64_t)pv_int(t->at(1).get()) ^ (uint64_t)key);
            if (t->size() >= 3 && t->at(2)) e.prefix = pv_text(t->at(2).get());
            if (e.prefix.size() > e.length) {
                out.warnings.push_back("entry '" + name + "' prefix longer than length");
                continue;
            }
            uint64_t need = (uint64_t)(e.length - e.prefix.size());
            if (e.offset > size || need > size - e.offset) {
                out.warnings.push_back("entry '" + name + "' out of bounds");
                continue;
            }
            out.payload_bytes += e.length;
            out.entries.push_back(std::move(e));
        }
    }
    return true;
}

bool renpy_rpa_read_member(const uint8_t* data, size_t size, const RenpyRpaEntry& e, std::vector<uint8_t>& out,
                           std::string* err) {
    out.clear();
    if (!data) {
        if (err) *err = "rpa: null data";
        return false;
    }
    if (e.prefix.size() > e.length) {
        if (err) *err = "rpa: prefix longer than length";
        return false;
    }
    uint64_t need = (uint64_t)(e.length - e.prefix.size());
    if (e.offset > size || need > size - e.offset) {
        if (err) *err = "rpa: member out of bounds";
        return false;
    }
    out.reserve(e.length);
    out.insert(out.end(), e.prefix.begin(), e.prefix.end());
    out.insert(out.end(), data + e.offset, data + e.offset + need);
    return true;
}

bool renpy_rpyc_payload(const uint8_t* data, size_t size, std::vector<uint8_t>& out, int* slot_out, std::string* err) {
    out.clear();
    if (slot_out) *slot_out = 0;
    if (!data || size < 4) {
        if (err) *err = "rpyc: empty";
        return false;
    }
    if (size >= 10 && std::memcmp(data, "RENPY RPC2", 10) == 0) {
        struct Slot {
            uint32_t start = 0, len = 0;
            bool ok = false;
        } slots[4];
        for (int i = 0; i < 3; ++i) {
            size_t off = 10 + 12 * (size_t)i;
            if (off + 12 > size) break;
            uint32_t id = rd32le(data + off);
            uint32_t start = rd32le(data + off + 4);
            uint32_t len = rd32le(data + off + 8);
            if (id == 0) break;
            if (id <= 3) {
                slots[id].start = start;
                slots[id].len = len;
                slots[id].ok = true;
            }
        }
        for (int id : {2, 1}) {
            if (!slots[id].ok) continue;
            if ((uint64_t)slots[id].start + slots[id].len > size) {
                if (err) *err = "rpyc: slot " + std::to_string(id) + " out of bounds";
                return false;
            }
            if (!renpy_inflate(data + slots[id].start, slots[id].len, out, err)) return false;
            if (slot_out) *slot_out = id;
            return true;
        }
        if (err) *err = "rpyc: no slot 1/2";
        return false;
    }
    // Legacy (pre-RPYC2): whole file is a zlib stream.
    if (!renpy_inflate(data, size, out, err)) return false;
    if (slot_out) *slot_out = 1;
    return true;
}

// ===========================================================================
// Section 4: engine implementation data
// ===========================================================================
namespace {

struct ImagePart {
    std::string tmpl;
    std::vector<std::string> vars;
};
struct ImageDef {
    enum Kind { File, Sprite, Other } kind = Other;
    std::string path;   // File
    std::string expr;   // raw expression (diagnostics)
    int canvas_w = 0, canvas_h = 0;  // Sprite
    std::vector<ImagePart> parts;    // Sprite
    bool grayscale = false;
};
struct TransformDef {
    double xalign = 0.5, yalign = 1.0;
    double xoffset = 0.0, yoffset = 0.0;
};
struct LayerItem {
    std::string tag;
    std::string img_key;
    TransformDef tr;
    bool is_bg = false, is_cg = false, is_sprite = false;
};
struct RenpyArchive {
    std::string name;
    std::vector<uint8_t> bytes;
    RenpyRpaInfo info;
    std::unordered_map<std::string, std::vector<size_t>> by_name;
    std::unordered_map<std::string, std::string> lower_to_name;  // Windows-like case-insensitive fallback
};
enum class Op : uint8_t {
    Nop, Say, TranslateMark, EndTranslateMark, Scene, Show, Hide, With, User, Python, Call, Return, Jump, If, Menu, Pass, Unknown
};
struct Instr {
    Op op = Op::Nop;
    const PV* node = nullptr;
    int a = 0;
};
struct IfEntry {
    std::string cond;
    int start_pc = 0;
};
struct IfInfo {
    std::vector<IfEntry> entries;
    int end_pc = 0;
};
struct MenuOpt {
    std::string caption;
    std::string cond;
    int start_pc = 0;
};
struct MenuInfo {
    std::vector<MenuOpt> opts;
    int end_pc = 0;
};
struct CachedImage {
    Image img;
    bool ok = false;
    uint64_t last_used = 0;
};
struct InitItem {
    int priority = 0;
    long order = 0;
    const PV* node = nullptr;
};

bool is_ident_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.';
}
// Parse "lhs = rhs" / "lhs += rhs" simple Python assignment lines (literals only).
bool parse_simple_assign(const std::string& raw, std::string& lhs, std::string& op, std::string& rhs) {
    std::string l = trim_copy(raw);
    if (l.size() < 3) return false;
    if (l.back() == ':' || l.back() == '(' || l.back() == ',' || l.back() == '\\') return false;
    size_t eq = std::string::npos;
    std::string oper;
    for (size_t i = 0; i < l.size(); ++i) {
        char c = l[i];
        if (c == '\'' || c == '"') {
            char q = c;
            ++i;
            while (i < l.size() && l[i] != q) {
                if (l[i] == '\\' && i + 1 < l.size()) ++i;
                ++i;
            }
            continue;
        }
        if (c == '=') {
            if (i + 1 < l.size() && l[i + 1] == '=') {
                ++i;
                continue;
            }
            char prev = i ? l[i - 1] : 0;
            if (prev == '!' || prev == '<' || prev == '>') continue;
            if (prev == '+') {
                oper = "+=";
                eq = i - 1;
            } else {
                oper = "=";
                eq = i;
            }
            break;
        }
    }
    if (eq == std::string::npos) return false;
    lhs = trim_copy(l.substr(0, eq));
    if (lhs.empty()) return false;
    for (char c : lhs)
        if (!is_ident_char(c)) return false;
    if (lhs[0] >= '0' && lhs[0] <= '9') return false;
    rhs = trim_copy(l.substr(eq + oper.size()));
    if (rhs.empty()) return false;
    op = oper;
    return true;
}
bool literal_rhs(const std::string& rhs, std::string& val) {
    std::string r = trim_copy(rhs);
    if (r.size() >= 2 && ((r.front() == '\'' && r.back() == '\'') || (r.front() == '"' && r.back() == '"'))) {
        int bs = 0;
        for (size_t i = r.size() - 1; i > 0 && r[i - 1] == '\\'; --i) ++bs;
        if (bs % 2 == 1) return false;
        val = unescape_py(r.substr(1, r.size() - 2), false);
        return true;
    }
    if (r == "True" || r == "False" || r == "None") {
        val = r;
        return true;
    }
    double d;
    if (parse_double_full(r, d)) {
        val = r;
        return true;
    }
    return false;
}

}  // namespace

struct RenpyEngine::Impl {
    RenpyEngine* e_ = nullptr;
    GameSource src_;
    std::string root_;
    VgemuConfig cfg_;
    std::string lang_ = "english";

    std::vector<std::unique_ptr<RenpyArchive>> archives_;
    std::vector<P> roots_;
    std::vector<const PV*> top_lists_;
    std::unordered_map<std::string, const PV*> zh_says_;
    std::unordered_map<std::string, std::string> strings_zh_;
    std::vector<InitItem> inits_;
    long init_order_ = 0;

    std::unordered_map<std::string, std::string> gui_defs_, audio_defs_, other_defs_;
    std::unordered_map<std::string, std::string> char_names_, char_colors_;
    std::unordered_map<std::string, ImageDef> image_defs_;
    std::unordered_map<std::string, TransformDef> transforms_;

    std::vector<Instr> code_;
    std::unordered_map<std::string, int> labels_;
    std::vector<IfInfo> ifs_;
    std::vector<MenuInfo> menus_;

    int screen_w_ = 1280, screen_h_ = 720;
    std::string config_name_ = "Sakura Gamer", config_version_ = "1.0";
    std::string config_developer_ = "True";

    std::string state_ = "init";
    int frame_no_ = 0;
    int pc_ = 0;
    std::vector<int> call_stack_;
    std::map<std::string, std::string> vars_, init_vars_;
    bool waiting_say_ = false, choice_active_ = false, exited_ = false;
    const PV* override_say_ = nullptr;
    bool cur_say_translated_ = false;
    std::string cur_say_id_, cur_speaker_, cur_text_, cur_who_var_, cur_raw_text_;
    std::vector<RenpyDialogueLine> dialogue_log_;
    int pending_menu_ = -1;
    std::vector<int> visible_opts_;
    int choice_hover_ = 0;
    std::vector<LayerItem> master_;
    bool window_visible_ = true;
    bool ui_hidden_ = false;
    std::string bgm_name_;
    bool bgm_playing_ = false;
    std::vector<RenpyButton> buttons_;
    std::vector<RenpyChoice> choice_buttons_;
    int title_key_hover_ = 0;
    std::string notice_;
    int notice_timer_ = 0;
    std::string log_;
    std::string font_override_path_;
    bool config_font_ok_ = false;

    SoftSurface surface_;
    std::unordered_map<std::string, CachedImage> img_cache_;
    uint64_t render_tick_ = 0;
    int pointer_x_ = -1, pointer_y_ = -1;
    std::set<std::string> logged_missing_;
    RenpyStats st_;

    // ------------------------------------------------------------------
    void log(const std::string& s) {
        if (log_.size() < (4u << 20)) {
            log_ += s;
            log_ += '\n';
        }
    }
    int gw() const { return screen_w_; }
    int gh() const { return screen_h_; }

    // ------------------------------------------------------------------
    // Resource lookup: loose file under root (src.read_file) first, then
    // archive members in archive order (RPA-3.0 multi-range concatenated).
    // ------------------------------------------------------------------
    bool read_resource(const std::string& rel, std::vector<uint8_t>& out) const {
        if (!rel.empty() && src_.read_file && src_.read_file(rel, out)) return true;
        if (rel.compare(0, 5, "game/") == 0) {
            std::string member = rel.substr(5);
            for (const auto& ar : archives_) {
                auto it = ar->by_name.find(member);
                if (it == ar->by_name.end()) {
                    // The shipped characters.rpyc references e.g.
                    // "sprites/suki/bodies/..." while the archive stores
                    // "sprites/suki/Bodies/..." (case-insensitive on Windows).
                    auto lit = ar->lower_to_name.find(lower_copy(member));
                    if (lit == ar->lower_to_name.end()) continue;
                    it = ar->by_name.find(lit->second);
                    if (it == ar->by_name.end()) continue;
                }
                out.clear();
                for (size_t idx : it->second) {
                    if (idx >= ar->info.entries.size()) continue;
                    std::vector<uint8_t> part;
                    if (!renpy_rpa_read_member(ar->bytes.data(), ar->bytes.size(), ar->info.entries[idx], part, nullptr)) {
                        out.clear();
                        return false;
                    }
                    out.insert(out.end(), part.begin(), part.end());
                }
                return true;
            }
        }
        return false;
    }

    // ------------------------------------------------------------------
    // Loading
    // ------------------------------------------------------------------
    bool load_archives(std::string* err) {
        std::vector<std::string> names;
        auto scan_dir = [&](const std::string& dir) {
            std::vector<DirEntry> ents;
            if (!list_dir_utf8(dir, ents)) return;
            for (const auto& de : ents) {
                if (de.is_dir) continue;
                std::string low = lower_copy(de.name);
                if (ends_with(low, ".rpa") && std::find(names.begin(), names.end(), de.name) == names.end())
                    names.push_back(de.name);
            }
        };
        scan_dir(root_ + "/game");
        scan_dir(root_);
        std::sort(names.begin(), names.end());
        if (names.empty()) {
            if (err) *err = "renpy: no .rpa archive found under game/";
            return false;
        }
        for (const auto& nm : names) {
            std::vector<uint8_t> bytes;
            bool ok = false;
            if (src_.read_file) ok = src_.read_file("game/" + nm, bytes);
            if (!ok) ok = read_file_utf8(root_ + "/game/" + nm, bytes);
            if (!ok) {
                log("archive read failed: " + nm);
                continue;
            }
            auto ar = std::make_unique<RenpyArchive>();
            ar->name = nm;
            ar->bytes = std::move(bytes);
            std::string perr;
            if (!renpy_rpa_parse(ar->bytes.data(), ar->bytes.size(), ar->info, &perr)) {
                if (err) *err = "renpy: " + nm + ": " + perr;
                return false;
            }
            for (const auto& w : ar->info.warnings) log("rpa warning (" + nm + "): " + w);
            for (size_t i = 0; i < ar->info.entries.size(); ++i) {
                ar->by_name[ar->info.entries[i].name].push_back(i);
                std::string low = lower_copy(ar->info.entries[i].name);
                if (ar->lower_to_name.find(low) == ar->lower_to_name.end()) ar->lower_to_name[low] = ar->info.entries[i].name;
            }
            st_.archives++;
            st_.archive_entries += (int)ar->info.entries.size();
            st_.archive_bytes += ar->info.payload_bytes;
            log("archive " + nm + ": " + ar->info.version + " key=0x" + [&] {
                char b[16];
                std::snprintf(b, sizeof(b), "%08x", ar->info.key);
                return std::string(b);
            }() + " entries=" + std::to_string(ar->info.entries.size()));
            archives_.push_back(std::move(ar));
        }
        return !archives_.empty();
    }

    static void push_children(const PV* n, std::vector<const PV*>& st) {
        if (!n) return;
        if (n->kind == PK::LIST || n->kind == PK::TUPLE) {
            for (auto it = n->arr.rbegin(); it != n->arr.rend(); ++it) st.push_back(it->get());
            return;
        }
        if (n->kind != PK::OBJ) return;
        const PV* s = n->state.get();
        if (!s) return;
        if (s->kind == PK::DICT) {
            for (auto it = s->map.rbegin(); it != s->map.rend(); ++it) st.push_back(it->second.get());
        } else if (s->kind == PK::TUPLE || s->kind == PK::LIST) {
            for (auto it = s->arr.rbegin(); it != s->arr.rend(); ++it) st.push_back(it->get());
        }
    }

    void collect_translations(const PV* root) {
        std::vector<const PV*> st;
        st.push_back(root);
        while (!st.empty()) {
            const PV* cur = st.back();
            st.pop_back();
            if (!cur) continue;
            if (cur->kind != PK::OBJ) {
                if (cur->kind == PK::LIST || cur->kind == PK::TUPLE) {
                    for (auto it = cur->arr.rbegin(); it != cur->arr.rend(); ++it) st.push_back(it->get());
                } else if (cur->kind == PK::DICT) {
                    for (auto it = cur->map.rbegin(); it != cur->map.rend(); ++it) st.push_back(it->second.get());
                }
                continue;
            }
            const std::string lang = field_text(cur, "language");
            if (lang == "chinese") {
                if (cls_ends(cur, ".Translate")) {
                    std::string id = field_text(cur, "identifier");
                    const PV* blk = field(cur, "block");
                    const std::vector<P>* bl = pv_list(blk);
                    if (!id.empty() && bl) {
                        for (const auto& x : *bl) {
                            if (cls_ends(x.get(), ".Say")) {
                                zh_says_[id] = x.get();
                                break;
                            }
                        }
                    }
                } else if (cls_ends(cur, ".TranslateString")) {
                    std::string old_s = field_text(cur, "old");
                    std::string new_s = field_text(cur, "new");
                    if (!old_s.empty()) strings_zh_[old_s] = new_s;
                }
            }
            push_children(cur, st);
        }
    }

    void collect_main(const PV* root) {
        const PV* top = nullptr;
        if (root && root->kind == PK::TUPLE && root->arr.size() >= 2) top = root->arr[1].get();
        if (!top || (top->kind != PK::LIST && top->kind != PK::TUPLE)) return;
        top_lists_.push_back(top);
        for (const auto& np : top->arr) {
            const PV* n = np.get();
            if (!n || n->kind != PK::OBJ) continue;
            const std::string c = cls_tail(n);
            if (c == "Init") {
                int prio = (int)pv_int(field(n, "priority"));
                st_.init_blocks++;
                if (const std::vector<P>* bl = pv_list(field(n, "block"))) {
                    for (const auto& ch : *bl) inits_.push_back({prio, init_order_++, ch.get()});
                }
            } else if (c == "EarlyPython") {
                inits_.push_back({-1700, init_order_++, n});
            } else if (c == "Default") {
                inits_.push_back({-1000, init_order_++, n});
            } else if (c == "Define" || c == "Image" || c == "Transform") {
                inits_.push_back({0, init_order_++, n});
            }
        }
        // Count AST objects (diagnostics only).
        std::vector<const PV*> st;
        st.push_back(root);
        while (!st.empty()) {
            const PV* cur = st.back();
            st.pop_back();
            if (!cur) continue;
            if (cur->kind == PK::OBJ) {
                st_.ast_nodes++;
                push_children(cur, st);
            } else if (cur->kind == PK::LIST || cur->kind == PK::TUPLE) {
                for (auto it = cur->arr.rbegin(); it != cur->arr.rend(); ++it) st.push_back(it->get());
            } else if (cur->kind == PK::DICT) {
                for (auto it = cur->map.rbegin(); it != cur->map.rend(); ++it) st.push_back(it->second.get());
            }
        }
    }

    bool load_scripts(std::string* err) {
        (void)err;
        std::vector<std::string> names;
        for (const auto& ar : archives_) {
            for (const auto& en : ar->info.entries) {
                if (!ends_with(lower_copy(en.name), ".rpyc")) continue;
                if (std::find(names.begin(), names.end(), en.name) == names.end()) names.push_back(en.name);
            }
        }
        // Loose .rpyc files in game/ (overrides / translations dropped next to archives).
        std::vector<DirEntry> ents;
        if (list_dir_utf8(root_ + "/game", ents)) {
            for (const auto& de : ents) {
                if (de.is_dir) continue;
                if (!ends_with(lower_copy(de.name), ".rpyc")) continue;
                if (std::find(names.begin(), names.end(), de.name) == names.end()) names.push_back(de.name);
            }
        }
        std::sort(names.begin(), names.end());
        for (const auto& nm : names) {
            std::vector<uint8_t> raw;
            if (!read_resource("game/" + nm, raw)) {
                st_.rpyc_failed++;
                log("rpyc read failed: " + nm);
                continue;
            }
            std::vector<uint8_t> payload;
            std::string derr;
            int slot = 0;
            if (!renpy_rpyc_payload(raw.data(), raw.size(), payload, &slot, &derr)) {
                st_.rpyc_failed++;
                log("rpyc decompress failed: " + nm + ": " + derr);
                continue;
            }
            PickleReader pr(payload.data(), payload.size());
            std::string perr;
            P root = pr.load(&perr);
            if (!root) {
                st_.rpyc_failed++;
                log("rpyc pickle failed: " + nm + ": " + perr);
                continue;
            }
            roots_.push_back(root);
            st_.rpyc_files++;
            const PV* rp = root.get();
            if (starts_with(nm, "tl/")) {
                if (starts_with(nm, "tl/chinese/")) collect_translations(rp);
                continue;
            }
            collect_main(rp);
        }
        st_.translated_total = (int)zh_says_.size();
        st_.string_translations = (int)strings_zh_.size();
        log("rpyc files loaded=" + std::to_string(st_.rpyc_files) + " failed=" + std::to_string(st_.rpyc_failed) +
            " inits=" + std::to_string(inits_.size()) + " zh_says=" + std::to_string(zh_says_.size()) +
            " zh_strings=" + std::to_string(strings_zh_.size()));
        return st_.rpyc_files > 0;
    }

    // ------------------------------------------------------------------
    // Init semantics: defines, gui values, images, transforms, Python subset
    // ------------------------------------------------------------------
    std::string tr(const std::string& s) const {
        if (lang_ != "chinese") return s;
        auto it = strings_zh_.find(s);
        if (it != strings_zh_.end() && !it->second.empty()) return it->second;
        return s;
    }
    std::string gui_raw(const std::string& key, int depth = 0) const {
        auto it = gui_defs_.find(key);
        if (it == gui_defs_.end() || depth > 8) return {};
        std::string e = trim_copy(it->second);
        if (starts_with(e, "gui.")) return gui_raw(e.substr(4), depth + 1);
        return e;
    }
    std::string gui_str(const std::string& key, const std::string& def) const {
        std::string e = gui_raw(key);
        if (e.empty()) return def;
        if (e.front() == '\'' || e.front() == '"') return strip_quotes(e);
        return e;
    }
    double gui_num(const std::string& key, double def) const {
        std::string e = gui_raw(key);
        double v;
        if (!e.empty() && parse_double_full(e, v)) return v;
        return def;
    }
    void parse_color(const std::string& hex, uint8_t& r, uint8_t& g, uint8_t& b, uint8_t& a, uint8_t dr, uint8_t dg,
                     uint8_t db) {
        r = dr;
        g = dg;
        b = db;
        a = 255;
        std::string h = trim_copy(hex);
        if (!h.empty() && h[0] == '#') h = h.substr(1);
        auto hb = [&](size_t i) -> int { return i < h.size() ? hex_val(h[i]) : -1; };
        if (h.size() >= 6) {
            int r1 = hb(0), r2 = hb(1), g1 = hb(2), g2 = hb(3), b1 = hb(4), b2 = hb(6 - 2);
            b1 = hb(4);
            b2 = hb(5);
            if (r1 >= 0 && r2 >= 0 && g1 >= 0 && g2 >= 0 && b1 >= 0 && b2 >= 0) {
                r = (uint8_t)((r1 << 4) | r2);
                g = (uint8_t)((g1 << 4) | g2);
                b = (uint8_t)((b1 << 4) | b2);
                if (h.size() >= 8) {
                    int a1 = hb(6), a2 = hb(7);
                    if (a1 >= 0 && a2 >= 0) a = (uint8_t)((a1 << 4) | a2);
                }
            }
        } else if (h.size() >= 3) {
            int r1 = hb(0), g1 = hb(1), b1 = hb(2);
            if (r1 >= 0 && g1 >= 0 && b1 >= 0) {
                r = (uint8_t)(r1 * 17);
                g = (uint8_t)(g1 * 17);
                b = (uint8_t)(b1 * 17);
            }
        }
    }
    void exec_python(const std::string& text, bool is_init) {
        if (is_init) {
            st_.init_python++;
            size_t g = text.find("gui.init(");
            if (g != std::string::npos) {
                int w = 0, h = 0;
                if (std::sscanf(text.c_str() + g, "gui.init(%d, %d)", &w, &h) == 2 && w >= 320 && h >= 240) {
                    screen_w_ = w;
                    screen_h_ = h;
                }
            }
        }
        std::istringstream iss(text);
        std::string line;
        while (std::getline(iss, line)) {
            std::string l = trim_copy(line);
            if (l.empty() || l[0] == '#') continue;
            std::string lhs, op, rhs;
            if (!parse_simple_assign(l, lhs, op, rhs)) {
                if (is_init) st_.init_python_lines_skipped++;
                continue;
            }
            if (starts_with(lhs, "style.") || starts_with(lhs, "build.") || starts_with(lhs, "theme.") || starts_with(lhs, "renpy.")) {
                if (is_init) st_.init_python_lines_skipped++;
                continue;
            }
            std::string val;
            if (op == "=") {
                if (!literal_rhs(rhs, val)) {
                    if (is_init) st_.init_python_lines_skipped++;
                    continue;
                }
                vars_[lhs] = val;
            } else {
                double d;
                if (!parse_double_full(rhs, d)) {
                    if (is_init) st_.init_python_lines_skipped++;
                    continue;
                }
                double cur = 0;
                auto it = vars_.find(lhs);
                if (it != vars_.end()) parse_double_full(it->second, cur);
                double nv = cur + d;
                char b[64];
                if (nv == (double)(long long)nv) std::snprintf(b, sizeof(b), "%lld", (long long)nv);
                else std::snprintf(b, sizeof(b), "%g", nv);
                vars_[lhs] = b;
            }
            if (is_init) {
                st_.init_python_lines_applied++;
                if (lhs == "config.screen_width") {
                    int v = std::atoi(val.c_str());
                    if (v >= 320 && v <= 8192) screen_w_ = v;
                } else if (lhs == "config.screen_height") {
                    int v = std::atoi(val.c_str());
                    if (v >= 240 && v <= 8192) screen_h_ = v;
                } else if (lhs == "config.name") {
                    config_name_ = val;
                } else if (lhs == "config.version") {
                    config_version_ = val;
                } else if (lhs == "config.developer") {
                    config_developer_ = val;
                }
            }
        }
    }
    void handle_define(const PV* n) {
        std::string vn = field_text(n, "varname");
        std::string store = field_text(n, "store");
        std::string code = trim_copy(pv_text(field(n, "code")));
        st_.defines_parsed++;
        if (vn.empty()) return;
        if (store == "store.gui") {
            gui_defs_[vn] = code;
            return;
        }
        if (store == "store.audio") {
            std::string q = first_quoted(code);
            if (!q.empty()) audio_defs_[vn] = q;
            return;
        }
        if (starts_with(code, "Character(")) {
            auto q = extract_quoted(code);
            if (!q.empty()) char_names_[vn] = q[0];
            size_t cp = code.find("color");
            if (cp != std::string::npos) {
                auto q2 = extract_quoted(code.substr(cp));
                if (!q2.empty() && !q2[0].empty() && q2[0][0] == '#') char_colors_[vn] = q2[0];
            }
            return;
        }
        other_defs_[vn] = code;
    }
    static void parse_livecomposite(ImageDef& d, const std::string& e) {
        d.kind = ImageDef::Sprite;
        size_t p = e.find('(');
        if (p != std::string::npos) {
            size_t q = e.find('(', p + 1);
            if (q != std::string::npos) {
                const char* s = e.c_str() + q + 1;
                char* end = nullptr;
                long w = std::strtol(s, &end, 10);
                if (end && end != s) {
                    while (*end == ' ' || *end == '\t') ++end;
                    if (*end == ',') {
                        long h = std::strtol(end + 1, &end, 10);
                        if (w > 0 && h > 0 && w < 4096 && h < 4096) {
                            d.canvas_w = (int)w;
                            d.canvas_h = (int)h;
                        }
                    }
                }
            }
        }
        size_t i = 0;
        while ((i = e.find('"', i)) != std::string::npos) {
            size_t j = i + 1;
            while (j < e.size() && e[j] != '"') {
                if (e[j] == '\\' && j + 1 < e.size()) ++j;
                ++j;
            }
            if (j >= e.size()) break;
            std::string tmpl = e.substr(i + 1, j - i - 1);
            size_t k = j + 1;
            while (k < e.size() && (e[k] == ' ' || e[k] == '\t' || e[k] == '\n' || e[k] == '\r')) ++k;
            ImagePart part;
            part.tmpl = tmpl;
            if (k + 1 < e.size() && e[k] == '%' && e[k + 1] == '(') {
                size_t close = e.find(')', k + 2);
                if (close != std::string::npos) {
                    std::string vars = e.substr(k + 2, close - (k + 2));
                    std::string cur;
                    for (char ch : vars) {
                        if (ch == ',') {
                            std::string t = trim_copy(cur);
                            if (!t.empty()) part.vars.push_back(t);
                            cur.clear();
                        } else {
                            cur.push_back(ch);
                        }
                    }
                    std::string t = trim_copy(cur);
                    if (!t.empty()) part.vars.push_back(t);
                }
            }
            if (tmpl.find(".png") != std::string::npos) d.parts.push_back(part);
            i = j + 1;
        }
    }
    static void classify_image(ImageDef& d, const std::string& raw_expr) {
        std::string e = trim_copy(raw_expr);
        d.expr = e;
        if (e.empty()) {
            d.kind = ImageDef::Other;
            return;
        }
        if (e.find("LiveComposite") != std::string::npos) {
            parse_livecomposite(d, e);
            return;
        }
        if (starts_with(e, "im.Grayscale")) {
            auto q = extract_quoted(e);
            d.kind = ImageDef::File;
            d.grayscale = true;
            if (!q.empty()) d.path = q[0];
            return;
        }
        if (starts_with(e, "Movie(") || starts_with(e, "Solid(") || starts_with(e, "Text(")) {
            d.kind = ImageDef::Other;
            return;
        }
        if (e.front() == '"' || e.front() == '\'') {
            std::string p = first_quoted(e);
            std::string low = lower_copy(p);
            if (ends_with(low, ".mpg") || ends_with(low, ".ogv") || ends_with(low, ".webm") || ends_with(low, ".mp4")) {
                d.kind = ImageDef::Other;
                d.path = p;
                return;
            }
            d.kind = ImageDef::File;
            d.path = p;
            return;
        }
        d.kind = ImageDef::Other;
    }
    static std::string first_atl_expr(const PV* atl) {
        if (!atl) return {};
        std::vector<const PV*> st;
        st.push_back(atl);
        while (!st.empty()) {
            const PV* cur = st.back();
            st.pop_back();
            if (!cur) continue;
            if (cur->kind == PK::LIST || cur->kind == PK::TUPLE) {
                for (auto it = cur->arr.rbegin(); it != cur->arr.rend(); ++it) st.push_back(it->get());
                continue;
            }
            if (cur->kind == PK::DICT) {
                for (auto it = cur->map.rbegin(); it != cur->map.rend(); ++it) st.push_back(it->second.get());
                continue;
            }
            if (cur->kind != PK::OBJ) continue;
            if (cls_ends(cur, "RawMultipurpose")) {
                const std::vector<P>* ex = pv_list(field(cur, "expressions"));
                if (ex && !ex->empty()) {
                    const std::vector<P>* pair = pv_list(ex->at(0).get());
                    if (pair && !pair->empty()) {
                        std::string t = pv_text(pair->at(0).get());
                        if (!trim_copy(t).empty()) return t;
                    }
                }
            }
            push_children(cur, st);
        }
        return {};
    }
    void register_image(const PV* n) {
        std::string key;
        const PV* nm = field(n, "imgname");
        if (const std::vector<P>* l = pv_list(nm)) {
            for (const auto& x : *l) {
                if (!key.empty()) key += ' ';
                key += pv_text(x.get());
            }
        } else {
            key = pv_text(nm);
        }
        key = trim_copy(key);
        if (key.empty()) return;
        std::string code = trim_copy(pv_text(field(n, "code")));
        std::string expr = !code.empty() ? code : first_atl_expr(field(n, "atl"));
        ImageDef d;
        classify_image(d, expr);
        log("[img] " + key + " kind=" + std::to_string((int)d.kind) + " path='" + d.path + "' expr='" + expr.substr(0, 70) + "'");
        image_defs_[key] = d;
    }
    static void collect_props_from(const PV* node, std::map<std::string, std::string>& props, int depth = 0) {
        if (!node || depth > 10) return;
        if (node->kind == PK::LIST || node->kind == PK::TUPLE) {
            for (const auto& x : node->arr) collect_props_from(x.get(), props, depth + 1);
            return;
        }
        if (node->kind == PK::DICT) {
            for (const auto& kv : node->map) collect_props_from(kv.second.get(), props, depth + 1);
            return;
        }
        if (node->kind != PK::OBJ) return;
        if (cls_ends(node, "RawMultipurpose")) {
            const std::vector<P>* ps = pv_list(field(node, "properties"));
            if (ps) {
                for (const auto& pe : *ps) {
                    const std::vector<P>* pl = pv_list(pe.get());
                    if (!pl || pl->size() < 2) continue;
                    std::string pn = trim_copy(pv_text(pl->at(0).get()));
                    std::string pv;
                    if (const std::vector<P>* vl = pv_list(pl->at(1).get())) {
                        if (!vl->empty()) pv = trim_copy(pv_text(vl->at(0).get()));
                    } else {
                        pv = trim_copy(pv_text(pl->at(1).get()));
                    }
                    if (!pn.empty() && props.find(pn) == props.end()) props[pn] = pv;
                }
            }
        }
        const PV* s = node->state.get();
        if (s && s->kind == PK::DICT)
            for (const auto& kv : s->map) collect_props_from(kv.second.get(), props, depth + 1);
        else if (s && (s->kind == PK::TUPLE || s->kind == PK::LIST))
            for (const auto& x : s->arr) collect_props_from(x.get(), props, depth + 1);
    }
    void register_transform(const PV* n) {
        std::string vn = field_text(n, "varname");
        if (vn.empty()) return;
        const PV* atl = field(n, "atl");
        std::map<std::string, std::string> props;
        // Prefer the "show" handler when an `on show:` block exists.
        bool found_show = false;
        std::vector<const PV*> st;
        st.push_back(atl);
        while (!st.empty()) {
            const PV* cur = st.back();
            st.pop_back();
            if (!cur) continue;
            if (cur->kind == PK::LIST || cur->kind == PK::TUPLE) {
                for (const auto& x : cur->arr) st.push_back(x.get());
                continue;
            }
            if (cur->kind == PK::DICT) {
                for (const auto& kv : cur->map) st.push_back(kv.second.get());
                continue;
            }
            if (cur->kind != PK::OBJ) continue;
            if (cls_ends(cur, "RawOn")) {
                const PV* h = field(cur, "handlers");
                const PV* show = dict_find(h, "show");
                if (show) {
                    collect_props_from(show, props, 0);
                    found_show = true;
                }
            }
            push_children(cur, st);
        }
        if (!found_show) collect_props_from(atl, props, 0);
        TransformDef td;
        auto getp = [&](const char* k, double& v) -> bool {
            auto it = props.find(k);
            if (it == props.end()) return false;
            double d;
            if (!parse_double_full(it->second, d)) return false;
            v = d;
            return true;
        };
        double v = 0;
        if (getp("xalign", v)) td.xalign = v;
        if (getp("xpos", v)) td.xalign = (v > 1.0) ? v / (double)gw() : v;
        if (getp("xoffset", v)) td.xoffset = v;
        if (getp("yalign", v)) td.yalign = v;
        if (getp("ypos", v)) td.yalign = (v > 1.0) ? v / (double)gh() : v;
        if (getp("yoffset", v)) td.yoffset = v;
        transforms_[vn] = td;
    }
    bool eval_cond(const std::string& raw);
    void run_init_node(const PV* n);
    void run_init() {
        std::stable_sort(inits_.begin(), inits_.end(),
                         [](const InitItem& a, const InitItem& b) { return a.priority < b.priority; });
        for (const auto& it : inits_) run_init_node(it.node);
        // The sample uses `scene black`; Ren'Py resolves it through a style/
        // solid image. The archive ships fx/black.png (1280x720), use it.
        if (image_defs_.find("black") == image_defs_.end()) {
            std::vector<uint8_t> probe;
            if (read_resource("game/fx/black.png", probe)) {
                ImageDef d;
                d.kind = ImageDef::File;
                d.path = "fx/black.png";
                image_defs_["black"] = d;
            }
        }
        st_.image_defs = (int)image_defs_.size();
        init_vars_ = vars_;
        log("init: defines=" + std::to_string(st_.defines_parsed) + " images=" + std::to_string(image_defs_.size()) +
            " transforms=" + std::to_string(transforms_.size()) + " py_applied=" +
            std::to_string(st_.init_python_lines_applied) + " py_skipped=" + std::to_string(st_.init_python_lines_skipped) +
            " name='" + config_name_ + "' version='" + config_version_ + "' size=" + std::to_string(screen_w_) + "x" +
            std::to_string(screen_h_));
    }

    // ------------------------------------------------------------------
    // Program compilation
    // ------------------------------------------------------------------
    void emit_list(const std::vector<P>& lst);

    // ------------------------------------------------------------------
    // Runtime state helpers
    // ------------------------------------------------------------------
    std::string get_var(const std::string& name) const {
        auto it = vars_.find(name);
        if (it != vars_.end()) return it->second;
        if (name == "npose") return "sa";
        if (name == "nglasses") return "glasses";
        if (name == "huer" || name == "hueg" || name == "hueb") return "1.0";
        if (name == "nface" || name == "cface" || name == "sface") return "neutral";
        if (name == "nbody" || name == "cbody" || name == "sbody") return "sa";
        return {};
    }
    bool expand_part(const ImagePart& part, std::string& out) const {
        out = part.tmpl;
        size_t vi = 0;
        while (true) {
            size_t pos = out.find("%s");
            if (pos == std::string::npos) break;
            std::string val;
            if (vi < part.vars.size()) val = get_var(part.vars[vi]);
            ++vi;
            if (val.empty()) return false;
            out.replace(pos, 2, val);
        }
        return true;
    }
    const Image* get_image(const std::string& path) {
        auto it = img_cache_.find(path);
        if (it != img_cache_.end()) {
            it->second.last_used = ++render_tick_;
            return it->second.ok ? &it->second.img : nullptr;
        }
        std::vector<uint8_t> bytes;
        CachedImage ci;
        bool found = read_resource("game/" + path, bytes);
        if (!found) {
            // Ren'Py image paths are case-sensitive on Linux; retry exact.
            if (logged_missing_.insert(path).second) {
                st_.images_missing++;
                log("asset missing: " + path);
            }
        } else {
            std::string ierr;
            ci.ok = decode_image_auto(bytes.data(), bytes.size(), ci.img, &ierr);
            if (ci.ok) {
                st_.images_decoded++;
            } else {
                st_.images_failed++;
                log("asset decode failed: " + path + ": " + ierr);
            }
        }
        ci.last_used = ++render_tick_;
        auto res = img_cache_.emplace(path, std::move(ci));
        (void)res;
        if (img_cache_.size() > 180) {
            // Evict least-recently-used entries down to 140.
            std::vector<std::pair<uint64_t, std::string>> ages;
            ages.reserve(img_cache_.size());
            for (const auto& kv : img_cache_) ages.push_back({kv.second.last_used, kv.first});
            std::sort(ages.begin(), ages.end());
            size_t drop = img_cache_.size() - 140;
            for (size_t i = 0; i < drop && i < ages.size(); ++i) img_cache_.erase(ages[i].second);
        }
        auto again = img_cache_.find(path);
        if (again == img_cache_.end()) return nullptr;
        return again->second.ok ? &again->second.img : nullptr;
    }

    // ------------------------------------------------------------------
    // Layer / image instance management
    // ------------------------------------------------------------------
    struct ImgSpec {
        std::vector<std::string> names;
        std::string tag;
        std::vector<std::string> at_list;
        bool valid = false;
    };
    ImgSpec parse_imgspec(const PV* n) const {
        ImgSpec out;
        const std::vector<P>* sp = pv_list(field(n, "imspec"));
        if (!sp || sp->empty()) return out;
        out.valid = true;
        const std::vector<P>* nl = pv_list(sp->at(0).get());
        if (nl) {
            for (const auto& x : *nl) {
                std::string t = pv_text(x.get());
                if (!t.empty()) out.names.push_back(t);
            }
        }
        if (sp->size() > 1) out.tag = pv_text(sp->at(1).get());
        // imspec = [name, expression, tag, at_list, behind, zorder, ...]
        // (some Ren'Py versions store tag at [1] only when name is an expr;
        //  observed layout: [names, None, None, at_list, None, None, []]).
        if (sp->size() > 2) {
            std::string t2 = pv_text(sp->at(2).get());
            if (!t2.empty() && t2 != "None") out.tag = t2;
        }
        if (sp->size() > 3) {
            if (const std::vector<P>* al = pv_list(sp->at(3).get())) {
                for (const auto& x : *al) {
                    std::string t = pv_text(x.get());
                    if (!t.empty()) out.at_list.push_back(t);
                }
            }
        }
        if (sp->size() > 0) {
            // tag is sometimes stored in a later slot; keep simple.
        }
        if (out.names.empty()) {
            // `show layer` or expression-based show: not modeled.
            out.valid = false;
        }
        return out;
    }
    std::string resolve_image_key(const std::string& key, ImageDef& def_out) const {
        std::string k = key;
        while (!k.empty()) {
            auto it = image_defs_.find(k);
            if (it != image_defs_.end()) {
                def_out = it->second;
                return k;
            }
            size_t sp = k.rfind(' ');
            if (sp == std::string::npos) break;
            k = k.substr(0, sp);
        }
        return {};
    }
    TransformDef transform_for(const std::vector<std::string>& at_list) const {
        if (!at_list.empty()) {
            auto it = transforms_.find(at_list[0]);
            if (it != transforms_.end()) return it->second;
        }
        return TransformDef{};
    }
    static bool is_bg_key(const std::string& key, const ImageDef& d) {
        if (key == "black" || key == "white" || starts_with(key, "bg ") || key == "living" || key == "living n" ||
            key == "kitchen" || key == "garden" || starts_with(key, "hall") || starts_with(key, "room2") ||
            starts_with(key, "room3") || key == "skyd" || key == "skyn")
            return true;
        if (d.kind == ImageDef::File) {
            if (starts_with(d.path, "bg/") || starts_with(d.path, "fx/")) return true;
        }
        return false;
    }
    static bool is_cg_key(const std::string& key, const ImageDef& d) {
        if (starts_with(key, "cg")) return true;
        if (d.kind == ImageDef::File && starts_with(d.path, "cg/")) return true;
        return false;
    }
    void add_layer_item(const ImgSpec& sp, const std::string& tag_override = std::string()) {
        if (sp.names.empty()) return;
        std::string key;
        for (const auto& t : sp.names) {
            if (!key.empty()) key += ' ';
            key += t;
        }
        ImageDef def;
        std::string resolved = resolve_image_key(key, def);
        if (resolved.empty()) {
            if (logged_missing_.insert("image:" + key).second) {
                st_.images_missing++;
                log("image definition missing: " + key);
            }
            def.kind = ImageDef::Other;
            resolved = key;
        }
        std::string tag = tag_override;
        if (tag.empty()) {
            if (!sp.tag.empty() && sp.tag != "None") tag = sp.tag;
            else tag = sp.names[0];
        }
        // Replace an existing item with the same tag (Ren'Py tag semantics).
        master_.erase(std::remove_if(master_.begin(), master_.end(), [&](const LayerItem& li) { return li.tag == tag; }),
                      master_.end());
        LayerItem li;
        li.tag = tag;
        li.img_key = resolved;
        li.tr = transform_for(sp.at_list);
        li.is_bg = is_bg_key(resolved, def);
        li.is_cg = is_cg_key(resolved, def) && !li.is_bg;
        li.is_sprite = (def.kind == ImageDef::Sprite);
        master_.push_back(std::move(li));
    }
    void scene_clear_and_show(const ImgSpec& sp) {
        master_.clear();
        if (sp.valid && !sp.names.empty()) add_layer_item(sp, sp.names[0]);
    }
    void hide_item(const ImgSpec& sp) {
        if (sp.names.empty()) return;
        std::string tag = sp.names[0];
        master_.erase(std::remove_if(master_.begin(), master_.end(), [&](const LayerItem& li) { return li.tag == tag || li.tag == sp.names[0]; }),
                      master_.end());
    }

    // ------------------------------------------------------------------
    // Script execution
    // ------------------------------------------------------------------
    bool waiting() const { return waiting_say_ || choice_active_; }
    void resolve_say(const PV* say, bool translated, const std::string& id);
    void exec_user(const PV* node);
    void run_until_pause();
    void end_game();
    void enter_game();
    void selection_apply(int vis_index);
    bool show_choice_layout();
    void build_choice_list();

    // ------------------------------------------------------------------
    // Rendering
    // ------------------------------------------------------------------
    void render_title();
    void render_splash();
    void render_game();
    void render_ended();
    void render_item(const LayerItem& li);
    void draw_text_line(const std::string& s, int x, int y, int size, uint8_t r, uint8_t g, uint8_t b, uint8_t a, bool shadow);
    void draw_centered(const std::string& s, int cx, int y, int size, uint8_t r, uint8_t g, uint8_t b, bool shadow);
    void draw_notice();
    int hit_button(int x, int y) const;
    int hit_choice(int x, int y) const;
    void activate_button(int idx);
    void compute_title_buttons();
    void compute_choice_buttons();
    bool startup(RenpyEngine* owner, const GameSource& src, std::string* err);
    bool do_step(Frame& frame, AudioChunk& audio);
    void handle_input(int key, bool down);
    void toggle_lang() {
        lang_ = (lang_ == "chinese") ? "english" : "chinese";
        st_.language = lang_;
        e_->language_ = lang_;
    }
};

// ===========================================================================
// Section 5: program compilation
// ===========================================================================
void RenpyEngine::Impl::emit_list(const std::vector<P>& lst) {
    for (const auto& np : lst) {
        const PV* n = np.get();
        if (!n || n->kind != PK::OBJ) continue;
        const std::string c = cls_tail(n);
        if (c == "Label") {
            std::string nm = field_text(n, "name");
            if (!nm.empty() && labels_.find(nm) == labels_.end()) labels_[nm] = (int)code_.size();
            if (const std::vector<P>* bl = pv_list(field(n, "block"))) emit_list(*bl);
        } else if (c == "Init" || c == "EarlyPython" || c == "Define" || c == "Image" || c == "Transform" || c == "Screen" ||
                   c == "Style" || c == "Default" || c == "ParameterInfo" || c == "ArgumentInfo" || c == "TranslateString" ||
                   c == "TranslateBlock" || c == "TranslatePython" || c == "Testcase" || c == "PyCode") {
            continue;
        } else if (c == "Say") {
            Instr in;
            in.op = Op::Say;
            in.node = n;
            code_.push_back(in);
            st_.say_total++;
        } else if (c == "Translate") {
            std::string lang = field_text(n, "language");
            if (!lang.empty() && lang != "None") continue;  // translated block definition
            std::string id = field_text(n, "identifier");
            if (zh_says_.find(id) != zh_says_.end()) st_.chantrans_total_main++;
            Instr in;
            in.op = Op::TranslateMark;
            in.node = n;
            code_.push_back(in);
            if (const std::vector<P>* bl = pv_list(field(n, "block"))) emit_list(*bl);
        } else if (c == "EndTranslate") {
            Instr in;
            in.op = Op::EndTranslateMark;
            in.node = n;
            code_.push_back(in);
        } else if (c == "Scene") {
            Instr in;
            in.op = Op::Scene;
            in.node = n;
            code_.push_back(in);
        } else if (c == "Show") {
            Instr in;
            in.op = Op::Show;
            in.node = n;
            code_.push_back(in);
        } else if (c == "Hide") {
            Instr in;
            in.op = Op::Hide;
            in.node = n;
            code_.push_back(in);
        } else if (c == "With") {
            Instr in;
            in.op = Op::With;
            in.node = n;
            code_.push_back(in);
        } else if (c == "UserStatement") {
            Instr in;
            in.op = Op::User;
            in.node = n;
            code_.push_back(in);
        } else if (c == "Python") {
            Instr in;
            in.op = Op::Python;
            in.node = n;
            code_.push_back(in);
        } else if (c == "Call") {
            Instr in;
            in.op = Op::Call;
            in.node = n;
            code_.push_back(in);
        } else if (c == "Return") {
            Instr in;
            in.op = Op::Return;
            in.node = n;
            code_.push_back(in);
        } else if (c == "Jump") {
            Instr in;
            in.op = Op::Jump;
            in.node = n;
            code_.push_back(in);
        } else if (c == "Pass") {
            Instr in;
            in.op = Op::Pass;
            in.node = n;
            code_.push_back(in);
        } else if (c == "If") {
            Instr in;
            in.op = Op::If;
            in.node = n;
            in.a = (int)ifs_.size();
            code_.push_back(in);
            IfInfo info;
            std::vector<int> ends;
            const std::vector<P>* ent = pv_list(field(n, "entries"));
            if (ent) {
                for (const auto& ep : *ent) {
                    const std::vector<P>* pair = pv_list(ep.get());
                    if (!pair || pair->size() < 2) continue;
                    IfEntry ie;
                    ie.cond = pv_text(pair->at(0).get());
                    ie.start_pc = (int)code_.size();
                    info.entries.push_back(ie);
                    if (const std::vector<P>* bl = pv_list(pair->at(1).get())) emit_list(*bl);
                    ends.push_back((int)code_.size());
                    Instr j;
                    j.op = Op::Jump;  // patched jump to end_pc (node == nullptr)
                    code_.push_back(j);
                }
            }
            info.end_pc = (int)code_.size();
            for (int idx : ends) code_[(size_t)idx].a = info.end_pc;
            ifs_.push_back(std::move(info));
        } else if (c == "Menu") {
            Instr in;
            in.op = Op::Menu;
            in.node = n;
            in.a = (int)menus_.size();
            code_.push_back(in);
            MenuInfo mi;
            std::vector<int> ends;
            const std::vector<P>* items = pv_list(field(n, "items"));
            if (items) {
                for (const auto& ip : *items) {
                    const std::vector<P>* it = pv_list(ip.get());
                    if (!it || it->size() < 3) continue;
                    MenuOpt o;
                    o.caption = pv_text(it->at(0).get());
                    o.cond = pv_text(it->at(1).get());
                    o.start_pc = (int)code_.size();
                    mi.opts.push_back(o);
                    if (const std::vector<P>* bl = pv_list(it->at(2).get())) emit_list(*bl);
                    ends.push_back((int)code_.size());
                    Instr j;
                    j.op = Op::Jump;
                    code_.push_back(j);
                }
            }
            mi.end_pc = (int)code_.size();
            for (int idx : ends) code_[(size_t)idx].a = mi.end_pc;
            menus_.push_back(std::move(mi));
        } else {
            Instr in;
            in.op = Op::Unknown;
            in.node = n;
            code_.push_back(in);
            st_.skipped_unknown++;
        }
    }
}

// ===========================================================================
// Section 6: init node dispatch + condition evaluator
// ===========================================================================
void RenpyEngine::Impl::run_init_node(const PV* n) {
    if (!n || n->kind != PK::OBJ) return;
    const std::string c = cls_tail(n);
    if (c == "Python" || c == "EarlyPython") {
        exec_python(pv_text(field(n, "code")), true);
    } else if (c == "Define") {
        handle_define(n);
    } else if (c == "Default") {
        std::string vn = field_text(n, "varname");
        std::string code = trim_copy(pv_text(field(n, "code")));
        if (!vn.empty() && vars_.find(vn) == vars_.end()) {
            std::string val;
            if (literal_rhs(code, val)) vars_[vn] = val;
            else vars_[vn] = code;
        }
    } else if (c == "Image") {
        register_image(n);
    } else if (c == "Transform") {
        register_transform(n);
    } else if (c == "If") {
        const std::vector<P>* ent = pv_list(field(n, "entries"));
        if (ent) {
            for (const auto& ep : *ent) {
                const std::vector<P>* pair = pv_list(ep.get());
                if (!pair || pair->size() < 2) continue;
                if (eval_cond(pv_text(pair->at(0).get()))) {
                    if (const std::vector<P>* bl = pv_list(pair->at(1).get()))
                        for (const auto& ch : *bl) run_init_node(ch.get());
                    break;
                }
            }
        }
    } else if (c == "Init") {
        if (const std::vector<P>* bl = pv_list(field(n, "block")))
            for (const auto& ch : *bl) run_init_node(ch.get());
    }
}

bool RenpyEngine::Impl::eval_cond(const std::string& raw) {
    struct Val {
        int kind = 0;  // 0 empty, 1 number, 2 string, 3 bool
        double num = 0;
        bool b = false;
        std::string str;
    };
    auto parse_tok = [&](const std::string& tok) -> Val {
        Val v;
        std::string s = trim_copy(tok);
        if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') || (s.front() == '\'' && s.back() == '\''))) {
            v.kind = 2;
            v.str = strip_quotes(s);
            return v;
        }
        if (s == "True") {
            v.kind = 3;
            v.b = true;
            v.str = "True";
            return v;
        }
        if (s == "False") {
            v.kind = 3;
            v.b = false;
            v.str = "False";
            return v;
        }
        double d;
        if (parse_double_full(s, d)) {
            v.kind = 1;
            v.num = d;
            v.str = s;
            return v;
        }
        std::string val = get_var(s);
        if (val.empty()) {
            v.kind = 2;
            v.str = "";
            return v;
        }
        if (val == "True") {
            v.kind = 3;
            v.b = true;
            v.str = val;
            return v;
        }
        if (val == "False") {
            v.kind = 3;
            v.b = false;
            v.str = val;
            return v;
        }
        if (parse_double_full(val, d)) {
            v.kind = 1;
            v.num = d;
            v.str = val;
            return v;
        }
        v.kind = 2;
        v.str = val;
        return v;
    };
    auto equal_vals = [&](const Val& a, const Val& b) -> bool {
        auto numlike = [](const Val& v) { return v.kind == 1 || v.kind == 3; };
        if (numlike(a) && numlike(b)) {
            double x = a.kind == 3 ? (a.b ? 1.0 : 0.0) : a.num;
            double y = b.kind == 3 ? (b.b ? 1.0 : 0.0) : b.num;
            return x == y;
        }
        return a.str == b.str;
    };
    std::string s = trim_copy(raw);
    if (s.empty()) return false;
    size_t op = s.find(" or ");
    if (op != std::string::npos) return eval_cond(s.substr(0, op)) || eval_cond(s.substr(op + 4));
    op = s.find(" and ");
    if (op != std::string::npos) return eval_cond(s.substr(0, op)) && eval_cond(s.substr(op + 5));
    if (starts_with(s, "not ")) return !eval_cond(s.substr(4));
    if (s == "True") return true;
    if (s == "False") return false;
    static const char* kOps[] = {"==", "!=", ">=", "<=", ">", "<"};
    for (const char* o : kOps) {
        size_t p = s.find(o);
        if (p == std::string::npos) continue;
        size_t olen = std::strlen(o);
        if (olen == 1 && p + 1 < s.size() && s[p + 1] == '=') continue;
        if (olen == 1 && p > 0 && (s[p - 1] == '=' || s[p - 1] == '!' || s[p - 1] == '<' || s[p - 1] == '>')) continue;
        Val a = parse_tok(s.substr(0, p));
        Val b = parse_tok(s.substr(p + olen));
        auto as_num = [](const Val& v) {
            if (v.kind == 3) return v.b ? 1.0 : 0.0;
            if (v.kind == 1) return v.num;
            return std::atof(v.str.c_str());
        };
        double an = as_num(a), bn = as_num(b);
        if (std::strcmp(o, "==") == 0) return equal_vals(a, b);
        if (std::strcmp(o, "!=") == 0) return !equal_vals(a, b);
        if (std::strcmp(o, ">=") == 0) return an >= bn;
        if (std::strcmp(o, "<=") == 0) return an <= bn;
        if (std::strcmp(o, ">") == 0) return an > bn;
        if (std::strcmp(o, "<") == 0) return an < bn;
    }
    Val v = parse_tok(s);
    if (v.kind == 3) return v.b;
    if (v.kind == 1) return v.num != 0.0;
    return !v.str.empty();
}

// ===========================================================================
// Section 7: script runtime
// ===========================================================================
void RenpyEngine::Impl::resolve_say(const PV* say, bool translated, const std::string& id) {
    cur_who_var_.clear();
    cur_speaker_.clear();
    cur_text_.clear();
    cur_raw_text_.clear();
    cur_say_translated_ = translated;
    cur_say_id_ = id;
    if (!say) return;
    cur_who_var_ = field_text(say, "who");
    cur_raw_text_ = field_text(say, "what");
    // The sample's `who` is a Character() variable name (n/c/s/...). If it is
    // not a known variable, treat it as a literal speaker expression.
    if (!cur_who_var_.empty()) {
        auto it = char_names_.find(cur_who_var_);
        if (it != char_names_.end()) cur_speaker_ = tr(it->second);
        else if (cur_who_var_ == "None") cur_who_var_.clear();
        else cur_speaker_ = tr(cur_who_var_);
    }
    cur_text_ = renpy_strip_markup(cur_raw_text_);
}

void RenpyEngine::Impl::exec_user(const PV* node) {
    std::string line = trim_copy(field_text(node, "line"));
    if (line.empty()) return;
    std::istringstream iss(line);
    std::string w1, w2;
    iss >> w1;
    if (w1 == "window") {
        iss >> w2;
        if (w2 == "hide") window_visible_ = false;
        else if (w2 == "show") window_visible_ = true;
    } else if (w1 == "play" || w1 == "queue") {
        iss >> w2;
        if (w2 == "music" || w2 == "audio" || w2 == "ambient" || w2 == "ambience") {
            std::string track;
            iss >> track;
            if (!track.empty() && track.front() == '"') {
                size_t q = line.find('"');
                if (q != std::string::npos) {
                    size_t e2 = line.find('"', q + 1);
                    if (e2 != std::string::npos) track = line.substr(q + 1, e2 - q - 1);
                }
            }
            if (w1 == "play" || !bgm_playing_) {
                bgm_name_ = track;
                bgm_playing_ = true;
                st_.bgm = track;
                st_.bgm_playing = true;
                st_.bgm_plays++;
            }
        } else if (w2 == "sound" || w2 == "voice") {
            st_.sfx_plays++;
        }
    } else if (w1 == "stop") {
        iss >> w2;
        if (w2 == "music") {
            bgm_playing_ = false;
            st_.bgm_playing = false;
            st_.bgm.clear();
        }
    }
    // pause: no timed wait in the subset (the player advances immediately).
}

void RenpyEngine::Impl::end_game() {
    waiting_say_ = false;
    choice_active_ = false;
    pending_menu_ = -1;
    visible_opts_.clear();
    choice_buttons_.clear();
    call_stack_.clear();
    override_say_ = nullptr;
    cur_speaker_.clear();
    cur_text_.clear();
    cur_who_var_.clear();
    state_ = "ended";
    st_.state = "ended";
    notice_.clear();
    notice_timer_ = 0;
    log("game ended (top-level return) seen=" + std::to_string(st_.say_seen) + " pc=" + std::to_string(pc_));
}

void RenpyEngine::Impl::enter_game() {
    vars_ = init_vars_;
    static const char* kDefaults[] = {"suki_points", "clover_points"};
    for (const char* k : kDefaults)
        if (vars_.find(k) == vars_.end()) vars_[k] = "0";
    static const char* kOff[] = {"suki_end", "clover_end", "stopped"};
    for (const char* k : kOff)
        if (vars_.find(k) == vars_.end()) vars_[k] = "off";
    master_.clear();
    call_stack_.clear();
    override_say_ = nullptr;
    waiting_say_ = false;
    choice_active_ = false;
    pending_menu_ = -1;
    visible_opts_.clear();
    choice_buttons_.clear();
    window_visible_ = true;
    ui_hidden_ = false;
    notice_.clear();
    notice_timer_ = 0;
    cur_speaker_.clear();
    cur_text_.clear();
    cur_who_var_.clear();
    cur_say_id_.clear();
    bgm_playing_ = false;
    bgm_name_.clear();
    st_.bgm.clear();
    st_.bgm_playing = false;
    st_.pc = 0;
    st_.last_label = "start";
    auto it = labels_.find("start");
    state_ = "game";
    st_.state = "game";
    log("enter_game: language=" + lang_ + " vars=" + std::to_string(vars_.size()));
    if (it == labels_.end()) {
        log("label 'start' not found in compiled program");
        end_game();
        return;
    }
    pc_ = it->second;
    run_until_pause();
}

void RenpyEngine::Impl::build_choice_list() {
    visible_opts_.clear();
    if (pending_menu_ < 0 || pending_menu_ >= (int)menus_.size()) return;
    const MenuInfo& mi = menus_[(size_t)pending_menu_];
    for (int i = 0; i < (int)mi.opts.size(); ++i)
        if (eval_cond(mi.opts[i].cond)) visible_opts_.push_back(i);
}

void RenpyEngine::Impl::compute_choice_buttons() {
    choice_buttons_.clear();
    if (!choice_active_ || pending_menu_ < 0 || pending_menu_ >= (int)menus_.size()) return;
    const MenuInfo& mi = menus_[(size_t)pending_menu_];
    int bw = (int)gui_num("choice_button_width", 700);
    int gap = (int)gui_num("choice_spacing", 22);
    int bh = 36;
    int n = (int)visible_opts_.size();
    if (n <= 0) return;
    int total = n * bh + (n - 1) * gap;
    int y = (gh() - total) / 2;
    int x = (gw() - bw) / 2;
    for (int i = 0; i < n; ++i) {
        const MenuOpt& o = mi.opts[(size_t)visible_opts_[(size_t)i]];
        RenpyChoice c;
        c.index = i;
        c.text = tr(o.caption);
        c.x = x;
        c.y = y;
        c.w = bw;
        c.h = bh;
        choice_buttons_.push_back(c);
        y += bh + gap;
    }
}

void RenpyEngine::Impl::selection_apply(int vis_index) {
    if (pending_menu_ < 0 || vis_index < 0 || vis_index >= (int)visible_opts_.size()) return;
    int opt_index = visible_opts_[(size_t)vis_index];
    const MenuInfo& mi = menus_[(size_t)pending_menu_];
    st_.choices_made++;
    log("choice[" + std::to_string(vis_index) + "]: " + tr(mi.opts[(size_t)opt_index].caption));
    choice_active_ = false;
    pending_menu_ = -1;
    visible_opts_.clear();
    choice_buttons_.clear();
    pc_ = mi.opts[(size_t)opt_index].start_pc;
    run_until_pause();
}

void RenpyEngine::Impl::run_until_pause() {
    int guard = 0;
    while (true) {
        if (++guard > 4000000) {
            log("run_until_pause guard hit");
            waiting_say_ = false;
            return;
        }
        if (pc_ < 0 || pc_ >= (int)code_.size()) {
            end_game();
            return;
        }
        const Instr in = code_[(size_t)pc_];
        st_.pc = pc_;
        switch (in.op) {
            case Op::Nop:
            case Op::Pass:
                ++pc_;
                break;
            case Op::TranslateMark: {
                std::string id = field_text(in.node, "identifier");
                cur_say_id_ = id;
                override_say_ = nullptr;
                if (lang_ == "chinese") {
                    auto it = zh_says_.find(id);
                    if (it != zh_says_.end()) override_say_ = it->second;
                }
                ++pc_;
                break;
            }
            case Op::EndTranslateMark:
                override_say_ = nullptr;
                cur_say_id_.clear();
                ++pc_;
                break;
            case Op::Say: {
                const PV* sy = override_say_ ? override_say_ : in.node;
                bool translated = override_say_ != nullptr;
                std::string id = cur_say_id_;
                resolve_say(sy, translated, id);
                st_.say_seen++;
                RenpyDialogueLine dl;
                dl.id = id;
                dl.who_var = cur_who_var_;
                dl.speaker = cur_speaker_;
                dl.text = cur_text_;
                dl.raw_text = cur_raw_text_;
                dl.translated = translated;
                dl.line = (int)pv_int(field(in.node, "linenumber"));
                dialogue_log_.push_back(dl);
                waiting_say_ = true;
                ++pc_;
                if (dialogue_log_.size() <= 40 || translated != cur_say_translated_) {
                    // (nothing: keep log compact)
                }
                return;
            }
            case Op::Scene: {
                ImgSpec sp = parse_imgspec(in.node);
                scene_clear_and_show(sp);
                st_.scene_cmds++;
                ++pc_;
                break;
            }
            case Op::Show: {
                ImgSpec sp = parse_imgspec(in.node);
                if (sp.valid) add_layer_item(sp);
                st_.show_cmds++;
                ++pc_;
                break;
            }
            case Op::Hide: {
                ImgSpec sp = parse_imgspec(in.node);
                hide_item(sp);
                st_.hide_cmds++;
                ++pc_;
                break;
            }
            case Op::With:
                st_.with_cmds++;
                ++pc_;
                break;
            case Op::User:
                exec_user(in.node);
                st_.user_cmds++;
                ++pc_;
                break;
            case Op::Python:
                exec_python(pv_text(field(in.node, "code")), false);
                st_.python_cmds++;
                ++pc_;
                break;
            case Op::Call: {
                st_.call_cmds++;
                bool is_expr = field_bool(in.node, "expression");
                std::string target = field_text(in.node, "label");
                auto it = labels_.find(target);
                if (is_expr || it == labels_.end()) {
                    log("call: unresolved label '" + target + "' at pc " + std::to_string(pc_));
                    ++pc_;
                    break;
                }
                call_stack_.push_back(pc_ + 1);
                pc_ = it->second;
                st_.last_label = target;
                break;
            }
            case Op::Return: {
                st_.return_cmds++;
                if (call_stack_.empty()) {
                    end_game();
                    return;
                }
                pc_ = call_stack_.back();
                call_stack_.pop_back();
                break;
            }
            case Op::Jump: {
                st_.jump_cmds++;
                int target_pc = -1;
                if (!in.node) {
                    target_pc = in.a;
                } else {
                    bool is_expr = field_bool(in.node, "expression");
                    std::string target = field_text(in.node, "target");
                    if (!is_expr) {
                        auto it = labels_.find(target);
                        if (it != labels_.end()) {
                            target_pc = it->second;
                            st_.last_label = target;
                        }
                    }
                }
                pc_ = (target_pc >= 0) ? target_pc : pc_ + 1;
                break;
            }
            case Op::If: {
                st_.if_cmds++;
                const IfInfo& ii = ifs_[(size_t)in.a];
                int next = ii.end_pc;
                for (const auto& ie : ii.entries) {
                    if (eval_cond(ie.cond)) {
                        next = ie.start_pc;
                        break;
                    }
                }
                pc_ = next;
                break;
            }
            case Op::Menu: {
                st_.menu_cmds++;
                pending_menu_ = in.a;
                build_choice_list();
                const MenuInfo& mi = menus_[(size_t)in.a];
                if (visible_opts_.empty()) {
                    pending_menu_ = -1;
                    pc_ = mi.end_pc;
                    break;
                }
                choice_active_ = true;
                choice_hover_ = 0;
                compute_choice_buttons();
                return;
            }
            default:
                st_.skipped_unknown++;
                ++pc_;
                break;
        }
    }
}

// ===========================================================================
// Section 8: software rendering
// ===========================================================================
void RenpyEngine::Impl::draw_text_line(const std::string& s, int x, int y, int size, uint8_t r, uint8_t g, uint8_t b,
                                       uint8_t a, bool shadow) {
    if (!e_->glyph_ || s.empty() || size <= 0) return;
    SoftTextStyle style;
    style.size = size;
    style.r = r;
    style.g = g;
    style.b = b;
    style.a = a;
    style.shadow = shadow;
    style.spacing = (size >= 28) ? 2 : 3;  // GDI glyphs are slightly wider than size/2
    style.line_height = size + size / 4 + 2;
    soft_draw_text(surface_, e_->glyph_, s, x, y, 0, style, 1);
}
void RenpyEngine::Impl::draw_centered(const std::string& s, int cx, int y, int size, uint8_t r, uint8_t g, uint8_t b,
                                      bool shadow) {
    int w = soft_text_width(s, size);
    draw_text_line(s, cx - w / 2, y, size, r, g, b, 255, shadow);
}
void RenpyEngine::Impl::draw_notice() {
    if (notice_.empty() || notice_timer_ <= 0) return;
    int ts = 20;
    int tw = soft_text_width(notice_, ts);
    int x = (gw() - tw) / 2;
    int y = gh() - 108;
    surface_.fill_rect(x - 18, y - 8, tw + 36, ts + 22, 0x10, 0x18, 0x30, 215);
    surface_.fill_rect(x - 18, y - 8, tw + 36, 1, 0x88, 0xaa, 0xff, 220);
    draw_text_line(notice_, x, y, ts, 0xee, 0xee, 0xee, 255, true);
}

void RenpyEngine::Impl::compute_title_buttons() {
    buttons_.clear();
    struct Def {
        const char* action;
        const char* label;
    };
    static const Def defs[] = {{"start", "Start"},     {"gallery", "Gallery"}, {"load", "Load"},
                               {"preferences", "Preferences"}, {"about", "About"}, {"help", "Help"},
                               {"quit", "Quit"}};
    int nav_x = (int)gui_num("navigation_xpos", 40);
    int gap = (int)gui_num("navigation_spacing", 12);
    const int n = 7;
    int bh = 34, bw = 150;
    int total = n * bh + (n - 1) * gap;
    int y = (gh() - total) / 2;
    for (int i = 0; i < n; ++i) {
        RenpyButton b;
        b.action = defs[i].action;
        b.label = tr(defs[i].label);
        b.x = nav_x;
        b.y = y;
        b.w = bw;
        b.h = bh;
        buttons_.push_back(b);
        y += bh + gap;
    }
    RenpyButton lb;
    lb.action = "language";
    lb.label = (lang_ == "chinese") ? "English" : "中文";
    lb.x = gw() - 190;
    lb.y = gh() - 44;
    lb.w = 170;
    lb.h = 32;
    buttons_.push_back(lb);
}

int RenpyEngine::Impl::hit_button(int x, int y) const {
    for (int i = 0; i < (int)buttons_.size(); ++i) {
        const RenpyButton& b = buttons_[(size_t)i];
        if (x >= b.x && x < b.x + b.w && y >= b.y && y < b.y + b.h) return i;
    }
    return -1;
}
int RenpyEngine::Impl::hit_choice(int x, int y) const {
    for (int i = 0; i < (int)choice_buttons_.size(); ++i) {
        const RenpyChoice& c = choice_buttons_[(size_t)i];
        if (x >= c.x && x < c.x + c.w && y >= c.y && y < c.y + c.h) return i;
    }
    return -1;
}
void RenpyEngine::Impl::activate_button(int idx) {
    if (idx < 0 || idx >= (int)buttons_.size()) return;
    const RenpyButton b = buttons_[(size_t)idx];
    if (b.action == "start") {
        enter_game();
    } else if (b.action == "language") {
        toggle_lang();
        buttons_.clear();
        compute_title_buttons();
    } else if (b.action == "quit") {
        exited_ = true;
        state_ = "ended";
        st_.state = "ended";
        log("quit clicked");
    } else {
        notice_ = b.label + (lang_ == "chinese" ? "：本轮子集未实现（仅标题导航示意）"
                                                : ": not implemented in this subset (title navigation only)");
        notice_timer_ = 180;
        log("unimplemented title action: " + b.action);
    }
}

void RenpyEngine::Impl::render_splash() {
    surface_.clear(10, 10, 16, 255);
    auto it = image_defs_.find("splash");
    if (it != image_defs_.end() && it->second.kind == ImageDef::File) {
        const Image* img = get_image(it->second.path);
        if (img) {
            if (img->width == gw() && img->height == gh()) surface_.blit_bgra(*img, 0, 0, 255);
            else surface_.blit_bgra_scaled(*img, 0, 0, gw(), gh(), 255);
            st_.bg_draws++;
        }
    }
}

void RenpyEngine::Impl::render_title() {
    if (buttons_.empty()) compute_title_buttons();
    surface_.clear(12, 12, 20, 255);
    // The real main menu uses gui.main_menu_background -> image mm_bg ->
    // Movie(play="gui/mm_bg.mpg"); MPEG playback is not implemented, so the
    // shipped title art image mm_logo (gui/logo4.png, 1280x720) is used as a
    // static fallback background; gui/overlay/main_menu.png (particle panel
    // on the left) is then drawn on top, as in the original screen.
    bool drew_bg = false;
    auto show_bg = [&](const char* key) -> bool {
        auto it = image_defs_.find(key);
        if (it == image_defs_.end() || it->second.kind != ImageDef::File) return false;
        const Image* bg = get_image(it->second.path);
        if (!bg) return false;
        if (bg->width == gw() && bg->height == gh()) surface_.blit_bgra(*bg, 0, 0, 255);
        else surface_.blit_bgra_scaled(*bg, 0, 0, gw(), gh(), 255);
        st_.bg_draws++;
        return true;
    };
    if (!drew_bg) drew_bg = show_bg("mm_logo");
    if (!drew_bg) drew_bg = show_bg("mm_logo1");
    if (!drew_bg) drew_bg = show_bg("splash");
    if (const Image* ov = get_image("gui/overlay/main_menu.png")) surface_.blit_bgra(*ov, 0, 0, 255);
    int hover = hit_button(pointer_x_, pointer_y_);
    if (hover < 0) hover = title_key_hover_;
    uint8_t ir = 0xee, ig = 0xee, ib = 0xee, ia = 255;
    uint8_t hr = 0xff, hg = 0xff, hb = 0xff, ha = 255;
    parse_color(gui_str("navigation_button_text_idle_color", "#eee"), ir, ig, ib, ia, 0xee, 0xee, 0xee);
    parse_color(gui_str("navigation_button_text_hover_color", "#fff"), hr, hg, hb, ha, 0xff, 0xff, 0xff);
    int ts = (int)gui_num("navigation_button_text_size", 18);
    for (int i = 0; i < (int)buttons_.size(); ++i) {
        const RenpyButton& b = buttons_[(size_t)i];
        bool is_lang = (b.action == "language");
        bool hov = (i == hover);
        if (!is_lang) {
            const char* bgp = hov ? "gui/button/nav_hover_background.png" : "gui/button/nav_idle_background.png";
            if (const Image* bi = get_image(bgp)) surface_.blit_bgra_scaled(*bi, b.x, b.y, b.w, b.h, 255);
            else {
                surface_.fill_rect(b.x, b.y, b.w, b.h, hov ? 0x30 : 0x18, hov ? 0x48 : 0x20, hov ? 0x70 : 0x38, 180);
                surface_.fill_rect(b.x, b.y, b.w, 1, 0x88, 0xaa, 0xff, hov ? 230 : 140);
            }
        } else {
            surface_.fill_rect(b.x, b.y, b.w, b.h, 0x10, 0x18, 0x30, 210);
            surface_.fill_rect(b.x, b.y, b.w, 1, hov ? 0xaa : 0x66, hov ? 0xcc : 0x88, 0xff, 220);
        }
        int tw = soft_text_width(b.label, ts);
        draw_text_line(b.label, b.x + (b.w - tw) / 2, b.y + (b.h - ts) / 2 - 1, ts, hov ? hr : ir, hov ? hg : ig,
                       hov ? hb : ib, 255, true);
        st_.buttons_drawn++;
    }
    // config.name / config.version (main_menu screen bottom text).
    draw_text_line(config_name_ + "  v" + config_version_, 22, gh() - 38, 16, 0xcc, 0xcc, 0xdd, 190, true);
    if (!notice_.empty() && notice_timer_ > 0) draw_notice();
    st_.title_draws++;
}

void RenpyEngine::Impl::render_item(const LayerItem& li) {
    auto it = image_defs_.find(li.img_key);
    if (it == image_defs_.end()) return;
    const ImageDef& d = it->second;
    auto place = [&](int iw, int ih, int& x, int& y) {
        x = (int)std::lround(li.tr.xalign * gw() - li.tr.xalign * iw + li.tr.xoffset);
        y = (int)std::lround(li.tr.yalign * gh() - li.tr.yalign * ih + li.tr.yoffset);
    };
    if (d.kind == ImageDef::File) {
        if (d.path.empty()) return;
        const Image* img = get_image(d.path);
        if (!img) return;
        int x, y;
        place(img->width, img->height, x, y);
        surface_.blit_bgra(*img, x, y, 255);
        if (li.is_bg) st_.bg_draws++;
        else if (li.is_cg) st_.cg_draws++;
        else st_.sprite_draws++;
    } else if (d.kind == ImageDef::Sprite) {
        int cx, cy;
        place(d.canvas_w, d.canvas_h, cx, cy);
        bool any = false;
        for (const auto& part : d.parts) {
            std::string path;
            if (!expand_part(part, path)) continue;
            const Image* img = get_image(path);
            if (!img) continue;
            surface_.blit_bgra(*img, cx, cy, 255);
            any = true;
        }
        if (any) st_.sprite_draws++;
    }
}

void RenpyEngine::Impl::render_game() {
    surface_.clear(0, 0, 0, 255);
    for (size_t i = 0; i < master_.size(); ++i) render_item(master_[i]);
    if (choice_active_) {
        compute_choice_buttons();
        int hover = hit_choice(pointer_x_, pointer_y_);
        if (hover < 0) hover = choice_hover_;
        uint8_t cr = 0xdd, cg = 0xdd, cb = 0xdd, ca = 255;
        uint8_t hr = 0xf7, hg = 0xdd, hb = 0xdd, ha = 255;
        parse_color(gui_str("choice_button_text_idle_color", "#ddd"), cr, cg, cb, ca, 0xdd, 0xda, 0xdd);
        parse_color(gui_str("choice_button_text_hover_color", "#f7dddd"), hr, hg, hb, ha, 0xf7, 0xdd, 0xdd);
        int ts = (int)gui_num("choice_button_text_size", gui_num("text_size", 21));
        for (int i = 0; i < (int)choice_buttons_.size(); ++i) {
            const RenpyChoice& c = choice_buttons_[(size_t)i];
            bool hov = (i == hover);
            const char* bgp = hov ? "gui/button/choice_hover_background.png" : "gui/button/choice_idle_background.png";
            if (const Image* bi = get_image(bgp)) surface_.blit_bgra_scaled(*bi, c.x, c.y, c.w, c.h, 255);
            else {
                surface_.fill_rect(c.x, c.y, c.w, c.h, hov ? 0x34 : 0x1c, hov ? 0x40 : 0x24, hov ? 0x70 : 0x44, 225);
                surface_.fill_rect(c.x, c.y, c.w, 1, 0x88, 0xaa, 0xff, 210);
            }
            std::string txt = renpy_strip_markup(c.text);
            int tw = soft_text_width(txt, ts);
            draw_text_line(txt, c.x + (c.w - tw) / 2, c.y + (c.h - ts) / 2 - 1, ts, hov ? hr : cr, hov ? hg : cg,
                           hov ? hb : cb, 255, true);
            st_.buttons_drawn++;
        }
        st_.choice_draws++;
    } else if (waiting_say_ && window_visible_ && !ui_hidden_) {
        int tbh = (int)gui_num("textbox_height", 185);
        double tby = gui_num("textbox_yalign", 1.0);
        int y0 = (int)std::lround(tby * gh() - tbh);
        if (const Image* tb = get_image("gui/textbox.png")) surface_.blit_bgra(*tb, 0, y0, 255);
        else surface_.fill_rect(0, y0, gw(), tbh, 0x10, 0x18, 0x2c, 220);
        st_.textbox_draws++;
        if (!cur_speaker_.empty()) {
            int ns = (int)gui_num("name_text_size", 26);
            int nx = (int)gui_num("name_xpos", 240) + 6;
            int ny = y0 + (int)gui_num("name_ypos", 0) + 2;
            uint8_t r = 0xdd, g = 0xdd, b = 0xdd, a = 255;
            auto cit = char_colors_.find(cur_who_var_);
            if (cit != char_colors_.end()) parse_color(cit->second, r, g, b, a, 0xdd, 0xdd, 0xdd);
            else parse_color(gui_str("idle_color", "#ddd"), r, g, b, a, 0xdd, 0xdd, 0xdd);
            draw_text_line(cur_speaker_, nx, ny, ns, r, g, b, 255, true);
        }
        if (!cur_text_.empty() && e_->glyph_) {
            int ts = (int)gui_num("text_size", 21);
            int tx = (int)gui_num("text_xpos", 268);
            int ty = y0 + (int)gui_num("text_ypos", 50);
            int tw = (int)gui_num("text_width", 744);
            uint8_t r = 0xee, g = 0xee, b = 0xee, a = 255;
            parse_color(gui_str("text_color", "#eee"), r, g, b, a, 0xee, 0xee, 0xee);
            SoftTextStyle style;
            style.size = ts;
            style.r = r;
            style.g = g;
            style.b = b;
            style.a = 255;
            style.line_height = ts + ts / 4 + 2;
            style.shadow = false;
            {
                // ASCII glyphs from GDI are wider than size/2; CJK glyphs are
                // exactly size wide. Scale the extra letter spacing accordingly.
                int ascii = 0, non_ascii = 0;
                for (uint32_t cp : utf8_codepoints(cur_text_)) {
                    if (cp == '\n' || cp == '\r') continue;
                    if (cp < 0x80) ++ascii;
                    else ++non_ascii;
                }
                style.spacing = (ascii >= non_ascii) ? 3 : 0;
            }
            int lines = soft_draw_text(surface_, e_->glyph_, cur_text_, tx, ty, tw, style, 4);
            st_.text_lines_drawn += lines;
        }
    }
    if (!notice_.empty() && notice_timer_ > 0) draw_notice();
}

void RenpyEngine::Impl::render_ended() {
    surface_.clear(0, 0, 0, 255);
    for (size_t i = 0; i < master_.size(); ++i) render_item(master_[i]);
    const char* msg = (lang_ == "chinese") ? "— 完 —" : "— The End —";
    draw_centered(msg, gw() / 2, gh() / 2 - 14, 28, 0xee, 0xee, 0xee, true);
}

bool RenpyEngine::Impl::do_step(Frame& frame, AudioChunk& audio) {
    audio = AudioChunk{};
    if (state_ == "init") return false;
    frame_no_++;
    if (notice_timer_ > 0) {
        --notice_timer_;
        if (notice_timer_ == 0) notice_.clear();
    }
    if (state_ == "splash" && frame_no_ >= e_->splash_frames_) {
        state_ = "title";
        buttons_.clear();
    }
    if (e_->auto_click_ && state_ == "game" && waiting_say_) {
        waiting_say_ = false;
        cur_speaker_.clear();
        cur_text_.clear();
        cur_who_var_.clear();
        run_until_pause();
    }
    if (state_ == "splash") render_splash();
    else if (state_ == "title") render_title();
    else if (state_ == "game") render_game();
    else if (state_ == "ended") render_ended();
    surface_.to_frame(frame);
    st_.state = state_;
    st_.frames = frame_no_;
    return true;
}

void RenpyEngine::Impl::handle_input(int key, bool down) {
    if (!down) return;
    if (state_ == "splash") {
        state_ = "title";
        buttons_.clear();
        return;
    }
    if (state_ == "title") {
        if (buttons_.empty()) compute_title_buttons();
        if (key == 0) {
            int hi = hit_button(pointer_x_, pointer_y_);
            if (hi < 0) hi = title_key_hover_;
            activate_button(hi);
        } else if (key == 2) {
            int n = (int)buttons_.size();
            if (n > 0) title_key_hover_ = (title_key_hover_ + n - 1) % n;
        } else if (key == 3) {
            int n = (int)buttons_.size();
            if (n > 0) title_key_hover_ = (title_key_hover_ + 1) % n;
        } else if (key == 9) {
            toggle_lang();
            buttons_.clear();
            compute_title_buttons();
        }
        return;
    }
    if (state_ == "game") {
        if (choice_active_) {
            int n = (int)visible_opts_.size();
            if (key == 0) {
                int hi = hit_choice(pointer_x_, pointer_y_);
                if (hi < 0) hi = choice_hover_;
                if (hi >= 0 && hi < n) selection_apply(hi);
            } else if (key == 2) {
                if (n > 0) choice_hover_ = (choice_hover_ + n - 1) % n;
            } else if (key == 3) {
                if (n > 0) choice_hover_ = (choice_hover_ + 1) % n;
            }
        } else if (waiting_say_) {
            if (key == 0) {
                waiting_say_ = false;
                cur_speaker_.clear();
                cur_text_.clear();
                cur_who_var_.clear();
                run_until_pause();
            } else if (key == 1) {
                ui_hidden_ = !ui_hidden_;
            }
        }
        return;
    }
    if (state_ == "ended") {
        if (key == 0) {
            master_.clear();
            cur_speaker_.clear();
            cur_text_.clear();
            state_ = "title";
            buttons_.clear();
            compute_title_buttons();
        }
    }
}

// ===========================================================================
// Section 9: Impl startup
// ===========================================================================
bool RenpyEngine::Impl::startup(RenpyEngine* owner, const GameSource& src, std::string* err) {
    e_ = owner;
    src_ = src;
    root_ = src.root;
    lang_ = owner->language_.empty() ? "english" : owner->language_;
    if (lang_ != "chinese" && lang_ != "english") {
        log("unknown language '" + lang_ + "', falling back to english");
        lang_ = "english";
    }
    st_.language = lang_;
    if (root_.empty()) {
        if (err) *err = "renpy: empty game root";
        return false;
    }
    // ---- game_config (R7-01 consumer wiring) --------------------------------
    // json explicit fields > env (VGEMU_TEXT_ENCODING / VGEMU_FONT_FILE) > auto.
    // Invalid json is a hard error per the game_config contract.
    if (!load_vgemu_config(root_, cfg_, nullptr)) {
        if (err) *err = "vgemu_config: " + cfg_.error;
        log("vgemu_config error: " + cfg_.error);
        return false;
    }
    st_.config_consumed = true;
    st_.config_present = cfg_.present;
    for (const auto& n : cfg_.notes) {
        log("[vgemu_config] " + n);
        st_.config_notes.push_back(n);
    }
    if (cfg_.text.has_encoding) {
        st_.config_encoding = cfg_.text.encoding_name;
        log("[vgemu_config] text.encoding=" + cfg_.text.encoding_name +
            " recorded; Ren'Py dialogue text is already native unicode so no re-decode is applied");
    }
    if (cfg_.text.has_font_file) {
        std::string fp, ferr;
        if (game_config_resolve_font(cfg_, root_, fp, &ferr)) {
            font_override_path_ = fp;
            st_.config_font = fp;
            log("[vgemu_config] font override resolved: " + fp);
        } else {
            log("[vgemu_config] font ignored: " + ferr);
        }
    }
    // ---- load data ----------------------------------------------------------
    std::string le;
    if (!load_archives(&le)) {
        if (err) *err = le;
        return false;
    }
    if (!load_scripts(&le)) {
        if (err) *err = le.empty() ? std::string("renpy: no rpyc script loaded") : le;
        return false;
    }
    run_init();
    for (const PV* top : top_lists_) {
        if (top && (top->kind == PK::LIST || top->kind == PK::TUPLE)) emit_list(top->arr);
    }
    st_.instructions = (int)code_.size();
    st_.labels = (int)labels_.size();
    st_.title_text = config_name_;
    log("compiled: instructions=" + std::to_string(st_.instructions) + " labels=" + std::to_string(st_.labels) +
        " say_total=" + std::to_string(st_.say_total) + " menus=" + std::to_string(menus_.size()) +
        " ifs=" + std::to_string(ifs_.size()) + " chantrans_main=" + std::to_string(st_.chantrans_total_main));
    if (code_.empty() || labels_.find("start") == labels_.end()) {
        if (err) *err = "renpy: no executable script found (label 'start' missing)";
        return false;
    }
    surface_.reset(screen_w_, screen_h_);
    surface_.clear(0, 0, 0, 255);
    if (owner->skip_splash_ || image_defs_.find("splash") == image_defs_.end()) {
        state_ = "title";
        buttons_.clear();
        compute_title_buttons();
    } else {
        state_ = "splash";
    }
    st_.state = state_;
    return true;
}

// ===========================================================================
// Section 10: public RenpyEngine surface
// ===========================================================================
RenpyEngine::RenpyEngine() = default;
RenpyEngine::~RenpyEngine() = default;

int RenpyEngine::probe(const GameSource& src) const {
    if (src.root.empty()) return 0;
    std::string root = src.root;
    std::vector<DirEntry> ents;
    bool has_game = false, has_renpy = false, has_exe = false, has_launcher = false;
    if (list_dir_utf8(root, ents)) {
        for (const auto& de : ents) {
            std::string low = lower_copy(de.name);
            if (de.is_dir && low == "game") has_game = true;
            if (de.is_dir && low == "renpy") has_renpy = true;
            if (!de.is_dir && ends_with(low, ".exe")) has_exe = true;
            if (!de.is_dir && ends_with(low, ".py")) has_launcher = true;
        }
    }
    if (!has_game) return 0;
    int score = 0;
    if (has_renpy) score += 35;
    std::vector<DirEntry> gents;
    int rpa = 0, rpyc = 0, rpy = 0, rpa_magic = 0, rpa_3 = 0, rpa_2 = 0;
    if (list_dir_utf8(root + "/game", gents)) {
        for (const auto& de : gents) {
            if (de.is_dir) continue;
            std::string low = lower_copy(de.name);
            if (ends_with(low, ".rpa")) {
                rpa++;
                std::FILE* f = open_file_utf8(root + "/game/" + de.name, "rb");
                if (f) {
                    char hdr[16] = {0};
                    size_t n = std::fread(hdr, 1, 8, f);
                    std::fclose(f);
                    if (n == 8 && (std::memcmp(hdr, "RPA-3.0 ", 8) == 0)) {
                        rpa_magic++;
                        rpa_3++;
                    } else if (n == 8 && (std::memcmp(hdr, "RPA-2.0 ", 8) == 0)) {
                        rpa_magic++;
                        rpa_2++;
                    }
                }
            }
            if (ends_with(low, ".rpyc")) rpyc++;
            if (ends_with(low, ".rpy")) rpy++;
        }
    }
    if (rpa > 0) score += 40;
    if (rpa_magic > 0) score += 10;
    if (rpa >= 2 || rpyc > 0 || rpy > 0) score += 5;
    if (has_exe || has_launcher) score += 10;
    if (rpyc > 0 || rpy > 0) score += 3;
    (void)rpa_3;
    (void)rpa_2;
    return std::min(score, 100);
}

bool RenpyEngine::start(const GameSource& src, std::string* err) {
    impl_.reset();
    err_.clear();
    auto im = std::unique_ptr<Impl>(new Impl());
    im->e_ = this;
    impl_ = std::move(im);
    std::string e;
    if (!impl_->startup(this, src, &e)) {
        err_ = e;
        if (err) *err = e;
        return false;
    }
    return true;
}

bool RenpyEngine::step(Frame& frame, AudioChunk& audio) {
    if (!impl_) return false;
    return impl_->do_step(frame, audio);
}

void RenpyEngine::input(int key, bool down) {
    if (impl_) impl_->handle_input(key, down);
}

void RenpyEngine::set_pointer(int x, int y) {
    if (!impl_) return;
    impl_->pointer_x_ = x;
    impl_->pointer_y_ = y;
}

const RenpyStats& RenpyEngine::stats() const {
    static const RenpyStats kEmpty;
    return impl_ ? impl_->st_ : kEmpty;
}
const std::string& RenpyEngine::state() const {
    static const std::string kInit = "init";
    return impl_ ? impl_->state_ : kInit;
}
bool RenpyEngine::waiting_say() const { return impl_ && impl_->waiting_say_; }
bool RenpyEngine::choice_active() const { return impl_ && impl_->choice_active_; }
bool RenpyEngine::exited() const { return impl_ && impl_->exited_; }
const std::string& RenpyEngine::current_speaker() const {
    static const std::string kEmpty;
    return impl_ ? impl_->cur_speaker_ : kEmpty;
}
const std::string& RenpyEngine::current_text() const {
    static const std::string kEmpty;
    return impl_ ? impl_->cur_text_ : kEmpty;
}
const std::vector<RenpyDialogueLine>& RenpyEngine::dialogue_log() const {
    static const std::vector<RenpyDialogueLine> kEmpty;
    return impl_ ? impl_->dialogue_log_ : kEmpty;
}
const std::vector<RenpyButton>& RenpyEngine::buttons() const {
    static const std::vector<RenpyButton> kEmpty;
    return impl_ ? impl_->buttons_ : kEmpty;
}
const std::vector<RenpyChoice>& RenpyEngine::choices() const {
    static const std::vector<RenpyChoice> kEmpty;
    return impl_ ? impl_->choice_buttons_ : kEmpty;
}
const std::string& RenpyEngine::log_text() const {
    static const std::string kEmpty;
    return impl_ ? impl_->log_ : kEmpty;
}
const std::string& RenpyEngine::font_override_path() const {
    static const std::string kEmpty;
    return impl_ ? impl_->font_override_path_ : kEmpty;
}
const std::string& RenpyEngine::title_text() const {
    static const std::string kEmpty;
    return impl_ ? impl_->st_.title_text : kEmpty;
}

bool RenpyEngine::click_button(const std::string& action) {
    if (!impl_) return false;
    if (impl_->state_ == "title" && impl_->buttons_.empty()) impl_->compute_title_buttons();
    for (const auto& b : impl_->buttons_) {
        if (b.action != action) continue;
        impl_->pointer_x_ = b.x + b.w / 2;
        impl_->pointer_y_ = b.y + b.h / 2;
        impl_->handle_input(0, true);
        impl_->handle_input(0, false);
        return true;
    }
    return false;
}

bool RenpyEngine::choose(int index) {
    if (!impl_ || !impl_->choice_active_) return false;
    impl_->compute_choice_buttons();
    if (index < 0 || index >= (int)impl_->choice_buttons_.size()) return false;
    const RenpyChoice c = impl_->choice_buttons_[(size_t)index];
    impl_->pointer_x_ = c.x + c.w / 2;
    impl_->pointer_y_ = c.y + c.h / 2;
    impl_->handle_input(0, true);
    impl_->handle_input(0, false);
    return true;
}

void RenpyEngine::confirm() {
    if (!impl_) return;
    impl_->handle_input(0, true);
    impl_->handle_input(0, false);
}

void RenpyEngine::toggle_language() {
    if (!impl_) return;
    impl_->toggle_lang();
    impl_->buttons_.clear();
    if (impl_->state_ == "title") impl_->compute_title_buttons();
}

bool RenpyEngine::read_resource(const std::string& rel, std::vector<uint8_t>& out) const {
    if (!impl_) return false;
    return impl_->read_resource(rel, out);
}

REGISTER_ENGINE(RenpyEngine, "renpy", "Ren'Py");

}  // namespace vgemu
