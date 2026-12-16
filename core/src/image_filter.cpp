#include "vgemu/image_filter.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace vgemu {

bool image_filter_supported(uint32_t mode) {
    return mode == 1 || mode == 2 || mode == 17 || mode == 256 || mode == 512;
}

namespace {

struct C4 {
    uint32_t c[4] = {0, 0, 0, 0};
};

// 横向行滤镜（cmvs-rs filter_rows 的标量等价实现）。
// 所有累加/乘法按 uint32 回绕（对应原版 32 位 wrapping 算术），除法为无符号整除。
std::vector<uint8_t> filter_rows(const Image& image, bool triangular, uint32_t extra) {
    const int64_t radius = std::max<int64_t>((int64_t)(extra & 0xffffu), 1);
    const int64_t step = std::max<int64_t>((int64_t)(extra >> 16), 1);
    const size_t width = (size_t)std::max(image.width, 0);
    const size_t height = (size_t)std::max(image.height, 0);
    std::vector<uint8_t> out(image.bgra.size(), 0);
    if (width == 0 || height == 0 || image.bgra.size() < width * height * 4) return out;

    std::vector<C4> plain(width);
    std::vector<C4> indexed(triangular ? width : 0);

    // sums[first..=last]（步长 step）的前缀和差
    auto range = [&](const std::vector<C4>& sums, int64_t first, int64_t last) -> C4 {
        C4 s = sums[(size_t)last];
        if (first >= step) {
            const C4& b = sums[(size_t)(first - step)];
            for (int c = 0; c < 4; ++c) s.c[c] = (uint32_t)(s.c[c] - b.c[c]);
        }
        return s;
    };
    // 偏移 first..=last（步长 step）上的三角权重和
    auto weights = [&](int64_t first, int64_t last) -> uint32_t {
        int64_t count = (last - first) / step + 1;
        int64_t distance = (last < 0) ? (-(first + last) * count) / 2 : ((first + last) * count) / 2;
        return (uint32_t)(count * (radius + 1) - distance);
    };
    struct Samples {
        int64_t first = 0;
        bool has_left = false;
        int64_t left = 0;
        int64_t last = 0;
    };
    // 像素 x 的采样范围：从 -radius 开始按 step 取，直到 radius（含边界裁剪），全部落在 [0, width)
    auto samples = [&](int64_t x, Samples& s) -> bool {
        int64_t skipped = ((std::max<int64_t>(radius - x, 0)) + step - 1) / step;
        int64_t first = x - radius + skipped * step;
        int64_t hi = std::min<int64_t>(x + radius, (int64_t)width - 1);
        int64_t diff = hi - first;
        int64_t q = diff >= 0 ? diff / step : -(((-diff) + step - 1) / step);  // div_euclid
        int64_t last = first + q * step;
        if (last < first) return false;
        s.first = first;
        s.has_left = first < x;
        s.left = s.has_left ? first + (x - 1 - first) / step * step : 0;
        s.last = last;
        return true;
    };
    auto weight_of = [&](int64_t x, const Samples& s) -> uint32_t {
        if (!triangular) return (uint32_t)((s.last - s.first) / step + 1);
        int64_t right = s.has_left ? s.left + step : s.first;
        uint32_t w = s.has_left ? weights(s.first - x, s.left - x) : 0u;
        if (right <= s.last) w = (uint32_t)(w + weights(right - x, s.last - x));
        return w;
    };
    auto eval_pixel = [&](int64_t x, const std::vector<C4>& pl, const std::vector<C4>& ix, const Samples& s,
                          uint32_t w, uint8_t* dst) -> bool {
        if (w == 0) return false;
        uint32_t sums[4] = {0, 0, 0, 0};
        if (triangular) {
            // x 左侧权重 radius+1-x+j，右侧权重 radius+1+x-j
            if (s.has_left) {
                C4 v = range(pl, s.first, s.left);
                C4 jv = range(ix, s.first, s.left);
                uint32_t factor = (uint32_t)(radius + 1 - x);
                for (int c = 0; c < 4; ++c) sums[c] = (uint32_t)(factor * v.c[c] + jv.c[c]);
            }
            int64_t right = s.has_left ? s.left + step : s.first;
            if (right <= s.last) {
                C4 v = range(pl, right, s.last);
                C4 jv = range(ix, right, s.last);
                uint32_t factor = (uint32_t)(radius + 1 + x);
                for (int c = 0; c < 4; ++c) sums[c] = (uint32_t)(sums[c] + factor * v.c[c] - jv.c[c]);
            }
        } else {
            C4 v = range(pl, s.first, s.last);
            for (int c = 0; c < 4; ++c) sums[c] = v.c[c];
        }
        for (int c = 0; c < 4; ++c) dst[c] = (uint8_t)(sums[c] / w);
        return true;
    };

    const size_t step_z = (size_t)step;
    for (size_t y = 0; y < height; ++y) {
        const uint8_t* src = &image.bgra[y * width * 4];
        uint8_t* dst = &out[y * width * 4];
        // 前缀和（plain = sum v，indexed = sum j*v），按步长 step 分链
        if (triangular) {
            if (step == 1) {
                uint32_t a[4] = {0, 0, 0, 0}, b[4] = {0, 0, 0, 0};
                for (size_t j = 0; j < width; ++j) {
                    uint32_t ju = (uint32_t)j;
                    for (int c = 0; c < 4; ++c) {
                        uint32_t v = src[j * 4 + (size_t)c];
                        a[c] = (uint32_t)(a[c] + v);
                        b[c] = (uint32_t)(b[c] + v * ju);
                        plain[j].c[c] = a[c];
                        indexed[j].c[c] = b[c];
                    }
                }
            } else {
                size_t first = std::min(step_z, width);
                for (size_t j = 0; j < first; ++j) {
                    uint32_t ju = (uint32_t)j;
                    for (int c = 0; c < 4; ++c) {
                        uint32_t v = src[j * 4 + (size_t)c];
                        plain[j].c[c] = v;
                        indexed[j].c[c] = (uint32_t)(v * ju);
                    }
                }
                for (size_t j = first; j < width; ++j) {
                    uint32_t ju = (uint32_t)j;
                    for (int c = 0; c < 4; ++c) {
                        uint32_t v = src[j * 4 + (size_t)c];
                        plain[j].c[c] = (uint32_t)(plain[j - step_z].c[c] + v);
                        indexed[j].c[c] = (uint32_t)(indexed[j - step_z].c[c] + v * ju);
                    }
                }
            }
        } else if (step == 1) {
            uint32_t a[4] = {0, 0, 0, 0};
            for (size_t j = 0; j < width; ++j) {
                for (int c = 0; c < 4; ++c) {
                    a[c] = (uint32_t)(a[c] + src[j * 4 + (size_t)c]);
                    plain[j].c[c] = a[c];
                }
            }
        } else {
            size_t first = std::min(step_z, width);
            for (size_t j = 0; j < first; ++j) {
                for (int c = 0; c < 4; ++c) plain[j].c[c] = src[j * 4 + (size_t)c];
            }
            for (size_t j = first; j < width; ++j) {
                for (int c = 0; c < 4; ++c)
                    plain[j].c[c] = (uint32_t)(plain[j - step_z].c[c] + src[j * 4 + (size_t)c]);
            }
        }
        for (size_t x = 0; x < width; ++x) {
            Samples s;
            if (!samples((int64_t)x, s)) continue;
            uint32_t w = weight_of((int64_t)x, s);
            eval_pixel((int64_t)x, plain, indexed, s, w, dst + x * 4);
        }
    }
    return out;
}

// 颜色滤镜（mode 1/2/17）：输入/输出 BGRA，alpha 保持不变。
void filter_color(Image& img, uint32_t mode, uint32_t color) {
    const uint32_t bf = color & 0xffu;
    const uint32_t gf = (color >> 8) & 0xffu;
    const uint32_t rf = (color >> 16) & 0xffu;
    const size_t n = (size_t)std::max(img.width, 0) * (size_t)std::max(img.height, 0);
    uint8_t* p = img.bgra.data();
    for (size_t i = 0; i < n; ++i, p += 4) {
        const uint32_t pb = p[0], pg = p[1], pr = p[2];
        if (mode == 1) {
            const uint32_t gray = (pr + pg + pb) / 3 + 1;
            p[2] = (uint8_t)((gray * rf) >> 8);
            p[1] = (uint8_t)((gray * gf) >> 8);
            p[0] = (uint8_t)((gray * bf) >> 8);
        } else if (mode == 17) {
            const uint32_t gray = (76 * pr + 150 * pg + 29 * pb) >> 8;
            p[2] = (uint8_t)((gray * rf) >> 8);
            p[1] = (uint8_t)((gray * gf) >> 8);
            p[0] = (uint8_t)((gray * bf) >> 8);
        } else {  // mode 2
            p[2] = (uint8_t)std::min<uint32_t>(255, (pr * rf) >> 7);
            p[1] = (uint8_t)std::min<uint32_t>(255, (pg * gf) >> 7);
            p[0] = (uint8_t)std::min<uint32_t>(255, (pb * bf) >> 7);
        }
    }
}

const char kKeySep = '\x1f';

}  // namespace

