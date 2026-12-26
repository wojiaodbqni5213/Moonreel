// VGEmu core — WillPlus / AdvHD engine adapter (read-only, overlay-first).
// Format facts derived from the shipped data files; WS2 V3 operand layouts
// follow the MIT-licensed VNTranslationTools documentation (Copyright (c)
// 2021 arcusmaximus). No third-party code is copied, no executable
// protection is bypassed.
#include "vgemu/advhd_engine.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <set>
#include <sstream>

#include "vgemu/fsutil.h"
#include "vgemu/game_config.h"
#include "vgemu/io64.h"
#include "vgemu/png.h"

namespace vgemu {
namespace {

// Per-game external text settings (vgemu_config.json > env > auto). Set in
// AdvhdEngine::start; only consulted for explicit encoding requests so the
// engine's default CP932 / .lng paths stay untouched.
const VgemuConfig* g_advhd_text_cfg = nullptr;
int g_cfg_encoding_used = 0;
int g_cfg_decode_failed = 0;

inline uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
inline uint32_t rd32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
inline int32_t rdi32(const uint8_t* p) { return (int32_t)rd32(p); }
inline float rdf32(const uint8_t* p) { float f; std::memcpy(&f, p, 4); return f; }
inline double rdf64(const uint8_t* p) { double d; std::memcpy(&d, p, 8); return d; }

std::string lower_ascii(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}

std::string upper_ascii(std::string s) {
    for (char& c : s)
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    return s;
}

// CP932 / UTF-16 helpers ------------------------------------------------------
std::string cp932_fallback(const std::string& bytes) {
    // Minimal printable-ASCII + half-width katakana fallback when iconv is not
    // available. Multi-byte sequences are passed through as '?'.
    std::string out;
    for (size_t i = 0; i < bytes.size();) {
        uint8_t c = (uint8_t)bytes[i];
        if (c < 0x80) {
            out.push_back((char)c);
            ++i;
        } else if (c >= 0xA1 && c <= 0xDF) {
            uint32_t cp = 0xFF61 + (c - 0xA1);
            out.push_back((char)(0xEF)); out.push_back((char)(0xBD + ((cp - 0xFF61) >> 6)));
            out.push_back((char)(0x80 + ((cp - 0xFF61) & 0x3F)));
            ++i;
        } else {
            out.push_back('?');
            i += (c >= 0x81 && c <= 0x9F) || (c >= 0xE0 && c <= 0xFC) ? 2 : 1;
        }
    }
    return out;
}

}  // namespace

std::string advhd_cp932_to_utf8(const std::string& bytes) {
    if (bytes.empty()) return {};
    if (g_advhd_text_cfg && g_advhd_text_cfg->text.has_encoding) {
        // Explicit vgemu_config.json / VGEMU_TEXT_ENCODING wins (strict: on
        // failure return empty instead of silently falling back to CP932).
        std::string out, derr;
        TextEncoding used = TextEncoding::Unknown;
        if (game_config_decode_text(*g_advhd_text_cfg, (const uint8_t*)bytes.data(), bytes.size(), out, &used, &derr)) {
            ++g_cfg_encoding_used;
            return out;
        }
        ++g_cfg_decode_failed;
        return {};
    }
    bool ascii = true;
    for (unsigned char c : bytes) if (c >= 0x80) { ascii = false; break; }
    if (ascii) return bytes;
    TextEncoding used = TextEncoding::Unknown;
    std::string decoded = decode_text_to_utf8((const uint8_t*)bytes.data(), bytes.size(), &used, TextEncoding::Cp932);
    if (!decoded.empty()) return decoded;
    return cp932_fallback(bytes);
}

std::string advhd_utf16le_to_utf8(const uint8_t* data, size_t size) {
    std::string out;
    out.reserve(size);
    for (size_t i = 0; i + 1 < size; i += 2) {
        uint32_t cp = rd16(data + i);
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 3 < size) {
            uint32_t lo = rd16(data + i + 2);
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                i += 2;
            }
        }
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
    return out;
}

// ---------------------------------------------------------------------------
// ARC parse
// ---------------------------------------------------------------------------
bool advhd_arc_parse(const uint8_t* data, size_t size, uint64_t file_size, AdvhdArcInfo& out,
                     std::string* err) {
    auto fail = [&](const std::string& m) {
        if (err) *err = m;
        return false;
    };
    out = AdvhdArcInfo{};
    out.file_size = file_size;
    if (!data || size < 16) return fail("advhd arc: truncated header");
    uint32_t count = rd32(data + 0);
    uint32_t index_size = rd32(data + 4);
    uint32_t first_size = rd32(data + 8);
    if (count == 0 || count > 2000000u) return fail("advhd arc: bad entry count");
    if (index_size < 8 || (uint64_t)16 + index_size > file_size) return fail("advhd arc: bad directory size");
    if (size < (size_t)(16 + index_size)) return fail("advhd arc: directory bytes not supplied");
    out.index_size = index_size;
    out.first_size = first_size;
    out.data_base = index_size;  // relative to the directory: 16 + index_size - 8
    uint64_t base = (uint64_t)16 + index_size - 8;
    size_t pos = 16;
    const size_t dir_end = (size_t)16 + index_size;
    auto read_name = [&](std::string& name) -> bool {
        size_t j = pos;
        while (j + 1 < dir_end && !(data[j] == 0 && data[j + 1] == 0)) j += 2;
        if (j + 1 >= dir_end) return false;
        name = advhd_utf16le_to_utf8(data + pos, j - pos);
        pos = j + 2;
        return true;
    };
    out.entries.reserve(count);
    for (uint32_t i = 0; i + 1 < count; ++i) {
        AdvhdArcEntry e;
        if (!read_name(e.name)) return fail("advhd arc: unterminated entry name");
        if (pos + 8 > dir_end) return fail("advhd arc: entry record past directory");
        uint32_t sz = rd32(data + pos);
        uint32_t of = rd32(data + pos + 4);
        pos += 8;
        uint64_t phys = base + of;
        if (phys + sz > file_size) return fail("advhd arc: entry outside file");
        e.size = sz;
        e.offset = phys;  // 64-bit (base + 32-bit relative offset); >4GiB archives safe
        out.entries.push_back(std::move(e));
    }
    {
        AdvhdArcEntry e;
        if (!read_name(e.name)) return fail("advhd arc: unterminated final entry name");
        if (pos != (size_t)base) return fail("advhd arc: final record does not end at the data base");
        e.size = first_size;
        e.offset = base;
        if (base + first_size > file_size) return fail("advhd arc: final entry outside file");
        out.entries.push_back(std::move(e));
    }
    // Verify the members tile [base, file_size) exactly once.
    std::vector<std::pair<uint64_t, uint64_t>> ranges;
    ranges.reserve(out.entries.size());
    for (const auto& e : out.entries) ranges.emplace_back((uint64_t)e.offset, (uint64_t)e.offset + e.size);
    std::sort(ranges.begin(), ranges.end());
    uint64_t cursor = base;
    for (const auto& r : ranges) {
        if (r.first != cursor) return fail("advhd arc: non-contiguous member layout");
        cursor = r.second;
    }
    if (cursor != file_size) return fail("advhd arc: members do not cover the file");
    if (err) err->clear();
    return true;
}

void advhd_ror2(const uint8_t* in, size_t n, std::vector<uint8_t>& out) {
    out.resize(n);
    for (size_t i = 0; i < n; ++i) {
        uint8_t b = in[i];
        out[i] = (uint8_t)((b >> 2) | (b << 6));
    }
}

// ---------------------------------------------------------------------------
// WS2 decoding — operand layout table (V3)
// ---------------------------------------------------------------------------
namespace {
struct OpLayout {
    uint8_t op;
    const char* tpl;
};
// WS2 operand schemas: layout facts from VNTranslationTools AdvHd
// (MIT, Copyright (c) 2021 arcusmaximus); see ref notes in the report.
const OpLayout kWs2V3[] = {
   {0x00, ""}, {0x01, "bhfaa"}, {0x02, "a"}, {0x04, "s"}, {0x05, ""}, {0x06, "a"}, {0x07, "s"}, {0x08, "b"},
   {0x09, "bhf"}, {0x0A, "hf"}, {0x0B, "hb"}, {0x0C, "hbh*"}, {0x0D, "hhf"}, {0x0E, "hhb"}, {0x0F, "b"},
   {0x11, "sbf"}, {0x12, "sbs"}, {0x13, ""}, {0x14, "issb"}, {0x15, "sb"}, {0x16, "bb"}, {0x17, ""},
   {0x18, "bs"}, {0x19, ""}, {0x1A, "s"}, {0x1B, "b"}, {0x1C, "sshb"}, {0x1D, "h"}, {0x1E, "ssffhhbf"},
   {0x1F, "sf"}, {0x20, "sfh"}, {0x21, "shhh"}, {0x22, "sb"}, {0x28, "ssffhhbhhbf"}, {0x29, "sf"},
   {0x2A, "sfh"}, {0x2B, "s"}, {0x2C, "s"}, {0x2D, "sb"}, {0x2E, ""}, {0x2F, "shf"}, {0x32, "s"},
   {0x33, "ssbb"}, {0x34, "ssbb"}, {0x35, "ssbbb"}, {0x36, "sfffffffbb"}, {0x37, "s"}, {0x38, "sb"},
   {0x39, "sbbh*"}, {0x3A, "sbb"}, {0x3B, "sshhhffffffff"}, {0x3C, "s"}, {0x3D, "h"}, {0x3E, ""},
   {0x3F, "s*"}, {0x40, "ssb"}, {0x41, "sb"}, {0x42, "sh"}, {0x43, "s"}, {0x44, "ssb"}, {0x45, "shffff"},
   {0x46, "shbffff"}, {0x47, "sshbbfffffhf"}, {0x48, "sshbbs"}, {0x49, "sss"}, {0x4A, "ss"},
   {0x4B, "shhffff"}, {0x4C, "shhbffff"}, {0x4D, "sshhbbfffffhf"}, {0x4E, "sshhbbs"}, {0x4F, "sshs"},
   {0x50, "ssh"}, {0x51, "sshfb"}, {0x52, "ssfhfbs"}, {0x53, "ss"}, {0x54, "sss"}, {0x55, "ss"},
   {0x56, "sbhfffffffffffbffffbhshssf"}, {0x57, "sh"}, {0x58, "ss"}, {0x59, "ssh"}, {0x5A, "sh*"},
   {0x5B, "shb"}, {0x5C, "s"}, {0x5D, "ssb"}, {0x5E, "sff"}, {0x5F, "s"}, {0x60, "hhhh"}, {0x61, "bffff"},
   {0x62, "s"}, {0x63, "sb"}, {0x64, "b"}, {0x65, "hbffbs"}, {0x66, "s"}, {0x67, "bbhfffffb"}, {0x68, "b"},
   {0x69, "sbbfffffhf"}, {0x6A, "shbbs"}, {0x6B, "ss"}, {0x6C, "sff"}, {0x6E, "ss"}, {0x6F, "s"},
   {0x70, "sh"}, {0x71, ""}, {0x72, "shhs"}, {0x73, "ssh"}, {0x74, "ss"}, {0x75, "ss"}, {0x78, "ssbbb"},
   {0x79, "ssf"}, {0x7A, "ssfbbs"}, {0x7B, "ss"}, {0x7C, "ssf"}, {0x7D, "sf"}, {0x7E, "s"}, {0x7F, "sfffff"},
   {0x80, "s"}, {0x81, "sbsffb"}, {0x82, "ssf"}, {0x83, "ssff"}, {0x84, "sssfhf"}, {0x85, "ssbf"},
   {0x86, "sfff"}, {0x87, "sf"}, {0x88, "sssfhf"}, {0x8C, "sssbb"}, {0x8D, "issbbs"}, {0x8E, "issbbs"},
   {0x8F, "ss"}, {0x90, "s"}, {0x96, "hffff"}, {0x97, "hbffff"}, {0x98, "shbbfffffhf"}, {0x99, "shbbs"},
   {0x9A, ""}, {0x9B, "s"}, {0x9C, "ss"}, {0x9D, "s"}, {0x9E, "sb"}, {0x9F, "sb"}, {0xC8, ""},
   {0xC9, "sshhhh"}, {0xCA, "ss"}, {0xCB, "sbb"}, {0xCC, ""}, {0xCD, "sssssfb"}, {0xCE, "b"}, {0xCF, "ssf"},
   {0xD0, "sh"}, {0xD1, "sh"}, {0xD2, "s"}, {0xD3, "s"}, {0xD4, "shh"}, {0xE6, "ii"}, {0xE7, ""}, {0xE8, ""},
   {0xF0, "b"}, {0xF8, ""}, {0xF9, "bs"}, {0xFA, ""}, {0xFB, "b"}, {0xFC, "h"}, {0xFD, ""}, {0xFE, "s"},
   {0xFF, ""},
};

// Older operand-layout families (V1/V2): same source/license facts as V3 above.
const OpLayout kWs2V1[] = {
    {0x00, ""}, {0x01, "bhfaa"}, {0x02, "a"}, {0x04, "s"}, {0x05, ""}, {0x06, "a"}, {0x07, "s"}, {0x08, "b"}, {0x09, "bhf"}, {0x0A, "hf"},
    {0x0B, "hb"}, {0x0C, "hbh*"}, {0x0D, "hhf"}, {0x0E, "hhb"}, {0x0F, "b"}, {0x11, "sf"}, {0x12, "sbs"}, {0x13, ""}, {0x14, "iss"}, {0x15, "s"},
    {0x16, "b"}, {0x17, ""}, {0x18, "bs"}, {0x19, ""}, {0x1A, "s"}, {0x1B, "b"}, {0x1C, "ssh"}, {0x1D, "h"}, {0x1E, "ssffhhb"}, {0x1F, "sf"},
    {0x20, "sfh"}, {0x21, "shhh"}, {0x22, "sb"}, {0x28, "ssffhhbhhb"}, {0x29, "sf"}, {0x2A, "sfh"}, {0x2B, "s"}, {0x2C, "s"}, {0x2D, "sb"},
    {0x2E, ""}, {0x2F, "shf"}, {0x32, "s"}, {0x33, "ssbb"}, {0x34, "ssbb"}, {0x35, "ssbbb"}, {0x36, "sfffffffbb"}, {0x37, "s"}, {0x38, "sb"},
    {0x39, "sbbh*"}, {0x3A, "sbb"}, {0x3B, "sshhhffffffff"}, {0x3C, "s"}, {0x3D, "h"}, {0x3E, ""}, {0x3F, "s*"}, {0x40, "ssb"}, {0x41, "sb"},
    {0x42, "sh"}, {0x43, "s"}, {0x44, "ssb"}, {0x45, "shffff"}, {0x46, "shbffff"}, {0x47, "sshbbfffffhf"}, {0x48, "sshbbs"}, {0x49, "sss"},
    {0x4A, "ss"}, {0x4B, "shhffff"}, {0x4C, "shhbffff"}, {0x4D, "sshhbbfffffhf"}, {0x4E, "sshhbbs"}, {0x4F, "sshs"}, {0x50, "ssh"}, {0x51, "sshfb"},
    {0x52, "ssfhfbs"}, {0x53, "ss"}, {0x54, "sss"}, {0x55, "ss"}, {0x56, "sbhfffffffffffbffffbhshssf"}, {0x57, "sh"}, {0x58, "ss"}, {0x59, "ssh"},
    {0x5A, "sh*"}, {0x5B, "shb"}, {0x5C, "s"}, {0x5D, "ssb"}, {0x5E, "sff"}, {0x64, "b"}, {0x65, "hbffbs"}, {0x66, "s"}, {0x67, "bbhfffffb"},
    {0x68, "b"}, {0x6E, "ss"}, {0x6F, "s"}, {0x70, "sh"}, {0x71, ""}, {0x72, "shhs"}, {0x73, "ssh"}, {0xFA, ""}, {0xFB, "b"}, {0xFC, "h"}, {0xFD, ""},
    {0xFE, "s"}, {0xFF, ""},
};
const OpLayout kWs2V2[] = {
    {0x00, ""}, {0x01, "bhfaa"}, {0x02, "a"}, {0x04, "s"}, {0x05, ""}, {0x06, "a"}, {0x07, "s"}, {0x08, "b"}, {0x09, "bhf"}, {0x0A, "hf"},
    {0x0B, "hb"}, {0x0C, "hbh*"}, {0x0D, "hhf"}, {0x0E, "hhb"}, {0x0F, "b"}, {0x11, "sf"}, {0x12, "sbs"}, {0x13, ""}, {0x14, "iss"}, {0x15, "s"},
    {0x16, "b"}, {0x17, ""}, {0x18, "bs"}, {0x19, ""}, {0x1A, "s"}, {0x1B, "b"}, {0x1C, "sshb"}, {0x1D, "h"}, {0x1E, "ssffhhb"}, {0x1F, "sf"},
    {0x20, "sfh"}, {0x21, "shhh"}, {0x22, "sb"}, {0x28, "ssffhhbhhb"}, {0x29, "sf"}, {0x2A, "sfh"}, {0x2B, "s"}, {0x2C, "s"}, {0x2D, "sb"},
    {0x2E, ""}, {0x2F, "shf"}, {0x32, "s"}, {0x33, "ssbb"}, {0x34, "ssbb"}, {0x35, "ssbbb"}, {0x36, "sfffffffbb"}, {0x37, "s"}, {0x38, "sb"},
    {0x39, "sbbh*"}, {0x3A, "sbb"}, {0x3B, "sshhhffffffff"}, {0x3C, "s"}, {0x3D, "h"}, {0x3E, ""}, {0x3F, "s*"}, {0x40, "ssb"}, {0x41, "sb"},
    {0x42, "sh"}, {0x43, "s"}, {0x44, "ssb"}, {0x45, "shffff"}, {0x46, "shbffff"}, {0x47, "sshbbfffffhf"}, {0x48, "sshbbs"}, {0x49, "sss"},
    {0x4A, "ss"}, {0x4B, "shhffff"}, {0x4C, "shhbffff"}, {0x4D, "sshhbbfffffhf"}, {0x4E, "sshhbbs"}, {0x4F, "sshs"}, {0x50, "ssh"}, {0x51, "sshfb"},
    {0x52, "ssfhfbs"}, {0x53, "ss"}, {0x54, "sss"}, {0x55, "ss"}, {0x56, "sbhfffffffffffbffffbhshssf"}, {0x57, "sh"}, {0x58, "ss"}, {0x59, "ssh"},
    {0x5A, "sh*"}, {0x5B, "shb"}, {0x5C, "s"}, {0x5D, "ssb"}, {0x5E, "sff"}, {0x5F, "s"}, {0x60, "hhhh"}, {0x61, "bffff"}, {0x62, "s"}, {0x63, "sb"},
    {0x64, "b"}, {0x65, "hbffbs"}, {0x66, "s"}, {0x67, "bbhfffffb"}, {0x68, "b"}, {0x69, "sbbfffffhf"}, {0x6A, "shbbs"}, {0x6E, "ss"}, {0x6F, "s"},
    {0x70, "sh"}, {0x71, ""}, {0x72, "shhs"}, {0x73, "ssh"}, {0x74, "ss"}, {0x75, "ss"}, {0x78, "ssbb"}, {0x79, "ssf"}, {0x7A, "ssfbbs"},
    {0x7B, "ss"}, {0x7C, "ssf"}, {0x7D, "sf"}, {0x7E, "s"}, {0xC8, ""}, {0xC9, "sshhh"}, {0xCA, "ss"}, {0xCB, "sbb"}, {0xCC, ""}, {0xCD, "sssssfb"},
    {0xCE, "b"}, {0xCF, "ssf"}, {0xD0, "sh"}, {0xD1, "sh"}, {0xD2, "s"}, {0xD3, "s"}, {0xD4, "shh"}, {0xF8, ""}, {0xF9, "bs"}, {0xFA, ""},
    {0xFB, "b"}, {0xFC, "h"}, {0xFD, ""}, {0xFE, "s"}, {0xFF, ""},
};

struct Ws2Decoder {
    const uint8_t* d = nullptr;
    size_t n = 0, at = 0;
    AdvhdProgram* prog = nullptr;
    int version = 3;
    std::string error;
    std::vector<AdvhdOperand> str_pool_owner;  // unused; strings live in operands

    bool take(size_t k) {
        if (at + k > n) { error = "truncated WS2 operand"; return false; }
        return true;
    }
    bool read_operand(char kind, AdvhdOperand& out) {
        switch (kind) {
            case 'b':
                if (!take(1)) return false;
                out.kind = AdvhdOperand::Byte; out.i = d[at++]; return true;
            case 'h':
                if (!take(2)) return false;
                out.kind = AdvhdOperand::Short; out.i = (int16_t)rd16(d + at); at += 2; return true;
            case 'i':
                if (!take(4)) return false;
                out.kind = AdvhdOperand::Int; out.i = rdi32(d + at); at += 4; return true;
            case 'f':
                if (!take(4)) return false;
                out.kind = AdvhdOperand::Float; out.f = rdf32(d + at); out.i = (int64_t)out.f; at += 4; return true;
            case 'a':
                if (!take(4)) return false;
                out.kind = AdvhdOperand::Addr; out.i = (uint32_t)rd32(d + at); at += 4; return true;
            case 's': {
                size_t start = at;
                while (at < n && d[at] != 0) {
                    if (at - start > (1u << 20)) { error = "unterminated WS2 string"; return false; }
                    ++at;
                }
                if (at >= n) { error = "unterminated WS2 string"; return false; }
                out.kind = AdvhdOperand::Str;
                out.off = (uint32_t)start;
                out.s.assign((const char*)d + start, at - start);
                ++at;
                return true;
            }
            default:
                error = "unknown WS2 operand layout";
                return false;
        }
    }
    bool read_operands(const char* tpl, std::vector<AdvhdOperand>& out) {
        for (size_t i = 0; tpl[i]; ++i) {
            char kind = tpl[i];
            if (tpl[i + 1] == '*') {
                ++i;
                if (!take(1)) return false;
                uint8_t count = d[at++];
                AdvhdOperand arr;
                arr.kind = AdvhdOperand::Array;
                arr.arr.reserve(count);
                for (uint8_t k = 0; k < count; ++k) {
                    AdvhdOperand item;
                    if (!read_operand(kind, item)) return false;
                    arr.arr.push_back(std::move(item));
                }
                out.push_back(std::move(arr));
            } else {
                AdvhdOperand item;
                if (!read_operand(kind, item)) return false;
                out.push_back(std::move(item));
            }
        }
        return true;
    }
    bool read_instruction(bool choice_body, AdvhdInstruction& out, int depth) {
        if (depth > 8) { error = "WS2 choice recursion too deep"; return false; }
        if (at >= n) { error = "WS2 instruction past end"; return false; }
        out.pc = (uint32_t)at;
        out.opcode = d[at++];
        const char* tpl = advhd_opcode_layout_version(version, out.opcode);
        if (!tpl) {
            char buf[96];
            std::snprintf(buf, sizeof(buf), "unknown WS2 opcode 0x%02x at pc=0x%x", out.opcode, (unsigned)out.pc);
            error = buf;
            return false;
        }
        if (!read_operands(tpl, out.ops)) return false;
        if (out.opcode == 0x0F && choice_body) {
            if (out.ops.empty() || out.ops[0].kind != AdvhdOperand::Byte) { error = "WS2 choice count"; return false; }
            int count = (int)out.ops[0].i;
            for (int k = 0; k < count; ++k) {
                AdvhdChoice c;
                if (!read_operands("hsbh", c.ops)) return false;
                c.continuation = std::make_shared<AdvhdInstruction>();
                if (!read_instruction(false, *c.continuation, depth + 1)) return false;
                out.choices.push_back(std::move(c));
            }
        }
        out.next = (uint32_t)at;
        return true;
    }
};
}  // namespace

const char* advhd_opcode_layout_version(int version, uint8_t opcode) {
    const OpLayout* tab = kWs2V3;
    size_t count = sizeof(kWs2V3) / sizeof(kWs2V3[0]);
    if (version == 2) { tab = kWs2V2; count = sizeof(kWs2V2) / sizeof(kWs2V2[0]); }
    else if (version == 1) { tab = kWs2V1; count = sizeof(kWs2V1) / sizeof(kWs2V1[0]); }
    size_t lo = 0, hi = count;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (tab[mid].op == opcode) return tab[mid].tpl;
        if (tab[mid].op < opcode) lo = mid + 1; else hi = mid;
    }
    return nullptr;
}

const char* advhd_opcode_layout(uint8_t opcode) { return advhd_opcode_layout_version(3, opcode); }

bool advhd_ws2_decode_versioned(const uint8_t* raw, size_t size, AdvhdProgram& out, int version,
                                std::string* err) {
    out = AdvhdProgram{};
    out.ws2_version = version;
    if (!raw || size < 17) {
        out.error = "WS2 script too small";
        if (err) *err = out.error;
        return false;
    }
    advhd_ror2(raw, size, out.code);
    const uint8_t* d = out.code.data();
    size_t n = out.code.size();
    out.trailer = rd32(d + n - 8);
    // Raw tail (not ROR2-ed) is plaintext [u32 messages][u32 choice entries].
    out.raw_tail_messages = rd32(raw + n - 8);
    out.raw_tail_choices = rd32(raw + n - 4);
    Ws2Decoder dec;
    dec.d = d; dec.n = n; dec.prog = &out; dec.version = version;
    size_t limit = n - 8;
    // The opcode 0x0F choice bodies make the byte boundary slightly fuzzy for
    // a naive "until limit" loop only when a continuation straddles it; the
    // streams here never do, but stop cleanly if the decoder reaches limit.
    while (dec.at < limit) {
        if (out.ins.size() > 1000000) { dec.error = "WS2 instruction budget"; break; }
        AdvhdInstruction ins;
        if (!dec.read_instruction(true, ins, 0)) break;
        out.by_pc[ins.pc] = out.ins.size();
        out.ins.push_back(std::move(ins));
    }
    if (!dec.error.empty() || dec.at != limit) {
        out.ok = false;
        out.error = dec.error.empty() ? "WS2 decode did not end on the trailer boundary" : dec.error;
        out.ins.clear();
        out.by_pc.clear();
        if (err) *err = out.error;
        return false;
    }
    // Text slots in playback order: every 0x14 takes one slot, every 0x0F
    // entry takes one slot; the zh-CN .lng companion is indexed by slot.
    out.ins_slot.assign(out.ins.size(), -1);
    int slot = 0;
    for (size_t i = 0; i < out.ins.size(); ++i) {
        const AdvhdInstruction& ii = out.ins[i];
        if (ii.opcode == 0x14) out.ins_slot[i] = slot++;
        else if (ii.opcode == 0x0F) { out.ins_slot[i] = slot; slot += (int)ii.choices.size(); }
    }
    out.slot_count = slot;
    out.ok = true;
    if (err) err->clear();
    return true;
}

