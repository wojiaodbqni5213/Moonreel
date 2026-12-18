// VGEmu core — JPEG 解码（KiriKiri / Tyrano 图片资源用）
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "vgemu/pb3.h"

namespace vgemu {

// 解码 JPEG（8bit、SOF0/SOF1 基线 + SOF2 渐进式含逐次逼近细化、1/3 分量）到 BGRA（Image::bgra）
bool jpeg_decode(const uint8_t* data, size_t size, Image& out, std::string* err = nullptr);

}  // namespace vgemu
