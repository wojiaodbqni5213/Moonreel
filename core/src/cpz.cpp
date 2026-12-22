// VGEmu core — CPZ5 归档实现
// 算法与 tools/cpz_unpack.py / tools/cpz_fast.js 完全一致（已对 13 个包 25636 个文件验证）
#include "vgemu/cpz.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <functional>

#include "vgemu/fsutil.h"
#include "vgemu/io64.h"
#include "../third_party/miniz.h"

namespace vgemu {
namespace {

inline uint32_t rotr(uint32_t x, int n) { n &= 31; return (x >> n) | (x << ((32 - n) & 31)); }
inline uint32_t rotl(uint32_t x, int n) { n &= 31; return (x << n) | (x >> ((32 - n) & 31)); }
inline uint8_t rotbyte_r(uint8_t x, int n) { n &= 7; return (uint8_t)((x >> n) | (x << ((8 - n) & 7))); }

inline uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
inline uint32_t rd32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
inline uint64_t rd64(const uint8_t* p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }
inline void wr32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

// ---------------- 常量 ----------------
const uint32_t kSecret[24] = {
    0xCD90F089, 0xE982B782, 0xA282AB88, 0xCD82718E, 0x52838A83, 0xA882AA82, 0x7592648E, 0xB582AB82,
    0xE182BF82, 0xDC82A282, 0x4281B782, 0x62838183, 0xA9824981, 0xA282ED82, 0xC682A282, 0xBE8CA982,
    0xC482C182, 0x968BE082, 0xC482B582, 0xB082A082, 0xA282C882, 0xBE82F182, 0xE782A982, 0x49819F82,
};
const uint32_t kDecoderFactor = 0x1A740235;
const uint32_t kEntryInitKey = 0x2547B39E;
const uint32_t kEntrySubKey = 0x5C29E87B;
const uint8_t kEntryTailKey = 0xCB;
const int kEntryKeyPos = 9;
const uint32_t kIndexSeed = 0x2A65CB4E;
const uint32_t kIndexAddend = 0x784C5962;
const uint8_t kIndexSub = 0x73;
const uint32_t kDirKeyAdd[4] = {0, 0x00112233, 0, 0x34258765};

// ---------------- CMVS 变体 MD5 (B) ----------------
const uint32_t kMd5K[64] = {
    0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
    0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
    0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
    0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
    0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
    0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
    0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
    0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
};
const int kMd5S[64] = {
    7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
    5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
    4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
    6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
};

void md5_compress(const uint32_t state[4], const uint32_t w[16], uint32_t out[4]) {
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t A = a, B = b, C = c, D = d;
    for (int i = 0; i < 64; ++i) {
        uint32_t f, g;
        if (i < 16) { f = (B & C) | (~B & D); g = (uint32_t)i; }
        else if (i < 32) { f = (D & B) | (~D & C); g = (uint32_t)((5 * i + 1) & 15); }
        else if (i < 48) { f = B ^ C ^ D; g = (uint32_t)((3 * i + 5) & 15); }
        else { f = C ^ (B | ~D); g = (uint32_t)((7 * i) & 15); }
        uint32_t t = f + A + kMd5K[i] + w[g];
        A = D; D = C; C = B;
        B = B + rotl(t, kMd5S[i]);
    }
    out[0] = a + A; out[1] = b + B; out[2] = c + C; out[3] = d + D;
}

// CPZ5 打包模式 5..9 的摘要变换（cmvs-rs format/cpz/cpz5.rs Cpz5Mode::keys）
void cpz5_digest(int mode, const uint32_t data4[4], uint32_t out[4]) {
    static const uint32_t init_tab[5][4] = {
        {0xC74A2B01, 0xE7C8AB8F, 0xD8BEDC4E, 0x7302A4C5},  // 5: HAROUSE / ASUNANA
        {0xA79463F9, 0xB6E755C5, 0xC696AF21, 0x6983E978},  // 6: MEMORIA
        {0x63FE9A7C, 0xC2B93E98, 0xEF91BA5C, 0x72C9A82E},  // 7: NATSUUTA
        {0x64FE9A8C, 0xC2F93EA8, 0xEF81BA5D, 0x92C8A72F},  // 8: HASSAKU / MIRANOSU
        {0x53FE9B2C, 0xF2C93EA8, 0xEE81BA59, 0xA2C8973E},  // 9: KAZOKUBU / HAPYMAHER
    };
    uint8_t block[64] = {0};
    for (int i = 0; i < 4; ++i) wr32(block + 4 * i, data4[i]);
    block[16] = 0x80;
    wr32(block + 56, 128);
    uint32_t w[16];
    for (int i = 0; i < 16; ++i) w[i] = rd32(block + 4 * i);
    uint32_t s[4];
    md5_compress(init_tab[mode - 5], w, s);
    switch (mode) {
        case 5: out[0] = s[3]; out[1] = s[1]; out[2] = s[2]; out[3] = s[0]; break;
        case 6: out[0] = s[1]; out[1] = s[2]; out[2] = s[3]; out[3] = s[0]; break;
        case 7:
            out[0] = s[1] + 0x45876329u; out[1] = s[2] ^ 0x54F36D6Cu;
            out[2] = s[3] + 0x4387A749u; out[3] = s[0] ^ 0xE3F9A742u;
            break;
        case 8:
            out[0] = s[1] ^ 0x49876325u; out[1] = s[2] + 0x54F46D7Cu;
            out[2] = s[3] ^ 0xAC7958B7u; out[3] = s[0] + 0x1C0638BDu;
            break;
        default:  // 9
            out[0] = s[1] ^ 0x49875325u; out[1] = s[2] + 0x54F46D7Du;
            out[2] = s[3] ^ 0xAD7948B7u; out[3] = s[0] + 0x1D0638ADu;
            break;
    }
}

// ---------------- Decoder ----------------
struct Decoder {
    uint8_t table[256];
    void init(uint32_t key, uint32_t summand, uint32_t factor = kDecoderFactor) {
        for (int i = 0; i < 256; ++i) table[i] = (uint8_t)i;
        for (int n = 0; n < 256; ++n) {
            int i0 = (key >> 16) & 0xFF, i1 = key & 0xFF;
            std::swap(table[i0], table[i1]);
            i0 = (key >> 8) & 0xFF; i1 = (key >> 24) & 0xFF;
            std::swap(table[i0], table[i1]);
            key = summand + factor * rotr(key, 2);
        }
    }
    void decode(uint8_t* data, int length, uint8_t key) const {
        for (int i = 0; i < length; ++i) data[i] = table[key ^ data[i]];
    }
};

void decrypt_index_stage1(uint8_t* data, size_t length, uint32_t key, uint8_t tail_sub, const uint8_t* table_bytes) {
    uint32_t sk[24];
    for (int i = 0; i < 24; ++i) sk[i] = rd32(table_bytes + 4 * i) - key;
    int shift = (int)((((key >> 24) ^ (key >> 16) ^ (key >> 8) ^ key ^ 0xB) & 0xF) + 7);
    size_t n4 = length / 4;
    int i = 5;
    for (size_t n = 0; n < n4; ++n) {
        uint32_t v = rd32(data + n * 4);
        v = rotr((sk[i] ^ v) + kIndexAddend, shift) + 0x01010101;
        wr32(data + n * 4, v);
        i = (i + 1) % 24;
    }
    int m = (int)(length & 3);
    for (size_t n = 0; n < (length & 3); ++n) {
        size_t o = n4 * 4 + n;
        data[o] = (uint8_t)((data[o] ^ ((sk[i] >> (m * 4)) & 0xFF)) - tail_sub);
        i = (i + 1) % 24;
        --m;
    }
}

void decrypt_index_directory(uint8_t* data, size_t length, const uint32_t key[4], uint32_t arc_key) {
    uint32_t seed = 0x76548AEF;
    size_t n4 = length / 4;
    int i = 0;
    for (size_t n = 0; n < n4; ++n) {
        uint32_t v = rd32(data + n * 4);
        v = rotl((v ^ key[n & 3]) - 0x4A91C262, 3) - seed;
        wr32(data + n * 4, v);
        seed = seed + (0x10FB562A ^ arc_key);
        ++i;
    }
    for (size_t n = 0; n < (length & 3); ++n) {
        size_t o = n4 * 4 + n;
        data[o] = (uint8_t)((data[o] ^ (key[i & 3] >> 6)) + 0x37);
        ++i;
    }
}

void decrypt_index_entry(uint8_t* data, size_t offset, size_t length, const uint32_t key[4], uint32_t seed, uint32_t arc_key) {
    size_t n4 = length / 4;
    int i = 0;
    for (size_t n = 0; n < n4; ++n) {
        uint8_t* p = data + offset + n * 4;
        uint32_t v = rd32(p);
        v = rotl((v ^ key[n & 3]) - seed, 2) + 0x37A19E8B;
        wr32(p, v);
        seed = seed - (0x139FA9B ^ arc_key);
        ++i;
    }
    for (size_t n = 0; n < (length & 3); ++n) {
        uint8_t* p = data + offset + n4 * 4 + n;
        *p = (uint8_t)((*p ^ (key[i & 3] >> 4)) + 5);
        ++i;
    }
}

// 条目解密（热循环）：table_bytes = 96 字节密钥表（模式 5..7 用 kC6TableBytes，8..9 用 kSecret）
void decrypt_entry(uint8_t* data, size_t len, const uint32_t md5[4], uint32_t seed, const uint8_t table[256],
                   const uint8_t table_bytes[96], uint32_t init_key, uint8_t tail_key) {
    uint32_t sk[16];
    uint32_t key0 = md5[1] >> 2;
    uint8_t kb[64];
    memcpy(kb, table_bytes, 64);
    for (int i = 0; i < 64; ++i) kb[i] = (uint8_t)(key0 ^ table[kb[i]]);
    for (int i = 0; i < 16; ++i) sk[i] = rd32(kb + i * 4) ^ seed;

    int k = kEntryKeyPos;
    uint32_t key = init_key;
    size_t n4 = len >> 2;
    uint8_t* p = data;
    for (size_t n = 0; n < n4; ++n, p += 4) {
        uint32_t v = rd32(p);
        uint32_t x = v ^ sk[(key >> 6) & 0xF] ^ (sk[k] >> 1);
        v = md5[key & 3] ^ (x - seed);
        wr32(p, v);
        k = (k + 1) & 0xF;
        key = key + seed + v;
    }
    for (size_t n = 0; n < (len & 3); ++n) {
        uint8_t* q = data + n4 * 4 + n;
        *q = table[*q ^ tail_key];
    }
}

// ---------------- CPZ1 / CPZ2 / CPZ3（CVNS 时代平坦索引；cmvs-rs cpz1.rs / cpz2.rs / cpz3.rs 移植） ----------------
const uint8_t kCpz1Phrase[64] = {0x88, 0xc3, 0x8d, 0x86, 0x82, 0xcd, 0x82, 0xcb, 0x81, 0x41, 0x89, 0xf0, 0x90, 0xcd,
                                 0x82, 0xb5, 0x82, 0xbf, 0x82, 0xe1, 0x83, 0x5f, 0x83, 0x81, 0x82, 0xc8, 0x82, 0xcc,
                                 0x81, 0x63, 0x82, 0xd9, 0x82, 0xf1, 0x82, 0xc6, 0x82, 0xbe, 0x82, 0xe6, 0x81, 0xf4,
                                 0x82, 0xa0, 0x82, 0xea, 0x81, 0x41, 0x92, 0x4e, 0x82, 0xc9, 0x8c, 0xbe, 0x82, 0xc1,
                                 0x82, 0xc4, 0x82, 0xe9, 0x82, 0xcc, 0x81, 0x48};
const uint8_t kCpz2Phrase[64] = {0x88, 0xc3, 0x8d, 0x86, 0x82, 0xcd, 0x82, 0xcb, 0x81, 0x41, 0x89, 0xf0, 0x90, 0xcd,
                                 0x82, 0xb5, 0x82, 0xbf, 0x82, 0xe1, 0x83, 0x5f, 0x83, 0x81, 0x82, 0xc8, 0x82, 0xcc,
                                 0x81, 0x63, 0x82, 0xd9, 0x82, 0xf1, 0x82, 0xc6, 0x82, 0xbe, 0x82, 0xe6, 0x81, 0xf4,
                                 0x82, 0xa0, 0x82, 0xea, 0x81, 0x63, 0x92, 0x4e, 0x82, 0xc9, 0x8c, 0xbe, 0x82, 0xc1,
                                 0x82, 0xc4, 0x82, 0xe9, 0x82, 0xcc, 0x81, 0x48};
const uint32_t kCpz3Table[16] = {0x4d0d4a5eu, 0xb3abf3e1u, 0x3c37336du, 0x86c3f5f3u, 0x7d4f9b89u, 0x58d7de11u,
                                 0x6367778du, 0xa5f34629u, 0x067fa4b5u, 0xed0ae742u, 0xb19450ccu, 0xe7204a5au,
                                 0xd9af04f5u, 0x5d3b687fu, 0xc1c7a6fdu, 0xfc502289u};

// CPZ1：索引与每个资源各自从密钥下标 0 开始，逐字节 (b ^ key[i&63]) - 108，key = 短语 + 10
void cpz1_crypt(uint8_t* data, size_t len) {
    for (size_t i = 0; i < len; ++i)
        data[i] = (uint8_t)((data[i] ^ (uint8_t)(kCpz1Phrase[i & 63] + 10)) - 108);
}

const uint32_t* cpz2_table() {
    static uint32_t t[16];
    static bool init = false;
    if (!init) {
        for (int i = 0; i < 64; ++i) {
            uint8_t byte = (uint8_t)(kCpz2Phrase[i] ^ (uint8_t)(55 - (uint8_t)(i * 41)));
            t[i / 4] |= (uint32_t)byte << (8 * (i % 4));
        }
        init = true;
    }
    return t;
}

void cpz2_crypt(uint8_t* data, size_t len, uint32_t key) {
    const uint32_t* base = cpz2_table();
    uint32_t table[16];
    for (int i = 0; i < 16; ++i) table[i] = base[i] + key;
    uint32_t f = 5;
    for (int n = 0; n < 8; ++n) f ^= key >> (4 * n);
    int shift = (int)((f & 15) + 8);
    size_t n4 = len / 4;
    int flag = 0;
    for (size_t n = 0; n < n4; ++n) {
        uint8_t* p = data + n * 4;
        uint32_t v = rotr((rd32(p) ^ table[flag]) - 0x0015C3E7u, shift);
        wr32(p, v);
        flag = (flag + 1) & 15;
    }
    for (size_t i = 0; i < (len & 3); ++i) {
        size_t o = n4 * 4 + i;
        uint8_t xr = (uint8_t)(table[flag] >> (4 * (int)i));
        data[o] = (uint8_t)((data[o] ^ xr) + 55);
        flag = (flag + 1) & 15;
    }
}

void cpz3_crypt(uint8_t* data, size_t len, uint32_t key) {
    uint32_t table[16];
    for (int i = 0; i < 16; ++i) table[i] = kCpz3Table[i] + key;
    uint32_t f = 0xfd;
    for (int n = 0; n < 8; ++n) f ^= key >> (4 * n);
    int shift = (int)((f & 15) + 8);
    int flag = 3;
    size_t n4 = len / 4;
    for (size_t n = 0; n < n4; ++n) {
        uint8_t* p = data + n * 4;
        uint32_t v = rotl((rd32(p) ^ table[flag]) + 0x6E58A5C2u, shift);
        wr32(p, v);
        flag = (flag + 1) & 15;
    }
    size_t tl = len & 3;
    for (size_t i = 0; i < tl; ++i) {
        size_t o = n4 * 4 + i;
        uint8_t xr = (uint8_t)(table[flag] >> (4 * (int)(tl - i)));
        data[o] = (uint8_t)((data[o] ^ xr) + 0x52);
        flag = (flag + 1) & 15;
    }
}

// CPZ2/CPZ3 索引校验和：种子 0x78341256，小端 32 位字累加 + 尾部字节累加
uint32_t cpz3_checksum(const uint8_t* data, size_t len) {
    uint32_t sum = 0x78341256u;
    size_t n4 = len / 4;
    for (size_t i = 0; i < n4; ++i) sum += rd32(data + i * 4);
    for (size_t i = n4 * 4; i < len; ++i) sum += data[i];
    return sum;
}

// 平坦索引记录：len(0) size(4) offset_lo(8) offset_hi(12) checksum(16) key(20) name(24..)
bool parse_flat_records(const uint8_t* idx, size_t idx_len, uint32_t file_count, uint64_t data_offset,
                        uint64_t file_len, uint32_t key_mask, std::vector<CpzDir>& out_dirs) {
    CpzDir cd;
    size_t off = 0;
    for (uint32_t i = 0; i < file_count; ++i) {
        if (off + 25 > idx_len) return false;
        uint32_t rl = rd32(idx + off);
        if (rl < 25 || off + rl > idx_len) return false;
        uint32_t size = rd32(idx + off + 4);
        uint64_t abs_off = data_offset + (uint64_t)rd32(idx + off + 8);
        if (abs_off + (uint64_t)size > file_len) return false;
        size_t ne = off + 24;
        while (ne < off + rl && idx[ne] != 0) ++ne;
        if (ne == off + 24) return false;
        CpzEntry e;
        e.name.assign((const char*)idx + off + 24, ne - (off + 24));
        e.offset = abs_off;
        e.size = size;
        e.checksum = rd32(idx + off + 16);
        e.ekey = rd32(idx + off + 20) ^ key_mask;
        cd.files.push_back(std::move(e));
        off += rl;
    }
    out_dirs.push_back(std::move(cd));
    return true;
}

// ---------------- 后处理：PS2A ----------------
void decrypt_ps2(uint8_t* data, size_t len) {
    uint32_t key = rd32(data + 12);
    int shift = (int)(((key >> 20) % 5) + 1);
    key = (key >> 24) + (key >> 3);
    for (size_t i = 0x30; i < len; ++i) {
        uint8_t b = (uint8_t)((key ^ ((data[i] - 0x7C) & 0xFF)) & 0xFF);
        data[i] = rotbyte_r(b, shift);
    }
}

bool unpack_lzss_ps2(const std::vector<uint8_t>& in, std::vector<uint8_t>& out) {
    if (in.size() < 0x30) return false;
    uint8_t frame[0x800] = {0};
    int frame_pos = 0x7DF;
    int32_t unpacked_size = (int32_t)rd32(in.data() + 0x28);
    size_t out_size = 0x30 + (size_t)(unpacked_size > 0 ? unpacked_size : 0);
    out.assign(out_size, 0);
    memcpy(out.data(), in.data(), std::min<size_t>(0x30, in.size()));
    size_t src = 0x30, dst = 0x30;
    uint32_t ctl = 1;
    while (dst < out_size && src < in.size()) {
        if (ctl == 1) { ctl = in[src] | 0x100; ++src; }
        if (ctl & 1) {
            if (src >= in.size()) break;
            uint8_t b = in[src++];
            out[dst++] = b;
            frame[frame_pos] = b;
            frame_pos = (frame_pos + 1) & 0x7FF;
        } else {
            if (src + 1 >= in.size()) break;
            uint8_t lo = in[src], hi = in[src + 1];
            src += 2;
            int offset = lo | ((hi & 0xE0) << 3);
            int count = (hi & 0x1F) + 2;
            for (int k = 0; k < count && dst < out_size; ++k) {
                uint8_t b = frame[(offset + k) & 0x7FF];
                out[dst++] = b;
                frame[frame_pos] = b;
                frame_pos = (frame_pos + 1) & 0x7FF;
            }
        }
        ctl >>= 1;
    }
    return true;
}

void decrypt_pb3(uint8_t* data, size_t len) {
    if (len < 0x34) return;
    uint8_t key1 = data[len - 3], key2 = data[len - 2];
    size_t src = len - 0x2F;
    for (size_t i = 8; i < 0x34; i += 2) {
        data[i] = (uint8_t)((data[i] ^ key1) - data[src]);
        ++src;
        data[i + 1] = (uint8_t)((data[i + 1] ^ key2) - data[src]);
        ++src;
    }
}

}  // namespace

bool unpack_ps2a_script(std::vector<uint8_t>& data) {
    if (data.size() < 0x30 || memcmp(data.data(), "PS2A", 4) != 0) return false;
    uint32_t comp = rd32(data.data() + 0x24);
    uint32_t dec = rd32(data.data() + 0x28);
    if (dec == 0 || (uint64_t)0x30 + dec <= data.size() || comp >= dec) return false;  // 未压缩
    decrypt_ps2(data.data(), data.size());
    std::vector<uint8_t> unpacked;
    if (!unpack_lzss_ps2(data, unpacked)) return false;
    data.swap(unpacked);
    return true;
}

bool unpack_pss0_script(std::vector<uint8_t>& data) {
    if (data.size() < 0x30 || memcmp(data.data(), "PSS0", 4) != 0) return false;
    uint32_t comp = rd32(data.data() + 0x24);
    uint32_t dec = rd32(data.data() + 0x28);
    if (dec == 0 || (uint64_t)0x30 + dec <= data.size() || comp >= dec) return false;  // 未压缩
    std::vector<uint8_t> unpacked;
    if (!unpack_lzss_ps2(data, unpacked)) return false;
    data.swap(unpacked);
    return true;
}

// ---------------- CpzArchive ----------------
CpzArchive::~CpzArchive() { close(); }

void CpzArchive::close() {
    if (fp_) { fclose(fp_); fp_ = nullptr; }
    dirs_.clear();
    hdr_ = CpzHeader();
}

size_t CpzArchive::file_count() const {
    size_t n = 0;
    for (auto& d : dirs_) n += d.files.size();
    return n;
}

const CpzEntry* CpzArchive::find(const std::string& name, const std::string& dir) const {
    for (auto& d : dirs_) {
        if (!dir.empty() && d.name != dir) continue;
        for (auto& f : d.files)
            if (f.name == name) return &f;
    }
    return nullptr;
}

// ================= CPZ6（cmvs-rs format/cpz/cpz6.rs + crypto.rs 移植） =================
const uint8_t kC6TableBytes[96] = {
    0x89, 0xf0, 0x90, 0xcd, 0x82, 0xb7, 0x82, 0xe9, 0x88, 0xab, 0x82, 0xa2, 0x8e, 0x71, 0x82, 0xcd,
    0x83, 0x8a, 0x83, 0x52, 0x82, 0xaa, 0x82, 0xa8, 0x8e, 0x64, 0x92, 0x75, 0x82, 0xab, 0x82, 0xb5,
    0x82, 0xbf, 0x82, 0xe1, 0x82, 0xa2, 0x82, 0xdc, 0x82, 0xb7, 0x81, 0x42, 0x8e, 0xf4, 0x82, 0xed,
    0x82, 0xea, 0x82, 0xbf, 0x82, 0xe1, 0x82, 0xa2, 0x82, 0xdc, 0x82, 0xb7, 0x82, 0xe6, 0x81, 0x60,
    0x81, 0x41, 0x82, 0xc6, 0x82, 0xa2, 0x82, 0xa4, 0x82, 0xa9, 0x82, 0xe0, 0x82, 0xa4, 0x8e, 0xf4,
    0x82, 0xc1, 0x82, 0xbf, 0x82, 0xe1, 0x82, 0xa2, 0x82, 0xdc, 0x82, 0xb5, 0x82, 0xbd, 0x81, 0xf4,
};

void c6_compress(const uint32_t init[4], const uint32_t block[16], uint32_t out[4]) {
    static const uint32_t K[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
    };
    static const int S1[4] = {7, 12, 17, 22}, S2[4] = {5, 9, 14, 20}, S3[4] = {4, 11, 16, 23}, S4[4] = {6, 10, 15, 21};
    uint32_t a = init[0], b = init[1], c = init[2], d = init[3];
    for (int i = 0; i < 64; ++i) {
        uint32_t f;
        int g, sh;
        if (i < 16) { f = d ^ (b & (c ^ d)); g = i; sh = S1[i & 3]; }
        else if (i < 32) { f = c ^ (d & (b ^ c)); g = (5 * i + 1) & 15; sh = S2[i & 3]; }
        else if (i < 48) { f = b ^ c ^ d; g = (3 * i + 5) & 15; sh = S3[i & 3]; }
        else { f = c ^ (b | ~d); g = (7 * i) & 15; sh = S4[i & 3]; }
        uint32_t next = rotl(a + f + K[i] + block[g], sh) + b;
        a = d; d = c; c = b; b = next;
    }
    out[0] = a + init[0]; out[1] = b + init[1]; out[2] = c + init[2]; out[3] = d + init[3];
}

void c6_custom_digest(const uint32_t input[4], const uint32_t init[4], uint32_t out[4]) {
    uint32_t block[16] = {0};
    for (int i = 0; i < 4; ++i) block[i] = input[i];
    block[4] = 0x80;
    block[14] = 128;
    c6_compress(init, block, out);
}

void c6_digest(const uint32_t input[4], uint32_t out[4]) {
    static const uint32_t init[4] = {0xc74a2b01, 0xe7c8ab8f, 0xd8bedc4e, 0x7302a4c5};
    uint32_t st[4];
    c6_custom_digest(input, init, st);
    out[0] = st[3]; out[1] = st[1]; out[2] = st[2]; out[3] = st[0];
}

void c6_table(uint32_t key, uint32_t seed, uint8_t table[256]) {
    for (int i = 0; i < 256; ++i) table[i] = (uint8_t)i;
    for (int n = 0; n < 256; ++n) {
        std::swap(table[(key >> 16) & 255], table[key & 255]);
        std::swap(table[(key >> 8) & 255], table[(key >> 24) & 255]);
        key = rotr(key, 2) * 0x1a74f195u + seed;
    }
}

void c6_outer_index(uint8_t* data, size_t len, uint32_t key) {
    key ^= 0x3795b39au;
    uint32_t table[24];
    for (int i = 0; i < 24; ++i) table[i] = rd32(kC6TableBytes + 4 * i) - key;
    int shift = (int)(((key ^ (key >> 8) ^ (key >> 16) ^ (key >> 24) ^ 0xfffffffbu) & 15) + 7);
    int flag = 5;
    size_t n4 = len / 4;
    for (size_t n = 0; n < n4; ++n) {
        uint8_t* p = data + n * 4;
        uint32_t v = rotr((rd32(p) ^ table[flag]) + 0x784c5062u, shift) + 0x01010101u;
        wr32(p, v);
        flag = (flag + 1) % 24;
    }
    for (size_t i = n4 * 4; i < len; ++i) {
        int sh = (int)(i % 4);
        data[i] = (uint8_t)((data[i] ^ ((table[flag] >> (4 * sh)) & 0xff)) - 0x7d);
        flag = (flag + 1) % 24;
    }
}

void c6_substitute(uint8_t* data, size_t len, uint32_t key, uint32_t seed, uint8_t x) {
    uint8_t table[256];
    c6_table(key, seed, table);
    for (size_t i = 0; i < len; ++i) data[i] = table[data[i] ^ x];
}

void c6_dir_index(uint8_t* data, size_t len, const uint32_t digest[4], uint32_t key, uint32_t step = 0x10fb562au) {
    c6_substitute(data, len, key, digest[1], 0x3a);
    uint32_t dk[4] = {digest[0] ^ (key + 0x76a3bf29u), key ^ digest[1], digest[2] ^ (key + 0x10000000u), key ^ digest[3]};
    uint32_t seed = 0x76548aefu;
    int flag = 0;
    size_t n4 = len / 4;
    for (size_t n = 0; n < n4; ++n) {
        uint8_t* p = data + n * 4;
        uint32_t v = rotl((rd32(p) ^ dk[flag]) - 0x4a91c262u, 3) - seed;
        wr32(p, v);
        seed += step;
        flag = (flag + 1) & 3;
    }
    for (size_t i = n4 * 4; i < len; ++i) {
        data[i] = (uint8_t)((data[i] ^ (uint8_t)(dk[flag] >> 6)) + 0x37);
        flag = (flag + 1) & 3;
    }
}

void c6_file_index(uint8_t* data, size_t len, uint32_t directory, const uint32_t digest[4], uint32_t key,
                   uint32_t step = 0x0139fa9bu) {
    c6_substitute(data, len, key, digest[2], 0x7e);
    uint32_t fk[4] = {directory ^ digest[0], (directory + 0x11003322u) ^ digest[1], directory ^ digest[2],
                      (directory + 0x34216785u) ^ digest[3]};
    uint32_t seed = 0x2a65cb4fu;
    int flag = 0;
    size_t n4 = len / 4;
    for (size_t n = 0; n < n4; ++n) {
        uint8_t* p = data + n * 4;
        uint32_t v = rotl((rd32(p) ^ fk[flag]) - seed, 2) + 0x37a19e8bu;
        wr32(p, v);
        seed -= step;
        flag = (flag + 1) & 3;
    }
    for (size_t i = n4 * 4; i < len; ++i) {
        data[i] = (uint8_t)((data[i] ^ (uint8_t)(fk[flag] >> 4)) + 3);
        flag = (flag + 1) & 3;
    }
}

void c6_resource_decrypt(uint8_t* data, size_t len, const uint32_t digest[4], const uint8_t table[256],
                         const uint32_t base[16], uint32_t seed) {
    uint32_t dec[16], dec_shr[16];
    for (int i = 0; i < 16; ++i) dec[i] = base[i] ^ seed;
    for (int i = 0; i < 16; ++i) dec_shr[i] = dec[(i + 10) & 15] >> 1;
    uint32_t key = 0x2748c39eu;
    size_t n64 = len / 64;
    for (size_t b = 0; b < n64; ++b) {
        uint8_t* blk = data + b * 64;
        for (int i = 0; i < 16; ++i) {
            uint8_t* p = blk + i * 4;
            uint32_t raw = rd32(p);
            uint32_t v = ((dec_shr[i] ^ dec[(key >> 6) & 15] ^ raw) - seed) ^ digest[key & 3];
            wr32(p, v);
            key = key + seed + v;
        }
    }
    size_t off = n64 * 64;
    size_t nw = (len - off) / 4;
    for (size_t i = 0; i < nw; ++i) {
        uint8_t* p = data + off + i * 4;
        uint32_t raw = rd32(p);
        uint32_t v = ((dec_shr[i] ^ dec[(key >> 6) & 15] ^ raw) - seed) ^ digest[key & 3];
        wr32(p, v);
        key = key + seed + v;
    }
    for (size_t i = off + nw * 4; i < len; ++i) data[i] = table[data[i] ^ 0xae];
}


bool CpzArchive::open(const std::string& path, std::string* err, const Cpz7Params& p7) {
    close();
    fp_ = open_file_utf8(path, "rb");
    if (!fp_) { if (err) *err = "cannot open " + path; return false; }
    fseek64(fp_, 0, SEEK_END);
    int64_t file_len = ftell64(fp_);
    fseek64(fp_, 0, SEEK_SET);
    uint8_t hb[0x48] = {0};
    size_t got = fread(hb, 1, 0x48, fp_);
    if (file_len < 0x10 || got < 0x10) { if (err) *err = "short header"; close(); return false; }
    if (memcmp(hb, "CPZ1", 4) == 0) {
        // ---- CPZ1（2004 CVNS）：16 字节明文头 + 平坦索引 + 逐字节 cipher，无校验和 ----
        legacy_ver_ = 1;
        hdr_.version = 1;
        uint32_t file_count = rd32(hb + 4);
        uint32_t index_bytes = rd32(hb + 8);
        uint64_t data_offset = 16ull + index_bytes;
        if (data_offset > (uint64_t)file_len || (uint64_t)file_count * 25 > (uint64_t)index_bytes || index_bytes > (1u << 30)) {
            if (err) *err = "bad CPZ1 header";
            close();
            return false;
        }
        fseek64(fp_, 16, SEEK_SET);
        std::vector<uint8_t> idx(index_bytes);
        if (index_bytes && fread(idx.data(), 1, index_bytes, fp_) != index_bytes) {
            if (err) *err = "short CPZ1 index";
            close();
            return false;
        }
        cpz1_crypt(idx.data(), idx.size());
        if (!parse_flat_records(idx.data(), idx.size(), file_count, data_offset, (uint64_t)file_len, 0, dirs_)) {
            if (err) *err = "bad CPZ1 index";
            close();
            return false;
        }
        hdr_.dir_count = 1;
        return true;
    }
    if (memcmp(hb, "CPZ2", 4) == 0) {
        // ---- CPZ2（2005-2009 CVNS）：20 字节头（字段掩码/索引校验和/索引密钥）+ 平坦索引 ----
        legacy_ver_ = 2;
        hdr_.version = 2;
        uint32_t file_count = rd32(hb + 4) ^ 0xe47c59f3u;
        uint32_t index_bytes = rd32(hb + 8) ^ 0x3f71de2au;
        uint32_t index_checksum_raw = rd32(hb + 12);
        uint32_t index_key = rd32(hb + 16) ^ (0x77777777u ^ 0x37a9f45bu);
        uint64_t data_offset = 20ull + index_bytes;
        if (data_offset > (uint64_t)file_len || (uint64_t)file_count * 25 > (uint64_t)index_bytes || index_bytes > (1u << 30)) {
            if (err) *err = "bad CPZ2 header";
            close();
            return false;
        }
        fseek64(fp_, 20, SEEK_SET);
        std::vector<uint8_t> idx(index_bytes);
        if (index_bytes && fread(idx.data(), 1, index_bytes, fp_) != index_bytes) {
            if (err) *err = "short CPZ2 index";
            close();
            return false;
        }
        if (cpz3_checksum(idx.data(), idx.size()) != index_checksum_raw) {
            if (err) *err = "CPZ2 index checksum mismatch";
            close();
            return false;
        }
        cpz2_crypt(idx.data(), idx.size(), index_key);
        if (!parse_flat_records(idx.data(), idx.size(), file_count, data_offset, (uint64_t)file_len, 0x796c3afdu, dirs_)) {
            if (err) *err = "bad CPZ2 index";
            close();
            return false;
        }
        hdr_.dir_count = 1;
        return true;
    }
    if (memcmp(hb, "CPZ3", 4) == 0) {
        // ---- CPZ3（2007-2008 CVNS）：20 字节头 + 平坦索引（与 CPZ2 同结构，不同掩码/表）----
        legacy_ver_ = 3;
        hdr_.version = 3;
        uint32_t file_count = rd32(hb + 4) ^ 0x5e9c4f37u;
        uint32_t index_bytes = rd32(hb + 8) ^ 0xf32aed17u;
        uint32_t index_checksum_raw = rd32(hb + 12);
        uint32_t index_key = rd32(hb + 16) ^ (0xddddddddu ^ 0x7bf4a539u);
        uint64_t data_offset = 20ull + index_bytes;
        if (data_offset > (uint64_t)file_len || (uint64_t)file_count * 25 > (uint64_t)index_bytes || index_bytes > (1u << 30)) {
            if (err) *err = "bad CPZ3 header";
            close();
            return false;
        }
        fseek64(fp_, 20, SEEK_SET);
        std::vector<uint8_t> idx(index_bytes);
        if (index_bytes && fread(idx.data(), 1, index_bytes, fp_) != index_bytes) {
            if (err) *err = "short CPZ3 index";
            close();
            return false;
        }
        if (cpz3_checksum(idx.data(), idx.size()) != index_checksum_raw) {
            if (err) *err = "CPZ3 index checksum mismatch";
            close();
            return false;
        }
        cpz3_crypt(idx.data(), idx.size(), index_key);
        if (!parse_flat_records(idx.data(), idx.size(), file_count, data_offset, (uint64_t)file_len, 0xc7f5da63u, dirs_)) {
            if (err) *err = "bad CPZ3 index";
            close();
            return false;
        }
        hdr_.dir_count = 1;
        return true;
    }
    if (memcmp(hb, "CPZ5", 4) != 0 && memcmp(hb, "CPZ6", 4) != 0 && memcmp(hb, "CPZ7", 4) != 0) {
        if (err) *err = "not CPZ";
        close();
        return false;
    }
    if (memcmp(hb, "CPZ7", 4) == 0) {
        // ---- CPZ7（cmvs-rs format/cpz/cpz7.rs 移植；AOITORI 参数全 0）----
        cpz6_ = true;
        cpz7_ = true;
        hdr_.version = 7;
        uint32_t dir_count = rd32(hb + 4) ^ 0xfe3a53dau;
        uint32_t dir_bytes = rd32(hb + 8) ^ 0x37f298e8u;
        uint32_t file_bytes = rd32(hb + 12) ^ 0x7a6f3a2du;
        uint32_t enc_mode = rd32(hb + 52) ^ 0xfb73a956u;
        uint32_t key_block_len = rd32(hb + 64) ^ 0x65ef99f3u;
        uint64_t data_off = 72ull + (uint64_t)dir_bytes + (uint64_t)file_bytes + (uint64_t)key_block_len;
        if (enc_mode > 1 || key_block_len < 24 || data_off > (uint64_t)file_len || dir_bytes > (1u << 30) ||
            file_bytes > (1u << 30) || (uint64_t)dir_count * 17 > (uint64_t)dir_bytes) {
            if (err) *err = "bad CPZ7 header";
            close();
            return false;
        }
        c6_enc_mode_ = enc_mode;
        // Keys::from_header_v7
        static const uint32_t masks[4] = {0x43de7c1au, 0xcc65f416u, 0xd016a93du, 0x97a3ba9bu};
        uint32_t input[4];
        for (int i = 0; i < 4; ++i) input[i] = rd32(hb + 32 + 4 * i) ^ masks[i];
        static const uint32_t init7[4] = {0xc74a2b02u, 0xe7c8ab8fu, 0x38bebc4eu, 0x7531a4c3u};
        uint32_t st[4];
        c6_custom_digest(input, init7, st);
        c6_digest_[0] = st[2] ^ 0x53a76d2eu;
        c6_digest_[1] = st[1] + 0x5bb17fdau;
        c6_digest_[2] = st[0] + 0x6853e14du;
        c6_digest_[3] = st[3] ^ 0xf5c6a9a3u;
        c6_key_ = rd32(hb + 48) ^ 0xae7d39b7u;
        c6_seed_ = rotr(rd32(hb + 56) ^ 0x37acf832u, 5) * 0x7da8f173u + 0x13712765u;
        c6_seed_ += p7.seed_add;
        cpz7_params_ = p7;
        c6_dircount_ = dir_count;
        c6_table(c6_digest_[3], c6_key_, c6_table_);
        uint8_t kb[64];
        uint8_t shift_byte = (uint8_t)(c6_digest_[1] >> 2);
        for (int i = 0; i < 64; ++i) kb[i] = (uint8_t)(shift_byte ^ c6_table_[kC6TableBytes[i]]);
        for (int i = 0; i < 16; ++i) c6_base_[i] = rd32(kb + 4 * i);

        std::vector<uint8_t> idx((size_t)dir_bytes + (size_t)file_bytes + (size_t)key_block_len);
        if (!idx.empty() && fread(idx.data(), 1, idx.size(), fp_) != idx.size()) {
            if (err) *err = "short CPZ7 index";
            close();
            return false;
        }
        size_t index_bytes = (size_t)dir_bytes + (size_t)file_bytes;
        const uint8_t* kbk = idx.data() + index_bytes;
        uint32_t keylen = rd32(kbk + 16);
        if (keylen < 0x3ffu || keylen > 65536u) {
            if (err) *err = "bad CPZ7 key block";
            close();
            return false;
        }
        // Huffman 解包 index_key（key_block[24..] 为位流，bit 读取时按 4 字节 xor 掩码）
        struct C7Bits {
            const uint8_t* bytes;
            size_t len;
            size_t bit;
            uint8_t xr[4];
        };
        C7Bits bits{kbk + 24, (size_t)key_block_len - 24, 0, {kbk[20], kbk[21], kbk[22], kbk[23]}};
        auto getbits = [&bits](int count) -> int {
            int value = 0;
            for (int k = 0; k < count; ++k) {
                size_t at = bits.bit >> 3;
                if (at >= bits.len) return -1;
                uint8_t byte = bits.bytes[at];
                value = (value << 1) | (int)(((byte ^ bits.xr[at & 3]) >> (bits.bit & 7)) & 1);
                ++bits.bit;
            }
            return value;
        };
        std::vector<uint16_t> nodes;  // 每节点 2 个子节点（扁平化：nodes[2*i], nodes[2*i+1]）
        std::function<int()> build_tree = [&]() -> int {
            int b = getbits(1);
            if (b < 0) return -1;
            if (b == 0) return getbits(8);
            if (nodes.size() / 2 >= 255) return -1;
            size_t at = nodes.size() / 2;
            nodes.push_back(0);
            nodes.push_back(0);
            int l = build_tree();
            if (l < 0) return -1;
            int r = build_tree();
            if (r < 0) return -1;
            nodes[2 * at] = (uint16_t)l;
            nodes[2 * at + 1] = (uint16_t)r;
            return (int)at + 256;
        };
        int root = build_tree();
        if (root < 0) {
            if (err) *err = "bad CPZ7 huffman tree";
            close();
            return false;
        }
        std::vector<uint8_t> ikey(keylen);
        for (uint32_t i = 0; i < keylen; ++i) {
            int sym = root;
            while (sym >= 256) {
                int bit = getbits(1);
                if (bit < 0) { if (err) *err = "truncated CPZ7 key stream"; close(); return false; }
                sym = nodes[2 * (size_t)(sym - 256) + bit];
            }
            ikey[i] = (uint8_t)sym;
        }
        for (size_t i = 0; i < index_bytes; ++i) idx[i] ^= ikey[(i + 3) % 0x3ff];
        // outer_index_v7（尾字节 shift 用 length-i 倒数计数）
        {
            uint32_t key = c6_key_ ^ 0x3795b39au;
            uint32_t table[24];
            for (int i = 0; i < 24; ++i) table[i] = rd32(kC6TableBytes + 4 * i) - key;
            int shift = (int)(((key ^ (key >> 8) ^ (key >> 16) ^ (key >> 24) ^ 0xfffffffbu) & 15) + 7);
            int flag = 5;
            size_t n4 = index_bytes / 4;
            for (size_t n = 0; n < n4; ++n) {
                uint8_t* p = idx.data() + n * 4;
                uint32_t v = rotr((rd32(p) ^ table[flag]) + 0x784c5062u, shift) + 0x01010101u;
                wr32(p, v);
                flag = (flag + 1) % 24;
            }
            for (size_t i = n4 * 4; i < index_bytes; ++i) {
                int sh = (int)(index_bytes - i);
                idx[i] = (uint8_t)((idx[i] ^ ((table[flag] >> (4 * sh)) & 0xff)) - 0x7d);
                flag = (flag + 1) % 24;
            }
        }
        uint8_t* dirs = idx.data();
        uint8_t* files = idx.data() + dir_bytes;
        c6_dir_index(dirs, dir_bytes, c6_digest_, c6_key_, p7.directory_step_xor ^ 0x10fb562au);
        struct D7 { uint32_t count, offset, key; std::string name; };
        std::vector<D7> ds;
        size_t off = 0;
        for (uint32_t i = 0; i < dir_count; ++i) {
            if (off + 16 > dir_bytes) { if (err) *err = "bad CPZ7 dir"; close(); return false; }
            uint32_t rl = rd32(dirs + off);
            if (rl < 17 || off + rl > dir_bytes) { if (err) *err = "bad CPZ7 dir record"; close(); return false; }
            D7 d;
            d.count = rd32(dirs + off + 4);
            d.offset = rd32(dirs + off + 8);
            d.key = rd32(dirs + off + 12);
            size_t ne = off + 16;
            while (ne < off + rl && dirs[ne] != 0) ++ne;
            d.name.assign((const char*)dirs + off + 16, ne - (off + 16));
            ds.push_back(std::move(d));
            off += rl;
        }
        if (off != dir_bytes) { if (err) *err = "bad CPZ7 dir size"; close(); return false; }
        for (size_t di = 0; di < ds.size(); ++di) {
            uint32_t start = ds[di].offset;
            uint32_t end = (di + 1 < ds.size()) ? ds[di + 1].offset : file_bytes;
            if (start > end || end > file_bytes || (uint64_t)ds[di].count * 29 > (uint64_t)(end - start)) {
                if (err) *err = "bad CPZ7 file index";
                close();
                return false;
            }
            uint8_t* block = files + start;
            size_t blen = (size_t)(end - start);
            c6_file_index(block, blen, ds[di].key, c6_digest_, c6_key_, p7.file_step_xor ^ 0x0139fa9bu);
            CpzDir cd;
            cd.name = ds[di].name;
            cd.key = ds[di].key;
            size_t co = 0;
            for (uint32_t j = 0; j < ds[di].count; ++j) {
                if (co + 29 > blen) { if (err) *err = "bad CPZ7 entry"; close(); return false; }
                uint32_t rl = rd32(block + co);
                if (rl < 29 || co + rl > blen) { if (err) *err = "bad CPZ7 entry record"; close(); return false; }
                CpzEntry e;
                size_t ne = co + 28;
                while (ne < co + rl && block[ne] != 0) ++ne;
                e.name.assign((const char*)block + co + 28, ne - (co + 28));
                uint64_t rel = (uint64_t)rd32(block + co + 4) | ((uint64_t)rd32(block + co + 8) << 32);
                e.size = rd32(block + co + 12);
                e.checksum = rd32(block + co + 20);
                e.ekey = rd32(block + co + 24);
                e.dkey = ds[di].key;
                e.offset = data_off + rel;
                e.dir = cd.name;
                if (e.offset + (uint64_t)e.size > (uint64_t)file_len) { if (err) *err = "CPZ7 entry out of range"; close(); return false; }
                cd.files.push_back(std::move(e));
                co += rl;
            }
            if (co != blen) { if (err) *err = "bad CPZ7 file count"; close(); return false; }
            dirs_.push_back(std::move(cd));
        }
        return true;
    }
    if (memcmp(hb, "CPZ6", 4) == 0) {
        fseek64(fp_, 0x40, SEEK_SET);  // 头部多读了 8 字节（兼容 CPZ7），CPZ5/6 索引从 64 开始
        cpz6_ = true;
        hdr_.version = 6;
        uint32_t dir_count = rd32(hb + 4) ^ 0xfe3a53dau;
        uint32_t dir_bytes = rd32(hb + 8) ^ 0x37f298e8u;
        uint32_t file_bytes = rd32(hb + 12) ^ 0x7a6f3a2du;
        uint32_t enc_mode = rd32(hb + 52) ^ 0xfb73a956u;
        uint64_t data_off = 64ull + (uint64_t)dir_bytes + (uint64_t)file_bytes;
        if (enc_mode != 1 || data_off > (uint64_t)file_len || dir_bytes > (1u << 30) || file_bytes > (1u << 30) ||
            (uint64_t)dir_count * 17 > (uint64_t)dir_bytes) {
            if (err) *err = "bad CPZ6 header";
            close();
            return false;
        }
        static const uint32_t masks[4] = {0x43de7c1au, 0xcc65f416u, 0xd016a93du, 0x97a3ba9bu};
        uint32_t input[4];
        for (int i = 0; i < 4; ++i) input[i] = rd32(hb + 32 + 4 * i) ^ masks[i];
        uint32_t hash[4];
        c6_digest(input, hash);
        std::swap(hash[0], hash[2]);
        std::swap(hash[2], hash[3]);
        hash[0] ^= 0x45a76c2fu;
        hash[1] -= 0x5ba17fcbu;
        hash[2] ^= 0x79abe8adu;
        hash[3] -= 0x1c08561bu;
        c6_key_ = rd32(hb + 48) ^ 0xae7d39b7u;
        c6_seed_ = rotr(rd32(hb + 56) ^ 0x37acf832u, 5) * 0x7da8f173u + 0x13712765u;
        for (int i = 0; i < 4; ++i) c6_digest_[i] = hash[i];
        c6_dircount_ = dir_count;
        c6_table(c6_digest_[3], c6_key_, c6_table_);
        uint8_t key_bytes[64];
        uint8_t shift_byte = (uint8_t)(c6_digest_[1] >> 2);
        for (int i = 0; i < 64; ++i) key_bytes[i] = (uint8_t)(shift_byte ^ c6_table_[kC6TableBytes[i]]);
        for (int i = 0; i < 16; ++i) c6_base_[i] = rd32(key_bytes + 4 * i);

        std::vector<uint8_t> idx((size_t)dir_bytes + (size_t)file_bytes);
        if (!idx.empty() && fread(idx.data(), 1, idx.size(), fp_) != idx.size()) {
            if (err) *err = "short CPZ6 index";
            close();
            return false;
        }
        c6_outer_index(idx.data(), idx.size(), c6_key_);
        uint8_t* dirs = idx.data();
        uint8_t* files = idx.data() + dir_bytes;
        c6_dir_index(dirs, dir_bytes, c6_digest_, c6_key_);

        struct D6 { uint32_t count, offset, key; std::string name; };
        std::vector<D6> ds;
        size_t off = 0;
        for (uint32_t i = 0; i < dir_count; ++i) {
            if (off + 16 > dir_bytes) { if (err) *err = "bad CPZ6 dir"; close(); return false; }
            uint32_t rl = rd32(dirs + off);
            if (rl < 17 || off + rl > dir_bytes) { if (err) *err = "bad CPZ6 dir record"; close(); return false; }
            D6 d;
            d.count = rd32(dirs + off + 4);
            d.offset = rd32(dirs + off + 8);
            d.key = rd32(dirs + off + 12);
            size_t ne = off + 16;
            while (ne < off + rl && dirs[ne] != 0) ++ne;
            d.name.assign((const char*)dirs + off + 16, ne - (off + 16));
            ds.push_back(std::move(d));
            off += rl;
        }
        if (off != dir_bytes) { if (err) *err = "bad CPZ6 dir size"; close(); return false; }
        for (size_t di = 0; di < ds.size(); ++di) {
            uint32_t start = ds[di].offset;
            uint32_t end = (di + 1 < ds.size()) ? ds[di + 1].offset : file_bytes;
            if (start > end || end > file_bytes || (uint64_t)ds[di].count * 25 > (uint64_t)(end - start)) {
                if (err) *err = "bad CPZ6 file index";
                close();
                return false;
            }
            uint8_t* block = files + start;
            size_t blen = (size_t)(end - start);
            c6_file_index(block, blen, ds[di].key, c6_digest_, c6_key_, p7.file_step_xor ^ 0x0139fa9bu);
            CpzDir cd;
            cd.name = ds[di].name;
            cd.key = ds[di].key;
            size_t co = 0;
            for (uint32_t j = 0; j < ds[di].count; ++j) {
                if (co + 25 > blen) { if (err) *err = "bad CPZ6 entry"; close(); return false; }
                uint32_t rl = rd32(block + co);
                if (rl < 25 || co + rl > blen) { if (err) *err = "bad CPZ6 entry record"; close(); return false; }
                CpzEntry e;
                size_t ne = co + 24;
                while (ne < co + rl && block[ne] != 0) ++ne;
                e.name.assign((const char*)block + co + 24, ne - (co + 24));
                uint64_t rel = (uint64_t)rd32(block + co + 4) | ((uint64_t)rd32(block + co + 8) << 32);
                e.size = rd32(block + co + 12);
                e.checksum = rd32(block + co + 16);
                e.ekey = rd32(block + co + 20);
                e.dkey = ds[di].key;
                e.offset = data_off + rel;
                e.dir = cd.name;
                if (e.offset + (uint64_t)e.size > (uint64_t)file_len) { if (err) *err = "CPZ6 entry out of range"; close(); return false; }
                cd.files.push_back(std::move(e));
                co += rl;
            }
            if (co != blen) { if (err) *err = "bad CPZ6 file count"; close(); return false; }
            dirs_.push_back(std::move(cd));
        }
        return true;
    }
    // ---- CPZ5（打包模式 5..9 自动探测；cmvs-rs cpz5.rs 移植）----
    legacy_ver_ = 5;
    hdr_.version = 5;
    fseek64(fp_, 0x40, SEEK_SET);
    hdr_.dir_count = (-0x1C5AC27) ^ (uint32_t)(int32_t)rd32(hb + 4);
    hdr_.dir_entries_size = 0x37F298E7 ^ rd32(hb + 8);
    hdr_.file_entries_size = 0x7A6F3A2C ^ rd32(hb + 0x0C);
    hdr_.master_key = 0xAE7D39BF ^ rd32(hb + 0x30);
    hdr_.is_encrypted = 0xFB73A955 ^ rd32(hb + 0x34);
    hdr_.cmvs_md5[0] = 0x43DE7C19 ^ rd32(hb + 0x20);
    hdr_.cmvs_md5[1] = 0xCC65F415 ^ rd32(hb + 0x24);
    hdr_.cmvs_md5[2] = 0xD016A93C ^ rd32(hb + 0x28);
    hdr_.cmvs_md5[3] = 0x97A3BA9A ^ rd32(hb + 0x2C);
    uint32_t index_size = hdr_.dir_entries_size + hdr_.file_entries_size;
    if (index_size > (1u << 30)) { if (err) *err = "bad CPZ5 index size"; close(); return false; }
    std::vector<uint8_t> enc_index(index_size);
    if (index_size && fread(enc_index.data(), 1, index_size, fp_) != index_size) {
        if (err) *err = "short index";
        close();
        return false;
    }
    uint32_t MK = hdr_.master_key;
    uint32_t dir_count = hdr_.dir_count, dir_size = hdr_.dir_entries_size, file_size = hdr_.file_entries_size;
    uint64_t base = 0x40 + index_size;

    static const int kModes[5] = {9, 8, 7, 6, 5};
    bool ok = false;
    for (int mi = 0; mi < 5 && !ok; ++mi) {
        int mode = kModes[mi];
        std::vector<uint8_t> index = enc_index;
        uint32_t cmvs[4];
        cpz5_digest(mode, hdr_.cmvs_md5, cmvs);
        uint32_t factor = (mode == 9) ? 0x1A740235u : 0x1A743125u;
        decrypt_index_stage1(index.data(), index.size(), MK ^ 0x3795B39A, mode == 9 ? 0x73 : 0x79,
                             mode >= 8 ? reinterpret_cast<const uint8_t*>(kSecret) : kC6TableBytes);
        Decoder dec;
        dec.init(MK, cmvs[1], factor);
        dec.decode(index.data(), (int)dir_size, 0x3A);
        uint32_t key[4] = {
            cmvs[0] ^ (MK + 0x76A3BF29),
            cmvs[1] ^ MK,
            cmvs[2] ^ (MK + 0x10000000),
            cmvs[3] ^ MK,
        };
        decrypt_index_directory(index.data(), dir_size, key, 0);
        int32_t ds0 = (int32_t)rd32(index.data());
        if (std::getenv("VG_TRACE_CPZ"))
            std::fprintf(stderr, "[cpz5] mode=%d cmvs=%08x,%08x,%08x,%08x ds0=%d head=%02x %02x %02x %02x\n", mode,
                         cmvs[0], cmvs[1], cmvs[2], cmvs[3], ds0, index[0], index[1], index[2], index[3]);
        if (ds0 < 0x11 || ds0 > 0x400) continue;
        dec.init(MK, cmvs[2], factor);

        std::vector<CpzDir> dirs;
        size_t dir_offset = 0;
        bool good = true;
        for (uint32_t di = 0; di < dir_count && good; ++di) {
            if (dir_offset + 0x10 > dir_size) { good = false; break; }
            int32_t dsz = (int32_t)rd32(index.data() + dir_offset);
            int32_t file_count = (int32_t)rd32(index.data() + dir_offset + 4);
            int32_t ent_off = (int32_t)rd32(index.data() + dir_offset + 8);
            uint32_t dir_key = rd32(index.data() + dir_offset + 0xC);
            if (dsz <= 0 || dir_offset + dsz > dir_size || file_count < 0 || file_count > 1000000 || ent_off < 0) {
                good = false;
                break;
            }
            size_t name_end = dir_offset + 0x10;
            while (name_end < dir_offset + dsz && index[name_end] != 0) ++name_end;
            std::string dir_name((const char*)index.data() + dir_offset + 0x10, name_end - dir_offset - 0x10);

            int32_t nxt = (di + 1 == dir_count) ? (int32_t)file_size : (int32_t)rd32(index.data() + dir_offset + dsz + 8);
            int32_t cur_size = nxt - ent_off;
            size_t cur = dir_size + ent_off;
            if (cur_size < 0 || cur + cur_size > index.size() || (cur_size == 0 && file_count > 0)) { good = false; break; }
            dec.decode(index.data() + cur, cur_size, 0x7E);
            for (int j = 0; j < 4; ++j) key[j] = cmvs[j] ^ (dir_key + kDirKeyAdd[j]);
            decrypt_index_entry(index.data(), cur, cur_size, key, kIndexSeed, 0);

            CpzDir cd;
            cd.name = dir_name;
            cd.key = dir_key;
            size_t c = cur;
            for (int32_t j = 0; j < file_count; ++j) {
                if (c + 0x18 > cur + cur_size) break;
                int32_t esize = (int32_t)rd32(index.data() + c);
                if (esize <= 0 || c + esize > cur + cur_size) break;
                size_t nend = c + 0x18;
                while (nend < c + esize && index[nend] != 0) ++nend;
                CpzEntry e;
                e.name.assign((const char*)index.data() + c + 0x18, nend - c - 0x18);
                e.dir = dir_name;
                e.offset = rd64(index.data() + c + 4) + base;
                e.size = rd32(index.data() + c + 0xC);
                e.checksum = rd32(index.data() + c + 0x10);
                e.ekey = rd32(index.data() + c + 0x14) + dir_key;
                cd.files.push_back(std::move(e));
                c += esize;
            }
            dirs.push_back(std::move(cd));
            dir_offset += dsz;
        }
        if (!good) continue;
        dirs_ = std::move(dirs);
        memcpy(cmvs_, cmvs, sizeof(cmvs));
        cpz5_mode_ = mode;
        dec.init(cmvs_[3], MK, factor);
        memcpy(entry_table_, dec.table, 256);
        ok = true;
    }
    if (!ok) {
        if (err) *err = "index decrypt failed";
        close();
        return false;
    }
    return true;
}

bool CpzArchive::extract(const CpzEntry& e, std::vector<uint8_t>& out) const {
    if (!fp_) return false;
    out.resize(e.size);
    if (fseek64(fp_, (int64_t)e.offset, SEEK_SET) != 0) return false;
    if (e.size && fread(out.data(), 1, e.size, fp_) != e.size) return false;
    if (cpz6_ && cpz7_) {
        if (c6_enc_mode_ == 1) {
            uint32_t rk = ((c6_key_ ^ (e.dkey + e.ekey)) + c6_dircount_) ^ cpz7_params_.resource_seed_xor;
            uint32_t seed = c6_seed_ ^ (rk + 0xa3c61785u);
            c6_resource_decrypt(out.data(), out.size(), c6_digest_, c6_table_, c6_base_, seed);
        }
    } else if (cpz6_) {
        uint32_t s = (c6_key_ ^ (e.dkey + e.ekey)) + c6_dircount_ + 0xa3d61785u;
        uint32_t seed = c6_seed_ ^ s;
        c6_resource_decrypt(out.data(), out.size(), c6_digest_, c6_table_, c6_base_, seed);
    } else if (legacy_ver_ == 1) {
        cpz1_crypt(out.data(), out.size());
    } else if (legacy_ver_ == 2) {
        cpz2_crypt(out.data(), out.size(), e.ekey);
    } else if (legacy_ver_ == 3) {
        cpz3_crypt(out.data(), out.size(), e.ekey);
    } else {
        if (hdr_.is_encrypted) {  // encryption_mode=0：资源不加密
            uint32_t k = (((hdr_.master_key ^ e.ekey) + hdr_.dir_count) - kEntrySubKey);
            bool mode9 = cpz5_mode_ == 9;
            const uint8_t* tb = cpz5_mode_ >= 8 ? reinterpret_cast<const uint8_t*>(kSecret) : kC6TableBytes;
            decrypt_entry(out.data(), out.size(), cmvs_, k, entry_table_, tb, mode9 ? 0x2547B39Eu : 0x2547A39Eu,
                          mode9 ? 0xCB : 0xBC);
        }
    }
    if (out.size() > 0x30 && memcmp(out.data(), "PS2A", 4) == 0) {
        // 只有压缩存储的 PS2A（声明解压后长度 > 实际长度且 comp < dec）才做 decrypt_ps2 + LZSS；
        // 未压缩条目（如合成/特殊包）直接使用
        uint32_t comp = rd32(out.data() + 0x24), dec = rd32(out.data() + 0x28);
        if (dec > 0 && (uint64_t)0x30 + dec > out.size() && comp < dec) {
            decrypt_ps2(out.data(), out.size());
            std::vector<uint8_t> unpacked;
            if (!unpack_lzss_ps2(out, unpacked)) return false;
            out.swap(unpacked);
        }
    } else if (out.size() > 0x30 && memcmp(out.data(), "PSS0", 4) == 0) {
        // CVNS PSS0 与 PS2A 共用 LZSS 布局，但 PSS0 不应用 decrypt_ps2 字节变换。
        uint32_t comp = rd32(out.data() + 0x24), dec = rd32(out.data() + 0x28);
        if (dec > 0 && (uint64_t)0x30 + dec > out.size() && comp < dec) {
            std::vector<uint8_t> unpacked;
            if (!unpack_lzss_ps2(out, unpacked)) return false;
            out.swap(unpacked);
        }
    } else if (out.size() > 0x40 && memcmp(out.data(), "PB3B", 4) == 0) {
        decrypt_pb3(out.data(), out.size());
    }
    return true;
}

bool CpzArchive::extract_by_name(const std::string& name, std::vector<uint8_t>& out) const {
    const CpzEntry* e = find(name);
    if (!e) return false;
    return extract(*e, out);
}


// ================= PKP 容器（raw deflate；记录 0xB0 字节：+0x0C offset / +0x10 usize / +0x14 csize / +0x3C UTF-16LE 名字） =================
PkpArchive::~PkpArchive() { close(); }

void PkpArchive::close() {
    if (fp_) { fclose(fp_); fp_ = nullptr; }
    entries_.clear();
}

bool PkpArchive::open(const std::string& path, std::string* err) {
    close();
    fp_ = open_file_utf8(path, "rb");
    if (!fp_) { if (err) *err = "cannot open " + path; return false; }
    uint8_t hdr[12];
    if (fread(hdr, 1, 12, fp_) != 12 || memcmp(hdr, "PKP", 3) != 0) {
        if (err) *err = "not PKP";
        close();
        return false;
    }
    uint32_t count = rd32(hdr + 8);
    if (count == 0 || count > 100000) { if (err) *err = "bad PKP count"; close(); return false; }
    std::vector<uint8_t> recs((size_t)count * 0xb0);
    fseek64(fp_, 0, SEEK_SET);
    if (fread(recs.data(), 1, recs.size(), fp_) != recs.size()) { if (err) *err = "short PKP index"; close(); return false; }
    fseek64(fp_, 0, SEEK_END);
    int64_t file_len = ftell64(fp_);
    if (file_len < 0) { if (err) *err = "PKP size query failed"; close(); return false; }
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* r = recs.data() + (size_t)i * 0xb0;
        PkpEntry e;
        e.offset = rd32(r + 0x0c);
        e.usize = rd32(r + 0x10);
        e.csize = rd32(r + 0x14);
        std::string nm;
        for (int k = 0; k < 0x60 / 2; ++k) {
            uint16_t ch = (uint16_t)(r[0x3c + k * 2] | (r[0x3c + k * 2 + 1] << 8));
            if (!ch) break;
            if (ch < 0x80) nm.push_back((char)ch);
            else if (ch < 0x800) { nm.push_back((char)(0xC0 | (ch >> 6))); nm.push_back((char)(0x80 | (ch & 0x3F))); }
            else { nm.push_back((char)(0xE0 | (ch >> 12))); nm.push_back((char)(0x80 | ((ch >> 6) & 0x3F))); nm.push_back((char)(0x80 | (ch & 0x3F))); }
        }
        e.name = nm;
        if (e.name.empty() || (uint64_t)e.offset + e.csize > (uint64_t)file_len) continue;
        entries_.push_back(std::move(e));
    }
    return !entries_.empty();
}

