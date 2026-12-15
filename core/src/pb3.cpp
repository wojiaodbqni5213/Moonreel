// VGEmu core — PB3 图像解码实现
#include "vgemu/pb3.h"

#include <algorithm>
#include <cstring>

namespace vgemu {
namespace {

inline int32_t mul32(int32_t a, int32_t b) { return (int32_t)((uint32_t)a * (uint32_t)b); }
inline int32_t add32(int32_t a, int32_t b) { return (int32_t)((uint32_t)a + (uint32_t)b); }
inline int32_t sub32(int32_t a, int32_t b) { return (int32_t)((uint32_t)a - (uint32_t)b); }
inline int32_t sar(int32_t a, int n) { return a >> n; }  // GCC: 算术右移

inline uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
inline int32_t rd32(const uint8_t* p) {
    return (int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24));
}

// ------------------------------------------------------------------ LZSS
void lzss_unpack(const uint8_t* in, size_t in_len, int bit_src, int data_src,
                 uint8_t* out, size_t out_size) {
    uint8_t frame[0x800] = {0};
    size_t dst = 0;
    int bit_mask = 0x80;
    int frame_offset = 0x7DE;
    while (dst < out_size) {
        if (bit_mask == 0) { bit_mask = 0x80; ++bit_src; }
        if (bit_src < 0 || (size_t)bit_src >= in_len) break;
        if (bit_mask & in[bit_src]) {
            if ((size_t)data_src + 1 >= in_len) break;
            int v = in[data_src] | (in[data_src + 1] << 8);
            data_src += 2;
            int count = (v & 0x1F) + 3;
            int offset = v >> 5;
            for (int i = 0; i < count && dst < out_size; ++i) {
                uint8_t b = frame[(i + offset) & 0x7FF];
                out[dst++] = b;
                frame[frame_offset] = b;
                frame_offset = (frame_offset + 1) & 0x7FF;
            }
        } else {
            if ((size_t)data_src >= in_len) break;
            uint8_t b = in[data_src++];
            out[dst++] = b;
            frame[frame_offset] = b;
            frame_offset = (frame_offset + 1) & 0x7FF;
        }
        bit_mask >>= 1;
    }
}

// ------------------------------------------------------------------ Type 1
bool unpack_v1(const uint8_t* in, size_t n, const Pb3Meta& m, std::vector<uint8_t>& out) {
    int w = m.width, h = m.height;
    int channels = m.bpp / 8;
    int stride = 4 * w;
    if (channels < 1 || channels > 4 || n < 0x34) return false;
    out.assign((size_t)stride * h, 0);
    int x_blocks = (w + 15) >> 4;
    int y_blocks = (h + 15) >> 4;
    int data1 = rd32(in + 0x2C), data2 = rd32(in + 0x30);
    std::vector<uint8_t> plane;
    for (int channel = 0; channel < channels; ++channel) {
        int channel_offset = 4 * channels;
        for (int i = 0; i < channel; ++i) {
            if (data1 + 4 * i + 4 > (int)n) return false;
            channel_offset += rd32(in + data1 + 4 * i);
        }
        int v21 = data1 + channel_offset;
        if (v21 < 0 || v21 + 12 > (int)n) return false;
        int a = rd32(in + v21), b = rd32(in + v21 + 4), channel_size = rd32(in + v21 + 8);
        if (channel_size < 0) return false;
        int bit_src = v21 + 12 + a + b;
        channel_offset = 4 * channels;
        for (int i = 0; i < channel; ++i) channel_offset += rd32(in + data2 + 4 * i);
        int data_src = data2 + channel_offset;
        plane.assign(channel_size, 0);
        lzss_unpack(in, n, bit_src, data_src, plane.data(), plane.size());

        size_t plane_src = 0;
        bit_src = v21 + 12;
        int bit_mask = 0x80;
        data_src = bit_src + a;
        int v68 = 16;
        for (int y = 0; y < y_blocks; ++y) {
            int row = 16 * y;
            int v66 = 16;
            int dst_origin = stride * row + channel;
            for (int x = 0; x < x_blocks; ++x) {
                int dst = dst_origin;
                int block_width = (v66 > w) ? (w - 16 * x) : 16;
                int block_height = (v68 > h) ? (h - row) : 16;
                if (bit_mask == 0) { ++bit_src; bit_mask = 0x80; }
                if (bit_src >= (int)n) return false;
                if (bit_mask & in[bit_src]) {
                    if (data_src >= (int)n) return false;
                    uint8_t bc = in[data_src++];
                    for (int j = 0; j < block_height; ++j) {
                        int p = dst;
                        for (int i = 0; i < block_width; ++i) { out[p] = bc; p += 4; }
                        dst += stride;
                    }
                } else {
                    for (int j = 0; j < block_height; ++j) {
                        int p = dst;
                        for (int i = 0; i < block_width; ++i) {
                            if (plane_src >= plane.size()) return false;
                            out[p] = plane[plane_src++];
                            p += 4;
                        }
                        dst += stride;
                    }
                }
                bit_mask >>= 1;
                v66 += 16;
                dst_origin += 64;
            }
            v68 += 16;
        }
    }
    return true;
}

// ------------------------------------------------------------------ Type 5
bool unpack_v5(const uint8_t* in, size_t n, const Pb3Meta& m, std::vector<uint8_t>& out) {
    int w = m.width, h = m.height;
    size_t stride = (size_t)4 * w;
    size_t out_len = stride * h;
    out.assign(out_len, 0);
    for (int i = 0; i < 4; ++i) {
        if (8 * i + 0x40 > (int)n) return false;
        int bit_src = 0x54 + rd32(in + 8 * i + 0x34);
        int data_src = 0x54 + rd32(in + 8 * i + 0x38);
        uint8_t frame[0x800] = {0};
        int frame_offset = 0x7DE;
        uint8_t accum = 0;
        int bit_mask = 0x80;
        size_t dst = i;
        while (dst < out_len) {
            if (bit_mask == 0) { ++bit_src; bit_mask = 0x80; }
            if (bit_src < 0 || (size_t)bit_src >= n) return false;
            if (bit_mask & in[bit_src]) {
                if ((size_t)data_src + 1 >= n) return false;
                int v = in[data_src] | (in[data_src + 1] << 8);
                data_src += 2;
                int count = (v & 0x1F) + 3;
                int offset = v >> 5;
                for (int k = 0; k < count; ++k) {
                    uint8_t b = frame[(k + offset) & 0x7FF];
                    frame[frame_offset] = b;
                    frame_offset = (frame_offset + 1) & 0x7FF;
                    accum = (uint8_t)(accum + b);
                    if (dst >= out_len) break;
                    out[dst] = accum;
                    dst += 4;
                }
            } else {
                if ((size_t)data_src >= n) return false;
                uint8_t b = in[data_src++];
                frame[frame_offset] = b;
                frame_offset = (frame_offset + 1) & 0x7FF;
                accum = (uint8_t)(accum + b);
                out[dst] = accum;
                dst += 4;
            }
            bit_mask >>= 1;
        }
    }
    return true;
}

// ------------------------------------------------------------------ Type 6/8
static const uint8_t kNameKeyV6[16] = {0xA6, 0x75, 0xF3, 0x9C, 0xC5, 0x69, 0x78, 0xA3,
                                       0x3E, 0xA5, 0x4F, 0x79, 0x59, 0xFE, 0x3A, 0xC7};

std::string v6_base_name(const uint8_t* in, size_t n) {
    char nb[0x20];
    int len = 0;
    for (int i = 0; i < 0x20; ++i) {
        uint8_t c = (i + 0x34 < (int)n) ? (uint8_t)(in[0x34 + i] ^ kNameKeyV6[i & 0xF]) : 0;
        if (c == 0) break;
        nb[len++] = (char)c;
    }
    // 名字为 Shift-JIS，但本作底图名均为 ASCII；直接按字节拼接
    return std::string(nb, len) + ".pb3";
}

bool unpack_v6(const uint8_t* in, size_t n, const Pb3Meta& m, const Image& base, Image& out) {
    int w = m.width, h = m.height;
    size_t stride = (size_t)4 * w;
    if (base.width != w || base.height != h) return false;
    out = base;
    out.has_alpha = true;
    if (n < 0x34) return false;
    int bit_src = 0x20 + rd32(in + 0x0C);
    int data_src = bit_src + rd32(in + 0x2C);
    int overlay_size = rd32(in + 0x18);
    if (overlay_size < 0 || overlay_size > (1 << 28)) return false;
    std::vector<uint8_t> overlay(overlay_size);
    lzss_unpack(in, n, bit_src, data_src, overlay.data(), overlay.size());
    if (overlay.size() < 8) return false;

    bit_src = 8;
    data_src = 8 + rd32(overlay.data());
    int bit_mask = 0x80;
    int x_blocks = (w + 7) >> 3;
    int y_blocks = (h + 7) >> 3;
    int hh = 0;
    size_t dst_origin = 0;
    while (y_blocks > 0) {
        int ww = 0;
        for (int x = 0; x < x_blocks; ++x) {
            if (bit_mask == 0) { ++bit_src; bit_mask = 0x80; }
            if (bit_src < 0 || (size_t)bit_src >= overlay.size()) return false;
            if (!(bit_mask & overlay[bit_src])) {
                size_t dst = 8 * (dst_origin + 4 * (size_t)x);
                int x_count = std::min(8, w - ww);
                int y_count = std::min(8, h - hh);
                for (int v30 = 0; v30 < y_count; ++v30) {
                    size_t count = (size_t)4 * x_count;
                    if ((size_t)data_src + count > overlay.size() || dst + count > out.bgra.size()) return false;
                    memcpy(out.bgra.data() + dst, overlay.data() + data_src, count);
                    data_src += (int)count;
                    dst += stride;
                }
            }
            bit_mask >>= 1;
            ww += 8;
        }
        dst_origin += stride;
        hh += 8;
        --y_blocks;
    }
    return true;
}

// ------------------------------------------------------------------ JBP (Type 2/3)
static const uint8_t kZigzag[64] = {
    1,  8,  16, 9,  2,  3,  10, 17,
    24, 32, 25, 18, 11, 4,  5,  12,
    19, 26, 33, 40, 48, 41, 34, 27,
    20, 13, 6,  7,  14, 21, 28, 35,
    42, 49, 56, 57, 50, 43, 36, 29,
    22, 15, 23, 30, 37, 44, 51, 58,
    59, 52, 45, 38, 31, 39, 46, 53,
    60, 61, 54, 47, 55, 62, 63, 0};

static uint8_t g_rev_bits[256];
static bool g_rev_init = false;
static void init_rev_bits() {
    if (g_rev_init) return;
    for (int i = 0; i < 256; ++i) {
        int r = 0, x = i;
        for (int b = 0; b < 8; ++b) { r = (r << 1) | (x & 1); x >>= 1; }
        g_rev_bits[i] = (uint8_t)r;
    }
    g_rev_init = true;
}

struct JBitStream {
    const uint8_t* d;
    int pos, end;
    uint32_t bits = 0;
    int cached = 0;
    bool ok = true;