bool advhd_ws2_decode(const uint8_t* raw, size_t size, AdvhdProgram& out, std::string* err) {
    // Auto-detect the layout family: modern builds decode as V3; older AdvHD
    // releases (ARIA 2014 etc.) use V2/V1. First family that lands exactly on
    // the trailer boundary wins.
    std::string last_err;
    for (int v : {3, 2, 1}) {
        if (advhd_ws2_decode_versioned(raw, size, out, v, &last_err)) return true;
    }
    if (err) *err = last_err;
    return false;
}

const AdvhdInstruction* advhd_program_at(const AdvhdProgram& program, uint32_t pc) {
    auto it = program.by_pc.find(pc);
    if (it == program.by_pc.end()) return nullptr;
    return &program.ins[it->second];
}

// ---------------------------------------------------------------------------
// PNAP container (SysGraphic.arc / Chip4.arc)
// ---------------------------------------------------------------------------
bool advhd_pna_parse(const uint8_t* data, size_t size, AdvhdPna& out, std::string* err) {
    auto fail = [&](const std::string& m) {
        if (err) *err = m;
        return false;
    };
    out = AdvhdPna{};
    if (!data || size < 20 || std::memcmp(data, "PNAP", 4) != 0) return fail("not a PNAP container");
    out.header = rd32(data + 4);
    out.canvas_w = rd32(data + 8);
    out.canvas_h = rd32(data + 12);
    uint32_t count = rd32(data + 16);
    if (count > 65536u) return fail("PNAP record count too large");
    if ((uint64_t)20 + (uint64_t)count * 40 > size) return fail("PNAP record table truncated");
    size_t cursor = 20 + (size_t)count * 40;
    std::vector<int> groups;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* rec = data + 20 + (size_t)i * 40;
        int32_t kind = rdi32(rec + 0);
        if (kind == 1) { groups.push_back((int)i); continue; }
        if (kind == 2) {
            if (groups.empty()) return fail("PNAP group close without open");
            groups.pop_back();
            continue;
        }
        if (kind != 0) return fail("PNAP record kind unknown");
        int32_t len = rdi32(rec + 36);
        if (len < 0 || cursor + (size_t)len > size) return fail("PNAP payload truncated");
        AdvhdPnaPart p;
        p.index = (int)i;
        p.id = rdi32(rec + 4);
        p.x = rdi32(rec + 8);
        p.y = rdi32(rec + 12);
        p.w = (uint32_t)rdi32(rec + 16);
        p.h = (uint32_t)rdi32(rec + 20);
        p.opacity = rdf64(rec + 28);
        if (!std::isfinite(p.opacity)) p.opacity = 1.0;
        p.depth = (int)groups.size();
        p.png_offset = cursor;
        p.png_length = (size_t)len;
        if (len > 0) { out.parts.push_back(p); cursor += (size_t)len; }
    }
    if (!groups.empty()) return fail("PNAP group left open");
    if (err) err->clear();
    return true;
}

// ---------------------------------------------------------------------------
// zh-CN language pack .lng container
// ---------------------------------------------------------------------------
bool advhd_lng_parse(const uint8_t* raw, size_t size, AdvhdLng& out, std::string* err) {
    out = AdvhdLng{};
    auto fail = [&](const std::string& m) { out.error = m; if (err) *err = m; return false; };
    if (!raw || size < 8) return fail("lng: too small");
    uint32_t count = rd32(raw);
    if (count == 0 || count > 1000000u) return fail("lng: bad count");
    if ((uint64_t)4 + (uint64_t)count * 2 > size) return fail("lng: length table truncated");
    out.count = count;
    out.lengths.resize(count);
    uint64_t payload_bytes = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint16_t len = rd16(raw + 4 + (size_t)i * 2);
        if (len < 2 || (len & 1)) return fail("lng: bad entry length");
        out.lengths[i] = len;
        payload_bytes += len;
    }
    const uint64_t data_off = 4 + (uint64_t)count * 2;
    if (data_off + payload_bytes != size) return fail("lng: payload size mismatch");
    out.payload_bytes = (size_t)payload_bytes;
    // Single-byte XOR key: the byte that turns every entry's trailing UTF-16
    // NUL pair (00 00) into zero. Nightmare x Sisters key = 0xE4.
    const uint8_t* payload = raw + data_off;
    uint64_t first_end = (uint64_t)out.lengths[0];
    uint8_t key = payload[first_end - 1];
    if (payload[first_end - 2] != key) return fail("lng: terminator is not a uniform NUL pair");
    out.xor_key = key;
    out.texts.reserve(count);
    std::vector<uint8_t> tmp;
    uint64_t at = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint16_t len = out.lengths[i];
        const uint8_t* seg = payload + at;
        if (seg[len - 2] != key || seg[len - 1] != key) return fail("lng: entry terminator mismatch");
        tmp.resize(len - 2);
        for (size_t k = 0; k + 2 < len; ++k) tmp[k] = (uint8_t)(seg[k] ^ key);
        out.texts.push_back(advhd_utf16le_to_utf8(tmp.data(), tmp.size()));
        at += len;
    }
    out.ok = true;
    if (err) err->clear();
    return true;
}

// PTF font container: [u32 unpacked size][LZSS stream]; unpacked bytes are
// XOR-ed with the game key to yield OpenType (OTTO) / TrueType (glyf) bytes.
// LZSS facts per GalRev docs (no code copied): flag bits LSB-first; bit=1
// literal; bit=0 two-byte match: dist=(b1>>4)+16*b0, len=(b1&0xF)+2 in a
// 0x1000 ring; write pointer starts at 1 and the ring holds XOR-ed bytes.
bool advhd_ptf_decode(const uint8_t* raw, size_t size, uint8_t xor_key, std::vector<uint8_t>& font_out,
                      uint32_t* declared_size, std::string* err) {
    font_out.clear();
    auto fail = [&](const std::string& m) { if (err) *err = m; return false; };
    if (!raw || size < 8) return fail("ptf: too small");
    uint32_t usize = rd32(raw);
    if (declared_size) *declared_size = usize;
    if (usize < 1024 || usize > (256u << 20)) return fail("ptf: implausible unpacked size");
    const uint8_t* src = raw + 4;
    size_t n = size - 4;
    size_t i = 0;
    std::vector<uint8_t> ring(0x1000, 0);
    uint32_t wp = 1;
    font_out.reserve(usize);
    while (font_out.size() < usize && i < n) {
        uint8_t flag = src[i++];
        for (int bit = 0; bit < 8 && font_out.size() < usize; ++bit) {
            if (flag & (1u << bit)) {
                if (i >= n) break;
                uint8_t b = src[i++];
                ring[wp & 0xfff] = b;
                font_out.push_back(b);
                ++wp;
            } else {
                if (i + 1 >= n) break;
                uint8_t b0 = src[i], b1 = src[i + 1];
                i += 2;
                // 12-bit ring source index (absolute in the 0x1000 window;
                // verified against the OTF table directory + fontTools).
                uint32_t sidx = 16u * (uint32_t)b0 + (uint32_t)(b1 >> 4);
                uint32_t len = (uint32_t)(b1 & 0x0F) + 2u;
                for (uint32_t k = 0; k < len && font_out.size() < usize; ++k) {
                    uint8_t b = ring[(sidx + k) & 0xfff];
                    ring[wp & 0xfff] = b;
                    font_out.push_back(b);
                    ++wp;
                }
            }
        }
    }
    if (font_out.size() != usize) return fail("ptf: unpacked size mismatch");
    for (uint8_t& b : font_out) b = (uint8_t)(b ^ xor_key);
    if (err) err->clear();
    return true;
}

std::string advhd_sfnt_family_name(const uint8_t* f, size_t n) {
    if (!f || n < 12) return {};
    auto be16 = [](const uint8_t* p) -> uint16_t { return (uint16_t)((p[0] << 8) | p[1]); };
    auto be32 = [](const uint8_t* p) -> uint32_t { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; };
    uint16_t num_tables = be16(f + 4);
    if ((uint64_t)12 + (uint64_t)num_tables * 16 > n) return {};
    const uint8_t* name = nullptr;
    size_t name_len = 0;
    for (uint16_t t = 0; t < num_tables; ++t) {
        const uint8_t* rec = f + 12 + (size_t)t * 16;
        if (std::memcmp(rec, "name", 4) == 0) {
            uint32_t off = be32(rec + 8), len = be32(rec + 12);
            if ((uint64_t)off + len <= n) { name = f + off; name_len = len; }
            break;
        }
    }
    if (!name || name_len < 6) return {};
    uint16_t count = be16(name + 2), str_off = be16(name + 4);
    std::string best;
    for (uint16_t r = 0; r < count; ++r) {
        const uint8_t* rp = name + 6 + (size_t)r * 12;
        if ((size_t)(rp - name) + 12 > name_len) break;
        uint16_t platform = be16(rp), lang = be16(rp + 4), name_id = be16(rp + 6), len = be16(rp + 8), off = be16(rp + 10);
        if (name_id != 1 && name_id != 4 && name_id != 16) continue;
        if (platform != 3 && platform != 0) continue;
        if ((uint64_t)str_off + off + len > name_len) continue;
        std::string val;
        if (platform == 3) {
            for (size_t k = 0; k + 1 < len; k += 2) {
                uint32_t cp = (uint32_t)((name[str_off + off + k] << 8) | name[str_off + off + k + 1]);
                if (cp < 0x80) val.push_back((char)cp);
                else if (cp < 0x800) { val.push_back((char)(0xC0 | (cp >> 6))); val.push_back((char)(0x80 | (cp & 0x3F))); }
                else { val.push_back((char)(0xE0 | (cp >> 12))); val.push_back((char)(0x80 | ((cp >> 6) & 0x3F))); val.push_back((char)(0x80 | (cp & 0x3F))); }
            }
        } else {
            val.assign((const char*)name + str_off + off, len);
        }
        if (val.empty()) continue;
        if (name_id == 16 && (lang == 0x409 || lang == 0x804)) { best = val; break; }
        if (name_id == 1 && (lang == 0x409 || lang == 0x804)) best = val;
        if (best.empty()) best = val;
    }
    return best;
}

// ---------------------------------------------------------------------------
// Native save chain ("CCST"-family snapshot ring) parser — read-only
// ---------------------------------------------------------------------------
namespace {
std::vector<std::string> ccst_scan_scene_tokens(const uint8_t* b, size_t n, size_t start) {
    std::vector<std::string> out;
    std::set<std::string> seen;
    size_t i = start;
    while (i + 6 <= n) {
        // Scene-name strings are UTF-16LE ASCII inside the runtime object graph;
        // preceding length fields are not always 4-aligned, so scan any phase.
        size_t j = i;
        std::string tok;
        while (j + 1 < n && b[j] >= 0x30 && b[j] <= 0x7A && b[j + 1] == 0) {
            tok.push_back((char)b[j]);
            j += 2;
        }
        if (tok.size() >= 5) {
            bool scene = (tok[0] == 'S' || tok[0] == 's') && tok[1] >= '0' && tok[1] <= '9' && tok[2] == '_' &&
                         tok[3] >= '0' && tok[3] <= '9' && tok[4] >= '0' && tok[4] <= '9';
            bool rest_ok = scene && tok.size() <= 9;
            for (size_t k = 5; rest_ok && k < tok.size(); ++k)
                if (!((tok[k] >= 'A' && tok[k] <= 'Z') || (tok[k] >= 'a' && tok[k] <= 'z') ||
                      (tok[k] >= '0' && tok[k] <= '9'))) rest_ok = false;
            if (rest_ok) {
                for (char& c : tok)
                    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
                if (seen.insert(tok).second) out.push_back(tok);
            }
        }
        if (j > i) i = j; else ++i;
    }
    return out;
}
}  // namespace

bool advhd_ccst_parse(const uint8_t* data, size_t size, AdvhdCcstSave& out, std::string* err) {
    out = AdvhdCcstSave{};
    auto fail = [&](const std::string& m) {
        out.error = m;
        if (err) *err = m;
        return false;
    };
    if (!data || size < 0x1A) return fail("ccst: file too small");
    for (int k = 0; k < 4; ++k) {
        uint8_t c = data[k];
        if (c < 0x20 || c > 0x7E) return fail("ccst: non-printable block magic");
    }
    const uint8_t* magic = data;
    out.magic.assign((const char*)magic, 4);
    std::vector<size_t> pos;
    for (size_t i = 0; i + 4 <= size; ++i) {
        if (std::memcmp(data + i, magic, 4) != 0) continue;
        if (i == 0) {
            if (i + 0x18 > size) return fail("ccst: truncated first block header");
            pos.push_back(i);
            continue;
        }
        if (i + 0x18 > size) continue;
        bool zero = true;
        for (int k = 8; k < 0x14; ++k)
            if (data[i + k] != 0) { zero = false; break; }
        if (!zero) continue;  // accidental magic inside object data
        uint32_t tl = rd32(data + i + 0x14);
        if (tl > 100000u || (uint64_t)i + 0x18 + (uint64_t)tl * 2ULL > size) continue;
        pos.push_back(i);
    }
    if (pos.empty()) return fail("ccst: no block chain found");
    out.blocks.reserve(pos.size());
    std::set<std::string> texts;
    int hz = 0;
    for (size_t k = 0; k < pos.size(); ++k) {
        size_t start = pos[k];
        size_t end = (k + 1 < pos.size()) ? pos[k + 1] : size;
        AdvhdCcstBlock b;
        b.offset = (uint32_t)start;
        b.size = (uint32_t)(end - start);
        b.tick = rd32(data + start + 4);
        bool zero = true;
        for (int z = 8; z < 0x14; ++z)
            if (data[start + z] != 0) { zero = false; break; }
        b.header_zero = zero;
        if (zero) ++hz;
        b.text_len = rd32(data + start + 0x14);
        if ((uint64_t)start + 0x18 + (uint64_t)b.text_len * 2 <= size) {
            b.text = advhd_utf16le_to_utf8(data + start + 0x18, (size_t)b.text_len * 2);
            while (!b.text.empty() && b.text.back() == '\0') b.text.pop_back();
        }
        texts.insert(b.text);
        out.blocks.push_back(std::move(b));
    }
    out.header_zero_blocks = hz;
    out.distinct_texts = (int)texts.size();
    // Ring order: physical block 0 is the newest write; 1..N-1 are history old->new.
    std::vector<size_t> order;
    for (size_t k = 1; k < out.blocks.size(); ++k) order.push_back(k);
    order.push_back(0);
    int breaks = 0;
    for (size_t k = 0; k + 1 < order.size(); ++k)
        if (out.blocks[order[k]].tick > out.blocks[order[k + 1]].tick) ++breaks;
    out.ring_breaks = breaks;
    out.ring_monotonic = (breaks == 0);
    size_t latest = 0;
    if (!out.ring_monotonic) {
        for (size_t k = 1; k < out.blocks.size(); ++k)
            if (out.blocks[k].tick > out.blocks[latest].tick) latest = k;
    }
    const AdvhdCcstBlock& lb = out.blocks[latest];
    out.latest_tick = lb.tick;
    out.latest_text = lb.text;
    size_t obj_off = (size_t)lb.offset + 0x18 + (size_t)std::min<uint32_t>(lb.text_len, (lb.size > 0x18 ? (lb.size - 0x18) / 2 : 0)) * 2;
    if (obj_off < (size_t)lb.offset + lb.size) {
        out.latest_scene_tokens = ccst_scan_scene_tokens(data + lb.offset, lb.size, obj_off - lb.offset);
        if (!out.latest_scene_tokens.empty()) out.latest_scene = out.latest_scene_tokens.front();
    }
    out.ok = true;
    if (err) err->clear();
    return true;
}

// ---------------------------------------------------------------------------
// R12: CCST-family native save ring WRITER (the R10 chain was read-only).
// Byte layout written here is exactly what advhd_ccst_parse() reads back:
//   +0x00 magic[4]  +0x04 u32 tick  +0x08 12 zero bytes
//   +0x14 u32 text_len (UTF-16 code units)  +0x18 UTF-16LE text
//   ...  runtime object graph (scene token as UTF-16LE behind a 0x40 marker)
// Physical block 0 is the newest state; 1..N-1 hold history oldest->newest.
// ---------------------------------------------------------------------------
namespace {
void ccst_put_u32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back((uint8_t)x);
    v.push_back((uint8_t)(x >> 8));
    v.push_back((uint8_t)(x >> 16));
    v.push_back((uint8_t)(x >> 24));
}
void ccst_put_u16(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back((uint8_t)x);
    v.push_back((uint8_t)(x >> 8));
}
std::vector<uint16_t> ccst_utf8_to_utf16(const std::string& s) {
    std::vector<uint16_t> out;
    size_t i = 0;
    while (i < s.size()) {
        unsigned char c = (unsigned char)s[i];
        uint32_t cp = 0xFFFD;
        size_t n = 1;
        if (c < 0x80) { cp = c; n = 1; }
        else if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) { cp = ((uint32_t)(c & 0x1F) << 6) | (s[i + 1] & 0x3F); n = 2; }
        else if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) {
            cp = ((uint32_t)(c & 0x0F) << 12) | ((uint32_t)(s[i + 1] & 0x3F) << 6) | (s[i + 2] & 0x3F);
            n = 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < s.size()) {
            cp = ((uint32_t)(c & 0x07) << 18) | ((uint32_t)(s[i + 1] & 0x3F) << 12) | ((uint32_t)(s[i + 2] & 0x3F) << 6) |
                 (s[i + 3] & 0x3F);
            n = 4;
        }
        i += n;
        if (cp <= 0xFFFF) {
            if (cp != 0) out.push_back((uint16_t)cp);
        } else {
            cp -= 0x10000;
            out.push_back((uint16_t)(0xD800 + (cp >> 10)));
            out.push_back((uint16_t)(0xDC00 + (cp & 0x3FF)));
        }
    }
    return out;
}
}  // namespace

// Writes `save.blocks` in the given physical order (block 0 = newest). `scene`
// is stored in each block's object-graph area so the scene token round-trips.
bool advhd_ccst_write(const AdvhdCcstSave& save, const std::string& magic, const std::string& scene,
                      std::vector<uint8_t>& out, std::string* err) {
    out.clear();
    auto fail = [&](const std::string& m) {
        if (err) *err = m;
        return false;
    };
    std::string m = magic.empty() ? std::string("CCST") : magic;
    if (m.size() != 4) return fail("ccst write: magic must be 4 characters");
    for (char ch : m)
        if ((unsigned char)ch < 0x20 || (unsigned char)ch > 0x7E) return fail("ccst write: non-printable magic");
    if (save.blocks.empty()) return fail("ccst write: no blocks");
    std::vector<uint16_t> sc;
    if (!scene.empty()) sc = ccst_utf8_to_utf16(scene);
    for (const auto& b : save.blocks) {
        out.insert(out.end(), m.begin(), m.end());
        ccst_put_u32(out, b.tick);
        for (int k = 0; k < 12; ++k) out.push_back(0);
        std::vector<uint16_t> t = ccst_utf8_to_utf16(b.text);
        if (t.size() > 100000u) return fail("ccst write: text too long");
        ccst_put_u32(out, (uint32_t)t.size());
        for (uint16_t u : t) ccst_put_u16(out, u);
        // object graph: scene token behind a 0x40 marker (non-aligned, as native)
        if (!sc.empty()) {
            out.push_back(0);
            out.push_back(0x40);
            out.push_back(0x40);
            for (uint16_t u : sc) ccst_put_u16(out, u);
            out.push_back(0);
            out.push_back(0);
        }
    }
    if (err) err->clear();
    return true;
}

// Appends a new newest state to a parsed ring (write-back of a loaded save):
// new physical order = [new, old.block0, old.block1, ..., old.blockN-1],
// trimming history to `max_blocks` (<= 0 keeps every old block).
bool advhd_ccst_ring_append(const AdvhdCcstSave& old, const std::string& new_text_utf8, uint32_t new_tick,
                            const std::string& scene, int max_blocks, std::vector<uint8_t>& out, std::string* err) {
    if (!old.ok) {
        if (err) *err = "ccst append: source ring invalid";
        return false;
    }
    AdvhdCcstSave tmp;
    tmp.blocks.push_back(AdvhdCcstBlock{0, 0, new_tick, 0, true, new_text_utf8});
    // History in oldest -> newest ring order: old physical blocks 1..N-1
    // are already oldest->newest; old block 0 (the previous newest) goes last.
    std::vector<AdvhdCcstBlock> hist;
    for (size_t i = 1; i < old.blocks.size(); ++i) hist.push_back(old.blocks[i]);
    if (!old.blocks.empty()) hist.push_back(old.blocks[0]);
    size_t keep = hist.size();
    if (max_blocks > 0 && keep > (size_t)(max_blocks - 1)) keep = (size_t)(max_blocks - 1);
    for (size_t i = hist.size() - keep; i < hist.size(); ++i) tmp.blocks.push_back(hist[i]);
    std::string m = old.magic.empty() ? std::string("CCST") : old.magic;
    std::string sc = scene.empty() ? old.latest_scene : scene;
    return advhd_ccst_write(tmp, m, sc, out, err);
}

// ---------------------------------------------------------------------------
// Engine implementation
// ---------------------------------------------------------------------------
struct AdvhdEngine::ArcLayer {
    std::string rel;        // path relative to the game root ("Rio1.arc", "zh-CN/RIO1.arc")
    std::string full_path;
    AdvhdArcInfo info;
    int priority = 100;
    bool patch = false;
};

namespace {

double compare_values(int op, double cur, double val) {
    switch (op & 0x7f) {
        case 0: return cur >= val ? 1 : 0;
        case 1: return cur <= val ? 1 : 0;
        case 2: return cur == val ? 1 : 0;
        case 3: return cur != val ? 1 : 0;
        case 4: return cur > val ? 1 : 0;
        case 5: return cur < val ? 1 : 0;
        default: return 0;
    }
}

double arithmetic_value(int op, double cur, double operand) {
    auto integer = [](double v) -> int64_t { return (int64_t)std::trunc(v); };
    switch (op & 0x7f) {
        case 0: return operand;
        case 1: return cur - operand;
        case 2: return cur + operand;
        case 3: return cur * operand;
        case 4: return operand != 0.0 ? cur / operand : cur;
        case 5: return operand != 0.0 ? std::fmod(cur, operand) : cur;
        case 6: return (double)(integer(cur) & integer(operand));
        case 7: return (double)(integer(cur) | integer(operand));
        case 8: return (double)(integer(cur) ^ integer(operand));
        case 9: {
            int64_t s = integer(operand);
            if (s < 0 || s >= 64) return cur;
            return (double)(integer(cur) << s);
        }
        case 10: {
            int64_t s = integer(operand);
            if (s < 0 || s >= 64) return cur;
            return (double)(integer(cur) >> s);
        }
        case 11: return -cur;
        default: return cur;
    }
}

double ease_value(int mode, double t) {
    if (mode == 2) return 1.0 - (1.0 - t) * (1.0 - t);
    if (mode == 3) return t * t;
    return t;
}

bool ends_with_ci(const std::string& s, const std::string& suffix) {
    if (s.size() < suffix.size()) return false;
    return lower_ascii(s.substr(s.size() - suffix.size())) == lower_ascii(suffix);
}

bool read_arc_from_disk(const std::string& full_path, AdvhdArcInfo& info, uint64_t& file_size, std::string* err) {
    std::FILE* f = open_file_utf8(full_path, "rb");
    if (!f) { if (err) *err = "cannot open " + full_path; return false; }
    // 64 位：_fseeki64/_ftelli64（POSIX fseeko/ftello）；voice.arc 2.29GB 等 >2GiB 归档依赖此处
    if (fseek64(f, 0, SEEK_END) != 0) { fclose(f); if (err) *err = "seek failed"; return false; }
    int64_t sz = ftell64(f);
    if (sz < 16) { fclose(f); if (err) *err = "too small"; return false; }
    file_size = (uint64_t)sz;
    if (fseek64(f, 0, SEEK_SET) != 0) { fclose(f); if (err) *err = "seek failed"; return false; }
    uint8_t head[16];
    if (fread(head, 1, 16, f) != 16) { fclose(f); if (err) *err = "header read failed"; return false; }
    uint32_t index_size = rd32(head + 4);
    if (index_size < 8 || (uint64_t)16 + index_size > file_size || index_size > (64u << 20)) {
        fclose(f);
        if (err) *err = "bad directory size";
        return false;
    }
    std::vector<uint8_t> bytes((size_t)16 + index_size);
    std::memcpy(bytes.data(), head, 16);
    if (fread(bytes.data() + 16, 1, index_size, f) != index_size) { fclose(f); if (err) *err = "directory read failed"; return false; }
    fclose(f);
    return advhd_arc_parse(bytes.data(), bytes.size(), file_size, info, err);
}

}  // namespace

AdvhdEngine::AdvhdEngine() = default;
AdvhdEngine::~AdvhdEngine() = default;

