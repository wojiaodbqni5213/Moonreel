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

struct IOSFontOptions {
    int preset = 0; // 0 跟随游戏，1 MS Gothic，2 MS Mincho，3 中文字体
    std::string chinese = "苹方-简";
    int smoothing = 0; // 0 跟随游戏，1 开，2 关
};

IOSFontOptions& font_options() {
    static IOSFontOptions options;
    return options;
}

void apply_smoothing(CGContextRef ctx, bool default_value = true) {
    bool enabled = default_value;
    if (font_options().smoothing == 1) enabled = true;
    if (font_options().smoothing == 2) enabled = false;
    CGContextSetAllowsAntialiasing(ctx, enabled);
    CGContextSetShouldAntialias(ctx, enabled);
}

CTFontRef create_external_fallback_font(CGFloat size) {
    const IOSFontOptions& options = font_options();
    if (options.preset == 0) return nullptr;
    auto create = [&](const char* name) -> CTFontRef {
        if (!name || !*name) return nullptr;
        CFStringRef s = CFStringCreateWithCString(kCFAllocatorDefault, name, kCFStringEncodingUTF8);
        if (!s) return nullptr;
        CTFontRef font = CTFontCreateWithName(s, size, nullptr);
        CFRelease(s);
        return font;
    };
    if (options.preset == 1) {
        if (CTFontRef f = create("HiraginoSans-W3")) return f;
        return CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, size, CFSTR("ja"));
    }
    if (options.preset == 2) {
        if (CTFontRef f = create("HiraginoMinchoProN-W3")) return f;
        return CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, size, CFSTR("ja"));
    }
    if (!options.chinese.empty()) {
        if (CTFontRef f = create(options.chinese.c_str())) return f;
    }
    if (CTFontRef f = create("PingFangSC-Regular")) return f;
    return CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, size, CFSTR("zh-Hans"));
}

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
        CTFontRef font = create_external_fallback_font((CGFloat)size);
        if (!font && vgemu::glyph_mode() != 0) {
            // 简体中文必须用中文字体（系统 UI 字体 zh-Hans = PingFang SC）；用日文字体会出现 寛/広/結/実 等日文字形
            font = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, (CGFloat)size, CFSTR("zh-Hans"));
            if (!font) font = CTFontCreateWithName(CFSTR("PingFangSC-Regular"), (CGFloat)size, nullptr);
        } else if (!font) {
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
        if (font_options().smoothing == 2) {
            CGContextSetAllowsAntialiasing(ctx, false);
            CGContextSetShouldAntialias(ctx, false);
        } else if (font_options().smoothing == 1) {
            CGContextSetAllowsAntialiasing(ctx, true);
            CGContextSetShouldAntialias(ctx, true);
        }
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

namespace {

// Font.face → CoreText 字体：KAG 的 face 可能是逗号分隔候选列表，支持日文/中文字体名映射
CTFontRef create_krkr_font(const std::string& face, int height, bool bold, bool italic) {
    CTFontRef font = nullptr;
    if (face.empty()) font = create_external_fallback_font((CGFloat)height);
    auto try_name = [&](const std::string& raw) -> CTFontRef {
        std::string n = raw;
        // 去首尾空白、去掉竖排前缀 '@'
        size_t b = n.find_first_not_of(" \t");
        size_t e = n.find_last_not_of(" \t");
        if (b == std::string::npos) return nullptr;
        n = n.substr(b, e - b + 1);
        if (!n.empty() && n[0] == '@') n.erase(0, 1);
        std::string low = n;
        for (auto& c : low) c = (char)tolower((unsigned char)c);
        if (low == "黑体" || low == "simhei" || low == "heiti" || low == "微软雅黑" || low == "microsoft yahei" ||
            low == "宋体" || low == "simsun" || low == "songti")
            return CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, (CGFloat)height, CFSTR("zh-Hans"));
        if (low == "メイリオ" || low == "meiryo" || low == "ms gothic" || low == "ｍｓ ゴシック" || low == "msgothic" ||
            low == "ms mincho" || low == "ｍｓ 明朝" || low == "游ゴシック" || low == "yu gothic")
            return CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, (CGFloat)height, CFSTR("ja"));
        CFStringRef nm = CFStringCreateWithBytes(kCFAllocatorDefault, (const UInt8*)n.data(), (CFIndex)n.size(),
                                                 kCFStringEncodingUTF8, false);
        if (!nm) return nullptr;
        CTFontRef f = CTFontCreateWithName(nm, (CGFloat)height, nullptr);
        CFRelease(nm);
        return f;
    };
    if (!font) {
        size_t start = 0;
        while (start <= face.size()) {
            size_t comma = face.find(',', start);
            std::string part = face.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
            font = try_name(part);
            if (font) break;
            if (comma == std::string::npos) break;
            start = comma + 1;
        }
    }
    if (!font) font = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, (CGFloat)height, CFSTR("ja"));
    if (!font) font = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, (CGFloat)height, nullptr);
    if (font && (bold || italic)) {
        CTFontSymbolicTraits traits = 0;
        if (bold) traits |= kCTFontBoldTrait;
        if (italic) traits |= kCTFontItalicTrait;
        CTFontRef styled = CTFontCreateCopyWithSymbolicTraits(font, (CGFloat)height, nullptr, traits, traits);
        if (styled) {
            CFRelease(font);
            font = styled;
        }
    }
    return font;
}

