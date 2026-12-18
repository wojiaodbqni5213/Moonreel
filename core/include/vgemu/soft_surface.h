// VGEmu core — 公共 2D 软件画布（ONS / TyranoScript 骨架引擎共用）
// 只做最基础的 RGBA8 合成、贴图、字形绘制与按宽换行排版；不含任何平台 API。
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "vgemu/engine.h"
#include "vgemu/pb3.h"

namespace vgemu {

// 字形位图：覆盖度 alpha（width×height，0..255），由平台层（GDI / CoreText）提供
struct SoftGlyph {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> alpha;
};

// 字形光栅回调：codepoint 为 Unicode 码点（BMP 内），size 为字号像素
using SoftGlyphRaster = std::function<bool(uint32_t codepoint, int size, SoftGlyph& out)>;

// UTF-8 → 码点表（非法字节按替换符 U+FFFD 跳过）
std::vector<uint32_t> utf8_codepoints(const std::string& text);

// 单行文本的排版宽度（半角 = size/2，全角 = size）
int soft_text_width(const std::string& text, int size);

struct SoftTextStyle {
    int size = 24;
    uint8_t r = 255, g = 255, b = 255, a = 255;
    int line_height = 0;  // 0 = size + size/4 + 2
    int spacing = 0;      // 额外字距
    bool shadow = false;  // 1px 右下阴影
};

struct SoftSurface {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> rgba;  // R,G,B,A

    void reset(int w, int h);
    void clear(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255);
    void blend_pixel(int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t a);
    void fill_rect(int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b, uint8_t a);

    // 把 BGRA Image 贴到 (dx,dy)，opacity 为额外不透明度（0..255）
    void blit_bgra(const Image& img, int dx, int dy, uint8_t opacity = 255);
    // 裁剪源矩形后贴到 (dx,dy)
    void blit_bgra_rect(const Image& img, int sx, int sy, int sw, int sh, int dx, int dy, uint8_t opacity = 255);
    // 最近邻缩放到 (dx,dy,dw,dh)
    void blit_bgra_scaled(const Image& img, int dx, int dy, int dw, int dh, uint8_t opacity = 255);
    // 绘制字形覆盖度位图
    void draw_glyph(const SoftGlyph& glyph, int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t a);

    void to_frame(Frame& frame) const;
};

// 按 max_width 自动换行绘制 UTF-8 文本，返回占用的行数。
// 返回 0 表示 glyph 为空或文本为空；max_lines<=0 表示不限行数。
int soft_draw_text(SoftSurface& surface, const SoftGlyphRaster& glyph, const std::string& text, int x, int y,
                   int max_width, const SoftTextStyle& style, int max_lines = 0);
// 只做排版（不绘制）：返回每行文本（用于分页/测量）
std::vector<std::string> soft_wrap_text(const std::string& text, int size, int max_width);

}  // namespace vgemu