int AdvhdEngine::probe(const GameSource& src) const {
    if (!src.file_size) return 0;
    uint64_t sz = 0;
    bool has_exe = src.file_size("AdvHD.exe", sz) || src.file_size("AdvHD.exe.org", sz);
    // Retitled Chinese repacks rename the executable (e.g. ARIA/有少女唱响的爱之恋曲.exe):
    // accept any root-level *.exe next to the AdvHD archives.
    if (!has_exe && !src.root.empty()) {
        std::vector<DirEntry> entries;
        if (list_dir_utf8(src.root, entries)) {
            for (const auto& de : entries) {
                if (!de.is_dir && ends_with_ci(de.name, ".exe")) { has_exe = true; break; }
            }
        }
    }
    int arcs = 0;
    for (const char* name : {"Script.arc", "Rio.arc", "Rio1.arc", "Graphic.arc", "SysGraphic.arc"}) {
        if (src.file_size(name, sz)) ++arcs;
    }
    if (arcs == 0) return 0;
    int score = has_exe ? 40 : (arcs >= 4 ? 20 : 0);
    score += std::min(arcs, 5) * 8;
    // Validate one small archive's directory header.
    if (src.read_file) {
        std::vector<uint8_t> script;
        if (src.file_size("Script.arc", sz) && sz > 16 && sz < (16u << 20) && src.read_file("Script.arc", script)) {
            AdvhdArcInfo info;
            if (advhd_arc_parse(script.data(), script.size(), script.size(), info)) score += 38;
            else score -= 20;
        } else if (src.read_file("Rio.arc", script)) {
            AdvhdArcInfo info;
            if (advhd_arc_parse(script.data(), script.size(), script.size(), info)) score += 25;
        }
    }
    // 混合目录：新版 iMel Artemis 游戏目录里可能同时残留旧 AdvHD 的 Rio/Script.arc 等文件
    // （例如 D:/xilie1/虜ノ旋律The Motion 的补丁/原版文件与 root.pfs 并存）。有 root.pfs 时
    // 以 Artemis 为准，避免 advhd 高分抢占。
    if (src.file_size("root.pfs", sz)) score -= 80;
    if (score > 100) score = 100;
    if (score < 0) score = 0;
    return score;
}

void AdvhdEngine::log_line(const std::string& line) {
    log_ += line;
    log_ += "\n";
}

bool AdvhdEngine::read_resource(const std::string& path, std::vector<uint8_t>& out,
                                OverlayReadProvenance* provenance) const {
    if (!overlay_) return false;
    return overlay_->read_file(path, out, provenance, nullptr);
}

const std::string& AdvhdEngine::overlay_audit_text() const {
    if (audit_text_cache_.empty() && overlay_) audit_text_cache_ = overlay_->audit_text();
    return audit_text_cache_;
}

const std::string& AdvhdEngine::overlay_audit_json() const {
    if (audit_json_cache_.empty() && overlay_) audit_json_cache_ = overlay_->audit_json();
    return audit_json_cache_;
}

void AdvhdEngine::debug_dump_overlay_audit(const std::string& dir) const {
    if (!overlay_) return;
    const std::string text = overlay_->audit_text();
    const std::string json = overlay_->audit_json();
    write_file_utf8(dir + "/overlay_audit.txt", text.data(), text.size());
    write_file_utf8(dir + "/overlay_audit.json", json.data(), json.size());
}

// ---------------------------------------------------------------------------
// Legacy txt/ + idx/ external text patch (hook.dll era; e.g. ARIA changxiang).
//   idx/<name>.idx : u32 header + u32 offset[] into the ROR2-decoded ws2
//                    stream: start offset of every non-empty text operand, in
//                    script order (0x14 message, 0x15 speaker name, 0x0F choice).
//   txt/<name>.txt : one UTF-8 line per offset (UTF-8 BOM or UTF-16LE);
//                    choice lines carry a "Sel:" marker.
// The patch names are the original logical script names, which sit one
// position ahead of the packed ws2 member names; the mapping is recovered by
// exact offset-list matching at start, never hardcoded. Read-only overlay.
// ---------------------------------------------------------------------------
namespace {
uint64_t legacy_offsets_hash(const std::vector<uint32_t>& v) {
    uint64_t h = 1469598103934665603ull;
    for (uint32_t x : v) { h ^= x; h *= 1099511628211ull; }
    h ^= (uint64_t)v.size(); h *= 1099511628211ull;
    return h;
}

void legacy_collect_texts(const AdvhdProgram& prog, std::vector<uint32_t>& offs, std::vector<char>& kinds) {
    offs.clear();
    kinds.clear();
    for (const auto& ins : prog.ins) {
        if (ins.opcode == 0x14) {
            if (ins.ops.size() > 2 && ins.ops[2].kind == AdvhdOperand::Str && !ins.ops[2].s.empty()) {
                offs.push_back(ins.ops[2].off);
                kinds.push_back('m');
            }
        } else if (ins.opcode == 0x15) {
            if (!ins.ops.empty() && ins.ops[0].kind == AdvhdOperand::Str && !ins.ops[0].s.empty()) {
                offs.push_back(ins.ops[0].off);
                kinds.push_back('n');
            }
        } else if (ins.opcode == 0x0F) {
            for (const auto& c : ins.choices) {
                if (c.ops.size() > 1 && c.ops[1].kind == AdvhdOperand::Str && !c.ops[1].s.empty()) {
                    offs.push_back(c.ops[1].off);
                    kinds.push_back('c');
                }
            }
        }
    }
}

bool legacy_read_lines(const std::vector<uint8_t>& bytes, std::vector<std::string>& lines, std::string& how) {
    std::string text;
    if (bytes.size() >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF) {
        text.assign((const char*)bytes.data() + 3, bytes.size() - 3);
        how = "utf8-bom";
    } else if (bytes.size() >= 2 && bytes[0] == 0xFF && bytes[1] == 0xFE) {
        text = advhd_utf16le_to_utf8(bytes.data() + 2, bytes.size() - 2);
        how = "utf16le";
    } else if (bytes.size() >= 2 && bytes[0] == 0xFE && bytes[1] == 0xFF) {
        std::vector<uint8_t> sw(bytes.begin() + 2, bytes.end());
        for (size_t i = 0; i + 1 < sw.size(); i += 2) std::swap(sw[i], sw[i + 1]);
        text = advhd_utf16le_to_utf8(sw.data(), sw.size());
        how = "utf16be";
    } else {
        text.assign((const char*)bytes.data(), bytes.size());
        how = "utf8";
    }
    lines.clear();
    std::string cur;
    for (size_t i = 0; i < text.size(); ++i) {
        char c = text[i];
        if (c == '\r') continue;  // CRLF / CR line endings
        if (c == '\n') { lines.push_back(cur); cur.clear(); continue; }
        cur.push_back(c);
    }
    if (!cur.empty()) lines.push_back(cur);
    return !lines.empty();
}
}  // namespace

void AdvhdEngine::scan_legacy_patch() {
    legacy_ = LegacyPatch{};
    legacy_report_ = "absent";
    if (src_.root.empty()) return;
    std::map<std::string, std::string> txt_files, idx_files;  // stem (upper) -> file name
    auto scan = [](const std::string& dir, const char* ext, std::map<std::string, std::string>& out) {
        std::vector<DirEntry> ents;
        if (!list_dir_utf8(dir, ents)) return;
        for (const auto& e : ents) {
            if (e.is_dir || !ends_with_ci(e.name, ext)) continue;
            std::string stem = upper_ascii(e.name.substr(0, e.name.size() - std::strlen(ext)));
            out[stem] = e.name;
        }
    };
    scan(src_.root + "/txt", ".txt", txt_files);
    scan(src_.root + "/idx", ".idx", idx_files);
    stats_.legacy_txt_files = (int)txt_files.size();
    stats_.legacy_idx_files = (int)idx_files.size();
    if (txt_files.empty() || idx_files.empty()) {
        legacy_report_ = "txt=" + std::to_string(txt_files.size()) + " idx=" + std::to_string(idx_files.size()) + " pairs=0";
        return;
    }
    int pairs = 0, lines_total = 0, bad = 0;
    for (const auto& kv : txt_files) {
        auto it = idx_files.find(kv.first);
        if (it == idx_files.end()) { ++bad; continue; }
        std::vector<uint8_t> tb, ib;
        if (!read_file_utf8(src_.root + "/txt/" + kv.second, tb) ||
            !read_file_utf8(src_.root + "/idx/" + it->second, ib)) {
            ++bad;
            continue;
        }
        LegacyEntry en;
        en.logical = kv.first;
        std::string how;
        if (!legacy_read_lines(tb, en.lines, how)) { ++bad; continue; }
        if (ib.size() < 8 || ((ib.size() - 4) % 4) != 0) { ++bad; continue; }
        size_t n = (ib.size() - 4) / 4;
        en.offsets.resize(n);
        for (size_t i = 0; i < n; ++i) en.offsets[i] = rd32(ib.data() + 4 + i * 4);
        if (en.offsets.size() != en.lines.size()) {
            ++bad;
            log_line("[legacy] " + kv.first + " line/offset count mismatch lines=" + std::to_string(en.lines.size()) +
                     " offsets=" + std::to_string(en.offsets.size()) + " -> skipped");
            continue;
        }
        ++pairs;
        lines_total += (int)en.lines.size();
        legacy_.entries.push_back(std::move(en));
    }
    stats_.legacy_pairs = pairs;
    stats_.legacy_lines = lines_total;
    if (legacy_.entries.empty()) {
        legacy_report_ = "txt=" + std::to_string(txt_files.size()) + " idx=" + std::to_string(idx_files.size()) +
                         " pairs=0 bad=" + std::to_string(bad);
        return;
    }
    std::unordered_map<uint64_t, std::vector<size_t>> by_hash;
    for (size_t i = 0; i < legacy_.entries.size(); ++i)
        by_hash[legacy_offsets_hash(legacy_.entries[i].offsets)].push_back(i);
    // Recover logical name -> packed ws2 member by exact text-operand offset list.
    int matched = 0;
    std::set<std::string> seen_files;
    for (const auto& layer : arc_layers_) {
        for (const auto& ae : layer->info.entries) {
            if (!ends_with_ci(ae.name, ".ws2")) continue;
            std::string upper = upper_ascii(ae.name.substr(0, ae.name.size() - 4));
            if (!seen_files.insert(upper).second) continue;
            std::vector<uint8_t> raw;
            if (!read_resource(ae.name, raw)) continue;
            AdvhdProgram prog;
            std::string perr;
            bool ok = false;
            for (int v : {2, 1, 3}) {
                if (advhd_ws2_decode_versioned(raw.data(), raw.size(), prog, v, &perr)) { ok = true; break; }
            }
            if (!ok) continue;
            std::vector<uint32_t> offs;
            std::vector<char> kinds;
            legacy_collect_texts(prog, offs, kinds);
            if (offs.empty()) continue;
            auto hit = by_hash.find(legacy_offsets_hash(offs));
            if (hit == by_hash.end()) continue;
            for (size_t ei : hit->second) {
                const LegacyEntry& en = legacy_.entries[ei];
                if (en.offsets != offs) continue;
                std::string logical = upper_ascii(en.logical);
                if (legacy_.logical_to_file.count(logical)) continue;
                legacy_.logical_to_file[logical] = upper;
                legacy_.file_to_entry[upper] = ei;
                ++matched;
                log_line("[legacy] logical " + logical + " -> ws2 " + ae.name + " v" + std::to_string(prog.ws2_version) +
                         " lines=" + std::to_string(en.lines.size()) + " layer=" + layer->rel);
                break;
            }
        }
    }
    stats_.legacy_matched = matched;
    legacy_.active = matched > 0;
    legacy_report_ = "txt=" + std::to_string(txt_files.size()) + " idx=" + std::to_string(idx_files.size()) +
                     " pairs=" + std::to_string(pairs) + " lines=" + std::to_string(lines_total) +
                     " matched=" + std::to_string(matched) + (bad ? " skipped=" + std::to_string(bad) : "");
    log_line("[legacy] patch " + legacy_report_ + (legacy_.active ? " -> OVERLAY ACTIVE" : " -> not matched"));
    if (legacy_.active) patch_manifest_.push_back("legacy-text-txt-idx " + legacy_report_);
}

bool AdvhdEngine::attach_legacy_texts(const std::string& file_key, AdvhdProgram& prog) {
    auto it = legacy_.file_to_entry.find(upper_ascii(file_key));
    if (it == legacy_.file_to_entry.end()) return false;
    const LegacyEntry& en = legacy_.entries[it->second];
    std::vector<uint32_t> offs;
    std::vector<char> kinds;
    legacy_collect_texts(prog, offs, kinds);
    if (offs != en.offsets) {
        log_line("[legacy] " + en.logical + " offset list mismatch for " + file_key + " -> not applied");
        return false;
    }
    prog.text_override.clear();
    prog.text_override.reserve(offs.size());
    for (size_t i = 0; i < offs.size(); ++i) {
        std::string line = en.lines[i];
        if (kinds[i] == 'c' && line.compare(0, 4, "Sel:") == 0) line = line.substr(4);
        prog.text_override[offs[i]] = std::move(line);
    }
    prog.legacy_logical = en.logical;
    log_line("[legacy] attached " + en.logical + " -> " + file_key + " lines=" + std::to_string(offs.size()));
    return true;
}

bool AdvhdEngine::start(const GameSource& src, std::string* err) {
    src_ = src;
    err_.clear();
    log_.clear();
    stats_ = AdvhdStats{};
    g_cfg_encoding_used = 0;
    g_cfg_decode_failed = 0;
    legacy_ = LegacyPatch{};
    legacy_report_.clear();
    // External per-game settings: vgemu_config.json > VGEMU_TEXT_ENCODING /
    // VGEMU_FONT_FILE env > auto. Invalid config stops native start with the
    // diagnostic (matches the game_config consumer contract).
    game_cfg_ = VgemuConfig{};
    if (!load_vgemu_config(src.root, game_cfg_)) {
        g_advhd_text_cfg = nullptr;
        err_ = "vgemu_config: " + game_cfg_.error;
        if (err) *err = err_;
        return false;
    }
    g_advhd_text_cfg = &game_cfg_;
    for (const auto& n : game_cfg_.notes) log_line("[vgemu_config] " + n);
    std::string e;
    if (!scan_directory_layers(&e)) {
        err_ = e;
        if (err) *err = e;
        return false;
    }
    if (arc_layers_.empty()) {
        err_ = "no AdvHD archives found";
        if (err) *err = err_;
        return false;
    }
    preload_flag_order();
    load_name_table();
    scan_language_pack();
    scan_legacy_patch();
    // Save / native preview directories and external font fallback.
    save_dir_ = resolve_save_dir();
    native_save_dir_ = resolve_native_save_dir();
    load_settings();
    external_font_path_.clear();
    stats_.cfg_font_external = 0;
    {
        std::string ferr, fpath;
        if (game_cfg_.text.has_font_file) {
            if (!ptf_family_.empty()) {
                log_line("[vgemu_config] font_file configured (" + game_cfg_.text.font_file +
                         ") but game PTF font [" + ptf_family_ + "] takes priority (game-first)");
                stats_.cfg_font_external = 2;  // configured but game font wins
            } else if (game_config_resolve_font(game_cfg_, src.root, fpath, &ferr)) {
                external_font_path_ = fpath;
                stats_.cfg_font_external = 1;
                log_line("[vgemu_config] external font resolved: " + fpath + " (source=" + game_cfg_.text.font_source + ")");
            } else {
                log_line("[vgemu_config] font ignored: " + ferr);
            }
        }
    }
    menu_ = MenuScreen::None;
    menu_parent_ = MenuScreen::None;
    menu_sel_ = config_sel_ = slot_sel_ = gallery_sel_ = 0;
    gallery_viewer_ = false;
    gallery_page_ = 0;
    save_slots_.clear();
    native_saves_.clear();
    save_status_.clear();
    auto_text_frames_ = 0;
    auto_last_msg_ = -1;
    title_items_ = 6;
    title_sel_ = 0;
    log_line("[start] arcs=" + std::to_string(stats_.arcs) + " patch_arcs=" + std::to_string(stats_.patch_arcs) +
             " entries=" + std::to_string(stats_.arc_entries) + " patch_entries=" + std::to_string(stats_.patch_entries) +
             " order=" + std::to_string(order_.size()));
    log_line("[start] lang_patch=" + std::string(lang_patch_ ? "yes" : "no") + " name_table=" +
             std::to_string(stats_.name_table_entries) + " lng=" + lng_report_ + " ptf=" + ptf_info_);
    log_line("[start] save_dir=" + save_dir_ + " native_save_dir=" + native_save_dir_ +
             " cfg(encoding=" + std::string(game_cfg_.text.has_encoding ? game_cfg_.text.encoding_name : "auto") +
             " source=" + game_cfg_.text.encoding_source + " font=" + game_cfg_.text.font_source + ")");
    // Boot sequence: START -> MAINMENU (mainmenu.ws2) -> title.
    phase_ = Phase::MainMenu;
    scene_ = "START";
    pc_ = 0;
    mainmenu_runs_ = 0;
    bracket_active_ = false;
    wait_ = WaitState{};
    halted_ = false;
    now_ms_ = 0.0;
    frame_no_ = 0;
    if (err) err->clear();
    return true;
}

bool AdvhdEngine::scan_directory_layers(std::string* err) {
    overlay_.reset(new OverlaySource());
    std::vector<DirEntry> entries;
    const std::string root = src_.root;
    if (!list_dir_utf8(root, entries)) {
        if (err) *err = "cannot list game directory: " + root;
        return false;
    }
    struct Pending {
        std::string rel;
        bool patch;
    };
    std::vector<Pending> pending;
    bool has_zh_dir = false;
    for (const auto& de : entries) {
        if (de.is_dir) {
            if (lower_ascii(de.name) == "zh-cn") has_zh_dir = true;
            continue;
        }
        if (ends_with_ci(de.name, ".arc")) pending.push_back({de.name, false});
    }
    if (has_zh_dir) {
        std::string zh_name;
        for (const auto& de : entries) if (de.is_dir && lower_ascii(de.name) == "zh-cn") zh_name = de.name;
        std::vector<DirEntry> zh;
        if (list_dir_utf8(root + "/" + zh_name, zh)) {
            for (const auto& de : zh) {
                if (!de.is_dir && ends_with_ci(de.name, ".arc")) pending.push_back({zh_name + "/" + de.name, true});
                else if (!de.is_dir && (ends_with_ci(de.name, ".dll") || ends_with_ci(de.name, ".exe")))
                    patch_manifest_.push_back("binary-patch-not-loaded " + zh_name + "/" + de.name);
            }
        }
    }
    // Record non-archive files of interest for the patch manifest (never loaded/executed).
    {
        int dat_count = 0;
        for (const auto& de : entries) {
            if (de.is_dir) continue;
            std::string low = lower_ascii(de.name);
            if (low == "advhd.exe" || low == "advhd.exe.org" || low == "advhdlang.dll" || low == "mai@kf.dll" ||
                low == "emotedriver.dll")
                patch_manifest_.push_back("root-file-not-loaded " + de.name);
            else if (ends_with_ci(de.name, ".dat")) ++dat_count;
        }
        if (dat_count > 0) patch_manifest_.push_back("root-files-not-loaded *.dat count=" + std::to_string(dat_count) + " (ASF/WMV movie payloads)");
    }
    // Sort: root arcs first (priority 100+), then zh-CN patch arcs (priority 200+).
    std::sort(pending.begin(), pending.end(), [](const Pending& a, const Pending& b) {
        if (a.patch != b.patch) return !a.patch;
        return a.rel < b.rel;
    });
    int root_prio = 100, patch_prio = 200;
    for (const auto& p : pending) {
        auto layer = std::make_shared<ArcLayer>();
        layer->rel = p.rel;
        layer->patch = p.patch;
        layer->full_path = root + "/" + p.rel;
        uint64_t fsz = 0;
        std::string perr;
        if (!read_arc_from_disk(layer->full_path, layer->info, fsz, &perr)) {
            log_line("[arc] skip " + p.rel + ": " + perr);
            if (p.patch) patch_manifest_.push_back("unparsed-patch-arc " + p.rel + " (" + perr + ")");
            continue;
        }
        layer->info.file = p.rel;
        layer->priority = p.patch ? patch_prio++ : root_prio++;
        std::vector<OverlayEntry> oentries;
        oentries.reserve(layer->info.entries.size());
        for (size_t i = 0; i < layer->info.entries.size(); ++i) {
            const AdvhdArcEntry& ae = layer->info.entries[i];
            OverlayEntry oe;
            oe.path = ae.name;
            oe.size = ae.size;
            std::shared_ptr<ArcLayer> owner = layer;
            uint32_t idx = (uint32_t)i;
            oe.read = [owner, idx](std::vector<uint8_t>& out) -> bool {
                const AdvhdArcEntry& e = owner->info.entries[idx];
                out.resize(e.size);
                if (e.size == 0) return true;
                std::FILE* f = open_file_utf8(owner->full_path, "rb");
                if (!f) return false;
                if (fseek64(f, (int64_t)e.offset, SEEK_SET) != 0) { fclose(f); return false; }
                size_t got = fread(out.data(), 1, e.size, f);
                fclose(f);
                if (got != e.size) { out.clear(); return false; }
                return true;
            };
            oentries.push_back(std::move(oe));
        }
        std::string lname = (p.patch ? "patch:" : "arc:") + p.rel;
        std::string oerr;
        if (!overlay_->add_entries(lname, layer->priority, std::move(oentries), &oerr)) {
            log_line("[arc] overlay reject " + p.rel + ": " + oerr);
            continue;
        }
        if (p.patch) {
            stats_.patch_arcs++;
            stats_.patch_entries += (int)layer->info.entries.size();
            lang_patch_ = true;
            patch_manifest_.push_back("patch-arc " + p.rel + " priority=" + std::to_string(layer->priority) +
                                      " entries=" + std::to_string(layer->info.entries.size()));
        } else {
            stats_.arcs++;
            stats_.arc_entries += (int)layer->info.entries.size();
        }
        log_line(std::string("[arc] ") + (p.patch ? "PATCH " : "") + p.rel + " entries=" +
                 std::to_string(layer->info.entries.size()) + " size=" + std::to_string(fsz) +
                 " priority=" + std::to_string(layer->priority));
        arc_layers_.push_back(layer);
    }
    return true;
}

void AdvhdEngine::preload_flag_order() {
    auto prog = program_for("FLAGINIT");
    if (!prog || !prog->ok || prog->ins.empty()) return;
    for (const auto& ins : prog->ins) {
        if (ins.opcode == 0x3F && !ins.ops.empty() && ins.ops[0].kind == AdvhdOperand::Array) {
            order_.clear();
            for (const auto& item : ins.ops[0].arr) order_.push_back(lower_ascii(item.s));
            log_line("[vm] FlagInit layer order entries=" + std::to_string(order_.size()));
            return;
        }
    }
}

