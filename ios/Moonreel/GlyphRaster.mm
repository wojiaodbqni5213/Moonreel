// Moonreel iOS — 字形光栅器（CoreText，R8）
// core 只要求「字符码/码点 + 字号 → 覆盖度位图（alpha）」，这里用 CoreText 画到 8bpp 灰度位图。
//
// R8 改进（相对 R6/R7）：
//  1. 统一单字形光栅：CTFontGetGlyphsForCharacters 取字形 + CTFontDrawGlyphs 在整数笔位绘制，
//     关闭亚像素定位/亚像素量化 → 笔画落在整像素网格上，灰度抗锯齿更锐利、跨字号稳定。
//  2. 显式 CJK 回退链：不再依赖 CTLineDraw 的隐式字体级联；每个码点按「主字体 → 回退链」逐字体查字形，
//     命中者用自己的字体与字形 ID 绘制；缺字统一替换为 □/�/? 并记日志。
//  3. 外置 TTF/OTF/TTC 字体文件：CTFontManagerRegisterFontsForURL(进程级) + 描述符列表（TTC 多 face），
//     与 core game_config（vgemu_config.json / VGEMU_FONT_FILE）对接（ios_font_load_for_game）。
//  4. 缓存：字体链（CTFontRef 列表，按 引擎域/face/字号/粗斜体/抗锯齿/映射模式）与字形位图缓存，
//     设置变化时按 generation 整体失效；带条目/字节上限的淘汰。
//  5. 垂直对齐：固定方框路径（Soft/CMVS/Siglus）按字体实际墨迹探针计算整数基线，避免苹方等
//     descent 指标偏大的字体下缘被裁切，也避免分数基线造成的纵向模糊；Krkr 保持紧致包围盒几何。
//  6. 线程安全：全部公共 API 与光栅回调由同一递归互斥锁保护（可在渲染线程调用，主线程可随时改设置）。
//  7. 诊断日志：外置字体加载/失败、字体回退、缺字统计写 stderr 与 Documents/vgemu.log（前缀 [ios.font]）。
#import <CoreGraphics/CoreGraphics.h>
#import <CoreText/CoreText.h>
#import <Foundation/Foundation.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "GlyphRaster.h"
#include "vgemu/game_config.h"