    JBitStream(const uint8_t* data, int offset, int length) : d(data), pos(offset), end(offset + length) {}

    int get_bits(int count) {
        while (cached < count) {
            if (pos >= end) { ok = false; return 0; }
            bits = (bits << 8) | g_rev_bits[d[pos++]];
            cached += 8;
        }
        cached -= count;
        return (int)((bits >> cached) & ((1u << count) - 1));
    }
    int next_bit() { return get_bits(1); }
};

struct HuffmanTree {
    const uint8_t* base;  // 16 字节（symbol -> run length 值）
    int leaf_count = 16;
    int nodes[0x400] = {0};
    int root = 0;
    static constexpr uint32_t kMaxFreq = 2100000000u;

    void build(const uint8_t* tree_data, uint32_t* freq /* 32 项 */) {
        base = tree_data;
        leaf_count = 16;
        int depth = 16;
        for (;;) {
            int l = -1;
            uint32_t mn = kMaxFreq - 1;
            for (int i = 0; i < depth; ++i)
                if (freq[i] < mn) { mn = freq[i]; l = i; }
            int r = -1;
            mn = kMaxFreq - 1;
            for (int i = 0; i < depth; ++i)
                if (i != l && freq[i] < mn) { mn = freq[i]; r = i; }
            if (l < 0 || r < 0) break;
            nodes[depth] = l;
            nodes[depth + 0x200] = r;
            freq[depth] = freq[l] + freq[r];
            ++depth;
            freq[l] = kMaxFreq;
            freq[r] = kMaxFreq;
            if (depth >= 0x3FF) break;
        }
        root = depth - 1;
    }
    int read(JBitStream& bits) {
        int v = root;
        while (v >= leaf_count) {
            if (v < 0 || v >= 0x400) return 0;
            v = nodes[v + (bits.next_bit() << 9)];
        }
        return v;
    }
};

inline uint8_t clamp_ycc(int c) {
    if (c < 0) return 0;
    if (c < 0x100) return 0;
    if (c < 0x200) return (uint8_t)(c - 0x100);
    return 0xFF;
}

void dct(int16_t* tbl, const uint8_t* q) {
    int p = 0, qq = 0;
    for (int i = 0; i < 8; ++i) {
        if (tbl[p + 0x08] == 0 && tbl[p + 0x10] == 0 && tbl[p + 0x18] == 0 &&
            tbl[p + 0x20] == 0 && tbl[p + 0x28] == 0 && tbl[p + 0x30] == 0 && tbl[p + 0x38] == 0) {
            int16_t v = (int16_t)mul32(tbl[p], q[qq]);
            tbl[p] = tbl[p + 8] = tbl[p + 16] = tbl[p + 24] = tbl[p + 32] = tbl[p + 40] = tbl[p + 48] = tbl[p + 56] = v;
        } else {
            int32_t c = mul32(q[qq + 0x10], tbl[p + 0x10]);
            int32_t d = mul32(q[qq + 0x30], tbl[p + 0x30]);
            int32_t x = sar(mul32(add32(c, d), 35467), 16);
            c = add32(sar(mul32(c, 50159), 16), x);
            d = add32(sar(mul32(d, -121094), 16), x);
            int32_t a = mul32(tbl[p], q[qq]);
            int32_t b = mul32(tbl[p + 0x20], q[qq + 0x20]);
            int32_t w = add32(add32(a, b), c);
            x = sub32(add32(a, b), c);
            int32_t y = add32(sub32(a, b), d);
            int32_t z = sub32(sub32(a, b), d);

            c = mul32(tbl[p + 0x38], q[qq + 0x38]);
            d = mul32(tbl[p + 0x28], q[qq + 0x28]);
            a = mul32(tbl[p + 0x18], q[qq + 0x18]);
            b = mul32(tbl[p + 0x08], q[qq + 0x08]);
            int32_t nn = sar(mul32(add32(add32(add32(a, b), c), d), 77062), 16);
            int32_t u = add32(add32(add32(nn, sar(mul32(c, 19571), 16)), sar(mul32(add32(c, a), -128553), 16)), sar(mul32(add32(c, b), -58980), 16));
            int32_t v = add32(add32(add32(nn, sar(mul32(d, 134553), 16)), sar(mul32(add32(d, b), -25570), 16)), sar(mul32(add32(d, a), -167963), 16));
            int32_t t = add32(add32(add32(nn, sar(mul32(b, 98390), 16)), sar(mul32(add32(d, b), -25570), 16)), sar(mul32(add32(c, b), -58980), 16));
            int32_t s = add32(add32(add32(nn, sar(mul32(a, 201373), 16)), sar(mul32(add32(c, a), -128553), 16)), sar(mul32(add32(d, a), -167963), 16));
            tbl[p] = (int16_t)add32(w, t);
            tbl[p + 0x38] = (int16_t)sub32(w, t);
            tbl[p + 0x08] = (int16_t)add32(y, s);
            tbl[p + 0x30] = (int16_t)sub32(y, s);
            tbl[p + 0x10] = (int16_t)add32(z, v);
            tbl[p + 0x28] = (int16_t)sub32(z, v);
            tbl[p + 0x18] = (int16_t)add32(x, u);
            tbl[p + 0x20] = (int16_t)sub32(x, u);
        }
        ++p;
        ++qq;
    }
    p = 0;
    for (int i = 0; i < 8; ++i) {
        int32_t a = tbl[p], c = tbl[p + 2], b = tbl[p + 4], d = tbl[p + 6];
        int32_t x = sar(mul32(add32(c, d), 35467), 16);
        c = add32(sar(mul32(c, 50159), 16), x);
        d = add32(sar(mul32(d, -121094), 16), x);
        int32_t w = add32(add32(a, b), c);
        x = sub32(add32(a, b), c);
        int32_t y = add32(sub32(a, b), d);
        int32_t z = sub32(sub32(a, b), d);

        d = tbl[p + 5]; b = tbl[p + 1]; c = tbl[p + 7]; a = tbl[p + 3];
        int32_t nn = sar(mul32(add32(add32(add32(a, b), c), d), 77062), 16);
        int32_t s = add32(add32(add32(nn, sar(mul32(a, 201373), 16)), sar(mul32(add32(a, c), -128553), 16)), sar(mul32(add32(a, d), -167963), 16));
        int32_t t = add32(add32(add32(nn, sar(mul32(b, 98390), 16)), sar(mul32(add32(b, c), -58980), 16)), sar(mul32(add32(b, d), -25570), 16));
        int32_t u = add32(add32(add32(nn, sar(mul32(c, 19571), 16)), sar(mul32(add32(b, c), -58980), 16)), sar(mul32(add32(a, c), -128553), 16));
        int32_t v = add32(add32(add32(nn, sar(mul32(d, 134553), 16)), sar(mul32(add32(b, d), -25570), 16)), sar(mul32(add32(a, d), -167963), 16));
        tbl[p] = (int16_t)sar(add32(w, t), 3);
        tbl[p + 7] = (int16_t)sar(sub32(w, t), 3);
        tbl[p + 1] = (int16_t)sar(add32(y, s), 3);
        tbl[p + 6] = (int16_t)sar(sub32(y, s), 3);
        tbl[p + 2] = (int16_t)sar(add32(z, v), 3);
        tbl[p + 5] = (int16_t)sar(sub32(z, v), 3);
        tbl[p + 3] = (int16_t)sar(add32(x, u), 3);
        tbl[p + 4] = (int16_t)sar(sub32(x, u), 3);
        p += 8;
    }
}

void ycc2rgb(uint8_t* out, int stride, int dc, int ac, const int16_t* dy, const int16_t* dcb,
             const int16_t* dcr, int cbcr_src) {
    int y_src = 0;
    for (int yy = 0; yy < 4; ++yy) {
        for (int xx = 0; xx < 4; ++xx) {
            int32_t cb = dcb[cbcr_src], cr = dcr[cbcr_src];
            int32_t r = sar(mul32(cr, 0x166F0), 16);
            int32_t g = add32(sar(mul32(cb, 0x5810), 16), sar(mul32(cr, 0xB6C0), 16));
            int32_t b = sar(mul32(cb, 0x1C590), 16);
            int32_t c0 = dy[y_src] + 0x180;
            int32_t c1 = dy[y_src + 1] + 0x180;
            int32_t c8 = dy[y_src + 8] + 0x180;
            int32_t c9 = dy[y_src + 9] + 0x180;
            out[dc] = clamp_ycc(c0 + b);
            out[ac + 1 - stride] = clamp_ycc(c0 - g);
            out[ac + 2 - stride] = clamp_ycc(c0 + r);
            out[ac + 4 - stride] = clamp_ycc(c1 + b);
            out[ac + 5 - stride] = clamp_ycc(c1 - g);
            out[ac + 6 - stride] = clamp_ycc(c1 + r);
            out[ac] = clamp_ycc(c8 + b);
            out[ac + 1] = clamp_ycc(c8 - g);
            out[ac + 2] = clamp_ycc(c8 + r);
            out[ac + 4] = clamp_ycc(c9 + b);
            out[ac + 5] = clamp_ycc(c9 - g);
            out[ac + 6] = clamp_ycc(c9 + r);
            y_src += 2;
            dc += 8;
            ac += 8;
            ++cbcr_src;
        }
        dc += stride * 2 - 32;
        ac += stride * 2 - 32;
        y_src += 8;
        cbcr_src += 4;
    }
}

bool jbp_unpack(const uint8_t* in, size_t n, int offset, int& out_stride, std::vector<uint8_t>& out, int& out_aw, int& out_ah) {
    if (offset + 0x24 > (int)n) return false;
    int data_pos = rd32(in + offset + 4) + offset;
    uint32_t fmt = (uint32_t)rd32(in + offset + 8);
    int width = rd16(in + offset + 0x10);
    int height = rd16(in + offset + 0x12);
    int dc_bits = rd32(in + offset + 0x1C);
    int ac_bits = rd32(in + offset + 0x20);
    int align = (fmt >> 28) & 3;
    int aw, ah;
    if (align == 0) { aw = (width + 7) & ~7; ah = (height + 7) & ~7; }
    else if (align == 1) { aw = (width + 0xF) & ~0xF; ah = (height + 0xF) & ~0xF; }
    else if (align == 2) { aw = (width + 0x1F) & ~0x1F; ah = (height + 0xF) & ~0xF; }
    else return false;
    int bx = aw >> 4, by = ah >> 4;
    int stride = 4 * aw;
    out.assign((size_t)stride * ah, 0);
    out_stride = stride; out_aw = aw; out_ah = ah;

    int tree_pos = data_pos + 0x80;
    if (tree_pos + 0x10 > (int)n) return false;
    uint8_t tree_data[0x10];
    for (int i = 0; i < 0x10; ++i) tree_data[i] = (uint8_t)(in[tree_pos + i] + 1);
    uint32_t freq[32];
    memset(freq, 0, sizeof(freq));
    for (int i = 0; i < 16; ++i) freq[i] = (uint32_t)rd32(in + data_pos + 4 * i);
    HuffmanTree tree_dc;
    tree_dc.build(tree_data, freq);
    memset(freq, 0, sizeof(freq));
    for (int i = 0; i < 16; ++i) freq[i] = (uint32_t)rd32(in + data_pos + 0x40 + 4 * i);
    HuffmanTree tree_ac;
    tree_ac.build(tree_data, freq);

    int quant_pos = tree_pos + 0x10;
    uint8_t quant_y[0x40] = {0}, quant_c[0x40] = {0};
    if (fmt & 0x8000000) {
        if (quant_pos + 0x80 > (int)n) return false;
        for (int i = 0; i < 0x40; ++i) {
            quant_y[i] = in[quant_pos + i];
            quant_c[i] = in[quant_pos + i + 0x40];
        }
    }
    int bits_offset = quant_pos + 0x80;
    JBitStream bits_dc(in, bits_offset, dc_bits);
    JBitStream bits_ac(in, bits_offset + dc_bits, ac_bits);

    int total = bx * by;
    std::vector<int16_t> blocks((size_t)total * 6);
    uint32_t prev_v = 0;
    for (int i = 0; i < total * 6; ++i) {
        int bc = tree_dc.read(bits_dc);
        int32_t v;
        if (bc == 0) v = 0;
        else {
            v = bits_dc.get_bits(bc);
            if (v < (1 << (bc - 1))) v -= (1 << bc) - 1;
        }
        prev_v += (uint32_t)v;
        blocks[i] = (int16_t)prev_v;
        if (!bits_dc.ok) return false;
    }

    int16_t dct_table[6][64];
    for (int y = 0; y < by; ++y) {
        int dst1 = y * stride * 16;
        int dst2 = dst1 + stride * 9;
        for (int x = 0; x < bx; ++x) {
            for (int nn = 0; nn < 6; ++nn) {
                memset(dct_table[nn], 0, sizeof(dct_table[nn]));
                dct_table[nn][0] = blocks[((size_t)y * bx + x) * 6 + nn];
                int i = 0;
                while (i < 63) {
                    int bc = tree_ac.read(bits_ac);
                    if (bc == 15) break;
                    if (bc == 0) {
                        int node_idx = 0;
                        while (bits_ac.next_bit() != 0) ++node_idx;
                        if (node_idx >= 16) return false;
                        i += tree_ac.base[node_idx];
                    } else {
                        int32_t v = bits_ac.get_bits(bc);
                        if (v < (1 << (bc - 1))) v -= (1 << bc) - 1;
                        if (i >= 0 && i < 63) dct_table[nn][kZigzag[i]] = (int16_t)v;
                        ++i;
                    }
                    if (!bits_ac.ok) return false;
                }
            }
            for (int nn = 0; nn < 4; ++nn) dct(dct_table[nn], quant_y);
            for (int nn = 4; nn < 6; ++nn) dct(dct_table[nn], quant_c);

            ycc2rgb(out.data(), stride, dst1, dst1 + stride, dct_table[0], dct_table[4], dct_table[5], 0);
            ycc2rgb(out.data(), stride, dst1 + 32, dst1 + stride + 32, dct_table[1], dct_table[4], dct_table[5], 4);
            ycc2rgb(out.data(), stride, dst2 - stride, dst2, dct_table[2], dct_table[4], dct_table[5], 32);
            ycc2rgb(out.data(), stride, dst2 - stride + 32, dst2 + 32, dct_table[3], dct_table[4], dct_table[5], 36);
            dst1 += 64;
            dst2 += 64;
        }
    }
    return true;
}

bool unpack_jbp(const uint8_t* in, size_t n, const Pb3Meta& m, Image& img) {
    int w = m.width, h = m.height;
    int m_stride = 4 * w;
    int alpha_pos = rd32(in + 0x2C);
    int stride = 0, aw = 0, ah = 0;
    std::vector<uint8_t> out;
    if (!jbp_unpack(in, n, 0x34, stride, out, aw, ah)) return false;
    if (stride != m_stride) {
        int src = stride, dst = m_stride;
        for (int y = 1; y < h; ++y) {
            memmove(out.data() + dst, out.data() + src, m_stride);
            src += stride;
            dst += m_stride;
        }
        out.resize((size_t)m_stride * h);
    }
    bool has_alpha = false;
    if (m.bpp == 32 && alpha_pos > 0) {
        has_alpha = true;
        size_t dst = 3;
        size_t end = (size_t)m_stride * h;
        size_t ap = (size_t)alpha_pos;
        while (dst < end) {
            if (ap >= n) break;
            uint8_t alpha = in[ap++];
            if (alpha != 0 && alpha != 0xFF) {
                out[dst] = alpha;
                dst += 4;
            } else {
                if (ap >= n) break;
                int count = in[ap++];
                while (count-- > 0 && dst < end) {
                    out[dst] = alpha;
                    dst += 4;
                }
            }
        }
    }
    img.width = w; img.height = h; img.has_alpha = has_alpha;
    img.bgra = std::move(out);
    return true;
}

}  // namespace