bool AdvhdEngine::load_name_table() {
    name_table_.clear();
    std::vector<uint8_t> bytes;
    OverlayReadProvenance prov;
    if (!read_resource("NameTable.txt", bytes, &prov)) {
        log_line("[patch] NameTable.txt absent");
        return false;
    }
    std::string text = advhd_utf16le_to_utf8(bytes.data(), bytes.size());
    size_t pos = 0;
    int lines = 0, mapped = 0;
    while (pos <= text.size()) {
        size_t nl = text.find('\n', pos);
        std::string line = text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) {
            ++lines;
            size_t tab = line.find('\t');
            if (tab != std::string::npos) {
                std::string key = line.substr(0, tab);
                std::string val = line.substr(tab + 1);
                size_t tab2 = val.find('\t');
                if (tab2 != std::string::npos) val = val.substr(0, tab2);
                if (!key.empty()) { name_table_[key] = val; ++mapped; }
            }
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    stats_.name_table_entries = mapped;
    log_line("[patch] NameTable.txt loaded: layer=" + prov.layer + " bytes=" + std::to_string(bytes.size()) +
             " lines=" + std::to_string(lines) + " mapped=" + std::to_string(mapped));
    patch_manifest_.push_back("patch-file " + prov.layer + "!NameTable.txt bytes=" + std::to_string(bytes.size()) +
                              " entries=" + std::to_string(mapped) + " encoding=UTF-16LE");
    return true;
}

void AdvhdEngine::scan_language_pack() {
    lng_report_ = "files=0 parsed=0 entries=0 key=none scenes_ws2=0 lng_slot_match=0 mismatch=0";
    ptf_info_ = "absent";
    lng_key_known_ = false;
    lng_key_ = 0;
    if (!lang_patch_) return;
    int files = 0, parsed = 0, entries = 0, mismatch = 0, ws2_ok = 0, slot_match = 0;
    std::string first_lng_sample;
    // Pass 1: .lng (text containers) - also detects the per-game XOR key.
    for (const auto& layer : arc_layers_) {
        if (!layer->patch) continue;
        for (const auto& ae : layer->info.entries) {
            if (!ends_with_ci(ae.name, ".lng")) continue;
            ++files;
            std::vector<uint8_t> raw;
            OverlayReadProvenance prov;
            if (!read_resource(ae.name, raw, &prov)) { mismatch++; continue; }
            AdvhdLng lng;
            std::string lerr;
            if (!advhd_lng_parse(raw.data(), raw.size(), lng, &lerr)) {
                ++mismatch;
                log_line("[lng] parse fail " + ae.name + ": " + lerr);
                continue;
            }
            ++parsed;
            entries += (int)lng.count;
            if (!lng_key_known_) { lng_key_ = lng.xor_key; lng_key_known_ = true; }
            // Compare with the original WS2 script: strict slot equation
            // (.lng entries == 0x14 count + sum of 0x0F choice entries).
            std::string base = ae.name.substr(0, ae.name.size() - 4);
            auto prog = program_for(base);
            if (prog && prog->ok) {
                ++ws2_ok;
                if (prog->has_lng && (int)prog->lng_texts.size() == prog->slot_count) ++slot_match;
                else ++mismatch;
                if (first_lng_sample.empty()) {
                    char buf[256];
                    std::snprintf(buf, sizeof(buf), "first=%s count=%u key=0x%02x ws2_slots=%d ws2_0x14=%u ws2_0x0f=%u tail=(%u,%u) text0=[%.27s]",
                                  ae.name.c_str(), lng.count, (unsigned)lng.xor_key, prog->slot_count,
                                  prog->raw_tail_messages, prog->raw_tail_choices, prog->raw_tail_messages,
                                  prog->raw_tail_choices, lng.texts.empty() ? "" : lng.texts[0].c_str());
                    first_lng_sample = buf;
                }
            }
        }
    }
    // Pass 2: .PTF font (Fonts.arc) - decode with the lng key and inspect.
    for (const auto& layer : arc_layers_) {
        if (!layer->patch) continue;
        for (const auto& ae : layer->info.entries) {
            if (!ends_with_ci(ae.name, ".ptf")) continue;
            std::vector<uint8_t> raw;
            OverlayReadProvenance prov;
            if (!read_resource(ae.name, raw, &prov)) continue;
            stats_.ptf_bytes = (int)raw.size();
            std::vector<uint8_t> font;
            uint32_t decl = 0;
            std::string perr;
            bool ok = advhd_ptf_decode(raw.data(), raw.size(), lng_key_, font, &decl, &perr);
            if (ok) {
                std::string magic((const char*)font.data(), 4);
                std::string family = advhd_sfnt_family_name(font.data(), font.size());
                ptf_family_ = family;
                stats_.ptf_decoded = 1;
                stats_.ptf_font_bytes = (int)font.size();
                char buf[420];
                std::snprintf(buf, sizeof(buf),
                              "%s bytes=%zu -> decoded=%u bytes magic=%s family=[%s] key=0x%02x layer=%s (OTF verified; display uses platform glyph raster / fallback)",
                              ae.name.c_str(), raw.size(), (unsigned)decl, magic.c_str(), family.c_str(), (unsigned)lng_key_,
                              prov.layer.c_str());
                ptf_info_ = buf;
                log_line("[patch] ptf: " + ptf_info_);
                patch_manifest_.push_back("patch-font " + prov.layer + "!" + ae.name + " bytes=" + std::to_string(raw.size()) +
                                          " decoded=" + std::to_string(font.size()) + " magic=" + magic + " family=[" + family + "]");
            } else {
                char buf[256];
                std::snprintf(buf, sizeof(buf), "%s bytes=%zu decode_failed: %s", ae.name.c_str(), raw.size(), perr.c_str());
                ptf_info_ = buf;
                log_line("[patch] ptf: " + ptf_info_);
            }
        }
    }
    stats_.lng_files = files;
    stats_.lng_parsed = parsed;
    stats_.lng_messages_total = entries;
    stats_.lng_xor_key = lng_key_known_ ? (int)lng_key_ : -1;
    char buf[512];
    std::snprintf(buf, sizeof(buf), "files=%d parsed=%d entries=%d key=0x%02x scenes_ws2=%d lng_slot_match=%d mismatch=%d %s",
                  files, parsed, entries, (unsigned)lng_key_, ws2_ok, slot_match, mismatch, first_lng_sample.c_str());
    lng_report_ = buf;
    log_line("[patch] lng: " + lng_report_);
    if (files > 0) {
        patch_manifest_.push_back("patch-lng files=" + std::to_string(files) + " parsed=" + std::to_string(parsed) +
                                  " entries=" + std::to_string(entries) + " key_detected=0x" + std::to_string((int)lng_key_) +
                                  " slot_match=" + std::to_string(slot_match) + "/" + std::to_string(ws2_ok) +
                                  " mismatch=" + std::to_string(mismatch) + " (positional replacement, UTF-16LE XOR)");
    }
}

std::shared_ptr<AdvhdProgram> AdvhdEngine::program_for(const std::string& scene) {
    std::string key = upper_ascii(scene);
    auto it = programs_.find(key);
    if (it != programs_.end()) return it->second.program;
    auto prog = std::make_shared<AdvhdProgram>();
    // Legacy txt/idx patch: script names in 0x04/0x07 are logical names that
    // sit one position ahead of the packed ws2 member (resolved at start).
    std::string file_key = key;
    if (legacy_.active) {
        auto lm = legacy_.logical_to_file.find(key);
        if (lm != legacy_.logical_to_file.end()) file_key = lm->second;
    }
    std::string path = file_key + ".ws2";
    std::vector<uint8_t> raw;
    OverlayReadProvenance prov;
    std::string perr;
    bool have = read_resource(path, raw, &prov);
    bool decoded = false;
    if (have) {
        if (legacy_.active) {
            for (int v : {2, 1, 3}) {
                if (advhd_ws2_decode_versioned(raw.data(), raw.size(), *prog, v, &perr)) { decoded = true; break; }
            }
        } else {
            decoded = advhd_ws2_decode(raw.data(), raw.size(), *prog, &perr);
        }
    }
    if (!have) {
        prog->error = "resource not found: " + path;
        stats_.ws2_failed++;
        log_line("[ws2] missing " + path);
    } else if (!decoded) {
        stats_.ws2_failed++;
        log_line("[ws2] FAIL " + path + ": " + prog->error);
    } else {
        stats_.ws2_decoded++;
        stats_.ws2_instructions += (int)prog->ins.size();
        char buf[256];
        std::snprintf(buf, sizeof(buf), "[ws2] decoded %s ins=%zu trailer=0x%x tail=(%u,%u) slots=%d layer=%s", path.c_str(),
                      prog->ins.size(), (unsigned)prog->trailer, prog->raw_tail_messages, prog->raw_tail_choices,
                      prog->slot_count, prov.layer.c_str());
        log_line(buf);
        if (legacy_.active && attach_legacy_texts(file_key, *prog)) {
            log_line("[legacy] applied to " + path + " overrides=" + std::to_string(prog->text_override.size()) +
                     " logical=" + prog->legacy_logical);
        }
        // zh-CN companion .lng: same member base name, replaces displayed text
        // by playback slot (0x14 lines + each 0x0F choice entry).
        std::vector<uint8_t> lraw;
        OverlayReadProvenance lprov;
        if (!legacy_.active && read_resource(key + ".lng", lraw, &lprov)) {
            AdvhdLng lng;
            std::string lerr;
            if (!advhd_lng_parse(lraw.data(), lraw.size(), lng, &lerr)) {
                log_line("[lng] " + key + ".lng parse fail: " + lerr);
            } else if ((int)lng.texts.size() != prog->slot_count) {
                char wb[224];
                std::snprintf(wb, sizeof(wb), "[lng] %s.lng entries=%u != slots=%d -> not applied", key.c_str(), lng.count, prog->slot_count);
                log_line(wb);
            } else {
                prog->has_lng = true;
                prog->lng_key = lng.xor_key;
                prog->lng_texts = std::move(lng.texts);
                if (!lng_key_known_) { lng_key_ = prog->lng_key; lng_key_known_ = true; }
                stats_.lng_loaded_scenes++;
                char lb[224];
                std::snprintf(lb, sizeof(lb), "[lng] %s.lng APPLIED entries=%d key=0x%02x layer=%s text0=[%.30s]", key.c_str(),
                              prog->slot_count, (unsigned)prog->lng_key, lprov.layer.c_str(),
                              prog->lng_texts.empty() ? "" : prog->lng_texts[0].c_str());
                log_line(lb);
            }
        }
    }
    ProgramEntry pe;
    pe.program = prog;
    programs_[key] = pe;
    return prog;
}

std::shared_ptr<Image> AdvhdEngine::load_image(const std::string& resource, std::string* resolved) {
    std::string key = lower_ascii(resource);
    auto it = image_cache_.find(key);
    if (it != image_cache_.end()) {
        if (resolved) *resolved = key;
        return it->second;
    }
    stats_.images_requested++;
    std::shared_ptr<Image> img;
    std::vector<uint8_t> bytes;
    OverlayReadProvenance prov;
    if (!read_resource(resource, bytes, &prov)) {
        stats_.images_failed++;
        log_line("[img] missing " + resource);
    } else {
        static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
        if (bytes.size() >= 8 && std::memcmp(bytes.data(), sig, 8) == 0) {
            auto im = std::make_shared<Image>();
            std::string perr;
            if (png_decode(bytes.data(), bytes.size(), *im, &perr)) {
                img = im;
                stats_.images_decoded++;
                log_line("[img] " + prov.layer + "!" + prov.path + " -> " + std::to_string(im->width) + "x" +
                         std::to_string(im->height) + " bytes=" + std::to_string(bytes.size()));
            } else {
                stats_.images_failed++;
                log_line("[img] decode fail " + resource + ": " + perr);
            }
        } else {
            stats_.images_failed++;
            log_line("[img] not a PNG (magic " + std::to_string(bytes.empty() ? 0 : bytes[0]) + ") " + resource);
        }
        if (resolved) *resolved = prov.path + "@" + prov.layer;
    }
    image_cache_[key] = img;
    return img;
}

std::shared_ptr<AdvhdEngine::PnaDecoded> AdvhdEngine::load_pna(const std::string& resource) {
    std::string key = lower_ascii(resource);
    auto it = pna_cache_.find(key);
    if (it != pna_cache_.end()) return it->second;
    stats_.images_requested++;
    auto dec = std::make_shared<PnaDecoded>();
    std::vector<uint8_t> bytes;
    OverlayReadProvenance prov;
    AdvhdPna pna;
    std::string perr;
    if (!read_resource(resource, bytes, &prov)) {
        stats_.pna_failed++;
        log_line("[pna] missing " + resource);
    } else if (!advhd_pna_parse(bytes.data(), bytes.size(), pna, &perr)) {
        stats_.pna_failed++;
        log_line("[pna] parse fail " + resource + ": " + perr);
    } else {
        dec->ok = true;
        dec->canvas_w = (int)pna.canvas_w;
        dec->canvas_h = (int)pna.canvas_h;
        int max_index = 0;
        for (const auto& p : pna.parts) max_index = std::max(max_index, p.index);
        dec->parts.resize((size_t)max_index + 1);
        int okc = 0, failc = 0;
        for (const auto& p : pna.parts) {
            PnaPartImage pi;
            pi.id = p.id; pi.x = p.x; pi.y = p.y; pi.w = (int)p.w; pi.h = (int)p.h; pi.opacity = p.opacity;
            if (p.png_offset + p.png_length <= bytes.size()) {
                std::string ierr;
                if (png_decode(bytes.data() + p.png_offset, p.png_length, pi.image, &ierr)) { pi.ok = true; ++okc; }
                else ++failc;
            } else {
                ++failc;
            }
            dec->parts[(size_t)p.index] = std::move(pi);
        }
        stats_.pna_decoded++;
        stats_.images_decoded += okc;
        stats_.images_failed += failc;
        char buf[224];
        std::snprintf(buf, sizeof(buf), "[pna] %s!%s canvas=%ux%u records=%u png_ok=%d png_fail=%d", prov.layer.c_str(),
                      prov.path.c_str(), pna.canvas_w, pna.canvas_h, (unsigned)pna.parts.size(), okc, failc);
        log_line(buf);
    }
    pna_cache_[key] = dec;
    return dec;
}

// ---------------------------------------------------------------------------
// VM helpers
// ---------------------------------------------------------------------------
double AdvhdEngine::var(int index) const {
    auto it = vars_.find((uint16_t)index);
    return it == vars_.end() ? 0.0 : it->second;
}
void AdvhdEngine::set_var(int index, double value) { vars_[(uint16_t)index] = value; }
bool AdvhdEngine::flag(int16_t index) const { return flags_.count((uint16_t)index) != 0; }

std::string AdvhdEngine::layer_name(const std::string& raw) const {
    if (!raw.empty() && raw[0] == '@') {
        auto it = keys_.find(raw);
        return it == keys_.end() ? std::string() : it->second;
    }
    return raw;
}

AdvhdEngine::Layer* AdvhdEngine::layer_mut(const std::string& raw) {
    std::string name = layer_name(raw);
    if (name.empty()) return nullptr;
    auto it = layers_.find(name);
    return it == layers_.end() ? nullptr : &it->second;
}

float* AdvhdEngine::group_ptr(Layer& layer, int group, bool tween) {
    if (!tween) {
        switch (group) {
            case 0: return layer.pos;
            case 1: return layer.rot;
            case 2: return layer.scale;
            case 6: return layer.color;
            default: return nullptr;
        }
    }
    switch (group) {
        case 1: case 10: return layer.offset;
        case 3: return layer.rot;
        case 2: return layer.scale;
        case 0: return layer.color;
        default: return nullptr;
    }
}

void AdvhdEngine::tick_tweens(double now) {
    for (auto& tw : tweens_) {
        if (tw.done) continue;
        int guard = 0;
        while (!tw.done && guard++ < 64) {
            auto it = layers_.find(tw.layer);
            if (it == layers_.end() || tw.tracks.empty()) { tw.done = true; break; }
            const TweenTrack& tr = tw.tracks[tw.index];
            double begin = tw.start + std::max(0.0, tr.delay) * 1000.0;
            if (now < begin) break;
            float* slot = group_ptr(it->second, tr.group, true);
            if (!slot) { tw.done = true; break; }
            if (!tw.has_from) { std::memcpy(tw.from, slot, sizeof(tw.from)); tw.has_from = true; }
            double dur = std::max(0.0, tr.seconds) * 1000.0;
            double t = dur <= 0.0 ? 1.0 : std::min(1.0, (now - begin) / dur);
            double k = ease_value(tr.mode, t);
            for (int n = 0; n < 4; ++n) {
                double to = tr.mode == 1 ? tw.from[n] + tr.target[n] : tr.target[n];
                slot[n] = (float)(tw.from[n] + (to - tw.from[n]) * k);
            }
            if (t >= 1.0) {
                ++tw.index;
                tw.has_from = false;
                if (tw.index >= tw.tracks.size()) {
                    if (tw.loops < 0) { tw.index = 0; tw.start = now; }
                    else if (tw.loops > 0) { --tw.loops; tw.index = 0; tw.start = now; }
                    else tw.done = true;
                } else {
                    tw.start = now;
                }
            } else {
                break;
            }
        }
    }
}

bool AdvhdEngine::tweens_pending(const std::string& name) const {
    for (const auto& tw : tweens_)
        if (!tw.done && tw.layer == name) return true;
    return false;
}

void AdvhdEngine::put_image_layer(const std::string& raw_name, const std::string& file) {
    std::string name = layer_name(raw_name);
    if (name.empty()) name = raw_name;
    // Drop tweens targeting the replaced layer.
    for (auto& tw : tweens_) if (tw.layer == name) tw.done = true;
    Layer layer;
    auto existing = layers_.find(name);
    layer.id = existing != layers_.end() ? existing->second.id : next_layer_id_++;
    layer.src = Layer::ImageSrc;
    layer.asset = file;
    layer.image = load_image(file);
    layers_[name] = std::move(layer);
    stats_.cg_changes++;
}

void AdvhdEngine::put_pna_layer(const std::string& raw_name, const std::string& file) {
    std::string name = layer_name(raw_name);
    if (name.empty()) name = raw_name;
    for (auto& tw : tweens_) if (tw.layer == name) tw.done = true;
    Layer layer;
    auto existing = layers_.find(name);
    layer.id = existing != layers_.end() ? existing->second.id : next_layer_id_++;
    layer.src = Layer::PnaSrc;
    layer.asset = file;
    layer.pna = load_pna(file);
    layers_[name] = std::move(layer);
}

void AdvhdEngine::erase_layer(const std::string& raw_name) {
    if (raw_name == "*") {
        layers_.clear();
        tweens_.clear();
        queued_tracks_.clear();
        return;
    }
    std::string name = layer_name(raw_name);
    if (name.empty()) name = raw_name;
    layers_.erase(name);
    for (auto& tw : tweens_) if (tw.layer == name) tw.done = true;
    std::string prefix = name + "\x1f";
    queued_tracks_.erase(std::remove_if(queued_tracks_.begin(), queued_tracks_.end(),
                                        [&](const std::pair<std::string, std::vector<TweenTrack>>& q) { return q.first.rfind(prefix, 0) == 0; }),
                         queued_tracks_.end());
}

// ---------------------------------------------------------------------------
// VM execution
// ---------------------------------------------------------------------------
void AdvhdEngine::exec_instruction(const AdvhdProgram& program, const AdvhdInstruction& ins, double now) {
    (void)program;
    const auto& o = ins.ops;
    auto S = [&](size_t i) -> std::string { return i < o.size() ? advhd_cp932_to_utf8(o[i].s) : std::string(); };
    auto F = [&](size_t i) -> double { return i < o.size() ? o[i].num() : 0.0; };
    pc_ = ins.next;
    switch (ins.opcode) {
        case 0x00: break;
        case 0x01: {
            int op = (int)F(0);
            int16_t idx = (int16_t)F(1);
            double val = F(2);
            // bit7: float variable array; bit6: right operand is also a variable index.
            if (op & 0x40) val = var((int16_t)val);
            double cur = (op & 0x80) ? var(idx) : (flag(idx) ? 1.0 : 0.0);
            if (!compare_values(op & 0x3f, cur, val)) {
                uint32_t otherwise = (uint32_t)F(3);
                uint32_t end = (uint32_t)F(4);
                if (otherwise != 0) pc_ = otherwise;
                else if (end != 0) pc_ = end;
            }
            break;
        }
        case 0x02:
        case 0x06:
            pc_ = (uint32_t)F(0);
            break;
        case 0x04: {
            std::string target = upper_ascii(S(0));
            if (legacy_.active && target == "LAYER_ORDER") {
                // Legacy builds invoke RunFile "LAYER_ORDER" after every 0x33/0x34
                // layer change as an engine-side layer-order refresh. The packed
                // layer_order.ws2 in this release is the Lua-driven menu dispatcher
                // (0x1a openTitle / var[99] switch); calling it as a subroutine
                // would loop forever, so keep it an intrinsic no-op here.
                break;
            }
            if (target == "CASTOFF") {
                // Engine-side character/costume routine. Scripts set var[140]=N
                // right before RunFile "CASTOFF" (CastOff.ws2 enumerates 1..30).
                // Best-effort mapping: N -> layer "stNN" (the layer just primed
                // by 0x34/0x39/0x46); the explicit 0x39 frame list is kept.
                // The native routine's PNA group/cast-off frame selection is not
                // reversed beyond this slot -> layer/asset mapping.
                int slot = (int)var(140);
                ++stats_.castoff_calls;
                char lname[16];
                std::snprintf(lname, sizeof(lname), "st%02d", slot);
                auto itl = layers_.find(std::string(lname));
                if (itl != layers_.end() && !itl->second.asset.empty()) {
                    ++stats_.castoff_resolved;
                    static std::set<std::string> logged;
                    std::string key = std::string(lname) + ":" + itl->second.asset;
                    if (logged.insert(key).second) {
                        std::string idxs;
                        for (int ix : itl->second.pna_indexes) idxs += (idxs.empty() ? "" : ",") + std::to_string(ix);
                        log_line("[castoff] var[140]=" + std::to_string(slot) + " -> layer=" + lname + " asset=" +
                                 itl->second.asset + " 0x39_frames=[" + idxs + "] (mapping recorded; native frame override not reversed)");
                    }
                } else {
                    ++stats_.castoff_unresolved;
                    static std::set<int> logged_unres;
                    if (logged_unres.insert(slot).second)
                        log_line("[castoff] var[140]=" + std::to_string(slot) + " -> no layer " + lname + " (unresolved)");
                }
                break;
            }
            if (stack_.size() >= 64) { log_line("[vm] call depth exceeded"); halted_ = true; break; }
            stack_.push_back({scene_, ins.next});
            scene_ = target;
            pc_ = 0;
            break;
        }
        case 0x05:
            if (!stack_.empty()) {
                scene_ = stack_.back().first;
                pc_ = stack_.back().second;
                stack_.pop_back();
            } else if (phase_ == Phase::Story) {
                phase_ = Phase::Title;
                halted_ = true;
            }
            break;
        case 0x07: {
            std::string target = upper_ascii(S(0));
            if (legacy_.active && (target == "TITLE" || target == "MAINMENU")) {
                // Legacy (hook.dll-era) builds implement the title/menu screens in
                // Lua; jump there with our native title state machine instead.
                phase_ = Phase::Title;
                title_sel_ = 0;
                wait_ = WaitState{};
                pending_exec_.reset();
                transition_active_ = false;
                has_prev_ = false;
                log_line("[flow] legacy jump " + target + " -> TITLE screen");
                return;
            }
            if (phase_ == Phase::MainMenu && target == "MAINMENU") {
                if (mainmenu_runs_ >= 1) {
                    // mainmenu.ws2 played through: brand logo, warning screen, black fade.
                    phase_ = Phase::Title;
                    title_sel_ = 0;
                    wait_ = WaitState{};
                    transition_active_ = false;
                    has_prev_ = false;
                    log_line("[flow] MAINMENU pass complete -> TITLE");
                    return;
                }
                mainmenu_runs_ = 1;
            }
            scene_ = target;
            pc_ = 0;
            break;
        }
        case 0x08:
            halted_ = true;
            log_line("[vm] 0x08 exit at scene=" + scene_);
            break;
        case 0xff: {
            if (!stack_.empty()) {
                scene_ = stack_.back().first;
                pc_ = stack_.back().second;
                stack_.pop_back();
            } else {
                halted_ = true;
                if (phase_ == Phase::Story) {
                    log_line("[flow] story script ended scene=" + scene_);
                    phase_ = Phase::Title;
                    title_sel_ = 0;
                    wait_ = WaitState{};
                } else if (phase_ == Phase::MainMenu && legacy_.active) {
                    // START.ws2 is only a boot/effect routine in legacy builds;
                    // once it returns the native title menu takes over.
                    phase_ = Phase::Title;
                    title_sel_ = 0;
                    wait_ = WaitState{};
                    halted_ = false;
                    log_line("[flow] legacy START complete -> TITLE");
                }
            }
            break;
        }
        case 0x09: {
            int op = (int)F(0);
            int16_t idx = (int16_t)F(1);
            double raw = F(2);
            double operand = (op & 0x80) ? var((int16_t)raw) : raw;
            set_var(idx, arithmetic_value(op & 0x7f, var(idx), operand));
            break;
        }
        case 0x0b: {
            uint16_t idx = (uint16_t)(int16_t)F(0);
            if (F(1) != 0.0) flags_.insert(idx); else flags_.erase(idx);
            break;
        }
        case 0x0d: {
            int start = (int)F(0), count = (int)F(1);
            double val = F(2);
            for (int n = 0; n < count; ++n) set_var(start + n, val);
            break;
        }
        case 0x0e: {
            int start = (int)F(0), count = (int)F(1);
            bool on = F(2) != 0.0;
            for (int n = 0; n < count; ++n) {
                uint16_t idx = (uint16_t)(start + n);
                if (on) flags_.insert(idx); else flags_.erase(idx);
            }
            break;
        }
        case 0x0f: {
            select_items_.clear();
            int lng_base = -1;
            auto pit = program.by_pc.find(ins.pc);
            if (pit != program.by_pc.end() && pit->second < program.ins_slot.size()) lng_base = program.ins_slot[pit->second];
            size_t choice_index = 0;
            for (const auto& c : ins.choices) {
                ChoiceItem item;
                item.id = c.ops.size() > 0 ? (int16_t)c.ops[0].num() : 0;
                std::string raw_text;
                bool overridden = false;
                if (c.ops.size() > 1) {
                    auto ov = program.text_override.find(c.ops[1].off);
                    if (ov != program.text_override.end()) {
                        raw_text = ov->second;
                        overridden = true;
                        stats_.legacy_applied_choices++;
                    }
                }
                if (!overridden) {
                    if (program.has_lng && lng_base >= 0 &&
                        lng_base + (int)choice_index < (int)program.lng_texts.size()) {
                        raw_text = program.lng_texts[(size_t)(lng_base + (int)choice_index)];
                        stats_.lng_applied_choices++;
                    } else if (c.ops.size() > 1) {
                        raw_text = advhd_cp932_to_utf8(c.ops[1].s);
                    }
                }
                ++choice_index;
                item.text = clean_message_text(raw_text);
                int kind = c.ops.size() > 2 ? (int)c.ops[2].num() : 0;
                int16_t fidx = c.ops.size() > 3 ? (int16_t)c.ops[3].num() : -1;
                // Legacy (V1/V2) choices carry plain id/condition pairs; the flag
                // index is never pre-armed, so kind==0 alone marks an enabled entry.
                item.enabled = legacy_.active ? (kind == 0) : (kind == 0 && flag(fidx));
                select_items_.push_back(std::move(item));
            }
            select_sel_ = 0;
            for (size_t i = 0; i < select_items_.size(); ++i)
                if (select_items_[i].enabled) { select_sel_ = (int)i; break; }
            select_pc_ = ins.pc;
            select_scene_ = scene_;
            wait_.kind = WaitKind::Select;
            wait_.deadline = 0;
            wait_.click_skip = false;
            log_line("[vm] choice screen scene=" + scene_ + " items=" + std::to_string(select_items_.size()));
            if (legacy_.active) {
                for (size_t ci = 0; ci < select_items_.size(); ++ci)
                    log_line("[legacy] choice item " + std::to_string(ci) + " id=" + std::to_string(select_items_[ci].id) +
                             " enabled=" + (select_items_[ci].enabled ? "1" : "0") + " text=[" + select_items_[ci].text + "]");
            }
            break;
        }
        case 0x11: {
            std::string name = S(0);
            // V3 layout "sbf" (byte config before the float); V1/V2 "sf" (no config byte).
            double secs = program.ws2_version <= 2 ? F(1) : F(2);
            timers_[name] = now + std::max(0.0, secs) * 1000.0;
            break;
        }
        case 0x12: {
            std::string name = S(0);
            bool click = F(1) != 0.0;
            auto it = timers_.find(name);
            if (it != timers_.end() && now < it->second) {
                wait_.kind = WaitKind::Until;
                wait_.deadline = it->second;
                wait_.click_skip = click;
            }
            break;
        }
        case 0x13: break;
        case 0x14: {
            int32_t id = (int32_t)F(0);
            std::string raw_text;
            bool already_utf8 = false;
            int lng_slot = -1;
            auto pit = program.by_pc.find(ins.pc);
            if (pit != program.by_pc.end() && pit->second < program.ins_slot.size()) lng_slot = program.ins_slot[pit->second];
            if (program.has_lng && lng_slot >= 0 && lng_slot < (int)program.lng_texts.size() &&
                !program.lng_texts[(size_t)lng_slot].empty()) {
                // zh-CN .lng replaces the displayed text by playback slot.
                raw_text = program.lng_texts[(size_t)lng_slot];
                already_utf8 = true;
                stats_.lng_applied++;
            } else {
                auto ov = o.size() > 2 ? program.text_override.find(o[2].off) : program.text_override.end();
                if (ov != program.text_override.end()) {
                    raw_text = ov->second;
                    already_utf8 = true;
                    stats_.legacy_applied_messages++;
                } else {
                    raw_text = o.size() > 2 ? o[2].s : std::string();
                }
            }
            show_message(id, raw_text, already_utf8);
            wait_.kind = WaitKind::Text;
            wait_.deadline = 0;
            wait_.click_skip = true;
            break;
        }
        case 0x15:
            if (!o.empty()) {
                auto ov = program.text_override.find(o[0].off);
                if (ov != program.text_override.end()) {
                    msg_.speaker_raw = ov->second;
                    msg_.speaker = strip_alignment(ov->second);
                    stats_.legacy_applied_names++;
                } else {
                    show_speaker(o[0].s);
                }
            }
            break;
        case 0x16:
            close_message();
            break;
        case 0x17:
            tweens_.clear();
            queued_tracks_.clear();
            timers_.clear();
            break;
        case 0x19: break;
        case 0x1a:
            log_line("[lua] " + S(0));
            break;
        case 0x1b:
            log_line("[lua] system screen " + std::to_string((int)F(0)) + " (not implemented)");
            break;
        case 0x1c: {
            std::string name = S(0);
            std::string arg = S(1);
            if (name == "openAttention") {
                ++attention_count_;
                log_line("[lua] openAttention(" + arg + ")");
                wait_.kind = WaitKind::Attention;
                wait_.deadline = 0;
                wait_.click_skip = true;
            } else {
                log_line("[lua] " + name + "(" + arg + ")");
            }
            break;
        }
        case 0x1d: break;
        case 0x1e: {
            std::string id = S(0), file = S(1);
            bool loop = (int)F(4) == -1;
            double vol = std::max(0.0, std::min(10.0, F(5))) / 10.0;
            if (play_track(bgm_, id, file, loop, vol)) stats_.bgm_plays++;
            break;
        }
        case 0x1f: {
            std::string id = S(0);
            if (id == "*" || bgm_.slot == id) stop_track(bgm_);
            break;
        }
        case 0x20:
        case 0x2a: {
            std::string id = S(0);
            double gain = std::max(0.0, std::min(10.0, F(2))) / 10.0;
            if (bgm_.slot == id) bgm_.gain = gain;
            if (voice_.slot == id) voice_.gain = gain;
            if (se_.slot == id) se_.gain = gain;
            break;
        }
        case 0x28: {
            std::string id = S(0), file = S(1);
            double vol = std::max(0.0, std::min(10.0, F(5))) / 10.0;
            if (id.rfind("char", 0) == 0) {
                if (play_track(voice_, id, file, false, vol)) stats_.voice_plays++;
            } else {
                if (play_track(se_, id, file, false, vol)) stats_.se_plays++;
            }
            break;
        }
        case 0x29: {
            std::string id = S(0);
            if (id == "*" || voice_.slot == id) stop_track(voice_);
            if (id == "*" || se_.slot == id) stop_track(se_);
            break;
        }
        case 0x2d: break;
        case 0x2e: break;
        case 0x32:
            log_line("[face] " + S(0));
            break;
        case 0x33:
            put_image_layer(S(0), S(1));
            break;
        case 0x34:
            put_pna_layer(S(0), S(1));
            break;
        case 0x35:
        case 0x3a:
            log_line("[movie] opcode 0x" + std::string(ins.opcode == 0x35 ? "35" : "3a") + " " + S(1) + " not implemented");
            break;
        case 0x37:
            erase_layer(S(0));
            break;
        case 0x38: {
            std::string raw = S(0);
            std::string name = layer_name(raw);
            if (name.empty()) name = raw;
            layers_.erase(name);
            for (auto& tw : tweens_) if (tw.layer == name) tw.done = true;
            break;
        }
        case 0x39: {
            Layer* l = layer_mut(S(0));
            if (l && o.size() > 3 && o[3].kind == AdvhdOperand::Array) {
                l->pna_indexes.clear();
                for (const auto& item : o[3].arr) l->pna_indexes.push_back((int16_t)item.num());
            }
            break;
        }
        case 0x3d:
        case 0x3e:
            break;
        case 0x3f: {
            if (!o.empty() && o[0].kind == AdvhdOperand::Array) {
                order_.clear();
                for (const auto& item : o[0].arr) order_.push_back(lower_ascii(item.s));
            }
            break;
        }
        case 0x40: {
            Layer* l = layer_mut(S(0));
            if (l) l->mask = S(1);
            break;
        }
        case 0x42: {
            Layer* l = layer_mut(S(0));
            if (l) l->attributes.push_back((int)F(1));
            break;
        }
        case 0x43: break;
        case 0x45: {
            std::string name = layer_name(S(0));
            int group = (int)F(1);
            float values[4] = {0, 0, 0, 0};
            auto itl = layers_.find(name);
            if (itl != layers_.end()) {
                if (group == 0) std::memcpy(values, itl->second.offset, sizeof(values));
                else {
                    float* slot = group_ptr(itl->second, group, false);
                    if (slot) std::memcpy(values, slot, sizeof(values));
                }
            }
            for (int n = 0; n < 4; ++n) set_var((int)F(2 + n), values[n]);
            break;
        }
        case 0x46: {
            std::string name = layer_name(S(0));
            int group = (int)F(1);
            int flags = (int)F(2);
            float values[4];
            for (int n = 0; n < 4; ++n) {
                double v = F(3 + n);
                if (flags & (0x80 >> n)) v = var((int16_t)v);
                values[n] = (float)v;
            }
            if (group == 10 || group == 11) break;  // clip / source crop: not composed yet
            auto itl = layers_.find(name);
            if (itl == layers_.end()) break;
            float* slot = group_ptr(itl->second, group, false);
            if (slot) std::memcpy(slot, values, sizeof(values));
            break;
        }
        case 0x47: {
            std::string name = layer_name(S(0));
            std::string queue = S(1);
            TweenTrack tr;
            tr.group = (int)F(2);
            tr.mode = (int)F(3);
            int flags = (int)F(4);
            for (int n = 0; n < 4; ++n) {
                double v = F(5 + n);
                if (flags & (0x80 >> n)) v = var((int16_t)v);
                tr.target[n] = (float)v;
            }
            tr.seconds = (flags & 0x08) ? var((int16_t)F(9)) : F(9);
            tr.delay = (flags & 0x04) ? var((int16_t)F(11)) : F(11);
            std::string key = name + "\x1f" + queue;
            bool found = false;
            for (auto& q : queued_tracks_) {
                if (q.first == key) { q.second.push_back(tr); found = true; break; }
            }
            if (!found) queued_tracks_.push_back({key, {tr}});
            break;
        }
        case 0x48: {
            std::string name = layer_name(S(0));
            std::string queue = S(1);
            int loops = (int)F(2);
            std::string key = name + "\x1f" + queue;
            std::vector<TweenTrack> tracks;
            for (auto it = queued_tracks_.begin(); it != queued_tracks_.end(); ++it) {
                if (it->first == key) { tracks = it->second; queued_tracks_.erase(it); break; }
            }
            for (auto& tw : tweens_) if (tw.layer == name && tw.queue == queue) tw.done = true;
            if (tracks.empty() || !layers_.count(name)) break;
            Tween tw;
            tw.layer = name;
            tw.queue = queue;
            tw.tracks = std::move(tracks);
            tw.start = now;
            tw.loops = loops < 0 ? -1 : std::max(0, loops - 1);
            tweens_.push_back(std::move(tw));
            tick_tweens(now);
            break;
        }
        case 0x53: {
            std::string layer = layer_name(S(0));
            std::string queue = S(1);
            if (!layer.empty()) {
                for (auto& tw : tweens_) {
                    if (tw.layer == layer && (queue.empty() || tw.queue == queue)) tw.done = true;
                }
                std::string prefix = layer + "\x1f";
                queued_tracks_.erase(std::remove_if(queued_tracks_.begin(), queued_tracks_.end(),
                                                    [&](const std::pair<std::string, std::vector<TweenTrack>>& q) {
                                                        return q.first == prefix || q.first.rfind(prefix, 0) == 0;
                                                    }),
                                     queued_tracks_.end());
            }
            break;
        }
        case 0x56:
        case 0x5c:
            break;  // weather streak overlay: not composed
        case 0x57: {
            std::string name = layer_name(S(0));
            if ((int)F(1) != 0 && tweens_pending(name)) {
                wait_.kind = WaitKind::Until;
                wait_.deadline = now + 16.0;
                wait_.click_skip = false;
            }
            break;
        }
        case 0x58: {
            std::string name = layer_name(S(0));
            std::string queue = S(1);
            for (auto& tw : tweens_) if (tw.layer == name && tw.queue == queue) tw.done = true;
            break;
        }
        case 0x5b: break;
        case 0x64:
            // The presented scene (layers only, without dialog text) is the transition source.
            prev_rgba_ = last_scene_rgba_;
            has_prev_ = !prev_rgba_.empty();
            break;
        case 0x65: {
            double seconds = F(2);
            bool wait_flag = (int)F(4) == 1;
            if (seconds > 0.0) {
                transition_active_ = true;
                transition_start_ = now;
                transition_duration_ = seconds * 1000.0;
                stats_.transitions++;
                if (wait_flag) {
                    wait_.kind = WaitKind::Until;
                    wait_.deadline = now + transition_duration_;
                    wait_.click_skip = true;
                }
            } else if (wait_flag) {
                wait_ = WaitState{};
            }
            transition_rule_.clear();
            break;
        }
        case 0x66:
            transition_rule_ = S(0);
            break;
        case 0x67:
        case 0x68:
            break;
        case 0x6e: {
            std::string key = S(0), layer = S(1);
            if (layer.empty()) keys_.erase(key); else keys_[key] = layer;
            break;
        }
        case 0x6f:
            keys_.erase(S(0));
            break;
        case 0x71: break;
        case 0x73: {
            std::string key = S(0), pattern = S(1);
            int16_t fidx = (int16_t)F(2);
            std::string value;
            auto it = keys_.find(key);
            if (it != keys_.end()) value = it->second;
            bool matched = pattern.empty() ? value.empty()
                                           : upper_ascii(value).rfind(upper_ascii(pattern), 0) == 0;
            if (matched) flags_.insert((uint16_t)fidx); else flags_.erase((uint16_t)fidx);
            break;
        }
        case 0x75: {
            std::string alias = S(0), source = S(1);
            std::string asset;
            std::string lname = layer_name(source);
            auto it = layers_.find(lname);
            if (it != layers_.end()) asset = it->second.asset;
            if (asset.empty()) keys_.erase(alias); else keys_[alias] = asset;
            break;
        }
        case 0xfb:
            bracket_active_ = F(0) != 0.0;
            break;
        case 0xfc: {
            ++title_voice_marks_;
            if (play_track(voice_, "sysvoice", "SYS_TITLE_SET.ogg", false, 0.8)) stats_.voice_plays++;
            break;
        }
        case 0xfd: break;
        case 0xe6: break;
        default: {
            char buf[96];
            std::snprintf(buf, sizeof(buf), "[vm] unhandled opcode 0x%02x at pc=0x%x scene=%s", ins.opcode, (unsigned)ins.pc, scene_.c_str());
            log_line(buf);
            break;
        }
    }
}

void AdvhdEngine::step_vm(double now) {
    tick_tweens(now);
    int budget = 200000;
    while (budget-- > 0) {
        if (pending_exec_) {
            std::shared_ptr<AdvhdInstruction> pe = pending_exec_;
            pending_exec_.reset();
            auto prog = program_for(scene_);
            if (prog && prog->ok) { exec_instruction(*prog, *pe, now); continue; }
        }
        if (wait_.kind == WaitKind::Until) {
            if (now < wait_.deadline) return;
            wait_ = WaitState{};
            continue;
        }
        if (wait_.kind != WaitKind::None) return;
        if (halted_ || phase_ == Phase::Title || phase_ == Phase::None) return;
        auto prog = program_for(scene_);
        if (!prog || !prog->ok) return;
        const AdvhdInstruction* ins = advhd_program_at(*prog, pc_);
        if (!ins) {
            log_line("[vm] pc not on an instruction boundary scene=" + scene_ + " pc=" + std::to_string(pc_));
            halted_ = true;
            if (phase_ == Phase::Story) { phase_ = Phase::Title; title_sel_ = 0; }
            return;
        }
        exec_instruction(*prog, *ins, now);
    }
    log_line("[vm] instruction budget exhausted scene=" + scene_);
}

// ---------------------------------------------------------------------------
// Messages / names
// ---------------------------------------------------------------------------
std::string AdvhdEngine::strip_alignment(const std::string& raw_utf8) {
    // %LF = left/fixed face-name control code used by the name table; %LC/%LR/%LL = alignment.
    if (raw_utf8.rfind("%LF", 0) == 0 || raw_utf8.rfind("%LC", 0) == 0 || raw_utf8.rfind("%LR", 0) == 0 ||
        raw_utf8.rfind("%LL", 0) == 0)
        return raw_utf8.substr(3);
    return raw_utf8;
}

std::string AdvhdEngine::clean_message_text(const std::string& raw_utf8) const {
    std::string out;
    out.reserve(raw_utf8.size());
    size_t i = 0;
    const size_t n = raw_utf8.size();
    while (i < n) {
        if (raw_utf8[i] == '\\' && i + 1 < n && raw_utf8[i + 1] == 'n') {
            out.push_back('\n');
            i += 2;
            continue;
        }
        if (raw_utf8[i] == '%' && i + 1 < n) {
            if (raw_utf8.compare(i, 2, "%K") == 0 || raw_utf8.compare(i, 2, "%P") == 0) { i += 2; continue; }
            if (raw_utf8.compare(i, 3, "%LC") == 0 || raw_utf8.compare(i, 3, "%LR") == 0 ||
                raw_utf8.compare(i, 3, "%LL") == 0) { i += 3; continue; }
            if (raw_utf8.compare(i, 3, "%XS") == 0) {
                i += 3;
                while (i < n && raw_utf8[i] >= '0' && raw_utf8[i] <= '9') ++i;
                continue;
            }
            if (raw_utf8.compare(i, 3, "%XE") == 0) { i += 3; continue; }
            // Unknown code: drop '%' and following letter so raw control codes never leak.
            if (raw_utf8[i + 1] >= 'A' && raw_utf8[i + 1] <= 'Z') { i += 2; continue; }
        }
        out.push_back(raw_utf8[i]);
        ++i;
    }
    // CP932 private-use heart gaiji U+E63E -> U+2665.
    static const char kSrc[] = "\xEE\x98\xBE";
    static const char kDst[] = "\xE2\x99\xA5";
    size_t at = 0;
    while ((at = out.find(kSrc, at)) != std::string::npos) {
        out.replace(at, 3, kDst);
        at += 3;
    }
    return out;
}

void AdvhdEngine::show_message(int32_t id, const std::string& raw_input, bool already_utf8) {
    std::string raw_utf8 = already_utf8 ? raw_input : advhd_cp932_to_utf8(raw_input);
    msg_.open = true;
    msg_.id = id;
    msg_.raw = raw_utf8;
    msg_.segments.clear();
    msg_.seg_index = 0;
    // Split the raw text at click-wait markers "%K"; the final part may carry "%P".
    size_t pos = 0;
    std::vector<std::string> parts;
    while (true) {
        size_t k = raw_utf8.find("%K", pos);
        if (k == std::string::npos) { parts.push_back(raw_utf8.substr(pos)); break; }
        parts.push_back(raw_utf8.substr(pos, k - pos));
        pos = k + 2;
    }
    for (size_t i = 0; i < parts.size(); ++i) {
        std::string seg = clean_message_text(parts[i]);
        if (i + 1 == parts.size()) {
            if (!seg.empty() || msg_.segments.empty()) msg_.segments.push_back(seg);
        } else {
            msg_.segments.push_back(seg);
        }
    }
    if (msg_.segments.empty()) msg_.segments.push_back(std::string());
    msg_.text = msg_.segments[0];
    ++messages_shown_;
    stats_.messages++;
    last_text_log_ = (msg_.speaker.empty() ? std::string() : msg_.speaker + "：") + msg_.text;
    text_history_ += last_text_log_;
    text_history_ += "\n";
}

void AdvhdEngine::show_speaker(const std::string& raw_cp932) {
    std::string raw_utf8 = advhd_cp932_to_utf8(raw_cp932);
    msg_.speaker_raw = raw_utf8;
    std::string mapped = raw_utf8;
    if (lang_patch_) {
        auto it = name_table_.find(raw_utf8);
        if (it != name_table_.end()) {
            mapped = it->second;
            stats_.name_table_applied++;
        }
    }
    msg_.speaker = strip_alignment(mapped);
}

void AdvhdEngine::close_message() {
    msg_.open = false;
    msg_.speaker.clear();
    msg_.speaker_raw.clear();
    msg_.raw.clear();
    msg_.text.clear();
    msg_.segments.clear();
    msg_.seg_index = 0;
}

// ---------------------------------------------------------------------------
// Input / flow
// ---------------------------------------------------------------------------
void AdvhdEngine::start_story(const std::string& scene) {
    phase_ = Phase::Story;
    scene_ = upper_ascii(scene);
    pc_ = 0;
    stack_.clear();
    halted_ = false;
    wait_ = WaitState{};
    pending_exec_.reset();
    msg_ = MessageState{};
    layers_.clear();
    tweens_.clear();
    queued_tracks_.clear();
    keys_.clear();
    timers_.clear();
    vars_.clear();
    flags_.clear();
    transition_active_ = false;
    has_prev_ = false;
    log_line("[flow] story start scene=" + scene_ + " lang_patch=" + std::string(lang_patch_ ? "on(zh-CN names)" : "off"));
}

void AdvhdEngine::debug_start_story(const std::string& scene) { start_story(scene); }

void AdvhdEngine::debug_click() { handle_confirm(); }

void AdvhdEngine::update_title_selection(int delta) {
    if (title_items_ <= 0) return;
    title_sel_ = ((title_sel_ + delta) % title_items_ + title_items_) % title_items_;
}

void AdvhdEngine::title_confirm() {
    switch (title_sel_) {
        case 0:
            if (legacy_.active) {
                // Legacy story chain: logical AL_01 (the prologue script that the
                // patch ships as AL_01.txt / packed as title.ws2) continues via
                // 0x07 AL_02 -> AL_03 -> ... in script.
                log_line("[ui] title -> START GAME (legacy AL_01)");
                start_story("AL_01");
            } else {
                log_line("[ui] title -> START GAME (S0_01)");
                start_story("S0_01");
            }
            break;
        case 1:
            log_line("[ui] title -> CONTINUE (latest VGADV slot)");
            if (!continue_latest()) {
                open_menu(MenuScreen::Load);
                save_status_ = "没有可继续的 VGADV 存档（原生存档仅只读预览）";
            }
            break;
        case 2:
            open_menu(MenuScreen::Load);
            break;
        case 3:
            open_menu(MenuScreen::Config);
            break;
        case 4:
            open_menu(MenuScreen::Gallery);
            break;
        case 5:
        default:
            exited_ = true;
            log_line("[flow] title EXIT -> quit");
            break;
    }
}

void AdvhdEngine::handle_confirm() {
    if (menu_ != MenuScreen::None) {
        handle_menu_confirm();
        return;
    }
    if (phase_ == Phase::Title) {
        title_confirm();
        return;
    }
    if (wait_.kind == WaitKind::Text) {
        if (msg_.seg_index + 1 < msg_.segments.size()) {
            ++msg_.seg_index;
            msg_.text = msg_.segments[msg_.seg_index];
            last_text_log_ = (msg_.speaker.empty() ? std::string() : msg_.speaker + "：") + msg_.text;
        } else {
            wait_.kind = WaitKind::None;
        }
        return;
    }
    if (wait_.kind == WaitKind::Until) {
        if (wait_.click_skip) wait_.kind = WaitKind::None;
        return;
    }
    if (wait_.kind == WaitKind::Attention) {
        wait_.kind = WaitKind::None;
        log_line("[flow] attention dismissed by click");
        return;
    }
    if (wait_.kind == WaitKind::Select) {
        int idx = select_sel_;
        if (idx >= 0 && idx < (int)select_items_.size() && select_items_[idx].enabled) {
            auto prog = program_for(select_scene_);
            const AdvhdInstruction* ins = (prog && prog->ok) ? advhd_program_at(*prog, select_pc_) : nullptr;
            if (ins && idx < (int)ins->choices.size() && ins->choices[idx].continuation) {
                pending_exec_ = ins->choices[idx].continuation;
                pc_ = ins->next;
                log_line("[vm] choice picked index=" + std::to_string(idx) + " id=" + std::to_string(select_items_[idx].id));
                wait_ = WaitState{};
            }
        }
        return;
    }
}

void AdvhdEngine::input(int key, bool down) {
    if (key == 0) {
        if (down && !confirm_down_) confirm_press_ = true;
        confirm_down_ = down;
        return;
    }
    if (!down) return;
    if (menu_ != MenuScreen::None) {
        handle_menu_key(key);
        return;
    }
    if (key == 1) {
        if (phase_ == Phase::Title) {
            exited_ = true;
        } else if (phase_ == Phase::Story) {
            open_menu(MenuScreen::Pause);
            log_line("[ui] ESC in story -> pause menu");
        }
    } else if (key == 2 || key == 3) {
        int delta = key == 3 ? 1 : -1;
        if (phase_ == Phase::Title) {
            update_title_selection(delta);
        } else if (wait_.kind == WaitKind::Select && !select_items_.empty()) {
            int n = (int)select_items_.size();
            for (int k = 0; k < n; ++k) {
                select_sel_ = ((select_sel_ + delta) % n + n) % n;
                if (select_items_[select_sel_].enabled) break;
            }
        }
    }
}

void AdvhdEngine::set_pointer(int x, int y) {
    pointer_x_ = x;
    pointer_y_ = y;
    if (menu_ != MenuScreen::None) {
        switch (menu_) {
            case MenuScreen::Pause:
                if (x >= 430 && x <= 850)
                    for (int i = 0; i < 5; ++i)
                        if (y >= 230 + i * 52 && y < 230 + i * 52 + 44) menu_sel_ = i;
                break;
            case MenuScreen::Config:
                if (x >= 220 && x <= 1060)
                    for (int i = 0; i < 8; ++i)
                        if (y >= 190 + i * 52 && y < 190 + i * 52 + 44) config_sel_ = i;
                break;
            case MenuScreen::Save:
            case MenuScreen::Load: {
                int total = 8 + std::min<int>((int)native_saves_.size(), 4);
                for (int i = 0; i < total; ++i) {
                    int ry = (i < 8) ? (132 + i * 40) : (466 + (i - 8) * 36);
                    if (y >= ry - 4 && y < ry + 36) { slot_sel_ = i; break; }
                }
                break;
            }
            case MenuScreen::Gallery:
                if (!gallery_viewer_) {
                    for (int r = 0; r < 3; ++r)
                        for (int c = 0; c < 3; ++c) {
                            int cx = 508 + c * 202, cy = 183 + r * 119;
                            if (x >= cx && x < cx + 192 && y >= cy && y < cy + 109) {
                                int idx = gallery_page_ * 9 + r * 3 + c;
                                if (idx >= 0 && idx < (int)gallery_entries_.size()) gallery_sel_ = idx;
                            }
                        }
                }
                break;
            default:
                break;
        }
        return;
    }
    if (phase_ == Phase::Title) {
        if (x >= 110 && x <= 560)
            for (int i = 0; i < title_items_; ++i)
                if (y >= 270 + i * 48 && y < 270 + i * 48 + 42) title_sel_ = i;
        return;
    }
    if (phase_ == Phase::Story && wait_.kind == WaitKind::Select && !select_items_.empty()) {
        const int w = 560, h = 48, step = 58, x0 = (stats_.width - w) / 2, y0 = 250;
        if (x >= x0 && x < x0 + w && y >= y0) {
            int i = (y - y0) / step;
            if (i >= 0 && i < (int)select_items_.size() && y >= y0 + i * step && y < y0 + i * step + h &&
                select_items_[i].enabled)
                select_sel_ = i;
        }
    }
}

// ---------------------------------------------------------------------------
// Audio
// ---------------------------------------------------------------------------
bool AdvhdEngine::play_track(AudioTrack& track, const std::string& slot, const std::string& file, bool loop, double gain) {
    std::vector<uint8_t> bytes;
    OverlayReadProvenance prov;
    if (!read_resource(file, bytes, &prov)) {
        log_line("[audio] missing " + file);
        return false;
    }
    OggPcm pcm;
    if (!decode_ogg(bytes.data(), bytes.size(), pcm) || pcm.channels <= 0 || pcm.sample_rate <= 0 || pcm.pcm.empty()) {
        stats_.audio_decode_fail++;
        log_line("[audio] decode fail " + file + " (" + prov.layer + ")");
        return false;
    }
    track.slot = slot;
    track.pcm = std::move(pcm);
    track.cursor = 0.0;
    track.gain = gain;
    track.loop = loop;
    track.active = true;
    char buf[224];
    std::snprintf(buf, sizeof(buf), "[audio] play slot=%s file=%s layer=%s rate=%d ch=%d frames=%zu loop=%d gain=%.1f",
                  slot.c_str(), file.c_str(), prov.layer.c_str(), track.pcm.sample_rate, track.pcm.channels,
                  track.pcm.frames(), loop ? 1 : 0, gain);
    log_line(buf);
    return true;
}

void AdvhdEngine::stop_track(AudioTrack& track) { track.active = false; }

bool AdvhdEngine::any_audio_active() const {
    return bgm_.active || voice_.active || se_.active;
}

void AdvhdEngine::mix_audio(AudioChunk& audio) {
    static const int kRate = 44100;
    static const int kFrames = 706;  // ~16 ms per step
    audio.sample_rate = kRate;
    audio.channels = 2;
    audio.pcm.assign((size_t)kFrames * 2, 0);
    float mix[706 * 2];
    for (int i = 0; i < kFrames * 2; ++i) mix[i] = 0.0f;
    AudioTrack* tracks[3] = {&bgm_, &voice_, &se_};
    for (AudioTrack* tp : tracks) {
        AudioTrack& t = *tp;
        if (!t.active || t.pcm.pcm.empty() || t.pcm.sample_rate <= 0) continue;
        const size_t total = t.pcm.frames();
        if (total == 0) continue;
        const int ch = t.pcm.channels;
        const double step = (double)t.pcm.sample_rate / (double)kRate;
        double cur = t.cursor;
        float vol_factor = tp == &bgm_ ? settings_.bgm_vol / 10.0f
                           : tp == &voice_ ? settings_.voice_vol / 10.0f
                                           : settings_.se_vol / 10.0f;
        float g = (float)t.gain * vol_factor;
        for (int i = 0; i < kFrames; ++i) {
            if (cur >= (double)total) {
                if (t.loop) cur = std::fmod(cur, (double)total);
                else { t.active = false; break; }
            }
            size_t idx = (size_t)cur;
            float l, r;
            if (ch == 1) { l = r = t.pcm.pcm[idx] / 32768.0f; }
            else { l = t.pcm.pcm[idx * (size_t)ch] / 32768.0f; r = t.pcm.pcm[idx * (size_t)ch + 1] / 32768.0f; }
            mix[i * 2] += l * g;
            mix[i * 2 + 1] += r * g;
            cur += step;
        }
        t.cursor = cur;
    }
    int peak = 0;
    for (int i = 0; i < kFrames * 2; ++i) {
        float v = mix[i] * 0.85f;  // headroom for voice + BGM + SE mixing
        if (v > 1.0f) v = 1.0f;
        if (v < -1.0f) v = -1.0f;
        int s = (int)std::lround(v * 32767.0f);
        audio.pcm[(size_t)i] = (int16_t)s;
        int a = s < 0 ? -s : s;
        if (a > peak) peak = a;
    }
    last_audio_peak_ = peak;
    if (peak > 0) audio_nonzero_steps_++;
}

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------
void AdvhdEngine::blit_layer(SoftSurface& surface, const Layer& layer, double now) {
    (void)now;
    int dx = (int)std::lround(layer.pos[0] + layer.offset[0]);
    int dy = (int)std::lround(layer.pos[1] + layer.offset[1]);
    float alpha = std::max(0.0f, std::min(1.0f, layer.color[3]));
    if (alpha <= 0.001f) return;
    if (layer.src == Layer::ImageSrc && layer.image && !layer.image->bgra.empty()) {
        const Image& im = *layer.image;
        double base = 1.0;
        if (im.width > stats_.width) base = (double)stats_.width / (double)im.width;
        double sx = base * std::fabs(layer.scale[0] <= 0.0f ? 1.0 : layer.scale[0]);
        double sy = base * std::fabs(layer.scale[1] <= 0.0f ? 1.0 : layer.scale[1]);
        int dw = std::max(1, (int)std::lround(im.width * sx));
        int dh = std::max(1, (int)std::lround(im.height * sy));
        uint8_t op = (uint8_t)std::lround(alpha * 255.0f);
        if (dw == im.width && dh == im.height) surface.blit_bgra(im, dx, dy, op);
        else surface.blit_bgra_scaled(im, dx, dy, dw, dh, op);
    } else if (layer.src == Layer::PnaSrc && layer.pna && layer.pna->ok) {
        auto draw_part = [&](int index) {
            if (index < 0 || index >= (int)layer.pna->parts.size()) return;
            const PnaPartImage& p = layer.pna->parts[(size_t)index];
            if (!p.ok || p.image.bgra.empty()) return;
            double op = std::max(0.0, std::min(1.0, (double)alpha * p.opacity));
            uint8_t opq = (uint8_t)std::lround(op * 255.0);
            surface.blit_bgra(p.image, dx + p.x, dy + p.y, opq);
        };
        if (layer.pna_indexes.empty()) {
            for (int i = (int)layer.pna->parts.size() - 1; i >= 0; --i) draw_part(i);
        } else {
            std::vector<int> ids = layer.pna_indexes;
            std::sort(ids.begin(), ids.end(), std::greater<int>());
            for (int i : ids) draw_part(i);
        }
    }
}

void AdvhdEngine::compose(SoftSurface& surface, double now) {
    surface.reset(stats_.width, stats_.height);
    surface.clear(0, 0, 0, 255);
    struct Item {
        int rank;
        int id;
        Layer* layer;
    };
    std::vector<Item> items;
    items.reserve(layers_.size());
    for (auto& kv : layers_) {
        if (kv.second.src == Layer::Empty) continue;
        int rank = 500;
        std::string lname = lower_ascii(kv.first);
        for (size_t k = 0; k < order_.size(); ++k) {
            if (order_[k] == lname) { rank = (int)k; break; }
        }
        items.push_back({rank, kv.second.id, &kv.second});
    }
    // Later FlagInit/order entries sit further back; draw back-to-front so the
    // first listed layers (dialog data, event CG) end up on top.
    std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) {
        if (a.rank != b.rank) return a.rank > b.rank;
        return a.id < b.id;
    });
    for (auto& it : items) blit_layer(surface, *it.layer, now);
}

