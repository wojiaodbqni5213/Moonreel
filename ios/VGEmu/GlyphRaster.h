#pragma once

#include <string>

#include "vgemu/cmvs_render.h"
#include "vgemu/krkr_host.h"
#include "vgemu/soft_surface.h"
#include "vgemu/siglus_engine.h"

namespace vgemu {

// iOS 字形光栅器：CoreText（Hiragino Sans）把 CP932 字符码画成覆盖度位图
GlyphRaster make_ios_glyph_raster();

// iOS KiriKiri 字形光栅器：CoreText 按 Font.face/字号/粗斜体把 Unicode 码点画成覆盖度位图
KrkrGlyphRaster make_ios_krkr_glyph_raster();

// iOS ONS / TyranoScript 共用字形光栅器：CoreText 按 Unicode 码点画成覆盖度位图（2px 边距，与 Windows GDI 版一致）
SoftGlyphRaster make_ios_soft_glyph_raster();

// iOS Siglus 字形光栅器：CoreText 按 face_utf8 选真实中文字体（字体切换在画面上有可见差异）
SiglusFontRaster make_ios_siglus_font_raster();

// 外置辅助字体选项：只作为没有明确游戏字体时的映射 / 回退，游戏内字体优先。
void set_ios_font_options(int preset, const std::string& chinese_font, int smoothing);

}  // namespace vgemu
