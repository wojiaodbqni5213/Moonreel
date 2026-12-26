// Moonreel core — Silky's PLUS engine adapter (implementation).
// Clean-room C++17 from retail-data analysis; see header for format facts.
#include "vgemu/silkyplus_engine.h"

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

// ===========================================================================
// R12: MES stack VM — reconstructed from fuyukuru.exe (clean-room, facts only)
//
//  exe dispatch facts (addresses in the retail fuyukuru.exe, imagebase 0x400000):
//    * decoder/reader class around 0x457bb0..0x457d90 (opcode/operand readers,
//      "n = %u adv = %s line = %d" diagnostics)
//    * interpreter loop 0x4553xx: peeks a byte; 0x81..0x9f / 0xe0..0xef (CP932
//      lead bytes) and controls 0x0a/0x0b/0x1c are inline text (appended via
//      0x43acb0); everything else is an opcode
//    * opcode dispatch: movzx eax,[op]; cmp 0xfa; cmp 0x43; remap byte table
//      @0x457214 (0x44 bytes; 0x1d..0x31 -> shared slot 0x2f); 48-entry handler
//      table @0x457154; 0xfa = return, 0xfb..0xff -> 5-entry table @0x457258
//    * handler semantics read off the disassembly:
//        0x32 push i32 (4 bytes big-endian)           0x33 push string
//        0x14 JZ (pop cond; u32 BE target; jump if 0)  0x15 JMP (u32 BE target)
//        0x34 ADD (helper 0x439550)  0x35 SUB  0x36 MUL  0x37 DIV  0x38 MOD
//        0x39 RND(n)  0x3a LAND  0x3b LOR  0x3c BITAND  0x3d BITOR
//        0x3e LT  0x3f GT  0x40 LE  0x41 GE  0x42 EQ  0x43 NEQ
//        0x04/0x05 load var bank A/B   0x0e/0x0f store var bank A/B
//        0x06/0x10 load/store local slot
//        0x02/0x03 load byte/word  0x0c/0x0d poke byte/word
//        0x07/0x08/0x09 load byte/word/dword  0x11/0x12/0x13 store
//        0x18 CALL builtin (pop id 1..0x1d, jump table @0x43aa28 = CFunc* set)
//        0x16/0x1a/0x1b u32 operand ops (engine hooks)  0x19 u32 message id
//        0x17 0x1c call variants  0x00/0x01 trap
//    * file: u32 n_entries, u32 flags, n_entries u32 offsets (relative to code
//      base), code base = 8 + 4*n + 4*flags; jump targets relative to code base.
// ===========================================================================
struct MesVal {
    int type = 0;  // 0 = int, 1 = string
    int32_t i = 0;
    std::string s;
    static MesVal mkint(int32_t v) { MesVal m; m.type = 0; m.i = v; return m; }
    static MesVal mkstr(const std::string& v) { MesVal m; m.type = 1; m.s = v; return m; }
};
struct MesImage {
    std::string name;
    std::vector<uint8_t> d;
    uint32_t n = 0, fl = 0, base = 0;
    std::vector<uint32_t> entries;
};
constexpr uint8_t kMesImm5[] = {0x14, 0x15, 0x16, 0x19, 0x1a, 0x1b, 0x32};
inline bool mes_is_imm5(uint8_t b) { for (uint8_t k : kMesImm5) if (k == b) return true; return false; }
inline bool mes_is_text_lead(uint8_t b) { return (b >= 0x81 && b <= 0x9f) || (b >= 0xe0 && b <= 0xef); }