bool apply_image_filter(Image& img, uint32_t mode, uint32_t color, uint32_t extra) {
    if (img.width <= 0 || img.height <= 0 || img.bgra.empty()) return false;
    if (mode == 256 || mode == 512) {
        std::vector<uint8_t> px = filter_rows(img, mode == 256, extra);
        img.bgra.swap(px);
        return true;
    }
    if (mode == 1 || mode == 2 || mode == 17) {
        filter_color(img, mode, color);
        return true;
    }
    return false;
}

std::string encode_filtered_image_key(const std::string& name, uint32_t mode, uint32_t color, uint32_t extra) {
    std::string key = name;
    key.push_back(kKeySep);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%u:%u:%u", mode, color, extra);
    key += buf;
    return key;
}

bool decode_filtered_image_key(const std::string& key, std::string& name, uint32_t& mode, uint32_t& color,
                               uint32_t& extra) {
    const size_t pos = key.rfind(kKeySep);
    if (pos == std::string::npos || pos == 0) return false;
    unsigned m = 0, c = 0, e = 0;
    const char* s = key.c_str() + pos + 1;
    char* end = nullptr;
    m = (unsigned)std::strtoul(s, &end, 10);
    if (!end || *end != ':') return false;
    c = (unsigned)std::strtoul(end + 1, &end, 10);
    if (!end || *end != ':') return false;
    e = (unsigned)std::strtoul(end + 1, &end, 10);
    if (!end || *end != '\0') return false;
    name = key.substr(0, pos);
    mode = m;
    color = c;
    extra = e;
    return true;
}

}  // namespace vgemu
