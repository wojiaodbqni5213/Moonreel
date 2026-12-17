// VGEmu core — 基线 JPEG 解码（KiriKiri 图片资源用）
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "vgemu/pb3.h"

namespace vgemu {

// 解码基线 JPEG（8bit、SOF0/SOF1、1/3 分量）到 BGRA（Image::bgra）
bool jpeg_decode(const uint8_t* data, size_t size, Image& out, std::string* err = nullptr);

}  // namespace vgemu