bool mes_parse_header(MesImage& img) {
    if (img.d.size() < 8) return false;
    img.n = rd32le(img.d.data());
    img.fl = rd32le(img.d.data() + 4);
    if (img.n > 100000u || img.fl > 8) return false;
    uint64_t base = 8 + (uint64_t)img.n * 4 + (uint64_t)img.fl * 4;
    if (base >= img.d.size()) return false;
    img.base = (uint32_t)base;
    img.entries.resize(img.n);
    for (uint32_t i = 0; i < img.n; ++i) img.entries[i] = rd32le(img.d.data() + 8 + (size_t)i * 4);
    return true;
}
// Length (bytes) of the item at p; returns 0 on malformed input.
// kind: 0 op, 1 text char, 2 text run (0x0a/0x0b/0x1c), 3 cstr, 4 imm5, 5 zero
size_t mes_item_len(const std::vector<uint8_t>& d, size_t p, int& kind) {
    if (p >= d.size()) return 0;
    uint8_t b = d[p];
    if (mes_is_text_lead(b)) { kind = 1; return (p + 1 < d.size()) ? 2 : 0; }
    if (b == 0x00) { kind = 5; return 1; }
    if (b == 0x0a || b == 0x0b || b == 0x1c || b == 0x33) {
        kind = (b == 0x33) ? 3 : 2;
        for (size_t q = p + 1; q < d.size(); ++q) if (d[q] == 0) return q + 1 - p;
        return 0;
    }
    if (mes_is_imm5(b)) { kind = 4; return (p + 5 <= d.size()) ? 5 : 0; }
    kind = 0; return 1;
}
// Static decode: count instructions / text runs and validate that every
// 0x14/0x15 target and every entry-table offset lands on an item boundary.
void mes_decode_validate(MesImage& img, SilkyPlusMesStats& st, int* op_hist /*0x100 or null*/) {
    ++st.files;
    const std::vector<uint8_t>& d = img.d;
    std::vector<uint8_t> is_start(d.size() + 2, 0);
    size_t p = img.base; int insns = 0, runs = 0; bool ok = true;
    while (p < d.size()) {
        int kind = 0; size_t len = mes_item_len(d, p, kind);
        if (len == 0) { ok = false; break; }
        is_start[p] = 1;
        if (kind == 2) {
            ++runs;
            const uint8_t* t = d.data() + p + 1; size_t tl = len - 2;
            size_t i = 0;
            while (i < tl) {
                uint8_t c = t[i];
                if (c < 0x20 || c == 0x7f) { ++i; continue; }
                if (c >= 0x81 && c <= 0x9f) { ++st.text_chars; i += 2; }
                else if (c >= 0xe0 && c <= 0xfc) { ++st.text_chars; i += 2; }
                else { ++st.text_chars; ++i; }
            }
        }
        if (op_hist && (kind == 0 || kind == 3 || kind == 4)) ++op_hist[d[p]];
        ++insns; p += len;
    }
    // second pass: every 0x14/0x15 target and every entry-table offset must be an item start
    for (size_t q = img.base; q < d.size();) {
        int kind = 0; size_t len = mes_item_len(d, q, kind);
        if (len == 0) break;
        if (kind == 4 && (d[q] == 0x14 || d[q] == 0x15)) {
            uint64_t tgt = (uint64_t)img.base + rd32be(d.data() + q + 1);
            if (tgt >= d.size() || !is_start[tgt]) ok = false;
        }
        q += len;
    }
    for (uint32_t o : img.entries) { uint64_t tgt = (uint64_t)img.base + o; if (tgt >= d.size() || !is_start[tgt]) ok = false; }
    if (ok) ++st.valid;
    if (runs > 0) ++st.with_text;
    st.insns += (uint64_t)insns; st.text_runs += (uint64_t)runs;
}

class MesVm {
public:
    const MesImage* img = nullptr;
    uint32_t pc = 0;
    std::vector<MesVal> st;
    std::map<int, MesVal> A, B, L;
    std::map<int, int> g18, g24, g30;
    uint32_t rng = 0x12345678u;
    std::string cur;
    std::vector<std::string> pages;
    int steps = 0, insns = 0, branches = 0, taken = 0, not_taken = 0, jmps = 0, calls = 0, msgs = 0, text_runs = 0, errors = 0, max_stack = 0;
    bool halted = false;

