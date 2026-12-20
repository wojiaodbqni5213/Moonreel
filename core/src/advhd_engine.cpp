// VGEmu core — WillPlus / AdvHD engine adapter (read-only, overlay-first).
// Format facts derived from the shipped data files; WS2 V3 operand layouts
// follow the MIT-licensed VNTranslationTools documentation (Copyright (c)
// 2021 arcusmaximus). No third-party code is copied, no executable
// protection is bypassed.
#include "vgemu/advhd_engine.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>

#include "vgemu/fsutil.h"
#include "vgemu/png.h"

namespace vgemu {
namespace {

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
        e.offset = (uint32_t)phys;
        out.entries.push_back(std::move(e));
    }
    {
        AdvhdArcEntry e;
        if (!read_name(e.name)) return fail("advhd arc: unterminated final entry name");
        if (pos != (size_t)base) return fail("advhd arc: final record does not end at the data base");
        e.size = first_size;
        e.offset = (uint32_t)base;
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

struct Ws2Decoder {
    const uint8_t* d = nullptr;
    size_t n = 0, at = 0;
    AdvhdProgram* prog = nullptr;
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
        const char* tpl = advhd_opcode_layout(out.opcode);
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

const char* advhd_opcode_layout(uint8_t opcode) {
    const size_t count = sizeof(kWs2V3) / sizeof(kWs2V3[0]);
    size_t lo = 0, hi = count;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (kWs2V3[mid].op == opcode) return kWs2V3[mid].tpl;
        if (kWs2V3[mid].op < opcode) lo = mid + 1; else hi = mid;
    }
    return nullptr;
}

bool advhd_ws2_decode(const uint8_t* raw, size_t size, AdvhdProgram& out, std::string* err) {
    out = AdvhdProgram{};
    if (!raw || size < 17) {
        out.error = "WS2 script too small";
        if (err) *err = out.error;
        return false;
    }
    advhd_ror2(raw, size, out.code);
    const uint8_t* d = out.code.data();
    size_t n = out.code.size();
    out.trailer = rd32(d + n - 8);
    Ws2Decoder dec;
    dec.d = d; dec.n = n; dec.prog = &out;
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
    out.ok = true;
    if (err) err->clear();
    return true;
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
    if (!raw || size < 8) { out.error = "lng too small"; if (err) *err = out.error; return false; }
    std::vector<uint8_t> d;
    advhd_ror2(raw, size, d);
    out.header = rd32(d.data());
    size_t off = 4;
    // Leading table: one 16-bit word per message (values observed < 0x300).
    while (off + 2 <= d.size()) {
        uint16_t v = rd16(d.data() + off);
        if (v >= 0x300) break;
        out.keys.push_back(v);
        off += 2;
    }
    out.payload_offset = off;
    // Remaining bytes are 16-bit text codes. Each message ends with the
    // fixed token sequence that corresponds to "%K%P" + terminator.
    static const uint16_t kEnd[] = {0x3970, 0x39eb, 0x3970, 0x392d, 0x3939};
    std::vector<uint16_t> units;
    for (size_t p = off; p + 1 < d.size(); p += 2) units.push_back(rd16(d.data() + p));
    out.code_units = units.size();
    std::vector<uint16_t> cur;
    for (size_t i = 0; i < units.size(); ++i) {
        cur.push_back(units[i]);
        if (cur.size() >= 5 && std::equal(kEnd, kEnd + 5, cur.end() - 5)) {
            cur.resize(cur.size() - 5);
            out.messages.push_back(std::move(cur));
            cur.clear();
        }
    }
    if (!cur.empty()) out.messages.push_back(std::move(cur));
    out.ok = true;
    if (err) err->clear();
    return true;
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
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); if (err) *err = "seek failed"; return false; }
    long sz = ftell(f);
    if (sz < 16) { fclose(f); if (err) *err = "too small"; return false; }
    file_size = (uint64_t)sz;
    if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); if (err) *err = "seek failed"; return false; }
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
    const bool has_exe = src.file_size("AdvHD.exe", sz) || src.file_size("AdvHD.exe.org", sz);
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

