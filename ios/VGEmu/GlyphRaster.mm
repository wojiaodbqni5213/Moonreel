// VGEmu iOS — 字形光栅器（CoreText）
// core 只要求「CP932 字符码 + 字号 → 覆盖度位图（alpha）」，这里用 CoreText 画到 8bpp 灰度位图。
#import <CoreGraphics/CoreGraphics.h>
#import <CoreText/CoreText.h>
#import <Foundation/Foundation.h>

#include <cstring>
#include <vector>

#include "GlyphRaster.h"

namespace vgemu {
namespace {

// 字形码 → CFString：由 core 统一解码（原版按 CP932；汉化脚本按汉化映射表）
CFStringRef glyph_string(uint32_t code) {
    std::string u8 = vgemu::glyph_code_to_utf8(code);
    if (u8.empty()) return nullptr;
    CFStringRef s = CFStringCreateWithBytes(kCFAllocatorDefault, (const UInt8*)u8.data(),
                                            (CFIndex)u8.size(), kCFStringEncodingUTF8, false);
    return s;
}

}  // namespace

GlyphRaster make_ios_glyph_raster() {
    return [](uint32_t code, int size, GlyphBitmap& out) -> bool {
        if (size <= 0 || size > 256) return false;
        CFStringRef str = glyph_string(code);
        if (!str) return false;
        CTFontRef font = nullptr;
        if (vgemu::glyph_mode() != 0) {
            // 简体中文必须用中文字体（系统 UI 字体 zh-Hans = PingFang SC）；用日文字体会出现 寛/広/結/実 等日文字形
            font = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, (CGFloat)size, CFSTR("zh-Hans"));
            if (!font) font = CTFontCreateWithName(CFSTR("PingFangSC-Regular"), (CGFloat)size, nullptr);
        } else {
            font = CTFontCreateWithName(CFSTR("HiraginoSans-W3"), (CGFloat)size, nullptr);
            if (!font) font = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, (CGFloat)size, CFSTR("ja"));
        }
        if (!font) {
            CFRelease(str);
            return false;
        }
        const void* keys[] = {kCTFontAttributeName, kCTForegroundColorFromContextAttributeName};
        const void* vals[] = {font, kCFBooleanTrue};
        CFDictionaryRef attrs = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 2,
                                                   &kCFTypeDictionaryKeyCallBacks,
                                                   &kCFTypeDictionaryValueCallBacks);
        CFAttributedStringRef attrStr = CFAttributedStringCreate(kCFAllocatorDefault, str, attrs);
        CFRelease(attrs);
        CFRelease(str);
        if (!attrStr) {
            CFRelease(font);
            return false;
        }
        CTLineRef line = CTLineCreateWithAttributedString(attrStr);
        CFRelease(attrStr);
        if (!line) {
            CFRelease(font);
            return false;
        }
        int dim = size + 4;
        std::vector<uint8_t> buf((size_t)dim * (size_t)dim, 0);
        CGColorSpaceRef gray = CGColorSpaceCreateDeviceGray();
        CGContextRef ctx = CGBitmapContextCreate(buf.data(), (size_t)dim, (size_t)dim, 8, (size_t)dim,
                                                 gray, kCGImageAlphaNone);
        CGColorSpaceRelease(gray);
        if (!ctx) {
            CFRelease(line);
            CFRelease(font);
            return false;
        }
        CGContextSetGrayFillColor(ctx, 0.0, 1.0);
        CGContextFillRect(ctx, CGRectMake(0, 0, dim, dim));
        CGContextSetGrayFillColor(ctx, 1.0, 1.0);
        // CGBitmapContext 内存第 0 行是图像顶部；把基线放到 dim-2-ascent 处让字形落在顶部 2..2+size 行，
        // 与 Windows GDI 版（顶向下位图）一致，不再翻转行
        CGFloat ascent = CTFontGetAscent(font);
        CGContextSetTextPosition(ctx, 2.0, (CGFloat)dim - 2.0 - ascent);
        CTLineDraw(line, ctx);
        CGContextFlush(ctx);
        CGContextRelease(ctx);
        CFRelease(line);
        CFRelease(font);
        out.width = dim;
        out.height = dim;
        out.alpha = std::move(buf);
        return true;
    };
}

}  // namespace vgemu