    void reset(uint32_t start_pc) {
        pc = start_pc; st.clear(); A.clear(); B.clear(); L.clear(); g18.clear(); g24.clear(); g30.clear(); cur.clear(); pages.clear();
        steps = insns = branches = taken = not_taken = jmps = calls = msgs = text_runs = errors = max_stack = 0; halted = false; rng = 0x12345678u;
    }
    MesVal pop() { if (st.empty()) { ++errors; return MesVal::mkint(0); } MesVal v = st.back(); st.pop_back(); return v; }
    void push(const MesVal& v) { st.push_back(v); if ((int)st.size() > max_stack) max_stack = (int)st.size(); }
    static int32_t as_int(const MesVal& v) { return v.type == 0 ? v.i : 0; }
    static bool truthy(const MesVal& v) { return v.type == 0 ? v.i != 0 : !v.s.empty(); }
    static std::string str_of(const MesVal& v) {
        if (v.type == 1) return v.s;
        char b[32]; snprintf(b, sizeof(b), "%d", (int)v.i); return b;
    }
    // Decode a raw inline text run (bytes between control and NUL) to UTF-8.
    // Inline control bytes (R10 harvest-verified set) are dropped.
    static std::string decode_run(const uint8_t* t, size_t tl) {
        std::string sj;
        size_t i = 0;
        while (i < tl) {
            uint8_t c = t[i];
            if (c < 0x20 || c == 0x7f) { ++i; continue; }
            if (c == 0x27 || c == 0x2b || c == 0x2f || c == 0x3e || c == 0x49 || c == 0x4b || c == 0x4c || c == 0x52) { ++i; continue; }
            if (c >= 0x81 && c <= 0x9f) { if (i + 1 < tl) sj.append((const char*)t + i, 2); i += 2; }
            else if (c >= 0xe0 && c <= 0xfc) { if (i + 1 < tl) sj.append((const char*)t + i, 2); i += 2; }
            else { sj.push_back((char)c); ++i; }
        }
        return cp932_to_utf8((const uint8_t*)sj.data(), sj.size());
    }
    static void flush_page(std::vector<std::string>& pages, std::string& cur) {
        // trim
        size_t a = 0, b = cur.size();
        while (a < b && (cur[a] == ' ' || cur[a] == '\t' || cur[a] == '\r' || cur[a] == '\n' || cur[a] == 0xc2 || cur[a] == 0xa0)) {
            if (cur[a] == 0xc2 && a + 1 < b && cur[a + 1] == 0xa0) a += 2; else if (cur[a] == ' ' || cur[a] == '\t' || cur[a] == '\r' || cur[a] == '\n') ++a; else break;
        }
        while (b > a && (cur[b - 1] == ' ' || cur[b - 1] == '\t' || cur[b - 1] == '\r' || cur[b - 1] == '\n')) --b;
        if (b > a) pages.push_back(cur.substr(a, b - a));
        cur.clear();
    }
    void run(int max_steps, int max_pages) {
        const std::vector<uint8_t>& d = img->d; uint32_t base = img->base; size_t end = d.size();
        while (steps < max_steps && !halted) {
            if (pc < base || pc >= end) { halted = true; break; }
            uint8_t b = d[pc]; ++steps;
            if (mes_is_text_lead(b)) {
                if (pc + 1 >= end) { halted = true; break; }
                cur += cp932_to_utf8(&d[pc], 2); pc += 2; continue;
            }
            if (b == 0x00) { halted = true; break; }
            if (b == 0x0a || b == 0x0b || b == 0x1c) {
                size_t z = pc + 1; while (z < end && d[z] != 0) ++z;
                if (z >= end) { halted = true; break; }
                std::string txt = decode_run(d.data() + pc + 1, z - (pc + 1));
                ++text_runs;
                if (b == 0x0a) { if (!cur.empty()) flush_page(pages, cur); cur = txt; }
                else if (b == 0x0b) { cur += txt; }
                else { cur += txt; flush_page(pages, cur); }
                pc = (uint32_t)(z + 1);
                if ((int)pages.size() >= max_pages) break;
                continue;
            }
            ++insns;
            switch (b) {
            case 0x32: push(MesVal::mkint((int32_t)rd32be(d.data() + pc + 1))); pc += 5; break;
            case 0x33: {
                size_t z = pc + 1; while (z < end && d[z] != 0) ++z;
                push(MesVal::mkstr(cp932_to_utf8(d.data() + pc + 1, z - (pc + 1)))); pc = (uint32_t)(z + 1); break;
            }
            case 0x14: {
                uint32_t arg = rd32be(d.data() + pc + 1); pc += 5;
                MesVal c = pop(); ++branches;
                if (!truthy(c)) { ++taken; pc = base + arg; } else ++not_taken;
                break;
            }
            case 0x15: { uint32_t arg = rd32be(d.data() + pc + 1); ++jmps; pc = base + arg; break; }
            case 0x34: {
                MesVal b2 = pop(), a = pop();
                if (a.type == 1 || b2.type == 1) push(MesVal::mkstr(str_of(a) + str_of(b2)));
                else push(MesVal::mkint(a.i + b2.i));
                ++pc; break;
            }
            case 0x35: case 0x36: case 0x37: case 0x38: {
                MesVal b2 = pop(), a = pop(); int32_t x = as_int(a), y = as_int(b2), r = 0;
                if (b == 0x35) r = x - y;
                else if (b == 0x36) r = x * y;
                else if (b == 0x37) r = y ? x / y : 0;
                else r = y ? x % y : 0;
                push(MesVal::mkint(r)); ++pc; break;
            }
            case 0x39: {
                int32_t n = as_int(pop());
                rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
                push(MesVal::mkint(n > 0 ? (int32_t)(rng % (uint32_t)n) : 0)); ++pc; break;
            }
            case 0x3a: case 0x3b: {
                MesVal b2 = pop(), a = pop(); int32_t x = as_int(a), y = as_int(b2);
                bool r = (b == 0x3a) ? (x == 1 && y == 1) : (x == 1 || y == 1);
                push(MesVal::mkint(r ? 1 : 0)); ++pc; break;
            }
            case 0x3c: case 0x3d: {
                MesVal b2 = pop(), a = pop(); int32_t x = as_int(a), y = as_int(b2);
                push(MesVal::mkint(b == 0x3c ? (x & y) : (x | y))); ++pc; break;
            }
            case 0x3e: case 0x3f: case 0x40: case 0x41: {
                MesVal b2 = pop(), a = pop(); int32_t x = as_int(a), y = as_int(b2);
                bool r = (b == 0x3e) ? (x < y) : (b == 0x3f) ? (x > y) : (b == 0x40) ? (x <= y) : (x >= y);
                push(MesVal::mkint(r ? 1 : 0)); ++pc; break;
            }
            case 0x42: case 0x43: {
                MesVal b2 = pop(), a = pop(); bool eq;
                if (a.type != b2.type) eq = false;
                else if (a.type == 0) eq = (a.i == b2.i);
                else eq = (a.s == b2.s);
                push(MesVal::mkint((b == 0x42) ? (eq ? 1 : 0) : (eq ? 0 : 1))); ++pc; break;
            }
            case 0x04: { int k = as_int(pop()); auto it = A.find(k); push(it == A.end() ? MesVal::mkint(0) : it->second); ++pc; break; }
            case 0x05: { int k = as_int(pop()); auto it = B.find(k); push(it == B.end() ? MesVal::mkint(0) : it->second); ++pc; break; }
            case 0x0e: { int k = as_int(pop()); MesVal v = pop(); A[k] = v; ++pc; break; }
            case 0x0f: { int k = as_int(pop()); MesVal v = pop(); B[k] = v; ++pc; break; }
            case 0x06: { int k = as_int(pop()); auto it = L.find(k); push(it == L.end() ? MesVal::mkint(0) : it->second); ++pc; break; }
            case 0x10: { int k = as_int(pop()); MesVal v = pop(); L[k] = v; ++pc; break; }
            case 0x02: case 0x03: case 0x07: case 0x08: case 0x09: {
                int k = as_int(pop()); const std::map<int, int>& tb = (b == 0x02) ? g18 : (b == 0x03) ? g24 : g30;
                auto it = tb.find(k); push(MesVal::mkint(it == tb.end() ? 0 : it->second)); ++pc; break;
            }
            case 0x0c: case 0x0d: case 0x11: case 0x12: case 0x13: {
                int k = as_int(pop()); int v = as_int(pop());
                if (b == 0x0c) g18[k] = v & 0xff; else if (b == 0x0d) g24[k] = v & 0xffff;
                else if (b == 0x11) g30[k] = (g30[k] & ~0xff) | (v & 0xff);
                else if (b == 0x12) g30[k] = (g30[k] & ~0xffff) | (v & 0xffff);
                else g30[k] = v;
                ++pc; break;
            }
            case 0x16: case 0x1a: case 0x1b: { pc += 5; break; }   // u32-operand engine hooks (recorded as insns)
            case 0x19: { uint32_t id = rd32be(d.data() + pc + 1); ++msgs; (void)id; cur.clear(); pc += 5; break; }
            case 0x17: case 0x18: {
                MesVal fid = pop(); ++calls;
                int nargs = builtin_argc(fid.type == 0 ? fid.i : -1);
                for (int k = 0; k < nargs; ++k) pop();
                push(MesVal::mkint(0)); ++pc; break;
            }
            case 0x1c: { ++calls; push(MesVal::mkint(0)); ++pc; break; }
            default: ++errors; ++pc; break;
            }
        }
        if (!cur.empty()) flush_page(pages, cur);
    }
    // Built-in argument counts (pop counts after the id) recovered by reading
    // the 29-entry IFunc jump table at 0x43aa28: each case body pops its own
    // args off the VM stack.  Known counts; unknown ids -> 0 args.
    static int builtin_argc(int id) {
        switch (id) {
            case 1: return 1; case 2: return 2; case 3: return 2; case 4: return 4;
            case 5: return 2; case 6: return 3; case 7: return 1; case 8: return 2;
            case 9: return 1; case 10: return 1; case 11: return 1; case 12: return 1;
            case 13: return 4; case 14: return 2; case 15: return 1; case 16: return 1;
            case 17: return 1; case 18: return 1; case 19: return 2; case 20: return 1;
            case 21: return 1; case 22: return 3; case 23: return 2; case 24: return 1;
            case 25: return 1; case 26: return 1; case 27: return 1; case 28: return 1;
            case 29: return 1;
            default: return 0;
        }
    }
};