bool AdvhdEngine::start(const GameSource& src, std::string* err) {
    src_ = src;
    err_.clear();
    log_.clear();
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
    log_line("[start] arcs=" + std::to_string(stats_.arcs) + " patch_arcs=" + std::to_string(stats_.patch_arcs) +
             " entries=" + std::to_string(stats_.arc_entries) + " patch_entries=" + std::to_string(stats_.patch_entries) +
             " order=" + std::to_string(order_.size()));
    log_line("[start] lang_patch=" + std::string(lang_patch_ ? "yes" : "no") + " name_table=" +
             std::to_string(stats_.name_table_entries) + " lng=" + lng_report_ + " ptf=" + ptf_info_);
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
                if (fseek(f, (long)e.offset, SEEK_SET) != 0) { fclose(f); return false; }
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
    lng_report_ = "files=0 parsed=0 messages=0 ws2_texts=0 match=0 code_units=0";
    ptf_info_ = "absent";
    if (!lang_patch_) return;
    int files = 0, parsed = 0, messages = 0, ws2_texts = 0, mismatch = 0, code_units = 0, ws2_ok = 0;
    std::string first_lng_sample;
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
            if (!advhd_lng_parse(raw.data(), raw.size(), lng, &lerr)) { mismatch++; continue; }
            ++parsed;
            messages += (int)lng.messages.size();
            code_units += (int)lng.code_units;
            // Compare against the original WS2 script it localises.
            std::string base = ae.name.substr(0, ae.name.size() - 4);
            auto prog = program_for(base);
            if (prog && prog->ok) {
                ++ws2_ok;
                int texts = 0;
                for (const auto& ins : prog->ins) if (ins.opcode == 0x14) ++texts;
                ws2_texts += texts;
                if (prog->trailer != lng.header || texts != (int)lng.messages.size()) ++mismatch;
                if (first_lng_sample.empty()) {
                    char buf[192];
                    std::snprintf(buf, sizeof(buf), "first=%s header=0x%x ws2_trailer=0x%x keys=%zu messages=%zu ws2_texts=%d",
                                  ae.name.c_str(), (unsigned)lng.header, (unsigned)prog->trailer, lng.keys.size(),
                                  lng.messages.size(), texts);
                    first_lng_sample = buf;
                }
            }
        }
        for (const auto& ae : layer->info.entries) {
            if (ends_with_ci(ae.name, ".ptf")) {
                std::vector<uint8_t> raw;
                OverlayReadProvenance prov;
                if (read_resource(ae.name, raw, &prov)) {
                    stats_.ptf_bytes = (int)raw.size();
                    char buf[256];
                    std::snprintf(buf, sizeof(buf), "%s bytes=%zu magic=%02x%02x%02x%02x layer=%s (obfuscated TrueType, not decoded; platform glyph raster used)",
                                  ae.name.c_str(), raw.size(), raw.size() > 0 ? raw[0] : 0, raw.size() > 1 ? raw[1] : 0,
                                  raw.size() > 2 ? raw[2] : 0, raw.size() > 3 ? raw[3] : 0, prov.layer.c_str());
                    ptf_info_ = buf;
                    patch_manifest_.push_back("patch-font " + prov.layer + "!" + ae.name + " bytes=" + std::to_string(raw.size()));
                }
            }
        }
    }
    stats_.lng_files = files;
    stats_.lng_parsed = parsed;
    stats_.lng_messages_total = messages;
    char buf[320];
    std::snprintf(buf, sizeof(buf), "files=%d parsed=%d messages=%d ws2_texts=%d ws2_ok=%d mismatch=%d code_units=%d %s",
                  files, parsed, messages, ws2_texts, ws2_ok, mismatch, code_units, first_lng_sample.c_str());
    lng_report_ = buf;
    log_line("[patch] lng: " + lng_report_);
    log_line("[patch] ptf: " + ptf_info_);
    if (files > 0) {
        patch_manifest_.push_back("patch-lng files=" + std::to_string(files) + " parsed=" + std::to_string(parsed) +
                                  " messages=" + std::to_string(messages) + " ws2_texts=" + std::to_string(ws2_texts) +
                                  " mismatch=" + std::to_string(mismatch) + " code_units=" + std::to_string(code_units));
    }
}