const PkpEntry* PkpArchive::find(const std::string& name) const {
    for (const auto& e : entries_)
        if (e.name == name) return &e;
    return nullptr;
}

bool PkpArchive::extract(const PkpEntry& e, std::vector<uint8_t>& out, bool ps2_unpack) const {
    if (!fp_ || e.csize == 0 || e.csize > (1u << 30)) return false;
    std::vector<uint8_t> comp(e.csize);
    if (fseek64(fp_, (int64_t)e.offset, SEEK_SET) != 0) return false;
    if (fread(comp.data(), 1, comp.size(), fp_) != comp.size()) return false;
    // raw deflate 解压
    mz_stream st;
    std::memset(&st, 0, sizeof(st));
    if (mz_inflateInit2(&st, -MZ_DEFAULT_WINDOW_BITS) != MZ_OK) return false;
    st.next_in = comp.data();
    st.avail_in = (unsigned)comp.size();
    out.clear();
    out.reserve(e.usize ? e.usize : 1024);
    std::vector<uint8_t> chunk(1 << 16);
    int rc = MZ_OK;
    for (;;) {
        st.next_out = chunk.data();
        st.avail_out = (unsigned)chunk.size();
        rc = mz_inflate(&st, MZ_NO_FLUSH);
        size_t got = chunk.size() - st.avail_out;
        if (got) out.insert(out.end(), chunk.data(), chunk.data() + got);
        if (rc == MZ_STREAM_END) break;
        if (rc != MZ_OK) break;
        if (st.avail_in == 0 && st.avail_out != 0) break;
    }
    mz_inflateEnd(&st);
    if (out.size() < 0x30) return false;
    if (ps2_unpack && out.size() > 0x40 && memcmp(out.data(), "PB3B", 4) == 0) {
        decrypt_pb3(out.data(), out.size());
        return true;
    }
    if (ps2_unpack && memcmp(out.data(), "PS2A", 4) == 0) {
        // PKP 里的脚本仍是「PS2A 头 + LZSS 压缩流」：先试直接解包，失败再按 CPZ 的方式先 decrypt_ps2
        uint32_t decoded = rd32(out.data() + 0x28);
        if (decoded > 0x30 && out.size() < (size_t)decoded + 0x30) {
            std::vector<uint8_t> plain = out, unpacked;
            if (unpack_lzss_ps2(plain, unpacked) && unpacked.size() == (size_t)decoded + 0x30) {
                out.swap(unpacked);
            } else {
                decrypt_ps2(plain.data(), plain.size());
                if (unpack_lzss_ps2(plain, unpacked) && unpacked.size() == (size_t)decoded + 0x30) out.swap(unpacked);
            }
        }
    }
    return true;
}