void AdvhdEngine::draw_notice(SoftSurface& surface, const std::string& text, int y, int size, uint8_t r, uint8_t g, uint8_t b) {
    if (!glyph_) return;
    SoftTextStyle st;
    st.size = size;
    st.r = r; st.g = g; st.b = b; st.a = 255;
    st.shadow = true;
    soft_draw_text(surface, glyph_, text, 48, y, stats_.width - 96, st, 1);
}

void AdvhdEngine::draw_message_overlay(SoftSurface& surface) {
    if (!msg_.open && msg_.speaker.empty() && msg_.text.empty()) return;
    // Real dialog frame from SysGraphic.arc (PNAP canvas 1280x190 for V3,
    // 1280x217 for legacy builds), bottom-aligned.
    auto pna = load_pna("Sys_Dialog.pna");
    const int canvas_h = (pna && pna->ok && pna->canvas_h > 0) ? pna->canvas_h : 190;
    const int base_y = stats_.height - canvas_h;
    if (pna && pna->ok) {
        if (legacy_.active) {
            // Legacy Sys_Dialog.pna packs many UI variants plus a debug
            // font-test bitmap (id 2: "1234567890 / テストTEST"); only the
            // full-width frame background (id 1) belongs to the message box.
            for (int i = (int)pna->parts.size() - 1; i >= 0; --i) {
                const PnaPartImage& p = pna->parts[(size_t)i];
                if (p.id != 1 || !p.ok || p.image.bgra.empty()) continue;
                uint8_t op = (uint8_t)std::lround(std::max(0.0, std::min(1.0, p.opacity)) * 255.0);
                surface.blit_bgra(p.image, p.x, base_y + p.y, op);
            }
        } else {
            for (int i = (int)pna->parts.size() - 1; i >= 0; --i) {
                const PnaPartImage& p = pna->parts[(size_t)i];
                if (!p.ok || p.image.bgra.empty()) continue;
                uint8_t op = (uint8_t)std::lround(std::max(0.0, std::min(1.0, p.opacity)) * 255.0);
                surface.blit_bgra(p.image, p.x, base_y + p.y, op);
            }
        }
    }
    if (!glyph_) return;
    const int speaker_y = base_y + (legacy_.active ? 26 : 16);
    const int text_y = base_y + (legacy_.active ? 86 : 62);
    if (!msg_.speaker.empty()) {
        SoftTextStyle ns;
        ns.size = 26;
        ns.r = 255; ns.g = 226; ns.b = 130; ns.a = 255;
        ns.line_height = 32;
        ns.shadow = true;
        soft_draw_text(surface, glyph_, msg_.speaker, 178, speaker_y, 420, ns, 1);
    }
    if (!msg_.text.empty()) {
        SoftTextStyle ts;
        int psize = std::max(16, std::min(48, settings_.text_size));
        ts.size = psize;
        ts.r = 40; ts.g = 30; ts.b = 40; ts.a = 255;  // legacy frames are light pink: dark ink
        if (!legacy_.active) { ts.r = 255; ts.g = 255; ts.b = 255; }
        ts.line_height = psize + 9;
        ts.shadow = legacy_.active ? false : true;
        soft_draw_text(surface, glyph_, msg_.text, 178, text_y, 930, ts, 4);
    }
}

