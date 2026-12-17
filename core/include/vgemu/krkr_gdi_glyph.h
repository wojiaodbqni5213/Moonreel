// VGEmu core — Windows GDI 版 KiriKiri 字形光栅器（供 vgtest / vgplayer 使用）
#pragma once

#include "vgemu/krkr_host.h"

namespace vgemu {

// 返回一个用 GDI 光栅化 Unicode 码点的 KrkrGlyphRaster；非 Windows 平台返回空回调。
KrkrGlyphRaster make_krkr_gdi_glyph_raster();

}  // namespace vgemu
