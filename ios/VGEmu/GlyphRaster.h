#pragma once

#include "vgemu/cmvs_render.h"
#include "vgemu/krkr_host.h"

namespace vgemu {

// iOS 字形光栅器：CoreText（Hiragino Sans）把 CP932 字符码画成覆盖度位图
GlyphRaster make_ios_glyph_raster();

// iOS KiriKiri 字形光栅器：CoreText 按 Font.face/字号/粗斜体把 Unicode 码点画成覆盖度位图
KrkrGlyphRaster make_ios_krkr_glyph_raster();

}  // namespace vgemu