void AdvhdEngine::draw_select_overlay(SoftSurface& surface) {
    if (select_items_.empty()) return;
    int w = 560, h = 48, step = 58;
    int x = (stats_.width - w) / 2;
    int y0 = 250;
    for (size_t i = 0; i < select_items_.size(); ++i) {
        int y = y0 + (int)i * step;
        bool sel = (int)i == select_sel_;
        bool en = select_items_[i].enabled;
        surface.fill_rect(x - 4, y - 4, w + 8, h + 8, sel ? 250 : 120, sel ? 200 : 120, sel ? 60 : 130, 60);
        surface.fill_rect(x, y, w, h, 0, 0, 0, 190);
        if (glyph_) {
            SoftTextStyle st;
            st.size = 28;
            st.line_height = 34;
            st.shadow = true;
            if (!en) { st.r = 130; st.g = 130; st.b = 130; }
            else if (sel) { st.r = 255; st.g = 226; st.b = 120; }
            else { st.r = 240; st.g = 240; st.b = 240; }
            st.a = 255;
            soft_draw_text(surface, glyph_, select_items_[i].text, x + 24, y + 8, w - 48, st, 1);
        }
    }
}

void AdvhdEngine::build_title_base() {
    title_base_built_ = true;
    SoftSurface s;
    s.reset(stats_.width, stats_.height);
    s.clear(0, 0, 0, 255);
    // Real title UI composition: SysGraphic.arc!sys_nms.pna for V3 games. Legacy
    // builds keep their title art/logo/buttons inside Lua-driven Sys_title.pna
    // groups; compose a clean academy backdrop from Chip2.arc instead.
    std::string title_asset = legacy_.active ? "BG_001AL.png" : "sys_nms.pna";
    if (!legacy_.active) {
        auto pna = load_pna(title_asset);
        if (pna && pna->ok) {
            for (int i = (int)pna->parts.size() - 1; i >= 0; --i) {
                const PnaPartImage& p = pna->parts[(size_t)i];
                if (!p.ok || p.image.bgra.empty()) continue;
                uint8_t op = (uint8_t)std::lround(std::max(0.0, std::min(1.0, p.opacity)) * 255.0);
                s.blit_bgra(p.image, p.x, p.y, op);
            }
        } else {
            auto logo = load_image("logo.PNG");
            if (logo) s.blit_bgra_scaled(*logo, 240, 180, 800, 360, 255);
        }
    } else {
        auto bg = load_image("BG_001AL.png");
        if (bg && !bg->bgra.empty()) s.blit_bgra_scaled(*bg, 0, 0, stats_.width, stats_.height, 255);
        else s.clear(12, 16, 34, 255);
    }
    title_base_rgba_ = s.rgba;
    log_line("[title] base built from " + title_asset + " decoded_parts=" + std::to_string(0) +
             (legacy_.active ? " (legacy academy backdrop)" : ""));
}

void AdvhdEngine::draw_title_overlay(SoftSurface& surface) {
    static const char* kZh[4] = {"开始游戏", "继续游戏", "设置", "退出"};
    static const char* kJp[4] = {"はじめから", "つづきから", "コンフィグ", "終了"};
    if (!glyph_) return;
    for (int i = 0; i < title_items_; ++i) {
        SoftTextStyle st;
        st.size = 22;
        st.line_height = 28;
        st.shadow = true;
        bool sel = (i == title_sel_);
        if (sel) { st.r = 255; st.g = 222; st.b = 110; st.a = 255; }
        else { st.r = 238; st.g = 238; st.b = 238; st.a = 255; }
        const char* label = lang_patch_ ? kZh[i] : kJp[i];
        soft_draw_text(surface, glyph_, label, 172, 304 + 28 * i, 420, st, 1);
        if (sel) {
            surface.fill_rect(150, 330 + 28 * i, 310, 2, 255, 222, 110, 200);
        }
    }
}

// ---------------------------------------------------------------------------
// Frame step
// ---------------------------------------------------------------------------
bool AdvhdEngine::step(Frame& frame, AudioChunk& audio) {
    audio = AudioChunk{};
    ++frame_no_;
    now_ms_ += 16.0;
    stats_.cfg_encoding_used = g_cfg_encoding_used;
    stats_.cfg_decode_failed = g_cfg_decode_failed;
    bool clicked = confirm_press_;
    confirm_press_ = false;
    if (auto_click_frames_ > 0 && frame_no_ % auto_click_frames_ == 0) clicked = true;
    if (clicked && auto_click_frames_ > 0 && auto_choice_ >= 0 && menu_ == MenuScreen::None &&
        phase_ == Phase::Story && wait_.kind == WaitKind::Select && !select_items_.empty()) {
        int idx = auto_choice_ % (int)select_items_.size();
        if (idx < 0) idx += (int)select_items_.size();
        if (select_items_[idx].enabled) select_sel_ = idx;
    }
    if (clicked) handle_confirm();
    if (exited_) {
        frame = Frame{};
        return false;
    }
    const double now = now_ms_;
    if (phase_ == Phase::MainMenu || (phase_ == Phase::Story && menu_ == MenuScreen::None)) step_vm(now);
    // Config "自动播放": advance text waits automatically using auto_speed.
    if (settings_.auto_play && phase_ == Phase::Story && menu_ == MenuScreen::None && wait_.kind == WaitKind::Text) {
        if (auto_last_msg_ != messages_shown_) {
            auto_last_msg_ = messages_shown_;
            auto_text_frames_ = 0;
        }
        ++auto_text_frames_;
        int period = std::max(8, 72 - settings_.auto_speed * 6);
        if (auto_text_frames_ >= period) {
            auto_text_frames_ = 0;
            handle_confirm();
        }
    }
    if (transition_active_ && now >= transition_start_ + transition_duration_) {
        transition_active_ = false;
        has_prev_ = false;
    }
    if (menu_ != MenuScreen::None) {
        if (menu_ == MenuScreen::Gallery) {
            draw_gallery_screen(surface_);
        } else {
            draw_menu_backdrop(surface_, now);
            surface_.fill_rect(0, 0, stats_.width, stats_.height, 0, 0, 0, 140);
            if (menu_ == MenuScreen::Pause) draw_pause_screen(surface_);
            else if (menu_ == MenuScreen::Config) draw_config_screen(surface_);
            else draw_save_screen(surface_);
        }
    } else if (phase_ == Phase::Title) {
        draw_title_screen(surface_);
    } else if (phase_ == Phase::None) {
        surface_.reset(stats_.width, stats_.height);
        surface_.clear(0, 0, 0, 255);
    } else {
        compose(surface_, now);
        last_scene_rgba_ = surface_.rgba;
        // Crossfade the presented scene layers only; dialog/choice overlays stay crisp on top.
        if (transition_active_ && has_prev_ && prev_rgba_.size() == surface_.rgba.size()) {
            double t = transition_duration_ > 0.0
                           ? std::max(0.0, std::min(1.0, (now - transition_start_) / transition_duration_))
                           : 1.0;
            double a = 1.0 - t;
            const uint8_t* p = prev_rgba_.data();
            uint8_t* c = surface_.rgba.data();
            const size_t n = surface_.rgba.size();
            for (size_t i = 0; i < n; ++i) c[i] = (uint8_t)(p[i] * a + c[i] * t + 0.5);
        }
        if (phase_ == Phase::Story) {
            draw_message_overlay(surface_);
            if (wait_.kind == WaitKind::Select) draw_select_overlay(surface_);
        }
    }
    frame.width = stats_.width;
    frame.height = stats_.height;
    surface_.to_frame(frame);
    mix_audio(audio);
    return true;
}

// ---------------------------------------------------------------------------
// Patch / overlay report
// ---------------------------------------------------------------------------
namespace {
std::string save_escape(const std::string& in) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    out.reserve(in.size() + 8);
    for (unsigned char c : in) {
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '.' || c == '_' ||
            c == '-' || c == ' ' || c == '/') {
            out.push_back((char)c);
        } else {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 15]);
        }
    }
    return out;
}
std::string save_unescape(const std::string& in) {
    auto hv = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        return -1;
    };
    std::string out;
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            int a = hv(in[i + 1]), b = hv(in[i + 2]);
            if (a >= 0 && b >= 0) { out.push_back((char)((a << 4) | b)); i += 2; continue; }
        }
        out.push_back(in[i]);
    }
    return out;
}
}  // namespace

// ---------------------------------------------------------------------------
// Native menu state machine (equivalent UI layer for the Lua-driven menus)
// ---------------------------------------------------------------------------
namespace {
std::string ui_env(const char* name) {
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string();
}
std::string ui_basename(const std::string& p) {
    size_t cut = p.find_last_of("/\\");
    std::string b = cut == std::string::npos ? p : p.substr(cut + 1);
    while (!b.empty() && (b.back() == '/' || b.back() == '\\')) b.pop_back();
    return b;
}
std::string ui_norm_key(const std::string& s) {
    std::string out;
    bool last_us = false;
    for (unsigned char c : s) {
        if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) { out.push_back((char)c); last_us = false; }
        else if (!last_us) { out.push_back('_'); last_us = true; }
    }
    while (!out.empty() && out.front() == '_') out.erase(out.begin());
    while (!out.empty() && out.back() == '_') out.pop_back();
    return out;
}
std::string ui_truncate(const std::string& s, size_t max_cp) {
    std::string out;
    size_t i = 0, count = 0;
    while (i < s.size()) {
        unsigned char c = (unsigned char)s[i];
        size_t len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : 4;
        if (i + len > s.size()) len = s.size() - i;
        if (count >= max_cp) { out += "…"; break; }
        if (c == '\n' || c == '\r') out.push_back(' ');
        else out.append(s, i, len);
        i += len;
        ++count;
    }
    return out;
}
void ui_draw_text(SoftSurface& s, const SoftGlyphRaster& g, const std::string& text, int x, int y, int max_w, int size,
                  uint8_t r, uint8_t gg, uint8_t b, uint8_t a = 255, int max_lines = 1) {
    if (!g || text.empty() || size <= 0) return;
    // Menu text renderer with ink-trimmed advances: soft_draw_text uses a fixed
    // size/2 advance for ASCII while GDI glyph bitmaps are size+4 wide, which
    // makes Latin labels overlap. Trimming each glyph to its ink box fixes that
    // without touching the shared soft_surface code used by story text.
    const int line_h = size + size / 4 + 2;
    int cx = x, cy = y, lines = 1;
    std::vector<uint32_t> cps = utf8_codepoints(text);
    for (size_t i = 0; i < cps.size(); ++i) {
        uint32_t cp = cps[i];
        if (cp == '\r') continue;
        if (cp == '\n') {
            if (max_lines > 0 && lines >= max_lines) break;
            ++lines;
            cx = x;
            cy += line_h;
            continue;
        }
        if (cp == ' ' || cp == 0x3000) {
            int w = cp == 0x3000 ? size : std::max(2, size / 3);
            if (max_w > 0 && cx > x && cx + w > x + max_w) {
                if (max_lines > 0 && lines >= max_lines) break;
                ++lines;
                cx = x;
                cy += line_h;
                continue;
            }
            cx += w;
            continue;
        }
        SoftGlyph gl;
        if (!g(cp, size, gl) || gl.width <= 0 || gl.height <= 0) {
            cx += cp < 0x80 ? std::max(2, size / 2) : size;
            continue;
        }
        int x0 = gl.width, x1 = -1;
        for (int gy = 0; gy < gl.height; ++gy) {
            const uint8_t* row = gl.alpha.data() + (size_t)gy * gl.width;
            for (int gx = 0; gx < gl.width; ++gx)
                if (row[gx]) {
                    if (gx < x0) x0 = gx;
                    if (gx > x1) x1 = gx;
                }
        }
        if (x1 < 0) {
            cx += cp < 0x80 ? std::max(2, size / 2) : size;
            continue;
        }
        int gw = x1 - x0 + 1;
        int adv = cp < 0x80 ? gw + std::max(1, size / 10) : std::max(size, gw);
        if (max_w > 0 && cx > x && cx + adv > x + max_w) {
            if (max_lines > 0 && lines >= max_lines) break;
            ++lines;
            cx = x;
            cy += line_h;
        }
        if (a < 255) {
            uint8_t sa = (uint8_t)(a * 3 / 4);
            s.draw_glyph(gl, cx - x0 + 2, cy - 2 + 2, 0, 0, 0, sa);
        } else {
            s.draw_glyph(gl, cx - x0 + 2, cy - 2 + 2, 0, 0, 0, 190);
        }
        s.draw_glyph(gl, cx - x0, cy - 2, r, gg, b, a);
        cx += adv;
    }
}
void ui_border(SoftSurface& s, int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    s.fill_rect(x, y, w, 2, r, g, b, a);
    s.fill_rect(x, y + h - 2, w, 2, r, g, b, a);
    s.fill_rect(x, y, 2, h, r, g, b, a);
    s.fill_rect(x + w - 2, y, 2, h, r, g, b, a);
}
}  // namespace

std::string AdvhdEngine::resolve_save_dir() const {
    if (save_dir_explicit_ && !save_dir_.empty()) return save_dir_;
    std::string env = ui_env("VGEMU_ADVHD_SAVEDIR");
    if (!env.empty()) return env;
    std::string prof = ui_env("USERPROFILE");
    if (prof.empty()) prof = ui_env("HOME");
    if (!prof.empty()) return prof + "/VGEmuSaves/advhd";
    return "vgemu_advhd_saves";
}

std::string AdvhdEngine::resolve_native_save_dir() const {
    if (native_save_dir_explicit_) return native_save_dir_;
    std::string env = ui_env("VGEMU_ADVHD_NATIVE_SAVEDIR");
    if (!env.empty()) return env;
    std::string prof = ui_env("USERPROFILE");
    if (prof.empty()) prof = ui_env("HOME");
    if (prof.empty()) return {};
    std::string base = prof + "/Saved Games/WillPlus";
    std::vector<DirEntry> ents;
    if (!list_dir_utf8(base, ents)) return {};
    std::string want = ui_norm_key(ui_basename(src_.root));
    for (const auto& e : ents) {
        if (!e.is_dir) continue;
        if (ui_norm_key(e.name) == want) return base + "/" + e.name;
    }
    return {};
}

void AdvhdEngine::load_settings() {
    if (save_dir_.empty()) return;
    std::vector<uint8_t> b;
    if (!read_file_utf8(save_dir_ + "/settings.cfg", b)) return;
    std::istringstream iss(std::string((const char*)b.data(), b.size()));
    std::string k;
    double v = 0;
    while (iss >> k >> v) {
        if (k == "bgm_vol") settings_.bgm_vol = (int)v;
        else if (k == "se_vol") settings_.se_vol = (int)v;
        else if (k == "voice_vol") settings_.voice_vol = (int)v;
        else if (k == "text_size") settings_.text_size = (int)v;
        else if (k == "auto_play") settings_.auto_play = v != 0;
        else if (k == "auto_speed") settings_.auto_speed = (int)v;
        else if (k == "last_slot") settings_.last_slot = (int)v;
    }
    settings_.bgm_vol = std::max(0, std::min(10, settings_.bgm_vol));
    settings_.se_vol = std::max(0, std::min(10, settings_.se_vol));
    settings_.voice_vol = std::max(0, std::min(10, settings_.voice_vol));
    settings_.text_size = std::max(20, std::min(38, settings_.text_size));
    settings_.auto_speed = std::max(1, std::min(10, settings_.auto_speed));
    settings_.last_slot = std::max(0, std::min(7, settings_.last_slot));
}

void AdvhdEngine::save_settings() {
    if (save_dir_.empty()) return;
    ensure_dir_utf8(save_dir_);
    std::ostringstream os;
    os << "bgm_vol " << settings_.bgm_vol << "\nse_vol " << settings_.se_vol << "\nvoice_vol " << settings_.voice_vol
       << "\ntext_size " << settings_.text_size << "\nauto_play " << (settings_.auto_play ? 1 : 0) << "\nauto_speed "
       << settings_.auto_speed << "\nlast_slot " << settings_.last_slot << "\n";
    std::string s = os.str();
    write_file_utf8(save_dir_ + "/settings.cfg", s.data(), s.size());
}

void AdvhdEngine::apply_settings_save() { save_settings(); }

std::string AdvhdEngine::slot_path(int zero_based) const {
    return save_dir_ + "/slot0" + std::to_string(zero_based + 1) + ".vgadv";
}

