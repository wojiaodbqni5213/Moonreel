// VGEmu core — CMVS 软件光栅器实现
// 移植自 cmvs-rs render/scene_render.rs 的 2D 路径（image_layer/child_layer/solid_layer/draw）
#include "vgemu/cmvs_render.h"
#include "vgemu/cvns_scene.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>
#include <unordered_map>
#include <cstdio>
#include <cstdlib>
#include <chrono>

namespace vgemu {
namespace {

enum class Blend { Replace, Alpha, Additive };

struct Layer {
    enum Kind { KImage, KSolid, KProjected, KRotated } kind = KImage;
    const Image* img = nullptr;
    int sx = 0, sy = 0, w = 0, h = 0;  // 源矩形（Image/Projected/Rotated 的 w/h 用 int；Rotated 另存 f32）
    int left = 0, top = 0;            // Image: corner / Solid: 左上角
    float quad[4] = {0, 0, 0, 0};     // Projected: left, top, right, bottom
    float corners[4][2] = {};         // Rotated: 四个角（像素空间）
    float rect[4] = {0, 0, 0, 0};     // Rotated: 源矩形 sx,sy,w,h（f32）
    uint8_t color[3] = {0, 0, 0};
    uint32_t alpha = 255;
    Blend blend = Blend::Alpha;
    // 遮罩转场（0x22a）：按源图像坐标采样 mask 绿色通道调制 alpha
    const Image* mask_img = nullptr;
    float mask_scale_x = 1.0f, mask_scale_y = 1.0f;
    float mask_progress = 0.0f;
    bool mask_put = true;
    bool wrap = false;  // KProjected: 纹理环绕寻址（0x2a2 世界广告牌粒子）
};

struct Entry {
    float order = 0;
    bool has_layer = false;
    Layer layer;
    std::vector<std::pair<float, Layer>> children;
};

inline float fbits(uint32_t u) {
    float f;
    std::memcpy(&f, &u, 4);
    return f;
}
inline int16_t i16w(uint32_t u) { return (int16_t)(uint16_t)u; }
inline int32_t i32w(uint32_t u) { return (int32_t)u; }

inline float order_of(const uint32_t* w) { return (float)i32w(w[10]); }

inline void put_px(uint8_t* dst, const uint8_t src[3], uint32_t alpha, Blend blend) {
    if (alpha > 255) alpha = 255;
    for (int c = 0; c < 3; ++c) {
        uint32_t s = src[c], t = dst[c];
        switch (blend) {
            case Blend::Replace:
                dst[c] = (uint8_t)s;
                break;
            case Blend::Alpha:
                dst[c] = (uint8_t)((s * alpha + t * (255 - alpha) + 127) / 255);
                break;
            case Blend::Additive:
                dst[c] = (uint8_t)std::min<uint32_t>(255, t + (s * alpha + 127) / 255);
                break;
        }
    }
}


inline uint32_t mask_alpha(const Layer& L, float tx, float ty, uint32_t a) {
    if (!L.mask_img || L.mask_img->width <= 0 || L.mask_img->height <= 0 || L.mask_img->bgra.empty()) return a;
    int mw = L.mask_img->width, mh = L.mask_img->height;
    int mx = (int)((tx + 0.5f) * L.mask_scale_x);
    int my = (int)((ty + 0.5f) * L.mask_scale_y);
    if (mx < 0) mx = 0; else if (mx >= mw) mx = mw - 1;
    if (my < 0) my = 0; else if (my >= mh) my = mh - 1;
    uint8_t g = L.mask_img->bgra[((size_t)my * mw + mx) * 4 + 1];
    float m = (float)g / 255.0f;
    float thr = L.mask_put ? m : (1.0f - m);
    float cov = (thr - L.mask_progress >= 0.0f) ? 0.0f : std::min(L.mask_progress - thr, 1.0f);
    return (uint32_t)std::lround((float)a * cov);
}

inline void attach_mask(Layer& L, const Ps2aVm::MaskTransition* m) {
    if (!m || !m->exists || !L.img) return;
    L.mask_img = &m->mask;
    if (m->mask.width > 0 && L.img->width > 0)
        L.mask_scale_x = (float)m->mask.width / (float)L.img->width;
    if (m->mask.height > 0 && L.img->height > 0)
        L.mask_scale_y = (float)m->mask.height / (float)L.img->height;
    if (m->duration == 0 || m->elapsed >= m->duration) {
        L.mask_progress = m->put ? 2.0f : 0.0f;
    } else {
        float ratio = (float)m->elapsed / (float)m->duration * 2.0f;
        L.mask_progress = m->put ? ratio : (2.0f - ratio);
    }
    L.mask_put = m->put;
}

inline void img_px(const Image& im, int x, int y, uint8_t out[4]) {
    const uint8_t* p = &im.bgra[((size_t)y * (size_t)im.width + (size_t)x) * 4];
    out[0] = p[2];  // R
    out[1] = p[1];  // G
    out[2] = p[0];  // B
    out[3] = im.has_alpha ? p[3] : 255;
}

Blend blend_for(const uint32_t* words, const Image* img, int64_t alpha) {
    if ((!img || !img->has_alpha) && alpha >= 255) return Blend::Replace;
    if (words[1] == 2) return Blend::Additive;
    return Blend::Alpha;
}

inline float trunc100(float v) {
    if (!(v > -21474836.0f && v < 21474836.0f)) return 0.0f;
    return (float)(int32_t)(v * 100.0f) / 100.0f;
}

// 旋转局部角点：左上、右上、左下、右下（对应 cmvs-rs rotated_local）
void rotated_local(float scx, float scy, int64_t ox, int64_t oy, int64_t w, int64_t h, float degrees,
                   float out[4][2]) {
    float left = (float)(-ox) * scx;
    float right = (float)(w - ox) * scx;
    float top = (float)(-oy) * scy;
    float bottom = (float)(h - oy) * scy;
    float theta = (360.0f - degrees) * 0.017453292f;
    float sn = (float)std::sin((double)theta);
    float cs = (float)std::cos((double)theta);
    float pts[4][2] = {{left, top}, {right, top}, {left, bottom}, {right, bottom}};
    for (int i = 0; i < 4; ++i) {
        float x = pts[i][0], y = pts[i][1];
        out[i][0] = trunc100(sn * y + cs * x);
        out[i][1] = trunc100(cs * y - x * sn);
    }
}

// 构建图像图层；返回 false 表示不绘制
bool image_layer(const Image* img, const uint32_t* words, int64_t posx, int64_t posy, int64_t alpha,
                 bool has_inherited, float inh_x, float inh_y, float inh_sx, float inh_sy,
                 float screen_scale, Layer& out) {
    int sx = i16w(words[2]), sy = i16w(words[3]);
    int64_t w = i16w(words[4]), h = i16w(words[5]);
    if (w <= 0 || h <= 0 || alpha <= 0) return false;
    float scale_x = fbits(words[18]), scale_y = fbits(words[19]);
    float degrees = (float)i32w(words[20]) / 100.0f;
    Blend blend = blend_for(words, img, alpha);
    out.img = img;
    out.alpha = (uint32_t)std::min<int64_t>(alpha, 255);
    out.blend = blend;
    out.sx = sx;
    out.sy = sy;

    if (degrees != 0.0f) {
        float px = has_inherited ? inh_x : (float)posx;
        float py = has_inherited ? inh_y : (float)posy;
        float scx = has_inherited ? inh_sx : scale_x;
        float scy = has_inherited ? inh_sy : scale_y;
        if (scx == 0.0f || scy == 0.0f) return false;
        float loc[4][2];
        rotated_local(scx, scy, i16w(words[6]), i16w(words[7]), w, h, degrees, loc);
        out.kind = Layer::KRotated;
        out.rect[0] = (float)sx;
        out.rect[1] = (float)sy;
        out.rect[2] = (float)w;
        out.rect[3] = (float)h;
        for (int i = 0; i < 4; ++i) {
            out.corners[i][0] = (loc[i][0] + px) * screen_scale - 0.5f;
            out.corners[i][1] = (loc[i][1] + py) * screen_scale - 0.5f;
        }
        return true;
    }
    if (has_inherited || scale_x != 1.0f || scale_y != 1.0f || screen_scale != 1.0f) {
        float px = has_inherited ? inh_x : (float)posx;
        float py = has_inherited ? inh_y : (float)posy;
        float scx = has_inherited ? inh_sx : scale_x;
        float scy = has_inherited ? inh_sy : scale_y;
        if (scx == 0.0f || scy == 0.0f) return false;
        float ox = (float)i16w(words[6]), oy = (float)i16w(words[7]);
        out.kind = Layer::KProjected;
        out.w = (int)w;
        out.h = (int)h;
        out.quad[0] = (px - ox * scx) * screen_scale - 0.5f;
        out.quad[1] = (py - oy * scy) * screen_scale - 0.5f;
        out.quad[2] = (px + ((float)w - ox) * scx) * screen_scale - 0.5f;
        out.quad[3] = (py + ((float)h - oy) * scy) * screen_scale - 0.5f;
        return true;
    }
    out.kind = Layer::KImage;
    out.w = (int)w;
    out.h = (int)h;
    out.left = (int)(posx - i16w(words[6]));
    out.top = (int)(posy - i16w(words[7]));
    return true;
}

bool solid_layer(const uint32_t* words, int64_t posx, int64_t posy, int64_t alpha, float screen_scale,
                 Layer& out) {
    int64_t w = i16w(words[4]), h = i16w(words[5]);
    if (w <= 0 || h <= 0 || alpha <= 0) return false;
    int64_t x = posx - i16w(words[6]), y = posy - i16w(words[7]);
    int64_t left = x, top = y, ww = w, hh = h;
    if (screen_scale != 1.0f) {
        int64_t l = (int64_t)std::ceil((float)x * screen_scale - 0.5f);
        int64_t t = (int64_t)std::ceil((float)y * screen_scale - 0.5f);
        int64_t r = (int64_t)std::ceil((float)(x + w) * screen_scale - 0.5f);
        int64_t b = (int64_t)std::ceil((float)(y + h) * screen_scale - 0.5f);
        left = l;
        top = t;
        ww = r - l;
        hh = b - t;
    }
    uint32_t col = words[14];
    out.kind = Layer::KSolid;
    out.left = (int)left;
    out.top = (int)top;
    out.w = (int)ww;
    out.h = (int)hh;
    out.color[0] = (uint8_t)((col >> 16) & 0xff);
    out.color[1] = (uint8_t)((col >> 8) & 0xff);
    out.color[2] = (uint8_t)(col & 0xff);
    out.alpha = (uint32_t)std::min<int64_t>(alpha, 255);
    if (out.alpha >= 255) out.blend = Blend::Replace;
    else if (words[1] == 2) out.blend = Blend::Additive;
    else out.blend = Blend::Alpha;
    return true;
}

bool child_layer(const SceneObject& parent, const Image* parent_img, const SceneObject& child,
                 const Image* child_img, float screen_scale, Layer& out) {
    const uint32_t* pw = parent.draw.words;
    const uint32_t* w = child.draw.words;
    const Image* img = child_img;
    if (!img && (w[14] & 0xff000000u) == 0) img = parent_img;
    int64_t ownx = i32w(w[8]), owny = i32w(w[9]);
    int64_t posx = ownx, posy = owny, alpha = 0;
    bool has_inh = false;
    float inh_x = 0, inh_y = 0, inh_sx = 1, inh_sy = 1;
    if (child.flags & 1) {
        int64_t opacity = i32w(w[17]), parent_op = i32w(pw[17]);
        if (opacity < 0) opacity = 0;
        if (parent_op < 0) parent_op = 0;
        posx = (int64_t)i32w(pw[8]) + ownx;
        posy = (int64_t)i32w(pw[9]) + owny;
        uint32_t prod = w[21] * pw[21] * (uint32_t)((opacity * parent_op) / 255);
        alpha = (int64_t)((int32_t)prod >> 16);
        float pscx = fbits(pw[18]), pscy = fbits(pw[19]);
        if (pscx != 1.0f || pscy != 1.0f) {
            has_inh = true;
            inh_x = (float)ownx * pscx + (float)i32w(pw[8]);
            inh_y = (float)owny * pscx + (float)i32w(pw[9]);
            inh_sx = fbits(w[18]) * pscx;
            inh_sy = fbits(w[19]) * pscy;
        }
    } else {
        alpha = (int64_t)(((int32_t)(w[17] * w[21])) >> 8);
    }
    if (img)
        return image_layer(img, w, posx, posy, alpha, has_inh, inh_x, inh_y, inh_sx, inh_sy,
                           screen_scale, out);
    if (has_inh && i16w(w[4]) > 0 && i16w(w[5]) > 0) return false;
    return solid_layer(w, posx, posy, alpha, screen_scale, out);
}

// ---- 光栅 ----
void draw_bilinear(const Image& img, float tx, float ty, uint8_t out[4]) {
    int iw = img.width, ih = img.height;
    float fx = std::floor(tx), fy = std::floor(ty);
    float wx = tx - fx, wy = ty - fy;
    int64_t x0 = (int64_t)fx, y0 = (int64_t)fy;
    auto clampx = [iw](int64_t v) { return (int)std::max<int64_t>(0, std::min<int64_t>(iw - 1, v)); };
    auto clampy = [ih](int64_t v) { return (int)std::max<int64_t>(0, std::min<int64_t>(ih - 1, v)); };
    uint8_t p00[4], p10[4], p01[4], p11[4];
    img_px(img, clampx(x0), clampy(y0), p00);
    img_px(img, clampx(x0 + 1), clampy(y0), p10);
    img_px(img, clampx(x0), clampy(y0 + 1), p01);
    img_px(img, clampx(x0 + 1), clampy(y0 + 1), p11);
    for (int c = 0; c < 4; ++c) {
        double upper = p00[c] * (1.0 - wx) + p10[c] * wx;
        double lower = p01[c] * (1.0 - wx) + p11[c] * wx;
        double v = upper * (1.0 - wy) + lower * wy;
        long r = (long)std::llround(v);
        out[c] = (uint8_t)std::max<long>(0, std::min<long>(255, r));
    }
}

void draw_layer(uint8_t* pixels, int width, int height, const Layer& L) {
    if (L.kind == Layer::KSolid) {
        int x0 = std::max(0, L.left), x1 = std::min(width, L.left + L.w);
        int y0 = std::max(0, L.top), y1 = std::min(height, L.top + L.h);
        if (x0 >= x1 || y0 >= y1) return;
        const uint32_t r = L.color[0], g = L.color[1], b = L.color[2];
        const uint32_t a = L.alpha;
        if (L.blend == Blend::Replace || a >= 255) {
            for (int y = y0; y < y1; ++y) {
                uint8_t* d = &pixels[((size_t)y * width + x0) * 4];
                for (int x = x0; x < x1; ++x, d += 4) { d[0] = (uint8_t)r; d[1] = (uint8_t)g; d[2] = (uint8_t)b; }
            }
        } else if (L.blend == Blend::Alpha) {
            const uint32_t ia = 255 - a;
            for (int y = y0; y < y1; ++y) {
                uint8_t* d = &pixels[((size_t)y * width + x0) * 4];
                for (int x = x0; x < x1; ++x, d += 4) {
                    d[0] = (uint8_t)((r * a + d[0] * ia + 127) / 255);
                    d[1] = (uint8_t)((g * a + d[1] * ia + 127) / 255);
                    d[2] = (uint8_t)((b * a + d[2] * ia + 127) / 255);
                }
            }
        } else {
            const uint32_t ar = (r * a + 127) / 255, ag = (g * a + 127) / 255, ab = (b * a + 127) / 255;
            for (int y = y0; y < y1; ++y) {
                uint8_t* d = &pixels[((size_t)y * width + x0) * 4];
                for (int x = x0; x < x1; ++x, d += 4) {
                    d[0] = (uint8_t)std::min<uint32_t>(255, d[0] + ar);
                    d[1] = (uint8_t)std::min<uint32_t>(255, d[1] + ag);
                    d[2] = (uint8_t)std::min<uint32_t>(255, d[2] + ab);
                }
            }
        }
        return;
    }
    const Image& img = *L.img;
    if (img.width <= 0 || img.height <= 0 || img.bgra.empty()) return;
    const int iw = img.width, ih = img.height;
    const uint8_t* ibase = img.bgra.data();
    const bool has_a = img.has_alpha;
    const uint32_t la = L.alpha;

    if (L.kind == Layer::KImage) {
        int x0 = std::max(0, L.left), x1 = std::min(width, L.left + L.w);
        int y0 = std::max(0, L.top), y1 = std::min(height, L.top + L.h);
        if (x0 >= x1 || y0 >= y1) return;
        if (L.blend == Blend::Replace && !has_a && la >= 255 && !L.mask_img) {
            // 不透明整图覆盖：按行直拷（BGRA→RGBA）
            for (int y = y0; y < y1; ++y) {
                int sy = std::max(0, std::min(ih - 1, L.sy + y - L.top));
                const uint8_t* s = ibase + ((size_t)sy * iw) * 4;
                uint8_t* d = &pixels[((size_t)y * width + x0) * 4];
                int sx = L.sx + x0 - L.left;
                for (int x = x0; x < x1; ++x, d += 4, ++sx) {
                    int csx = sx < 0 ? 0 : (sx >= iw ? iw - 1 : sx);
                    const uint8_t* p = s + (size_t)csx * 4;
                    d[0] = p[2]; d[1] = p[1]; d[2] = p[0];
                }
            }
            return;
        }
        for (int y = y0; y < y1; ++y) {
            int sy = std::max(0, std::min(ih - 1, L.sy + y - L.top));
            const uint8_t* s = ibase + ((size_t)sy * iw) * 4;
            uint8_t* d = &pixels[((size_t)y * width + x0) * 4];
            int sx = L.sx + x0 - L.left;
            if (L.blend == Blend::Alpha) {
                for (int x = x0; x < x1; ++x, d += 4, ++sx) {
                    int csx = sx < 0 ? 0 : (sx >= iw ? iw - 1 : sx);
                    const uint8_t* p = s + (size_t)csx * 4;
                    uint32_t a = has_a ? (((uint32_t)p[3] * la + 127) / 255) : la;
                    if (L.mask_img) a = mask_alpha(L, (float)csx, (float)sy, a);
                    if (!a) continue;
                    if (a >= 255) { d[0] = p[2]; d[1] = p[1]; d[2] = p[0]; continue; }
                    uint32_t ia = 255 - a;
                    d[0] = (uint8_t)((p[2] * a + d[0] * ia + 127) / 255);
                    d[1] = (uint8_t)((p[1] * a + d[1] * ia + 127) / 255);
                    d[2] = (uint8_t)((p[0] * a + d[2] * ia + 127) / 255);
                }
            } else if (L.blend == Blend::Replace) {
                for (int x = x0; x < x1; ++x, d += 4, ++sx) {
                    int csx = sx < 0 ? 0 : (sx >= iw ? iw - 1 : sx);
                    const uint8_t* p = s + (size_t)csx * 4;
                    if (L.mask_img) {
                        uint32_t a = mask_alpha(L, (float)csx, (float)sy, la);
                        if (!a) continue;
                        if (a >= 255) { d[0] = p[2]; d[1] = p[1]; d[2] = p[0]; continue; }
                        uint32_t ia = 255 - a;
                        d[0] = (uint8_t)((p[2] * a + d[0] * ia + 127) / 255);
                        d[1] = (uint8_t)((p[1] * a + d[1] * ia + 127) / 255);
                        d[2] = (uint8_t)((p[0] * a + d[2] * ia + 127) / 255);
                    } else {
                        d[0] = p[2]; d[1] = p[1]; d[2] = p[0];
                    }
                }
            } else {
                for (int x = x0; x < x1; ++x, d += 4, ++sx) {
                    int csx = sx < 0 ? 0 : (sx >= iw ? iw - 1 : sx);
                    const uint8_t* p = s + (size_t)csx * 4;
                    uint32_t a = has_a ? (((uint32_t)p[3] * la + 127) / 255) : la;
                    if (L.mask_img) a = mask_alpha(L, (float)csx, (float)sy, a);
                    if (!a) continue;
                    uint32_t ia = 255 - a;
                    (void)ia;
                    d[0] = (uint8_t)std::min<uint32_t>(255, d[0] + (p[2] * a + 127) / 255);
                    d[1] = (uint8_t)std::min<uint32_t>(255, d[1] + (p[1] * a + 127) / 255);
                    d[2] = (uint8_t)std::min<uint32_t>(255, d[2] + (p[0] * a + 127) / 255);
                }
            }
        }
        return;
    }
    if (L.kind == Layer::KProjected) {
        float left = L.quad[0], top = L.quad[1], right = L.quad[2], bottom = L.quad[3];
        if (right == left || bottom == top) return;
        if (L.wrap) {
            // 环绕寻址双线性采样 + alpha 混合（cmvs-rs draw_projected::<true>，用于广告牌粒子）
            double stepx = (double)L.w / ((double)right - (double)left);
            double stepy = (double)L.h / ((double)bottom - (double)top);
            auto span = [](float from, float to, int limit) {
                double a = std::ceil((double)from);
                double b = std::ceil((double)to);
                a = std::max(0.0, std::min((double)limit, a));
                b = std::max(0.0, std::min((double)limit, b));
                return std::pair<int, int>((int)a, (int)b);
            };
            auto xs = span(left, right, width);
            auto ys = span(top, bottom, height);
            if (xs.first >= xs.second || ys.first >= ys.second) return;
            auto wrapi = [](int64_t v, int n) {
                int r = (int)(v % n);
                return r < 0 ? r + n : r;
            };
            for (int y = ys.first; y < ys.second; ++y) {
                float ty = (float)L.sy + ((float)y - top) * (float)stepy - 0.5f;
                float fy = std::floor(ty), wy = ty - fy;
                int64_t y0 = (int64_t)fy;
                int iy0 = wrapi(y0, ih), iy1 = wrapi(y0 + 1, ih);
                const uint8_t* r0 = ibase + ((size_t)iy0 * iw) * 4;
                const uint8_t* r1 = ibase + ((size_t)iy1 * iw) * 4;
                uint8_t* d = &pixels[((size_t)y * width + xs.first) * 4];
                for (int x = xs.first; x < xs.second; ++x, d += 4) {
                    float tx = (float)L.sx + ((float)x - left) * (float)stepx - 0.5f;
                    float fx = std::floor(tx), wx = tx - fx;
                    int64_t x0 = (int64_t)fx;
                    int ix0 = wrapi(x0, iw), ix1 = wrapi(x0 + 1, iw);
                    const uint8_t* p00 = r0 + (size_t)ix0 * 4;
                    const uint8_t* p10 = r0 + (size_t)ix1 * 4;
                    const uint8_t* p01 = r1 + (size_t)ix0 * 4;
                    const uint8_t* p11 = r1 + (size_t)ix1 * 4;
                    auto sample = [&](int ch) -> int {
                        double upper = p00[ch] * (1.0 - wx) + p10[ch] * wx;
                        double lower = p01[ch] * (1.0 - wx) + p11[ch] * wx;
                        double v = upper * (1.0 - wy) + lower * wy;
                        long r = (long)std::llround(v);
                        return (int)std::max<long>(0, std::min<long>(255, r));
                    };
                    int bb = sample(0), gg = sample(1), rr = sample(2);
                    int a = has_a ? sample(3) : 255;
                    a = (a * (int)la + 127) / 255;
                    if (!a) continue;
                    if (a >= 255) { d[0] = (uint8_t)rr; d[1] = (uint8_t)gg; d[2] = (uint8_t)bb; continue; }
                    uint32_t ia = 255 - (uint32_t)a;
                    d[0] = (uint8_t)((rr * a + d[0] * ia + 127) / 255);
                    d[1] = (uint8_t)((gg * a + d[1] * ia + 127) / 255);
                    d[2] = (uint8_t)((bb * a + d[2] * ia + 127) / 255);
                }
            }
            return;
        }
        double stepx = (double)L.w / ((double)right - (double)left);
        double stepy = (double)L.h / ((double)bottom - (double)top);
        auto span = [](float from, float to, int limit) {
            double a = std::ceil((double)from);
            double b = std::ceil((double)to);
            a = std::max(0.0, std::min((double)limit, a));
            b = std::max(0.0, std::min((double)limit, b));
            return std::pair<int, int>((int)a, (int)b);
        };
        auto xs = span(left, right, width);
        auto ys = span(top, bottom, height);
        if (xs.first >= xs.second || ys.first >= ys.second) return;
        const int x0 = xs.first, x1 = xs.second, y0 = ys.first, y1 = ys.second;
        // 16.16 定点双线性采样（原实现每像素多次 double/floor/llround 过慢：全屏层 ~35ms → ~4ms）
        const int64_t stepx16 = (int64_t)std::llround(stepx * 65536.0);
        const int64_t stepy16 = (int64_t)std::llround(stepy * 65536.0);
        const int64_t xbase16 =
            (int64_t)std::llround(((double)L.sx + ((double)x0 - (double)left) * stepx - 0.5) * 65536.0);
        const int64_t ybase16 =
            (int64_t)std::llround(((double)L.sy + ((double)y0 - (double)top) * stepy - 0.5) * 65536.0);
        const int iw1 = iw - 1, ih1 = ih - 1;
        // 快速路径：1:1 投影（step=1，如 3D 投影背景）：等价于 2x2 四点平均双线性，避免逐像素定点开销
        if (!L.mask_img && stepx16 == 65536 && stepy16 == 65536) {
            for (int y = y0; y < y1; ++y) {
                int64_t ty16 = ybase16 + (int64_t)(y - y0) * stepy16;
                int iy = (int)(ty16 >> 16);
                int iy0 = iy < 0 ? 0 : (iy > ih1 ? ih1 : iy);
                int iy1 = iy + 1 < 0 ? 0 : (iy + 1 > ih1 ? ih1 : iy + 1);
                const uint8_t* r0 = ibase + ((size_t)iy0 * iw) * 4;
                const uint8_t* r1 = ibase + ((size_t)iy1 * iw) * 4;
                uint8_t* d = &pixels[((size_t)y * width + x0) * 4];
                int64_t tx16 = xbase16;
                for (int x = x0; x < x1; ++x, tx16 += 65536, d += 4) {
                    int ix = (int)(tx16 >> 16);
                    int ix0 = ix < 0 ? 0 : (ix > iw1 ? iw1 : ix);
                    int ix1 = ix + 1 < 0 ? 0 : (ix + 1 > iw1 ? iw1 : ix + 1);
                    const uint8_t* p00 = r0 + (size_t)ix0 * 4;
                    const uint8_t* p10 = r0 + (size_t)ix1 * 4;
                    const uint8_t* p01 = r1 + (size_t)ix0 * 4;
                    const uint8_t* p11 = r1 + (size_t)ix1 * 4;
                    uint32_t a = has_a ? ((uint32_t)(p00[3] + p10[3] + p01[3] + p11[3] + 2) >> 2) : 255u;
                    a = (a * la + 127) / 255;
                    if ((L.blend == Blend::Alpha || L.blend == Blend::Additive) && !a) continue;
                    int bb = (p00[0] + p10[0] + p01[0] + p11[0] + 2) >> 2;
                    int gg = (p00[1] + p10[1] + p01[1] + p11[1] + 2) >> 2;
                    int rr = (p00[2] + p10[2] + p01[2] + p11[2] + 2) >> 2;
                    if (L.blend == Blend::Replace) {
                        d[0] = (uint8_t)rr; d[1] = (uint8_t)gg; d[2] = (uint8_t)bb;
                    } else if (L.blend == Blend::Alpha) {
                        if (a >= 255) { d[0] = (uint8_t)rr; d[1] = (uint8_t)gg; d[2] = (uint8_t)bb; continue; }
                        uint32_t ia = 255 - a;
                        d[0] = (uint8_t)((rr * a + d[0] * ia + 127) / 255);
                        d[1] = (uint8_t)((gg * a + d[1] * ia + 127) / 255);
                        d[2] = (uint8_t)((bb * a + d[2] * ia + 127) / 255);
                    } else {
                        d[0] = (uint8_t)std::min<uint32_t>(255, d[0] + (rr * a + 127) / 255);
                        d[1] = (uint8_t)std::min<uint32_t>(255, d[1] + (gg * a + 127) / 255);
                        d[2] = (uint8_t)std::min<uint32_t>(255, d[2] + (bb * a + 127) / 255);
                    }
                }
            }
            return;
        }
        // 快速路径：2 倍整数放大（如 640x360 场景视频叠层 → 1280x720），最近邻采样 + alpha 混合
        if (!L.mask_img && L.blend == Blend::Alpha && stepx16 == 32768 && stepy16 == 32768) {
            for (int y = y0; y < y1; ++y) {
                int64_t ty16 = ybase16 + (int64_t)(y - y0) * stepy16;
                int iy = (int)(ty16 >> 16);
                iy = iy < 0 ? 0 : (iy > ih1 ? ih1 : iy);
                const uint8_t* row = ibase + ((size_t)iy * iw) * 4;
                uint8_t* d = &pixels[((size_t)y * width + x0) * 4];
                int64_t tx16 = xbase16;
                for (int x = x0; x < x1; ++x, tx16 += stepx16, d += 4) {
                    int ix = (int)(tx16 >> 16);
                    ix = ix < 0 ? 0 : (ix > iw1 ? iw1 : ix);
                    const uint8_t* p = row + (size_t)ix * 4;
                    uint32_t a = has_a ? (((uint32_t)p[3] * la + 127) / 255) : la;
                    if (!a) continue;
                    if (a >= 255) { d[0] = p[2]; d[1] = p[1]; d[2] = p[0]; continue; }
                    uint32_t ia = 255 - a;
                    d[0] = (uint8_t)((p[2] * a + d[0] * ia + 127) / 255);
                    d[1] = (uint8_t)((p[1] * a + d[1] * ia + 127) / 255);
                    d[2] = (uint8_t)((p[0] * a + d[2] * ia + 127) / 255);
                }
            }
            return;
        }
        for (int y = y0; y < y1; ++y) {
            int64_t ty16 = ybase16 + (int64_t)(y - y0) * stepy16;
            int iy = (int)(ty16 >> 16);
            int fy = (int)((ty16 >> 8) & 0xff);
            int iy0 = iy < 0 ? 0 : (iy > ih1 ? ih1 : iy);
            int iy1 = iy + 1 < 0 ? 0 : (iy + 1 > ih1 ? ih1 : iy + 1);
            const uint8_t* r0 = ibase + ((size_t)iy0 * iw) * 4;
            const uint8_t* r1 = ibase + ((size_t)iy1 * iw) * 4;
            uint8_t* d = &pixels[((size_t)y * width + x0) * 4];
            int64_t tx16 = xbase16;
            for (int x = x0; x < x1; ++x, tx16 += stepx16, d += 4) {
                int ix = (int)(tx16 >> 16);
                int fx = (int)((tx16 >> 8) & 0xff);
                int ix0 = ix < 0 ? 0 : (ix > iw1 ? iw1 : ix);
                int ix1 = ix + 1 < 0 ? 0 : (ix + 1 > iw1 ? iw1 : ix + 1);
                const uint8_t* p00 = r0 + (size_t)ix0 * 4;
                const uint8_t* p10 = r0 + (size_t)ix1 * 4;
                const uint8_t* p01 = r1 + (size_t)ix0 * 4;
                const uint8_t* p11 = r1 + (size_t)ix1 * 4;
                int w00 = (256 - fx) * (256 - fy), w10 = fx * (256 - fy);
                int w01 = (256 - fx) * fy, w11 = fx * fy;
                uint32_t a = has_a ? (uint32_t)((p00[3] * w00 + p10[3] * w10 + p01[3] * w01 + p11[3] * w11 + 32768) >> 16)
                                   : 255u;
                a = (a * la + 127) / 255;
                if (L.mask_img) {
                    float tx_s = (float)ix + (float)fx / 256.0f;
                    float ty_s = (float)iy + (float)fy / 256.0f;
                    a = mask_alpha(L, tx_s, ty_s, a);
                }
                if ((L.blend == Blend::Alpha || L.blend == Blend::Additive) && !a) continue;
                int bb = (p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11 + 32768) >> 16;
                int gg = (p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11 + 32768) >> 16;
                int rr = (p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11 + 32768) >> 16;
                if (L.blend == Blend::Alpha) {
                    if (a >= 255) { d[0] = (uint8_t)rr; d[1] = (uint8_t)gg; d[2] = (uint8_t)bb; continue; }
                    uint32_t ia = 255 - a;
                    d[0] = (uint8_t)((rr * a + d[0] * ia + 127) / 255);
                    d[1] = (uint8_t)((gg * a + d[1] * ia + 127) / 255);
                    d[2] = (uint8_t)((bb * a + d[2] * ia + 127) / 255);
                } else if (L.blend == Blend::Replace) {
                    d[0] = (uint8_t)rr; d[1] = (uint8_t)gg; d[2] = (uint8_t)bb;
                } else {
                    d[0] = (uint8_t)std::min<uint32_t>(255, d[0] + (rr * a + 127) / 255);
                    d[1] = (uint8_t)std::min<uint32_t>(255, d[1] + (gg * a + 127) / 255);
                    d[2] = (uint8_t)std::min<uint32_t>(255, d[2] + (bb * a + 127) / 255);
                }
            }
        }
        return;
    }
    // Rotated: 两个三角形，重心坐标仿射采样
    double u0 = L.rect[0], v0 = L.rect[1], u1 = L.rect[0] + L.rect[2], v1 = L.rect[1] + L.rect[3];
    double tex[4][2] = {{u0, v0}, {u1, v0}, {u0, v1}, {u1, v1}};
    double pt[4][2];
    for (int i = 0; i < 4; ++i) {
        pt[i][0] = L.corners[i][0];
        pt[i][1] = L.corners[i][1];
    }
    const int tris[2][3] = {{0, 1, 2}, {1, 3, 2}};
    auto edge = [](const double a[2], const double b[2], const double q[2]) {
        return (b[0] - a[0]) * (q[1] - a[1]) - (b[1] - a[1]) * (q[0] - a[0]);
    };
    for (int t = 0; t < 2; ++t) {
        double p[3][2], tc[3][2];
        for (int i = 0; i < 3; ++i) {
            p[i][0] = pt[tris[t][i]][0];
            p[i][1] = pt[tris[t][i]][1];
            tc[i][0] = tex[tris[t][i]][0];
            tc[i][1] = tex[tris[t][i]][1];
        }
        double area = edge(p[0], p[1], p[2]);
        if (area == 0.0) continue;
        if (area < 0.0) {
            std::swap(p[1], p[2]);
            std::swap(tc[1], tc[2]);
            area = -area;
        }
        auto top_left = [](const double a[2], const double b[2]) {
            return b[1] < a[1] || (b[1] == a[1] && b[0] > a[0]);
        };
        const int edges[3][2] = {{1, 2}, {2, 0}, {0, 1}};
        double minx = std::min({p[0][0], p[1][0], p[2][0]});
        double maxx = std::max({p[0][0], p[1][0], p[2][0]});
        double miny = std::min({p[0][1], p[1][1], p[2][1]});
        double maxy = std::max({p[0][1], p[1][1], p[2][1]});
        int x0 = (int)std::max(0.0, std::min((double)width, std::floor(minx)));
        int x1 = (int)std::max(0.0, std::min((double)width, std::ceil(maxx) + 1.0));
        int y0 = (int)std::max(0.0, std::min((double)height, std::floor(miny)));
        int y1 = (int)std::max(0.0, std::min((double)height, std::ceil(maxy) + 1.0));
        for (int y = y0; y < y1; ++y) {
            for (int x = x0; x < x1; ++x) {
                double q[2] = {(double)x, (double)y};
                double weights[3];
                bool inside = true;
                for (int e = 0; e < 3; ++e) {
                    weights[e] = edge(p[edges[e][0]], p[edges[e][1]], q);
                    if (!(weights[e] > 0.0 ||
                          (weights[e] == 0.0 && top_left(p[edges[e][0]], p[edges[e][1]])))) {
                        inside = false;
                        break;
                    }
                }
                if (!inside) continue;
                double tx = 0, ty = 0;
                for (int i = 0; i < 3; ++i) {
                    tx += weights[i] * tc[i][0];
                    ty += weights[i] * tc[i][1];
                }
                uint8_t px[4];
                draw_bilinear(img, (float)(tx / area) - 0.5f, (float)(ty / area) - 0.5f, px);
                uint32_t alpha = ((uint32_t)px[3] * L.alpha + 127) / 255;
                if (L.mask_img) alpha = mask_alpha(L, (float)(tx / area), (float)(ty / area), alpha);
                uint8_t* dst = &pixels[((size_t)y * width + x) * 4];
                put_px(dst, px, alpha, L.blend);
            }
        }
    }
}


// ---------------- 3D 摄像机投影（cmvs-rs render/camera.rs） ----------------
struct ObjectProjection {
    float posx = 0, posy = 0, depth = 0, scale = 0;
    int fade = 255;
};

inline int32_t trunc_f32(float v) {
    if (std::isnan(v) || !(v >= -2147483648.0f && v < 2147483648.0f)) return INT32_MIN;
    return (int32_t)v;
}

bool project_object(const Camera& cam, float wx, float wy, float wz, float offset, float reference,
                    ObjectProjection& out) {
    uint32_t type = cam.words[0];
    if (type == 3) {
        float depth = wz - cam.f(3);
        if (std::isnan(depth) || depth <= 9.0f) return false;
        float p[3];
        cam.project(0, wx, wy, wz, offset, reference, p);
        float ratio = reference / depth;
        int fade = depth >= 10.0f ? 255 : trunc_f32((depth - 9.0f) * 256.0f);
        out.posx = p[0];
        out.posy = p[1];
        out.depth = depth;
        out.scale = ratio * ratio;
        out.fade = fade;
        return true;
    }
    double f[40];
    for (int i = 0; i < 40; ++i) f[i] = cam.f(i);
    if (type == 2) {
        float depth = wz - cam.f(3);
        if (std::isnan(depth) || depth <= 9.0f) return false;
        float shift = 0.0f;
        if (f[13] != 0.0) {
            float half = (float)(f[7] * 0.5);
            shift = (float)((double)half * (f[13] / 45.0) * ((double)depth / f[6]));
        }
        float ratio = (float)((double)reference / (double)depth);
        float scale = (float)((double)ratio * (double)ratio);
        float relative = (float)((double)depth / f[6]);
        float hscale = (float)(f[9] / ((double)relative * f[7]));
        float horizontal = (float)(((double)wx - (f[1] + (double)shift)) * (double)ratio);
        float sx = (float)((double)hscale * (double)horizontal + f[15]);
        float vertical = (float)((double)ratio * (f[2] - (double)wy));
        float vscale = (float)(f[10] / f[8]);
        float sy = (float)(((double)vertical + (double)offset) * (double)vscale + f[16]);
        sy = (float)((double)sy + ((double)reference - (double)depth + (double)0.3f) * f[11]);
        int fade = depth >= 10.0f ? 255 : trunc_f32((depth - 9.0f) * 256.0f);
        out.posx = sx; out.posy = sy; out.depth = depth; out.scale = scale; out.fade = fade;
        return true;
    }
    if (type == 1) {
        float depth = wz - cam.f(3);
        if (std::isnan(depth) || depth <= 0.0f) return false;
        float delta = (float)(((double)reference - (double)depth) * 0.5);
        float scale;
        if (reference == depth) scale = 1.0f;
        else if (delta < 0.0f) {
            float denom = std::fabs(delta) + 1.0f;
            scale = (float)(1.0 / (double)denom);
        } else {
            scale = delta + 1.0f;
        }
        int fade = depth >= 0.5f ? 255 : trunc_f32(depth * 512.0f);
        float half = (float)(f[6] * 0.5);
        float gap = (float)((f[6] - (double)depth) * 0.5);
        float persp = (float)(1.0 / (((double)half - (double)gap) / (double)half));
        float horizontal = (float)(((double)wx - f[1]) * (double)persp);
        float hscale = (float)(f[9] / f[7]);
        float sx = (float)((double)horizontal * (double)hscale + f[9] * 0.5);
        float vertical = (float)((f[2] - (double)wy) * (double)persp);
        float vscale = (float)(f[10] / f[8]);
        float sy = (float)(((double)vertical + (double)offset) * (double)vscale + f[10] * 0.5);
        sy = (float)((double)sy + ((double)reference - (double)depth) * f[11]);
        out.posx = sx; out.posy = sy; out.depth = depth; out.scale = scale; out.fade = fade;
        return true;
    }
    return false;
}

inline const Image* obj_img(const SceneObject& o, const ImageFetch& fetch) {
    if (o.inline_img.width > 0) return &o.inline_img;
    return (o.has_image && !o.image.empty()) ? fetch(o.image) : nullptr;
}

bool make_projected_layer(const SceneObject& obj, const Camera& cam, const ImageFetch& fetch, Layer& L, const Ps2aVm::MaskTransition* mask) {
    const uint32_t* w = obj.draw.words;
    float z = fbits(w[13]);
    float key = (obj.depth_bias + z) - cam.f(3);
    if (std::isnan(key) || key <= 0.0f) return false;
    if (w[0] == 3 && cam.words[37] == 0) return false;
    const Image* img = obj_img(obj, fetch);
    if (!img) return false;
    float wx = fbits(w[11]), wy = fbits(w[12]), wz = fbits(w[13]);
    ObjectProjection pr;
    if (!project_object(cam, wx, wy, wz, fbits(w[16]), fbits(w[15]), pr)) return false;
    int32_t opacity = (int32_t)(w[17] * w[21]) >> 8;
    int32_t alpha = (int32_t)((uint32_t)pr.fade * (uint32_t)opacity) / 255;
    if (alpha <= 0 || pr.scale <= 0.0f) return false;
    int sx = i16w(w[2]), sy = i16w(w[3]);
    int64_t ww = i16w(w[4]), hh = i16w(w[5]);
    if (ww <= 0 || hh <= 0) return false;
    float localx = fbits(w[18]), localy = fbits(w[19]);
    if (pr.scale * localx <= 0.0f || pr.scale * localy <= 0.0f) return false;
    float px = pr.posx, py = pr.posy;
    float degrees = (float)i32w(w[20]) / 100.0f;
    L.img = img;
    L.sx = sx;
    L.sy = sy;
    L.alpha = (uint32_t)std::min(alpha, 255);
    L.blend = blend_for(w, img, alpha);
    if (degrees != 0.0f) {
        float loc[4][2];
        rotated_local(localx, localy, i16w(w[6]), i16w(w[7]), ww, hh, degrees, loc);
        L.kind = Layer::KRotated;
        L.rect[0] = (float)sx; L.rect[1] = (float)sy;
        L.rect[2] = (float)ww; L.rect[3] = (float)hh;
        for (int i = 0; i < 4; ++i) {
            L.corners[i][0] = loc[i][0] * pr.scale + px - 0.5f;
            L.corners[i][1] = loc[i][1] * pr.scale + py - 0.5f;
        }
        attach_mask(L, mask);
        return true;
    }
    float ox = -(float)i16w(w[6]), oy = -(float)i16w(w[7]);
    L.kind = Layer::KProjected;
    L.w = (int)ww;
    L.h = (int)hh;
    L.quad[0] = (ox * localx * pr.scale + px) - 0.5f;
    L.quad[1] = (oy * localy * pr.scale + py) - 0.5f;
    L.quad[2] = (((float)ww + ox) * localx * pr.scale + px) - 0.5f;
    L.quad[3] = (((float)hh + oy) * localy * pr.scale + py) - 0.5f;
    attach_mask(L, mask);
    return true;
}

// ---------------- 3D 设备视图投影（cmvs-rs render/camera/view.rs，用于 0x2a2 世界广告牌粒子） ----------------
struct DeviceViewProjection {
    float eye[3] = {0, 0, 0};
    float axes[3][3] = {};  // right, up, forward
    float scale_x = 1.0f, scale_y = 1.0f;
    float width = 0.0f, height = 0.0f;
};

bool device_view_projection(const uint32_t words[7], int width, int height, DeviceViewProjection& out) {
    float v[7];
    for (int i = 0; i < 7; ++i) {
        v[i] = fbits(words[i]);
        if (!std::isfinite(v[i])) return false;
    }
    if (!(v[6] > 0.0f && v[6] < 180.0f) || width <= 0 || height <= 0) return false;
    const float PI = 3.14159265358979323846f;
    auto rad = [PI](float deg) -> double { return (double)(deg / 180.0f * PI); };
    double pitch = rad(v[3]), yaw = rad(v[4]), roll = rad(v[5]);
    auto quantize = [](double value) -> float { return (float)((int32_t)(value * 1000.0)) / 1000.0f; };
    float dir[3] = {quantize(std::sin(yaw) * std::cos(pitch)), quantize(-std::sin(pitch)),
                    quantize(std::cos(yaw) * std::cos(pitch))};
    float upv[3] = {quantize(-std::sin(roll)), quantize(std::cos(roll)), 0.0f};
    float eye[3] = {v[0], v[1], v[2]};
    auto normalize = [](float a[3]) {
        float len = std::sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
        a[0] /= len; a[1] /= len; a[2] /= len;
    };
    auto cross = [](const float a[3], const float b[3], float o[3]) {
        o[0] = a[1] * b[2] - a[2] * b[1];
        o[1] = a[2] * b[0] - a[0] * b[2];
        o[2] = a[0] * b[1] - a[1] * b[0];
    };
    float forward[3] = {(eye[0] + dir[0]) - eye[0], (eye[1] + dir[1]) - eye[1], (eye[2] + dir[2]) - eye[2]};
    normalize(forward);
    float right[3];
    cross(upv, forward, right);
    normalize(right);
    float up2[3];
    cross(forward, right, up2);
    for (int i = 0; i < 3; ++i) {
        if (!std::isfinite(forward[i]) || !std::isfinite(right[i]) || !std::isfinite(up2[i])) return false;
    }
    float w = (float)width, h = (float)height;
    float scale_y = 1.0f / std::tan(v[6] * (PI / 180.0f) * 0.5f);
    for (int i = 0; i < 3; ++i) {
        out.eye[i] = eye[i];
        out.axes[0][i] = right[i];
        out.axes[1][i] = up2[i];
        out.axes[2][i] = forward[i];
    }
    out.scale_y = scale_y;
    out.scale_x = scale_y / (w / h);
    out.width = w;
    out.height = h;
    return true;
}

bool device_view_billboard(const DeviceViewProjection& vp, const float pos[3], float sx, float sy, float quad[4]) {
    for (int i = 0; i < 3; ++i)
        if (!std::isfinite(pos[i])) return false;
    if (!(sx > 0.0f && sy > 0.0f)) return false;
    float c[3];
    for (int i = 0; i < 3; ++i) {
        const float* axis = vp.axes[i];
        c[i] = (pos[0] * axis[0] + pos[1] * axis[1] + pos[2] * axis[2]) -
               (vp.eye[0] * axis[0] + vp.eye[1] * axis[1] + vp.eye[2] * axis[2]);
    }
    if (!std::isfinite(c[0]) || !std::isfinite(c[1]) || !std::isfinite(c[2])) return false;
    float x = c[0], y = c[1], z = c[2];
    if (z < 0.1f || z >= 100.0f) return false;
    auto horizontal = [&](float offset) { return ((x + offset) * vp.scale_x / z + 1.0f) * vp.width * 0.5f; };
    auto vertical = [&](float offset) { return (1.0f - (y + offset) * vp.scale_y / z) * vp.height * 0.5f; };
    quad[0] = horizontal(-sx * 0.5f);
    quad[1] = vertical(sy * 0.5f);
    quad[2] = horizontal(sx * 0.5f);
    quad[3] = vertical(-sy * 0.5f);
    for (int i = 0; i < 4; ++i)
        if (!std::isfinite(quad[i])) return false;
    return true;
}

// 图像碎片效果（0x2a8）渲染：池对象 + 每个碎片（共享池图像，按 draw.words 旋转/缩放/漂移）
void add_fragment_entries(const Ps2aVm::FragmentEffect& eff, int width, const ImageFetch& fetch,
                          std::vector<Entry>& entries) {
    if (!eff.exists || !eff.pool.shown) {
        if (eff.exists && std::getenv("VG_TRACE_FLAGS"))
            std::fprintf(stderr, "[frag] frame=%d skip: pool.shown=%d pool.has_draw=%d pool.img='%s' inline=%dx%d\n",
                         g_vg_frame, (int)eff.pool.shown, (int)eff.pool.has_draw, eff.pool.image.c_str(),
                         eff.pool.inline_img.width, eff.pool.inline_img.height);
        return;
    }
    const Image* pimg = nullptr;
    if (eff.pool.inline_img.width > 0)
        pimg = &eff.pool.inline_img;
    else if (eff.pool.has_image && !eff.pool.image.empty() && fetch)
        pimg = fetch(eff.pool.image);
    if (std::getenv("VG_TRACE_FLAGS"))
        std::fprintf(stderr, "[frag] frame=%d pool.shown=%d draw=%d pimg=%dx%d frags=%zu elapsed=%u complete=%d\n",
                     g_vg_frame, (int)eff.pool.shown, (int)eff.pool.has_draw, pimg ? pimg->width : 0,
                     pimg ? pimg->height : 0, eff.fragments.size(), eff.elapsed, (int)eff.complete);
    if (eff.pool.has_draw && pimg) {
        const uint32_t* w = eff.pool.draw.words;
        float screen_scale = eff.pool.logical_size[0] == 0 ? 1.0f : (float)width / (float)eff.pool.logical_size[0];
        Layer layer;
        if (image_layer(pimg, w, i32w(w[8]), i32w(w[9]), (int64_t)(((int32_t)(w[17] * w[21])) >> 8), false, 0, 0, 1, 1,
                        screen_scale, layer)) {
            Entry e;
            e.order = order_of(w);
            e.has_layer = true;
            e.layer = layer;
            entries.push_back(std::move(e));
        }
    }
    for (const auto& fr : eff.fragments) {
        if (!fr.object.shown || !fr.object.has_draw) continue;
        const uint32_t* w = fr.object.draw.words;
        float screen_scale =
            fr.object.logical_size[0] == 0 ? 1.0f : (float)width / (float)fr.object.logical_size[0];
        int64_t posx = i32w(w[8]), posy = i32w(w[9]);
        int64_t alpha = (int64_t)(((int32_t)(w[17] * w[21])) >> 8);
        Layer layer;
        bool has = pimg ? image_layer(pimg, w, posx, posy, alpha, false, 0, 0, 1, 1, screen_scale, layer)
                        : solid_layer(w, posx, posy, alpha, screen_scale, layer);
        if (!has) continue;
        Entry e;
        e.order = order_of(w);
        e.has_layer = true;
        e.layer = layer;
        entries.push_back(std::move(e));
    }
}

void add_top_object(const SceneObject& obj, int width, const ImageFetch& fetch,
                    const Camera* cams, std::vector<Entry>& entries, std::vector<Entry>* projected,
                    const Ps2aVm::MaskTransition* mask = nullptr) {
    static const bool dbg = getenv("VG_DBG_RENDER") != nullptr;
    if (dbg) {
        std::fprintf(stderr, "[add_top] shown=%d draw=%d flags=%#x img=%s children=%zu order=%d fade=%u op=%u pos=(%d,%d)\n", (int)obj.shown,
                     (int)obj.has_draw, obj.flags, obj.image.c_str(), obj.children.size(),
                     (int)(int32_t)obj.draw.words[10], obj.draw.words[21], obj.draw.words[17],
                     (int)(int32_t)obj.draw.words[8], (int)(int32_t)obj.draw.words[9]);
        for (const auto& kv : obj.children)
            std::fprintf(stderr, "   ch[%d] shown=%d draw=%d flags=%#x mode=%u src=(%d,%d,%d,%d) pos=(%d,%d) layer=%d\n",
                         kv.first, (int)kv.second.shown, (int)kv.second.has_draw, kv.second.flags,
                         kv.second.has_draw ? kv.second.draw.words[0] : 0,
                         (int16_t)kv.second.draw.words[2], (int16_t)kv.second.draw.words[3],
                         (int16_t)kv.second.draw.words[4], (int16_t)kv.second.draw.words[5],
                         (int32_t)kv.second.draw.words[8], (int32_t)kv.second.draw.words[9],
                         (int32_t)kv.second.draw.words[10]);
    }
    if (!obj.shown || !obj.has_draw) return;
    const uint32_t* w0 = obj.draw.words;
    if (w0[0] == 2 || w0[0] == 3) {
        int cam_idx = (int)w0[0] - 2;
        if (projected && cam_idx >= 0 && cam_idx < 2) {
            Layer L;
            if (make_projected_layer(obj, cams[cam_idx], fetch, L, mask)) {
                Entry pe;
                pe.order = (obj.depth_bias + fbits(w0[13])) - cams[cam_idx].f(3);
                pe.has_layer = true;
                pe.layer = L;
                projected[cam_idx].push_back(std::move(pe));
            }
        }
        return;
    }
    const Image* img = obj_img(obj, fetch);
    float screen_scale = obj.logical_size[0] == 0 ? 1.0f : (float)width / (float)obj.logical_size[0];
    const uint32_t* w = obj.draw.words;
    Entry e;
    e.order = order_of(w);
    Layer layer;
    int64_t posx = i32w(w[8]), posy = i32w(w[9]);
    int64_t alpha = (int64_t)(((int32_t)(w[17] * w[21])) >> 8);
    bool has = false;
    if (img)
        has = image_layer(img, w, posx, posy, alpha, false, 0, 0, 1, 1, screen_scale, layer);
    else
        has = solid_layer(w, posx, posy, alpha, screen_scale, layer);
    if (has) {
        attach_mask(layer, mask);
        e.has_layer = true;
        e.layer = layer;
    }
    if (obj.flags & 0x80000000u) {
        for (const auto& kv : obj.children) {
            const SceneObject& ch = kv.second;
            if (!ch.shown || !ch.has_draw) continue;
            const uint32_t* cw = ch.draw.words;
            if (cw[0] != w[0] || order_of(cw) < 0) continue;
            float child_scale = (ch.flags & 1) ? screen_scale
                                               : (ch.logical_size[0] == 0 ? 1.0f
                                                                          : (float)width / (float)ch.logical_size[0]);
            const Image* cimg = obj_img(ch, fetch);
            Layer cl;
            if (!child_layer(obj, img, ch, cimg, child_scale, cl)) continue;
            if (ch.flags & 2) {
                e.children.emplace_back(order_of(cw), cl);
            } else {
                Entry ind;
                ind.order = order_of(cw);
                ind.has_layer = true;
                ind.layer = cl;
                entries.push_back(std::move(ind));
            }
        }
    }
    entries.push_back(std::move(e));
}

// ---------------- 文本排版与绘制（移植自 cmvs-rs render/message/output.rs append） ----------------
static bool sjis_lead(uint8_t b) { return glyph_mode() == 2 ? (b >= 0x81) : ((b >= 0x81 && b <= 0x9f) || (b >= 0xe0 && b <= 0xfc)); }

static bool sjis_no_break(uint32_t code) {
    return code == 0x8141 || code == 0x8142 || code == 0x8176 || code == 0x8178;
}

struct PlacedGlyph {
    uint32_t code;
    int x, y;
    int size;
};

struct RubyGroup {
    std::vector<uint32_t> base;
    std::vector<uint32_t> ruby;
    size_t end = 0;
};

// 解析 {base/ruby}：start 指向 '{' 之后，end 为 '}' 之后
static RubyGroup parse_ruby_group(const std::string& raw, size_t start) {
    RubyGroup g;
    size_t i = start;
    bool in_ruby = false;
    while (i < raw.size()) {
        uint8_t b = (uint8_t)raw[i];
        if (b == '/') { in_ruby = true; ++i; continue; }
        if (b == '}') { ++i; break; }
        if (sjis_lead(b)) {
            if (i + 1 >= raw.size()) { ++i; break; }
            uint32_t code = ((uint32_t)b << 8) | (uint8_t)raw[i + 1];
            (in_ruby ? g.ruby : g.base).push_back(code);
            i += 2;
        } else {
            ++i;
        }
    }
    g.end = i;
    return g;
}

// 预扫描：标记包含 ruby 组的行号（ruby_every_line=false 时用于行高偏移）
static void compute_ruby_lines(const std::string& raw, int start_x, int area_x, int limit, int size, int spx,
                               bool marks[32]) {
    for (int k = 0; k < 32; ++k) marks[k] = false;
    int x = start_x, line = 0;
    for (size_t i = 0; i < raw.size();) {
        uint8_t b = (uint8_t)raw[i];
        if (b == '\\') {
            uint8_t n = (i + 1 < raw.size()) ? (uint8_t)raw[i + 1] : 0;
            if (n == 'n') { x = area_x; if (line < 31) ++line; i += 2; }
            else if (n == 'c') { x = area_x; i += 2; }
            else if (n == 't') { i += 2; }
            else if (n == 'w') { i += 3; }
            else { i += 2; }
            continue;
        }
        if (b == '{') {
            if (x >= limit) { x = area_x; if (line < 31) ++line; }
            if (line < 32) marks[line] = true;
            RubyGroup g = parse_ruby_group(raw, i + 1);
            for (size_t k = 0; k < g.base.size(); ++k) x += size + spx;
            i = g.end;
            continue;
        }
        if (sjis_lead(b)) {
            if (i + 1 >= raw.size()) break;
            uint32_t code = ((uint32_t)b << 8) | (uint8_t)raw[i + 1];
            i += 2;
            if (x >= limit && !sjis_no_break(code)) { x = area_x; if (line < 31) ++line; }
            x += size + spx;
        } else {
            ++i;
            if (x >= limit) { x = area_x; if (line < 31) ++line; }
            x += (size >> 1) + spx;
        }
    }
}

static void layout_text(const std::string& raw, int start_x, int start_y, int area_x, int area_y, int limit,
                        int size, int spx, int spy, bool ruby, int ruby_size, int ruby_spacing, bool ruby_every_line,
                        std::vector<PlacedGlyph>& out) {
    bool marks[32] = {};
    if (ruby) compute_ruby_lines(raw, start_x, area_x, limit, size, spx, marks);
    int x = start_x, y = start_y, line = 0;
    auto marked = [&](int ln) { return ruby && (ruby_every_line || (ln >= 0 && ln < 32 && marks[ln])); };
    // 仅当首行确实有注音组时才预留注音高度（参考截图实测：无注音组时首行 y = cursor）
    if (ruby && marks[0]) y += ruby_size;
    auto new_line = [&]() {
        ++line;
        if (marked(line)) y += ruby_size;
        x = area_x;
        y += size + spy;
    };
    for (size_t i = 0; i < raw.size();) {
        uint8_t b = (uint8_t)raw[i];
        if (b == '\\') {
            uint8_t n = (i + 1 < raw.size()) ? (uint8_t)raw[i + 1] : 0;
            if (n == 'n') {
                new_line();
                i += 2;
            } else if (n == 'c') {
                // 清空已排字形并把笔位退回 area 原点
                out.clear();
                x = area_x;
                y = area_y;
                i += 2;
            } else if (n == 't') {
                i += 2;
            } else if (n == 'w') {
                i += (i + 2 < raw.size()) ? 3 : (raw.size() - i);
            } else {
                i += 2;
            }
            continue;
        }
        if (b == '{') {
            if (x >= limit) new_line();
            RubyGroup g = parse_ruby_group(raw, i + 1);
            int start = x;
            for (uint32_t code : g.base) {
                out.push_back({code, x, y, size});
                x += size + spx;
            }
            if (ruby && !g.ruby.empty() && ruby_size > 0) {
                int count = (int)g.ruby.size();
                long long width = (long long)(x - start) << 10;
                long long total = (long long)count * ruby_size << 10;
                long long rx, step;
                if (total <= width) {
                    long long gap = (width - total) / (count * 2);
                    step = (((long long)ruby_size << 9) + gap) * 2;
                    rx = ((long long)start << 10) + gap;
                } else {
                    rx = ((long long)start << 10) - ((total - width) >> 1);
                    step = (long long)ruby_size << 10;
                }
                step += ruby_spacing;
                for (uint32_t code : g.ruby) {
                    out.push_back({code, (int)(rx >> 10), y - ruby_size, ruby_size});
                    rx += step;
                }
            }
            i = g.end;
            continue;
        }
        if (sjis_lead(b)) {
            if (i + 1 >= raw.size()) break;
            uint32_t code = ((uint32_t)b << 8) | (uint8_t)raw[i + 1];
            i += 2;
            if (x >= limit && !sjis_no_break(code)) new_line();
            out.push_back({code, x, y, size});
            x += size + spx;
        } else {
            ++i;
            if (x >= limit) new_line();
            out.push_back({b, x, y, size});
            x += (size >> 1) + spx;
        }
    }
}

struct DrawGlyph {
    uint32_t code = 0;
    int x = 0, y = 0, size = 0;
    uint32_t color = 0xffffff, deco_color = 0xffffff;
    bool gradient = false;
    bool outline = false;
    uint32_t opacity = 255;
    uint32_t reveal_width = 0;
};

static void draw_glyphs(const std::vector<DrawGlyph>& glyphs, int pos_x, int pos_y, int width, int height, Frame& out,
                        const GlyphRaster& glyph, std::unordered_map<uint64_t, GlyphBitmap>& cache) {
    if (glyphs.empty()) return;
    auto fetch_glyph = [&](uint32_t code, int size) -> const GlyphBitmap& {
        uint64_t key = ((uint64_t)(uint32_t)size << 34) | ((uint64_t)(glyph_mode() & 3) << 32) | code;
        auto it = cache.find(key);
        if (it == cache.end()) {
            GlyphBitmap gb;
            if (!glyph(code, size, gb)) gb = GlyphBitmap();
            it = cache.emplace(key, std::move(gb)).first;
        }
        return it->second;
    };
    // 1) 描边（8 邻域膨胀，黑色；逐字显示时按 opacity 缩放并按 reveal_width 裁剪）
    for (const auto& pg : glyphs) {
        if (!pg.outline || pg.opacity == 0 || pg.reveal_width == 0) continue;
        const GlyphBitmap& gb = fetch_glyph(pg.code, pg.size);
        if (gb.width <= 0 || gb.height <= 0) continue;
        int dx = pos_x + pg.x - 2, dy = pos_y + pg.y - 2;
        int maxgx = std::min(gb.width, (int)pg.reveal_width);
        for (int gy = 0; gy < gb.height; ++gy) {
            for (int gx = 0; gx < maxgx; ++gx) {
                uint32_t a = gb.alpha[(size_t)gy * gb.width + gx];
                if (!a) continue;
                if (pg.opacity < 255) a = (a * pg.opacity + 127) / 255;
                if (!a) continue;
                for (int oy = -1; oy <= 1; ++oy) {
                    for (int ox = -1; ox <= 1; ++ox) {
                        if (!ox && !oy) continue;
                        int px = dx + gx + ox, py = dy + gy + oy;
                        if (px < 0 || px >= width || py < 0 || py >= height) continue;
                        uint8_t* dst = &out.rgba[((size_t)py * width + px) * 4];
                        int inv = 255 - (int)a;
                        dst[0] = (uint8_t)((dst[0] * inv) / 255);
                        dst[1] = (uint8_t)((dst[1] * inv) / 255);
                        dst[2] = (uint8_t)((dst[2] * inv) / 255);
                    }
                }
            }
        }
    }
    // 2) 字形填充（gradient 为竖向渐变：顶部 color → 底部 deco_color）
    for (const auto& pg : glyphs) {
        if (pg.opacity == 0 || pg.reveal_width == 0) continue;
        const GlyphBitmap& gb = fetch_glyph(pg.code, pg.size);
        if (gb.width <= 0 || gb.height <= 0) continue;
        uint8_t tr = (uint8_t)((pg.color >> 16) & 0xff), tg = (uint8_t)((pg.color >> 8) & 0xff),
                tb = (uint8_t)(pg.color & 0xff);
        uint8_t br = (uint8_t)((pg.deco_color >> 16) & 0xff), bg = (uint8_t)((pg.deco_color >> 8) & 0xff),
                bb = (uint8_t)(pg.deco_color & 0xff);
        int dx = pos_x + pg.x - 2, dy = pos_y + pg.y - 2;
        int maxgx = std::min(gb.width, (int)pg.reveal_width);
        for (int gy = 0; gy < gb.height; ++gy) {
            int py = dy + gy;
            if (py < 0 || py >= height) continue;
            uint8_t cr = tr, cg = tg, cb = tb;
            if (pg.gradient && gb.height > 1) {
                int t = gy * 256 / (gb.height - 1);
                cr = (uint8_t)((tr * (256 - t) + br * t) / 256);
                cg = (uint8_t)((tg * (256 - t) + bg * t) / 256);
                cb = (uint8_t)((tb * (256 - t) + bb * t) / 256);
            }
            const uint8_t* arow = &gb.alpha[(size_t)gy * gb.width];
            for (int gx = 0; gx < maxgx; ++gx) {
                int px = dx + gx;
                if (px < 0 || px >= width) continue;
                uint32_t a = arow[gx];
                if (!a) continue;
                if (pg.opacity < 255) {
                    a = (a * pg.opacity + 127) / 255;
                    if (!a) continue;
                }
                uint8_t* dst = &out.rgba[((size_t)py * width + px) * 4];
                dst[0] = (uint8_t)((cr * a + dst[0] * (255 - a) + 127) / 255);
                dst[1] = (uint8_t)((cg * a + dst[1] * (255 - a) + 127) / 255);
                dst[2] = (uint8_t)((cb * a + dst[2] * (255 - a) + 127) / 255);
            }
        }
    }
}

void draw_text_object(const TextObject& t, int width, int height, Frame& out, const GlyphRaster& glyph) {
    if (!glyph || !t.exists || !t.visible) return;
    set_glyph_mode((int)t.cn);
    if (t.raw.empty() && t.runs.empty() && t.glyphs.empty()) return;
    int size = t.glyph_size > 0 ? t.glyph_size : 27;
    int spx = std::max(0, t.spacing[0]);
    int spy = std::max(0, t.spacing[1]);
    int area_x = t.area[0], area_w = t.area[2];
    if (area_w < size * 4) area_w = std::max(size * 4, 1280 - area_x * 2);
    int limit = area_x + area_w - spx - size;
    uint32_t color = t.color & 0xffffffu;
    uint32_t deco_color = t.decoration_color & 0xffffffu;
    bool outline = t.outline_mode != 0;
    bool grad = t.decoration >= 1 && t.decoration <= 3;
    // 字形位图跨帧缓存：GDI 光栅化每帧重复调用非常慢（对白场景曾占 ~20ms/帧，导致音频欠载断音）
    static std::unordered_map<uint64_t, GlyphBitmap> cache;
    if (cache.size() > 8192) cache.clear();
    auto add_placed = [&](std::vector<DrawGlyph>& draw, const std::vector<PlacedGlyph>& placed) {
        draw.reserve(placed.size());
        for (const auto& pg : placed) {
            DrawGlyph dg;
            dg.code = pg.code; dg.x = pg.x; dg.y = pg.y; dg.size = pg.size;
            dg.color = color; dg.deco_color = deco_color; dg.gradient = grad; dg.outline = outline;
            dg.opacity = 255; dg.reveal_width = (uint32_t)pg.size + 4;
            draw.push_back(dg);
        }
    };
    std::vector<DrawGlyph> draw;
    static const bool legacy_text = std::getenv("VG_TEXT_LEGACY") != nullptr;  // 调试：忽略字形记录，走旧排版
    // 窗口文本（0x152 追加）：从 cursor 开始，按 area 宽度换行
    if (!t.raw.empty()) {
        draw.clear();
        if (!t.glyphs.empty() && !legacy_text) {
            // 0x152 记录的字形（含逐字显示状态）：未到时间的隐藏，淡入按 opacity，擦除按 reveal_width 裁剪
            draw.reserve(t.glyphs.size());
            for (const auto& g : t.glyphs) {
                if (!g.shown || g.opacity == 0 || g.reveal_width == 0) continue;
                DrawGlyph dg;
                dg.code = g.code; dg.x = g.x; dg.y = g.y; dg.size = g.size;
                dg.color = g.color & 0xffffffu;
                dg.deco_color = g.decoration_color & 0xffffffu;
                dg.gradient = g.gradient != 0;
                dg.outline = g.outline_mode != 0;
                dg.opacity = g.opacity;
                dg.reveal_width = g.reveal_width;
                draw.push_back(dg);
            }
            draw_glyphs(draw, t.position[0], t.position[1], width, height, out, glyph, cache);
        } else {
            // 回退：没有字形记录（如读档恢复的文本）时按当前属性整段排版并全部显示
            std::vector<PlacedGlyph> placed;
            layout_text(t.raw, t.cursor[0], t.cursor[1], t.area[0], t.area[1], limit, size, spx, spy, t.ruby,
                        t.ruby_size, t.ruby_spacing, t.ruby_every_line, placed);
            add_placed(draw, placed);
            draw_glyphs(draw, t.position[0], t.position[1], width, height, out, glyph, cache);
        }
    }
    // 直接文本（0x10b）：每段自带笔位起点（选择支按钮标签等），不使用 ruby
    for (const auto& run : t.runs) {
        if (run.raw.empty()) continue;
        int rlimit = std::max(run.x + size, width - spx - size);
        std::vector<PlacedGlyph> placed;
        layout_text(run.raw, run.x, run.y, run.x, run.y, rlimit, size, spx, spy, false, 0, 0, false, placed);
        draw.clear();
        add_placed(draw, placed);
        draw_glyphs(draw, t.position[0], t.position[1], width, height, out, glyph, cache);
    }
}

}  // namespace

void render_vm_frame(const Ps2aVm& vm, int width, int height, Frame& out, const ImageFetch& fetch,
                     const GlyphRaster& glyph) {
    using clk = std::chrono::steady_clock;
    const bool prof = std::getenv("VG_PROF_RENDER") != nullptr;
    auto t0 = clk::now();
    out.width = width;
    out.height = height;
    if (width <= 0 || height <= 0) {
        out.rgba.clear();
        return;
    }
    {
        // R9 性能：单趟写满不透明黑（原实现 assign(0) 清零 + 再写 0xFF000000 两趟 3.7MB）。
        size_t n = (size_t)width * (size_t)height;
        out.rgba.resize(n * 4);
        uint32_t* p32 = reinterpret_cast<uint32_t*>(out.rgba.data());
        for (size_t i = 0; i < n; ++i) p32[i] = 0xFF000000u;  // R=G=B=0, A=255（小端）
    }
    // CVNS（PSS0 时代）：场景由独立的图像缓冲/精灵子系统绘制（800×600 原生，缩放到输出分辨率）
    if (vm.cvns.used) {
        const int kW = 800, kH = 600;
        // R9 性能：线程局部复用 800x600 画布缓冲（避免每帧 ~1.9MB 重新分配），且本分支不再做无用的
        // 全屏黑底初始化（下方按目标区域写满；黑边仅在需要时填不透明黑）。
        static thread_local std::vector<uint8_t> src;
        cvns_render_scene(vm.cvns, kW, kH, src);
        if ((int)src.size() >= kW * kH * 4) {
            cvns_render_messages(vm.cvns, kW, kH, src);
            // 全屏电影（CVNS 0x4c0 / CMVS 0xc0）：拉伸铺满 800×600 画布
            if (vm.full_movie.active && vm.full_movie.w > 0 && vm.full_movie.h > 0 &&
                vm.full_movie.rgba.size() >= (size_t)vm.full_movie.w * vm.full_movie.h * 4) {
                const uint8_t* mp = vm.full_movie.rgba.data();
                int mw = vm.full_movie.w, mh = vm.full_movie.h;
                for (int y = 0; y < kH; ++y) {
                    int sy = (int)((long long)y * mh / kH);
                    for (int x = 0; x < kW; ++x) {
                        int sx = (int)((long long)x * mw / kW);
                        const uint8_t* p = &mp[((size_t)sy * mw + sx) * 4];
                        uint8_t* d = &src[((size_t)y * kW + x) * 4];
                        d[0] = p[0]; d[1] = p[1]; d[2] = p[2];
                    }
                }
            }
            // CVNS 消息文本（窗口 0..7 同步在 vm.texts[0..7]）：复用 CMVS 文本光栅
            if (glyph) {
                Frame tf;
                tf.width = kW;
                tf.height = kH;
                tf.rgba.swap(src);
                for (int wi = 0; wi < 8; ++wi)
                    if (vm.texts[wi].exists && vm.texts[wi].visible) draw_text_object(vm.texts[wi], kW, kH, tf, glyph);
                src.swap(tf.rgba);
            }
            // 等比缩放（保持 4:3 原生比例），不足部分留黑边居中
            int dw = width, dh = height;
            if ((long long)width * kH > (long long)height * kW) {
                dh = height;
                dw = (int)((long long)height * kW / kH);
            } else {
                dw = width;
                dh = (int)((long long)width * kH / kW);
            }
            if (dw > width) dw = width;
            if (dh > height) dh = height;
            if (dw < 1) dw = 1;
            if (dh < 1) dh = 1;
            int offx = (width - dw) / 2, offy = (height - dh) / 2;
            // 最近邻 x 映射预计算（每帧 O(dw) 除法 -> 每像素查表）
            static thread_local std::vector<int> xmap;
            xmap.resize((size_t)dw);
            for (int x = 0; x < dw; ++x) xmap[(size_t)x] = (int)((long long)x * kW / dw);
            // 黑边一次性填不透明黑（先前全屏已清；只补 letterbox 区域）
            if (offy > 0) {
                std::vector<uint8_t> row((size_t)width * 4, 0);
                uint32_t* r32 = reinterpret_cast<uint32_t*>(row.data());
                for (int x = 0; x < width; ++x) r32[x] = 0xFF000000u;
                for (int y = 0; y < offy; ++y) std::memcpy(&out.rgba[(size_t)y * width * 4], row.data(), row.size());
                for (int y = offy + dh; y < height; ++y) std::memcpy(&out.rgba[(size_t)y * width * 4], row.data(), row.size());
            }
            for (int y = 0; y < dh; ++y) {
                int sy = (int)((long long)y * kH / dh);
                const uint8_t* srow = &src[(size_t)sy * kW * 4];
                uint8_t* d = &out.rgba[(size_t)(offy + y) * width * 4];
                if (offx > 0) {
                    for (int x = 0; x < offx; ++x) { d[x * 4 + 3] = 255; }
                    for (int x = offx + dw; x < width; ++x) { d[x * 4 + 3] = 255; }
                }
                d += (size_t)offx * 4;
                for (int x = 0; x < dw; ++x, d += 4) {
                    const uint8_t* p = srow + (size_t)xmap[(size_t)x] * 4;
                    d[0] = p[0]; d[1] = p[1]; d[2] = p[2]; d[3] = 255;
                }
            }
        }
        return;
    }
    // 全屏渐变完全不透明（如黑屏加载/转场）：直接输出渐变颜色，跳过场景构建与绘制
    if (vm.fade.exists && vm.fade.opacity >= 255) {
        static const bool dbg_fade = getenv("VG_TRACE_FLAGS") != nullptr;
        if (dbg_fade)
            std::fprintf(stderr, "[render fast-fade] frame=%d color=%#x frags=%d/%d/%d/%d\n", g_vg_frame, vm.fade.color,
                         (int)vm.fragment_effects[0].exists, (int)vm.fragment_effects[1].exists,
                         (int)vm.fragment_effects[2].exists, (int)vm.fragment_effects[3].exists);
        uint32_t col = vm.fade.color;
        uint32_t px = 0xFF000000u | ((col & 0xff) << 16) | (col & 0xff00u) | ((col >> 16) & 0xffu);
        uint32_t* p32 = reinterpret_cast<uint32_t*>(out.rgba.data());
        size_t n = (size_t)width * (size_t)height;
        for (size_t i = 0; i < n; ++i) p32[i] = px;
        return;
    }

    std::vector<Entry> entries;
    entries.reserve(32);
    std::vector<Entry> projected[2];
    for (const auto& kv : vm.objects) {
        const Ps2aVm::MaskTransition* mk = nullptr;
        for (const auto& m : vm.masks)
            if (m.exists && m.slot == kv.first) { mk = &m; break; }
        if (mk && getenv("VG_TRACE_MASK"))
            std::fprintf(stderr, "[render mask] frame=%d slot=%d shown=%d has_draw=%d put=%d elapsed=%u dur=%u mask=%dx%d\n",
                         (int)g_vg_frame, kv.first, (int)kv.second.shown, (int)kv.second.has_draw, (int)mk->put,
                         mk->elapsed, mk->duration, mk->mask.width, mk->mask.height);
        // 定时图像替换过渡：先画旧对象（淡出）与公共区（不透明重叠区），再画新对象（淡入）
        auto cit = vm.image_changes.find(kv.first);
        if (cit != vm.image_changes.end() && cit->second.active) {
            add_top_object(cit->second.previous, width, fetch, vm.cameras, entries, projected, nullptr);
            if (cit->second.has_common)
                add_top_object(cit->second.common, width, fetch, vm.cameras, entries, projected, nullptr);
        }
        add_top_object(kv.second, width, fetch, vm.cameras, entries, projected, mk);
    }
    for (int s = 0; s < 8; ++s) {
        const MessageWindow& win = vm.windows[s];
        if (!win.exists || !win.visible || win.hidden) continue;
        add_top_object(win.object, width, fetch, vm.cameras, entries, nullptr);
    }
    // 图像碎片效果（0x2a8）：池对象与碎片单独收集，最后绘制（始终盖在场景对象/窗口之上，
    // 与原版转场中碎片覆盖全屏的表现一致；否则会被 order 更小的新场景图盖住而看不见）
    std::vector<Entry> frag_entries;
    for (int s = 0; s < 4; ++s) add_fragment_entries(vm.fragment_effects[s], width, fetch, frag_entries);
    // 世界广告牌粒子（0x2a2）：经 3D 设备视图投影，按与视点距离从远到近绘制
    std::vector<Entry> world;
    for (int s = 0; s < 4; ++s) {
        const Ps2aVm::FallingEffect& eff = vm.falling_effects[s];
        if (!eff.exists || eff.image.empty() || !fetch) continue;
        const Image* img = fetch(eff.image);
        if (!img || img->width <= 0 || img->height <= 0 || img->bgra.empty()) continue;
        DeviceViewProjection vp;
        if (!device_view_projection(vm.view_words, width, height, vp)) continue;
        for (const auto& p : eff.particles) {
            if (p.opacity == 0) continue;
            float pos[3] = {fbits(p.words[1]), fbits(p.words[2]), fbits(p.words[3])};
            float quad[4];
            if (!device_view_billboard(vp, pos, 0.1f, 0.1f, quad)) continue;
            float dy = pos[1] - vp.eye[1], dx = pos[0] - vp.eye[0], dz = pos[2] - vp.eye[2];
            float dist = std::sqrt(dy * dy + dx * dx + dz * dz);
            Entry e;
            e.order = dist;
            e.has_layer = true;
            Layer L;
            L.kind = Layer::KProjected;
            L.img = img;
            L.sx = 0;
            L.sy = 0;
            L.w = img->width;
            L.h = img->height;
            L.quad[0] = quad[0];
            L.quad[1] = quad[1];
            L.quad[2] = quad[2];
            L.quad[3] = quad[3];
            L.alpha = std::min<uint32_t>(p.opacity, 255);
            L.blend = Blend::Alpha;
            L.wrap = true;
            e.layer = L;
            world.push_back(std::move(e));
        }
    }
    std::stable_sort(world.begin(), world.end(),
                     [](const Entry& a, const Entry& b) { return a.order > b.order; });
    auto t1 = clk::now();
    // 3D 投影层按深度从远到近绘制（order 越大越远，先画），否则立绘会被后画的背景盖住
    for (int ci = 0; ci < 2; ++ci) {
        std::stable_sort(projected[ci].begin(), projected[ci].end(),
                         [](const Entry& a, const Entry& b) { return a.order > b.order; });
        for (auto& pe : projected[ci])
            if (pe.has_layer) draw_layer(out.rgba.data(), width, height, pe.layer);
    }
    for (auto& we : world)
        if (we.has_layer) draw_layer(out.rgba.data(), width, height, we.layer);
    auto t2 = clk::now();
    std::stable_sort(entries.begin(), entries.end(),
                     [](const Entry& a, const Entry& b) { return a.order > b.order; });
    for (auto& e : entries) {
        if (e.has_layer) draw_layer(out.rgba.data(), width, height, e.layer);
        std::stable_sort(e.children.begin(), e.children.end(),
                         [](const std::pair<float, Layer>& a, const std::pair<float, Layer>& b) {
                             return a.first > b.first;
                         });
        for (auto& c : e.children) draw_layer(out.rgba.data(), width, height, c.second);
    }
    if (!frag_entries.empty()) {
        std::stable_sort(frag_entries.begin(), frag_entries.end(),
                         [](const Entry& a, const Entry& b) { return a.order > b.order; });
        for (auto& fe : frag_entries)
            if (fe.has_layer) draw_layer(out.rgba.data(), width, height, fe.layer);
    }
    auto t3 = clk::now();
    if (glyph)
        for (int i = 0; i < 12; ++i) draw_text_object(vm.texts[i], width, height, out, glyph);
    // 全屏视频（0xc0）：铺满屏幕（RGBA）
    if (vm.full_movie.active && !vm.full_movie.rgba.empty() && vm.full_movie.w > 0 && vm.full_movie.h > 0) {
        const int sw = vm.full_movie.w, sh = vm.full_movie.h;
        const uint8_t* src = vm.full_movie.rgba.data();
        uint8_t* dst = out.rgba.data();
        if (sw == width && sh == height && !vm.full_movie.index.alpha) {
            // 1:1 不透明视频帧（如 op.cmv 1280x720）：直接整帧拷贝
            std::memcpy(dst, src, (size_t)width * (size_t)height * 4);
        } else if (sw * 2 == width && sh * 2 == height && !vm.full_movie.index.alpha) {
            // 2 倍整数放大（640x360→1280x720）：最近邻快速复制
            for (int y = 0; y < sh; ++y) {
                const uint8_t* sr = src + (size_t)y * sw * 4;
                uint8_t* dr0 = dst + (size_t)(y * 2) * width * 4;
                uint8_t* dr1 = dr0 + (size_t)width * 4;
                for (int x = 0; x < sw; ++x) {
                    uint32_t px;
                    std::memcpy(&px, sr + (size_t)x * 4, 4);
                    std::memcpy(dr0 + (size_t)(x * 2) * 4, &px, 4);
                    std::memcpy(dr0 + (size_t)(x * 2 + 1) * 4, &px, 4);
                    std::memcpy(dr1 + (size_t)(x * 2) * 4, &px, 4);
                    std::memcpy(dr1 + (size_t)(x * 2 + 1) * 4, &px, 4);
                }
            }
        } else
        for (int y = 0; y < height; ++y) {
            float fy = ((float)y + 0.5f) * (float)sh / (float)height - 0.5f;
            int y0 = (int)std::floor(fy);
            float wy = fy - (float)y0;
            int y1 = std::max(0, std::min(sh - 1, y0 + 1));
            y0 = std::max(0, std::min(sh - 1, y0));
            for (int x = 0; x < width; ++x) {
                float fx = ((float)x + 0.5f) * (float)sw / (float)width - 0.5f;
                int x0 = (int)std::floor(fx);
                float wx = fx - (float)x0;
                int x1 = std::max(0, std::min(sw - 1, x0 + 1));
                x0 = std::max(0, std::min(sw - 1, x0));
                const uint8_t* p00 = src + ((size_t)y0 * sw + x0) * 4;
                const uint8_t* p10 = src + ((size_t)y0 * sw + x1) * 4;
                const uint8_t* p01 = src + ((size_t)y1 * sw + x0) * 4;
                const uint8_t* p11 = src + ((size_t)y1 * sw + x1) * 4;
                uint8_t* d = dst + ((size_t)y * width + x) * 4;
                for (int c = 0; c < 3; ++c) {
                    float v = (p00[c] * (1 - wx) + p10[c] * wx) * (1 - wy) + (p01[c] * (1 - wx) + p11[c] * wx) * wy;
                    d[c] = (uint8_t)std::max(0.0f, std::min(255.0f, v + 0.5f));
                }
            }
        }
    }
    // 条带擦除（0x22f）：纯色矩形条带 / 完成后的全屏遮挡
    if (vm.strip.exists || vm.strip.cover) {
        auto fill_rect = [&](int x, int y, int w, int h, uint32_t color) {
            int x0 = std::max(0, x), y0 = std::max(0, y);
            int x1 = std::min(width, x + w), y1 = std::min(height, y + h);
            if (x0 >= x1 || y0 >= y1) return;
            uint8_t r = (uint8_t)((color >> 16) & 0xff), g = (uint8_t)((color >> 8) & 0xff), b = (uint8_t)(color & 0xff);
            for (int yy = y0; yy < y1; ++yy) {
                uint8_t* d = out.rgba.data() + ((size_t)yy * width + x0) * 4;
                for (int xx = x0; xx < x1; ++xx, d += 4) { d[0] = r; d[1] = g; d[2] = b; d[3] = 255; }
            }
        };
        if (vm.strip.exists) {
            for (const auto& st : vm.strip.strips)
                fill_rect((int)st.pos[0], (int)st.pos[1], (int)st.sz[0], (int)st.sz[1], vm.strip.color);
        } else if (vm.strip.cover) {
            fill_rect(0, 0, width, height, vm.strip.color);
        }
    }
    // 全屏渐变遮罩（0x220 create fade）：盖在最上层
    if (vm.fade.exists && vm.fade.opacity > 0) {
        uint32_t col = vm.fade.color;
        uint32_t cr = (col >> 16) & 0xff, cg = (col >> 8) & 0xff, cb = col & 0xff;
        uint32_t a = (uint32_t)std::min(255, vm.fade.opacity);
        uint32_t ia = 255 - a;
        uint8_t* p = out.rgba.data();
        size_t n = (size_t)width * (size_t)height;
        for (size_t i = 0; i < n; ++i, p += 4) {
            p[0] = (uint8_t)((cr * a + p[0] * ia + 127) / 255);
            p[1] = (uint8_t)((cg * a + p[1] * ia + 127) / 255);
            p[2] = (uint8_t)((cb * a + p[2] * ia + 127) / 255);
        }
    }
    auto t4 = clk::now();
    if (prof) {
        auto ms = [](auto a, auto b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
        std::fprintf(stderr, "[render] build=%.2f proj=%.2f entries=%zu draw=%.2f text=%.2f total=%.2f\n",
                     ms(t0, t1), ms(t1, t2), entries.size(), ms(t2, t3), ms(t3, t4), ms(t0, t4));
    }
}

}  // namespace vgemu
