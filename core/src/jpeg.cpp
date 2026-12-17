// VGEmu core — 基线 JPEG 解码器（KiriKiri 图片资源用；8bit、SOF0/SOF1、YCbCr/灰度、4:4:4/4:2:2/4:2:0）
#include "vgemu/jpeg.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

namespace vgemu {
namespace {

const uint8_t kZigzag[64] = {
    0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6,  7,  14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

struct HuffTable {
    uint8_t bits[17] = {0};
    uint8_t vals[256] = {0};
    int mincode[17] = {0};
    int maxcode[17] = {0};
    int valptr[17] = {0};
    bool valid = false;

    void build() {
        int code = 0, k = 0;
        for (int len = 1; len <= 16; ++len) {
            mincode[len] = code;
            valptr[len] = k;
            code += bits[len];
            k += bits[len];
            maxcode[len] = bits[len] ? code - 1 : -1;
            code <<= 1;
        }
        valid = k > 0;
    }
};

struct BitReader {
    const uint8_t* data = nullptr;
    size_t size = 0;
    size_t pos = 0;
    uint8_t cur = 0;
    int cnt = 0;
    bool marker_hit = false;

    int get_bit() {
        if (cnt == 0) {
            if (pos >= size) return 0;
            uint8_t b = data[pos++];
            if (b == 0xFF) {
                if (pos < size && data[pos] == 0x00) {
                    ++pos;  // 字节填充
                } else {
                    // 遇到 marker：回退并返回 0（由外层处理）
                    --pos;
                    marker_hit = true;
                    return 0;
                }
            }
            cur = b;
            cnt = 8;
        }
        --cnt;
        return (cur >> cnt) & 1;
    }
    int get_bits(int n) {
        int v = 0;
        for (int i = 0; i < n; ++i) v = (v << 1) | get_bit();
        return v;
    }
    void align() { cnt = 0; }
    // 跳过至下一个 RSTn marker（0xFFD0..D7）
    bool sync_restart() {
        align();
        marker_hit = false;
        while (pos + 1 < size) {
            if (data[pos] == 0xFF) {
                uint8_t m = data[pos + 1];
                if (m >= 0xD0 && m <= 0xD7) {
                    pos += 2;
                    return true;
                }
                if (m == 0x00) {
                    pos += 2;
                    continue;
                }
                if (m != 0xFF) {
                    pos += 1;
                    continue;
                }
            }
            ++pos;
        }
        return false;
    }
};

int huff_decode(const HuffTable& ht, BitReader& br) {
    int code = 0;
    for (int len = 1; len <= 16; ++len) {
        code = (code << 1) | br.get_bit();
        if (code <= ht.maxcode[len]) {
            int idx = ht.valptr[len] + code - ht.mincode[len];
            if (idx >= 0 && idx < 256) return ht.vals[idx];
            return -1;
        }
    }
    return -1;
}

inline int extend(int v, int t) {
    if (t == 0) return 0;
    if (v < (1 << (t - 1))) v -= (1 << t) - 1;
    return v;
}

float g_idct_basis[8][8];
bool g_idct_init = false;

void idct_init() {
    if (g_idct_init) return;
    const double pi = 3.14159265358979323846;
    for (int x = 0; x < 8; ++x)
        for (int u = 0; u < 8; ++u) {
            double c = (u == 0) ? 0.7071067811865476 : 1.0;
            g_idct_basis[x][u] = (float)(c * std::cos((2 * x + 1) * u * pi / 16.0) * 0.5);
        }
    g_idct_init = true;
}

void idct8x8(const float* in, uint8_t* out) {
    float tmp[64];
    // 行方向（v 频率 → y）
    for (int u = 0; u < 8; ++u) {
        for (int y = 0; y < 8; ++y) {
            float s = 0;
            for (int v = 0; v < 8; ++v) s += in[v * 8 + u] * g_idct_basis[y][v];
            tmp[y * 8 + u] = s;
        }
    }
    // 列方向（u 频率 → x）
    for (int y = 0; y < 8; ++y) {
        for (int x = 0; x < 8; ++x) {
            float s = 0;
            for (int u = 0; u < 8; ++u) s += tmp[y * 8 + u] * g_idct_basis[x][u];
            int val = (int)std::floor(s + 128.5f);
            if (val < 0) val = 0;
            if (val > 255) val = 255;
            out[y * 8 + x] = (uint8_t)val;
        }
    }
}

struct Component {
    int id = 0;
    int h = 1, v = 1;   // 采样因子
    int qt = 0;         // 量化表号
    int dc_tbl = 0, ac_tbl = 0;
    int plane_w = 0, plane_h = 0;
    int dc_pred = 0;
    std::vector<uint8_t> plane;
};

}  // namespace

bool jpeg_decode(const uint8_t* data, size_t size, Image& out, std::string* err) {
    auto fail = [&](const char* m) {
        if (err) *err = m;
        return false;
    };
    if (size < 4 || data[0] != 0xFF || data[1] != 0xD8) return fail("not JPEG");
    idct_init();

    int qt[4][64] = {{0}};
    bool qt_valid[4] = {false, false, false, false};
    HuffTable dc_tbl[4], ac_tbl[4];
    std::vector<Component> comps;
    int width = 0, height = 0;
    int restart_interval = 0;
    size_t pos = 2;
    bool saw_sof = false;

    while (pos + 1 < size) {
        if (data[pos] != 0xFF) {
            ++pos;
            continue;
        }
        uint8_t marker = data[pos + 1];
        pos += 2;
        if (marker == 0xFF) continue;
        if (marker == 0xD8 || marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) continue;
        if (marker == 0xD9) break;
        if (pos + 2 > size) break;
        int len = (data[pos] << 8) | data[pos + 1];
        if (len < 2 || pos + (size_t)len > size) {
            std::fprintf(stderr, "[jpeg] bad segment marker=%02x pos=%zu len=%d size=%zu\n", marker, pos, len, size);
            return fail("bad JPEG segment");
        }
        const uint8_t* seg = data + pos + 2;
        int slen = len - 2;
        pos += (size_t)len;

        if (marker == 0xDB) {  // DQT
            int p = 0;
            while (p < slen) {
                int pq = seg[p] >> 4, tq = seg[p] & 15;
                ++p;
                if (tq > 3) return fail("bad DQT id");
                if (pq == 0) {
                    if (p + 64 > slen) return fail("short DQT");
                    for (int i = 0; i < 64; ++i) qt[tq][i] = seg[p + i];
                    p += 64;
                } else {
                    if (p + 128 > slen) return fail("short DQT16");
                    for (int i = 0; i < 64; ++i) qt[tq][i] = (seg[p + i * 2] << 8) | seg[p + i * 2 + 1];
                    p += 128;
                }
                qt_valid[tq] = true;
            }
        } else if (marker == 0xC4) {  // DHT
            int p = 0;
            while (p < slen) {
                if (p + 17 > slen) return fail("short DHT");
                int tc = seg[p] >> 4, th = seg[p] & 15;
                ++p;
                if (th > 3) return fail("bad DHT id");
                HuffTable& ht = (tc == 0) ? dc_tbl[th] : ac_tbl[th];
                std::memset(ht.bits, 0, sizeof(ht.bits));
                int total = 0;
                for (int i = 1; i <= 16; ++i) {
                    ht.bits[i] = seg[p + i - 1];
                    total += ht.bits[i];
                }
                p += 16;
                if (p + total > slen) return fail("short DHT values");
                std::memset(ht.vals, 0, sizeof(ht.vals));
                for (int i = 0; i < total && i < 256; ++i) ht.vals[i] = seg[p + i];
                p += total;
                ht.build();
            }
        } else if (marker == 0xC0 || marker == 0xC1) {  // SOF0/SOF1
            if (slen < 6) return fail("short SOF");
            int prec = seg[0];
            if (prec != 8) return fail("unsupported JPEG precision");
            height = (seg[1] << 8) | seg[2];
            width = (seg[3] << 8) | seg[4];
            int nc = seg[5];
            if (nc != 1 && nc != 3) return fail("unsupported JPEG components");
            if (slen < 6 + nc * 3) return fail("short SOF comps");
            comps.resize((size_t)nc);
            for (int i = 0; i < nc; ++i) {
                Component& c = comps[(size_t)i];
                c.id = seg[6 + i * 3];
                c.h = seg[6 + i * 3 + 1] >> 4;
                c.v = seg[6 + i * 3 + 1] & 15;
                c.qt = seg[6 + i * 3 + 2];
                if (c.h < 1 || c.h > 4 || c.v < 1 || c.v > 4 || c.qt > 3) return fail("bad SOF component");
            }
            saw_sof = true;
        } else if (marker == 0xC2 || marker == 0xC3 || (marker >= 0xC5 && marker <= 0xCF && marker != 0xC4 &&
                                                         marker != 0xC8 && marker != 0xCC)) {
            if (marker == 0xC2 || marker == 0xC6 || marker == 0xCA || marker == 0xCE)
                return fail("progressive JPEG not supported");
            return fail("unsupported JPEG frame type");
        } else if (marker == 0xDD) {  // DRI
            if (slen >= 2) restart_interval = (seg[0] << 8) | seg[1];
        } else if (marker == 0xDA) {  // SOS
            if (!saw_sof || width <= 0 || height <= 0) return fail("SOS before SOF");
            if (slen < 1) return fail("short SOS");
            int ns = seg[0];
            if (ns != (int)comps.size()) return fail("unsupported SOS components");
            for (int i = 0; i < ns; ++i) {
                int cid = seg[1 + i * 2];
                int td = seg[1 + i * 2 + 1] >> 4, ta = seg[1 + i * 2 + 1] & 15;
                bool found = false;
                for (auto& c : comps) {
                    if (c.id == cid) {
                        c.dc_tbl = td;
                        c.ac_tbl = ta;
                        found = true;
                        break;
                    }
                }
                if (!found || td > 3 || ta > 3) return fail("bad SOS component");
            }
            int hmax = 1, vmax = 1;
            for (auto& c : comps) {
                if (c.h > hmax) hmax = c.h;
                if (c.v > vmax) vmax = c.v;
                if (!qt_valid[c.qt]) return fail("missing quant table");
                if (!dc_tbl[c.dc_tbl].valid || !ac_tbl[c.ac_tbl].valid) return fail("missing huffman table");
            }
            int mcu_w = 8 * hmax, mcu_h = 8 * vmax;
            int mcu_cols = (width + mcu_w - 1) / mcu_w;
            int mcu_rows = (height + mcu_h - 1) / mcu_h;
            for (auto& c : comps) {
                c.plane_w = mcu_cols * c.h * 8;
                c.plane_h = mcu_rows * c.v * 8;
                c.plane.assign((size_t)c.plane_w * c.plane_h, 0);
                c.dc_pred = 0;
            }
            // 熵编码数据从 pos 开始
            BitReader br;
            br.data = data;
            br.size = size;
            br.pos = pos;
            float coeff[64];
            int mcu_count = 0;
            for (int my = 0; my < mcu_rows; ++my) {
                for (int mx = 0; mx < mcu_cols; ++mx) {
                    if (restart_interval && mcu_count > 0 && (mcu_count % restart_interval) == 0) {
                        if (!br.sync_restart()) return fail("bad restart marker");
                        for (auto& c : comps) c.dc_pred = 0;
                    }
                    for (auto& c : comps) {
                        const int* q = qt[c.qt];
                        for (int bv = 0; bv < c.v; ++bv) {
                            for (int bh = 0; bh < c.h; ++bh) {
                                std::memset(coeff, 0, sizeof(coeff));
                                int t = huff_decode(dc_tbl[c.dc_tbl], br);
                                if (t < 0) return fail("bad DC huffman code");
                                int diff = t ? extend(br.get_bits(t), t) : 0;
                                c.dc_pred += diff;
                                coeff[0] = (float)(c.dc_pred * q[0]);
                                int k = 1;
                                while (k < 64) {
                                    int rs = huff_decode(ac_tbl[c.ac_tbl], br);
                                    if (rs < 0) return fail("bad AC huffman code");
                                    int r = rs >> 4, s = rs & 15;
                                    if (s == 0) {
                                        if (r == 15) {
                                            k += 16;
                                            continue;
                                        }
                                        break;
                                    }
                                    k += r;
                                    if (k > 63) break;
                                    int v = extend(br.get_bits(s), s);
                                    coeff[kZigzag[k]] = (float)(v * q[k]);
                                    ++k;
                                }
                                int px = (mx * c.h + bh) * 8;
                                int py = (my * c.v + bv) * 8;
                                uint8_t blk[64];
                                idct8x8(coeff, blk);
                                for (int y = 0; y < 8; ++y)
                                    std::memcpy(&c.plane[(size_t)(py + y) * c.plane_w + px], &blk[y * 8], 8);
                            }
                        }
                    }
                    ++mcu_count;
                    if (br.marker_hit) return fail("unexpected marker in entropy data");
                }
            }
            // 输出
            out.width = width;
            out.height = height;
            out.has_alpha = false;
            out.bgra.assign((size_t)width * height * 4, 255);
            if (comps.size() == 1) {
                auto& c = comps[0];
                for (int y = 0; y < height; ++y) {
                    for (int x = 0; x < width; ++x) {
                        uint8_t Y = c.plane[(size_t)y * c.plane_w + x];
                        uint8_t* p = &out.bgra[((size_t)y * width + x) * 4];
                        p[0] = p[1] = p[2] = Y;
                        p[3] = 255;
                    }
                }
            } else {
                auto& cy = comps[0];
                auto& cb = comps[1];
                auto& cr = comps[2];
                int hmax = std::max(cy.h, std::max(cb.h, cr.h));
                int vmax = std::max(cy.v, std::max(cb.v, cr.v));
                for (int y = 0; y < height; ++y) {
                    for (int x = 0; x < width; ++x) {
                        auto sample = [&](Component& c) -> int {
                            int sx = x * c.h / hmax;
                            int sy = y * c.v / vmax;
                            return c.plane[(size_t)sy * c.plane_w + sx];
                        };
                        int Y = sample(cy);
                        int Cb = sample(cb) - 128;
                        int Cr = sample(cr) - 128;
                        int R = Y + (int)(1.402 * Cr + 0.5);
                        int G = Y + (int)(-0.344136 * Cb - 0.714136 * Cr + 0.5);
                        int B = Y + (int)(1.772 * Cb + 0.5);
                        if (R < 0) R = 0;
                        if (R > 255) R = 255;
                        if (G < 0) G = 0;
                        if (G > 255) G = 255;
                        if (B < 0) B = 0;
                        if (B > 255) B = 255;
                        uint8_t* p = &out.bgra[((size_t)y * width + x) * 4];
                        p[0] = (uint8_t)B;
                        p[1] = (uint8_t)G;
                        p[2] = (uint8_t)R;
                        p[3] = 255;
                    }
                }
            }
            return true;
        }
    }
    return fail("no SOS in JPEG");
}

}  // namespace vgemu