bool PkpArchive::extract_by_name(const std::string& name, std::vector<uint8_t>& out, bool ps2_unpack) const {
    const PkpEntry* e = find(name);
    if (!e) return false;
    return extract(*e, out, ps2_unpack);
}


// ================= Longinus.dat（V4 文件包：'Longinus' + 01 04 00 + mode(1) + count + count×(hash,size,offset)） =================
LonginusDat::~LonginusDat() { close(); }

void LonginusDat::close() {
    if (fp_) { fclose(fp_); fp_ = nullptr; }
    index_.clear();
}

uint32_t LonginusDat::name_hash(const std::string& name) {
    uint32_t h = 0;
    for (unsigned char ch : name) {
        if (ch >= 'a' && ch <= 'z') ch = (unsigned char)(ch - 'a' + 'A');
        h = h * 131u + ch;   // UTF-16LE 低字节
        h = h * 131u + 0u;   // 高字节（ASCII 名为 0）
    }
    return h & 0x7fffffffu;
}

bool LonginusDat::open(const std::string& path, std::string* err) {
    close();
    fp_ = open_file_utf8(path, "rb");
    if (!fp_) { if (err) *err = "cannot open " + path; return false; }
    uint8_t hdr[0x10];
    if (fread(hdr, 1, 0x10, fp_) != 0x10 || memcmp(hdr, "Longinus", 8) != 0 || hdr[8] != 1 || hdr[9] != 4 || hdr[10] != 0 ||
        hdr[11] != 1) {
        if (err) *err = "not Longinus.dat v1.4 file pack";
        close();
        return false;
    }
    uint32_t count = rd32(hdr + 12);
    if (count == 0 || count > 100000) { if (err) *err = "bad Longinus.dat count"; close(); return false; }
    std::vector<uint8_t> idx((size_t)count * 12);
    if (fread(idx.data(), 1, idx.size(), fp_) != idx.size()) { if (err) *err = "short Longinus.dat index"; close(); return false; }
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t h = rd32(idx.data() + i * 12), sz = rd32(idx.data() + i * 12 + 4), off = rd32(idx.data() + i * 12 + 8);
        index_[h] = {sz, off};
    }
    return true;
}

bool LonginusDat::find(const std::string& name) const {
    return fp_ && index_.count(name_hash(name)) != 0;
}

bool LonginusDat::extract(const std::string& name, std::vector<uint8_t>& out) const {
    if (!fp_) return false;
    auto it = index_.find(name_hash(name));
    if (it == index_.end()) return false;
    uint32_t sz = it->second.first, off = it->second.second;
    if (sz == 0 || sz > (1u << 30)) return false;
    out.resize(sz);
    if (fseek64(fp_, (int64_t)off, SEEK_SET) != 0) return false;
    if (fread(out.data(), 1, sz, fp_) != sz) return false;
    return true;
}

}  // namespace vgemu
