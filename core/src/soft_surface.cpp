// VGEmu core — 公共 2D 软件画布实现
#include "vgemu/soft_surface.h"

#include <algorithm>
#include <cstring>

namespace vgemu {

std::vector<uint32_t> utf8_codepoints(const std::string& text) {
    std::vector<uint32_t> out;
    out.reserve(text.size());
    size_t i = 0;
    const size_t n = text.size();
    while (i < n) {
        uint8_t c = (uint8_t)text[i];
        uint32_t cp = 0xFFFD;
        size_t len = 1;
        if (c < 0x80) {
            cp = c;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < n) {
            cp = ((uint32_t)(c & 0x1F) << 6) | (uint32_t)(text[i + 1] & 0x3F);
            len = 2;
            if (cp < 0x80) cp = 0xFFFD;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < n) {
            cp = ((uint32_t)(c & 0x0F) << 12) | ((uint32_t)(text[i + 1] & 0x3F) << 6) | (uint32_t)(text[i + 2] & 0x3F);
            len = 3;
            if (cp < 0x800) cp = 0xFFFD;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < n) {
            cp = ((uint32_t)(c & 0x07) << 18) | ((uint32_t)(text[i + 1] & 0x3F) << 12) |
                 ((uint32_t)(text[i + 2] & 0x3F) << 6) | (uint32_t)(text[i + 3] & 0x3F);
            len = 4;
            if (cp < 0x10000) cp = 0xFFFD;
        }
        out.push_back(cp);
        i += len;
    }
    return out;
}

int soft_text_width(const std::string& text, int size) {
    int w = 0;
    for (uint32_t cp : utf8_codepoints(text)) {
        if (cp == '\n' || cp == '\r') break;
        w += (cp < 0x80) ? std::max(1, size / 2) : size;
    }
    return w;
}

void SoftSurface::reset(int w, int h) {
    width = std::max(0, w);
    height = std::max(0, h);
    rgba.assign((size_t)width * (size_t)height * 4, 0);
}

void SoftSurface::clear(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
        rgba[i] = r;
        rgba[i + 1] = g;
        rgba[i + 2] = b;
        rgba[i + 3] = a;
    }
}

void SoftSurface::blend_pixel(int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (x < 0 || y < 0 || x >= width || y >= height || a == 0) return;
    uint8_t* p = rgba.data() + ((size_t)y * (size_t)width + (size_t)x) * 4;
    if (a == 255) {
        p[0] = r;
        p[1] = g;
        p[2] = b;
        p[3] = 255;
        return;
    }
    uint32_t ia = a;
    uint32_t inv = 255 - ia;
    p[0] = (uint8_t)((r * ia + p[0] * inv + 127) / 255);
    p[1] = (uint8_t)((g * ia + p[1] * inv + 127) / 255);
    p[2] = (uint8_t)((b * ia + p[2] * inv + 127) / 255);
    p[3] = 255;  // 画布始终按不透明目标处理
}

void SoftSurface::fill_rect(int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    int x0 = std::max(0, x), y0 = std::max(0, y);
    int x1 = std::min(width, x + w), y1 = std::min(height, y + h);
    if (x1 <= x0 || y1 <= y0) return;
    for (int yy = y0; yy < y1; ++yy)
        for (int xx = x0; xx < x1; ++xx) blend_pixel(xx, yy, r, g, b, a);
}

void SoftSurface::blit_bgra_rect(const Image& img, int sx, int sy, int sw, int sh, int dx, int dy, uint8_t opacity) {
    if (img.width <= 0 || img.height <= 0 || img.bgra.empty()) return;
    // 源矩形裁剪到图像范围
    int x0 = std::max(0, sx), y0 = std::max(0, sy);
    int x1 = std::min(img.width, sx + sw), y1 = std::min(img.height, sy + sh);
    if (x1 <= x0 || y1 <= y0) return;
    int ox = dx + (x0 - sx), oy = dy + (y0 - sy);
    int w = x1 - x0, h = y1 - y0;
    int cx0 = std::max(0, ox), cy0 = std::max(0, oy);
    int cx1 = std::min(width, ox + w), cy1 = std::min(height, oy + h);
    if (cx1 <= cx0 || cy1 <= cy0) return;
    bool use_alpha = img.has_alpha;
    for (int yy = cy0; yy < cy1; ++yy) {
        const uint8_t* src = img.bgra.data() + ((size_t)(y0 + (yy - oy)) * (size_t)img.width + (size_t)x0) * 4;
        for (int xx = cx0; xx < cx1; ++xx) {
            const uint8_t* s = src + (size_t)(xx - ox) * 4;
            uint32_t a = use_alpha ? (uint32_t)s[3] * opacity / 255 : opacity;
            blend_pixel(xx, yy, s[2], s[1], s[0], (uint8_t)a);
        }
    }
}

void SoftSurface::blit_bgra(const Image& img, int dx, int dy, uint8_t opacity) {
    blit_bgra_rect(img, 0, 0, img.width, img.height, dx, dy, opacity);
}