// 找能覆盖该码点的字体：主字体缺字时回退到 ja / zh-Hans 系统字体
CTFontRef krkr_font_for_glyph(CTFontRef primary, int height, const UniChar* chars, UniCharCount n, CGGlyph* glyph) {
    if (!primary) return nullptr;
    if (CTFontGetGlyphsForCharacters(primary, chars, glyph, (CFIndex)n) && *glyph != 0) return primary;
    for (CFStringRef lang : {CFSTR("ja"), CFSTR("zh-Hans")}) {
        CTFontRef fb = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, (CGFloat)height, lang);
        if (!fb) continue;
        if (CTFontGetGlyphsForCharacters(fb, chars, glyph, (CFIndex)n) && *glyph != 0) {
            CFRelease(primary);
            return fb;
        }
        CFRelease(fb);
    }
    return primary;
}

}  // namespace

KrkrGlyphRaster make_ios_krkr_glyph_raster() {
    return [](uint32_t cp, const std::string& face, int height, bool bold, bool italic, bool antialias,
              KrkrGlyph& out) -> bool {
        if (height <= 0 || height > 512) return false;
        UniChar chars[2];
        UniCharCount n = 0;
        if (cp < 0x10000) {
            chars[0] = (UniChar)cp;
            n = 1;
        } else {
            uint32_t v = cp - 0x10000;
            chars[0] = (UniChar)(0xD800 + (v >> 10));
            chars[1] = (UniChar)(0xDC00 + (v & 0x3FF));
            n = 2;
        }
        CTFontRef font = create_krkr_font(face, height, bold, italic);
        if (!font) return false;
        CGGlyph glyph = 0;
        font = krkr_font_for_glyph(font, height, chars, n, &glyph);
        if (!font) return false;
        out = KrkrGlyph{};
        CGSize adv = CGSizeZero;
        CTFontGetAdvancesForGlyphs(font, kCTFontOrientationHorizontal, &glyph, &adv, 1);
        out.advance = (int)llround(adv.width);
        CGFloat ascent = CTFontGetAscent(font);
        out.ascent = (int)ceil(ascent);
        if (glyph == 0) {
            CFRelease(font);
            return true;  // 无字形：保留 advance/ascent
        }
        CGRect rect = CTFontGetBoundingRectsForGlyphs(font, kCTFontOrientationHorizontal, &glyph, nullptr, 1);
        if (rect.size.width <= 0 || rect.size.height <= 0) {
            CFRelease(font);
            return true;
        }
        int bx = (int)floor(rect.origin.x);
        int by = (int)floor(rect.origin.y);
        int bw = (int)ceil(rect.origin.x + rect.size.width) - bx;
        int bh = (int)ceil(rect.origin.y + rect.size.height) - by;
        if (bw <= 0 || bh <= 0 || bw > 1024 || bh > 1024) {
            CFRelease(font);
            return true;
        }
        out.width = bw;
        out.height = bh;
        out.origin_x = bx;
        out.origin_y = out.ascent - (by + bh);
        out.alpha.assign((size_t)bw * (size_t)bh, 0);
        CGColorSpaceRef gray = CGColorSpaceCreateDeviceGray();
        CGContextRef ctx = CGBitmapContextCreate(out.alpha.data(), (size_t)bw, (size_t)bh, 8, (size_t)bw, gray,
                                                 kCGImageAlphaNone);
        CGColorSpaceRelease(gray);
        if (!ctx) {
            CFRelease(font);
            return false;
        }
        CGContextSetGrayFillColor(ctx, 0.0, 1.0);
        CGContextFillRect(ctx, CGRectMake(0, 0, bw, bh));
        CGContextSetGrayFillColor(ctx, 1.0, 1.0);
        apply_smoothing(ctx, antialias);
        // CGBitmapContext 内存第 0 行是图像顶部：把字形包围盒左上角对齐到位图 (0,0)
        CGPoint pos = CGPointMake((CGFloat)(-bx), (CGFloat)(-by));
        CTFontDrawGlyphs(font, &glyph, &pos, 1, ctx);
        CGContextFlush(ctx);
        CGContextRelease(ctx);
        CFRelease(font);
        return true;
    };
}


