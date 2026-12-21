// VGEmu core — Windows GDI 版 KiriKiri 字形光栅器（供 vgtest / vgplayer 使用）
#pragma once

#include "vgemu/krkr_host.h"

namespace vgemu {

// 返回一个用 GDI 光栅化 Unicode 码点的 KrkrGlyphRaster；非 Windows 平台返回空回调。
KrkrGlyphRaster make_krkr_gdi_glyph_raster();
// 注册外置字体文件（game_config 的 font_file）为进程私有字体；解析出其家族名并作为字形回退候选
// （排在游戏内显式 font.face 之后、硬编码回退之前）。成功返回 true，family_out 输出家族名。
bool krkr_gdi_register_private_font(const std::string& utf8_path, std::string* family_out = nullptr);

}  // namespace vgemu
