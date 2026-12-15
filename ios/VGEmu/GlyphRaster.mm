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

// CP932 码 → CFString：单字节（ASCII / 半角片假名）与双字节分别处理
CFStringRef cp932_string(uint32_t code) {
    uint8_t bytes[2];
    CFIndex len = 0;
    if (code <= 0xff) {
        bytes[0] = (uint8_t)code;
        len = 1;
    } else {
        bytes[0] = (uint8_t)(code >> 8);
        bytes[1] = (uint8_t)(code & 0xff);
        len = 2;
    }
    CFStringRef s = CFStringCreateWithBytes(kCFAllocatorDefault, bytes, len,
                                            kCFStringEncodingDOSJapanese, false);
    if (!s) s = CFStringCreateWithBytes(kCFAllocatorDefault, bytes, len, kCFStringEncodingShiftJIS, false);
    return s;
}

}  // namespace

GlyphRaster make_ios_glyph_raster() {
    return [](uint32_t code, int size, GlyphBitmap& out) -> bool {
        if (size <= 0 || size > 256) return false;
        CFStringRef str = cp932_string(code);
        if (!str) return false;
        CTFontRef font = CTFontCreateWithName(CFSTR("HiraginoSans-W3"), (CGFloat)size, nullptr);
        if (!font) font = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, (CGFloat)size, CFSTR("ja"));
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
        // 基线下移到 descent 处：字形主体落在 (2..2+size) 行，翻转后与 Windows GDI 版一致（顶向下）
        CGFloat descent = CTFontGetDescent(font);
        CGContextSetTextPosition(ctx, 2.0, 2.0 + descent);
        CTLineDraw(line, ctx);
        CGContextFlush(ctx);
        CGContextRelease(ctx);
        CFRelease(line);
        CFRelease(font);
        out.width = dim;
        out.height = dim;
        out.alpha.resize((size_t)dim * (size_t)dim);
        for (int y = 0; y < dim; ++y) {
            const uint8_t* src = buf.data() + (size_t)(dim - 1 - y) * (size_t)dim;
            uint8_t* dst = out.alpha.data() + (size_t)y * (size_t)dim;
            std::memcpy(dst, src, (size_t)dim);
        }
        return true;
    };
}

}  // namespace vgemu
