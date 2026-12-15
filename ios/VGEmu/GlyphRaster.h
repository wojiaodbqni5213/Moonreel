#pragma once

#include "vgemu/cmvs_render.h"

namespace vgemu {

// iOS 字形光栅器：CoreText（Hiragino Sans）把 CP932 字符码画成覆盖度位图
GlyphRaster make_ios_glyph_raster();

}  // namespace vgemu
