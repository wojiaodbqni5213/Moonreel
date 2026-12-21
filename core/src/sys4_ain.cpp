// VGEmu core — System4 AIN (AI2 bytecode) container decode + parser + text helpers
#include <algorithm>
#include <cstdio>
#include <cstring>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "../third_party/miniz.h"
#include "vgemu/fsutil.h"
#include "vgemu/sys4_internal.h"
#include "vgemu/zip.h"

namespace vgemu {
namespace sys4 {

bool sys4_zlib_inflate_impl(const uint8_t* src, size_t n, std::vector<uint8_t>& out, size_t hint) {
    out.clear();
    if (hint) out.reserve(hint);
    mz_stream s{};
    s.next_in = src;
    s.avail_in = (unsigned int)n;
    if (mz_inflateInit(&s) != MZ_OK) return false;
    uint8_t tmp[65536];
    int rc = MZ_OK;
    for (;;) {
        s.next_out = tmp;
        s.avail_out = sizeof(tmp);
        rc = mz_inflate(&s, MZ_NO_FLUSH);
        size_t got = sizeof(tmp) - s.avail_out;
        if (got) out.insert(out.end(), tmp, tmp + got);
        if (rc == MZ_STREAM_END) break;
        if (rc != MZ_OK) {
            mz_inflateEnd(&s);
            return false;
        }
        if (s.avail_in == 0 && got == 0 && rc == MZ_BUF_ERROR) {
            mz_inflateEnd(&s);
            return false;
        }
    }
    mz_inflateEnd(&s);
    return true;
}

// ------------------------------------------------------------ MT19937 decrypt
namespace {
struct Mt19937 {
    uint32_t st[624];
    int idx = 624;
    explicit Mt19937(uint32_t seed) {
        st[0] = seed;
        for (int i = 1; i < 624; i++) st[i] = (uint32_t)(69069u * st[i - 1]);
    }
    void twist() {
        const uint32_t MA = 0x9908b0dfu;
        for (int k = 0; k < 624 - 397; k++) {
            uint32_t y = (st[k] & 0x80000000u) | (st[k + 1] & 0x7fffffffu);
            st[k] = st[k + 397] ^ (y >> 1) ^ ((y & 1) ? MA : 0);
        }
        for (int k = 624 - 397; k < 623; k++) {
            uint32_t y = (st[k] & 0x80000000u) | (st[k + 1] & 0x7fffffffu);
            st[k] = st[k + (397 - 624)] ^ (y >> 1) ^ ((y & 1) ? MA : 0);
        }
        uint32_t y = (st[623] & 0x80000000u) | (st[0] & 0x7fffffffu);
        st[623] = st[396] ^ (y >> 1) ^ ((y & 1) ? MA : 0);
        idx = 0;
    }
    uint32_t next() {
        if (idx >= 624) twist();
        uint32_t y = st[idx++];
        y ^= y >> 11;
        y ^= (y << 7) & 0x9d2c5680u;
        y ^= (y << 15) & 0xefc60000u;
        y ^= y >> 18;
        return y;
    }
};
}  // namespace

bool ain_decode_container(const std::vector<uint8_t>& raw, std::vector<uint8_t>& plain, std::string* err) {
    if (raw.size() < 16) {
        if (err) *err = "AIN file too small";
        return false;
    }
    if (std::memcmp(raw.data(), "AI2\0", 4) == 0) {
        // "AI2\0" + u32? + u32 out_len + u32 in_len + zlib stream
        uint32_t out_len = 0, in_len = 0;
        std::memcpy(&out_len, raw.data() + 8, 4);
        std::memcpy(&in_len, raw.data() + 12, 4);
        if ((uint64_t)16 + in_len > raw.size()) {
            if (err) *err = "AIN AI2 container truncated";
            return false;
        }
        std::vector<uint8_t> tmp;
        if (!sys4_zlib_inflate_impl(raw.data() + 16, in_len, tmp, out_len) || tmp.size() != out_len) {
            if (err) *err = "AIN zlib inflate failed";
            return false;
        }
        plain = std::move(tmp);
        return true;
    }
    // Encrypted AIN: whole-file MT19937 stream XOR (seed 0x5D3E3)
    plain.resize(raw.size());
    Mt19937 mt(0x5D3E3);
    for (size_t i = 0; i < raw.size(); i++) plain[i] = raw[i] ^ (uint8_t)(mt.next() & 0xff);
    return true;
}

// ------------------------------------------------------------ parser
namespace {
struct Reader {
    const std::vector<uint8_t>& b;
    size_t i = 0;
    bool ok = true;
    explicit Reader(const std::vector<uint8_t>& buf) : b(buf) {}
    bool has(size_t n) const { return i + n <= b.size(); }
    int32_t i32() {
        if (!has(4)) { ok = false; return 0; }
        int32_t v;
        std::memcpy(&v, b.data() + i, 4);
        i += 4;
        return v;
    }
    uint32_t u32() { return (uint32_t)i32(); }
    std::string cstr() {
        size_t e = i;
        while (e < b.size() && b[e] != 0) e++;
        if (e >= b.size()) { ok = false; i = b.size(); return std::string(); }
        std::string s((const char*)b.data() + i, e - i);
        i = e + 1;
        return s;
    }
    std::string raw(size_t n) {
        if (!has(n)) { ok = false; return std::string(); }
        std::string s((const char*)b.data() + i, n);
        i += n;
        return s;
    }
    void skip(size_t n) {
        if (!has(n)) { ok = false; i = b.size(); return; }
        i += n;
    }
    int32_t peek_tag_little() const {
        int32_t v = 0;
        if (has(4)) std::memcpy(&v, b.data() + i, 4);
        return v;
    }
};

Type read_type(Reader& r, int ver) {
    Type t;
    t.data = r.i32();
    t.struc = r.i32();
    t.rank = r.i32();
    if (ver >= 11) {
        // AIN v11+: `rank` is a boolean indicating that an additional element
        // sub-type follows (recursively). Arrays are nested, not numeric ranks.
        if (t.rank == 1) {
            Type elem = read_type(r, ver);
            (void)elem;
        } else if (t.rank != 0) {
            // Corrupt/non-boolean rank: never recurse on malformed data
            // (previously caused unbounded recursion / bad_alloc).
            r.ok = false;
        }
    } else if (t.rank > 8) {
        r.ok = false;
    }
    return t;
}

Var read_var(Reader& r, int ver, bool is_global) {
    (void)is_global;
    Var v;
    v.name = r.cstr();
    if (ver >= 12) v.name2 = r.cstr();
    v.type = read_type(r, ver);
    if (ver >= 8) {
        v.has_init = r.i32();
        if (v.has_init) {
            int32_t dt = v.type.data;
            bool ref_like = (dt >= 18 && dt <= 25) || dt == 31 || dt == 32 || (dt >= 51 && dt <= 52) ||
                            (dt >= 59 && dt <= 60) || dt == 67 || dt == 69 || dt == 80;
            bool no_value;
            if (ver >= 11) {
                // libsys4 v11+ semantics: only struct / delegate / reference /
                // array have implicit init values. Enums, options, interfaces and
                // function types store a plain int32 (enum symbol index).
                no_value = dt == T_STRUCT || dt == T_DELEGATE || dt == T_ARRAY || ref_like;
            } else {
                no_value = dt == T_STRUCT || dt == T_DELEGATE || dt == T_FUNC_TYPE || is_array_type(dt) || ref_like ||
                           dt == T_ARRAY_INT || dt == T_ARRAY_FLOAT || dt == T_ARRAY_STRING || dt == T_ARRAY_STRUCT ||
                           dt == T_ARRAY_FUNC_TYPE || dt == T_ARRAY_BOOL || dt == T_ARRAY_LONG_INT || dt == T_ARRAY_DELEGATE ||
                           dt == T_OPTION || dt == T_IFACE || dt == T_ENUM || dt == 91 || dt == 93 || dt == T_WRAP ||
                           dt == 71 || dt == 74 || dt == 75 || dt == 87 || dt == 95 || dt == 100;
            }
            if (dt == T_STRING) {
                v.init_s = r.cstr();
            } else if (dt == T_FLOAT) {
                int32_t bits = r.i32();
                v.init_i = bits;
            } else if (!no_value) {
                v.init_i = r.i32();
            }
        }
    }
    // v12+: local and member variables have no group index (only GLOB has one).
    return v;
}
}  // namespace

bool ain_parse(const std::vector<uint8_t>& b, Ain& a, std::string* err) {
    Reader r(b);
    int ver = 0;
    while (r.has(4)) {
        char tag[5] = {0};
        std::memcpy(tag, b.data() + r.i, 4);
        r.i += 4;
        if (std::memcmp(tag, "VERS", 4) == 0) {
            ver = r.i32();
            a.version = ver;
        } else if (std::memcmp(tag, "KEYC", 4) == 0) {
            a.keycode = r.i32();
        } else if (std::memcmp(tag, "CODE", 4) == 0) {
            int32_t n = r.i32();
            if (n < 0 || !r.has((size_t)n)) { if (err) *err = "CODE truncated"; return false; }
            a.code.assign(b.begin() + r.i, b.begin() + r.i + n);
            r.i += n;
        } else if (std::memcmp(tag, "FUNC", 4) == 0) {
            int32_t n = r.i32();
            a.funcs.resize(n);
            for (int k = 0; k < n && r.ok; k++) {
                Function& f = a.funcs[k];
                f.address = r.u32();
                f.name = r.cstr();
                if (f.name == "0") a.alloc = k;
                if (ver > 1 && ver < 7) f.is_label = r.i32() != 0;
                if (ver >= 11)
                    f.ret = read_type(r, ver);
                else {
                    f.ret.data = r.i32();
                    f.ret.struc = r.i32();
                    f.ret.rank = 0;
                }
                f.nr_args = r.i32();
                f.nr_vars = r.i32();
                if (ver >= 11) f.is_lambda = r.i32();
                if (ver > 1) f.crc = r.i32();
                f.vars.resize(f.nr_vars);
                for (int j = 0; j < f.nr_vars && r.ok; j++) f.vars[j] = read_var(r, ver, false);
            }
        } else if (std::memcmp(tag, "GLOB", 4) == 0) {
            int32_t n = r.i32();
            a.globals.resize(n);
            for (int k = 0; k < n && r.ok; k++) {
                Var& v = a.globals[k];
                v.name = r.cstr();
                if (ver >= 12) v.name2 = r.cstr();
                v.type = read_type(r, ver);
                if (ver >= 5) v.group = r.i32();
            }
        } else if (std::memcmp(tag, "GSET", 4) == 0) {
            int32_t n = r.i32();
            a.gset.resize(n);
            for (int k = 0; k < n && r.ok; k++) {
                InitVal& v = a.gset[k];
                v.gi = r.i32();
                v.dt = r.i32();
                if (v.dt == T_STRING)
                    v.sv = r.cstr();
                else
                    v.iv = r.i32();
            }
        } else if (std::memcmp(tag, "STRT", 4) == 0) {
            int32_t n = r.i32();
            a.structs.resize(n);
            for (int k = 0; k < n && r.ok; k++) {
                StructDef& s = a.structs[k];
                s.name = r.cstr();
                if (ver >= 11) {
                    int32_t ni = r.i32();
                    if (ni < 0 || ni > 10000) { r.ok = false; break; }
                    s.ifaces.resize((size_t)ni);
                    for (int q = 0; q < ni && r.ok; q++) {
                        int32_t iid = r.i32();
                        int32_t off = r.i32();
                        s.ifaces[(size_t)q] = {iid, off};
                    }
                }
                s.ctor = r.i32();
                s.dtor = r.i32();
                int32_t nm = r.i32();
                if (nm < 0 || nm > 100000) { r.ok = false; break; }
                s.members.resize(nm);
                for (int j = 0; j < nm && r.ok; j++) s.members[j] = read_var(r, ver, false);
            }
        } else if (std::memcmp(tag, "MSG0", 4) == 0) {
            int32_t n = r.i32();
            if (n < 0 || n > 5000000) { if (err) *err = "MSG0 bad count"; return false; }
            a.messages.resize(n);
            for (int k = 0; k < n && r.ok; k++) a.messages[k] = r.cstr();
        } else if (std::memcmp(tag, "MSG1", 4) == 0) {
            int32_t n = r.i32();
            r.i32();
            if (n < 0 || n > 5000000) { if (err) *err = "MSG1 bad count"; return false; }
            a.messages.resize(n);
            a.msg1 = true;
            for (int k = 0; k < n && r.ok; k++) {
                int32_t len = r.i32();
                if (len < 0 || !r.has((size_t)len)) { r.ok = false; break; }
                std::string s((const char*)b.data() + r.i, (size_t)len);
                r.i += (size_t)len;
                for (size_t j = 0; j < s.size(); j++) s[j] = (char)(((unsigned char)s[j] - (int)j - 0x60) & 0xff);
                a.messages[k] = std::move(s);
            }
        } else if (std::memcmp(tag, "MAIN", 4) == 0) {
            a.main = r.i32();
        } else if (std::memcmp(tag, "MSGF", 4) == 0) {
            a.msgf = r.i32();
        } else if (std::memcmp(tag, "HLL0", 4) == 0) {
            int32_t nl = r.i32();
            if (nl < 0 || nl > 1000) { if (err) *err = "HLL0 bad lib count"; return false; }
            a.libs.resize(nl);
            for (int k = 0; k < nl && r.ok; k++) {
                HllLib& lib = a.libs[k];
                lib.name = r.cstr();
                int32_t nf = r.i32();
                if (nf < 0 || nf > 100000) { r.ok = false; break; }
                lib.funcs.resize(nf);
                for (int j = 0; j < nf && r.ok; j++) {
                    HllFunc& f = lib.funcs[j];
                    f.name = r.cstr();
                    if (ver >= 14) {
                        f.ret = read_type(r, ver);
                    } else {
                        f.ret.data = r.i32();
                        f.ret.struc = -1;
                    }
                    int32_t na = r.i32();
                    if (na < 0 || na > 64) { r.ok = false; break; }
                    f.args.resize(na);
                    for (int q = 0; q < na && r.ok; q++) {
                        f.args[q].name = r.cstr();
                        if (ver >= 14) {
                            f.args[q].type = read_type(r, ver);
                        } else {
                            f.args[q].type.data = r.i32();
                            f.args[q].type.struc = -1;
                        }
                    }
                }
                for (int j = 0; j < (int)lib.funcs.size(); j++) lib.index[lib.funcs[j].name] = j;
            }
        } else if (std::memcmp(tag, "SWI0", 4) == 0) {
            int32_t n = r.i32();
            if (n < 0 || n > 100000) { r.ok = false; break; }
            a.switches.resize(n);
            for (int k = 0; k < n && r.ok; k++) {
                SwitchDef& s = a.switches[k];
                s.type = r.i32();
                s.default_addr = r.i32();
                int32_t nc = r.i32();
                if (nc < 0 || nc > 100000) { r.ok = false; break; }
                s.cases.resize(nc);
                for (int j = 0; j < nc && r.ok; j++) {
                    int32_t v = r.i32();
                    int32_t ad = r.i32();
                    s.cases[j] = {v, ad};
                }
            }
        } else if (std::memcmp(tag, "GVER", 4) == 0) {
            a.gver = r.i32();
        } else if (std::memcmp(tag, "SLBL", 4) == 0) {
            int32_t n = r.i32();
            if (n < 0 || n > 1000000) { r.ok = false; break; }
            a.scenario_labels.resize(n);
            for (int k = 0; k < n && r.ok; k++) {
                std::string nm = r.cstr();
                int32_t ad = r.i32();
                a.scenario_labels[k] = {nm, ad};
            }
        } else if (std::memcmp(tag, "STR0", 4) == 0) {
            int32_t n = r.i32();
            if (n < 0 || n > 5000000) { if (err) *err = "STR0 bad count"; return false; }
            a.strings.resize(n);
            for (int k = 0; k < n && r.ok; k++) a.strings[k] = r.cstr();
        } else if (std::memcmp(tag, "FNAM", 4) == 0) {
            int32_t n = r.i32();
            if (n < 0 || n > 1000000) { r.ok = false; break; }
            a.fnames.resize(n);
            for (int k = 0; k < n && r.ok; k++) a.fnames[k] = r.cstr();
        } else if (std::memcmp(tag, "OJMP", 4) == 0) {
            a.ojmp = r.i32();
        } else if (std::memcmp(tag, "OBJG", 4) == 0) {
            int32_t n = r.i32();
            for (int k = 0; k < n && r.ok; k++) r.cstr();
        } else if (std::memcmp(tag, "ENUM", 4) == 0) {
            // System4.2 (AIN v12+): enum type names; each enum's symbols are the
            // string literals pushed by its generated `<Enum>@String` function.
            int32_t n = r.i32();
            if (n < 0 || n > 100000) { r.ok = false; break; }
            a.enums.resize(n);
            for (int k = 0; k < n && r.ok; k++) a.enums[k] = r.cstr();
        } else if (std::memcmp(tag, "FNCT", 4) == 0) {
            // Function types (lambdas): count, then each = name, return type,
            // nr_arguments, nr_variables, variables.
            int32_t n = r.i32();
            if (n < 0 || n > 1000000) { r.ok = false; break; }
            for (int k = 0; k < n && r.ok; k++) {
                r.cstr();
                if (ver >= 11)
                    read_type(r, ver);
                else {
                    r.i32();
                    r.i32();
                }
                r.i32();
                int32_t nv = r.i32();
                if (nv < 0 || nv > 1000000) { r.ok = false; break; }
                for (int j = 0; j < nv && r.ok; j++) read_var(r, ver, false);
            }
        } else if (std::memcmp(tag, "DELG", 4) == 0) {
            // Delegate function types: count, then each = name, return type,
            // nr_arguments, nr_variables, variables. Keep them for delegate calls.
            int32_t n = r.i32();
            if (n < 0 || n > 1000000) { r.ok = false; break; }
            a.delegates.resize((size_t)n);
            for (int k = 0; k < n && r.ok; k++) {
                DelegateDef& d = a.delegates[(size_t)k];
                d.name = r.cstr();
                if (ver >= 11) {
                    d.ret = read_type(r, ver);
                } else {
                    d.ret.data = r.i32();
                    d.ret.struc = r.i32();
                    d.ret.rank = 0;
                }
                d.nr_args = r.i32();
                d.nr_vars = r.i32();
                if (d.nr_vars < 0 || d.nr_vars > 1000000) { r.ok = false; break; }
                d.vars.resize((size_t)d.nr_vars);
                for (int j = 0; j < d.nr_vars && r.ok; j++) d.vars[(size_t)j] = read_var(r, ver, false);
            }
        } else {
            // Unknown trailing section (e.g. ENUM in System4.2 AINs): stop cleanly, keep what we have.
            if (err) *err = std::string("stopped at unknown tag '") + std::string(tag, 4) + "' offset " +
                            std::to_string(r.i - 4);
            break;
        }
        if (!r.ok) {
            if (err) *err = "AIN parse ran out of data";
            break;
        }
    }
    // indexes
    a.func_index.clear();
    for (int i = 0; i < (int)a.funcs.size(); i++) a.func_index[a.funcs[i].name] = i;
    a.struct_index.clear();
    for (int i = 0; i < (int)a.structs.size(); i++) a.struct_index[a.structs[i].name] = i;
    a.lib_index.clear();
    for (int i = 0; i < (int)a.libs.size(); i++) a.lib_index[a.libs[i].name] = i;
    if (a.version == 0) {
        if (err) *err = "not an AIN file";
        return false;
    }
    return !a.code.empty();
}

// ------------------------------------------------------------ text helpers
std::string sys4_to_utf8(const std::string& raw, const std::string& enc) {
    if (raw.empty()) return raw;
    if (enc == "utf-8" || enc == "utf8") return raw;
    bool ascii = true;
    for (unsigned char c : raw)
        if (c >= 0x80) { ascii = false; break; }
    if (ascii) return raw;
    bool ok = false;
    std::string out = (enc == "gbk") ? gbk_to_utf8(raw, &ok) : cp932_to_utf8(raw, &ok);
    if (ok) return out;
    // fallback: try the other one
    std::string alt = (enc == "gbk") ? cp932_to_utf8(raw, &ok) : gbk_to_utf8(raw, &ok);
    if (ok) return alt;
    return out.empty() ? raw : out;
}

std::string sys4_from_utf8(const std::string& utf8, const std::string& enc) {
    if (utf8.empty()) return utf8;
    if (enc == "utf-8" || enc == "utf8") return utf8;
    bool ascii = true;
    for (unsigned char c : utf8)
        if (c >= 0x80) { ascii = false; break; }
    if (ascii) return utf8;
#ifdef _WIN32
    UINT cp = (enc == "gbk") ? 936 : 932;
    int wn = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), (int)utf8.size(), nullptr, 0);
    if (wn > 0) {
        std::wstring w(wn, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), (int)utf8.size(), &w[0], wn);
        BOOL lost = FALSE;
        int n = WideCharToMultiByte(cp, 0, w.c_str(), wn, nullptr, 0, nullptr, &lost);
        if (n > 0) {
            std::string out(n, '\0');
            WideCharToMultiByte(cp, 0, w.c_str(), wn, &out[0], n, nullptr, &lost);
            return out;
        }
    }