SoftGlyphRaster make_ios_soft_glyph_raster() {
    return [](uint32_t cp, int size, SoftGlyph& out) -> bool {
        if (cp == 0 || cp > 0x10FFFF || size <= 0 || size > 256) return false;
        char u8[4];
        int n = 0;
        if (cp < 0x80) {
            u8[n++] = (char)cp;
        } else if (cp < 0x800) {
            u8[n++] = (char)(0xC0 | (cp >> 6));
            u8[n++] = (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            u8[n++] = (char)(0xE0 | (cp >> 12));
            u8[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            u8[n++] = (char)(0x80 | (cp & 0x3F));
        } else {
            u8[n++] = (char)(0xF0 | (cp >> 18));
            u8[n++] = (char)(0x80 | ((cp >> 12) & 0x3F));
            u8[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            u8[n++] = (char)(0x80 | (cp & 0x3F));
        }
        CFStringRef str = CFStringCreateWithBytes(kCFAllocatorDefault, (const UInt8*)u8, n,
                                                  kCFStringEncodingUTF8, false);
        if (!str) return false;
        CTFontRef font = create_external_fallback_font((CGFloat)size);
        if (!font) font = CTFontCreateWithName(CFSTR("HiraginoSans-W3"), (CGFloat)size, nullptr);
        if (!font) font = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, (CGFloat)size, CFSTR("ja"));
        if (!font) font = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, (CGFloat)size, CFSTR("zh-Hans"));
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
        apply_smoothing(ctx);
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

void set_ios_font_options(int preset, const std::string& chinese_font, int smoothing) {
    IOSFontOptions& options = font_options();
    options.preset = preset;
    options.chinese = chinese_font;
    options.smoothing = smoothing;
}

SiglusFontRaster make_ios_siglus_font_raster() {
    return [](const std::string& face_utf8, uint32_t cp, int size, SoftGlyph& out) -> bool {
        if (cp == 0 || cp > 0x10FFFF || size <= 0 || size > 256) return false;
        std::string low = face_utf8;
        for (auto& c : low) c = (char)tolower((unsigned char)c);
        const char* candidates[3] = {nullptr, nullptr, nullptr};
        if (low.find("yahei") != std::string::npos || low.find("雅黑") != std::string::npos) {
            candidates[0] = "PingFangSC-Regular";
            candidates[1] = "Heiti SC";
            candidates[2] = "HiraginoSans-W3";
        } else if (low.find("simhei") != std::string::npos || low.find("黑体") != std::string::npos ||
                   low.find("heiti") != std::string::npos) {
            candidates[0] = "PingFangSC-Medium";
            candidates[1] = "STHeitiSC-Medium";
            candidates[2] = "HiraginoSans-W6";
        } else if (low.find("simsun") != std::string::npos || low.find("宋体") != std::string::npos ||
                   low.find("song") != std::string::npos) {
            candidates[0] = "SongtiSC-Regular";
            candidates[1] = "STSongti-SC-Regular";
            candidates[2] = "HiraginoSans-W3";
        } else if (low.find("kaiti") != std::string::npos || low.find("楷体") != std::string::npos) {
            candidates[0] = "KaitiSC-Regular";
            candidates[1] = "STKaiti-SC-Regular";
            candidates[2] = "HiraginoSans-W3";
        }
        auto try_create = [&](const char* nm) -> CTFontRef {
            if (!nm || !*nm) return nullptr;
            CFStringRef s = CFStringCreateWithCString(kCFAllocatorDefault, nm, kCFStringEncodingUTF8);
            if (!s) return nullptr;
            CTFontRef f = CTFontCreateWithName(s, (CGFloat)size, nullptr);
            CFRelease(s);
            return f;
        };
        CTFontRef font = nullptr;
        for (int i = 0; i < 3 && !font; ++i) font = try_create(candidates[i]);
        if (!font) font = try_create(face_utf8.c_str());
        if (!font) font = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, (CGFloat)size, CFSTR("zh-Hans"));
        if (!font) font = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, (CGFloat)size, CFSTR("ja"));
        if (!font) return false;
        char u8[4];
        int n = 0;
        if (cp < 0x80) {
            u8[n++] = (char)cp;
        } else if (cp < 0x800) {
            u8[n++] = (char)(0xC0 | (cp >> 6));
            u8[n++] = (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            u8[n++] = (char)(0xE0 | (cp >> 12));
            u8[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            u8[n++] = (char)(0x80 | (cp & 0x3F));
        } else {
            u8[n++] = (char)(0xF0 | (cp >> 18));
            u8[n++] = (char)(0x80 | ((cp >> 12) & 0x3F));
            u8[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            u8[n++] = (char)(0x80 | (cp & 0x3F));
        }
        CFStringRef str = CFStringCreateWithBytes(kCFAllocatorDefault, (const UInt8*)u8, n, kCFStringEncodingUTF8, false);
        if (!str) {
            CFRelease(font);
            return false;
        }
        const void* keys[] = {kCTFontAttributeName, kCTForegroundColorFromContextAttributeName};
        const void* vals[] = {font, kCFBooleanTrue};
        CFDictionaryRef attrs = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 2, &kCFTypeDictionaryKeyCallBacks,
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
        CGContextRef ctx = CGBitmapContextCreate(buf.data(), (size_t)dim, (size_t)dim, 8, (size_t)dim, gray,
                                                 kCGImageAlphaNone);
        CGColorSpaceRelease(gray);
        if (!ctx) {
            CFRelease(line);
            CFRelease(font);
            return false;
        }
        CGContextSetGrayFillColor(ctx, 0.0, 1.0);
        CGContextFillRect(ctx, CGRectMake(0, 0, dim, dim));
        CGContextSetGrayFillColor(ctx, 1.0, 1.0);
        apply_smoothing(ctx);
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
