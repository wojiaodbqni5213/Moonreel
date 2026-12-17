// VGEmu core — WebP 解码（libwebp 解码子集；KiriKiri 游戏常把 WebP 存成 .jpg/.png 扩展名）
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "vgemu/pb3.h"

namespace vgemu {

bool webp_decode(const uint8_t* data, size_t size, Image& out, std::string* err = nullptr);
bool is_webp(const uint8_t* data, size_t size);

}  // namespace vgemu
