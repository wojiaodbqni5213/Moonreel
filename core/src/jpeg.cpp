// VGEmu core — JPEG 解码器（8bit、SOF0/SOF1 基线 + SOF2 渐进式，YCbCr/灰度，4:4:4/4:2:2/4:2:0）
#include "vgemu/jpeg.h"

#include <algorithm>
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

// 从 from 起寻找下一个真正的 marker（跳过填充 0xFF 与 RSTn），返回其 0xFF 位置
size_t find_next_marker_pos(const uint8_t* data, size_t size, size_t from) {
    for (size_t i = from; i + 1 < size; ++i) {
        if (data[i] != 0xFF) continue;
        uint8_t m = data[i + 1];
        if (m == 0xFF || m == 0x00 || (m >= 0xD0 && m <= 0xD7)) continue;
        return i;
    }
    return size;
}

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
    int blocks_w = 0, blocks_h = 0;          // 按 MCU 对齐的分块数
    int width_in_blocks = 0, height_in_blocks = 0;  // 实际分块数（非交织扫描用）
    std::vector<uint8_t> plane;
    std::vector<int16_t> coef;               // 渐进式：每块 64 个原始系数（zigzag 序）
};

void emit_image(std::vector<Component>& comps, int width, int height, Image& out) {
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
        return;
    }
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