void AdvhdEngine::refresh_slots() {
    save_slots_.assign(8, SaveSlotInfo{});
    for (int i = 0; i < 8; ++i) {
        SaveSlotInfo& s = save_slots_[i];
        s.file = slot_path(i);
        std::vector<uint8_t> b;
        if (!read_file_utf8(s.file, b) || b.empty()) continue;
        std::string t((const char*)b.data(), b.size());
        if (t.rfind("VGADV1", 0) != 0) continue;
        s.exists = true;
        s.valid = true;
        std::istringstream iss(t);
        std::string line;
        std::getline(iss, line);  // VGADV1
        while (std::getline(iss, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            size_t sp = line.find(' ');
            std::string tag = line.substr(0, sp);
            std::string rest = sp == std::string::npos ? std::string() : line.substr(sp + 1);
            if (tag == "scene") s.scene = save_unescape(rest);
            else if (tag == "pc") s.pc = (uint32_t)std::strtoul(rest.c_str(), nullptr, 10);
            else if (tag == "counters") s.messages = std::atoi(rest.c_str());
            else if (tag == "msgtext") s.text = save_unescape(rest);
        }
    }
}

void AdvhdEngine::scan_native_saves() {
    native_saves_.clear();
    stats_.native_saves_parsed = 0;
    stats_.native_blocks = 0;
    if (native_save_dir_.empty()) return;
    std::vector<DirEntry> ents;
    if (!list_dir_utf8(native_save_dir_, ents)) {
        log_line("[native] cannot list " + native_save_dir_);
        return;
    }
    std::sort(ents.begin(), ents.end(), [](const DirEntry& a, const DirEntry& b) { return a.name < b.name; });
    for (const auto& e : ents) {
        if (e.is_dir) continue;
        const std::string& n = e.name;
        if (n.find("Save") == std::string::npos) continue;
        if (ends_with_ci(n, ".png") || ends_with_ci(n, ".jpg")) continue;
        if (n == "Save000" || n.rfind("Resume.", 0) == 0) continue;
        if (n.find("Favorite") != std::string::npos || n.find("MessageFlag") != std::string::npos || ends_with_ci(n, "GS"))
            continue;
        std::vector<uint8_t> b;
        if (!read_file_utf8(native_save_dir_ + "/" + n, b)) continue;
        AdvhdCcstSave sv;
        if (!advhd_ccst_parse(b.data(), b.size(), sv)) continue;
        stats_.native_saves_parsed++;
        stats_.native_blocks += (int)sv.blocks.size();
        char buf[512];
        std::string scenes;
        for (const auto& t : sv.latest_scene_tokens) scenes += (scenes.empty() ? "" : ",") + t;
        std::snprintf(buf, sizeof(buf),
                      "[native] parsed %s magic=%s blocks=%zu ring_monotonic=%d ring_breaks=%d distinct_texts=%d "
                      "latest_tick=%u latest=[%.40s] scenes=[%s]",
                      n.c_str(), sv.magic.c_str(), sv.blocks.size(), sv.ring_monotonic ? 1 : 0, sv.ring_breaks,
                      sv.distinct_texts, sv.latest_tick, sv.latest_text.c_str(), scenes.c_str());
        log_line(buf);
        NativeSaveInfo info;
        info.file = n;
        info.ccst = std::move(sv);
        native_saves_.push_back(std::move(info));
    }
}

void AdvhdEngine::ensure_gallery_entries() {
    if (gallery_entries_loaded_) return;
    gallery_entries_loaded_ = true;
    gallery_entries_.clear();
    std::set<std::string> seen;
    for (const auto& layer : arc_layers_) {
        if (layer->patch) continue;
        std::string rel = lower_ascii(layer->rel);
        if (rel.find("chip5.arc") == std::string::npos && rel.find("chip6.arc") == std::string::npos) continue;
        for (const auto& ae : layer->info.entries) {
            std::string ln = lower_ascii(ae.name);
            if (ln.size() < 10 || ln.compare(ln.size() - 5, 5, "l.png") != 0) continue;
            if (!seen.insert(ln).second) continue;
            gallery_entries_.push_back({layer->rel, ae.name});
        }
    }
    std::sort(gallery_entries_.begin(), gallery_entries_.end(),
              [](const GalleryEntry& a, const GalleryEntry& b) { return lower_ascii(a.name) < lower_ascii(b.name); });
    stats_.gallery_cgs = (int)gallery_entries_.size();
    gallery_sel_ = 0;
    gallery_page_ = 0;
    log_line("[gallery] CG thumbnails (chip5/chip6 *L.png)=" + std::to_string(gallery_entries_.size()));
}

void AdvhdEngine::open_menu(MenuScreen screen) {
    menu_parent_ = (menu_ != MenuScreen::None) ? menu_ : (phase_ == Phase::Story ? MenuScreen::Pause : MenuScreen::None);
    menu_ = screen;
    menu_sel_ = 0;
    config_sel_ = 0;
    slot_sel_ = 0;
    gallery_sel_ = 0;
    gallery_page_ = 0;
    gallery_viewer_ = false;
    save_status_.clear();
    if (screen == MenuScreen::Save || screen == MenuScreen::Load) {
        refresh_slots();
        scan_native_saves();
    } else if (screen == MenuScreen::Gallery) {
        ensure_gallery_entries();
    }
    log_line("[ui] open menu screen=" + std::to_string((int)screen));
}

void AdvhdEngine::menu_back() {
    if (menu_ == MenuScreen::Gallery) {
        if (gallery_viewer_) {
            gallery_viewer_ = false;
            return;
        }
        menu_ = menu_parent_;
        menu_parent_ = MenuScreen::None;
        return;
    }
    if (menu_ == MenuScreen::Config) save_settings();
    if (menu_ == MenuScreen::Pause) {
        menu_ = MenuScreen::None;
        menu_parent_ = MenuScreen::None;
        return;
    }
    MenuScreen p = menu_parent_;
    menu_parent_ = MenuScreen::None;
    if (p == MenuScreen::Gallery) ensure_gallery_entries();
    if (p == MenuScreen::Load || p == MenuScreen::Save) {
        refresh_slots();
        scan_native_saves();
    }
    menu_ = p;
    menu_sel_ = 0;
    save_status_.clear();
}

void AdvhdEngine::adjust_config(int dir) {
    auto wrap = [&](int v, int lo, int hi) {
        int step = dir >= 0 ? 1 : -1;
        v += step;
        if (v > hi) v = lo;
        if (v < lo) v = hi;
        return v;
    };
    switch (config_sel_) {
        case 0: settings_.bgm_vol = wrap(settings_.bgm_vol, 0, 10); break;
        case 1: settings_.se_vol = wrap(settings_.se_vol, 0, 10); break;
        case 2: settings_.voice_vol = wrap(settings_.voice_vol, 0, 10); break;
        case 3: settings_.text_size = wrap(settings_.text_size, 20, 38); break;
        case 4: settings_.auto_play = !settings_.auto_play; auto_text_frames_ = 0; auto_last_msg_ = -1; break;
        case 5: settings_.auto_speed = wrap(settings_.auto_speed, 1, 10); break;
        case 6: {
            Settings keep;
            keep.last_slot = settings_.last_slot;
            settings_ = keep;
            save_status_ = "已恢复默认设置";
            save_settings();
            log_line("[ui] config restored defaults");
            return;
        }
        case 7:
        default:
            menu_back();
            return;
    }
    save_settings();
    char buf[160];
    std::snprintf(buf, sizeof(buf), "[ui] config item=%d bgm=%d se=%d voice=%d text_size=%d auto=%d auto_speed=%d",
                  config_sel_, settings_.bgm_vol, settings_.se_vol, settings_.voice_vol, settings_.text_size,
                  settings_.auto_play ? 1 : 0, settings_.auto_speed);
    log_line(buf);
}

void AdvhdEngine::handle_menu_key(int key) {
    if (key == 1) {
        if (menu_ == MenuScreen::Gallery && gallery_viewer_) {
            gallery_viewer_ = false;
            return;
        }
        menu_back();
        return;
    }
    if (key != 2 && key != 3) return;
    int delta = key == 3 ? 1 : -1;
    auto move = [&](int& sel, int count) {
        if (count <= 0) return;
        sel = ((sel + delta) % count + count) % count;
    };
    switch (menu_) {
        case MenuScreen::Pause: move(menu_sel_, 5); break;
        case MenuScreen::Config: move(config_sel_, 8); break;
        case MenuScreen::Save:
        case MenuScreen::Load: move(slot_sel_, 8 + std::min<int>((int)native_saves_.size(), 4)); break;
        case MenuScreen::Gallery:
            if (!gallery_viewer_ && !gallery_entries_.empty()) {
                move(gallery_sel_, (int)gallery_entries_.size());
                gallery_page_ = gallery_sel_ / 9;
            }
            break;
        default: break;
    }
}

void AdvhdEngine::handle_menu_confirm() {
    switch (menu_) {
        case MenuScreen::Pause:
            if (menu_sel_ == 0) {
                menu_ = MenuScreen::None;
                menu_parent_ = MenuScreen::None;
                log_line("[ui] resume game");
            } else if (menu_sel_ == 1) {
                open_menu(MenuScreen::Save);
            } else if (menu_sel_ == 2) {
                open_menu(MenuScreen::Load);
            } else if (menu_sel_ == 3) {
                open_menu(MenuScreen::Config);
            } else if (menu_sel_ == 4) {
                menu_ = MenuScreen::None;
                menu_parent_ = MenuScreen::None;
                phase_ = Phase::Title;
                title_sel_ = 0;
                wait_ = WaitState{};
                pending_exec_.reset();
                msg_ = MessageState{};
                halted_ = false;
                stack_.clear();
                log_line("[ui] pause -> return to title");
            }
            break;
        case MenuScreen::Config:
            if (config_sel_ == 7) menu_back();
            else if (config_sel_ == 6) adjust_config(+1);
            else adjust_config(+1);
            break;
        case MenuScreen::Save:
            if (slot_sel_ >= 0 && slot_sel_ < 8) {
                debug_save_slot(slot_sel_);
            } else {
                save_status_ = "原生存档为只读，不能写入";
            }
            break;
        case MenuScreen::Load:
            if (slot_sel_ >= 0 && slot_sel_ < 8) {
                debug_load_slot(slot_sel_);
            } else {
                int j = slot_sel_ - 8;
                if (j >= 0 && j < (int)native_saves_.size()) {
                    const NativeSaveInfo& ni = native_saves_[j];
                    char buf[512];
                    std::string scenes;
                    for (const auto& t : ni.ccst.latest_scene_tokens) scenes += (scenes.empty() ? "" : ",") + t;
                    std::snprintf(buf, sizeof(buf),
                                  "[load] native read-only preview file=%s magic=%s blocks=%zu ring_monotonic=%d "
                                  "distinct=%d latest=[%.40s] scenes=[%s]",
                                  ni.file.c_str(), ni.ccst.magic.c_str(), ni.ccst.blocks.size(),
                                  ni.ccst.ring_monotonic ? 1 : 0, ni.ccst.distinct_texts, ni.ccst.latest_text.c_str(),
                                  scenes.c_str());
                    log_line(buf);
                    save_status_ = "原生 " + ui_truncate(ni.file, 24) + " 仅解析预览（只读，不恢复）";
                }
            }
            break;
        case MenuScreen::Gallery:
            if (gallery_entries_.empty()) break;
            if (gallery_viewer_) {
                gallery_viewer_ = false;
            } else if (gallery_sel_ >= 0 && gallery_sel_ < (int)gallery_entries_.size()) {
                gallery_viewer_ = true;
                log_line("[gallery] view " + gallery_entries_[gallery_sel_].name);
            }
            break;
        default:
            break;
    }
}

bool AdvhdEngine::debug_save_slot(int zero_based_slot) {
    if (zero_based_slot < 0 || zero_based_slot >= 8) return false;
    if (phase_ != Phase::Story) {
        save_status_ = "当前不在游戏中，无法保存";
        return false;
    }
    if (!ensure_dir_utf8(save_dir_)) {
        save_status_ = "无法创建存档目录";
        return false;
    }
    std::string path = slot_path(zero_based_slot);
    bool ok = debug_save_state(path);
    if (ok) {
        settings_.last_slot = zero_based_slot;
        save_settings();
    }
    refresh_slots();
    save_status_ = ok ? ("已保存到 No." + std::to_string(zero_based_slot + 1) + " (" + scene_ + ")") : "保存失败";
    return ok;
}

bool AdvhdEngine::debug_load_slot(int zero_based_slot) {
    if (zero_based_slot < 0 || zero_based_slot >= 8) return false;
    std::string path = slot_path(zero_based_slot);
    if (!path_exists_utf8(path)) {
        save_status_ = "No." + std::to_string(zero_based_slot + 1) + " 为空";
        return false;
    }
    bool ok = debug_load_state(path);
    if (ok) {
        settings_.last_slot = zero_based_slot;
        save_settings();
        menu_ = MenuScreen::None;
        menu_parent_ = MenuScreen::None;
        gallery_viewer_ = false;
        save_status_.clear();
        auto_text_frames_ = 0;
        auto_last_msg_ = -1;
        log_line("[ui] loaded VGADV slot No." + std::to_string(zero_based_slot + 1));
    } else {
        save_status_ = "读取失败";
    }
    return ok;
}

bool AdvhdEngine::continue_latest() {
    refresh_slots();
    int pick = settings_.last_slot;
    if (pick < 0 || pick >= 8 || !save_slots_[pick].exists) {
        pick = -1;
        for (int i = 7; i >= 0; --i)
            if (save_slots_[i].exists) { pick = i; break; }
    }
    if (pick < 0) return false;
    return debug_load_slot(pick);
}

std::string AdvhdEngine::ui_state() const {
    const char* scr = "Boot";
    if (menu_ == MenuScreen::Pause) scr = "Pause";
    else if (menu_ == MenuScreen::Config) scr = "Config";
    else if (menu_ == MenuScreen::Save) scr = "Save";
    else if (menu_ == MenuScreen::Load) scr = "Load";
    else if (menu_ == MenuScreen::Gallery) scr = gallery_viewer_ ? "GalleryViewer" : "Gallery";
    else if (phase_ == Phase::Title) scr = "TitleRoot";
    else if (phase_ == Phase::Story) scr = "Story";
    int existing = 0;
    for (const auto& s : save_slots_) if (s.exists) ++existing;
    std::ostringstream os;
    os << "screen=" << scr << " title_sel=" << title_sel_ << " menu_sel=" << menu_sel_ << " config_sel=" << config_sel_
       << " slot_sel=" << slot_sel_ << " bgm=" << settings_.bgm_vol << " se=" << settings_.se_vol
       << " voice=" << settings_.voice_vol << " text_size=" << settings_.text_size
       << " auto_play=" << (settings_.auto_play ? 1 : 0) << " auto_speed=" << settings_.auto_speed
       << " vgadv_slots=" << existing << "/8 native_saves=" << native_saves_.size() << " native_blocks=" << stats_.native_blocks
       << " gallery=" << gallery_entries_.size() << " gallery_page=" << gallery_page_ << " gallery_sel=" << gallery_sel_
       << " castoff(calls=" << stats_.castoff_calls << ",resolved=" << stats_.castoff_resolved
       << ",unresolved=" << stats_.castoff_unresolved << ")"
       << " cfg(encoding=" << (game_cfg_.text.has_encoding ? game_cfg_.text.encoding_name : "auto")
       << ",used=" << g_cfg_encoding_used << ",failed=" << g_cfg_decode_failed << ",font_state=" << stats_.cfg_font_external
       << ",font=" << external_font_path_ << ") save_dir=" << save_dir_;
    if (save_status_.size()) os << " status=[" << save_status_ << "]";
    return os.str();
}

void AdvhdEngine::build_menu_backdrop() {
    menu_bg_built_ = true;
    menu_bg_rgba_.clear();
    SoftSurface s;
    s.reset(stats_.width, stats_.height);
    s.clear(8, 8, 14, 255);
    std::string source = "none";
    bool placed = false;
    // Clean academy/mansion backdrop from Chip3.arc (event background art).
    auto bg = load_image("BG02AM.png");
    if (bg && !bg->bgra.empty() && bg->width == stats_.width && bg->height == stats_.height) {
        s.blit_bgra(*bg, 0, 0, 255);
        placed = true;
        source = "BG02AM.png@Chip3.arc";
    }
    if (!placed) {
        auto pna = load_pna("sys_nms.pna");
        if (pna && pna->ok) {
            for (int i = (int)pna->parts.size() - 1; i >= 0; --i) {
                const PnaPartImage& p = pna->parts[(size_t)i];
                if (!p.ok || p.image.bgra.empty()) continue;
                if (p.w == stats_.width && p.h == stats_.height) {
                    s.blit_bgra(p.image, p.x, p.y, 255);
                    placed = true;
                    source = "sys_nms.pna";
                    break;
                }
            }
        }
    }
    menu_bg_rgba_ = s.rgba;
    log_line("[ui] menu backdrop built from " + source + " placed=" + std::string(placed ? "yes" : "no"));
}

void AdvhdEngine::draw_title_backdrop(SoftSurface& surface) {
    if (!menu_bg_built_) build_menu_backdrop();
    surface.reset(stats_.width, stats_.height);
    if (menu_bg_rgba_.size() == (size_t)stats_.width * stats_.height * 4) surface.rgba = menu_bg_rgba_;
    else surface.clear(8, 8, 14, 255);
    surface.fill_rect(0, 0, stats_.width, stats_.height, 4, 6, 14, 96);
}

void AdvhdEngine::draw_title_screen(SoftSurface& surface) {
    if (legacy_.active) { draw_legacy_title(surface); return; }
    static const char* kZh[6] = {"开始游戏", "继续游戏", "读取存档", "设置", "画廊", "退出"};
    static const char* kJp[6] = {"はじめから", "つづきから", "ロード", "コンフィグ", "ギャラリー", "終了"};
    draw_title_backdrop(surface);
    // Left menu panel over the darkened academy backdrop.
    surface.fill_rect(74, 86, 486, 556, 8, 10, 18, 212);
    ui_border(surface, 74, 86, 486, 556, 206, 176, 102, 210);
    ui_draw_text(surface, glyph_, "噩梦姐妹 ～淫狱的祭品～", 112, 112, 424, 36, 255, 226, 140);
    ui_draw_text(surface, glyph_, "Nightmare×Sisters", 116, 170, 420, 20, 236, 232, 222);
    ui_draw_text(surface, glyph_, "简体中文语言包 · 原生菜单 (Native UI)", 116, 202, 420, 16, 176, 172, 160);
    surface.fill_rect(114, 232, 404, 1, 206, 176, 102, 150);
    for (int i = 0; i < title_items_ && i < 6; ++i) {
        int y = 270 + i * 48;
        bool sel = (i == title_sel_);
        if (sel) {
            surface.fill_rect(98, y - 4, 438, 42, 255, 222, 110, 36);
            surface.fill_rect(98, y - 4, 4, 42, 255, 222, 110, 235);
        }
        const char* label = lang_patch_ ? kZh[i] : kJp[i];
        ui_draw_text(surface, glyph_, label, 150, y, 360, 26, sel ? 255 : 232, sel ? 222 : 232, sel ? 110 : 226, 255);
        if (sel) ui_draw_text(surface, glyph_, "▶", 112, y + 1, 36, 22, 255, 222, 110);
    }
    int nsave = 0;
    for (const auto& s : save_slots_) if (s.exists) ++nsave;
    char info[160];
    std::snprintf(info, sizeof(info), "VGADV 存档 %d/8 · 原生存档预览 %d", nsave, (int)native_saves_.size());
    ui_draw_text(surface, glyph_, info, 114, 598, 420, 16, 168, 168, 160);
    surface.fill_rect(802, 660, 454, 38, 0, 0, 0, 150);
    ui_draw_text(surface, glyph_, "↑↓ 选择    Enter 确认    Esc 退出", 824, 668, 420, 19, 236, 224, 188);
    ui_draw_text(surface, glyph_, "VGEmu · AdvHD", 1050, 22, 200, 16, 206, 196, 170);
}

// Legacy builds (txt/idx external text patch): the original title screen is a
// Lua 5.1 script (Script.arc) with its own art in SysGraphic.arc!sys_title.pna;
// compose that art with our native menu items along the bottom edge.
void AdvhdEngine::draw_legacy_title(SoftSurface& surface) {
    if (!title_base_built_) build_title_base();
    surface.reset(stats_.width, stats_.height);
    if (title_base_rgba_.size() == (size_t)stats_.width * stats_.height * 4) surface.rgba = title_base_rgba_;
    else surface.clear(10, 14, 28, 255);
    static const char* kMenus[6] = {"开始游戏", "继续游戏", "读取存档", "设置", "画廊", "退出"};
    // Soft warm vignette behind the title block and menu bar.
    surface.fill_rect(0, 0, stats_.width, 150, 6, 10, 24, 130);
    surface.fill_rect(48, 56, 640, 96, 8, 12, 26, 170);
    ui_border(surface, 48, 56, 640, 96, 206, 176, 102, 200);
    ui_draw_text(surface, glyph_, "有少女唱响的爱之恋曲", 72, 68, 600, 42, 255, 228, 150);
    surface.fill_rect(72, 116, 590, 1, 206, 176, 102, 180);
    ui_draw_text(surface, glyph_, "简体中文文本补丁 · Moonreel 原生菜单", 74, 122, 580, 16, 214, 208, 190);
    const int bar_y = 640, bar_h = 64;
    surface.fill_rect(0, bar_y, stats_.width, bar_h, 0, 0, 0, 150);
    surface.fill_rect(0, bar_y, stats_.width, 1, 206, 176, 102, 200);
    int count = title_items_ < 6 ? title_items_ : 6;
    int total_w = count * 200;
    int start_x = (stats_.width - total_w) / 2;
    for (int i = 0; i < count; ++i) {
        bool sel = (i == title_sel_);
        int x = start_x + i * 200;
        if (sel) {
            surface.fill_rect(x + 10, bar_y + 12, 180, 40, 255, 222, 110, 40);
            surface.fill_rect(x + 10, bar_y + 51, 180, 3, 255, 222, 110, 235);
        }
        ui_draw_text(surface, glyph_, kMenus[i], x + 30, bar_y + 18, 160, 24, sel ? 255 : 232, sel ? 222 : 232,
                     sel ? 110 : 220, 255);
    }
    int nsave = 0;
    for (const auto& s : save_slots_) if (s.exists) ++nsave;
    char info[240];
    std::snprintf(info, sizeof(info), "存档 %d/8  ·  ↑↓ 选择  Enter 确认", nsave);
    surface.fill_rect(950, 20, 310, 34, 0, 0, 0, 140);
    ui_draw_text(surface, glyph_, info, 962, 27, 292, 18, 236, 226, 190);
}

void AdvhdEngine::draw_menu_backdrop(SoftSurface& surface, double now) {
    if (phase_ == Phase::Story) {
        compose(surface, now);
        last_scene_rgba_ = surface_.rgba;
        draw_message_overlay(surface);
        if (wait_.kind == WaitKind::Select) draw_select_overlay(surface);
    } else {
        draw_title_backdrop(surface);
    }
}

void AdvhdEngine::draw_pause_screen(SoftSurface& surface) {
    static const char* kItems[5] = {"返回游戏", "保存进度", "读取进度", "设置", "返回标题"};
    const int px = 430, py = 130, pw = 420, ph = 440;
    surface.fill_rect(px, py, pw, ph, 10, 12, 20, 232);
    ui_border(surface, px, py, pw, ph, 206, 176, 102, 220);
    ui_draw_text(surface, glyph_, "游戏菜单", px + 148, py + 22, 240, 34, 255, 226, 140);
    surface.fill_rect(px + 40, py + 74, pw - 80, 1, 206, 176, 102, 140);
    for (int i = 0; i < 5; ++i) {
        int y = 230 + i * 52;
        bool sel = (i == menu_sel_);
        if (sel) {
            surface.fill_rect(px + 20, y - 6, pw - 40, 44, 255, 222, 110, 36);
            surface.fill_rect(px + 20, y - 6, 4, 44, 255, 222, 110, 235);
        }
        ui_draw_text(surface, glyph_, kItems[i], px + 74, y, 300, 26, sel ? 255 : 232, sel ? 222 : 232, sel ? 110 : 226);
    }
    ui_draw_text(surface, glyph_, "↑↓ 选择   Enter 确认   Esc 返回游戏", px + 30, py + ph - 40, pw - 60, 17, 200, 196, 180);
}

void AdvhdEngine::draw_config_screen(SoftSurface& surface) {
    static const char* kLabels[8] = {"BGM 音量", "SE 音量", "语音音量", "文字大小", "自动播放", "自动速度", "恢复默认设置", "返回"};
    const int px = 170, py = 80, pw = 940, ph = 580;
    surface.fill_rect(px, py, pw, ph, 10, 12, 20, 232);
    ui_border(surface, px, py, pw, ph, 206, 176, 102, 220);
    ui_draw_text(surface, glyph_, "设置 / CONFIG", px + 40, py + 22, 420, 34, 255, 226, 140);
    ui_draw_text(surface, glyph_, "↑↓ 选择 · Enter 调整 · Esc 返回（设置实时生效并保存到 VGEmu 存档目录）", px + 380, py + 34, 540, 15, 176, 172, 160);
    surface.fill_rect(px + 40, py + 76, pw - 80, 1, 206, 176, 102, 140);
    for (int i = 0; i < 8; ++i) {
        int y = 190 + i * 52;
        bool sel = (i == config_sel_);
        if (sel) {
            surface.fill_rect(px + 40, y - 6, pw - 80, 44, 255, 222, 110, 34);
            surface.fill_rect(px + 40, y - 6, 4, 44, 255, 222, 110, 235);
        }
        ui_draw_text(surface, glyph_, kLabels[i], px + 74, y, 320, 24, sel ? 255 : 232, sel ? 222 : 232, sel ? 110 : 226);
        char vb[64];
        if (i <= 2) {
            int v = i == 0 ? settings_.bgm_vol : i == 1 ? settings_.se_vol : settings_.voice_vol;
            std::snprintf(vb, sizeof(vb), "%d / 10", v);
            ui_draw_text(surface, glyph_, vb, px + 640, y, 120, 24, 240, 236, 220);
            surface.fill_rect(px + 760, y + 10, 170, 14, 52, 54, 66, 255);
            surface.fill_rect(px + 760, y + 10, std::max(0, 170 * v / 10), 14, 255, 204, 102, 255);
        } else if (i == 3) {
            std::snprintf(vb, sizeof(vb), "%d px", settings_.text_size);
            ui_draw_text(surface, glyph_, vb, px + 640, y, 120, 24, 240, 236, 220);
            surface.fill_rect(px + 760, y + 10, 170, 14, 52, 54, 66, 255);
            int wv = std::max(0, std::min(170, 170 * (settings_.text_size - 20) / 18));
            surface.fill_rect(px + 760, y + 10, wv, 14, 255, 204, 102, 255);
        } else if (i == 4) {
            ui_draw_text(surface, glyph_, settings_.auto_play ? "开启" : "关闭", px + 640, y, 120, 24,
                         settings_.auto_play ? 130 : 168, settings_.auto_play ? 230 : 168, settings_.auto_play ? 160 : 168);
        } else if (i == 5) {
            std::snprintf(vb, sizeof(vb), "%d / 10", settings_.auto_speed);
            ui_draw_text(surface, glyph_, vb, px + 640, y, 120, 24, 240, 236, 220);
            surface.fill_rect(px + 760, y + 10, 170, 14, 52, 54, 66, 255);
            surface.fill_rect(px + 760, y + 10, std::max(0, 170 * settings_.auto_speed / 10), 14, 255, 204, 102, 255);
        } else {
            ui_draw_text(surface, glyph_, i == 6 ? (save_status_.empty() ? "按 Enter 重置" : save_status_.c_str()) : "Enter 返回",
                         px + 600, y + 2, 260, 20, 186, 180, 166);
        }
    }
    if (!save_status_.empty()) ui_draw_text(surface, glyph_, save_status_, px + 40, py + ph - 38, pw - 80, 18, 255, 222, 120);
}

void AdvhdEngine::draw_save_screen(SoftSurface& surface) {
    const bool save_mode = (menu_ == MenuScreen::Save);
    const int px = 130, py = 44, pw = 1020, ph = 632;
    surface.fill_rect(px, py, pw, ph, 10, 12, 20, 232);
    ui_border(surface, px, py, pw, ph, 206, 176, 102, 220);
    ui_draw_text(surface, glyph_, save_mode ? "保存进度 / SAVE" : "读取进度 / LOAD", px + 36, py + 16, 420, 32, 255, 226, 140);
    ui_draw_text(surface, glyph_, "VGADV1 自有格式（可存可读） · 原生 NXSC/CCST 存档仅只读解析预览", px + 430, py + 26, 560, 15, 176, 172, 160);
    surface.fill_rect(px + 36, py + 68, pw - 72, 1, 206, 176, 102, 140);
    for (int i = 0; i < 8; ++i) {
        int y = 132 + i * 40;
        bool sel = (i == slot_sel_);
        if (sel) {
            surface.fill_rect(px + 30, y - 2, pw - 60, 36, 255, 222, 110, 34);
            surface.fill_rect(px + 30, y - 2, 4, 36, 255, 222, 110, 235);
        }
        const SaveSlotInfo* sl = i < (int)save_slots_.size() ? &save_slots_[(size_t)i] : nullptr;
        std::string no = "No." + std::to_string(i + 1);
        ui_draw_text(surface, glyph_, no, px + 56, y + 4, 90, 22, sel ? 255 : 240, sel ? 222 : 228, sel ? 110 : 190);
        if (sl && sl->exists) {
            ui_draw_text(surface, glyph_, "已保存", px + 140, y + 6, 80, 18, 120, 228, 150);
            std::string line = sl->scene + "  " + std::to_string(sl->messages) + " 句  " + ui_truncate(sl->text, 26);
            ui_draw_text(surface, glyph_, ui_truncate(line, 44), px + 236, y + 4, 780, 22, 242, 238, 230);
        } else {
            ui_draw_text(surface, glyph_, "—— 空存档槽 ——", px + 236, y + 4, 400, 22, 128, 126, 136);
        }
    }
    int nmax = std::min<int>((int)native_saves_.size(), 4);
    surface.fill_rect(px + 36, 462, pw - 72, 1, 120, 110, 76, 140);
    for (int j = 0; j < nmax; ++j) {
        int i = 8 + j;
        int y = 466 + j * 36;
        bool sel = (i == slot_sel_);
        if (sel) {
            surface.fill_rect(px + 30, y - 2, pw - 60, 34, 160, 200, 255, 30);
            surface.fill_rect(px + 30, y - 2, 4, 34, 160, 200, 255, 220);
        }
        const NativeSaveInfo& ni = native_saves_[(size_t)j];
        char label[64];
        std::snprintf(label, sizeof(label), "[原生只读 No.%d]", j + 1);
        ui_draw_text(surface, glyph_, label, px + 56, y + 5, 150, 19, sel ? 180 : 160, sel ? 224 : 206, 255);
        ui_draw_text(surface, glyph_, ui_truncate(ni.file, 30), px + 216, y + 5, 290, 19, 236, 232, 224);
        char info[128];
        std::snprintf(info, sizeof(info), "%s %zu块 %d条命中区『%s』", ni.ccst.magic.c_str(), ni.ccst.blocks.size(),
                      ni.ccst.distinct_texts, ui_truncate(ni.ccst.latest_text, 10).c_str());
        ui_draw_text(surface, glyph_, info, px + 520, y + 5, 470, 19, 196, 192, 180);
    }
    if (native_saves_.empty()) {
        ui_draw_text(surface, glyph_, "（未发现原生 NXSC/CCST 存档；--native-savedir 可指定只读目录）", px + 56, 476, 760, 17, 132, 130, 138);
    }
    surface.fill_rect(px + 36, 618, pw - 72, 44, 0, 0, 0, 120);
    if (!save_status_.empty())
        ui_draw_text(surface, glyph_, save_status_, px + 52, 628, 560, 20, 255, 222, 120);
    else
        ui_draw_text(surface, glyph_, std::string("↑↓ 选择   Enter ") + (save_mode ? "保存" : "读取") + "   Esc 返回", px + 52, 628, 560, 19, 220, 214, 196);
    ui_draw_text(surface, glyph_, "原生存档：只解析显示，不写入、不恢复", px + 620, 630, 350, 17, 168, 166, 158);
}

void AdvhdEngine::draw_gallery_viewer(SoftSurface& surface) {
    surface.reset(stats_.width, stats_.height);
    surface.clear(0, 0, 0, 255);
    if (gallery_sel_ < 0 || gallery_sel_ >= (int)gallery_entries_.size()) return;
    const GalleryEntry& ge = gallery_entries_[(size_t)gallery_sel_];
    auto img = load_image(ge.name);
    int fw = stats_.width, fh = stats_.height - 46;
    if (img && !img->bgra.empty() && img->width > 0 && img->height > 0) {
        double sc = std::min((double)fw / img->width, (double)fh / img->height);
        int dw = std::max(1, (int)std::lround(img->width * sc));
        int dh = std::max(1, (int)std::lround(img->height * sc));
        surface.blit_bgra_scaled(*img, (fw - dw) / 2, (fh - dh) / 2, dw, dh, 255);
    } else {
        ui_draw_text(surface, glyph_, "图片解码失败: " + ge.name, 80, 320, 1100, 28, 255, 120, 120);
    }
    surface.fill_rect(0, stats_.height - 46, stats_.width, 46, 0, 0, 0, 210);
    char cap[256];
    std::snprintf(cap, sizeof(cap), "%s   (%d / %d)    Enter / Esc 返回画廊", ge.name.c_str(), gallery_sel_ + 1,
                  (int)gallery_entries_.size());
    ui_draw_text(surface, glyph_, cap, 28, stats_.height - 36, 1180, 22, 255, 226, 140);
}

void AdvhdEngine::draw_gallery_screen(SoftSurface& surface) {
    if (!gallery_base_built_) {
        gallery_base_built_ = true;
        gallery_base_rgba_.clear();
        SoftSurface s;
        s.reset(stats_.width, stats_.height);
        s.clear(0, 0, 0, 255);
        auto pna = load_pna("sys_nms.pna");
        if (pna && pna->ok) {
            for (int i = (int)pna->parts.size() - 1; i >= 0; --i) {
                const PnaPartImage& p = pna->parts[(size_t)i];
                if (!p.ok || p.image.bgra.empty()) continue;
                uint8_t op = (uint8_t)std::lround(std::max(0.0, std::min(1.0, p.opacity)) * 255.0);
                s.blit_bgra(p.image, p.x, p.y, op);
            }
        }
        gallery_base_rgba_ = s.rgba;
        log_line("[gallery] native NMS gallery frame composed (sys_nms.pna parts=" +
                 std::to_string(pna ? pna->parts.size() : 0) + ")");
    }
    if (gallery_viewer_) {
        draw_gallery_viewer(surface);
        return;
    }
    surface.reset(stats_.width, stats_.height);
    if (gallery_base_rgba_.size() == (size_t)stats_.width * stats_.height * 4)
        surface.rgba = gallery_base_rgba_;
    else
        surface.clear(10, 10, 14, 255);
    if (gallery_entries_.empty()) {
        ui_draw_text(surface, glyph_, "画廊：未找到 chip5/chip6 的 *L.png CG 资源", 360, 330, 600, 26, 255, 180, 140);
        return;
    }
    int n = (int)gallery_entries_.size();
    if (gallery_sel_ >= n) gallery_sel_ = n - 1;
    if (gallery_sel_ < 0) gallery_sel_ = 0;
    gallery_page_ = gallery_sel_ / 9;
    int pages = (n + 8) / 9;
    for (int cell = 0; cell < 9; ++cell) {
        int idx = gallery_page_ * 9 + cell;
        if (idx >= n) break;
        int r = cell / 3, c = cell % 3;
        int cx = 508 + c * 202, cy = 183 + r * 119;
        const GalleryEntry& ge = gallery_entries_[(size_t)idx];
        auto img = load_image(ge.name);
        if (img && !img->bgra.empty()) {
            surface.blit_bgra_scaled(*img, cx + 1, cy + 1, 190, 107, 255);
        } else {
            surface.fill_rect(cx + 1, cy + 1, 190, 107, 28, 28, 34, 255);
            ui_draw_text(surface, glyph_, ui_truncate(ge.name, 12), cx + 8, cy + 44, 180, 14, 170, 166, 160);
        }
        if (idx == gallery_sel_) {
            uint8_t a = 240;
            surface.fill_rect(cx - 2, cy - 2, 196, 3, 255, 222, 110, a);
            surface.fill_rect(cx - 2, cy + 108, 196, 3, 255, 222, 110, a);
            surface.fill_rect(cx - 2, cy - 2, 3, 113, 255, 222, 110, a);
            surface.fill_rect(cx + 191, cy - 2, 3, 113, 255, 222, 110, a);
        }
        char badge[16];
        std::snprintf(badge, sizeof(badge), "%d", idx + 1);
        surface.fill_rect(cx + 1, cy + 1, 28, 20, 0, 0, 0, 150);
        ui_draw_text(surface, glyph_, badge, cx + 6, cy + 2, 24, 14, 255, 226, 140);
    }
    char cap[320];
    std::snprintf(cap, sizeof(cap), "↑↓ 选择  Enter 放大  Esc 返回   Page %d/%d · %s (%d/%d)", gallery_page_ + 1, pages,
                  gallery_entries_[(size_t)gallery_sel_].name.c_str(), gallery_sel_ + 1, n);
    surface.fill_rect(22, 666, 916, 40, 0, 0, 0, 185);
    ui_draw_text(surface, glyph_, cap, 34, 675, 890, 19, 255, 226, 140);
}

// VGEmu-owned save format "VGADV1": snapshot at a text wait (scene/pc/call stack,
// variables, flags, layer properties, current message). It is NOT the native
// CCST snapshot chain; native menus/saves need the Lua 5.3 host (not implemented).
bool AdvhdEngine::debug_save_state(const std::string& path) {
    if (phase_ != Phase::Story) { log_line("[save] refused: not in story"); return false; }
    std::string out = "VGADV1\n";
    out += "scene " + save_escape(scene_) + "\n";
    out += "pc " + std::to_string(pc_) + "\n";
    out += "stack " + std::to_string(stack_.size()) + "\n";
    for (const auto& fr : stack_) out += "frame " + save_escape(fr.first) + " " + std::to_string(fr.second) + "\n";
    out += "vars " + std::to_string(vars_.size()) + "\n";
    for (const auto& kv : vars_) out += "var " + std::to_string(kv.first) + " " + std::to_string(kv.second) + "\n";
    out += "flags " + std::to_string(flags_.size()) + "\n";
    for (uint16_t f : flags_) out += "flag " + std::to_string(f) + "\n";
    out += "order " + std::to_string(order_.size()) + "\n";
    for (const auto& o : order_) out += "ord " + save_escape(o) + "\n";
    out += "layers " + std::to_string(layers_.size()) + "\n";
    for (const auto& kv : layers_) {
        const Layer& l = kv.second;
        out += "layer " + save_escape(kv.first) + " " + save_escape(l.asset) + " " + std::to_string((int)l.src) + " " +
               std::to_string(l.id);
        for (float v : l.pos) out += " " + std::to_string(v);
        for (float v : l.offset) out += " " + std::to_string(v);
        for (float v : l.rot) out += " " + std::to_string(v);
        for (float v : l.scale) out += " " + std::to_string(v);
        for (float v : l.color) out += " " + std::to_string(v);
        out += " " + std::to_string(l.pna_indexes.size());
        for (int ix : l.pna_indexes) out += " " + std::to_string(ix);
        out += "\n";
    }
    out += "msgopen " + std::to_string(msg_.open ? 1 : 0) + "\n";
    out += "msgid " + std::to_string(msg_.id) + "\n";
    out += "speaker_raw " + save_escape(msg_.speaker_raw) + "\n";
    out += "speaker " + save_escape(msg_.speaker) + "\n";
    out += "msgraw " + save_escape(msg_.raw) + "\n";
    out += "msgtext " + save_escape(msg_.text) + "\n";
    out += "msgs " + std::to_string(msg_.segments.size()) + " " + std::to_string(msg_.seg_index) + "\n";
    for (const auto& sg : msg_.segments) out += "seg " + save_escape(sg) + "\n";
    out += "counters " + std::to_string(messages_shown_) + "\n";
    if (!write_file_utf8(path, out.data(), out.size())) { log_line("[save] write failed " + path); return false; }
    char buf[160];
    std::snprintf(buf, sizeof(buf), "[save] VGADV1 written %s scene=%s pc=%u messages=%d layers=%zu", path.c_str(), scene_.c_str(),
                  (unsigned)pc_, messages_shown_, layers_.size());
    log_line(buf);
    return true;
}

bool AdvhdEngine::debug_load_state(const std::string& path) {
    std::vector<uint8_t> bytes;
    if (!read_file_utf8(path, bytes)) { log_line("[load] cannot read " + path); return false; }
    std::string text((const char*)bytes.data(), bytes.size());
    if (text.rfind("VGADV1", 0) != 0) { log_line("[load] bad magic"); return false; }
    std::vector<std::string> lines;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t nl = text.find('\n', pos);
        std::string ln = text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        if (!ln.empty() && ln.back() == '\r') ln.pop_back();
        if (!ln.empty()) lines.push_back(ln);
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    std::string nscene, nspeaker_raw, nspeaker, nraw, ntext;
    uint32_t npc = 0;
    std::vector<std::pair<std::string, uint32_t>> nstack;
    std::unordered_map<uint16_t, double> nvars;
    std::set<uint16_t> nflags;
    std::vector<std::string> norder, nseg;
    struct NL {
        std::string name, asset;
        int src = 0, id = 0;
        float pos[4] = {0, 0, 0, 0}, offset[4] = {0, 0, 0, 0}, rot[4] = {0, 0, 0, 0}, scale[4] = {1, 1, 1, 0}, color[4] = {1, 1, 1, 1};
        std::vector<int> pna;
    };
    std::vector<NL> nlayers;
    bool nopen = false;
    int nid = -1, nsegidx = 0, ncounters = 0;
    size_t nsegs = 0;
    for (size_t li = 1; li < lines.size(); ++li) {
        const std::string& ln = lines[li];
        size_t sp = ln.find(' ');
        std::string tag = ln.substr(0, sp);
        std::string rest = sp == std::string::npos ? std::string() : ln.substr(sp + 1);
        std::istringstream iss(rest);
        if (tag == "scene") nscene = save_unescape(rest);
        else if (tag == "pc") iss >> npc;
        else if (tag == "frame") { std::string s; uint32_t p = 0; iss >> s >> p; nstack.emplace_back(save_unescape(s), p); }
        else if (tag == "var") { int k = 0; double v = 0; iss >> k >> v; nvars[(uint16_t)k] = v; }
        else if (tag == "flag") { int k = 0; iss >> k; nflags.insert((uint16_t)k); }
        else if (tag == "ord") norder.push_back(save_unescape(rest));
        else if (tag == "layer") {
            NL l;
            std::string n, a; int src = 0, id = 0;
            iss >> n >> a >> src >> id;
            l.name = save_unescape(n); l.asset = save_unescape(a); l.src = src; l.id = id;
            for (float& v : l.pos) iss >> v;
            for (float& v : l.offset) iss >> v;
            for (float& v : l.rot) iss >> v;
            for (float& v : l.scale) iss >> v;
            for (float& v : l.color) iss >> v;
            int pcnt = 0; iss >> pcnt;
            for (int k = 0; k < pcnt; ++k) { int ix = 0; iss >> ix; l.pna.push_back(ix); }
            nlayers.push_back(std::move(l));
        } else if (tag == "msgopen") { int v = 0; iss >> v; nopen = v != 0; }
        else if (tag == "msgid") iss >> nid;
        else if (tag == "speaker_raw") nspeaker_raw = save_unescape(rest);
        else if (tag == "speaker") nspeaker = save_unescape(rest);
        else if (tag == "msgraw") nraw = save_unescape(rest);
        else if (tag == "msgtext") ntext = save_unescape(rest);
        else if (tag == "msgs") { iss >> nsegs >> nsegidx; }
        else if (tag == "seg") nseg.push_back(save_unescape(rest));
        else if (tag == "counters") iss >> ncounters;
    }
    if (nscene.empty()) { log_line("[load] missing scene"); return false; }
    // Commit.
    phase_ = Phase::Story;
    scene_ = nscene;
    pc_ = npc;
    stack_ = std::move(nstack);
    vars_ = std::move(nvars);
    flags_ = std::move(nflags);
    if (!norder.empty()) order_ = std::move(norder);
    layers_.clear();
    tweens_.clear();
    queued_tracks_.clear();
    timers_.clear();
    keys_.clear();
    next_layer_id_ = 1;
    for (auto& l : nlayers) {
        Layer layer;
        layer.id = l.id;
        next_layer_id_ = std::max(next_layer_id_, l.id + 1);
        layer.asset = l.asset;
        std::memcpy(layer.pos, l.pos, sizeof(layer.pos));
        std::memcpy(layer.offset, l.offset, sizeof(layer.offset));
        std::memcpy(layer.rot, l.rot, sizeof(layer.rot));
        std::memcpy(layer.scale, l.scale, sizeof(layer.scale));
        std::memcpy(layer.color, l.color, sizeof(layer.color));
        if (l.src == 1) { layer.src = Layer::ImageSrc; layer.image = load_image(l.asset); }
        else if (l.src == 2) { layer.src = Layer::PnaSrc; layer.pna = load_pna(l.asset); layer.pna_indexes = l.pna; }
        layers_[l.name] = std::move(layer);
    }
    msg_.open = nopen;
    msg_.id = nid;
    msg_.speaker_raw = nspeaker_raw;
    msg_.speaker = nspeaker;
    msg_.raw = nraw;
    msg_.text = ntext;
    msg_.segments = nseg;
    msg_.seg_index = (size_t)nsegidx;
    messages_shown_ = ncounters;
    pending_exec_.reset();
    halted_ = false;
    transition_active_ = false;
    has_prev_ = false;
    wait_ = WaitState{};
    if (msg_.open) { wait_.kind = WaitKind::Text; wait_.click_skip = true; }
    char buf[192];
    std::snprintf(buf, sizeof(buf), "[load] VGADV1 loaded %s scene=%s pc=%u messages=%d layers=%zu", path.c_str(), scene_.c_str(),
                  (unsigned)pc_, messages_shown_, layers_.size());
    log_line(buf);
    return true;
}

bool AdvhdEngine::debug_decode_ptf(std::vector<uint8_t>& font_out, std::string* info) const {
    font_out.clear();
    for (const auto& layer : arc_layers_) {
        if (!layer->patch) continue;
        for (const auto& ae : layer->info.entries) {
            if (!ends_with_ci(ae.name, ".ptf")) continue;
            std::vector<uint8_t> raw;
            if (!read_resource(ae.name, raw)) return false;
            uint32_t decl = 0;
            std::string perr;
            bool ok = advhd_ptf_decode(raw.data(), raw.size(), lng_key_, font_out, &decl, &perr);
            if (info) {
                char buf[256];
                if (ok) {
                    std::string magic((const char*)font_out.data(), 4);
                    std::string family = advhd_sfnt_family_name(font_out.data(), font_out.size());
                    std::snprintf(buf, sizeof(buf), "name=%s raw=%zu decoded=%zu declared=%u magic=%s family=[%s] key=0x%02x",
                                  ae.name.c_str(), raw.size(), font_out.size(), (unsigned)decl, magic.c_str(), family.c_str(),
                                  (unsigned)lng_key_);
                } else {
                    std::snprintf(buf, sizeof(buf), "name=%s raw=%zu decode_failed=%s", ae.name.c_str(), raw.size(), perr.c_str());
                }
                *info = buf;
            }
            return ok;
        }
    }
    if (info) *info = "no .ptf member found in patch layers";
    return false;
}

bool AdvhdEngine::debug_patch_report(std::string& out) const {
    out.clear();
    out += "== ADVHD / WillPlus overlay & patch report ==\n";
    out += "game_root=" + src_.root + "\n";
    out += "lang_patch_active=" + std::string(lang_patch_ ? "yes" : "no") + "\n";
    out += "-- patch manifest (directory scan) --\n";
    for (const auto& l : patch_manifest_) out += "  " + l + "\n";
    out += "-- layer priority --\n";
    for (const auto& layer : arc_layers_) {
        out += "  " + std::string(layer->patch ? "PATCH " : "BASE  ") + layer->rel + " priority=" +
               std::to_string(layer->priority) + " entries=" + std::to_string(layer->info.entries.size()) + "\n";
    }
    out += "-- language pack --\n";
    out += "  NameTable.txt: mapped=" + std::to_string(stats_.name_table_entries) + " applied(0x15 speaker operands)=" +
           std::to_string(stats_.name_table_applied) + "\n";
    out += "  .lng: " + lng_report_ + "\n";
    out += "  .PTF font: " + ptf_info_ + "\n";
    out += "  legacy txt/idx: " + std::string(legacy_.active ? "ACTIVE " : "inactive ") + legacy_report_ + "\n";
    if (legacy_.active) {
        out += "  legacy applied: messages=" + std::to_string(stats_.legacy_applied_messages) +
               " names=" + std::to_string(stats_.legacy_applied_names) +
               " choices=" + std::to_string(stats_.legacy_applied_choices) + "\n";
        for (const auto& lm : legacy_.logical_to_file) {
            const LegacyEntry& en = legacy_.entries[legacy_.file_to_entry.at(lm.second)];
            out += "    " + lm.first + " <- ws2 " + lm.second + " lines=" + std::to_string(en.lines.size()) + "\n";
        }
    }
    out += "-- runtime --\n";
    char buf[512];
    std::snprintf(buf, sizeof(buf),
                  "  ws2_decoded=%d ws2_failed=%d ws2_instructions=%d images(decoded=%d failed=%d) pna_decoded=%d pna_failed=%d "
                  "cg_changes=%d messages=%d transitions=%d\n",
                  stats_.ws2_decoded, stats_.ws2_failed, stats_.ws2_instructions, stats_.images_decoded, stats_.images_failed,
                  stats_.pna_decoded, stats_.pna_failed, stats_.cg_changes, stats_.messages, stats_.transitions);
    out += buf;
    std::snprintf(buf, sizeof(buf),
                  "  lng(xor_key=0x%02x loaded_scenes=%d applied_0x14=%d applied_0x0f=%d) ptf(decoded=%d font_bytes=%d family=[%s])\n",
                  (unsigned)lng_key_, stats_.lng_loaded_scenes, stats_.lng_applied, stats_.lng_applied_choices,
                  stats_.ptf_decoded, stats_.ptf_font_bytes, ptf_family_.c_str());
    out += buf;
    std::snprintf(buf, sizeof(buf), "  audio(bgm=%d se=%d voice=%d decode_fail=%d nonzero_steps=%d peak=%d)\n", stats_.bgm_plays,
                  stats_.se_plays, stats_.voice_plays, stats_.audio_decode_fail, audio_nonzero_steps_, last_audio_peak_);
    out += buf;
    std::snprintf(buf, sizeof(buf),
                  "  castoff(calls=%d resolved=%d unresolved=%d) external_cfg(encoding=%s used=%d failed=%d font_state=%d "
                  "font=[%s])\n",
                  stats_.castoff_calls, stats_.castoff_resolved, stats_.castoff_unresolved,
                  game_cfg_.text.has_encoding ? game_cfg_.text.encoding_name.c_str() : "auto", g_cfg_encoding_used,
                  g_cfg_decode_failed, stats_.cfg_font_external, external_font_path_.c_str());
    out += buf;
    std::snprintf(buf, sizeof(buf), "  native_saves_parsed=%d native_blocks=%d gallery_cgs=%d save_dir=%s native_save_dir=%s\n",
                  stats_.native_saves_parsed, stats_.native_blocks, stats_.gallery_cgs, save_dir_.c_str(),
                  native_save_dir_.c_str());
    out += buf;
    out += "  ui_state: " + ui_state() + "\n";
    out += "-- overlay audit (layers) --\n";
    if (overlay_) {
        int shown = 0;
        for (const auto& la : overlay_->audit()) {
            if (la.entries == 0) continue;
            std::snprintf(buf, sizeof(buf),
                          "  layer=%s prio=%d entries=%llu reads=%llu overrides=%llu overridden=%llu unused=%llu hidden=%llu unavailable=%llu\n",
                          la.name.c_str(), la.priority, (unsigned long long)la.entries, (unsigned long long)la.reads,
                          (unsigned long long)la.overrides, (unsigned long long)la.overridden, (unsigned long long)la.unused,
                          (unsigned long long)la.hidden, (unsigned long long)la.unavailable);
            out += buf;
            ++shown;
        }
        if (!shown) out += "  (no layers)\n";
    }
    return true;
}

REGISTER_ENGINE(AdvhdEngine, "advhd", "WillPlus/AdvHD")

}  // namespace vgemu
