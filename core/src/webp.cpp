// VGEmu core — WebP 解码封装（libwebp 的 WebPDecodeBGRA）
#include "vgemu/webp.h"

#include <cstring>

extern "C" {
#include "webp/decode.h"
}

namespace vgemu {

bool is_webp(const uint8_t* data, size_t size) {
    return size >= 12 && std::memcmp(data, "RIFF", 4) == 0 && std::memcmp(data + 8, "WEBP", 4) == 0;
}

bool webp_decode(const uint8_t* data, size_t size, Image& out, std::string* err) {
    if (!is_webp(data, size)) {
        if (err) *err = "not WebP";
        return false;
    }
    int w = 0, h = 0;
    uint8_t* rgba = WebPDecodeBGRA(data, size, &w, &h);
    if (!rgba) {
        if (err) *err = "WebP decode failed";
        return false;
    }
    out.width = w;
    out.height = h;
    out.has_alpha = true;
    out.bgra.assign(rgba, rgba + (size_t)w * h * 4);
    WebPFree(rgba);
    return true;
}

}  // namespace vgemu