// 渐进式单次扫描解码（DC 首扫/细化、AC 首扫/细化）
bool decode_progressive_scan(std::vector<Component>& comps, const bool qt_valid[4],
                             const HuffTable dc_tbl[4], const HuffTable ac_tbl[4],
                             int mcu_cols, int mcu_rows, int restart_interval,
                             const std::vector<int>& scan_comp, const std::vector<int>& scan_td,
                             const std::vector<int>& scan_ta, int ss, int se, int ah, int al,
                             BitReader& br, std::string* err) {
    auto fail = [&](const char* m) {
        if (err) *err = m;
        return false;
    };
    const int ns = (int)scan_comp.size();
    if (ss > 63 || se > 63 || ss > se) return fail("bad progressive scan band");
    if (ss != 0 && ns != 1) return fail("progressive AC scan with multiple components");
    if (al > 13) return fail("bad progressive Al");
    for (int s = 0; s < ns; ++s) {
        const Component& c = comps[(size_t)scan_comp[(size_t)s]];
        if (!qt_valid[c.qt]) return fail("missing quant table");
        if (ss == 0 && ah == 0 && !dc_tbl[scan_td[(size_t)s]].valid) return fail("missing huffman table");
        if (ss != 0 && !ac_tbl[scan_ta[(size_t)s]].valid) return fail("missing huffman table");
    }
    if (ss != 0 && scan_ta.empty()) return fail("missing AC table selector");

    std::vector<int> dc_pred((size_t)ns, 0);
    int eobrun = 0;

    // 单个块解码；返回 false 表示码流错误
    auto decode_block = [&](int s, int16_t* blk) -> bool {
        if (ss == 0) {
            if (ah == 0) {
                int t = huff_decode(dc_tbl[scan_td[(size_t)s]], br);
                if (t < 0 || t > 15) return false;
                int diff = t ? extend(br.get_bits(t), t) : 0;
                dc_pred[(size_t)s] += diff;
                blk[0] = (int16_t)(dc_pred[(size_t)s] << al);
            } else {
                if (br.get_bit()) blk[0] = (int16_t)(blk[0] | (1 << al));
            }
            return true;
        }
        const HuffTable& ac = ac_tbl[scan_ta[0]];
        if (ah == 0) {
            if (eobrun > 0) {  // 处于 EOB 运行中：整块系数为 0，不消耗码流
                --eobrun;
                return true;
            }
            int k = ss;
            while (k <= se) {
                int rs = huff_decode(ac, br);
                if (rs < 0) return false;
                int r = rs >> 4, sz = rs & 15;
                if (sz == 0) {
                    if (r != 15) {
                        // EOBr：长度为 2^r + 附加 r 位
                        eobrun = ((1 << r) - 1) + (r ? br.get_bits(r) : 0);
                        break;
                    }
                    k += 16;  // ZRL
                    continue;
                }
                k += r;
                if (k > se) break;
                int v = extend(br.get_bits(sz), sz);
                blk[k] = (int16_t)(v << al);
                ++k;
            }
            return true;
        }
        // AC 细化扫描
        const int p1 = 1 << al;
        auto refine = [&](int16_t& c) {
            if (br.get_bit()) {
                if ((c & p1) == 0) c = (int16_t)(c > 0 ? c + p1 : c - p1);
            }
        };
        int k = ss;
        if (eobrun > 0) {
            for (; k <= se; ++k)
                if (int16_t& c = blk[k]) refine(c);
            --eobrun;
            return true;
        }
        while (k <= se) {
            int rs = huff_decode(ac, br);
            if (rs < 0) return false;
            int r = rs >> 4, sz = rs & 15;
            if (sz == 0) {
                if (r != 15) {
                    eobrun = ((1 << r) - 1) + (r ? br.get_bits(r) : 0);
                    for (; k <= se; ++k)
                        if (int16_t& c = blk[k]) refine(c);
                    break;
                }
                // ZRL：跳过 16 个零系数（其间非零系数仅做细化）
                int to_skip = 16;
                while (k <= se && to_skip > 0) {
                    int16_t& c = blk[k];
                    if (c)
                        refine(c);
                    else
                        --to_skip;
                    ++k;
                }
                continue;
            }
            if (sz != 1) return false;
            int16_t newval = br.get_bit() ? (int16_t)p1 : (int16_t)-p1;
            while (k <= se) {
                int16_t& c = blk[k];
                if (c) {
                    refine(c);
                    ++k;
                    continue;
                }
                if (r == 0) break;
                --r;
                ++k;
            }
            if (k <= se) {
                if (blk[k] == 0) {
                    blk[k] = newval;
                } else {
                    refine(blk[k]);
                }
                ++k;
            }
        }
        return true;
    };

    if (ns == 1) {
        const int ci = scan_comp[0];
        Component& c = comps[(size_t)ci];
        const int total = c.width_in_blocks * c.height_in_blocks;
        for (int m = 0; m < total; ++m) {
            if (restart_interval && m > 0 && (m % restart_interval) == 0) {
                if (!br.sync_restart()) return fail("bad restart marker");
                std::fill(dc_pred.begin(), dc_pred.end(), 0);
                eobrun = 0;
            }
            if (br.marker_hit) return fail("unexpected marker in progressive entropy data");
            int mx = m % c.width_in_blocks, my = m / c.width_in_blocks;
            int16_t* blk = &c.coef[((size_t)my * c.blocks_w + mx) * 64];
            if (!decode_block(0, blk)) return fail("bad progressive huffman code");
        }
        return true;
    }

    // 交织扫描（仅 DC 首扫/细化）：每个 MCU 包含各分量 h*v 个块
    const int total = mcu_cols * mcu_rows;
    for (int m = 0; m < total; ++m) {
        if (restart_interval && m > 0 && (m % restart_interval) == 0) {
            if (!br.sync_restart()) return fail("bad restart marker");
            std::fill(dc_pred.begin(), dc_pred.end(), 0);
        }
        if (br.marker_hit) return fail("unexpected marker in progressive entropy data");
        int mx = m % mcu_cols, my = m / mcu_cols;
        for (int s = 0; s < ns; ++s) {
            Component& c = comps[(size_t)scan_comp[(size_t)s]];
            for (int bv = 0; bv < c.v; ++bv) {
                for (int bh = 0; bh < c.h; ++bh) {
                    int bx = mx * c.h + bh, by = my * c.v + bv;
                    int16_t* blk = &c.coef[((size_t)by * c.blocks_w + bx) * 64];
                    if (!decode_block(s, blk)) return fail("bad progressive huffman code");
                }
            }
        }
    }
    return true;
}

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
    bool progressive = false;
    bool frame_inited = false;
    int hmax = 1, vmax = 1, mcu_cols = 0, mcu_rows = 0;
    int scan_count = 0;

    // 解析 SOF 段（SOF0/SOF1/SOF2 共用）
    auto parse_sof = [&](const uint8_t* seg, int slen) -> bool {
        if (slen < 6) return fail("short SOF");
        int prec = seg[0];
        if (prec != 8) return fail("unsupported JPEG precision");
        height = (seg[1] << 8) | seg[2];
        width = (seg[3] << 8) | seg[4];
        int nc = seg[5];
        if (nc != 1 && nc != 3) return fail("unsupported JPEG components");
        if (slen < 6 + nc * 3) return fail("short SOF comps");
        comps.assign((size_t)nc, Component());
        for (int i = 0; i < nc; ++i) {
            Component& c = comps[(size_t)i];
            c.id = seg[6 + i * 3];
            c.h = seg[6 + i * 3 + 1] >> 4;
            c.v = seg[6 + i * 3 + 1] & 15;
            c.qt = seg[6 + i * 3 + 2];
            if (c.h < 1 || c.h > 4 || c.v < 1 || c.v > 4 || c.qt > 3) return fail("bad SOF component");
        }
        saw_sof = true;
        return true;
    };

    // 首帧（首个 SOS）时建立几何与系数缓冲
    auto init_frame = [&]() -> bool {
        if (frame_inited) return true;
        hmax = 1;
        vmax = 1;
        for (auto& c : comps) {
            if (c.h > hmax) hmax = c.h;
            if (c.v > vmax) vmax = c.v;
        }
        int mcu_w = 8 * hmax, mcu_h = 8 * vmax;
        mcu_cols = (width + mcu_w - 1) / mcu_w;
        mcu_rows = (height + mcu_h - 1) / mcu_h;
        for (auto& c : comps) {
            c.plane_w = mcu_cols * c.h * 8;
            c.plane_h = mcu_rows * c.v * 8;
            c.blocks_w = mcu_cols * c.h;
            c.blocks_h = mcu_rows * c.v;
            c.width_in_blocks = (width * c.h + hmax * 8 - 1) / (hmax * 8);
            c.height_in_blocks = (height * c.v + vmax * 8 - 1) / (vmax * 8);
            if (c.width_in_blocks < 1) c.width_in_blocks = 1;
            if (c.height_in_blocks < 1) c.height_in_blocks = 1;
            c.dc_pred = 0;
            if (progressive) c.coef.assign((size_t)c.blocks_w * c.blocks_h * 64, 0);
        }
        frame_inited = true;
        return true;
    };

    while (pos + 1 < size) {
        if (data[pos] != 0xFF) {
            ++pos;
            continue;
        }
        uint8_t marker = data[pos + 1];
        if (marker == 0xFF) {
            ++pos;
            continue;
        }
        pos += 2;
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
            progressive = false;
            if (!parse_sof(seg, slen)) return false;
        } else if (marker == 0xC2) {  // SOF2 渐进式
            progressive = true;
            if (!parse_sof(seg, slen)) return false;
        } else if (marker == 0xC3 || (marker >= 0xC5 && marker <= 0xCF && marker != 0xC4 &&
                                      marker != 0xC8 && marker != 0xCC)) {
            return fail("unsupported JPEG frame type");
        } else if (marker == 0xDD) {  // DRI
            if (slen >= 2) restart_interval = (seg[0] << 8) | seg[1];
        } else if (marker == 0xDA) {  // SOS
            if (!saw_sof || width <= 0 || height <= 0) return fail("SOS before SOF");
            if (slen < 1) return fail("short SOS");
            int ns = seg[0];
            if (!progressive && ns != (int)comps.size()) return fail("unsupported SOS components");
            if (ns < 1 || slen < 1 + ns * 2) return fail("short SOS");
            std::vector<int> scan_comp, scan_td, scan_ta;
            for (int i = 0; i < ns; ++i) {
                int cid = seg[1 + i * 2];
                int td = seg[1 + i * 2 + 1] >> 4, ta = seg[1 + i * 2 + 1] & 15;
                int ci = -1;
                for (int k = 0; k < (int)comps.size(); ++k) {
                    if (comps[(size_t)k].id == cid) {
                        ci = k;
                        break;
                    }
                }
                if (ci < 0 || td > 3 || ta > 3) return fail("bad SOS component");
                comps[(size_t)ci].dc_tbl = td;
                comps[(size_t)ci].ac_tbl = ta;
                scan_comp.push_back(ci);
                scan_td.push_back(td);
                scan_ta.push_back(ta);
            }
            if (!init_frame()) return false;
            if (!progressive) {
                for (auto& c : comps) {
                    if (!qt_valid[c.qt]) return fail("missing quant table");
                    if (!dc_tbl[c.dc_tbl].valid || !ac_tbl[c.ac_tbl].valid) return fail("missing huffman table");
                }
                for (auto& c : comps) c.plane.assign((size_t)c.plane_w * c.plane_h, 0);
                for (auto& c : comps) c.dc_pred = 0;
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
                emit_image(comps, width, height, out);
                return true;
            }
            // 渐进式：解析扫描参数 Ss/Se/Ah/Al 并解码该次扫描
            if (slen < 1 + ns * 2 + 3) return fail("short progressive SOS");
            int ss = seg[1 + ns * 2];
            int se = seg[1 + ns * 2 + 1];
            int ah = seg[1 + ns * 2 + 2] >> 4;
            int al = seg[1 + ns * 2 + 2] & 15;
            BitReader br;
            br.data = data;
            br.size = size;
            br.pos = pos;
            std::string derr;
            if (!decode_progressive_scan(comps, qt_valid, dc_tbl, ac_tbl, mcu_cols, mcu_rows, restart_interval,
                                         scan_comp, scan_td, scan_ta, ss, se, ah, al, br, &derr))
                return fail(derr.c_str());
            ++scan_count;
            pos = find_next_marker_pos(data, size, br.pos);
        }
    }

    if (progressive) {
        if (!scan_count || !frame_inited) return fail("no SOS in JPEG");
        for (auto& c : comps) {
            if (!qt_valid[c.qt]) return fail("missing quant table");
            c.plane.assign((size_t)c.plane_w * c.plane_h, 0);
            const int* q = qt[c.qt];
            float coeff[64];
            for (int by = 0; by < c.blocks_h; ++by) {
                for (int bx = 0; bx < c.blocks_w; ++bx) {
                    const int16_t* raw = &c.coef[((size_t)by * c.blocks_w + bx) * 64];
                    for (int k = 0; k < 64; ++k) coeff[kZigzag[k]] = (float)(raw[k] * q[k]);
                    uint8_t blk[64];
                    idct8x8(coeff, blk);
                    int px = bx * 8, py = by * 8;
                    for (int y = 0; y < 8; ++y)
                        std::memcpy(&c.plane[(size_t)(py + y) * c.plane_w + px], &blk[y * 8], 8);
                }
            }
        }
        emit_image(comps, width, height, out);
        return true;
    }
    return fail("no SOS in JPEG");
}

}  // namespace vgemu