std::vector<uint8_t> Image::to_rgba() const {
    std::vector<uint8_t> rgba(bgra.size());
    size_t np = bgra.size() / 4;
    for (size_t i = 0; i < np; ++i) {
        rgba[i * 4 + 0] = bgra[i * 4 + 2];
        rgba[i * 4 + 1] = bgra[i * 4 + 1];
        rgba[i * 4 + 2] = bgra[i * 4 + 0];
        rgba[i * 4 + 3] = has_alpha ? bgra[i * 4 + 3] : 255;
    }
    return rgba;
}

bool pb3_read_meta(const uint8_t* data, size_t size, Pb3Meta& out) {
    if (size < 0x34 || memcmp(data, "PB3B", 4) != 0) return false;
    out.input_size = rd32(data + 4);
    out.subtype = rd32(data + 0x18);
    out.type = rd16(data + 0x1C);
    out.width = rd16(data + 0x1E);
    out.height = rd16(data + 0x20);
    out.bpp = rd16(data + 0x22);
    return true;
}

bool pb3_decode(const uint8_t* data, size_t size, Image& out, const Pb3BaseLoader& base_loader, std::string* err) {
    init_rev_bits();
    Pb3Meta m;
    if (!pb3_read_meta(data, size, m)) {
        if (err) *err = "not PB3B or truncated";
        return false;
    }
    switch (m.type) {
        case 1: {
            if (m.subtype != 0x10) { if (err) *err = "PB3 type1 subtype != 0x10"; return false; }
            out.width = m.width; out.height = m.height; out.has_alpha = (m.bpp == 32);
            return unpack_v1(data, size, m, out.bgra);
        }
        case 2:
        case 3:
            return unpack_jbp(data, size, m, out);
        case 5: {
            out.width = m.width; out.height = m.height; out.has_alpha = true;
            return unpack_v5(data, size, m, out.bgra);
        }
        case 6:
        case 8: {
            if (!base_loader) { if (err) *err = "type 6/8 needs base loader"; return false; }
            std::string bname = v6_base_name(data, size);
            std::vector<uint8_t> base_raw;
            if (!base_loader(bname, base_raw)) { if (err) *err = "base image not found: " + bname; return false; }
            Image base;
            if (!pb3_decode(base_raw.data(), base_raw.size(), base, base_loader, err)) return false;
            return unpack_v6(data, size, m, base, out);
        }
        default:
            if (err) *err = "unsupported PB3 type " + std::to_string(m.type);
            return false;
    }
}

}  // namespace vgemu