void SoftSurface::blit_bgra_scaled(const Image& img, int dx, int dy, int dw, int dh, uint8_t opacity) {
    if (img.width <= 0 || img.height <= 0 || dw <= 0 || dh <= 0) return;
    int cx0 = std::max(0, dx), cy0 = std::max(0, dy);
    int cx1 = std::min(width, dx + dw), cy1 = std::min(height, dy + dh);
    if (cx1 <= cx0 || cy1 <= cy0) return;
    for (int yy = cy0; yy < cy1; ++yy) {
        int sy = (int)((int64_t)(yy - dy) * img.height / dh);
        if (sy >= img.height) sy = img.height - 1;
        const uint8_t* row = img.bgra.data() + (size_t)sy * (size_t)img.width * 4;
        for (int xx = cx0; xx < cx1; ++xx) {
            int sx = (int)((int64_t)(xx - dx) * img.width / dw);
            if (sx >= img.width) sx = img.width - 1;
            const uint8_t* s = row + (size_t)sx * 4;
            uint32_t a = img.has_alpha ? (uint32_t)s[3] * opacity / 255 : opacity;
            blend_pixel(xx, yy, s[2], s[1], s[0], (uint8_t)a);
        }
    }
}

void SoftSurface::draw_glyph(const SoftGlyph& glyph, int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (glyph.width <= 0 || glyph.height <= 0) return;
    for (int gy = 0; gy < glyph.height; ++gy) {
        int yy = y + gy;
        if (yy < 0 || yy >= height) continue;
        for (int gx = 0; gx < glyph.width; ++gx) {
            int xx = x + gx;
            if (xx < 0 || xx >= width) continue;
            uint8_t cov = glyph.alpha[(size_t)gy * (size_t)glyph.width + (size_t)gx];
            if (!cov) continue;
            blend_pixel(xx, yy, r, g, b, (uint8_t)((uint32_t)cov * a / 255));
        }
    }
}

void SoftSurface::to_frame(Frame& frame) const {
    frame.width = width;
    frame.height = height;
    frame.rgba = rgba;
}

std::vector<std::string> soft_wrap_text(const std::string& text, int size, int max_width) {
    std::vector<std::string> lines;
    if (max_width <= 0) max_width = 1;
    auto cps = utf8_codepoints(text);
    std::string cur;
    int cur_w = 0;
    auto encode = [](uint32_t cp) -> std::string {
        std::string s;
        if (cp < 0x80) {
            s.push_back((char)cp);
        } else if (cp < 0x800) {
            s.push_back((char)(0xC0 | (cp >> 6)));
            s.push_back((char)(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            s.push_back((char)(0xE0 | (cp >> 12)));
            s.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            s.push_back((char)(0x80 | (cp & 0x3F)));
        } else {
            s.push_back((char)(0xF0 | (cp >> 18)));
            s.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
            s.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            s.push_back((char)(0x80 | (cp & 0x3F)));
        }
        return s;
    };
    for (uint32_t cp : cps) {
        if (cp == '\r') continue;
        if (cp == '\n') {
            lines.push_back(cur);
            cur.clear();
            cur_w = 0;
            continue;
        }
        int w = (cp < 0x80) ? std::max(1, size / 2) : size;
        if (cur_w > 0 && cur_w + w > max_width) {
            lines.push_back(cur);
            cur.clear();
            cur_w = 0;
        }
        cur += encode(cp);
        cur_w += w;
    }
    if (!cur.empty() || lines.empty()) lines.push_back(cur);
    return lines;
}

int soft_draw_text(SoftSurface& surface, const SoftGlyphRaster& glyph, const std::string& text, int x, int y,
                   int max_width, const SoftTextStyle& style, int max_lines) {
    if (!glyph || text.empty() || style.size <= 0) return 0;
    int line_h = style.line_height > 0 ? style.line_height : style.size + style.size / 4 + 2;
    int cx = x, cy = y;
    int lines = 1;
    for (uint32_t cp : utf8_codepoints(text)) {
        if (cp == '\r') continue;
        if (cp == '\n') {
            if (max_lines > 0 && lines >= max_lines) break;
            ++lines;
            cx = x;
            cy += line_h;
            continue;
        }
        if (cp == ' ' || cp == 0x3000) {  // 空格直接推进，不依赖字体
            int w = (cp < 0x80) ? std::max(1, style.size / 2) : style.size;
            if (max_width > 0 && cx > x && cx + w > x + max_width) {
                if (max_lines > 0 && lines >= max_lines) break;
                ++lines;
                cx = x;
                cy += line_h;
                continue;
            }
            cx += w + style.spacing;
            continue;
        }
        int w = (cp < 0x80) ? std::max(1, style.size / 2) : style.size;
        if (max_width > 0 && cx > x && cx + w > x + max_width) {
            if (max_lines > 0 && lines >= max_lines) break;
            ++lines;
            cx = x;
            cy += line_h;
        }
        SoftGlyph g;
        if (glyph(cp, style.size, g) && g.width > 0 && g.height > 0) {
            int gx = cx - 2, gy = cy - 2;
            if (style.shadow) surface.draw_glyph(g, gx + 2, gy + 2, 0, 0, 0, (uint8_t)(style.a * 3 / 4));
            surface.draw_glyph(g, gx, gy, style.r, style.g, style.b, style.a);
        }
        cx += w + style.spacing;
    }
    return lines;
}

}  // namespace vgemu