#endif
    return utf8;
}

std::string ain_detect_encoding(const Ain& a) {
    // Sample non-ASCII messages: decode with CP932 and classify the resulting
    // codepoints. GBK text decoded as CP932 yields mostly half-width katakana
    // (0xFF61..0xFF9F); real Japanese yields hiragana/katakana (0x3040..0x30FF).
    int samples = 0, utf8_ok = 0;
    int sjis_halfkana = 0, sjis_kana = 0, sjis_cjk = 0, sjis_repl = 0;
    int gbk_repl = 0, gbk_cjk = 0, gbk_other = 0;
    for (size_t i = 0; i < a.messages.size() && samples < 400; i++) {
        const std::string& m = a.messages[i];
        if (m.size() < 2) continue;
        bool hi = false;
        for (unsigned char c : m)
            if (c >= 0x80) { hi = true; break; }
        if (!hi) continue;
        samples++;
        bool ok = false;
        std::string u8s = cp932_to_utf8(m, &ok);
        size_t p = 0;
        while (p < u8s.size()) {
            unsigned char c = (unsigned char)u8s[p];
            uint32_t cp = 0;
            if (c < 0x80) { p++; continue; }
            if ((c & 0xE0) == 0xC0 && p + 1 < u8s.size()) { cp = ((c & 0x1F) << 6) | (u8s[p + 1] & 0x3F); p += 2; }
            else if ((c & 0xF0) == 0xE0 && p + 2 < u8s.size()) {
                cp = ((c & 0x0F) << 12) | ((u8s[p + 1] & 0x3F) << 6) | (u8s[p + 2] & 0x3F);
                p += 3;
            } else { p++; continue; }
            if (cp == 0xFFFD) sjis_repl++;
            else if (cp >= 0xFF61 && cp <= 0xFF9F) sjis_halfkana++;
            else if (cp >= 0x3040 && cp <= 0x30FF) sjis_kana++;
            else if (cp >= 0x4E00 && cp <= 0x9FFF) sjis_cjk++;
        }
        std::string u8g = gbk_to_utf8(m, &ok);
        p = 0;
        while (p < u8g.size()) {
            unsigned char c = (unsigned char)u8g[p];
            uint32_t cp = 0;
            if (c < 0x80) { p++; continue; }
            if ((c & 0xE0) == 0xC0 && p + 1 < u8g.size()) { cp = ((c & 0x1F) << 6) | (u8g[p + 1] & 0x3F); p += 2; }
            else if ((c & 0xF0) == 0xE0 && p + 2 < u8g.size()) {
                cp = ((c & 0x0F) << 12) | ((u8g[p + 1] & 0x3F) << 6) | (u8g[p + 2] & 0x3F);
                p += 3;
            } else { p++; continue; }
            if (cp == 0xFFFD) gbk_repl++;
            else if (cp >= 0x4E00 && cp <= 0x9FFF) gbk_cjk++;
            else gbk_other++;
        }
        if (is_valid_utf8(m)) utf8_ok++;
    }
    if (samples == 0) return "cp932";
    if (utf8_ok == samples && samples >= 2) return "utf-8";
    if (sjis_halfkana > sjis_kana && sjis_halfkana > 20) return "gbk";
    if (sjis_kana > sjis_halfkana * 2 && sjis_repl * 10 < sjis_cjk + sjis_kana + 10) return "cp932";
    if (gbk_cjk > sjis_cjk * 2 && gbk_repl * 10 < gbk_cjk + 10) return "gbk";
    if (sjis_repl > gbk_repl * 4 + 10) return "gbk";
    return sjis_kana > 0 ? "cp932" : "gbk";
}

}  // namespace sys4
}  // namespace vgemu
