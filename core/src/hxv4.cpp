// VGEmu core — Hxv4 / CxdecV2 解密实现（XChaCha20-Poly1305 + DRIP VM + FilterState + TJS Variant）
// 参考：Echo-cute/Hxv4-FromScratch plugin/ArcHxv4.cs；hktkqj/cxdec-hxv4-static-analysis docs/core/hxv4/*.md
#include "vgemu/hxv4.h"

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <memory>

#include "vgemu/fsutil.h"

#ifndef MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#endif
#include "../third_party/miniz.h"

namespace vgemu {

namespace {

inline uint32_t rd32le(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}
inline uint64_t rd64le(const uint8_t* p) {
    uint64_t v;
    std::memcpy(&v, p, 8);
    return v;
}
inline void wr32le(uint8_t* p, uint32_t v) { std::memcpy(p, &v, 4); }
inline void wr64le(uint8_t* p, uint64_t v) { std::memcpy(p, &v, 8); }
inline uint32_t rd32be(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
inline uint64_t rd64be(const uint8_t* p) {
    return ((uint64_t)rd32be(p) << 32) | (uint64_t)rd32be(p + 4);
}

// ---------------- XChaCha20 / Poly1305 ----------------

inline uint32_t rotl32(uint32_t v, int c) { return (v << c) | (v >> (32 - c)); }

inline void chacha_qr(uint32_t* s, int a, int b, int c, int d) {
    s[a] += s[b];
    s[d] = rotl32(s[d] ^ s[a], 16);
    s[c] += s[d];
    s[b] = rotl32(s[b] ^ s[c], 12);
    s[a] += s[b];
    s[d] = rotl32(s[d] ^ s[a], 8);
    s[c] += s[d];
    s[b] = rotl32(s[b] ^ s[c], 7);
}

void chacha_block(const uint8_t key[32], uint32_t counter, const uint8_t nonce12[12], uint8_t dst[64]) {
    uint32_t st[16];
    st[0] = 0x61707865u;
    st[1] = 0x3320646eu;
    st[2] = 0x79622d32u;
    st[3] = 0x6b206574u;
    for (int i = 0; i < 8; ++i) st[4 + i] = rd32le(key + i * 4);
    st[12] = counter;
    for (int i = 0; i < 3; ++i) st[13 + i] = rd32le(nonce12 + i * 4);
    uint32_t w[16];
    std::memcpy(w, st, sizeof(w));
    for (int i = 0; i < 10; ++i) {
        chacha_qr(w, 0, 4, 8, 12);
        chacha_qr(w, 1, 5, 9, 13);
        chacha_qr(w, 2, 6, 10, 14);
        chacha_qr(w, 3, 7, 11, 15);
        chacha_qr(w, 0, 5, 10, 15);
        chacha_qr(w, 1, 6, 11, 12);
        chacha_qr(w, 2, 7, 8, 13);
        chacha_qr(w, 3, 4, 9, 14);
    }
    for (int i = 0; i < 16; ++i) wr32le(dst + i * 4, w[i] + st[i]);
}

void hchacha20(const uint8_t key[32], const uint8_t nonce16[16], uint8_t out[32]) {
    uint32_t st[16];
    st[0] = 0x61707865u;
    st[1] = 0x3320646eu;
    st[2] = 0x79622d32u;
    st[3] = 0x6b206574u;
    for (int i = 0; i < 8; ++i) st[4 + i] = rd32le(key + i * 4);
    for (int i = 0; i < 4; ++i) st[12 + i] = rd32le(nonce16 + i * 4);
    for (int i = 0; i < 10; ++i) {
        chacha_qr(st, 0, 4, 8, 12);
        chacha_qr(st, 1, 5, 9, 13);
        chacha_qr(st, 2, 6, 10, 14);
        chacha_qr(st, 3, 7, 11, 15);
        chacha_qr(st, 0, 5, 10, 15);
        chacha_qr(st, 1, 6, 11, 12);
        chacha_qr(st, 2, 7, 8, 13);
        chacha_qr(st, 3, 4, 9, 14);
    }
    static const int idx[8] = {0, 1, 2, 3, 12, 13, 14, 15};
    for (int i = 0; i < 8; ++i) wr32le(out + i * 4, st[idx[i]]);
}

void poly1305_tag(const uint8_t key[32], const uint8_t* data, size_t len, uint8_t out[16]) {
    const uint64_t M26 = 0x3FFFFFFULL;
    uint64_t r0 = rd32le(key + 0) & M26;
    uint64_t r1 = (rd32le(key + 3) >> 2) & 0x3FFFF03ULL;
    uint64_t r2 = (rd32le(key + 6) >> 4) & 0x3FFC0FFULL;
    uint64_t r3 = (rd32le(key + 9) >> 6) & 0x3F03FFFULL;
    uint64_t r4 = (rd32le(key + 12) >> 8) & 0x00FFFFFULL;
    uint64_t s1 = r1 * 5, s2 = r2 * 5, s3 = r3 * 5, s4 = r4 * 5;
    uint64_t h0 = 0, h1 = 0, h2 = 0, h3 = 0, h4 = 0;
    uint8_t buf[16];
    size_t pos = 0;
    while (pos < len) {
        size_t n = len - pos < 16 ? (len - pos) : 16;
        std::memset(buf, 0, 16);
        std::memcpy(buf, data + pos, n);
        if (n < 16) buf[n] = 1;
        pos += n;
        uint64_t t0 = rd32le(buf + 0) & M26;
        uint64_t t1 = (rd32le(buf + 3) >> 2) & M26;
        uint64_t t2 = (rd32le(buf + 6) >> 4) & M26;
        uint64_t t3 = (rd32le(buf + 9) >> 6) & M26;
        uint64_t t4 = (rd32le(buf + 12) >> 8) & M26;
        if (n == 16) t4 |= 1ULL << 24;
        h0 += t0;
        h1 += t1;
        h2 += t2;
        h3 += t3;
        h4 += t4;
        uint64_t d0 = h0 * r0 + h1 * s4 + h2 * s3 + h3 * s2 + h4 * s1;
        uint64_t d1 = h0 * r1 + h1 * r0 + h2 * s4 + h3 * s3 + h4 * s2;
        uint64_t d2 = h0 * r2 + h1 * r1 + h2 * r0 + h3 * s4 + h4 * s3;
        uint64_t d3 = h0 * r3 + h1 * r2 + h2 * r1 + h3 * r0 + h4 * s4;
        uint64_t d4 = h0 * r4 + h1 * r3 + h2 * r2 + h3 * r1 + h4 * r0;
        uint64_t c = d0 >> 26;
        h0 = d0 & M26;
        d1 += c;
        c = d1 >> 26;
        h1 = d1 & M26;
        d2 += c;
        c = d2 >> 26;
        h2 = d2 & M26;
        d3 += c;
        c = d3 >> 26;
        h3 = d3 & M26;
        d4 += c;
        c = d4 >> 26;
        h4 = d4 & M26;
        h0 += c * 5;
        c = h0 >> 26;
        h0 &= M26;
        h1 += c;
    }
    uint64_t cc = h1 >> 26;
    h1 &= M26;
    h2 += cc;
    cc = h2 >> 26;
    h2 &= M26;
    h3 += cc;
    cc = h3 >> 26;
    h3 &= M26;
    h4 += cc;
    cc = h4 >> 26;
    h4 &= M26;
    h0 += cc * 5;
    cc = h0 >> 26;
    h0 &= M26;
    h1 += cc;

    uint64_t g0 = h0 + 5;
    cc = g0 >> 26;
    g0 &= M26;
    uint64_t g1 = h1 + cc;
    cc = g1 >> 26;
    g1 &= M26;
    uint64_t g2 = h2 + cc;
    cc = g2 >> 26;
    g2 &= M26;
    uint64_t g3 = h3 + cc;
    cc = g3 >> 26;
    g3 &= M26;
    uint64_t g4 = h4 + cc - (1ULL << 26);
    if ((g4 & 0x8000000000000000ULL) == 0) {
        h0 = g0;
        h1 = g1;
        h2 = g2;
        h3 = g3;
        h4 = g4;
    }
    uint64_t f0 = (h0 | (h1 << 26)) & 0xFFFFFFFFULL;
    uint64_t f1 = ((h1 >> 6) | (h2 << 20)) & 0xFFFFFFFFULL;
    uint64_t f2 = ((h2 >> 12) | (h3 << 14)) & 0xFFFFFFFFULL;
    uint64_t f3 = ((h3 >> 18) | (h4 << 8)) & 0xFFFFFFFFULL;
    uint64_t a0 = f0 + rd32le(key + 16);
    f1 += a0 >> 32;
    a0 &= 0xFFFFFFFFULL;
    uint64_t a1 = f1 + rd32le(key + 20);
    f2 += a1 >> 32;
    a1 &= 0xFFFFFFFFULL;
    uint64_t a2 = f2 + rd32le(key + 24);
    f3 += a2 >> 32;
    a2 &= 0xFFFFFFFFULL;
    uint64_t a3 = (f3 + rd32le(key + 28)) & 0xFFFFFFFFULL;
    wr32le(out + 0, (uint32_t)a0);
    wr32le(out + 4, (uint32_t)a1);
    wr32le(out + 8, (uint32_t)a2);
    wr32le(out + 12, (uint32_t)a3);
}

// ---------------- 最小 JSON 解析（drip_program.json） ----------------

struct JsonVal {
    enum Type { Null, Bool, Num, Str, Arr, Obj } type = Null;
    bool b = false;
    double num = 0;
    long long inum = 0;
    bool is_int = false;
    std::string str;
    std::vector<JsonVal> arr;
    std::vector<std::pair<std::string, JsonVal>> obj;

    const JsonVal* find(const char* key) const {
        if (type != Obj) return nullptr;
        for (const auto& kv : obj)
            if (kv.first == key) return &kv.second;
        return nullptr;
    }
};

struct JsonParser {
    const char* s;
    size_t n, p = 0;
    bool ok = true;

    void ws() {
        while (p < n && (s[p] == ' ' || s[p] == '\t' || s[p] == '\r' || s[p] == '\n')) ++p;
    }
    bool literal(const char* lit) {
        size_t l = std::strlen(lit);
        if (p + l > n || std::memcmp(s + p, lit, l) != 0) return false;
        p += l;
        return true;
    }
    std::string parse_string() {
        std::string out;
        if (p >= n || s[p] != '"') {
            ok = false;
            return out;
        }
        ++p;
        while (p < n && s[p] != '"') {
            char c = s[p++];
            if (c == '\\' && p < n) {
                char e = s[p++];
                switch (e) {
                    case 'n': out.push_back('\n'); break;
                    case 't': out.push_back('\t'); break;
                    case 'r': out.push_back('\r'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'u': {
                        if (p + 4 <= n) {
                            uint32_t cp = 0;
                            for (int i = 0; i < 4; ++i) {
                                char h = s[p + i];
                                cp <<= 4;
                                if (h >= '0' && h <= '9') cp |= (uint32_t)(h - '0');
                                else if (h >= 'a' && h <= 'f') cp |= (uint32_t)(h - 'a' + 10);
                                else if (h >= 'A' && h <= 'F') cp |= (uint32_t)(h - 'A' + 10);
                            }
                            p += 4;
                            if (cp < 0x80) out.push_back((char)cp);
                            else if (cp < 0x800) {
                                out.push_back((char)(0xC0 | (cp >> 6)));
                                out.push_back((char)(0x80 | (cp & 0x3F)));
                            } else {
                                out.push_back((char)(0xE0 | (cp >> 12)));
                                out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                                out.push_back((char)(0x80 | (cp & 0x3F)));
                            }
                        }
                        break;
                    }
                    default: out.push_back(e); break;
                }
            } else {
                out.push_back(c);
            }
        }
        if (p < n) ++p;
        return out;
    }
    JsonVal parse_value(int depth) {
        JsonVal v;
        if (depth > 64) {
            ok = false;
            return v;
        }
        ws();
        if (p >= n) {
            ok = false;
            return v;
        }
        char c = s[p];
        if (c == '{') {
            ++p;
            v.type = JsonVal::Obj;
            ws();
            if (p < n && s[p] == '}') {
                ++p;
                return v;
            }
            while (ok && p < n) {
                ws();
                std::string k = parse_string();
                ws();
                if (p >= n || s[p] != ':') {
                    ok = false;
                    break;
                }
                ++p;
                JsonVal val = parse_value(depth + 1);
                v.obj.emplace_back(std::move(k), std::move(val));
                ws();
                if (p < n && s[p] == ',') {
                    ++p;
                    continue;
                }
                if (p < n && s[p] == '}') {
                    ++p;
                    break;
                }
                ok = false;
                break;
            }
            return v;
        }
        if (c == '[') {
            ++p;
            v.type = JsonVal::Arr;
            ws();
            if (p < n && s[p] == ']') {
                ++p;
                return v;
            }
            while (ok && p < n) {
                v.arr.push_back(parse_value(depth + 1));
                ws();
                if (p < n && s[p] == ',') {
                    ++p;
                    continue;
                }
                if (p < n && s[p] == ']') {
                    ++p;
                    break;
                }
                ok = false;
                break;
            }
            return v;
        }
        if (c == '"') {
            v.type = JsonVal::Str;
            v.str = parse_string();
            return v;
        }
        if (c == 't' && literal("true")) {
            v.type = JsonVal::Bool;
            v.b = true;
            return v;
        }
        if (c == 'f' && literal("false")) {
            v.type = JsonVal::Bool;
            return v;
        }
        if (c == 'n' && literal("null")) {
            v.type = JsonVal::Null;
            return v;
        }
        // 数字
        {
            size_t start = p;
            if (p < n && (s[p] == '-' || s[p] == '+')) ++p;
            bool is_float = false;
            while (p < n && ((s[p] >= '0' && s[p] <= '9') || s[p] == '.' || s[p] == 'e' || s[p] == 'E' ||
                             s[p] == '-' || s[p] == '+')) {
                if (s[p] == '.' || s[p] == 'e' || s[p] == 'E') is_float = true;
                ++p;
            }
            if (p == start) {
                ok = false;
                return v;
            }
            std::string tok(s + start, p - start);
            v.type = JsonVal::Num;
            v.num = std::strtod(tok.c_str(), nullptr);
            if (!is_float) {
                v.is_int = true;
                v.inum = std::strtoll(tok.c_str(), nullptr, 10);
            }
            return v;
        }
    }
};

uint32_t json_u32(const JsonVal& v) {
    if (v.type == JsonVal::Arr && !v.arr.empty()) return json_u32(v.arr[0]);
    return (uint32_t)(v.inum & 0xFFFFFFFFLL);
}

bool parse_hex(const std::string& s, std::vector<uint8_t>& out, size_t want) {
    if (s.size() != want * 2) return false;
    out.assign(want, 0);
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < want; ++i) {
        int hi = nib(s[i * 2]), lo = nib(s[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}
std::string json_hex(const JsonVal& v) {
    if (v.type == JsonVal::Arr && !v.arr.empty()) return json_hex(v.arr[0]);
    return v.type == JsonVal::Str ? v.str : std::string();
}

// ---------------- TJS binary Variant（大端，Hxv4 映射表） ----------------

struct TjsValue {
    int tag = 0;  // 0/1 null, 2 string, 3 bytes, 4 int64, 5 double, -127 array, -63 dict
    std::string str;
    std::vector<uint8_t> bytes;
    int64_t i = 0;
    double d = 0;
    std::vector<TjsValue> arr;
    std::vector<std::pair<std::string, TjsValue>> dict;
};

struct TjsReader {
    const uint8_t* d;
    size_t n, p = 0;
    bool ok = true;

    bool need(size_t k) {
        if (p + k > n) {
            ok = false;
            return false;
        }
        return true;
    }
    int8_t i8() {
        if (!need(1)) return 0;
        return (int8_t)d[p++];
    }
    int32_t i32() {
        if (!need(4)) return 0;
        int32_t v = (int32_t)rd32be(d + p);
        p += 4;
        return v;
    }
    int64_t i64() {
        if (!need(8)) return 0;
        int64_t v = (int64_t)rd64be(d + p);
        p += 8;
        return v;
    }
    double f64() {
        if (!need(8)) return 0;
        uint64_t bits = rd64be(d + p);
        p += 8;
        double v;
        std::memcpy(&v, &bits, 8);
        return v;
    }
    std::string str16() {
        int32_t chars = i32();
        if (chars < 0 || !need((size_t)chars * 2)) {
            ok = false;
            return {};
        }
        std::string out;
        out.reserve((size_t)chars);
        const uint8_t* q = d + p;
        for (int32_t i = 0; i < chars; ++i) {
            uint32_t cp = ((uint32_t)q[i * 2] << 8) | (uint32_t)q[i * 2 + 1];  // 大端 UTF-16
            if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < chars) {
                uint32_t lo = ((uint32_t)q[(i + 1) * 2] << 8) | (uint32_t)q[(i + 1) * 2 + 1];
                if (lo >= 0xDC00 && lo < 0xE000) {
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    ++i;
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
        p += (size_t)chars * 2;
        return out;
    }
    TjsValue value(int depth) {
        TjsValue v;
        if (depth > 64) {
            ok = false;
            return v;
        }
        int tag = i8();
        if (!ok) return v;
        v.tag = tag;
        switch (tag) {
            case 0:
            case 1: break;
            case 2: v.str = str16(); break;
            case 3: {
                int32_t k = i32();
                if (k < 0 || !need((size_t)k)) {
                    ok = false;
                    break;
                }
                v.bytes.assign(d + p, d + p + k);
                p += (size_t)k;
                break;
            }
            case 4: v.i = i64(); break;
            case 5: v.d = f64(); break;
            case -127: {
                int32_t cnt = i32();
                if (cnt < 0) {
                    ok = false;
                    break;
                }
                v.arr.reserve((size_t)cnt);
                for (int32_t k = 0; k < cnt && ok; ++k) v.arr.push_back(value(depth + 1));
                break;
            }
            case -63: {
                int32_t cnt = i32();
                if (cnt < 0) {
                    ok = false;
                    break;
                }
                v.dict.reserve((size_t)cnt);
                for (int32_t k = 0; k < cnt && ok; ++k) {
                    std::string key = str16();
                    TjsValue val = value(depth + 1);
                    v.dict.emplace_back(std::move(key), std::move(val));
                }
                break;
            }
            default: ok = false; break;
        }
        return v;
    }
};

// ---------------- FilterState（48 字节种子 → 纯 XOR） ----------------

struct FilterBoundary {
    int pos0 = 0, pos1 = 0;
    uint32_t key = 0;
    uint8_t byte0 = 0, byte1 = 0;
};

FilterBoundary filter_boundary_init(uint64_t value, bool null_mode) {
    FilterBoundary b;
    b.pos0 = (int)((value >> 48) & 0xFFFF);
    b.pos1 = (int)((value >> 32) & 0xFFFF);
    if (b.pos0 == b.pos1) b.pos1 += 1;
    int key_byte = (int)(value & 0xFF);
    b.byte0 = (uint8_t)((value >> 8) & 0xFF);
    b.byte1 = (uint8_t)((value >> 16) & 0xFF);
    if (key_byte == 0) key_byte = null_mode ? 0 : 0xA5;
    b.key = (uint32_t)key_byte * 0x01010101u;
    if (null_mode) {
        b.byte0 = 0;
        b.byte1 = 0;
    }
    return b;
}

void filter_apply_boundary(uint8_t* data, const FilterBoundary& b, long long chunk_start, long long buffer_start,
                           long long size) {
    if (size <= 0) return;
    for (long long i = 0; i < size; ++i) {
        int shift = (int)((chunk_start + i) & 3) * 8;
        data[buffer_start + i] ^= (uint8_t)((b.key >> shift) & 0xFF);
    }
    if (b.byte0 != 0 && b.pos0 >= chunk_start && b.pos0 < chunk_start + size)
        data[buffer_start + (b.pos0 - chunk_start)] ^= b.byte0;
    if (b.byte1 != 0 && b.pos1 >= chunk_start && b.pos1 < chunk_start + size)
        data[buffer_start + (b.pos1 - chunk_start)] ^= b.byte1;
}

}  // namespace

std::string hxv4_hex(const uint8_t* data, size_t n) {
    static const char* kHex = "0123456789abcdef";
    std::string s;
    s.resize(n * 2);
    for (size_t i = 0; i < n; ++i) {
        s[i * 2] = kHex[data[i] >> 4];
        s[i * 2 + 1] = kHex[data[i] & 0xF];
    }
    return s;
}

bool xchacha20_poly1305_decrypt(const uint8_t key[32], const uint8_t nonce[24], const uint8_t* payload, size_t n,
                                std::vector<uint8_t>& plain, std::string* err) {
    if (n < 16) {
        if (err) *err = "hxv4 payload too short";
        return false;
    }
    const uint8_t* tag = payload;
    const uint8_t* ct = payload + 16;
    size_t ct_len = n - 16;

    uint8_t sub_key[32];
    hchacha20(key, nonce, sub_key);
    uint8_t n12[12] = {0};
    std::memcpy(n12 + 4, nonce + 16, 8);

    uint8_t block[64];
    chacha_block(sub_key, 0, n12, block);
    uint8_t poly_key[32];
    std::memcpy(poly_key, block, 32);

    // MAC 数据：ct + pad(16) + u64(0) + u64(ct_len)
    size_t pad = (16 - (ct_len % 16)) % 16;
    std::vector<uint8_t> mac_data(ct_len + pad + 16, 0);
    std::memcpy(mac_data.data(), ct, ct_len);
    wr64le(mac_data.data() + ct_len + pad, 0);
    wr64le(mac_data.data() + ct_len + pad + 8, (uint64_t)ct_len);
    uint8_t mac[16];
    poly1305_tag(poly_key, mac_data.data(), mac_data.size(), mac);
    uint8_t diff = 0;
    for (int i = 0; i < 16; ++i) diff |= (uint8_t)(mac[i] ^ tag[i]);
    if (diff != 0) {
        if (err) *err = "hxv4 payload authentication failed";
        return false;
    }

    plain.assign(ct_len, 0);
    uint32_t counter = 1;
    for (size_t off = 0; off < ct_len; off += 64, ++counter) {
        chacha_block(sub_key, counter, n12, block);
        size_t k = ct_len - off < 64 ? ct_len - off : 64;
        for (size_t i = 0; i < k; ++i) plain[off + i] = (uint8_t)(ct[off + i] ^ block[i]);
    }
    return true;
}

// ---------------- Hxv4Program ----------------

struct Hxv4Program::Impl {
    bool loaded = false;
    uint8_t hxv4_key[32] = {0};
    uint8_t nonce[2][24] = {};
    uint32_t holder[6] = {0};
    std::vector<uint32_t> context;
    struct Rec {
        uint32_t param = 0, op = 0;
    };
    std::vector<std::vector<Rec>> lanes;

    enum : uint32_t {
        OP_ADD_IMM = 0x17C50,
        OP_RECURSE = 0x17C60,
        OP_ADD_SCRATCH = 0x17CB0,
        OP_MUL_SCRATCH = 0x17CD0,
        OP_SCRATCH_MINUS_RESULT = 0x17CF0,
        OP_SHL_SCRATCH = 0x17D10,
        OP_SHR_SCRATCH = 0x17D30,
        OP_SUB_SCRATCH = 0x17D50,
        OP_BIT_SHUFFLE = 0x17D70,
        OP_SET_IMM = 0x17DA0,
        OP_SET_SEED = 0x17DB0,
        OP_DEC = 0x17DD0,
        OP_INC = 0x17DE0,
        OP_NEG = 0x17DF0,
        OP_NOT = 0x17E00,
        OP_TABLE_IMM = 0x17E10,
        OP_TABLE_MASKED = 0x17E30,
        OP_SUB_IMM = 0x17E50,
        OP_STORE_SCRATCH = 0x17E60,
        OP_XOR_IMM = 0x17E80,
        OP_STOP = 0x51D90,
    };

    void eval(const std::vector<Rec>& recs, size_t& pc, uint32_t& result, uint32_t& scratch, uint32_t seed,
              int depth) const {
        if (depth > 64) return;
        while (pc < recs.size()) {
            uint32_t param = recs[pc].param;
            uint32_t op = recs[pc].op;
            ++pc;
            if (op == OP_STOP) break;
            if (op == OP_RECURSE) {
                uint32_t r = result, s = scratch;
                eval(recs, pc, r, s, seed, depth + 1);
                result = r;
                continue;
            }
            switch (op) {
                case OP_ADD_IMM: result += param; break;
                case OP_ADD_SCRATCH: result += scratch; break;
                case OP_MUL_SCRATCH: result *= scratch; break;
                case OP_SCRATCH_MINUS_RESULT: result = scratch - result; break;
                case OP_SHL_SCRATCH: result <<= (scratch & 0xF); break;
                case OP_SHR_SCRATCH: result >>= (scratch & 0xF); break;
                case OP_SUB_SCRATCH: result -= scratch; break;
                case OP_BIT_SHUFFLE:
                    result = (uint32_t)((2u * (result & ~param)) | ((param >> 1) & (result >> 1)));
                    break;
                case OP_SET_IMM: result = param; break;
                case OP_SET_SEED: result = seed; break;
                case OP_DEC: result -= 1; break;
                case OP_INC: result += 1; break;
                case OP_NEG: result = (uint32_t)(-(int32_t)result); break;
                case OP_NOT: result = ~result; break;
                case OP_TABLE_IMM: result = param < context.size() ? context[param] : 0; break;
                case OP_TABLE_MASKED: {
                    uint32_t idx = param & result;
                    result = idx < context.size() ? context[idx] : 0;
                    break;
                }
                case OP_SUB_IMM: result -= param; break;
                case OP_STORE_SCRATCH: scratch = result; break;
                case OP_XOR_IMM: result ^= param; break;
                default: break;
            }
        }
    }

    uint32_t eval_lane(uint32_t lane, uint32_t seed) const {
        if (lane >= lanes.size()) return 0;
        uint32_t result = 0, scratch = 0;
        size_t pc = 0;
        eval(lanes[lane], pc, result, scratch, seed, 0);
        return result;
    }

    uint64_t get64_from_u32(uint32_t value) const {
        uint32_t lane = value & 0x7F;
        uint32_t seed = value >> 7;
        uint64_t lo = eval_lane(lane, seed);
        uint64_t hi = eval_lane(lane, ~seed);
        return lo | (hi << 32);
    }
};

Hxv4Program::Hxv4Program() : impl_(new Impl) {}
Hxv4Program::~Hxv4Program() { delete impl_; }

bool Hxv4Program::loaded() const { return impl_ && impl_->loaded; }

bool Hxv4Program::load_json(const std::string& path, std::string* err) {
    std::vector<uint8_t> bytes;
    if (!read_file_utf8(path, bytes)) {
        if (err) *err = "cannot read drip_program.json: " + path;
        return false;
    }
    JsonParser jp;
    jp.s = (const char*)bytes.data();
    jp.n = bytes.size();
    JsonVal root = jp.parse_value(0);
    if (!jp.ok || root.type != JsonVal::Obj) {
        if (err) *err = "invalid drip_program.json";
        return false;
    }
    Impl tmp;
    std::vector<uint8_t> hex;
    auto get_hex = [&](const char* key, uint8_t* dst, size_t want) -> bool {
        const JsonVal* v = root.find(key);
        if (!v || !parse_hex(json_hex(*v), hex, want)) return false;
        std::memcpy(dst, hex.data(), want);
        return true;
    };
    if (!get_hex("hxv4_key", tmp.hxv4_key, 32) || !get_hex("hxv4_nonce0", tmp.nonce[0], 24) ||
        !get_hex("hxv4_nonce1", tmp.nonce[1], 24)) {
        if (err) *err = "drip_program.json missing/invalid hxv4_key or nonces";
        return false;
    }
    const JsonVal* hw = root.find("holder_words");
    if (!hw || hw->type != JsonVal::Arr) {
        if (err) *err = "drip_program.json missing holder_words";
        return false;
    }
    for (size_t i = 0; i < 6 && i < hw->arr.size(); ++i) tmp.holder[i] = json_u32(hw->arr[i]);
    const JsonVal* ctx = root.find("context_u32");
    if (!ctx || ctx->type != JsonVal::Arr) {
        if (err) *err = "drip_program.json missing context_u32";
        return false;
    }
    tmp.context.reserve(ctx->arr.size());
    for (const auto& v : ctx->arr) tmp.context.push_back(json_u32(v));
    const JsonVal* lanes = root.find("lanes");
    if (!lanes || lanes->type != JsonVal::Arr) {
        if (err) *err = "drip_program.json missing lanes";
        return false;
    }
    tmp.lanes.reserve(lanes->arr.size());
    for (const auto& lv : lanes->arr) {
        std::vector<Impl::Rec> recs;
        const JsonVal* rs = lv.find("records");
        if (rs && rs->type == JsonVal::Arr) {
            recs.reserve(rs->arr.size());
            for (const auto& rv : rs->arr) {
                if (rv.type == JsonVal::Arr && rv.arr.size() >= 2) {
                    Impl::Rec r;
                    r.param = json_u32(rv.arr[0]);
                    r.op = json_u32(rv.arr[1]);
                    recs.push_back(r);
                }
            }
        }
        tmp.lanes.push_back(std::move(recs));
    }
    tmp.loaded = true;
    *impl_ = std::move(tmp);
    if (err) err->clear();
    return true;
}

bool Hxv4Program::decrypt_table(const uint8_t* payload, size_t n, uint16_t hxv4_flags, std::vector<Hxv4Record>& out,
                                std::string* err) const {
    out.clear();
    if (!impl_ || !impl_->loaded) {
        if (err) *err = "hxv4 program not loaded";
        return false;
    }
    std::vector<uint8_t> plain;
    if (!xchacha20_poly1305_decrypt(impl_->hxv4_key, impl_->nonce[hxv4_flags & 1], payload, n, plain, err))
        return false;
    if (plain.size() < 4) {
        if (err) *err = "hxv4 table truncated";
        return false;
    }
    uint32_t want = rd32le(plain.data());
    const uint8_t* zbuf = plain.data() + 4;
    size_t zn = plain.size() - 4;
    std::vector<uint8_t> raw(want);
    mz_ulong dest_len = (mz_ulong)want;
    if (want == 0 || mz_uncompress(raw.data(), &dest_len, zbuf, (mz_ulong)zn) != MZ_OK || dest_len != want) {
        if (err) *err = "hxv4 table zlib decompress failed";
        return false;
    }
    TjsReader tr;
    tr.d = raw.data();
    tr.n = raw.size();
    TjsValue v = tr.value(0);
    if (!tr.ok || v.tag != -127) {
        if (err) *err = "hxv4 table is not a TJS array";
        return false;
    }
    // value = [groupKey, groupList, groupKey, groupList, ...]；groupList = [fileHash, [packed, key], ...]
    for (size_t gi = 0; gi + 1 < v.arr.size(); gi += 2) {
        const TjsValue& group = v.arr[gi + 1];
        if (group.tag != -127) continue;
        for (size_t ii = 0; ii + 1 < group.arr.size(); ii += 2) {
            const TjsValue& fh = group.arr[ii];
            const TjsValue& pair = group.arr[ii + 1];
            if (fh.tag != 3 || fh.bytes.size() != 32 || pair.tag != -127 || pair.arr.size() != 2) continue;
            auto to_i64 = [](const TjsValue& tv) -> int64_t {
                if (tv.tag == 4) return tv.i;
                if (tv.tag == 5) return (int64_t)tv.d;
                if (tv.tag == 2) return (int64_t)std::strtoll(tv.str.c_str(), nullptr, 10);
                return 0;
            };
            int64_t packed = to_i64(pair.arr[0]);
            uint64_t key = (uint64_t)to_i64(pair.arr[1]);
            Hxv4Record rec;
            rec.flag = (uint32_t)(packed & 0xFFFF);
            rec.slot = (uint16_t)((packed >> 16) & 0xFFFF);
            rec.key = key;
            std::memcpy(rec.file_hash, fh.bytes.data(), 32);
            out.push_back(rec);
        }
    }
    if (err) err->clear();
    return true;
}

bool Hxv4Program::build_filter_state(uint64_t key, uint32_t open_flag, uint8_t out48[48]) const {
    if (!impl_ || !impl_->loaded) return false;
    uint32_t key_lo = (uint32_t)key;
    uint32_t key_hi = (uint32_t)(key >> 32);
    if ((open_flag & 1) == 0) {
        key_lo ^= impl_->holder[2];
        key_hi ^= impl_->holder[3];
    }
    uint64_t key64 = (uint64_t)key_lo | ((uint64_t)key_hi << 32);
    std::memset(out48, 0, 48);
    wr64le(out48 + 0, impl_->get64_from_u32(key_lo));
    wr64le(out48 + 8, impl_->get64_from_u32(key_hi));
    uint64_t bulk = (uint64_t)impl_->holder[5] + ((uint64_t)impl_->holder[4] & (key64 >> 16));
    wr32le(out48 + 16, (uint32_t)bulk);
    wr32le(out48 + 20, 0);

    uint64_t cur = ~key64;
    int bitpos = -1;
    int out_pos = 24;
    while (out_pos < 40) {
        if (bitpos < 0) {
            cur = ~impl_->get64_from_u32((uint32_t)cur);
            bitpos = 64;
        } else {
            out48[out_pos] = (uint8_t)((cur >> bitpos) & 0xFF);
            ++out_pos;
        }
        bitpos -= 8;
    }
    out48[44] = 1;
    out48[45] = 0;
    return true;
}

void Hxv4Program::apply_seed(const uint8_t seed[48], uint8_t* data, size_t n) {
    if (!data || n == 0) return;
    bool null_mode = seed[45] != 0;
    FilterBoundary b0 = filter_boundary_init(rd64le(seed + 0), null_mode);
    FilterBoundary b1 = filter_boundary_init(rd64le(seed + 8), null_mode);
    long long split = (long long)rd64le(seed + 16);
    uint8_t bulk[16];
    bool has_bulk = seed[44] != 0;
    std::memcpy(bulk, seed + 24, 16);
    long long size = (long long)n;

    if (has_bulk) {
        long long to = size < 16 ? size : 16;
        for (long long i = 0; i < to; ++i) data[i] ^= bulk[i];
    }
    if (split <= 0) {
        filter_apply_boundary(data, b1, 0, 0, size);
    } else if (split < size) {
        filter_apply_boundary(data, b0, 0, 0, split);
        filter_apply_boundary(data, b1, split, split, size - split);
    } else {
        filter_apply_boundary(data, b0, 0, 0, size);
    }
}

bool Hxv4Program::apply_filter(uint64_t key, uint32_t open_flag, uint8_t* data, size_t n) const {
    uint8_t seed[48];
    if (!build_filter_state(key, open_flag, seed)) return false;
    apply_seed(seed, data, n);
    return true;
}

}  // namespace vgemu
