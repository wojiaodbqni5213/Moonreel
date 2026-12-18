// VGEmu core — 通用图像解码入口（PNG / JPEG / WebP / BMP）
#include "vgemu/image_io.h"

#include <cstring>

#include "vgemu/fsutil.h"
#include "vgemu/jpeg.h"
#include "vgemu/png.h"
#include "vgemu/webp.h"

namespace vgemu {
namespace {

uint16_t rd16le(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
uint32_t rd32le(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
int32_t rdi32le(const uint8_t* p) { return (int32_t)rd32le(p); }

// 无压缩 BMP（BI_RGB 24/32bpp，或 8bpp 调色板）→ BGRA
bool bmp_decode(const uint8_t* d, size_t n, Image& out, std::string* err) {
    auto fail = [&](const char* m) {
        if (err) *err = m;
        return false;
    };
    if (n < 54 || d[0] != 'B' || d[1] != 'M') return fail("not bmp");
    uint32_t data_off = rd32le(d + 10);
    uint32_t dib = rd32le(d + 14);
    if (dib < 40 || 14 + dib > n) return fail("bmp: unsupported header");
    int w = rdi32le(d + 18);
    int h = rdi32le(d + 22);
    uint16_t bpp = rd16le(d + 28);
    uint32_t comp = rd32le(d + 30);
    bool top_down = false;
    if (h < 0) {
        top_down = true;
        h = -h;
    }
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384) return fail("bmp: bad size");
    if (comp != 0 && comp != 3) return fail("bmp: compressed format unsupported");
    if (bpp != 24 && bpp != 32 && bpp != 8) return fail("bmp: bpp unsupported");
    size_t row_bytes = (((size_t)w * bpp + 31) / 32) * 4;
    if ((uint64_t)data_off + (uint64_t)row_bytes * (uint64_t)h > n) return fail("bmp: truncated");
    std::vector<uint8_t> palette;
    if (bpp == 8) {
        uint32_t colors = rd32le(d + 46);
        if (colors == 0) colors = 256;
        uint32_t pal_off = 14 + dib;
        if (pal_off + colors * 4 > n) return fail("bmp: bad palette");
        palette.resize(colors * 4);
        std::memcpy(palette.data(), d + pal_off, colors * 4);
    }
    out.width = w;
    out.height = h;
    out.has_alpha = (bpp == 32);
    out.bgra.assign((size_t)w * (size_t)h * 4, 0);
    for (int y = 0; y < h; ++y) {
        const uint8_t* src = d + data_off + row_bytes * (size_t)(top_down ? y : (h - 1 - y));
        uint8_t* dst = out.bgra.data() + (size_t)y * (size_t)w * 4;
        for (int x = 0; x < w; ++x) {
            if (bpp == 24) {
                dst[0] = src[x * 3 + 0];
                dst[1] = src[x * 3 + 1];
                dst[2] = src[x * 3 + 2];
                dst[3] = 255;
            } else if (bpp == 32) {
                dst[0] = src[x * 4 + 0];
                dst[1] = src[x * 4 + 1];
                dst[2] = src[x * 4 + 2];
                dst[3] = src[x * 4 + 3];
            } else {
                size_t idx = (size_t)src[x] * 4;
                if (idx + 3 < palette.size()) {
                    dst[0] = palette[idx + 0];
                    dst[1] = palette[idx + 1];
                    dst[2] = palette[idx + 2];
                    dst[3] = 255;
                } else {
                    dst[0] = dst[1] = dst[2] = dst[3] = 255;
                }
            }
        }
    }
    return true;
}

}  // namespace

bool decode_image_auto(const uint8_t* data, size_t size, Image& out, std::string* err) {
    out = Image{};
    if (!data || size < 4) {
        if (err) *err = "empty image";
        return false;
    }
    if (size >= 8 && data[0] == 0x89 && data[1] == 'P' && data[2] == 'N' && data[3] == 'G')
        return png_decode(data, size, out, err);
    if (data[0] == 0xFF && data[1] == 0xD8) return jpeg_decode(data, size, out, err);
    if (size >= 12 && std::memcmp(data, "RIFF", 4) == 0 && std::memcmp(data + 8, "WEBP", 4) == 0)
        return webp_decode(data, size, out, err);
    if (data[0] == 'B' && data[1] == 'M') return bmp_decode(data, size, out, err);
    if (err) *err = "unknown image format";
    return false;
}

bool load_image_file_utf8(const std::string& path, Image& out, std::string* err) {
    std::vector<uint8_t> bytes;
    if (!read_file_utf8(path, bytes)) {
        if (err) *err = "read failed: " + path;
        return false;
    }
    return decode_image_auto(bytes.data(), bytes.size(), out, err);
}

}  // namespace vgemu
