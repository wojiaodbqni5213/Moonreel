// VGEmu core — 通用图像解码入口（PNG / JPEG / WebP / BMP）
// ONS 与 TyranoScript 引擎的图片资源直接走这里，避免各引擎重复识别格式。
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "vgemu/pb3.h"

namespace vgemu {

// 按魔数自动识别并解码为 BGRA（Image::bgra）
bool decode_image_auto(const uint8_t* data, size_t size, Image& out, std::string* err = nullptr);

// 从 UTF-8 路径读文件并解码
bool load_image_file_utf8(const std::string& path, Image& out, std::string* err = nullptr);

}  // namespace vgemu
