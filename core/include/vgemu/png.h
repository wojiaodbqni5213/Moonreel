// VGEmu core — 最小 PNG 解码（8bit，非交错；支持 RGBA/RGB/灰度）
// 用于汉化补丁的 mai/pic/*.pb3.mai（PNG 替换图）
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "vgemu/pb3.h"

namespace vgemu {

bool png_decode(const uint8_t* data, size_t size, Image& out, std::string* err = nullptr);

}  // namespace vgemu