void mes_run_image(const MesImage& img, int max_steps, int max_pages, int seed_slot, int seed_value, SilkyPlusMesStats& out) {
    MesVm vm; vm.img = &img; vm.reset(img.base);
    if (seed_slot >= 0) vm.A[seed_slot] = MesVal::mkint(seed_value);
    vm.run(max_steps, max_pages);
    out.run_steps += vm.steps; out.run_insns += vm.insns; out.run_branches += vm.branches; out.run_taken += vm.taken; out.run_not_taken += vm.not_taken;
    out.run_jmps += vm.jmps; out.run_calls += vm.calls; out.run_msgs += vm.msgs; out.run_text_runs += vm.text_runs; out.run_errors += vm.errors;
    if (vm.max_stack > out.run_max_stack) out.run_max_stack = vm.max_stack;
    for (const auto& s : vm.pages) out.pages.push_back(s);
    out.run_pages = (int)out.pages.size();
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
    // --- R12: MES VM images + data.arc semantics wired into behaviour ---
    std::map<std::string, MesImage> mes_imgs;
    std::vector<SilkyPlusAreaRec> areas;
    std::vector<std::string> help_lines;
    std::vector<std::string> vo_full;
    int vm_page = 0;
    std::string vm_script;
};

SilkyPlusEngine::SilkyPlusEngine() : p_(new Impl()) {}
SilkyPlusEngine::~SilkyPlusEngine() = default;
void SilkyPlusEngine::set_glyph_raster(SoftGlyphRaster raster) { p_->glyph = std::move(raster); }
const SilkyPlusStats& SilkyPlusEngine::stats() const { return p_->stats; }
const std::string& SilkyPlusEngine::log_text() const { return p_->log; }
int SilkyPlusEngine::phase() const { return p_->phase; }
bool SilkyPlusEngine::exited() const { return false; }
std::string SilkyPlusEngine::last_error() const { return p_->err; }
const std::vector<std::string>& SilkyPlusEngine::debug_body_lines() const { return !p_->stats.mes.pages.empty() ? p_->stats.mes.pages : p_->body_lines; }
const SilkyPlusMesStats& SilkyPlusEngine::mes_stats() const { return p_->stats.mes; }
const std::vector<SilkyPlusAreaRec>& SilkyPlusEngine::debug_areas() const { return p_->areas; }
std::vector<std::string> SilkyPlusEngine::debug_vm_run(const std::string& script, int max_steps, int seed_slot, int seed_value, int* steps_out, int* taken_out) {
    std::vector<std::string> pages;
    auto it = p_->mes_imgs.find(script);
    MesImage tmp;
    const MesImage* img = nullptr;
    if (it != p_->mes_imgs.end()) img = &it->second;
    else {   // also accept a raw MES image passed via <name>=<path-less hex>? no: unknown script
        return pages;
    }
    tmp = *img;
    if (!mes_parse_header(tmp)) return pages;
    SilkyPlusMesStats local; local.files = 0;
    mes_run_image(tmp, max_steps, 400, seed_slot, seed_value, local);
    if (steps_out) *steps_out = local.run_steps;
    if (taken_out) *taken_out = local.run_taken;
    return local.pages;
}
namespace {
std::vector<std::string> silkyplus_mes_vm_run_raw(const std::vector<uint8_t>& image, int max_steps, int seed_slot, int seed_value, int* steps_out, int* taken_out, int* err_out) {
    std::vector<std::string> pages;
    MesImage img; img.name = "(inline)"; img.d = image;
    if (!mes_parse_header(img)) { if (err_out) *err_out = 1; return pages; }
    SilkyPlusMesStats local;
    mes_run_image(img, max_steps, 400, seed_slot, seed_value, local);
    if (steps_out) *steps_out = local.run_steps;
    if (taken_out) *taken_out = local.run_taken;
    if (err_out) *err_out = local.run_errors;
    return local.pages;
}
}  // namespace
std::vector<std::string> silkyplus_mes_run_image(const std::vector<uint8_t>& image, int max_steps, int seed_slot, int seed_value, int* steps_out, int* taken_out, int* err_out) {
    return silkyplus_mes_vm_run_raw(image, max_steps, seed_slot, seed_value, steps_out, taken_out, err_out);
}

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
    p_->mes_imgs.clear(); p_->areas.clear(); p_->help_lines.clear(); p_->vo_full.clear(); p_->vm_page = 0; p_->vm_script.clear();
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
                { MesImage mi; mi.name = e.name; mi.d = dec; p_->mes_imgs[e.name] = std::move(mi); }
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
                                if (b < d && c < f5 && d <= 1280 && f5 <= 1280 && b >= 0 && c >= 0) {
                                    ++p_->stats.area_records_valid;  // scrollable pages reach y<=1280
                                    SilkyPlusAreaRec rec; rec.id = a; rec.x1 = b; rec.y1 = c; rec.x2 = d; rec.y2 = f5;
                                    p_->areas.push_back(rec);       // R12: wired to pointer hit-testing (page regions)
                                }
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
                    if (k >= 8) {
                        ++p_->stats.data_hlg_ok; p_->stats.hlg_offsets += (int)(k - 1);
                        // R12: help strings live after the offset table, NUL separated (CP932)
                        size_t tp = k * 4;
                        while (tp < dec.size()) {
                            size_t z = tp; while (z < dec.size() && dec[z] != 0) ++z;
                            if (z > tp) {
                                // help text tail: stored as UTF-8 in this sample (CP932 fallback otherwise)
                                bool utf8 = true; size_t i = tp;
                                while (i < z) { uint8_t c = dec[i]; if (c < 0x80) { ++i; } else if ((c & 0xe0) == 0xc0 && i + 1 < z) { i += 2; } else if ((c & 0xf0) == 0xe0 && i + 2 < z) { i += 3; } else { utf8 = false; break; } }
                                std::string s = utf8 ? std::string((const char*)dec.data() + tp, z - tp) : cp932_to_utf8(dec.data() + tp, z - tp);
                                if (p_->help_lines.size() < 512) p_->help_lines.push_back(s);
                            }
                            tp = z + 1;
                        }
                    }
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
                            if (p_->vo_full.size() < 512) p_->vo_full.push_back(sv);   // R12: voice descriptor table -> page voice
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

    // ---- R12: MES static decode (all 59 scripts) + VM execution (FK001.MES) ----
    {
        int hist[0x100] = {0};
        for (auto& kv : p_->mes_imgs) {
            if (!mes_parse_header(kv.second)) continue;
            mes_decode_validate(kv.second, p_->stats.mes, hist);
        }
        for (int k = 0; k < 0x100; ++k) if (hist[k]) ++p_->stats.mes.op_distinct;
        p_->log += "MES files=" + std::to_string(p_->stats.mes.files) + " valid=" + std::to_string(p_->stats.mes.valid) + " insns=" + std::to_string(p_->stats.mes.insns) +
                   " text_runs=" + std::to_string(p_->stats.mes.text_runs) + " text_chars=" + std::to_string(p_->stats.mes.text_chars) + " distinct_ops=" + std::to_string(p_->stats.mes.op_distinct) + "\n";
        const MesImage* runimg = nullptr;
        auto it = p_->mes_imgs.find("FK001.MES");
        if (it != p_->mes_imgs.end()) runimg = &it->second;
        if (!runimg) for (auto& kv : p_->mes_imgs) if (kv.second.d.size() >= 1024 && kv.second.n > 0) { runimg = &kv.second; break; }
        if (!runimg) for (auto& kv : p_->mes_imgs) if (kv.second.d.size() >= 1024) { runimg = &kv.second; break; }
        if (runimg && mes_parse_header(const_cast<MesImage&>(*runimg))) {
            p_->vm_script = runimg->name;
            p_->stats.mes.run_script = runimg->name;
            mes_run_image(*runimg, 200000, 400, -1, 0, p_->stats.mes);
            p_->log += "MES VM run " + runimg->name + " steps=" + std::to_string(p_->stats.mes.run_steps) + " insns=" + std::to_string(p_->stats.mes.run_insns) +
                       " pages=" + std::to_string(p_->stats.mes.run_pages) + " branches=" + std::to_string(p_->stats.mes.run_branches) + " taken=" + std::to_string(p_->stats.mes.run_taken) +
                       " calls=" + std::to_string(p_->stats.mes.run_calls) + " msgs=" + std::to_string(p_->stats.mes.run_msgs) + " max_stack=" + std::to_string(p_->stats.mes.run_max_stack) + "\n";
        }
        p_->stats.mes.dispatch_handlers = 48;
        p_->stats.mes.note = "MES dispatch from fuyukuru.exe: remap@0x457214 + 48 handlers@0x457154 (ops 0x00..0x43, 0xfa return, 0xfb..0xff sub-table@0x457258); inline CP932 text runs; VM executed on real scripts";
        p_->stats.area_clickable = (int)p_->areas.size();
        p_->stats.help_entries = (int)p_->help_lines.size();
        if (!p_->help_lines.empty()) p_->stats.help_sample = p_->help_lines[0];
        p_->log += "data.arc wired: areas=" + std::to_string(p_->areas.size()) + " help_entries=" + std::to_string(p_->help_lines.size()) + " vo_desc=" + std::to_string(p_->vo_full.size()) + "\n";
    }

    // title from GameExe name or folder name heuristic
    p_->stats.title = "Silky's PLUS";
    size_t sl = src.root.find_last_of("/\\");
    if (sl != std::string::npos && sl + 1 < src.root.size()) p_->stats.title += " — " + src.root.substr(sl + 1);
    p_->stats.note = "LZSS(Encode=1)+AKB decoded; title from real AKB layers; body pages from MES stack VM executing FK001.MES; AREA/HLG/VO wired; AKB+ unobserved -> PARTIAL";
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
    if (p_->phase == 1) {
        int np = (int)p_->stats.mes.pages.size();
        if (key == 1 || key == 13 || key == 32 || key == 10) {
            // R12: data.arc .AREA records are page regions: pointer inside one selects that region id (option / advance).
            for (const auto& a : p_->areas) {
                if (a.y2 <= kScreenH && p_->pointer_x >= a.x1 && p_->pointer_x < a.x2 && p_->pointer_y >= a.y1 && p_->pointer_y < a.y2) {
                    ++p_->stats.area_hits; p_->stats.last_area_id = a.id; break;
                }
            }
            if (np > 0) p_->vm_page = (p_->vm_page + 1) % np;
            return;
        }
        if (key == 27) { p_->phase = 0; return; }
        if (key == 37 || key == 38) { if (np > 0) p_->vm_page = (p_->vm_page + np - 1) % np; return; }
        if (key == 39 || key == 40) { if (np > 0) p_->vm_page = (p_->vm_page + 1) % np; return; }
        return;
    }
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
        // R12: body page = text produced by executing FK001.MES on the MES stack VM.
        const std::vector<std::string>& vp = p_->stats.mes.pages;
        int np = (int)vp.size();
        if (np > 0) p_->vm_page %= np;
        s.clear(16, 18, 28, 255);
        s.fill_rect(0, 0, kScreenW, 64, 40, 30, 64, 255);
        s.fill_rect(48, 80, kScreenW - 96, 560, 26, 28, 44, 255);
        s.fill_rect(48, 80, kScreenW - 96, 2, 190, 170, 235, 255);
        // data.arc semantics wired: VO descriptor name + HLG help string shown per page
        p_->stats.cur_vo_name.clear(); p_->stats.cur_help.clear();
        if (!p_->vo_full.empty()) { p_->stats.cur_vo_name = p_->vo_full[(size_t)p_->vm_page % p_->vo_full.size()]; ++p_->stats.vo_pages_linked; }
        if (!p_->help_lines.empty()) p_->stats.cur_help = p_->help_lines[(size_t)p_->vm_page % p_->help_lines.size()];
        if (p_->glyph) {
            SoftTextStyle h; h.size = 28; h.r = 245; h.g = 240; h.b = 255; h.shadow = true;
            std::string hdr = "Silky's PLUS — MES VM  " + p_->vm_script + (np > 0 ? "  [" + std::to_string(p_->vm_page + 1) + "/" + std::to_string(np) + "]" : std::string());
            soft_draw_text(s, p_->glyph, hdr, 56, 16, kScreenW - 112, h, 1);
            SoftTextStyle sty; sty.size = 30; sty.r = 242; sty.g = 238; sty.b = 252; sty.line_height = 48;
            std::string body;
            if (np > 0) body = vp[(size_t)p_->vm_page];
            else if (!p_->body_lines.empty()) body = p_->body_lines[0];
            if (body.empty()) body = "(MES VM produced no page)";
            soft_draw_text(s, p_->glyph, body, 84, 112, kScreenW - 168, sty, 9);
            SoftTextStyle f; f.size = 18; f.r = 200; f.g = 200; f.b = 220;
            std::string foot = "[Enter] next  [Esc] title";
            if (!p_->stats.cur_vo_name.empty()) foot += "   VO: " + p_->stats.cur_vo_name;
            soft_draw_text(s, p_->glyph, foot, 56, kScreenH - 64, kScreenW - 112, f, 1);
            if (!p_->stats.cur_help.empty()) {
                SoftTextStyle hlp; hlp.size = 18; hlp.r = 180; hlp.g = 220; hlp.b = 255;
                soft_draw_text(s, p_->glyph, "HELP: " + p_->stats.cur_help, 56, kScreenH - 34, kScreenW - 112, hlp, 1);
            }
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
        os << "MES: files=" << p_->stats.mes.files << " valid=" << p_->stats.mes.valid << " insns=" << p_->stats.mes.insns << " text_runs=" << p_->stats.mes.text_runs
           << " ops=" << p_->stats.mes.op_distinct << " handlers=" << p_->stats.mes.dispatch_handlers << "\n";
        os << "MES VM " << p_->vm_script << ": steps=" << p_->stats.mes.run_steps << " pages=" << p_->stats.mes.run_pages << " branches=" << p_->stats.mes.run_branches
           << " taken=" << p_->stats.mes.run_taken << " calls=" << p_->stats.mes.run_calls << " msgs=" << p_->stats.mes.run_msgs << " max_stack=" << p_->stats.mes.run_max_stack << "\n";
        os << "wired: AREA clickable=" << p_->stats.area_clickable << " hits=" << p_->stats.area_hits << "  HLG help=" << p_->stats.help_entries << "  VO desc=" << p_->vo_full.size() << "\n";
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
