// VGEmu core — CMV 容器 + JBPD/JBPE 解码（标量单线程移植自 cmvs-rs format/cmv.rs、format/jbpd.rs）
#include "vgemu/cmv.h"
#include "vgemu/pb2.h"

#include <algorithm>
#include <cstring>

namespace vgemu {
namespace {

inline uint32_t rd32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
inline int32_t wrap32(int64_t v) { return (int32_t)(uint32_t)(uint64_t)v; }

// ---------------- IDCT（jbp1/jbpd 整数 IDCT）----------------
const int32_t kRow[4][32] = {
    {16384, 21407, 16384, 8867, 16384, -8867, 16384, -21407, 16384, 8867, -16384, -21407,
     -16384, 21407, 16384, -8867, 22725, 19266, 19266, -4520, 12873, -22725, 4520, -12873,
     12873, 4520, -22725, -12873, 4520, 19266, 19266, -22725},
    {22725, 29692, 22725, 12288, 22725, -12299, 22725, -29692, 22725, 12299, -22725, -29692,
     -22725, 29692, 22725, -12299, 31521, 26722, 26722, -6270, 17855, -31521, 6270, -17855,
     17855, 6270, -31521, -17855, 6270, 26722, 26722, -31521},
    {21407, 27969, 21407, 11585, 21407, -11585, 21407, -27969, 21407, 11585, -21407, -27969,
     -21407, 27969, 21407, -11585, 29692, 25172, 25172, -5906, 16819, -29692, 5906, -16819,
     16819, 5906, -29692, -16819, 5906, 25172, 25172, -29692},
    {19266, 25172, 19266, 10426, 19266, -10426, 19266, -25172, 19266, 10426, -19266, -25172,
     -19266, 25172, 19266, -10426, 26722, 22654, 22654, -5315, 15137, -26722, 5315, -15137,
     15137, 5315, -26722, -15137, 5315, 22654, 22654, -26722},
};
const int kRowTable[8] = {0, 1, 2, 3, 0, 3, 2, 1};

inline int16_t sat16(int32_t x) { return (int16_t)std::max<int32_t>(-32768, std::min<int32_t>(32767, x)); }
inline int16_t sadd(int16_t a, int16_t b) { return (int16_t)std::max<int32_t>(-32768, std::min<int32_t>(32767, (int32_t)a + b)); }
inline int16_t ssub(int16_t a, int16_t b) { return (int16_t)std::max<int32_t>(-32768, std::min<int32_t>(32767, (int32_t)a - b)); }
inline int16_t smul(int16_t a, int16_t b) { return (int16_t)(((int32_t)a * (int32_t)b) >> 16); }

void idct_row(const int16_t* x, const int32_t* c, int16_t* row) {
    for (int j = 0; j < 4; ++j) {
        int64_t e = 1024 + (int64_t)x[0] * c[2 * j] + (int64_t)x[2] * c[2 * j + 1] +
                    (int64_t)x[4] * c[8 + 2 * j] + (int64_t)x[6] * c[9 + 2 * j];
        int64_t o = (int64_t)x[1] * c[16 + 2 * j] + (int64_t)x[3] * c[17 + 2 * j] +
                    (int64_t)x[5] * c[24 + 2 * j] + (int64_t)x[7] * c[25 + 2 * j];
        int32_t ew = wrap32(e), ow = wrap32(o);
        row[j] = sat16((int32_t)((uint32_t)ew + (uint32_t)ow) >> 11);
        row[7 - j] = sat16((int32_t)((uint32_t)ew - (uint32_t)ow) >> 11);
    }
}

void idct_column(const int16_t x[8], int16_t out[8]) {
    int16_t a = ssub(smul(13036, x[1]), x[7]);
    int16_t b = sadd(smul(x[7], 13036), x[1]);
    int16_t d = sadd(sadd(smul(x[5], -21746), x[5]), x[3]);
    int16_t e = ssub(x[5], sadd(smul(-21746, x[3]), x[3]));
    int16_t f = sadd(sadd(d, b), 1);
    int16_t g = sadd(ssub(a, e), 1);
    int16_t h = sadd(a, e);
    int16_t i = ssub(b, d);
    int16_t j = sadd(smul(x[6], 27146), x[2]);
    int16_t k = ssub(smul(27146, x[2]), x[6]);
    int16_t l = sadd(x[4], x[0]);
    int16_t m = ssub(l, j);
    int16_t n = (int16_t)(sadd(sadd(i, g), smul(-19195, sadd(i, g))) | 1);
    int16_t p = (int16_t)(sadd(smul(-19195, ssub(i, g)), ssub(i, g)) | 1);
    int16_t q = sadd(sadd(l, j), 32);
    int16_t s = ssub(x[0], x[4]);
    int16_t t = sadd(ssub(s, k), 31);
    int16_t u = sadd(sadd(s, k), 32);
    int16_t v = sadd(m, 31);
    out[0] = (int16_t)(sadd(f, q) >> 6);
    out[1] = (int16_t)(sadd(u, n) >> 6);
    out[2] = (int16_t)(sadd(t, p) >> 6);
    out[3] = (int16_t)(sadd(h, v) >> 6);
    out[4] = (int16_t)(ssub(v, h) >> 6);
    out[5] = (int16_t)(ssub(t, p) >> 6);
    out[6] = (int16_t)(ssub(u, n) >> 6);
    out[7] = (int16_t)(ssub(q, f) >> 6);
}

void idct_block(int16_t block[64], uint8_t rows, bool dc_only) {
    if (dc_only) {
        int16_t r0 = sat16(wrap32(1024 + (int32_t)block[0] * kRow[0][0]) >> 11);
        int16_t x[8] = {r0, 0, 0, 0, 0, 0, 0, 0};
        int16_t col[8];
        idct_column(x, col);
        for (int r = 0; r < 8; ++r)
            for (int c = 0; c < 8; ++c) block[r * 8 + c] = col[r];
        return;
    }
    for (int r = 0; r < 8; ++r) {
        if (rows & (1 << r)) {
            int16_t row[8];
            idct_row(&block[r * 8], kRow[kRowTable[r]], row);
            std::memcpy(&block[r * 8], row, sizeof(row));
        }
    }
    if (rows == 1) {
        for (int c = 0; c < 8; ++c) {
            int16_t x[8] = {block[c], 0, 0, 0, 0, 0, 0, 0};
            int16_t out[8];
            idct_column(x, out);
            for (int r = 0; r < 8; ++r) block[r * 8 + c] = out[r];
        }
        return;
    }
    for (int c = 0; c < 8; ++c) {
        int16_t x[8];
        for (int r = 0; r < 8; ++r) x[r] = block[r * 8 + c];
        int16_t out[8];
        idct_column(x, out);
        for (int r = 0; r < 8; ++r) block[r * 8 + c] = out[r];
    }
}

// ---------------- YCbCr → RGBA ----------------
inline int32_t scale_col(int32_t c, int32_t v) {
    return (int32_t)((uint32_t)c * (uint32_t)v) >> 16;
}

void ycbcr_row(const int16_t luma[16], const int16_t cb[8], const int16_t cr[8], uint8_t out[64]) {
    int32_t tb[16], tg[16], tr[16];
    for (int k = 0; k < 8; ++k) {
        int32_t cbv = cb[k], crv = cr[k];
        int32_t b = scale_col(116112, cbv);
        int32_t g = (int32_t)(0u - ((uint32_t)scale_col(46784, crv) + (uint32_t)scale_col(22544, cbv)));
        int32_t r = scale_col(91888, crv);
        tb[k * 2] = tb[k * 2 + 1] = b;
        tg[k * 2] = tg[k * 2 + 1] = g;
        tr[k * 2] = tr[k * 2 + 1] = r;
    }
    for (int x = 0; x < 16; ++x) {
        int32_t l = (int32_t)luma[x] + 128;
        int32_t r = (int32_t)((uint32_t)l + (uint32_t)tr[x]);
        int32_t g = (int32_t)((uint32_t)l + (uint32_t)tg[x]);
        int32_t b = (int32_t)((uint32_t)l + (uint32_t)tb[x]);
        out[x * 4 + 0] = (uint8_t)std::max(0, std::min(255, r));
        out[x * 4 + 1] = (uint8_t)std::max(0, std::min(255, g));
        out[x * 4 + 2] = (uint8_t)std::max(0, std::min(255, b));
        out[x * 4 + 3] = 255;
    }
}

// ---------------- 位读取器（LSB 优先）----------------
struct Bits {
    const uint8_t* data = nullptr;
    size_t len = 0;
    size_t next = 0;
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
        // reverse_bits of 16-bit value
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

// ---------------- Huffman 树/表 ----------------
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
    bool build(const Tree& tree) {
        std::memcpy(children, tree.children, sizeof(children));
        fill(tree, 30, 0, 0, table);
        return true;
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
    int decode_slow(Bits& bits, int32_t entry, int16_t& coeff, int& run) const {
        bits.consume((uint32_t)(entry & 0x3f));
        int node = (entry >> 8) & 0xff;
        while (node >= 16) {
            node = children[node][bits.peek() & 1];
            bits.consume(1);
        }
        if (node == 15) return 0;  // EOB
        if (node == 0) {
            int r = bits.run_selector_ready();
            if (r < 0) return -1;
            run = (int)runs[r] + 1;
            return 2;  // RUN
        }
        coeff = bits.signed_ready(node);
        return 1;  // COEFF
    }
};

const uint8_t kOrder[64] = {
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20,
    13, 6, 7, 14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59,
    52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

// 解码一个 AC 块：返回 false 表示码流错误
bool decode_ac_block(Bits& ac, const AcTable& ac_table, const uint8_t* q, int16_t block[64],
                     uint8_t& row_mask, bool& dc_only) {
    row_mask = 1;
    dc_only = true;
    int pos = 1;
    while (pos < 64) {
        ac.ensure(32);
        int32_t entry = ac_table.entry(ac.peek());
        int32_t tag = entry & kAcTagMask;
        if (tag == kAcTagCoeff) {
            ac.consume((uint32_t)(entry & 0x3f));
            int at = kOrder[pos];
            int16_t coeff = (int16_t)((int32_t)(int16_t)(entry >> 16) * (int32_t)q[at]);
            block[at] = coeff;
            row_mask |= (uint8_t)(1 << (at >> 3));
            if (coeff != 0) dc_only = false;
            ++pos;
        } else if (tag == kAcTagRun) {
            ac.consume((uint32_t)(entry & 0x3f));
            pos += entry >> 16;
            if (pos > 64) { return ac.check() && false; }
        } else if (tag == kAcTagEob) {
            ac.consume((uint32_t)(entry & 0x3f));
            break;
        } else {
            int16_t coeff = 0;
            int run = 0;
            int kind = ac_table.decode_slow(ac, entry, coeff, run);
            if (kind < 0) return false;
            if (kind == 0) break;
            if (kind == 1) {
                int at = kOrder[pos];
                int16_t c = (int16_t)((int32_t)coeff * (int32_t)q[at]);
                block[at] = c;
                row_mask |= (uint8_t)(1 << (at >> 3));
                if (c != 0) dc_only = false;
                ++pos;
            } else {
                pos += run;
                if (pos > 64) return false;
            }
        }
    }
    return ac.check();
}

bool alpha_sample(int16_t v, uint8_t& out) {
    if (v < -128 || v > 383) return false;
    out = (uint8_t)std::max<int>(0, std::min<int>(255, v));
    return true;
}

bool render_mcu(const int16_t samples[10][64], int x0, int y0, int w, int h, bool alpha,
                std::vector<uint8_t>& pixels) {
    int bh = std::min(16, h - y0), bw = std::min(16, w - x0);
    for (int y = 0; y < bh; ++y) {
        int luma_top = (y >> 3) * 2;
        int luma_off = (y & 7) * 8;
        int16_t luma[16];
        for (int k = 0; k < 8; ++k) {
            luma[k] = samples[luma_top][luma_off + k];
            luma[8 + k] = samples[luma_top + 1][luma_off + k];
        }
        int chroma_off = (y >> 1) * 8;
        int16_t cb[8], cr[8];
        for (int k = 0; k < 8; ++k) {
            cb[k] = samples[4][chroma_off + k];
            cr[k] = samples[5][chroma_off + k];
        }
        uint8_t out[64];
        ycbcr_row(luma, cb, cr, out);
        if (alpha) {
            int alpha_top = 6 + luma_top;
            for (int x = 0; x < bw; ++x) {
                uint8_t a = 255;
                if (!alpha_sample(samples[alpha_top + (x >> 3)][luma_off + (x & 7)], a)) return false;
                out[x * 4 + 3] = a;
            }
        }
        uint8_t* dst = &pixels[((size_t)(y0 + y) * w + x0) * 4];
        std::memcpy(dst, out, (size_t)bw * 4);
    }
    return true;
}

}  // namespace

bool jbpd_decode(const uint8_t* data, size_t size, bool alpha,
                 std::vector<uint8_t>& rgba, int& w, int& h, std::string* err) {
    auto fail = [&](const char* msg) { if (err) *err = msg; return false; };
    const char* sig = alpha ? "JBPE" : "JBPD";
    if (size < 44 || std::memcmp(data, sig, 4) != 0) return fail("expected bounded JBPD frame");
    uint32_t flags = rd32(data + 8);
    if ((flags & ~0x1000u) != 0x58c00002u) return fail("unsupported JBPD flags");
    uint32_t dim = rd32(data + 16);
    w = (int)(dim & 65535);
    h = (int)(dim >> 16);
    if (w == 0 || h == 0 || (uint64_t)w * (uint64_t)h > (64ull * 1024 * 1024) / 4 ||
        rd32(data + 20) != (alpha ? 32u : 24u))
        return fail("unsupported JBPD dimensions or bit depth");
    size_t head_size = alpha ? 336 : 272;
    uint32_t table_off = rd32(data + 4);
    uint64_t table = (uint64_t)table_off + 4;  // 非 CMV9：跳过 4 字节 tile mask
    if (table < 44 || table + head_size > size) return fail("JBPD table offset outside frame");
    const uint8_t* head = data + table;
    Tree dc_tree, ac_tree;
    if (!dc_tree.build(head, 64, err) || !ac_tree.build(head + 64, 64, err)) return false;
    DcTable dc_table;
    dc_table.build(dc_tree);
    AcTable ac_table;
    ac_table.build(ac_tree, head + 128);
    const uint8_t* quant = head + 144;
    size_t mcus = (size_t)((w + 15) / 16) * (size_t)((h + 15) / 16);
    int per_mcu = alpha ? 10 : 6;
    size_t layout = table + head_size;
    if (alpha) {
        if (layout + 4 > size || rd32(data + layout) != mcus * (size_t)per_mcu)
            return fail("JBPE DC count differs from the MCU grid");
        layout += 4;
    }
    if (layout + 4 > size) return fail("JBPD layout truncated");
    uint32_t layout_word = rd32(data + layout);
    int rows = layout_word & 255;
    int cols = (layout_word >> 8) & 255;
    int count = layout_word >> 16;
    if (rows != (h + 255) / 256 || cols != (w + 255) / 256 || count != rows * cols)
        return fail("JBPD tile grid differs from dimensions");
    if (layout + 4 + (size_t)count * 2 > size) return fail("JBPD tiles truncated");
    const uint8_t* tiles = data + layout + 4;
    size_t start = layout + (((size_t)4 + (size_t)count * 2 + 3) & ~(size_t)3);
    if (flags & 0x1000) {
        size_t mask_len = (((mcus + 7) / 8) + 3) & ~(size_t)3;
        start += mask_len;
    }
    if (start + 36 > size) return fail("JBPD streams outside frame");
    uint64_t split = (uint64_t)start + rd32(data + 28);
    uint64_t end = split + rd32(data + 32);
    if (split > size || end > size || split < start) return fail("JBPD stream offsets outside frame");
    Bits dc(data + start, (size_t)(split - start));
    Bits ac(data + split, (size_t)(end - split));
    size_t blocks = mcus * (size_t)per_mcu;
    std::vector<int16_t> values(blocks);
    int16_t previous = 0;
    for (size_t i = 0; i < blocks; ++i) {
        previous = (int16_t)(previous + dc_table.decode(dc));
        values[i] = previous;
    }
    if (!dc.check()) return fail("JBP DC bitstream truncated");
    rgba.assign((size_t)w * (size_t)h * 4, 0);
    size_t dc_index = 0;
    for (int tile = 0; tile < count; ++tile) {
        int ty = tile / cols * 256;
        int tx = tile % cols * 256;
        int nr = tiles[tile * 2], nc = tiles[tile * 2 + 1];
        if (nr != ((std::min(h - ty, 256) + 15) / 16) || nc != ((std::min(w - tx, 256) + 15) / 16))
            return fail("JBPD tile extent differs from grid");
        for (int by = 0; by < nr; ++by) {
            for (int bx = 0; bx < nc; ++bx) {
                int16_t samples[10][64];
                std::memset(samples, 0, sizeof(samples));
                for (int n = 0; n < per_mcu; ++n) {
                    const uint8_t* q = quant + (n < 4 ? 0 : (n < 6 ? 64 : 128));
                    samples[n][0] = (int16_t)((int32_t)values[dc_index++] * (int32_t)q[0]);
                    uint8_t row_mask = 1;
                    bool dc_only = true;
                    if (!decode_ac_block(ac, ac_table, q, samples[n], row_mask, dc_only)) {
                        if (err) *err = "JBPD AC bitstream error";
                        return false;
                    }
                    idct_block(samples[n], row_mask, dc_only);
                }
                if (!ac.check()) return fail("JBP AC bitstream truncated");
                if (!render_mcu(samples, tx + bx * 16, ty + by * 16, w, h, alpha, rgba)) {
                    if (err) *err = "JBPE alpha sample outside the verified clamp table";
                    return false;
                }
            }
        }
    }
    return true;
}

bool CmvIndex::parse(const uint8_t* data, size_t size, bool allow_alpha, std::string* err) {
    auto fail = [&](const char* msg) { if (err) *err = msg; return false; };
    if (size < 44) return fail("CMV header truncated");
    if (std::memcmp(data, "CMV6", 4) == 0) alpha = false;
    else if (std::memcmp(data, "CMV3", 4) == 0) alpha = false;  // R9: CVNS/旧版 CMVS（色恋華 op.cmv）同布局索引 + JBPD 帧
    else if (std::memcmp(data, "CMV8", 4) == 0 && allow_alpha) alpha = true;
    else return fail("unsupported CMV signature");
    uint32_t w[10];
    for (int i = 0; i < 10; ++i) w[i] = rd32(data + 4 + 4 * i);
    resource_offset = w[0];
    file_size = w[1];
    max_sequence = w[3];
    rate = w[4];
    rate_time = w[5];
    width = w[6];
    height = w[7];
    bit_count = w[8];
    audio_flag = w[9];
    if (file_size != size) return fail("CMV size field differs from the file length");
    if (rate == 0 || rate_time == 0) return fail("CMV frame rate is zero");
    uint64_t count = (uint64_t)max_sequence + 1;
    if (count > (1u << 20)) return fail("CMV entry count outside research limit");
    if (resource_offset != 44 + count * 20) return fail("CMV resources do not follow the index");
    if (44 + count * 20 > size) return fail("CMV index truncated");
    entries.resize((size_t)count);
    for (size_t i = 0; i < count; ++i) {
        const uint8_t* raw = data + 44 + i * 20;
        CmvEntry& e = entries[i];
        e.sequence = rd32(raw);
        e.stored_size = rd32(raw + 4);
        e.decoded_size = rd32(raw + 8);
        e.kind = rd32(raw + 12);
        e.offset = rd32(raw + 16);
        if ((uint64_t)resource_offset + e.offset + e.stored_size > size)
            return fail("CMV entry outside the file");
    }
    return true;
}

bool CmvIndex::audio_entry(const uint8_t* data, size_t size, uint32_t& offset, uint32_t& length) const {
    (void)data; (void)size;
    for (const auto& e : entries) {
        if (e.kind == 0) {
            offset = resource_offset + e.offset;
            length = e.stored_size;
            return true;
        }
    }
    return false;
}

bool CmvIndex::decode_frame(const uint8_t* data, size_t size, uint32_t frame,
                            std::vector<uint8_t>& rgba, std::string* err) const {
    auto fail = [&](const char* msg) { if (err) *err = msg; return false; };
    if (frame >= entries.size()) return fail("CMV frame index is not a video entry");
    const CmvEntry& e = entries[frame];
    if (e.kind != 2 || e.sequence != frame || frame >= max_sequence)
        return fail("CMV frame index is not a video entry");
    uint64_t channels = alpha ? 4 : 3;
    uint64_t decoded = (uint64_t)width * height * channels;
    if (bit_count != channels * 8 || (e.decoded_size != decoded && e.decoded_size != decoded + 54))
        return fail("CMV decoded frame size or bit depth unsupported");
    uint64_t off = (uint64_t)resource_offset + e.offset;
    if (off + e.stored_size > size) return fail("CMV entry outside the file");
    int w = 0, h = 0;
    // CMV3（旧版 CVNS/CMVS 视频，如 色恋華 data/video/op.cmv）：帧为独立 JBP1 流（24bpp，复用 PB2 codec 3/4 解码器）
    if (e.stored_size >= 4 && std::memcmp(data + off, "JBP1", 4) == 0) {
        if (alpha || bit_count != 24) return fail("CMV JBP1 frame requires 24-bit opaque output");
        if (!jbp1_stream_decode(data + off, e.stored_size, w, h, rgba, err)) return false;
        if ((uint32_t)w != width || (uint32_t)h != height) return fail("JBP1 dimensions differ from CMV header");
        return true;
    }
    if (!jbpd_decode(data + off, e.stored_size, alpha, rgba, w, h, err)) return false;
    if ((uint32_t)w != width || (uint32_t)h != height) return fail("JBPD dimensions differ from CMV header");
    return true;
}

}  // namespace vgemu
