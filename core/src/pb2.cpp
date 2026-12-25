// VGEmu core — PB2A 图像解码（CVNS 时代 .pb2；codec 1..6：LZSS 交换平面 / 块常量+LZSS 残差 /
// JBP1 / JBP1+alpha / 4 平面 XOR 动画帧 / 命名分块）。标量单线程移植自 cmvs-rs
// crates/cmvs-core/src/format/pb2.rs、jbp1.rs（含共享的 pb3/jbpd Huffman 位流结构）。
#include "vgemu/pb2.h"
#include "vgemu/pb3.h"

#include <algorithm>
#include <cstring>
#include <vector>

namespace vgemu {
namespace {

const size_t kMaxPayload = 256ull * 1024 * 1024;
const size_t kHeaderSize = 32;

inline uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
inline uint32_t rd32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// ---------------- LZSS（2048 字节环形窗口，输出零初始化；标量精确语义） ----------------
bool lzss_prefix(const uint8_t* flags, size_t flags_len, const uint8_t* data, size_t data_len,
                 size_t expected, std::vector<uint8_t>& out, size_t* tokens_out, size_t* at_out,
                 std::string* err) {
    auto fail = [&](const char* m) { if (err) *err = m; return false; };
    if (expected > kMaxPayload) return fail("PB3 LZSS output exceeds research bounds");
    out.assign(expected, 0);
    size_t pos = 0, at = 0, flag_idx = 0, token = 0;
    while (pos < expected) {
        if (flag_idx >= flags_len) return fail("truncated PB3 LZSS flag plane");
        uint8_t flag = flags[flag_idx++];
        for (int bit = 0; bit < 8; ++bit) {
            if (pos >= expected) break;
            ++token;
            if ((flag & (128 >> bit)) == 0) {
                if (at >= data_len) return fail("truncated PB3 LZSS literal");
                out[pos++] = data[at++];
            } else {
                if (at + 2 > data_len) return fail("truncated PB3 LZSS match pair");
                uint16_t pair = rd16(data + at);
                at += 2;
                size_t offset = (size_t)(pair >> 5);
                size_t n = (size_t)(pair & 31) + 3;
                if (n > expected - pos) return fail("PB3 LZSS reference exceeds output");
                size_t distance = (size_t)(((2014u + pos) - offset) & 2047u);
                if (distance == 0) distance = 2048;
                if (distance > 2048) distance = 2048;
                if (pos >= distance) {
                    size_t start = pos - distance;
                    for (size_t k = 0; k < n; ++k) out[pos + k] = out[start + k];
                    pos += n;
                } else {
                    size_t zeros = std::min(distance - pos, n);
                    pos += zeros;
                    size_t rem = n - zeros;
                    if (rem > 0) {
                        size_t start = pos - distance;
                        for (size_t k = 0; k < rem; ++k) out[pos + k] = out[start + k];
                        pos += rem;
                    }
                }
            }
        }
    }
    if (tokens_out) *tokens_out = token;
    if (at_out) *at_out = at;
    return true;
}

// ---------------- PB2A 头 ----------------
struct Header {
    uint32_t payload_size = 0, count = 0, diff_offset = 0;
    uint16_t kind = 0, width = 0, height = 0, bpp = 0;
    uint32_t flags_offset = 0, data_offset = 0;
};

bool parse_header(const uint8_t* raw, size_t n, Header& h, std::string* err) {
    auto fail = [&](const char* m) { if (err) *err = m; return false; };
    if (n < 64 || n > kMaxPayload || std::memcmp(raw, "PB2A", 4) != 0)
        return fail("expected bounded PB2A header and key data");
    uint16_t key = rd16(raw + n - 3);
    const uint8_t* tail = raw + n - 31;
    uint8_t hdr[32];
    std::memcpy(hdr, raw, 32);
    for (int i = 0; i < 24; i += 2) {
        uint16_t v = (uint16_t)(rd16(hdr + 8 + i) ^ key);
        hdr[8 + i] = (uint8_t)(v & 0xff);
        hdr[9 + i] = (uint8_t)(v >> 8);
    }
    for (int i = 0; i < 24; ++i) hdr[8 + i] = (uint8_t)(hdr[8 + i] - tail[4 + i]);
    h.payload_size = rd32(hdr + 4);
    h.count = rd32(hdr + 8);
    h.diff_offset = rd32(hdr + 12);
    h.kind = rd16(hdr + 16);
    h.width = rd16(hdr + 18);
    h.height = rd16(hdr + 20);
    h.bpp = rd16(hdr + 22);
    h.flags_offset = rd32(hdr + 24);
    h.data_offset = rd32(hdr + 28);
    uint64_t size = (uint64_t)h.width * (uint64_t)h.height * 4;
    if (h.width == 0 || h.height == 0 || size > kMaxPayload)
        return fail("PB2 dimensions exceed research bounds");
    return true;
}

// ---------------- 共享 Huffman/位流（与 cmv.cpp 中的 jbpd 实现一致） ----------------
struct Bits {
    const uint8_t* data = nullptr;
    size_t len = 0, next = 0;
    uint64_t buffer = 0;
    uint32_t count = 0;
    Bits(const uint8_t* d, size_t n) : data(d), len(n) {}
    void refill_tail() {
        while (count <= 56) {
            uint8_t byte = next < len ? data[next] : 0;
            buffer |= (uint64_t)byte << count;
            ++next;
            count += 8;
        }
    }
    void ensure(uint32_t min_bits) {
        if (count < min_bits) {
            if (len > next && len - next >= 8) {
                uint64_t word = 0;
                for (int i = 0; i < 8; ++i) word |= (uint64_t)data[next + (size_t)i] << (8 * i);
                buffer |= word << count;
                uint32_t taken = (64 - count) >> 3;
                next += taken;
                count += taken << 3;
            } else {
                refill_tail();
            }
        }
    }
    uint64_t peek() const { return buffer; }
    void consume(uint32_t n) { buffer >>= n; count -= n; }
    bool check() const {
        size_t consumed = next * 8 > count ? next * 8 - count : 0;
        return consumed <= len * 8;
    }
    int run_selector_ready() {
        uint32_t ones = 0;
        while (ones < 16 && ((buffer >> ones) & 1)) ++ones;
        consume(ones == 16 ? 16 : ones + 1);
        return ones < 16 ? (int)ones : -1;
    }
    int16_t signed_ready(int n) {
        if (n == 0) return 0;
        uint16_t low = (uint16_t)buffer;
        uint16_t rev = 0;
        for (int i = 0; i < 16; ++i) rev = (uint16_t)((rev << 1) | ((low >> i) & 1));
        consume((uint32_t)n);
        int32_t v = (int32_t)(rev >> (16 - n));
        int32_t neg_mask = ~((int32_t)(int16_t)rev >> 15);
        return (int16_t)(v - (((1 << n) - 1) & neg_mask));
    }
};

inline int16_t signed_from_lsb(uint32_t raw_lsb, uint32_t width) {
    uint32_t raw_msb = 0;
    for (uint32_t i = 0; i < width; ++i) raw_msb = (raw_msb << 1) | ((raw_lsb >> i) & 1);
    uint32_t half = 1u << (width - 1);
    if (raw_msb < half) return (int16_t)((int32_t)raw_msb - (1 << width) + 1);
    return (int16_t)raw_msb;
}

struct Tree {
    uint8_t children[31][2] = {};
    bool build(const uint8_t* data, size_t len, std::string* err) {
        uint32_t weights[31] = {};
        bool active[31] = {};
        size_t leaf_count = std::min<size_t>(len / 4, 16);
        for (size_t i = 0; i < leaf_count; ++i) {
            weights[i] = rd32(data + i * 4);
            active[i] = true;
        }
        int count = (int)leaf_count;
        for (int it = 0; it < 15; ++it) {
            int a = -1, b = -1;
            for (int i = 0; i < count; ++i) {
                if (!active[i]) continue;
                uint32_t w = weights[i];
                if (a < 0 || w < weights[a]) { b = a; a = i; }
                else if (b < 0 || w < weights[b]) { b = i; }
            }
            if (a < 0 || b < 0) { if (err) *err = "JBP Huffman tree has too few leaves"; return false; }
            uint64_t sum = (uint64_t)weights[a] + weights[b];
            if (sum >= 2099999999ull) { if (err) *err = "JBP Huffman frequencies overflow"; return false; }
            active[a] = active[b] = false;
            weights[count] = (uint32_t)sum;
            active[count] = true;
            children[count][0] = (uint8_t)a;
            children[count][1] = (uint8_t)b;
            ++count;
        }
        return true;
    }
};

const int kDcBits = 10;
const int kAcBits = 11;

struct DcTable {
    uint8_t children[31][2] = {};
    int32_t table[1 << kDcBits] = {};
    void fill(const Tree& tree, int node, int depth, int lsb, int32_t* tab) {
        if (node < 16) {
            int rem = kDcBits - depth;
            int symbol = node;
            if (symbol == 0) {
                int32_t entry = depth;
                for (int suffix = 0; suffix < (1 << rem); ++suffix) tab[lsb | (suffix << depth)] = entry;
            } else if (depth + symbol <= kDcBits) {
                int mask = (1 << symbol) - 1;
                int total_bits = depth + symbol;
                for (int suffix = 0; suffix < (1 << rem); ++suffix) {
                    int16_t diff = signed_from_lsb((uint32_t)(suffix & mask), (uint32_t)symbol);
                    tab[lsb | (suffix << depth)] = ((int32_t)diff << 16) | total_bits;
                }
            } else {
                int32_t entry = 0x40 | depth | (node << 8);
                for (int suffix = 0; suffix < (1 << rem); ++suffix) tab[lsb | (suffix << depth)] = entry;
            }
        } else if (depth == kDcBits) {
            tab[lsb] = 0x40 | kDcBits | (node << 8);
        } else {
            fill(tree, tree.children[node][0], depth + 1, lsb, tab);
            fill(tree, tree.children[node][1], depth + 1, lsb | (1 << depth), tab);
        }
    }
    void build(const Tree& tree) {
        std::memcpy(children, tree.children, sizeof(children));
        fill(tree, 30, 0, 0, table);
    }
    int16_t decode(Bits& bits) const {
        bits.ensure(32);
        int32_t entry = table[(int)(bits.peek() & ((1u << kDcBits) - 1))];
        if ((entry & 0x40) == 0) {
            bits.consume((uint32_t)(entry & 0x3f));
            return (int16_t)(entry >> 16);
        }
        bits.consume((uint32_t)(entry & 0x3f));
        int node = (entry >> 8) & 0xff;
        while (node >= 16) {
            node = children[node][bits.peek() & 1];
            bits.consume(1);
        }
        return bits.signed_ready(node);
    }
};

const int32_t kAcTagMask = 0xc0;
const int32_t kAcTagCoeff = 0x00;
const int32_t kAcTagRun = 0x40;
const int32_t kAcTagEob = 0x80;
const int32_t kAcTagSlow = 0xc0;

struct AcTable {
    uint8_t children[31][2] = {};
    uint8_t runs[16] = {};
    int32_t table[1 << kAcBits] = {};
    void fill(const Tree& tree, int node, int depth, int lsb, int32_t* tab) {
        if (node < 16) {
            int rem = kAcBits - depth;
            if (node == 15) {
                int32_t entry = kAcTagEob | depth;
                for (int suffix = 0; suffix < (1 << rem); ++suffix) tab[lsb | (suffix << depth)] = entry;
            } else if (node == 0) {
                int32_t slow = kAcTagSlow | depth;
                for (int suffix = 0; suffix < (1 << rem); ++suffix) {
                    uint32_t s = (uint32_t)suffix;
                    uint32_t ones = 0;
                    while (ones < (uint32_t)rem && ((s >> ones) & 1)) ++ones;
                    int32_t entry;
                    if (ones < (uint32_t)rem) {
                        int32_t advance = (int32_t)runs[ones] + 1;
                        int32_t total_bits = depth + (int32_t)ones + 1;
                        entry = (advance << 16) | kAcTagRun | total_bits;
                    } else {
                        entry = slow;
                    }
                    tab[lsb | (suffix << depth)] = entry;
                }
            } else {
                int symbol = node;
                if (depth + symbol <= kAcBits) {
                    int mask = (1 << symbol) - 1;
                    int total_bits = depth + symbol;
                    for (int suffix = 0; suffix < (1 << rem); ++suffix) {
                        int16_t coeff = signed_from_lsb((uint32_t)(suffix & mask), (uint32_t)symbol);
                        tab[lsb | (suffix << depth)] = ((int32_t)coeff << 16) | kAcTagCoeff | total_bits;
                    }
                } else {
                    int32_t entry = kAcTagSlow | depth | (node << 8);
                    for (int suffix = 0; suffix < (1 << rem); ++suffix) tab[lsb | (suffix << depth)] = entry;
                }
            }
        } else if (depth == kAcBits) {
            tab[lsb] = kAcTagSlow | kAcBits | (node << 8);
        } else {
            fill(tree, tree.children[node][0], depth + 1, lsb, tab);
            fill(tree, tree.children[node][1], depth + 1, lsb | (1 << depth), tab);
        }
    }
    void build(const Tree& tree, const uint8_t* r) {
        std::memcpy(children, tree.children, sizeof(children));
        std::memcpy(runs, r, 16);
        fill(tree, 30, 0, 0, table);
    }
    int32_t entry(uint64_t peek) const { return table[(int)(peek & ((1u << kAcBits) - 1))]; }
    // 返回 0=EOB 1=COEFF 2=RUN -1=错误
    int decode_slow(Bits& bits, int32_t entry, int16_t& coeff, int& run) const {
        bits.consume((uint32_t)(entry & 0x3f));
        int node = (entry >> 8) & 0xff;
        while (node >= 16) {
            node = children[node][bits.peek() & 1];
            bits.consume(1);
        }
        if (node == 15) return 0;
        if (node == 0) {
            int r = bits.run_selector_ready();
            if (r < 0) return -1;
            run = (int)runs[r] + 1;
            return 2;
        }
        coeff = bits.signed_ready(node);
        return 1;
    }
};

const uint8_t kOrder[64] = {
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20,
    13, 6, 7, 14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59,
    52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

// ---------------- JBP1（PB2 codec 3/4；jbp1.rs 标量路径） ----------------
inline int32_t wrap32(int64_t v) { return (int32_t)(uint32_t)(uint64_t)v; }
inline int32_t jscale(int32_t c, int32_t v) { return wrap32((int64_t)c * (int64_t)v) >> 16; }

void jbp1_idct(int16_t block[64], const uint8_t quant[64], bool dc_only, uint8_t ac_cols) {
    if (dc_only) {
        int16_t value = (int16_t)wrap32((int64_t)block[0] * (int64_t)quant[0]);
        int16_t fillv = (int16_t)((int32_t)value >> 3);
        for (int i = 0; i < 64; ++i) block[i] = fillv;
        return;
    }
    for (int c = 0; c < 8; ++c) {
        if ((ac_cols & (1 << c)) == 0) {
            int16_t value = (int16_t)wrap32((int64_t)block[c] * (int64_t)quant[c]);
            for (int r = 0; r < 8; ++r) block[r * 8 + c] = value;
            continue;
        }
        int32_t x0 = wrap32((int64_t)block[c] * (int64_t)quant[c]);
        int32_t x1 = wrap32((int64_t)block[8 + c] * (int64_t)quant[8 + c]);
        int32_t x2 = wrap32((int64_t)block[16 + c] * (int64_t)quant[16 + c]);
        int32_t x3 = wrap32((int64_t)block[24 + c] * (int64_t)quant[24 + c]);
        int32_t x4 = wrap32((int64_t)block[32 + c] * (int64_t)quant[32 + c]);
        int32_t x5 = wrap32((int64_t)block[40 + c] * (int64_t)quant[40 + c]);
        int32_t x6 = wrap32((int64_t)block[48 + c] * (int64_t)quant[48 + c]);
        int32_t x7 = wrap32((int64_t)block[56 + c] * (int64_t)quant[56 + c]);
        // even
        int32_t z = jscale(35467, wrap32((int64_t)x2 + x6));
        int32_t t2 = wrap32((int64_t)z + jscale(50159, x2));
        int32_t t6 = wrap32((int64_t)z + jscale(-121094, x6));
        int32_t sum = wrap32((int64_t)x0 + x4);
        int32_t dif = wrap32((int64_t)x0 - x4);
        int32_t e0 = wrap32((int64_t)sum + t2);
        int32_t e1 = wrap32((int64_t)dif + t6);
        int32_t e2 = wrap32((int64_t)dif - t6);
        int32_t e3 = wrap32((int64_t)sum - t2);
        // odd
        int32_t x51 = wrap32((int64_t)x5 + x1);
        int32_t x73 = wrap32((int64_t)x7 + x3);
        int32_t a = jscale(77062, wrap32((int64_t)x51 + x73));
        int32_t b = wrap32((int64_t)a + jscale(-25570, x51));
        int32_t cc = wrap32((int64_t)a + jscale(-128553, x73));
        int32_t d = jscale(-167963, wrap32((int64_t)x5 + x3));
        int32_t e = jscale(-58980, wrap32((int64_t)x7 + x1));
        int32_t o0 = wrap32((int64_t)wrap32((int64_t)e + b) + jscale(98390, x1));
        int32_t o1 = wrap32((int64_t)wrap32((int64_t)d + cc) + jscale(201373, x3));
        int32_t o2 = wrap32((int64_t)wrap32((int64_t)d + b) + jscale(134553, x5));
        int32_t o3 = wrap32((int64_t)wrap32((int64_t)cc + e) + jscale(19571, x7));
        block[c] = (int16_t)wrap32((int64_t)e0 + o0);
        block[8 + c] = (int16_t)wrap32((int64_t)e1 + o1);
        block[16 + c] = (int16_t)wrap32((int64_t)e2 + o2);
        block[24 + c] = (int16_t)wrap32((int64_t)e3 + o3);
        block[32 + c] = (int16_t)wrap32((int64_t)e3 - o3);
        block[40 + c] = (int16_t)wrap32((int64_t)e2 - o2);
        block[48 + c] = (int16_t)wrap32((int64_t)e1 - o1);
        block[56 + c] = (int16_t)wrap32((int64_t)e0 - o0);
    }
    for (int r = 0; r < 8; ++r) {
        int base = r * 8;
        int32_t x0 = block[base], x2 = block[base + 2], x4 = block[base + 4], x6 = block[base + 6];
        int32_t x1 = block[base + 1], x3 = block[base + 3], x5 = block[base + 5], x7 = block[base + 7];
        int32_t z = jscale(35467, wrap32((int64_t)x2 + x6));
        int32_t t2 = wrap32((int64_t)z + jscale(50159, x2));
        int32_t t6 = wrap32((int64_t)z + jscale(-121094, x6));
        int32_t sum = wrap32((int64_t)x0 + x4);
        int32_t dif = wrap32((int64_t)x0 - x4);
        int32_t e0 = wrap32((int64_t)sum + t2);
        int32_t e1 = wrap32((int64_t)dif + t6);
        int32_t e2 = wrap32((int64_t)dif - t6);
        int32_t e3 = wrap32((int64_t)sum - t2);
        int32_t x51 = wrap32((int64_t)x5 + x1);
        int32_t x73 = wrap32((int64_t)x7 + x3);
        int32_t a = jscale(77062, wrap32((int64_t)x51 + x73));
        int32_t b = wrap32((int64_t)a + jscale(-25570, x51));
        int32_t cc = wrap32((int64_t)a + jscale(-128553, x73));
        int32_t d = jscale(-167963, wrap32((int64_t)x5 + x3));
        int32_t e = jscale(-58980, wrap32((int64_t)x7 + x1));
        int32_t o0 = wrap32((int64_t)wrap32((int64_t)e + b) + jscale(98390, x1));
        int32_t o1 = wrap32((int64_t)wrap32((int64_t)d + cc) + jscale(201373, x3));
        int32_t o2 = wrap32((int64_t)wrap32((int64_t)d + b) + jscale(134553, x5));
        int32_t o3 = wrap32((int64_t)wrap32((int64_t)cc + e) + jscale(19571, x7));
        block[base] = (int16_t)(wrap32((int64_t)e0 + o0) >> 3);
        block[base + 1] = (int16_t)(wrap32((int64_t)e1 + o1) >> 3);
        block[base + 2] = (int16_t)(wrap32((int64_t)e2 + o2) >> 3);
        block[base + 3] = (int16_t)(wrap32((int64_t)e3 + o3) >> 3);
        block[base + 4] = (int16_t)(wrap32((int64_t)e3 - o3) >> 3);
        block[base + 5] = (int16_t)(wrap32((int64_t)e2 - o2) >> 3);
        block[base + 6] = (int16_t)(wrap32((int64_t)e1 - o1) >> 3);
        block[base + 7] = (int16_t)(wrap32((int64_t)e0 - o0) >> 3);
    }
}

// YCbCr(16 luma, 8 cb, 8 cr) -> 16 个 RGBA 字节（out 64 字节）；返回 true 表示中间值超出原版查表范围
bool ycbcr_row(const int16_t luma[16], const int16_t cb[8], const int16_t cr[8], uint8_t out[64]) {
    int32_t tb[16], tg[16], tr[16];
    for (int k = 0; k < 8; ++k) {
        int32_t cbv = cb[k], crv = cr[k];
        int32_t b = jscale(116112, cbv);
        int32_t g = (int32_t)(0u - ((uint32_t)jscale(46784, crv) + (uint32_t)jscale(22544, cbv)));
        int32_t r = jscale(91888, crv);
        tb[k * 2] = tb[k * 2 + 1] = b;
        tg[k * 2] = tg[k * 2 + 1] = g;
        tr[k * 2] = tr[k * 2 + 1] = r;
    }
    bool outside = false;
    for (int x = 0; x < 16; ++x) {
        int32_t l = (int32_t)luma[x] + 128;
        int32_t r = (int32_t)((uint32_t)l + (uint32_t)tr[x]);
        int32_t g = (int32_t)((uint32_t)l + (uint32_t)tg[x]);
        int32_t b = (int32_t)((uint32_t)l + (uint32_t)tb[x]);
        if ((uint32_t)(r + 256) >= 768u || (uint32_t)(g + 256) >= 768u || (uint32_t)(b + 256) >= 768u)
            outside = true;
        out[x * 4 + 0] = (uint8_t)std::max(0, std::min(255, r));
        out[x * 4 + 1] = (uint8_t)std::max(0, std::min(255, g));
        out[x * 4 + 2] = (uint8_t)std::max(0, std::min(255, b));
        out[x * 4 + 3] = 255;
    }
    return outside;
}

// jbp1.rs AC_COL_MASK：第 pos 个之字形位置对应自然序 at，若 at>=8 则该列有 AC 系数
inline uint8_t ac_col_mask(size_t pos) {
    uint8_t at = kOrder[pos];
    return at >= 8 ? (uint8_t)(1u << (at & 7)) : 0;
}

bool jbp1_decode_ac(Bits& ac, const AcTable& ac_table, int16_t block[64], bool& dc_only,
                    uint8_t& ac_cols, std::string* err) {
    auto fail = [&](const char* m) { if (err) *err = m; return false; };
    dc_only = true;
    ac_cols = 0;
    int pos = 1;
    while (pos < 64) {
        ac.ensure(32);
        int32_t entry = ac_table.entry(ac.peek());
        int32_t tag = entry & kAcTagMask;
        if (tag == kAcTagCoeff) {
            ac.consume((uint32_t)(entry & 0x3f));
            int at = kOrder[pos];
            block[at] = (int16_t)(entry >> 16);
            dc_only = false;
            ac_cols |= ac_col_mask((size_t)pos);
            ++pos;
        } else if (tag == kAcTagRun) {
            ac.consume((uint32_t)(entry & 0x3f));
            pos += (int)(entry >> 16);
            if (pos > 64) return fail("JBP1 zero run outside block");
        } else if (tag == kAcTagEob) {
            ac.consume((uint32_t)(entry & 0x3f));
            break;
        } else {
            int16_t coeff = 0;
            int run = 0;
            int kind = ac_table.decode_slow(ac, entry, coeff, run);
            if (kind < 0) return fail("JBP1 zero run selector outside table");
            if (kind == 0) break;
            if (kind == 1) {
                int at = kOrder[pos];
                block[at] = coeff;
                dc_only = false;
                ac_cols |= ac_col_mask((size_t)pos);
                ++pos;
            } else {
                pos += run;
                if (pos > 64) return fail("JBP1 zero run outside block");
            }
        }
    }
    return true;
}

bool jbp1_render_mcu(const int16_t samples[6][64], int mx, int my, int w, int h,
                     std::vector<uint8_t>& rgba, std::string* err) {
    int cols = std::min(16, w - mx * 16);
    int y0 = my * 16;
    for (int y = 0; y < 16; ++y) {
        int luma_row = (y & 7) * 8;
        int luma_top = (y >> 3) * 2;
        int16_t luma[16];
        for (int k = 0; k < 8; ++k) {
            luma[k] = samples[luma_top][luma_row + k];
            luma[8 + k] = samples[luma_top + 1][luma_row + k];
        }
        int chroma_row = (y >> 1) * 8;
        int16_t cb[8], cr[8];
        for (int k = 0; k < 8; ++k) {
            cb[k] = samples[4][chroma_row + k];
            cr[k] = samples[5][chroma_row + k];
        }
        uint8_t out[64];
        if (ycbcr_row(luma, cb, cr, out)) {
            if (err) *err = "JBP1 sample outside the original clamp table";
            return false;
        }
        int abs_y = y0 + y;
        if (abs_y >= h) continue;  // 填充行仍参与 clamp 检查
        size_t at = ((size_t)abs_y * w + (size_t)mx * 16) * 4;
        std::memcpy(&rgba[at], out, (size_t)cols * 4);
    }
    return true;
}

// JBP1 流（data 指向 "JBP1" 魔数）。输出 RGBA（4 字节/像素），尺寸取头内宽高。
bool jbp1_decode(const uint8_t* data, size_t size, int& w, int& h, std::vector<uint8_t>& rgba,
                 std::string* err) {
    auto fail = [&](const char* m) { if (err) *err = m; return false; };
    if (size > kMaxPayload || size < 36 || std::memcmp(data, "JBP1", 4) != 0)
        return fail("expected bounded JBP1 stream");
    if (rd32(data + 8) != 0x58c00002u) return fail("unsupported JBP1 flags");
    uint32_t dim = rd32(data + 16);
    w = (int)(dim & 0xffff);
    h = (int)(dim >> 16);
    if (w <= 0 || h <= 0 || rd32(data + 20) != 24) return fail("unsupported JBP1 dimensions");
    size_t padded_w = ((size_t)w + 15) & ~(size_t)15;
    size_t padded_h = ((size_t)h + 15) & ~(size_t)15;
    if (padded_w * padded_h > kMaxPayload / 4) return fail("unsupported JBP1 dimensions");
    uint64_t table64 = rd32(data + 4);
    if (table64 < 36 || table64 > size || size - (size_t)table64 < 272)
        return fail("JBP1 table offset outside stream");
    size_t table = (size_t)table64;
    const uint8_t* head = data + table;
    Tree dc_tree, ac_tree;
    if (!dc_tree.build(head, 64, err) || !ac_tree.build(head + 64, 64, err)) return false;
    DcTable dc_table;
    dc_table.build(dc_tree);
    AcTable ac_table;
    ac_table.build(ac_tree, head + 128);
    const uint8_t* quant_luma = head + 144;
    const uint8_t* quant_chroma = head + 208;
    size_t start = table + 272;
    uint64_t split64 = (uint64_t)start + rd32(data + 28);
    uint64_t end64 = split64 + rd32(data + 32);
    if (split64 > size || end64 > size || split64 < start) return fail("JBP1 stream offsets outside data");
    size_t split = (size_t)split64, end = (size_t)end64;
    Bits dc(data + start, split - start);
    Bits ac(data + split, end - split);
    int columns = (int)(padded_w / 16), rows = (int)(padded_h / 16);
    std::vector<int16_t> values;
    values.reserve((size_t)columns * rows * 6);
    int16_t previous = 0;
    for (size_t i = 0; i < (size_t)columns * rows * 6; ++i) {
        previous = (int16_t)(previous + dc_table.decode(dc));
        values.push_back(previous);
    }
    if (!dc.check()) return fail("JBP1 DC bitstream truncated");
    rgba.assign((size_t)w * h * 4, 0);
    size_t dc_index = 0;
    for (int my = 0; my < rows; ++my) {
        for (int mx = 0; mx < columns; ++mx) {
            int16_t samples[6][64];
            std::memset(samples, 0, sizeof(samples));
            for (int n = 0; n < 6; ++n) {
                samples[n][0] = values[dc_index++];
                bool dc_only = true;
                uint8_t ac_cols = 0;
                if (!jbp1_decode_ac(ac, ac_table, samples[n], dc_only, ac_cols, err)) return false;
                jbp1_idct(samples[n], n < 4 ? quant_luma : quant_chroma, dc_only, ac_cols);
            }
            if (!ac.check()) return fail("JBP1 AC bitstream truncated");
            if (!jbp1_render_mcu(samples, mx, my, w, h, rgba, err)) return false;
        }
    }
    return true;
}

// RGBA -> BGRA（我们的 Image 布局）
void swap_rb(std::vector<uint8_t>& px) {
    for (size_t i = 0; i + 3 < px.size(); i += 4) std::swap(px[i], px[i + 2]);
}

// JBP1 之后的 32bpp alpha 游程：0x00/0xff 后跟 count 字节，其余单像素
bool apply_jbp1_alpha(const uint8_t* stream, size_t stream_len, std::vector<uint8_t>& pixels,
                      int w, int h, std::string* err) {
    size_t at = 0, pixel = 0, total = (size_t)w * h;
    while (pixel < total) {
        if (at >= stream_len) { if (err) *err = "truncated JBP1 alpha runs"; return false; }
        uint8_t value = stream[at];
        size_t count = 1;
        if (value == 0 || value == 255) {
            if (at + 1 >= stream_len) { if (err) *err = "truncated JBP1 alpha runs"; return false; }
            count = stream[at + 1];
            at += 2;
        } else {
            at += 1;
        }
        if (count > total - pixel) { if (err) *err = "JBP1 alpha run passes the last pixel"; return false; }
        for (size_t k = 0; k < count; ++k) pixels[(pixel + k) * 4 + 3] = value;
        pixel += count;
    }
    return true;
}

// ---------------- codec 1：8x8 交换 LZSS 平面 ----------------
bool decode_swizzled(const uint8_t* raw, size_t n, const Header& h, Image& img, std::string* err) {
    auto fail = [&](const char* m) { if (err) *err = m; return false; };
    if (h.bpp != 24 && h.bpp != 32) return fail("invalid PB2 type-1 bit depth");
    int channels = h.bpp / 8;
    int w = h.width, ht = h.height;
    size_t expected = (size_t)w * ht * channels;
    if (h.flags_offset > n || h.data_offset > n) return fail("invalid PB2 type-1 flag/data offset");
    std::vector<uint8_t> unpacked;
    if (!lzss_prefix(raw + h.flags_offset, n - h.flags_offset, raw + h.data_offset, n - h.data_offset,
                     expected, unpacked, nullptr, nullptr, err))
        return false;
    img.width = w;
    img.height = ht;
    img.has_alpha = (channels == 4);
    img.bgra.assign((size_t)w * ht * 4, 255);
    size_t at = 0;
    for (int channel = 0; channel < channels; ++channel) {
        int lane = channel;  // 我们的缓冲是 BGRA：通道 0=B 1=G 2=R 3=A（Rust RGBA 下 0→2,1→1,2→0）
        for (int y = 0; y < ht; y += 8) {
            int th = std::min(8, ht - y);
            for (int x = 0; x < w; x += 8) {
                int tw = std::min(8, w - x);
                for (int dy = 0; dy < th; ++dy) {
                    size_t row = (size_t)(y + dy) * w + x;
                    for (int dx = 0; dx < tw; ++dx) {
                        if (at >= unpacked.size()) return fail("PB2 type-1 stream exhausted");
                        img.bgra[(row + dx) * 4 + lane] = unpacked[at++];
                    }
                }
            }
        }
    }
    return true;
}

// ---------------- codec 2：每通道 8x8 块常量掩码 + LZSS 残差 ----------------
bool channel_chunks(const uint8_t* raw, size_t n, uint32_t base, size_t count,
                    std::vector<std::pair<size_t, size_t>>& ranges, std::string* err) {
    auto fail = [&](const char* m) { if (err) *err = m; return false; };
    if (base < kHeaderSize || base > n || count * 4 > n - base) return fail("PB2 channel table outside file");
    size_t at = base + count * 4;
    ranges.clear();
    for (size_t i = 0; i < count; ++i) {
        size_t len = rd32(raw + base + i * 4);
        if (len > n - at) return fail("PB2 channel data outside file");
        ranges.push_back({at, len});
        at += len;
    }
    return true;
}

bool decode_blocked(const uint8_t* raw, size_t n, const Header& h, Image& img, std::string* err) {
    auto fail = [&](const char* m) { if (err) *err = m; return false; };
    if (h.bpp != 24 && h.bpp != 32) return fail("invalid PB2 type-2 bit depth");
    int channels = h.bpp / 8;
    int w = h.width, ht = h.height;
    size_t count = (size_t)w * ht;
    std::vector<std::pair<size_t, size_t>> flag_ranges, data_ranges;
    if (!channel_chunks(raw, n, h.flags_offset, channels, flag_ranges, err)) return false;
    if (!channel_chunks(raw, n, h.data_offset, channels, data_ranges, err)) return false;
    size_t tiles = ((size_t)(w + 7) / 8) * ((size_t)(ht + 7) / 8);
    std::vector<std::vector<uint8_t>> planes(channels);
    for (int ch = 0; ch < channels; ++ch) {
        const uint8_t* f = raw + flag_ranges[ch].first;
        size_t flen = flag_ranges[ch].second;
        const uint8_t* d = raw + data_ranges[ch].first;
        size_t dlen = data_ranges[ch].second;
        if (flen < 12) return fail("PB2 block metadata truncated");
        size_t mask_bytes = rd32(f);
        size_t solid_bytes = rd32(f + 4);
        size_t literal_count = rd32(f + 8);
        size_t solid_at = 12 + mask_bytes;
        size_t lzss_at = solid_at + solid_bytes;
        if (mask_bytes != (tiles + 7) / 8 || lzss_at > flen || literal_count > count)
            return fail("PB2 block metadata exceeds bounds");
        std::vector<uint8_t> literals;
        if (!lzss_prefix(f + lzss_at, flen - lzss_at, d, dlen, literal_count, literals, nullptr, nullptr, err))
            return false;
        std::vector<uint8_t>& plane = planes[ch];
        plane.assign(count, 0);
        size_t literal = 0, solid = 0, tile = 0;
        for (int y = 0; y < ht; y += 8) {
            int rows = std::min(ht, y + 8);
            for (int x = 0; x < w; x += 8) {
                bool is_solid = (f[12 + tile / 8] & (128 >> (tile % 8))) != 0;
                ++tile;
                uint8_t constant = 0;
                if (is_solid) {
                    if (solid >= solid_bytes || solid_at + solid >= flen)
                        return fail("PB2 solid block values exhausted");
                    constant = f[solid_at + solid++];
                }
                int cols = std::min(w, x + 8) - x;
                for (int yy = y; yy < rows; ++yy) {
                    uint8_t* row = &plane[(size_t)yy * w + x];
                    if (is_solid) {
                        std::memset(row, constant, (size_t)cols);
                    } else {
                        if (literal + cols > literals.size()) return fail("PB2 literal pixels exhausted");
                        std::memcpy(row, &literals[literal], (size_t)cols);
                        literal += cols;
                    }
                }
            }
        }
        if (solid != solid_bytes || literal != literal_count) return fail("unused PB2 block values");
    }
    img.width = w;
    img.height = ht;
    img.has_alpha = (channels == 4);
    img.bgra.assign(count * 4, 255);
    for (size_t i = 0; i < count; ++i) {
        uint8_t a = channels == 4 ? planes[3][i] : 255;
        img.bgra[i * 4 + 0] = planes[0][i];  // B
        img.bgra[i * 4 + 1] = planes[1][i];  // G
        img.bgra[i * 4 + 2] = planes[2][i];  // R
        img.bgra[i * 4 + 3] = a;
    }
    return true;
}

// ---------------- codec 3/4：JBP1（+可选 alpha） ----------------
bool decode_jbp1(const uint8_t* raw, size_t n, const Header& h, Image& img, std::string* err) {
    auto fail = [&](const char* m) { if (err) *err = m; return false; };
    if (h.bpp != 24 && h.bpp != 32) return fail("invalid PB2 JBP1 bit depth");
    int jw = 0, jh = 0;
    std::vector<uint8_t> rgba;
    if (!jbp1_decode(raw + kHeaderSize, n - kHeaderSize, jw, jh, rgba, err)) return false;
    if (jw != h.width || jh != h.height) return fail("JBP1 size differs from PB2 header");
    if (h.bpp == 32) {
        if (h.flags_offset > n) return fail("truncated PB2 JBP1 alpha runs");
        if (!apply_jbp1_alpha(raw + h.flags_offset, n - h.flags_offset, rgba, jw, jh, err)) return false;
    }
    swap_rb(rgba);
    img.width = jw;
    img.height = jh;
    img.has_alpha = (h.bpp == 32);
    img.bgra = std::move(rgba);
    return true;
}

// ---------------- codec 5/6 共享：4 平面 XOR 基底 ----------------
bool decode_xor_base(const uint8_t* raw, size_t n, size_t table_at, size_t stream_base, int w,
                     int ht, std::vector<uint8_t>& rgba, std::string* err) {
    auto fail = [&](const char* m) { if (err) *err = m; return false; };
    size_t count = (size_t)w * ht;
    if (table_at + 32 > n) return fail("truncated PB2 XOR plane table");
    const uint8_t* table = raw + table_at;
    std::vector<uint8_t> planes[4];
    for (int p = 0; p < 4; ++p) {
        size_t f_off = rd32(table + p * 8);
        size_t d_off = rd32(table + p * 8 + 4);
        if (stream_base + f_off > n || stream_base + d_off > n)
            return fail("invalid PB2 plane data offset");
        if (!lzss_prefix(raw + stream_base + f_off, n - (stream_base + f_off), raw + stream_base + d_off,
                         n - (stream_base + d_off), count, planes[p], nullptr, nullptr, err))
            return false;
    }
    rgba.assign(count * 4, 0);
    for (size_t i = 0; i < count; ++i) {
        uint8_t a = planes[3][i];
        uint8_t r = planes[2][i] ^ a;
        uint8_t g = planes[1][i] ^ r;
        uint8_t b = planes[0][i] ^ g;
        rgba[i * 4 + 0] = r;
        rgba[i * 4 + 1] = g;
        rgba[i * 4 + 2] = b;
        rgba[i * 4 + 3] = a;
    }
    return true;
}

// ---------------- codec 5：XOR 基底 + 8x8 差分帧 ----------------
bool decode_frame(const uint8_t* raw, size_t n, const Header& h, size_t frame, Image& img,
                  std::string* err) {
    auto fail = [&](const char* m) { if (err) *err = m; return false; };
    if (frame >= h.count) return fail("PB2 type-5 frame index out of range");
    int w = h.width, ht = h.height;
    std::vector<uint8_t> rgba;
    if (!decode_xor_base(raw, n, kHeaderSize, 64, w, ht, rgba, err)) return false;
    if (frame > 0) {
        if (h.diff_offset < 64 || h.diff_offset >= n) return fail("PB2 type-5 diff offset out of bounds");
        size_t pos = h.diff_offset;
        for (size_t f = 1; f < frame; ++f) {
            if (pos + 4 > n) return fail("PB2 type-5 chunk out of bounds");
            size_t chunk_size = rd32(raw + pos);
            if (chunk_size < 16) return fail("invalid PB2 type-5 chunk size");
            pos += chunk_size;
            if (pos >= n) return fail("PB2 type-5 chunk out of bounds");
        }
        if (pos + 16 > n) return fail("truncated PB2 type-5 diff header");
        const uint8_t* chunk = raw + pos;
        size_t flags_len = rd32(chunk + 4);
        size_t unpacked_len = rd32(chunk + 12);
        size_t bw = (size_t)w / 8, bh = (size_t)ht / 8;
        size_t tiles = bw * bh;
        size_t max_patch = 8 + (tiles + 7) / 8 + tiles * 64 * 3;
        if (unpacked_len > max_patch || unpacked_len > kMaxPayload) return fail("PB2 type-5 diff exceeds bounds");
        if (pos + 16 + flags_len > n) return fail("PB2 type-5 diff data offset out of bounds");
        std::vector<uint8_t> patch;
        if (!lzss_prefix(chunk + 16, flags_len, chunk + 16 + flags_len, n - (pos + 16 + flags_len),
                         unpacked_len, patch, nullptr, nullptr, err))
            return false;
        if (patch.size() < 8) return fail("truncated PB2 type-5 tile mask");
        size_t mask_bytes = rd32(patch.data());
        if (mask_bytes > patch.size() - 8) return fail("invalid PB2 type-5 tile mask length");
        size_t at = 8 + mask_bytes, tile = 0;
        for (size_t by = 0; by < bh; ++by) {
            for (size_t bx = 0; bx < bw; ++bx) {
                if (at > patch.size() || 8 + tile / 8 >= 8 + mask_bytes)
                    return fail("truncated PB2 type-5 tile mask");
                if ((patch[8 + tile / 8] & (128 >> (tile % 8))) == 0) {
                    for (int dy = 0; dy < 8; ++dy) {
                        if (at + 24 > patch.size()) return fail("truncated PB2 type-5 pixels");
                        size_t to = (((by * 8 + dy) * (size_t)w) + bx * 8) * 4;
                        for (int dx = 0; dx < 8; ++dx) {
                            const uint8_t* s = &patch[at + dx * 3];
                            rgba[to + dx * 4 + 0] = s[2];
                            rgba[to + dx * 4 + 1] = s[1];
                            rgba[to + dx * 4 + 2] = s[0];
                            rgba[to + dx * 4 + 3] = 255;
                        }
                        at += 24;
                    }
                }
                ++tile;
            }
        }
    }
    swap_rb(rgba);
    img.width = w;
    img.height = ht;
    img.has_alpha = true;
    img.bgra = std::move(rgba);
    return true;
}

// ---------------- codec 6：命名分块（返回第 0 块基底图） ----------------
struct PartChunk {
    size_t chunk_size = 0;
    std::string name;
    size_t payload_at = 0;
};

bool read_part_chunk(const uint8_t* raw, size_t n, size_t pos, PartChunk& out, std::string* err) {
    auto fail = [&](const char* m) { if (err) *err = m; return false; };
    if (pos + 4 > n) return fail("PB2 type-6 chunk exceeds file");
    size_t chunk_size = rd32(raw + pos);
    if (chunk_size < 4 || pos + chunk_size > n) return fail("PB2 type-6 chunk exceeds file");
    size_t name_len = chunk_size - 4;
    if (name_len > 128) name_len = 128;
    size_t nul = name_len;
    for (size_t i = 0; i < name_len; ++i) {
        if (raw[pos + 4 + i] == 0) { nul = i; break; }
    }
    if (nul >= 128 || pos + 4 + nul >= pos + chunk_size) return fail("unterminated PB2 type-6 chunk name");
    size_t aligned = (nul + 4) & ~(size_t)3;
    size_t payload_at = pos + 4 + aligned;
    if (payload_at + 16 > pos + chunk_size) return fail("truncated PB2 type-6 chunk payload header");
    out.chunk_size = chunk_size;
    out.name.assign((const char*)raw + pos + 4, nul);
    out.payload_at = payload_at;
    return true;
}

bool decode_multipart(const uint8_t* raw, size_t n, const Header& h, Image& img, std::string* err) {
    auto fail = [&](const char* m) { if (err) *err = m; return false; };
    if (h.count == 0) return fail("PB2 type-6 archive has zero chunks");
    PartChunk c0;
    if (!read_part_chunk(raw, n, kHeaderSize, c0, err)) return false;
    int w = h.width, ht = h.height;
    std::vector<uint8_t> rgba;
    if (!decode_xor_base(raw, n, c0.payload_at, c0.payload_at + 32, w, ht, rgba, err)) return false;
    swap_rb(rgba);
    img.width = w;
    img.height = ht;
    img.has_alpha = true;
    img.bgra = std::move(rgba);
    return true;
}

}  // namespace

bool pb2_decode(const uint8_t* data, size_t size, Image& out, std::string* err) {
    Header h;
    if (!parse_header(data, size, h, err)) return false;
    switch (h.kind) {
        case 1: return decode_swizzled(data, size, h, out, err);
        case 2: return decode_blocked(data, size, h, out, err);
        case 3: case 4: return decode_jbp1(data, size, h, out, err);
        case 5: return decode_frame(data, size, h, 0, out, err);
        case 6: return decode_multipart(data, size, h, out, err);
        default: if (err) *err = "unsupported PB2 image codec"; return false;
    }
}

bool jbp1_stream_decode(const uint8_t* data, size_t size, int& w, int& h, std::vector<uint8_t>& rgba,
                        std::string* err) {
    return jbp1_decode(data, size, w, h, rgba, err);
}

}  // namespace vgemu
