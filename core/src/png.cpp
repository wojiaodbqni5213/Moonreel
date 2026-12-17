// VGEmu core — 最小 PNG 解码器（非交错；颜色类型 0/2/3/4/6，位深 8；调色板支持 1/2/4/8 位；用 miniz 解压 IDAT）
#include "vgemu/png.h"

#include <cstdlib>
#include <cstring>
#include <vector>

#ifndef MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#endif
#include "../third_party/miniz.h"

namespace vgemu {
namespace {

uint32_t be32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

uint8_t paeth(int a, int b, int c) {
    int p = a + b - c;
    int pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
    if (pa <= pb && pa <= pc) return (uint8_t)a;
    if (pb <= pc) return (uint8_t)b;
    return (uint8_t)c;
}

}  // namespace

bool png_decode(const uint8_t* data, size_t size, Image& out, std::string* err) {
    auto fail = [&](const char* msg) {
        if (err) *err = msg;
        return false;
    };
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    if (size < 8 || std::memcmp(data, sig, 8) != 0) return fail("not png");
    int width = 0, height = 0, bit_depth = 0, color_type = 0, interlace = 0;
    std::vector<uint8_t> idat, plte, trns;
    bool have_ihdr = false;
    size_t pos = 8;
    while (pos + 12 <= size) {
        uint32_t len = be32(data + pos);
        const uint8_t* type = data + pos + 4;
        const uint8_t* body = data + pos + 8;
        if (pos + 12 + (size_t)len > size) break;
        if (std::memcmp(type, "IHDR", 4) == 0 && len >= 13) {
            width = (int)be32(body);
            height = (int)be32(body + 4);
            bit_depth = body[8];
            color_type = body[9];
            interlace = body[12];
            have_ihdr = true;
        } else if (std::memcmp(type, "PLTE", 4) == 0) {
            plte.assign(body, body + len);
        } else if (std::memcmp(type, "tRNS", 4) == 0) {
            trns.assign(body, body + len);
        } else if (std::memcmp(type, "IDAT", 4) == 0) {
            idat.insert(idat.end(), body, body + len);
        } else if (std::memcmp(type, "IEND", 4) == 0) {
            break;
        }
        pos += 12 + (size_t)len;
    }
    if (!have_ihdr || width <= 0 || height <= 0) return fail("bad png header");
    if (interlace != 0) return fail("unsupported png format");
    int channels = 0;
    switch (color_type) {
        case 0: channels = 1; break;
        case 2: channels = 3; break;
        case 3: channels = 1; break;  // 调色板索引
        case 4: channels = 2; break;
        case 6: channels = 4; break;
        default: return fail("unsupported png color type");
    }
    if (color_type == 3) {
        if (bit_depth != 1 && bit_depth != 2 && bit_depth != 4 && bit_depth != 8) return fail("unsupported png depth");
        if (plte.size() < 3) return fail("png palette missing");
    } else if (bit_depth != 8) {
        return fail("unsupported png format");
    }
    if (idat.empty()) return fail("png no idat");
    size_t raw_len = 0;
    void* raw = tinfl_decompress_mem_to_heap(idat.data(), idat.size(), &raw_len, TINFL_FLAG_PARSE_ZLIB_HEADER);
    if (!raw) return fail("png inflate failed");

    const int bits_per_pixel = channels * bit_depth;
    const size_t stride = ((size_t)width * (size_t)bits_per_pixel + 7) / 8;
    const size_t filter_bpp = (size_t)((bits_per_pixel + 7) / 8);  // 过滤用字节步长（>=1）
    const size_t need = (stride + 1) * (size_t)height;
    if (raw_len < need) {
        std::free(raw);
        return fail("png data too short");
    }
    const uint8_t* src = (const uint8_t*)raw;
    std::vector<uint8_t> cur(stride, 0);
    std::vector<uint8_t> prev(stride, 0);
    std::vector<uint8_t> bgra((size_t)width * (size_t)height * 4);
    const size_t pal_n = plte.size() / 3;
    for (int y = 0; y < height; ++y) {
        uint8_t ft = src[(size_t)y * (stride + 1)];
        const uint8_t* line = src + (size_t)y * (stride + 1) + 1;
        for (size_t x = 0; x < stride; ++x) {
            int a = x >= filter_bpp ? cur[x - filter_bpp] : 0;
            int b = prev[x];
            int c = x >= filter_bpp ? prev[x - filter_bpp] : 0;
            uint8_t v = line[x];
            switch (ft) {
                case 0: break;
                case 1: v = (uint8_t)(v + a); break;
                case 2: v = (uint8_t)(v + b); break;
                case 3: v = (uint8_t)(v + ((a + b) >> 1)); break;
                case 4: v = (uint8_t)(v + paeth(a, b, c)); break;
                default: break;
            }
            cur[x] = v;
        }
        uint8_t* dst = bgra.data() + (size_t)y * (size_t)width * 4;
        if (color_type == 3) {
            for (int x = 0; x < width; ++x) {
                int idx = 0;
                if (bit_depth == 8) {
                    idx = cur[(size_t)x];
                } else {
                    size_t bit = (size_t)x * (size_t)bit_depth;
                    uint8_t byte = cur[bit >> 3];
                    int shift = 8 - bit_depth - (int)(bit & 7);
                    idx = (byte >> shift) & ((1 << bit_depth) - 1);
                }
                uint8_t r = 0, g = 0, b = 0, a = 255;
                if ((size_t)idx < pal_n) {
                    r = plte[idx * 3 + 0];
                    g = plte[idx * 3 + 1];
                    b = plte[idx * 3 + 2];
                    if ((size_t)idx < trns.size()) a = trns[idx];
                }
                dst[x * 4 + 0] = b;
                dst[x * 4 + 1] = g;
                dst[x * 4 + 2] = r;
                dst[x * 4 + 3] = a;
            }
        } else {
            for (int x = 0; x < width; ++x) {
                uint8_t r = 0, g = 0, b = 0, a = 255;
                const uint8_t* p = &cur[(size_t)x * (size_t)channels];
                if (channels == 4) { r = p[0]; g = p[1]; b = p[2]; a = p[3]; }
                else if (channels == 3) { r = p[0]; g = p[1]; b = p[2]; }
                else if (channels == 2) { r = g = b = p[0]; a = p[1]; }
                else { r = g = b = p[0]; }
                dst[x * 4 + 0] = b;
                dst[x * 4 + 1] = g;
                dst[x * 4 + 2] = r;
                dst[x * 4 + 3] = a;
            }
        }
        prev.swap(cur);
    }
    std::free(raw);
    out.width = width;
    out.height = height;
    out.has_alpha = (channels == 2 || channels == 4 || color_type == 3);
    out.bgra = std::move(bgra);
    if (err) err->clear();
    return true;
}

}  // namespace vgemu