std::shared_ptr<AdvhdProgram> AdvhdEngine::program_for(const std::string& scene) {
    std::string key = upper_ascii(scene);
    auto it = programs_.find(key);
    if (it != programs_.end()) return it->second.program;
    auto prog = std::make_shared<AdvhdProgram>();
    std::string path = key + ".ws2";
    std::vector<uint8_t> raw;
    OverlayReadProvenance prov;
    std::string perr;
    if (!read_resource(path, raw, &prov)) {
        prog->error = "resource not found: " + path;
        stats_.ws2_failed++;
        log_line("[ws2] missing " + path);
    } else if (!advhd_ws2_decode(raw.data(), raw.size(), *prog, &perr)) {
        stats_.ws2_failed++;
        log_line("[ws2] FAIL " + path + ": " + prog->error);
    } else {
        stats_.ws2_decoded++;
        stats_.ws2_instructions += (int)prog->ins.size();
        char buf[256];
        std::snprintf(buf, sizeof(buf), "[ws2] decoded %s ins=%zu trailer=0x%x layer=%s", path.c_str(), prog->ins.size(),
                      (unsigned)prog->trailer, prov.layer.c_str());
        log_line(buf);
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
            double cur = (op & 0x80) ? var(idx) : (flag(idx) ? 1.0 : 0.0);
            if (!compare_values(op & 0x7f, cur, val)) {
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
            if (stack_.size() >= 64) { log_line("[vm] call depth exceeded"); halted_ = true; break; }
            stack_.push_back({scene_, ins.next});
            scene_ = upper_ascii(S(0));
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
            for (const auto& c : ins.choices) {
                ChoiceItem item;
                item.id = c.ops.size() > 0 ? (int16_t)c.ops[0].num() : 0;
                item.text = c.ops.size() > 1 ? clean_message_text(advhd_cp932_to_utf8(c.ops[1].s)) : std::string();
                int kind = c.ops.size() > 2 ? (int)c.ops[2].num() : 0;
                int16_t fidx = c.ops.size() > 3 ? (int16_t)c.ops[3].num() : -1;
                item.enabled = kind == 0 && flag(fidx);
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
            break;
        }
        case 0x11: {
            std::string name = S(0);
            timers_[name] = now + std::max(0.0, F(2)) * 1000.0;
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
            show_message(id, o.size() > 2 ? o[2].s : std::string());
            wait_.kind = WaitKind::Text;
            wait_.deadline = 0;
            wait_.click_skip = true;
            break;
        }
        case 0x15:
            if (!o.empty()) show_speaker(o[0].s);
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

void AdvhdEngine::show_message(int32_t id, const std::string& raw_cp932) {
    std::string raw_utf8 = advhd_cp932_to_utf8(raw_cp932);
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

void AdvhdEngine::handle_confirm() {
    if (phase_ == Phase::Title) {
        if (title_sel_ == 0) {
            start_story("S0_01");
        } else if (title_sel_ == title_items_ - 1) {
            exited_ = true;
            log_line("[flow] title EXIT -> quit");
        } else {
            log_line("[flow] title item " + std::to_string(title_sel_) + " not implemented");
        }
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
    if (key == 1) {
        if (phase_ == Phase::Title) {
            exited_ = true;
        } else if (phase_ == Phase::Story) {
            log_line("[flow] ESC -> title");
            phase_ = Phase::Title;
            title_sel_ = 0;
            wait_ = WaitState{};
            pending_exec_.reset();
            msg_ = MessageState{};
            halted_ = false;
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
    if (phase_ == Phase::Title) {
        if (x >= 140 && x <= 560 && y >= 300 && y < 300 + 28 * title_items_) {
            int sel = (y - 300) / 28;
            if (sel >= 0 && sel < title_items_) title_sel_ = sel;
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
        float g = (float)t.gain;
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
    // Real dialog frame from SysGraphic.arc (PNAP canvas 1280x190), bottom-aligned.
    auto pna = load_pna("Sys_Dialog.pna");
    const int base_y = stats_.height - 190;
    if (pna && pna->ok) {
        for (int i = (int)pna->parts.size() - 1; i >= 0; --i) {
            const PnaPartImage& p = pna->parts[(size_t)i];
            if (!p.ok || p.image.bgra.empty()) continue;
            uint8_t op = (uint8_t)std::lround(std::max(0.0, std::min(1.0, p.opacity)) * 255.0);
            surface.blit_bgra(p.image, p.x, base_y + p.y, op);
        }
    }
    if (!glyph_) return;
    if (!msg_.speaker.empty()) {
        SoftTextStyle ns;
        ns.size = 26;
        ns.r = 255; ns.g = 226; ns.b = 130; ns.a = 255;
        ns.line_height = 32;
        ns.shadow = true;
        soft_draw_text(surface, glyph_, msg_.speaker, 178, base_y + 16, 420, ns, 1);
    }
    if (!msg_.text.empty()) {
        SoftTextStyle ts;
        ts.size = 27;
        ts.r = 255; ts.g = 255; ts.b = 255; ts.a = 255;
        ts.line_height = 36;
        ts.shadow = true;
        soft_draw_text(surface, glyph_, msg_.text, 178, base_y + 62, 930, ts, 4);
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
    // Real title UI composition from SysGraphic.arc!sys_nms.pna (1280x720 PNAP).
    auto pna = load_pna("sys_nms.pna");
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
    title_base_rgba_ = s.rgba;
    log_line("[title] base built from sys_nms.pna decoded_parts=" + std::to_string(pna ? pna->parts.size() : 0));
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
    bool clicked = confirm_press_;
    confirm_press_ = false;
    if (auto_click_frames_ > 0 && frame_no_ % auto_click_frames_ == 0) clicked = true;
    if (clicked) handle_confirm();
    if (exited_) {
        frame = Frame{};
        return false;
    }
    const double now = now_ms_;
    if (phase_ == Phase::MainMenu || phase_ == Phase::Story) step_vm(now);
    if (transition_active_ && now >= transition_start_ + transition_duration_) {
        transition_active_ = false;
        has_prev_ = false;
    }
    if (phase_ == Phase::Title) {
        if (!title_base_built_) build_title_base();
        surface_.reset(stats_.width, stats_.height);
        if (!title_base_rgba_.empty() && title_base_rgba_.size() == (size_t)stats_.width * stats_.height * 4)
            surface_.rgba = title_base_rgba_;
        else
            surface_.clear(0, 0, 0, 255);
        draw_title_overlay(surface_);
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
    out += "-- runtime --\n";
    char buf[512];
    std::snprintf(buf, sizeof(buf),
                  "  ws2_decoded=%d ws2_failed=%d ws2_instructions=%d images(decoded=%d failed=%d) pna_decoded=%d pna_failed=%d "
                  "cg_changes=%d messages=%d transitions=%d\n",
                  stats_.ws2_decoded, stats_.ws2_failed, stats_.ws2_instructions, stats_.images_decoded, stats_.images_failed,
                  stats_.pna_decoded, stats_.pna_failed, stats_.cg_changes, stats_.messages, stats_.transitions);
    out += buf;
    std::snprintf(buf, sizeof(buf), "  audio(bgm=%d se=%d voice=%d decode_fail=%d nonzero_steps=%d peak=%d)\n", stats_.bgm_plays,
                  stats_.se_plays, stats_.voice_plays, stats_.audio_decode_fail, audio_nonzero_steps_, last_audio_peak_);
    out += buf;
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