namespace vgemu {
namespace {

// ---------------------------------------------------------------------------
// 常量
// ---------------------------------------------------------------------------
constexpr size_t kMaxChains = 512;
constexpr size_t kMaxGlyphs = 12288;
constexpr size_t kMaxGlyphBytes = 24u << 20;
constexpr size_t kMaxFontsPerChain = 10;
constexpr size_t kMaxFacesPerFile = 8;
constexpr uint64_t kMaxFontFileBytes = 32ull << 20;

enum FontDomain : int {
    kDomCmvs = 0,   // CP932 / 汉化映射 / GBK 字符码 → 方框
    kDomKrkr = 1,   // KiriKiri，face-aware，紧致包围盒
    kDomSoft = 2,   // ONS / Tyrano / 其它 SoftGlyphRaster，方框
    kDomSiglus = 3, // Siglus，face-aware，方框
};

enum class FontRole {
    JaSans, JaMincho, ZhSans, ZhHeiti, ZhSerif, ZhKai, ZhFangsong, ZhTC, ZhTCSerif,
    LatinSans, LatinSerif, LatinMono,
};

// ---------------------------------------------------------------------------
// 基础工具（纯 CF / C++，不使用 ObjC 对象，避免 ARC 与 C++ lambda 的交互问题）
// ---------------------------------------------------------------------------
std::string cfstring_to_utf8(CFStringRef s) {
    if (!s) return std::string();
    CFIndex len = CFStringGetLength(s);
    if (len <= 0) return std::string();
    CFIndex maxb = CFStringGetMaximumSizeForEncoding(len, kCFStringEncodingUTF8) + 1;
    if (maxb <= 0 || maxb > (1 << 20)) return std::string();
    std::string out((size_t)maxb, '\0');
    if (!CFStringGetCString(s, &out[0], maxb, kCFStringEncodingUTF8)) return std::string();
    out.resize(std::strlen(out.c_str()));
    return out;
}

CFStringRef utf8_to_cfstring(const std::string& s) {
    if (s.empty()) return nullptr;
    return CFStringCreateWithBytes(kCFAllocatorDefault, (const UInt8*)s.data(), (CFIndex)s.size(),
                                   kCFStringEncodingUTF8, false);
}

// 去掉首尾空白/引号与竖排前缀 '@'（KAG Font.face 可能是 "MS Gothic" 或 '@MS Gothic'）
std::string trim_face(std::string n) {
    auto is_trim = [](unsigned char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '"' || c == '\''; };
    size_t b = 0, e = n.size();
    while (b < e && is_trim((unsigned char)n[b])) ++b;
    while (e > b && is_trim((unsigned char)n[e - 1])) --e;
    n = n.substr(b, e - b);
    if (!n.empty() && n[0] == '@') n.erase(0, 1);
    return n;
}

// 规范化字体名：全角 ASCII→半角、去空白/连字符/下划线/引号、ASCII 小写；片假名/汉字等原样保留。
// 用于通用 Windows 字体名匹配与「请求名 vs 实际 PostScript 名」校验。
std::string normalized_name(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        unsigned char c = (unsigned char)s[i];
        uint32_t cp = 0;
        size_t len = 1;
        if (c < 0x80) {
            cp = c;
            len = 1;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) {
            cp = ((uint32_t)(c & 0x1F) << 6) | ((uint32_t)(unsigned char)s[i + 1] & 0x3F);
            len = 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) {
            cp = ((uint32_t)(c & 0x0F) << 12) | (((uint32_t)(unsigned char)s[i + 1] & 0x3F) << 6) |
                 ((uint32_t)(unsigned char)s[i + 2] & 0x3F);
            len = 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < s.size()) {
            cp = ((uint32_t)(c & 0x07) << 18) | (((uint32_t)(unsigned char)s[i + 1] & 0x3F) << 12) |
                 (((uint32_t)(unsigned char)s[i + 2] & 0x3F) << 6) | ((uint32_t)(unsigned char)s[i + 3] & 0x3F);
            len = 4;
        } else {
            ++i;
            continue;
        }
        bool converted = false;
        if (cp >= 0xFF01 && cp <= 0xFF5E) {  // 全角 ASCII → 半角
            cp -= 0xFEE0;
            converted = true;
        }
        if (cp == 0x3000) {  // 全角空格 → 丢弃
            cp = ' ';
            converted = true;
        }
        if (cp < 0x80) {
            if (std::isalnum((int)cp)) out.push_back((char)std::tolower((int)cp));
        } else if (converted) {
            out.push_back('?');
        } else {
            out.append(s, i, len);
        }
        i += len;
    }
    return out;
}

// 日志：[ios.font] 前缀，stderr + Documents/vgemu.log（与 Swift VGLog 行格式 "%.3f msg\n" 一致）
std::mutex& log_mutex() {
    static std::mutex m;
    return m;
}

void font_log(const std::string& msg) {
    std::lock_guard<std::mutex> lk(log_mutex());
    std::fprintf(stderr, "[ios.font] %s\n", msg.c_str());
    const char* home = std::getenv("HOME");
    if (!home || !*home) return;
    std::string path = std::string(home) + "/Documents/vgemu.log";
    struct timespec ts;
    ts.tv_sec = 0;
    ts.tv_nsec = 0;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) return;
    double t = (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
    char head[48];
    std::snprintf(head, sizeof(head), "%.3f [ios.font] ", t);
    std::string line = std::string(head) + msg + "\n";
    if (FILE* f = std::fopen(path.c_str(), "ab")) {
        std::fwrite(line.data(), 1, line.size(), f);
        std::fclose(f);
    }
}

UniCharCount utf16_of(uint32_t cp, UniChar out[2]) {
    if (cp < 0x10000) {
        out[0] = (UniChar)cp;
        return 1;
    }
    uint32_t v = cp - 0x10000;
    out[0] = (UniChar)(0xD800 + (v >> 10));
    out[1] = (UniChar)(0xDC00 + (v & 0x3FF));
    return 2;
}

// UTF-8 首码点（非法返回 0）
uint32_t first_codepoint(const std::string& u8) {
    if (u8.empty()) return 0;
    unsigned char c = (unsigned char)u8[0];
    if (c < 0x80) return c;
    if ((c & 0xE0) == 0xC0 && u8.size() >= 2) return ((uint32_t)(c & 0x1F) << 6) | ((unsigned char)u8[1] & 0x3F);
    if ((c & 0xF0) == 0xE0 && u8.size() >= 3)
        return ((uint32_t)(c & 0x0F) << 12) | (((uint32_t)(unsigned char)u8[1] & 0x3F) << 6) |
               ((unsigned char)u8[2] & 0x3F);
    if ((c & 0xF8) == 0xF0 && u8.size() >= 4)
        return ((uint32_t)(c & 0x07) << 18) | (((uint32_t)(unsigned char)u8[1] & 0x3F) << 12) |
               (((uint32_t)(unsigned char)u8[2] & 0x3F) << 6) | ((unsigned char)u8[3] & 0x3F);
    return 0;
}

// ---------------------------------------------------------------------------
// 状态与缓存结构
// ---------------------------------------------------------------------------
struct ExternalFontState {
    std::string path;    // 当前配置路径（可能是失败路径）
    std::string ps_name; // 主 face PostScript 名
    std::string family;
    std::string reason;  // 失败原因（loaded=false 且 path 非空时有效）
    std::vector<CTFontDescriptorRef> descriptors;  // CFRetain 持有
    CFURLRef registered_url = nullptr;             // CFRetain 持有（已注册的 file URL）
    bool loaded = false;
};

struct FontChain {
    std::vector<CTFontRef> fonts;  // CFRetain 持有；[0] 为主字体
    std::vector<std::string> names;  // PostScript 名（去重 / 日志）
    std::string primary_name;
    bool external_primary = false;  // 主字体来自外置字体文件
    int box = 0;         // 固定方框域：size + 4
    int baseline = -1;   // 固定方框域：基线距位图顶部的整数像素
    int ascent = 0;      // ceil(CTFontGetAscent(主字体))
    FontChain() = default;
    FontChain(const FontChain&) = delete;
    FontChain& operator=(const FontChain&) = delete;
    ~FontChain() {
        for (CTFontRef f : fonts)
            if (f) CFRelease(f);
    }
};

struct CachedGlyph {
    int width = 0;
    int height = 0;
    int advance = 0;
    int ascent = 0;
    int origin_x = 0;
    int origin_y = 0;
    std::vector<uint8_t> alpha;
};

struct GlyphKey {
    uint8_t domain = 0;
    uint8_t flags = 0;  // bit0 bold, bit1 italic, bit2 有效抗锯齿
    uint8_t mode = 0;   // CMVS glyph_mode (0/1/2)
    int32_t size = 0;
    uint32_t cp = 0;
    std::string face;   // 仅 Krkr/Siglus 使用
    bool operator==(const GlyphKey& o) const {
        return domain == o.domain && flags == o.flags && mode == o.mode && size == o.size && cp == o.cp && face == o.face;
    }
};

struct GlyphKeyHash {
    size_t operator()(const GlyphKey& k) const noexcept {
        uint64_t v = ((uint64_t)(uint32_t)k.size << 32) ^ (uint64_t)k.cp;
        uint64_t w = ((uint64_t)k.domain) | ((uint64_t)k.flags << 8) | ((uint64_t)k.mode << 16);
        size_t h = std::hash<std::string>()(k.face);
        h ^= std::hash<uint64_t>()(v) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
        h ^= std::hash<uint64_t>()(w) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
        return h;
    }
};

struct FontState {
    std::recursive_mutex mu;
    uint64_t generation = 1;
    // 外置辅助选项
    int preset = 0;                  // 0 跟随游戏 / 1 MS Gothic / 2 MS Mincho / 3 中文字体
    std::string chinese = "苹方-简";  // preset 3 / 中文默认映射字体名
    int smoothing = 0;               // 0 默认 / 1 开 / 2 关
    ExternalFontState ext;
    // 缓存
    std::unordered_map<std::string, std::shared_ptr<FontChain>> chains;
    std::unordered_map<GlyphKey, CachedGlyph, GlyphKeyHash> glyphs;
    size_t glyph_bytes = 0;
    // 日志节流与计数
    std::unordered_set<std::string> logged_pairs;
    std::unordered_set<uint32_t> logged_missing;
    uint64_t missing_total = 0;
    uint64_t fallback_total = 0;
    uint64_t hits = 0;
    uint64_t misses = 0;
};

// 故意不析构（进程级单例，避免退出阶段 CF/C++ 静态析构顺序问题）
FontState& state() {
    static FontState* s = new FontState();
    return *s;
}

// ---------------------------------------------------------------------------
// 字体创建：按名解析并校验、粗斜体、角色名列表、通用 Windows 字体名映射
// ---------------------------------------------------------------------------
std::string ps_name_of(CTFontRef f) {
    if (!f) return std::string();
    CFStringRef n = CTFontCopyPostScriptName(f);
    std::string s = cfstring_to_utf8(n);
    if (n) CFRelease(n);
    return s;
}

std::string family_of(CTFontRef f) {
    if (!f) return std::string();
    CFStringRef n = CTFontCopyFamilyName(f);
    std::string s = cfstring_to_utf8(n);
    if (n) CFRelease(n);
    return s;
}

// CTFontCreateWithName 对不存在的名字会静默回退到系统默认字体；这里校验实际返回的字体确实匹配请求名，
// 避免把 Helvetica/.SFUI 误当成游戏请求的字体塞进回退链。
bool font_matches_request(CTFontRef f, const std::string& norm_req) {
    if (!f || norm_req.empty()) return false;
    auto match = [&](const std::string& raw) {
        std::string n = normalized_name(raw);
        if (n.empty()) return false;
        return n == norm_req || n.rfind(norm_req, 0) == 0;
    };
    if (match(ps_name_of(f))) return true;
    if (match(family_of(f))) return true;
    CFStringRef lf = CTFontCopyLocalizedName(f, kCTFontFamilyNameKey, nullptr);
    if (lf) {
        bool ok = match(cfstring_to_utf8(lf));
        CFRelease(lf);
        if (ok) return true;
    }
    CFStringRef ld = CTFontCopyLocalizedName(f, kCTFontFullNameKey, nullptr);
    if (ld) {
        bool ok = match(cfstring_to_utf8(ld));
        CFRelease(ld);
        if (ok) return true;
    }
    return false;
}

// 借入参数 owned：返回持有（可能同一对象）的字体引用
CTFontRef styled_font(CTFontRef owned, CGFloat size, bool bold, bool italic) {
    if (!owned) return nullptr;
    if (bold) {
        CTFontRef s = CTFontCreateCopyWithSymbolicTraits(owned, size, nullptr, kCTFontBoldTrait, kCTFontBoldTrait);
        if (s) {
            CFRelease(owned);
            owned = s;
        }
    }
    if (italic) {
        CTFontRef s = CTFontCreateCopyWithSymbolicTraits(owned, size, nullptr, kCTFontItalicTrait, kCTFontItalicTrait);
        if (s) {
            CFRelease(owned);
            owned = s;
        }
    }
    return owned;
}

// 按名创建并校验；不匹配返回 nullptr
CTFontRef create_checked(const std::string& name, CGFloat size, bool bold, bool italic) {
    if (name.empty()) return nullptr;
    CFStringRef nm = utf8_to_cfstring(name);
    if (!nm) return nullptr;
    CTFontRef f = CTFontCreateWithName(nm, size, nullptr);
    CFRelease(nm);
    if (!f) return nullptr;
    if (!font_matches_request(f, normalized_name(name))) {
        CFRelease(f);
        return nullptr;
    }
    return styled_font(f, size, bold, italic);
}

std::vector<const char*> role_names(FontRole role, bool bold) {
    switch (role) {
        case FontRole::JaSans:
            if (bold) return {"HiraginoSans-W6", "HiraginoSans-W3"};
            return {"HiraginoSans-W3", "HiraginoSans-W6"};
        case FontRole::JaMincho:
            if (bold) return {"HiraginoMinchoProN-W6", "HiraginoMinchoProN-W3"};
            return {"HiraginoMinchoProN-W3", "HiraginoMinchoProN-W6"};
        case FontRole::ZhSans:
            if (bold) return {"PingFangSC-Semibold", "PingFangSC-Medium", "PingFangSC-Regular"};
            return {"PingFangSC-Regular", "PingFangSC-Medium", "PingFangSC-Light"};
        case FontRole::ZhHeiti:
            if (bold) return {"PingFangSC-Semibold", "PingFangSC-Medium", "STHeitiSC-Medium", "PingFangSC-Regular"};
            return {"PingFangSC-Medium", "STHeitiSC-Medium", "PingFangSC-Regular"};
        case FontRole::ZhSerif:
            if (bold) return {"STSongti-SC-Bold", "STSongti-SC-Black", "SongtiSC-Bold", "STSongti-SC-Regular", "SongtiSC-Regular"};
            return {"STSongti-SC-Regular", "SongtiSC-Regular", "STSongti-SC-Light"};
        case FontRole::ZhKai:
            if (bold) return {"STKaitiSC-Bold", "KaitiSC-Bold", "STKaiti-SC-Bold", "KaitiSC-Regular", "STKaiti-SC-Regular"};
            return {"KaitiSC-Regular", "STKaitiSC-Regular", "STKaiti-SC-Regular"};
        case FontRole::ZhFangsong:
            return {"STFangsong", "FangSong"};
        case FontRole::ZhTC:
            if (bold) return {"PingFangTC-Semibold", "PingFangTC-Medium", "STHeitiTC-Medium"};
            return {"PingFangTC-Regular", "PingFangTC-Medium", "STHeitiTC-Medium"};
        case FontRole::ZhTCSerif:
            if (bold) return {"STSongti-TC-Bold", "STSongti-TC-Black", "STSongti-TC-Regular", "SongtiTC-Regular"};
            return {"STSongti-TC-Regular", "SongtiTC-Regular"};
        case FontRole::LatinSans:
            if (bold) return {"HelveticaNeue-Bold", "Helvetica-Bold", "HelveticaNeue", "Helvetica"};
            return {"HelveticaNeue", "Helvetica"};
        case FontRole::LatinSerif:
            if (bold) return {"TimesNewRomanPS-BoldMT", "TimesNewRomanPSMT", "Georgia"};
            return {"TimesNewRomanPSMT", "Georgia"};
        case FontRole::LatinMono:
            if (bold) return {"CourierNewPS-BoldMT", "CourierNewPSMT", "Courier"};
            return {"CourierNewPSMT", "Courier"};
    }
    return {};
}

struct GenericRule {
    const char* key;  // 已规范化（小写半角无空格）
    FontRole role;
    bool prefer_zh;
};

// 通用 Windows 字体名 / 样式名 → iOS 字体角色（按子串匹配，先长后短）
const GenericRule kGenericRules[] = {
    // 日文明朝
    {"msmincho", FontRole::JaMincho, false}, {"mspmincho", FontRole::JaMincho, false},
    {"ms明朝", FontRole::JaMincho, false}, {"msp明朝", FontRole::JaMincho, false},
    {"yumincho", FontRole::JaMincho, false}, {"游明朝", FontRole::JaMincho, false},
    // 日文黑体/哥特
    {"msgothic", FontRole::JaSans, false}, {"mspgothic", FontRole::JaSans, false},
    {"msuigothic", FontRole::JaSans, false}, {"msゴシック", FontRole::JaSans, false},
    {"mspゴシック", FontRole::JaSans, false}, {"msuigゴシック", FontRole::JaSans, false},
    {"meiryo", FontRole::JaSans, false}, {"メイリオ", FontRole::JaSans, false},
    {"yugothic", FontRole::JaSans, false}, {"游ゴシック", FontRole::JaSans, false},
    // 中文
    {"microsoftyahei", FontRole::ZhSans, true}, {"微软雅黑", FontRole::ZhSans, true}, {"yahei", FontRole::ZhSans, true},
    {"simhei", FontRole::ZhHeiti, true}, {"黑体", FontRole::ZhHeiti, true}, {"stheiti", FontRole::ZhHeiti, true},
    {"heitisc", FontRole::ZhHeiti, true}, {"华文黑体", FontRole::ZhHeiti, true}, {"heiti", FontRole::ZhHeiti, true},
    {"simsun", FontRole::ZhSerif, true}, {"宋体", FontRole::ZhSerif, true}, {"nsimsun", FontRole::ZhSerif, true},
    {"新宋体", FontRole::ZhSerif, true}, {"songtisc", FontRole::ZhSerif, true}, {"stsongti", FontRole::ZhSerif, true},
    {"songti", FontRole::ZhSerif, true}, {"stsong", FontRole::ZhSerif, true},
    {"simkai", FontRole::ZhKai, true}, {"楷体", FontRole::ZhKai, true}, {"kaitisc", FontRole::ZhKai, true},
    {"stkaiti", FontRole::ZhKai, true}, {"kaiti", FontRole::ZhKai, true},
    {"simfang", FontRole::ZhFangsong, true}, {"仿宋", FontRole::ZhFangsong, true}, {"fangsong", FontRole::ZhFangsong, true},
    {"stfangsong", FontRole::ZhFangsong, true},
    {"dengxian", FontRole::ZhSans, true}, {"等线", FontRole::ZhSans, true},
    {"microsoftjhenghei", FontRole::ZhTC, true}, {"jhenghei", FontRole::ZhTC, true},
    {"微軟正黑體", FontRole::ZhTC, true}, {"微软正黑体", FontRole::ZhTC, true},
    {"pmingliu", FontRole::ZhTCSerif, true}, {"mingliu", FontRole::ZhTCSerif, true},
    {"細明體", FontRole::ZhTCSerif, true}, {"细明体", FontRole::ZhTCSerif, true},
    {"新細明體", FontRole::ZhTCSerif, true},
    // 西文
    {"arialunicode", FontRole::LatinSans, false}, {"arial", FontRole::LatinSans, false},
    {"tahoma", FontRole::LatinSans, false}, {"verdana", FontRole::LatinSans, false},
    {"calibri", FontRole::LatinSans, false}, {"segoeui", FontRole::LatinSans, false},
    {"trebuchetms", FontRole::LatinSans, false}, {"centurygothic", FontRole::LatinSans, false},
    {"comicsansms", FontRole::LatinSans, false}, {"impact", FontRole::LatinSans, false},
    {"helveticaneue", FontRole::LatinSans, false}, {"helvetica", FontRole::LatinSans, false},
    {"microsoftsansserif", FontRole::LatinSans, false}, {"system", FontRole::LatinSans, false},
    {"default", FontRole::LatinSans, false}, {"sansserif", FontRole::LatinSans, false},
    {"consolas", FontRole::LatinMono, false}, {"lucidaconsole", FontRole::LatinMono, false},
    {"couriernew", FontRole::LatinMono, false}, {"courier", FontRole::LatinMono, false},
    {"timesnewroman", FontRole::LatinSerif, false}, {"times", FontRole::LatinSerif, false},
    {"georgia", FontRole::LatinSerif, false}, {"cambria", FontRole::LatinSerif, false},
    {"palatino", FontRole::LatinSerif, false}, {"bookantiqua", FontRole::LatinSerif, false},
    {"garamond", FontRole::LatinSerif, false},
};

// 子串匹配要求「词首边界」（位于开头或前一字节不是 ASCII 字母数字），避免把
// "Toppan Bunkyu Mincho" 之类的明确字体名误判为 "yumincho"。
const GenericRule* lookup_generic(const std::string& norm) {
    if (norm.empty()) return nullptr;
    for (const GenericRule& r : kGenericRules) {
        size_t pos = norm.find(r.key);
        while (pos != std::string::npos) {
            bool boundary = pos == 0 || !std::isalnum((unsigned char)norm[pos - 1]);
            if (boundary) return &r;
            pos = norm.find(r.key, pos + 1);
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// 外置字体状态切换（调用方持锁）
// ---------------------------------------------------------------------------
void unload_external_locked(FontState& st) {
    ExternalFontState& e = st.ext;
    if (e.registered_url) {
        CTFontManagerUnregisterFontsForURL(e.registered_url, kCTFontManagerScopeProcess, nullptr);
        CFRelease(e.registered_url);
        e.registered_url = nullptr;
    }
    for (CTFontDescriptorRef d : e.descriptors)
        if (d) CFRelease(d);
    e.descriptors.clear();
    e.loaded = false;
    e.ps_name.clear();
    e.family.clear();
    e.reason.clear();
}

void external_load_fail_locked(FontState& st, const char* reason) {
    ExternalFontState& e = st.ext;
    e.loaded = false;
    e.reason = reason;
    if (e.registered_url) {
        CTFontManagerUnregisterFontsForURL(e.registered_url, kCTFontManagerScopeProcess, nullptr);
        CFRelease(e.registered_url);
        e.registered_url = nullptr;
    }
    for (CTFontDescriptorRef d : e.descriptors)
        if (d) CFRelease(d);
    e.descriptors.clear();
    char buf[640];
    std::snprintf(buf, sizeof(buf), "ios.font.file.fail reason=%s path=%s", reason, e.path.c_str());
    font_log(buf);
}

void load_external_locked(FontState& st, const std::string& path) {
    ExternalFontState& e = st.ext;
    e.loaded = false;
    e.ps_name.clear();
    e.family.clear();
    e.reason.clear();
    struct stat sb;
    if (::stat(path.c_str(), &sb) != 0) {
        external_load_fail_locked(st, "not_found");
        return;
    }
    if (!S_ISREG(sb.st_mode)) {
        external_load_fail_locked(st, "not_regular_file");
        return;
    }
    if (sb.st_size <= 0) {
        external_load_fail_locked(st, "empty_file");
        return;
    }
    if ((uint64_t)sb.st_size > kMaxFontFileBytes) {
        external_load_fail_locked(st, "too_large");
        return;
    }
    {
        // 魔数预检（与 core is_supported_font_file 一致：0x00010000 / 'OTTO' / 'ttcf' / 'true' / 'typ1'）
        FILE* fp = std::fopen(path.c_str(), "rb");
        if (!fp) {
            external_load_fail_locked(st, "open_failed");
            return;
        }
        unsigned char m[4] = {0, 0, 0, 0};
        size_t got = std::fread(m, 1, 4, fp);
        std::fclose(fp);
        bool magic = got == 4 && ((m[0] == 0x00 && m[1] == 0x01 && m[2] == 0x00 && m[3] == 0x00) ||
                                  std::memcmp(m, "OTTO", 4) == 0 || std::memcmp(m, "ttcf", 4) == 0 ||
                                  std::memcmp(m, "true", 4) == 0 || std::memcmp(m, "typ1", 4) == 0);
        if (!magic) {
            external_load_fail_locked(st, "bad_magic");
            return;
        }
    }
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(kCFAllocatorDefault, (const UInt8*)path.data(),
                                                           (CFIndex)path.size(), false);
    if (!url) {
        external_load_fail_locked(st, "bad_url");
        return;
    }
    {
        CFErrorRef err = nullptr;
        bool ok = CTFontManagerRegisterFontsForURL(url, kCTFontManagerScopeProcess, &err);
        if (!ok) {
            CFIndex code = err ? CFErrorGetCode(err) : 0;
            if (code == kCTFontManagerErrorAlreadyRegistered) ok = true;
            if (err) {
                if (!ok) {
                    CFStringRef desc = CFErrorCopyDescription(err);
                    std::string ds = cfstring_to_utf8(desc);
                    if (desc) CFRelease(desc);
                    char buf[768];
                    std::snprintf(buf, sizeof(buf), "ios.font.file.warn register_failed code=%ld desc=%s path=%s",
                                  (long)code, ds.empty() ? "-" : ds.c_str(), path.c_str());
                    font_log(buf);
                }
                CFRelease(err);
            }
        }
        // 注册失败（如已由系统/此前后台登记）仍尝试取描述符：CreateFontDescriptorsFromURL 对合法字体文件可用
    }
    CFArrayRef arr = CTFontManagerCreateFontDescriptorsFromURL(url);
    if (!arr || CFArrayGetCount(arr) == 0) {
        if (arr) CFRelease(arr);
        CFRelease(url);
        external_load_fail_locked(st, "no_font_face");
        return;
    }
    CFIndex cnt = CFArrayGetCount(arr);
    bool any = false;
    for (CFIndex i = 0; i < cnt && e.descriptors.size() < kMaxFacesPerFile; ++i) {
        CTFontDescriptorRef d = (CTFontDescriptorRef)CFArrayGetValueAtIndex(arr, i);
        if (!d) continue;
        CTFontRef probe = CTFontCreateWithFontDescriptor(d, 12.0, nullptr);
        if (!probe) continue;
        if (e.ps_name.empty()) {
            e.ps_name = ps_name_of(probe);
            e.family = family_of(probe);
        }
        CFRelease(probe);
        e.descriptors.push_back((CTFontDescriptorRef)CFRetain(d));
        any = true;
    }
    CFRelease(arr);
    e.registered_url = url;  // 持有；卸载/替换时 Unregister + Release
    if (!any) {
        external_load_fail_locked(st, "no_font_face");
        return;
    }
    e.loaded = true;
    e.reason.clear();
    char buf[768];
    std::snprintf(buf, sizeof(buf), "ios.font.file.ok name=%s family=%s faces=%zu path=%s",
                  e.ps_name.empty() ? "-" : e.ps_name.c_str(), e.family.empty() ? "-" : e.family.c_str(),
                  e.descriptors.size(), path.c_str());
    font_log(buf);
}

void clear_caches_locked(FontState& st, const char* why) {
    size_t n_chains = st.chains.size();
    size_t n_glyphs = st.glyphs.size();
    size_t n_bytes = st.glyph_bytes;
    st.chains.clear();
    st.glyphs.clear();
    st.glyph_bytes = 0;
    st.logged_pairs.clear();
    st.logged_missing.clear();
    st.missing_total = 0;
    st.fallback_total = 0;
    st.hits = 0;
    st.misses = 0;
    if (n_chains || n_glyphs) {
        char buf[256];
        std::snprintf(buf, sizeof(buf), "ios.font.cache.clear why=%s chains=%zu glyphs=%zu bytes=%zu gen=%llu", why,
                      n_chains, n_glyphs, n_bytes, (unsigned long long)st.generation);
        font_log(buf);
    }
}

// ---------------------------------------------------------------------------
// 字体链构建
// ---------------------------------------------------------------------------
struct FontReq {
    int domain = kDomSoft;
    int size = 16;
    bool bold = false;
    bool italic = false;
    bool antialias = true;  // Krkr 传入；其它域恒 true，受 smoothing 覆盖
    int mode = 0;           // CMVS glyph_mode()
    std::string face;       // Krkr/Siglus 的 face 字符串
};

std::string chain_key(const FontReq& r) {
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%d|%d|%d%d%d|%d|", r.domain, r.size, r.bold ? 1 : 0, r.italic ? 1 : 0,
                  r.antialias ? 1 : 0, r.mode & 3);
    std::string k = buf;
    if (r.domain == kDomKrkr || r.domain == kDomSiglus) k += r.face;
    return k;
}

// 固定方框域（size+4）的整数基线：用探针字符（汉字/假名/西文升降部/括号竖线）量主字体实际墨迹上下界，
// 把基线夹到 [ceil(墨迹上界)+1, dim-1-ceil(墨迹下界)]，并尽量贴近名义值 2+round(ascent)。
int compute_baseline(CTFontRef font, int dim) {
    static const UniChar kProbes[] = {0x56FD, 0x9B31, 0x6C38, 0x3042, 0x0067, 0x006A, 0x0079,
                                      0x0028, 0x007C, 0x0051, 0x00C1};
    CGFloat max_a = 0.0, max_d = 0.0;
    bool any = false;
    for (UniChar ch : kProbes) {
        CGGlyph g = 0;
        if (!CTFontGetGlyphsForCharacters(font, &ch, &g, 1) || g == 0) continue;
        CGRect rect = CTFontGetBoundingRectsForGlyphs(font, kCTFontOrientationHorizontal, &g, nullptr, 1);
        if (rect.size.width <= 0.0 || rect.size.height <= 0.0) continue;
        CGFloat top = rect.origin.y + rect.size.height;
        CGFloat bot = -rect.origin.y;
        if (top > max_a) max_a = top;
        if (bot > max_d) max_d = bot;
        any = true;
    }
    if (!any) {
        max_a = CTFontGetAscent(font);
        max_d = CTFontGetDescent(font);
    }
    int min_b = (int)std::ceil(max_a) + 1;
    int max_b = dim - 1 - (int)std::ceil(max_d);
    int nominal = 2 + (int)std::llround(CTFontGetAscent(font));
    if (min_b <= max_b) {
        if (nominal < min_b) nominal = min_b;
        if (nominal > max_b) nominal = max_b;
        return nominal;
    }
    return (min_b + max_b) / 2;  // 墨迹高于方框：尽量上下对称（极端字体）
}

std::shared_ptr<FontChain> build_chain_locked(const FontReq& r) {
    FontState& st = state();
    auto chain = std::make_shared<FontChain>();
    const CGFloat sz = (CGFloat)r.size;

    auto add_owned = [&](CTFontRef f) {
        if (!f) return;
        if (chain->fonts.size() >= kMaxFontsPerChain) {
            CFRelease(f);
            return;
        }
        std::string ps = ps_name_of(f);
        for (const std::string& n : chain->names) {
            if (!ps.empty() && n == ps) {
                CFRelease(f);
                return;
            }
        }
        chain->names.push_back(ps.empty() ? std::string("?") : ps);
        chain->fonts.push_back(f);
    };
    auto add_role = [&](FontRole role) {
        for (const char* nm : role_names(role, r.bold)) {
            CTFontRef f = create_checked(nm, sz, r.bold, r.italic);
            if (f) {
                add_owned(f);
                return;
            }
        }
    };
    auto add_named = [&](const char* nm) {
        CTFontRef f = create_checked(nm, sz, r.bold, r.italic);
        if (f) add_owned(f);
    };
    auto add_ui = [&](CFStringRef lang) {
        CTFontRef f = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, sz, lang);
        if (!f) return;
        add_owned(styled_font(f, sz, r.bold, r.italic));
    };
    // 外置字体文件：TTC 多 face 全部加入；返回是否至少加入一个
    auto add_external = [&]() -> bool {
        if (!st.ext.loaded || st.ext.descriptors.empty()) return false;
        bool any = false;
        for (CTFontDescriptorRef d : st.ext.descriptors) {
            if (chain->fonts.size() >= kMaxFontsPerChain) break;
            CTFontRef f = CTFontCreateWithFontDescriptor(d, sz, nullptr);
            if (!f) continue;
            CTFontRef styled = styled_font(f, sz, r.bold, r.italic);
            if (styled) {
                add_owned(styled);
                any = true;
            }
        }
        return any;
    };
    auto add_chinese_option = [&]() {
        std::string norm = normalized_name(trim_face(st.chinese));
        bool mapped = false;
        if (norm.find("冬青") != std::string::npos || norm.find("hiraginosansgb") != std::string::npos) {
            add_named("HiraginoSansGB-W3");
            mapped = true;
        } else if (norm.find("song") != std::string::npos || norm.find("宋") != std::string::npos) {
            add_role(FontRole::ZhSerif);
            mapped = true;
        } else if (norm.find("kai") != std::string::npos || norm.find("楷") != std::string::npos) {
            add_role(FontRole::ZhKai);
            mapped = true;
        } else if (norm.find("fang") != std::string::npos || norm.find("仿") != std::string::npos) {
            add_role(FontRole::ZhFangsong);
            mapped = true;
        } else if (norm.find("hei") != std::string::npos || norm.find("黑") != std::string::npos) {
            add_role(FontRole::ZhHeiti);
            mapped = true;
        } else if (norm.find("pingfang") != std::string::npos || norm.find("苹方") != std::string::npos) {
            add_role(FontRole::ZhSans);
            mapped = true;
        }
        if (!mapped && !st.chinese.empty()) add_named(st.chinese.c_str());
        add_role(FontRole::ZhSans);  // 兜底：苹方-简（PingFang SC）
    };
    // 返回是否应用了 preset(1..3)
    auto add_preset = [&]() -> bool {
        if (st.preset == 1) {
            add_role(FontRole::JaSans);
            return true;
        }
        if (st.preset == 2) {
            add_role(FontRole::JaMincho);
            return true;
        }
        if (st.preset == 3) {
            add_chinese_option();
            return true;
        }
        return false;
    };
    auto add_tail = [&](bool prefer_zh) {
        if (prefer_zh) {
            add_role(FontRole::ZhSans);
            add_ui(CFSTR("zh-Hans"));
            add_role(FontRole::JaSans);
            add_ui(CFSTR("ja"));
            add_role(FontRole::ZhSerif);
            add_named("AppleSymbols");
        } else {
            add_role(FontRole::JaSans);
            add_ui(CFSTR("ja"));
            add_role(FontRole::ZhSans);
            add_ui(CFSTR("zh-Hans"));
            add_role(FontRole::ZhSerif);
            add_named("AppleSymbols");
        }
    };

    if (r.domain == kDomCmvs) {
        bool prefer_zh = (r.mode != 0);
        bool has_ext = add_external();
        if (has_ext) chain->external_primary = true;
        bool preset_used = add_preset();
        if (!preset_used || has_ext) {
            if (prefer_zh)
                add_role(FontRole::ZhSans);
            else
                add_role(FontRole::JaSans);
        }
        add_tail(prefer_zh);
    } else if (r.domain == kDomSoft) {
        bool has_ext = add_external();
        if (has_ext) chain->external_primary = true;
        bool preset_used = add_preset();
        if (!preset_used) {
            // 默认按日文游戏为主（Hiragino Sans）；简体专用字/缺字经尾部回退到苹方-简
            add_role(FontRole::JaSans);
        }
        add_tail(false);
    } else {
        // Krkr / Siglus：face-aware，游戏内显式字体名优先
        std::string raw = trim_face(r.face);
        std::string norm = normalized_name(raw);
        const GenericRule* rule = nullptr;
        std::vector<CTFontRef> specific;  // 已解析的明确字体（持有）
        int cls = 0;                      // 0=空 1=通用 Windows 名 2=明确可解析 3=未知
        if (norm.empty()) {
            cls = 0;
        } else if ((rule = lookup_generic(norm)) != nullptr) {
            cls = 1;
        } else {
            size_t start = 0;
            while (start <= raw.size() && specific.size() < 2) {
                size_t comma = raw.find(',', start);
                std::string part = trim_face(raw.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
                if (!part.empty()) {
                    CTFontRef f = create_checked(part, sz, r.bold, r.italic);
                    if (f) specific.push_back(f);
                }
                if (comma == std::string::npos) break;
                start = comma + 1;
            }
            cls = specific.empty() ? 3 : 2;
        }
        if (cls == 2) {
            // 明确且 iOS 可解析的游戏字体：游戏优先 → 外置文件（缺字第一回退）→ 系统链；不套用 preset
            for (CTFontRef f : specific) add_owned(f);
            specific.clear();
            add_external();
            add_tail(false);
        } else {
            for (CTFontRef f : specific) CFRelease(f);
            specific.clear();
            bool prefer_zh = false;
            bool has_ext = add_external();
            if (has_ext) chain->external_primary = true;
            bool preset_used = add_preset();
            bool mapped = false;
            if (cls == 1 && rule) {
                add_role(rule->role);
                prefer_zh = rule->prefer_zh;
                mapped = true;
            }
            if (!preset_used && !mapped) add_role(FontRole::JaSans);  // 默认日文字体
            add_tail(prefer_zh);
        }
    }

    if (chain->fonts.empty()) return nullptr;
    chain->primary_name = chain->names[0];
    chain->ascent = (int)std::ceil(CTFontGetAscent(chain->fonts[0]));
    if (r.domain != kDomKrkr) {
        chain->box = r.size + 4;
        chain->baseline = compute_baseline(chain->fonts[0], chain->box);
    }
    return chain;
}

// 调用方持锁
std::shared_ptr<FontChain> get_chain_locked(const FontReq& r) {
    FontState& st = state();
    std::string key = chain_key(r);
    auto it = st.chains.find(key);
    if (it != st.chains.end()) return it->second;
    auto c = build_chain_locked(r);
    if (c) {
        if (st.chains.size() >= kMaxChains) st.chains.clear();
        st.chains.emplace(std::move(key), c);
    }
    return c;
}

// ---------------------------------------------------------------------------
// 字形查找 / 渲染 / 缓存
// ---------------------------------------------------------------------------
struct ResolvedGlyph {
    CTFontRef font = nullptr;  // 借自字体链
    CGGlyph glyph = 0;
    int chain_index = -1;
};

bool find_in_chain(const FontChain& c, const UniChar* chars, UniCharCount n, ResolvedGlyph& out) {
    for (size_t i = 0; i < c.fonts.size(); ++i) {
        CGGlyph g = 0;
        if (CTFontGetGlyphsForCharacters(c.fonts[i], chars, &g, (CFIndex)n) && g != 0) {
            out.font = c.fonts[i];
            out.glyph = g;
            out.chain_index = (int)i;
            return true;
        }
    }
    return false;
}

// 缺字替换：□ (U+25A1) → � (U+FFFD) → ? (U+003F)
bool find_replacement(const FontChain& c, ResolvedGlyph& out) {
    static const uint32_t kCands[] = {0x25A1, 0xFFFD, 0x003F};
    for (uint32_t rcp : kCands) {
        UniChar ch[2];
        UniCharCount n = utf16_of(rcp, ch);
        if (find_in_chain(c, ch, n, out)) return true;
    }
    return false;
}

bool effective_aa(bool requested, int smoothing) {
    if (smoothing == 2) return false;
    if (smoothing == 1) return true;
    return requested;
}

// 灰度位图光栅：w×h，内存第 0 行 = 顶部；pen_x/baseline_from_top 为整数像素笔位
bool draw_glyph_bitmap(CTFontRef font, CGGlyph glyph, int w, int h, CGFloat pen_x, int baseline_from_top,
                       bool antialias, std::vector<uint8_t>& out) {
    if (w <= 0 || h <= 0) return false;
    out.assign((size_t)w * (size_t)h, 0);
    CGColorSpaceRef gray = CGColorSpaceCreateDeviceGray();
    if (!gray) return false;
    CGContextRef ctx = CGBitmapContextCreate(out.data(), (size_t)w, (size_t)h, 8, (size_t)w, gray, kCGImageAlphaNone);
    CGColorSpaceRelease(gray);
    if (!ctx) return false;
    CGContextSetAllowsAntialiasing(ctx, antialias);
    CGContextSetShouldAntialias(ctx, antialias);
    CGContextSetShouldSmoothFonts(ctx, false);
    CGContextSetShouldSubpixelPositionFonts(ctx, false);
    CGContextSetShouldSubpixelQuantizeFonts(ctx, false);
    CGContextSetAllowsFontSubpixelPositioning(ctx, false);
    CGContextSetAllowsFontSubpixelQuantization(ctx, false);
    CGContextSetTextMatrix(ctx, CGAffineTransformIdentity);
    CGContextSetGrayFillColor(ctx, 0.0, 1.0);
    CGContextFillRect(ctx, CGRectMake(0, 0, (CGFloat)w, (CGFloat)h));
    CGContextSetGrayFillColor(ctx, 1.0, 1.0);
    // CGBitmapContext 用户坐标 y 向上；内存第 0 行是顶部 → 基线 user y = h - baseline_from_top
    CGPoint pos = CGPointMake(pen_x, (CGFloat)h - (CGFloat)baseline_from_top);
    CTFontDrawGlyphs(font, &glyph, &pos, 1, ctx);
    CGContextFlush(ctx);
    CGContextRelease(ctx);
    return true;
}

GlyphKey make_glyph_key(const FontReq& req, uint32_t cp, int smoothing) {
    GlyphKey k;
    k.domain = (uint8_t)req.domain;
    bool aa = effective_aa(req.antialias, smoothing);
    k.flags = (uint8_t)((req.bold ? 1 : 0) | (req.italic ? 2 : 0) | (aa ? 4 : 0));
    k.mode = (uint8_t)(req.mode & 3);
    k.size = req.size;
    k.cp = cp;
    if (req.domain == kDomKrkr || req.domain == kDomSiglus) k.face = req.face;
    return k;
}

void log_missing_locked(FontState& st, uint32_t cp, const FontReq& req, const std::string& primary) {
    ++st.missing_total;
    bool logged = false;
    if (st.logged_missing.size() < 16 && st.logged_missing.insert(cp).second) logged = true;
    if (logged) {
        char buf[384];
        std::snprintf(buf, sizeof(buf), "ios.font.missing cp=U+%04X size=%d domain=%d face=%s primary=%s total=%llu",
                      cp, req.size, req.domain, req.face.empty() ? "-" : req.face.c_str(), primary.c_str(),
                      (unsigned long long)st.missing_total);
        font_log(buf);
    } else if (st.missing_total == 17 || (st.missing_total > 17 && (st.missing_total & (st.missing_total - 1)) == 0)) {
        char buf[160];
        std::snprintf(buf, sizeof(buf), "ios.font.missing.summary total=%llu distinct=%zu",
                      (unsigned long long)st.missing_total, st.logged_missing.size());
        font_log(buf);
    }
}

void log_fallback_locked(FontState& st, uint32_t cp, const FontReq& req, const FontChain& c, int idx) {
    if (idx <= 0 || (size_t)idx >= c.names.size()) return;
    ++st.fallback_total;
    std::string pair = c.names[0] + "->" + c.names[(size_t)idx];
    if (st.logged_pairs.size() < 24 && st.logged_pairs.insert(pair).second) {
        char buf[384];
        std::snprintf(buf, sizeof(buf), "ios.font.fallback cp=U+%04X via=%s primary=%s size=%d domain=%d", cp,
                      c.names[(size_t)idx].c_str(), c.names[0].c_str(), req.size, req.domain);
        font_log(buf);
    }
}

void store_glyph_locked(FontState& st, const GlyphKey& key, const CachedGlyph& g) {
    size_t bytes = g.alpha.size() + sizeof(CachedGlyph) + 64 + key.face.size();
    if (st.glyphs.size() >= kMaxGlyphs || st.glyph_bytes + bytes > kMaxGlyphBytes) {
        size_t old_n = st.glyphs.size();
        size_t old_b = st.glyph_bytes;
        st.glyphs.clear();
        st.glyph_bytes = 0;
        char buf[192];
        std::snprintf(buf, sizeof(buf), "ios.font.cache.evict glyphs=%zu bytes=%zu limitEntries=%zu limitBytes=%zu",
                      old_n, old_b, kMaxGlyphs, kMaxGlyphBytes);
        font_log(buf);
    }
    auto ins = st.glyphs.emplace(key, g);
    if (ins.second) st.glyph_bytes += bytes;
}

// 固定方框路径（CMVS/Soft/Siglus）：调用方持锁
bool render_fixed_locked(const FontReq& req, uint32_t cp, CachedGlyph& res) {
    FontState& st = state();
    auto chain = get_chain_locked(req);
    if (!chain) return false;
    UniChar ch[2];
    UniCharCount n = utf16_of(cp, ch);
    ResolvedGlyph rg;
    bool exact = find_in_chain(*chain, ch, n, rg);
    bool replaced = false;
    if (!exact) replaced = find_replacement(*chain, rg);
    const int dim = chain->box;
    res = CachedGlyph();
    res.width = dim;
    res.height = dim;
    res.ascent = chain->ascent;
    if (!exact && !replaced) {
        log_missing_locked(st, cp, req, chain->primary_name);
        res.alpha.assign((size_t)dim * (size_t)dim, 0);
        return true;
    }
    if (replaced)
        log_missing_locked(st, cp, req, chain->primary_name);
    else if (rg.chain_index > 0)
        log_fallback_locked(st, cp, req, *chain, rg.chain_index);
    bool aa = effective_aa(true, st.smoothing);
    if (!draw_glyph_bitmap(rg.font, rg.glyph, dim, dim, 2.0, chain->baseline, aa, res.alpha))
        res.alpha.assign((size_t)dim * (size_t)dim, 0);
    return true;
}

bool fixed_cached(const FontReq& req, uint32_t cp, CachedGlyph& out) {
    FontState& st = state();
    std::lock_guard<std::recursive_mutex> lk(st.mu);
    GlyphKey key = make_glyph_key(req, cp, st.smoothing);
    auto it = st.glyphs.find(key);
    if (it != st.glyphs.end()) {
        ++st.hits;
        out = it->second;
        return true;
    }
    ++st.misses;
    CachedGlyph g;
    if (!render_fixed_locked(req, cp, g)) return false;
    store_glyph_locked(st, key, g);
    out = std::move(g);
    return true;
}

// Krkr 路径（紧致包围盒）：调用方持锁
bool render_krkr_locked(const FontReq& req, uint32_t cp, CachedGlyph& res) {
    FontState& st = state();
    auto chain = get_chain_locked(req);
    if (!chain) return false;
    UniChar ch[2];
    UniCharCount n = utf16_of(cp, ch);
    ResolvedGlyph rg;
    bool exact = find_in_chain(*chain, ch, n, rg);
    res = CachedGlyph();
    if (!exact) {
        log_missing_locked(st, cp, req, chain->primary_name);
        if (!find_replacement(*chain, rg)) {
            // 无任何替代字形：保持旧行为（空 alpha，advance/ascent 仍给出）
            CGGlyph zero = 0;
            CGSize adv = CGSizeZero;
            CTFontGetAdvancesForGlyphs(chain->fonts[0], kCTFontOrientationHorizontal, &zero, &adv, 1);
            res.advance = (int)std::llround(adv.width);
            res.ascent = chain->ascent;
            return true;
        }
    } else if (rg.chain_index > 0) {
        log_fallback_locked(st, cp, req, *chain, rg.chain_index);
    }
    CGSize adv = CGSizeZero;
    CTFontGetAdvancesForGlyphs(rg.font, kCTFontOrientationHorizontal, &rg.glyph, &adv, 1);
    res.advance = (int)std::llround(adv.width);
    res.ascent = (int)std::ceil(CTFontGetAscent(rg.font));
    CGRect rect = CTFontGetBoundingRectsForGlyphs(rg.font, kCTFontOrientationHorizontal, &rg.glyph, nullptr, 1);
    if (rect.size.width <= 0.0 || rect.size.height <= 0.0) return true;  // 空白字形（空格等）
    int bx = (int)std::floor(rect.origin.x);
    int by = (int)std::floor(rect.origin.y);
    int bw = (int)std::ceil(rect.origin.x + rect.size.width) - bx;
    int bh = (int)std::ceil(rect.origin.y + rect.size.height) - by;
    if (bw <= 0 || bh <= 0 || bw > 1024 || bh > 1024) return true;
    res.width = bw;
    res.height = bh;
    res.origin_x = bx;
    res.origin_y = res.ascent - (by + bh);
    bool aa = effective_aa(req.antialias, st.smoothing);
    // 包围盒左上角对齐位图 (0,0)：基线距顶 = bh + by，笔位 x = -bx
    if (!draw_glyph_bitmap(rg.font, rg.glyph, bw, bh, (CGFloat)(-bx), bh + by, aa, res.alpha))
        res.alpha.assign((size_t)bw * (size_t)bh, 0);
    return true;
}

bool krkr_cached(const FontReq& req, uint32_t cp, CachedGlyph& out) {
    FontState& st = state();
    std::lock_guard<std::recursive_mutex> lk(st.mu);
    GlyphKey key = make_glyph_key(req, cp, st.smoothing);
    auto it = st.glyphs.find(key);
    if (it != st.glyphs.end()) {
        ++st.hits;
        out = it->second;
        return true;
    }
    ++st.misses;
    CachedGlyph g;
    if (!render_krkr_locked(req, cp, g)) return false;
    store_glyph_locked(st, key, g);
    out = std::move(g);
    return true;
}

}  // namespace

// ---------------------------------------------------------------------------
// 公共 API：四个光栅工厂
// ---------------------------------------------------------------------------
GlyphRaster make_ios_glyph_raster() {
    return [](uint32_t code, int size, GlyphBitmap& out) -> bool {
        if (size <= 0 || size > 256) return false;
        // 字形码 → UTF-8：由 core 统一解码（glyph_mode 0=CP932 / 1=汉化映射表 / 2=GBK）
        std::string u8 = vgemu::glyph_code_to_utf8(code);
        if (u8.empty()) return false;
        uint32_t cp = first_codepoint(u8);
        if (cp == 0) return false;
        if (cp >= 0xD800 && cp <= 0xDFFF) cp = 0xFFFD;
        FontReq req;
        req.domain = kDomCmvs;
        req.size = size;
        req.mode = vgemu::glyph_mode();
        CachedGlyph g;
        if (!fixed_cached(req, cp, g)) return false;
        out.width = g.width;
        out.height = g.height;
        out.alpha = std::move(g.alpha);
        return true;
    };
}

KrkrGlyphRaster make_ios_krkr_glyph_raster() {
    return [](uint32_t cp, const std::string& face, int height, bool bold, bool italic, bool antialias,
              KrkrGlyph& out) -> bool {
        if (height <= 0 || height > 512) return false;
        if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
        FontReq req;
        req.domain = kDomKrkr;
        req.size = height;
        req.bold = bold;
        req.italic = italic;
        req.antialias = antialias;
        req.face = face;
        CachedGlyph g;
        if (!krkr_cached(req, cp, g)) return false;
        out = KrkrGlyph{};
        out.width = g.width;
        out.height = g.height;
        out.origin_x = g.origin_x;
        out.origin_y = g.origin_y;
        out.advance = g.advance;
        out.ascent = g.ascent;
        out.alpha = std::move(g.alpha);
        return true;
    };
}

SoftGlyphRaster make_ios_soft_glyph_raster() {
    return [](uint32_t cp, int size, SoftGlyph& out) -> bool {
        if (cp == 0 || cp > 0x10FFFF || size <= 0 || size > 256) return false;
        if (cp >= 0xD800 && cp <= 0xDFFF) cp = 0xFFFD;
        FontReq req;
        req.domain = kDomSoft;
        req.size = size;
        CachedGlyph g;
        if (!fixed_cached(req, cp, g)) return false;
        out.width = g.width;
        out.height = g.height;
        out.alpha = std::move(g.alpha);
        return true;
    };
}

SiglusFontRaster make_ios_siglus_font_raster() {
    return [](const std::string& face_utf8, uint32_t cp, int size, SoftGlyph& out) -> bool {
        if (cp == 0 || cp > 0x10FFFF || size <= 0 || size > 256) return false;
        if (cp >= 0xD800 && cp <= 0xDFFF) cp = 0xFFFD;
        FontReq req;
        req.domain = kDomSiglus;
        req.size = size;
        req.face = face_utf8;
        CachedGlyph g;
        if (!fixed_cached(req, cp, g)) return false;
        out.width = g.width;
        out.height = g.height;
        out.alpha = std::move(g.alpha);
        return true;
    };
}

// ---------------------------------------------------------------------------
// 公共 API：设置 / 查询 / 诊断
// ---------------------------------------------------------------------------
void set_ios_font_options(int preset, const std::string& chinese_font, int smoothing) {
    FontState& st = state();
    std::lock_guard<std::recursive_mutex> lk(st.mu);
    int p = (preset >= 0 && preset <= 3) ? preset : 0;
    int s = (smoothing >= 0 && smoothing <= 2) ? smoothing : 0;
    std::string cn = chinese_font.empty() ? std::string("苹方-简") : chinese_font;
    if (p == st.preset && s == st.smoothing && cn == st.chinese) return;  // 无变化：不失效缓存
    st.preset = p;
    st.smoothing = s;
    st.chinese = cn;
    ++st.generation;
    clear_caches_locked(st, "options");
    char buf[384];
    std::snprintf(buf, sizeof(buf), "ios.font.options preset=%d smoothing=%d chinese=%s gen=%llu", p, s, cn.c_str(),
                  (unsigned long long)st.generation);
    font_log(buf);
}

void set_ios_font_file_path(const std::string& path) {
    FontState& st = state();
    std::lock_guard<std::recursive_mutex> lk(st.mu);
    if (path == st.ext.path && (path.empty() || st.ext.loaded)) return;  // 幂等：不重载、不失效缓存
    bool had = st.ext.loaded || !st.ext.path.empty();
    unload_external_locked(st);
    st.ext.path = path;
    if (!path.empty()) {
        load_external_locked(st, path);
    } else if (had) {
        font_log("ios.font.file.cleared");
    }
    ++st.generation;
    clear_caches_locked(st, "fontfile");
}

std::string ios_font_file_path() {
    FontState& st = state();
    std::lock_guard<std::recursive_mutex> lk(st.mu);
    return st.ext.path;
}

bool ios_font_file_loaded() {
    FontState& st = state();
    std::lock_guard<std::recursive_mutex> lk(st.mu);
    return st.ext.loaded;
}

std::string ios_font_file_name() {
    FontState& st = state();
    std::lock_guard<std::recursive_mutex> lk(st.mu);
    return st.ext.loaded ? st.ext.ps_name : std::string();
}

bool ios_font_load_for_game(const std::string& game_root) {
    FontState& st = state();
    VgemuConfig cfg;
    std::string resolved;
    std::string err;
    bool ok = false;
    if (game_root.empty()) {
        err = "empty_root";
    } else {
        bool cfg_ok = load_vgemu_config(game_root, cfg, nullptr);
        if (!cfg_ok) {
            err = cfg.error.empty() ? std::string("config_invalid") : cfg.error;
        } else {
            std::string ferr;
            if (game_config_resolve_font(cfg, game_root, resolved, &ferr)) {
                ok = true;
            } else {
                err = ferr;  // 常见："no font_file configured"（未配置，非错误）
            }
        }
    }
    {
        std::lock_guard<std::recursive_mutex> lk(st.mu);
        if (ok)
            set_ios_font_file_path(resolved);
        else
            set_ios_font_file_path(std::string());
        std::string clean_err = err;
        for (char& c : clean_err)
            if (c == '\n' || c == '\r') c = ' ';
        char buf[768];
        std::snprintf(buf, sizeof(buf), "ios.font.game resolved=%d source=%s external=%s note=%s root=%s",
                      ok ? 1 : 0, cfg.text.font_source.empty() ? "none" : cfg.text.font_source.c_str(),
                      st.ext.loaded ? "loaded" : "none", clean_err.empty() ? "-" : clean_err.c_str(), game_root.c_str());
        font_log(buf);
    }
    return ok;
}

void ios_font_clear_caches() {
    FontState& st = state();
    std::lock_guard<std::recursive_mutex> lk(st.mu);
    ++st.generation;
    clear_caches_locked(st, "manual");
}

std::string ios_font_compose_status() {
    FontState& st = state();
    std::lock_guard<std::recursive_mutex> lk(st.mu);
    const char* ext_state = st.ext.loaded ? "loaded" : (st.ext.path.empty() ? "none" : "failed");
    std::string ext_name = st.ext.loaded ? st.ext.ps_name
                                         : (st.ext.path.empty() ? std::string("-")
                                                                : (st.ext.reason.empty() ? std::string("-") : st.ext.reason));
    char buf[1024];
    std::snprintf(buf, sizeof(buf),
                  "[ios.font] preset=%d smoothing=%d chinese=%s external=%s name=%s faces=%zu chains=%zu glyphs=%zu "
                  "glyphBytes=%zu hits=%llu misses=%llu fallbacks=%llu missing=%llu gen=%llu",
                  st.preset, st.smoothing, st.chinese.c_str(), ext_state, ext_name.c_str(), st.ext.descriptors.size(),
                  st.chains.size(), st.glyphs.size(), st.glyph_bytes, (unsigned long long)st.hits,
                  (unsigned long long)st.misses, (unsigned long long)st.fallback_total,
                  (unsigned long long)st.missing_total, (unsigned long long)st.generation);
    return std::string(buf);
}

}  // namespace vgemu
