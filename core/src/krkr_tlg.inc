// VGEmu core — KiriKiri TLG 图像解码（TLG0 容器 / TLG5 / TLG6）
// 说明：TLG 是 KiriKiri 常见图像格式（旧式 XP3 资源/汉化补丁大量使用 .tlg）。
// 算法对照 GARbro ArcFormats/KiriKiri/ImageTLG.cs（原始实现 W.Dee，GPL/BSD 风格公开算法）移植为 C++。
// 输出 Image.bgra（BGRA8888，与 png/jpeg 解码结果一致）。
// 本文件被 krkr_host.cpp 在匿名命名空间内 #include。
#pragma once

namespace tlg_detail {

inline uint32_t rd32(const uint8_t* b, size_t n, size_t p) {
    uint32_t v = 0;
    for (int k = 0; k < 4; ++k)
        if (p + (size_t)k < n) v |= (uint32_t)b[p + (size_t)k] << (8 * k);
    return v;
}
inline int32_t rdi32(const uint8_t* b, size_t n, size_t p) { return (int32_t)rd32(b, n, p); }
inline uint16_t rd16(const uint8_t* b, size_t n, size_t p) {
    uint16_t v = 0;
    if (p < n) v |= b[p];
    if (p + 1 < n) v |= (uint16_t)b[p + 1] << 8;
    return v;
}

// ------------------------------------------------------------ TLG5 slide LZSS（TLG5 与 TLG6 滤镜表共用）
inline int tlg5_decompress_slide(uint8_t* outbuf, size_t out_cap, const uint8_t* inbuf, size_t inbuf_size,
                                 uint8_t* text, int initialr) {
    int r = initialr;
    uint32_t flags = 0;
    size_t o = 0;
    for (size_t i = 0; i < inbuf_size;) {
        if (((flags >>= 1) & 256) == 0) {
            flags = (uint32_t)inbuf[i++] | 0xff00u;
            if (i > inbuf_size) break;
        }
        if (0 != (flags & 1)) {
            // match token（GARbro: flag bit 1 = 引用，0 = 字面量）
            if (i + 1 >= inbuf_size) break;
            int mpos = inbuf[i] | ((inbuf[i + 1] & 0xf) << 8);
            int mlen = (inbuf[i + 1] & 0xf0) >> 4;
            i += 2;
            mlen += 3;
            if (mlen == 18) {
                if (i >= inbuf_size) break;
                mlen += inbuf[i++];
            }
            while (0 != mlen--) {
                uint8_t c = text[mpos++];
                mpos &= (4096 - 1);
                if (o < out_cap) outbuf[o++] = c;
                text[r++] = c;
                r &= (4096 - 1);
            }
        } else {
            if (i >= inbuf_size) break;
            uint8_t c = inbuf[i++];
            if (o < out_cap) outbuf[o++] = c;
            text[r++] = c;
            r &= (4096 - 1);
        }
    }
    return r;
}

// ------------------------------------------------------------ TLG6 Golomb 表
struct GolombTables {
    uint8_t lz[4096];
    int8_t bl[1024][4];
    GolombTables() {
        for (int i = 0; i < 4096; ++i) {
            int cnt = 0, j;
            for (j = 1; j != 4096 && 0 == (i & j); j <<= 1, cnt++);
            cnt++;
            if (j == 4096) cnt = 0;
            lz[i] = (uint8_t)cnt;
        }
        static const short comp[4][9] = {
            {3, 7, 15, 27, 63, 108, 223, 448, 130},
            {3, 5, 13, 24, 51, 95, 192, 384, 257},
            {2, 5, 12, 21, 39, 86, 155, 320, 384},
            {2, 3, 9, 18, 33, 61, 129, 258, 511},
        };
        for (int n = 0; n < 4; ++n) {
            int a = 0;
            for (int i = 0; i < 9; ++i)
                for (int j = 0; j < comp[n][i]; ++j) bl[a++][n] = (int8_t)i;
        }
    }
};
inline const GolombTables& golomb_tables() {
    static const GolombTables t;
    return t;
}

inline void golomb_values_for_first(uint32_t* pixelbuf, int pixel_count, const uint8_t* bit_pool, size_t bp_n) {
    const uint8_t* lz = golomb_tables().lz;
    const int8_t (*bl)[4] = golomb_tables().bl;
    size_t bit_pool_index = 0;
    int n = 4 - 1;
    int a = 0;
    int bit_pos = 1;
    bool zero = 0 == (bit_pool[bit_pool_index] & 1);
    for (int pixel = 0; pixel < pixel_count;) {
        int count;
        {
            uint32_t t = rd32(bit_pool, bp_n, bit_pool_index) >> bit_pos;
            int b = lz[t & 4095];
            int bit_count = b;
            while (0 == b) {
                bit_count += 12;
                bit_pos += 12;
                bit_pool_index += (size_t)(bit_pos >> 3);
                bit_pos &= 7;
                t = rd32(bit_pool, bp_n, bit_pool_index) >> bit_pos;
                b = lz[t & 4095];
                bit_count += b;
            }
            bit_pos += b;
            bit_pool_index += (size_t)(bit_pos >> 3);
            bit_pos &= 7;
            bit_count--;
            count = 1 << bit_count;
            count += (int)((rd32(bit_pool, bp_n, bit_pool_index) >> bit_pos) & (uint32_t)(count - 1));
            bit_pos += bit_count;
            bit_pool_index += (size_t)(bit_pos >> 3);
            bit_pos &= 7;
        }
        if (zero) {
            do { pixelbuf[pixel++] = 0; } while (0 != --count && pixel < pixel_count + 64);
            zero = !zero;
        } else {
            do {
                int k = bl[a][n];
                uint32_t t = rd32(bit_pool, bp_n, bit_pool_index) >> bit_pos;
                int bit_count, b;
                if (0 != t) {
                    b = lz[t & 4095];
                    bit_count = b;
                    while (0 == b) {
                        bit_count += 12;
                        bit_pos += 12;
                        bit_pool_index += (size_t)(bit_pos >> 3);
                        bit_pos &= 7;
                        t = rd32(bit_pool, bp_n, bit_pool_index) >> bit_pos;
                        b = lz[t & 4095];
                        bit_count += b;
                    }
                    bit_count--;
                } else {
                    bit_pool_index += 5;
                    bit_count = bit_pool[bit_pool_index - 1 < bp_n ? bit_pool_index - 1 : bp_n - 1];
                    bit_pos = 0;
                    t = rd32(bit_pool, bp_n, bit_pool_index);
                    b = 0;
                }
                int v = (bit_count << k) + (int)((t >> b) & ((1u << k) - 1));
                int sign = (v & 1) - 1;
                v >>= 1;
                a += v;
                if (pixel < pixel_count + 64) pixelbuf[pixel++] = (uint8_t)((v ^ sign) + sign + 1);
                bit_pos += b;
                bit_pos += k;
                bit_pool_index += (size_t)(bit_pos >> 3);
                bit_pos &= 7;
                if (--n < 0) {
                    a >>= 1;
                    n = 4 - 1;
                }
            } while (0 != --count);
            zero = !zero;
        }
    }
}

inline void golomb_values(uint32_t* pixelbuf, int offset, int pixel_count, const uint8_t* bit_pool, size_t bp_n) {
    const uint8_t* lz = golomb_tables().lz;
    const int8_t (*bl)[4] = golomb_tables().bl;
    uint32_t mask = ~(0xffu << offset);
    size_t bit_pool_index = 0;
    int n = 4 - 1;
    int a = 0;
    int bit_pos = 1;
    bool zero = 0 == (bit_pool[bit_pool_index] & 1);
    for (int pixel = 0; pixel < pixel_count;) {
        int count;
        {
            uint32_t t = rd32(bit_pool, bp_n, bit_pool_index) >> bit_pos;
            int b = lz[t & 4095];
            int bit_count = b;
            while (0 == b) {
                bit_count += 12;
                bit_pos += 12;
                bit_pool_index += (size_t)(bit_pos >> 3);
                bit_pos &= 7;
                t = rd32(bit_pool, bp_n, bit_pool_index) >> bit_pos;
                b = lz[t & 4095];
                bit_count += b;
            }
            bit_pos += b;
            bit_pool_index += (size_t)(bit_pos >> 3);
            bit_pos &= 7;
            bit_count--;
            count = 1 << bit_count;
            count += (int)((rd32(bit_pool, bp_n, bit_pool_index) >> bit_pos) & (uint32_t)(count - 1));
            bit_pos += bit_count;
            bit_pool_index += (size_t)(bit_pos >> 3);
            bit_pos &= 7;
        }
        if (zero) {
            do { if (pixel < pixel_count) pixelbuf[pixel] &= mask; ++pixel; } while (0 != --count);
            zero = !zero;
        } else {
            do {
                int k = bl[a][n];
                uint32_t t = rd32(bit_pool, bp_n, bit_pool_index) >> bit_pos;
                int bit_count, b;
                if (0 != t) {
                    b = lz[t & 4095];
                    bit_count = b;
                    while (0 == b) {
                        bit_count += 12;
                        bit_pos += 12;
                        bit_pool_index += (size_t)(bit_pos >> 3);
                        bit_pos &= 7;
                        t = rd32(bit_pool, bp_n, bit_pool_index) >> bit_pos;
                        b = lz[t & 4095];
                        bit_count += b;
                    }
                    bit_count--;
                } else {
                    bit_pool_index += 5;
                    bit_count = bit_pool[bit_pool_index - 1 < bp_n ? bit_pool_index - 1 : bp_n - 1];
                    bit_pos = 0;
                    t = rd32(bit_pool, bp_n, bit_pool_index);
                    b = 0;
                }
                int v = (bit_count << k) + (int)((t >> b) & ((1u << k) - 1));
                int sign = (v & 1) - 1;
                v >>= 1;
                a += v;
                if (pixel < pixel_count)
                    pixelbuf[pixel] = (pixelbuf[pixel] & mask) | ((uint32_t)(uint8_t)((v ^ sign) + sign + 1) << offset);
                ++pixel;
                bit_pos += b;
                bit_pos += k;
                bit_pool_index += (size_t)(bit_pos >> 3);
                bit_pos &= 7;
                if (--n < 0) {
                    a >>= 1;
                    n = 4 - 1;
                }
            } while (0 != --count);
            zero = !zero;
        }
    }
}

inline uint32_t make_gt_mask(uint32_t a, uint32_t b) {
    uint32_t tmp2 = ~b;
    uint32_t tmp = ((a & tmp2) + (((a ^ tmp2) >> 1) & 0x7f7f7f7fu)) & 0x80808080u;
    tmp = ((tmp >> 7) + 0x7f7f7f7fu) ^ 0x7f7f7f7fu;
    return tmp;
}
inline uint32_t packed_bytes_add(uint32_t a, uint32_t b) {
    uint32_t tmp = (((a & b) << 1) + ((a ^ b) & 0xfefefefeu)) & 0x01010100u;
    return a + b - tmp;
}
inline uint32_t med2(uint32_t a, uint32_t b, uint32_t c) {
    uint32_t aa_gt_bb = make_gt_mask(a, b);
    uint32_t a_xor_b_and_aa_gt_bb = ((a ^ b) & aa_gt_bb);
    uint32_t aa = a_xor_b_and_aa_gt_bb ^ a;
    uint32_t bb = a_xor_b_and_aa_gt_bb ^ b;
    uint32_t n = make_gt_mask(c, bb);
    uint32_t nn = make_gt_mask(aa, c);
    uint32_t m = ~(n | nn);
    return (n & aa) | (nn & bb) | ((bb & m) - (c & m) + (aa & m));
}
inline uint32_t tvp_med(uint32_t a, uint32_t b, uint32_t c, uint32_t v) { return packed_bytes_add(med2(a, b, c), v); }
inline uint32_t tvp_avg(uint32_t a, uint32_t b, uint32_t c, uint32_t v) {
    (void)c;
    return packed_bytes_add((((a & b) + (((a ^ b) & 0xfefefefeu) >> 1)) + ((a ^ b) & 0x01010101u)), v);
}

// 色度相关滤波：返回修改后的 v；is_avg=是否使用 AVG（否则 MED）
inline uint32_t tlg6_filter_v(int type, uint32_t v, bool& is_avg) {
    is_avg = (type & 1) != 0;
    uint32_t b = v & 0xffu, g = (v >> 8) & 0xffu, r = (v >> 16) & 0xffu, a = v & 0xff000000u;
    uint32_t rr = r, gg = g, bb = b;
    switch (type >> 1) {
        case 0: break;
        case 1: rr = r + g; bb = b + g; break;
        case 2: rr = r + b + g; gg = g + b; break;
        case 3: gg = g + r; bb = b + r + g; break;
        case 4: rr = 2 * r + b + g; gg = g + b + r; bb = b + r; break;
        case 5: gg = g + b + r; bb = b + r; break;
        case 6: bb = b + g; break;
        case 7: gg = g + b; break;
        case 8: rr = r + g; break;
        case 9: rr = r + b; gg = g + r + b; bb = 2 * b + g + r; break;
        case 10: gg = g + r; bb = b + r; break;
        case 11: rr = r + b; gg = g + b; break;
        case 12: rr = r + b; gg = g + r + b; break;
        case 13: rr = r + b + g; gg = 2 * g + r + b; bb = b + g; break;
        case 14: rr = 2 * r + b + g; gg = g + r; bb = b + g + r; break;
        case 15: rr = r + 2 * b; gg = g + 2 * b; break;
        default: break;
    }
    return ((rr & 0xffu) << 16) | ((gg & 0xffu) << 8) | (bb & 0xffu) | a;
}

inline void tlg6_decode_line(const uint32_t* prevline, int prevline_index, uint32_t* curline, int curline_index,
                             int width, int start_block, int block_limit, const uint8_t* filtertypes,
                             int filtertypes_index, int skipblockbytes, const uint32_t* inbuf, int inbuf_index,
                             uint32_t initialp, int oddskip, int dir) {
    uint32_t p, up;
    if (0 != start_block) {
        prevline_index += start_block * 8;
        curline_index += start_block * 8;
        p = curline[curline_index - 1];
        up = prevline[prevline_index - 1];
    } else {
        p = up = initialp;
    }
    inbuf_index += skipblockbytes * start_block;
    int step = 0 != (dir & 1) ? 1 : -1;
    for (int i = start_block; i < block_limit; i++) {
        int w = width - i * 8;
        if (w > 8) w = 8;
        int ww = w;
        if (step == -1) inbuf_index += ww - 1;
        if (0 != (i & 1)) inbuf_index += oddskip * ww;
        int ft = filtertypes[filtertypes_index + i];
        bool is_avg = false;
        uint32_t maskv = 0;
        // filter v computed per-pixel from type; precompute which formula
        do {
            uint32_t u = prevline[prevline_index];
            uint32_t raw = (uint32_t)inbuf[inbuf_index];
            uint32_t vv = tlg6_filter_v(ft, raw, is_avg);
            p = is_avg ? tvp_avg(p, u, up, vv) : tvp_med(p, u, up, vv);
            up = u;
            curline[curline_index] = p;
            curline_index++;
            prevline_index++;
            inbuf_index += step;
        } while (0 != --w);
        if (step == 1) inbuf_index += skipblockbytes - ww;
        else inbuf_index += skipblockbytes + 1;
        if (0 != (i & 1)) inbuf_index -= oddskip * ww;
        (void)maskv;
    }
}

// ------------------------------------------------------------ TLG6
inline bool tlg_read_v6(const uint8_t* d, size_t n, size_t& p, int width, int height, int colors, Image& out) {
    if (width <= 0 || height <= 0 || width > 16384 || height > 16384) return false;
    if (colors != 1 && colors != 3 && colors != 4) return false;
    if (p + 4 > n) return false;
    int max_bit_length = rdi32(d, n, p);
    p += 4;
    (void)max_bit_length;
    int x_block_count = ((width - 1) / 8) + 1;
    int y_block_count = ((height - 1) / 8) + 1;
    int main_count = width / 8;
    int fraction = width - main_count * 8;

    std::vector<uint32_t> image_bits((size_t)height * width, 0);
    std::vector<uint8_t> bit_pool;
    std::vector<uint32_t> pixelbuf((size_t)width * 8 + 64, 0);
    std::vector<uint8_t> filter_types((size_t)x_block_count * y_block_count + 16, 0);
    std::vector<uint32_t> zeroline((size_t)width, 0);
    std::vector<uint8_t> lzss_text(4096, 0);
    uint32_t zerocolor = 3 == colors ? 0xff000000u : 0x00000000u;
    for (int i = 0; i < width; ++i) zeroline[i] = zerocolor;
    {
        int q = 0;
        for (uint32_t i = 0; i < 32; ++i) {
            uint32_t iv = i * 0x01010101u;
            for (uint32_t j = 0; j < 16; ++j) {
                uint32_t jv = j * 0x01010101u;
                for (int k = 0; k < 4; ++k) lzss_text[q++] = (uint8_t)(iv >> (8 * k));
                for (int k = 0; k < 4; ++k) lzss_text[q++] = (uint8_t)(jv >> (8 * k));
            }
        }
    }
    if (p + 4 > n) return false;
    int inbuf_size = rdi32(d, n, p);
    p += 4;
    if (inbuf_size < 0 || p + (size_t)inbuf_size > n) return false;
    tlg5_decompress_slide(filter_types.data(), filter_types.size(), d + p, (size_t)inbuf_size, lzss_text.data(), 0);
#ifdef TLG_DEBUG
    std::fprintf(stderr, "[tlg6] %dx%d colors=%d maxbit=%d inbuf=%d ft=", width, height, colors, max_bit_length,
                 inbuf_size);
    for (int i = 0; i < 24 && i < x_block_count * y_block_count; ++i) std::fprintf(stderr, "%d,", (int)filter_types[i]);
    std::fprintf(stderr, "\n");
#endif
    p += (size_t)inbuf_size;

    const uint32_t* prevline = zeroline.data();
    int prevline_index = 0;
    for (int y = 0; y < height; y += 8) {
        int ylim = y + 8;
        if (ylim >= height) ylim = height;
        int pixel_count = (ylim - y) * width;
        if ((int)pixelbuf.size() < pixel_count + 64) pixelbuf.resize((size_t)pixel_count + 64, 0);
        for (int c = 0; c < colors; c++) {
            if (p + 4 > n) return false;
            int bit_length = rdi32(d, n, p);
            p += 4;
            int method = (bit_length >> 30) & 3;
            bit_length &= 0x3fffffff;
            if (method != 0) return false;  // 本作仅使用 Golomb（method 0）
            size_t byte_length = (size_t)(bit_length / 8);
            if (0 != (bit_length % 8)) byte_length++;
            if (p + byte_length > n) return false;
            bit_pool.assign(byte_length + 64, 0);
            if (byte_length) std::memcpy(bit_pool.data(), d + p, byte_length);
            p += byte_length;
            if (c == 0 && colors != 1)
                golomb_values_for_first(pixelbuf.data(), pixel_count, bit_pool.data(), bit_pool.size());
            else
                golomb_values(pixelbuf.data(), c * 8, pixel_count, bit_pool.data(), bit_pool.size());
#ifdef TLG_DEBUG
            if (y == 0) {
                std::fprintf(stderr, "[tlg6] y=0 c=%d bl=%d method=%d bytes=%zu px=", c, bit_length, method, byte_length);
                for (int i = 0; i < 12; ++i) std::fprintf(stderr, "%08x,", pixelbuf[i]);
                std::fprintf(stderr, "\n");
            }
#endif
        }
        int ft = (y / 8) * x_block_count;
        int skipbytes = (ylim - y) * 8;
        for (int yy = y; yy < ylim; yy++) {
            int curline = yy * width;
            int dir = (yy & 1) ^ 1;
            int oddskip = ((ylim - yy - 1) - (yy - y));
            if (0 != main_count) {
                int start = ((width < 8) ? width : 8) * (yy - y);
                tlg6_decode_line(prevline, prevline_index, image_bits.data(), curline, width, 0, main_count,
                                 filter_types.data(), ft, skipbytes, pixelbuf.data(), start, zerocolor, oddskip, dir);
            }
            if (main_count != x_block_count) {
                int ww = fraction;
                if (ww > 8) ww = 8;
                int start = ww * (yy - y);
                tlg6_decode_line(prevline, prevline_index, image_bits.data(), curline, width, main_count, x_block_count,
                                 filter_types.data(), ft, skipbytes, pixelbuf.data(), start, zerocolor, oddskip, dir);
            }
            prevline = image_bits.data();
            prevline_index = curline;
        }
    }
    out.width = width;
    out.height = height;
    out.has_alpha = (colors == 4);
    out.bgra.resize((size_t)width * height * 4);
    std::memcpy(out.bgra.data(), image_bits.data(), out.bgra.size());
    if (colors == 3) {
        for (size_t i = 0; i < (size_t)width * height; ++i) out.bgra[i * 4 + 3] = 255;
    }
    return true;
}

// ------------------------------------------------------------ TLG5
inline bool tlg_read_v5(const uint8_t* d, size_t n, size_t& p, int width, int height, int colors, Image& out) {
    if (width <= 0 || height <= 0 || width > 16384 || height > 16384) return false;
    if (colors != 3 && colors != 4) return false;
    if (p + 4 > n) return false;
    int blockheight = rdi32(d, n, p);
    p += 4;
    if (blockheight <= 0 || blockheight > height + 16) return false;
    int blockcount = (height - 1) / blockheight + 1;
    p += (size_t)blockcount * 4;
    if (p > n) return false;
    size_t stride = (size_t)width * 4;
    std::vector<uint8_t> image_bits((size_t)height * stride, 0);
    std::vector<uint8_t> text(4096, 0);
    size_t buf_cap = (size_t)blockheight * width + 16;
    std::vector<uint8_t> inbuf(buf_cap + 16, 0);
    std::vector<uint8_t> outbuf[4];
    for (int i = 0; i < colors; ++i) outbuf[i].assign(buf_cap, 0);
    int z = 0;
    long long prevline = -1;
    for (int y_blk = 0; y_blk < height; y_blk += blockheight) {
        for (int c = 0; c < colors; c++) {
            if (p >= n) return false;
            uint8_t mark = d[p++];
            if (p + 4 > n) return false;
            int size = rdi32(d, n, p);
            p += 4;
            if (size < 0) return false;
            if (mark == 0) {
                if (p + (size_t)size > n) return false;
                std::memcpy(inbuf.data(), d + p, (size_t)size);
                p += (size_t)size;
                z = tlg5_decompress_slide(outbuf[c].data(), outbuf[c].size(), inbuf.data(), (size_t)size, text.data(), z);
            } else {
                if (p + (size_t)size > n) return false;
                size_t cp = std::min((size_t)size, outbuf[c].size());
                std::memcpy(outbuf[c].data(), d + p, cp);
                p += (size_t)size;
            }
        }
        int y_lim = y_blk + blockheight;
        if (y_lim > height) y_lim = height;
        size_t outbuf_pos = 0;
        for (int y = y_blk; y < y_lim; ++y) {
            size_t current = (size_t)y * stride;
            size_t current_org = current;
            if (prevline >= 0) {
                size_t upper = (size_t)prevline;
                uint8_t pc0 = 0, pc1 = 0, pc2 = 0, pc3 = 0;
                if (colors == 3) {
                    for (int x = 0; x < width; ++x) {
                        uint8_t c0 = (uint8_t)(outbuf[0][outbuf_pos + x] + outbuf[1][outbuf_pos + x]);
                        uint8_t c1 = outbuf[1][outbuf_pos + x];
                        uint8_t c2 = (uint8_t)(outbuf[2][outbuf_pos + x] + c1);
                        pc0 = (uint8_t)(pc0 + c0);
                        pc1 = (uint8_t)(pc1 + c1);
                        pc2 = (uint8_t)(pc2 + c2);
                        image_bits[current++] = (uint8_t)(pc0 + image_bits[upper + 0]);
                        image_bits[current++] = (uint8_t)(pc1 + image_bits[upper + 1]);
                        image_bits[current++] = (uint8_t)(pc2 + image_bits[upper + 2]);
                        image_bits[current++] = 0xff;
                        upper += 4;
                    }
                } else {
                    for (int x = 0; x < width; ++x) {
                        uint8_t c1 = outbuf[1][outbuf_pos + x];
                        uint8_t c0 = (uint8_t)(outbuf[0][outbuf_pos + x] + c1);
                        uint8_t c2 = (uint8_t)(outbuf[2][outbuf_pos + x] + c1);
                        uint8_t c3 = outbuf[3][outbuf_pos + x];
                        pc0 = (uint8_t)(pc0 + c0);
                        pc1 = (uint8_t)(pc1 + c1);
                        pc2 = (uint8_t)(pc2 + c2);
                        pc3 = (uint8_t)(pc3 + c3);
                        image_bits[current++] = (uint8_t)(pc0 + image_bits[upper + 0]);
                        image_bits[current++] = (uint8_t)(pc1 + image_bits[upper + 1]);
                        image_bits[current++] = (uint8_t)(pc2 + image_bits[upper + 2]);
                        image_bits[current++] = (uint8_t)(pc3 + image_bits[upper + 3]);
                        upper += 4;
                    }
                }
            } else {
                if (colors == 3) {
                    int pr = 0, pg = 0, pb = 0;
                    size_t cur = current;
                    for (int x = 0; x < width; ++x) {
                        int g = outbuf[1][outbuf_pos + x];
                        int b = outbuf[0][outbuf_pos + x] + g;
                        int r = outbuf[2][outbuf_pos + x] + g;
                        pb = (pb + b) & 0xff;
                        pg = (pg + g) & 0xff;
                        pr = (pr + r) & 0xff;
                        image_bits[cur++] = (uint8_t)pb;
                        image_bits[cur++] = (uint8_t)pg;
                        image_bits[cur++] = (uint8_t)pr;
                        image_bits[cur++] = 0xff;
                    }
                } else {
                    int pr = 0, pg = 0, pb = 0, pa = 0;
                    size_t cur = current;
                    for (int x = 0; x < width; ++x) {
                        int g = outbuf[1][outbuf_pos + x];
                        int b = outbuf[0][outbuf_pos + x] + g;
                        int r = outbuf[2][outbuf_pos + x] + g;
                        int a = outbuf[3][outbuf_pos + x];
                        pb = (pb + b) & 0xff;
                        pg = (pg + g) & 0xff;
                        pr = (pr + r) & 0xff;
                        pa = (pa + a) & 0xff;
                        image_bits[cur++] = (uint8_t)pb;
                        image_bits[cur++] = (uint8_t)pg;
                        image_bits[cur++] = (uint8_t)pr;
                        image_bits[cur++] = (uint8_t)pa;
                    }
                }
            }
            outbuf_pos += (size_t)width;
            prevline = (long long)current_org;
        }
    }
    out.width = width;
    out.height = height;
    out.has_alpha = (colors == 4);
    out.bgra = std::move(image_bits);
    return true;
}

inline bool tlg_decode(const uint8_t* data, size_t size, Image& out, std::string* err) {
    if (size < 0x0f + 12) {
        if (err) *err = "TLG too short";
        return false;
    }
    size_t offset = 0;
    if (std::memcmp(data, "TLG0.0\x00sds\x1a", 11) == 0) offset = 0x0f;
    if (size < offset + 12) {
        if (err) *err = "TLG header truncated";
        return false;
    }
    int version = 0;
    if (std::memcmp(data + offset, "TLG6.0", 6) == 0) version = 6;
    else if (std::memcmp(data + offset, "TLG5.0", 6) == 0) version = 5;
    if (!version) {
        if (err) *err = "unsupported TLG signature";
        return false;
    }
    if (std::memcmp(data + offset + 6, "\x00raw\x1a", 5) != 0) {
        if (err) *err = "unsupported TLG container";
        return false;
    }
    int colors = data[offset + 11];
    size_t p;
    if (version == 6) {
        if (colors != 1 && colors != 4 && colors != 3) {
            if (err) *err = "bad TLG6 colors";
            return false;
        }
        p = offset + 15;
    } else {
        if (colors != 4 && colors != 3) {
            if (err) *err = "bad TLG5 colors";
            return false;
        }
        p = offset + 12;
    }
    if (p + 8 > size) {
        if (err) *err = "TLG header truncated";
        return false;
    }
    uint32_t w = rd32(data, size, p), h = rd32(data, size, p + 4);
    p += 8;
    if (w == 0 || h == 0 || w > 16384 || h > 16384) {
        if (err) *err = "bad TLG dimensions";
        return false;
    }
    bool ok = version == 6 ? tlg_read_v6(data, size, p, (int)w, (int)h, colors, out)
                           : tlg_read_v5(data, size, p, (int)w, (int)h, colors, out);
    if (!ok && err) *err = "TLG decode failed";
    return ok;
}

}  // namespace tlg_detail
