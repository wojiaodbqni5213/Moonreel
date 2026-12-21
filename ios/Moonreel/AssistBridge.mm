// Moonreel iOS — R6-10 / R8-IOS-6 外置辅助桥接：启动前 env 通道 + 按 root 的 iOS 字形回退字体 + 输入校验
// 本文件不修改 core；环境变量按 R6-01 game_config 约定读取（引擎未接入时仅保留记录，不影响启动）。
// 外置辅助只作最低优先级兜底：vgemu_config.json / 游戏内显式编码与字体始终优先；App 不写游戏目录。
#import "CoreBridge.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <string>

#include "GlyphRaster.h"
#include "vgemu/game_config.h"

// 本文件后部定义的解析函数（供 VGApplyFontSettingsForRoot 提前调用）
extern "C" NSString * _Nullable VGAssistResolveFontFilePath(NSString * _Nullable root);

// 与 AppSettings.swift VGSettingsKey / VGTextEncodingAssist 原始值保持一致（此处直接读 NSUserDefaults，
// 供 CoreBridge / 诊断等 ObjC++ 侧读取，不依赖 Swift 符号）。
//   vgemu.game.textEncoding.<root>  0 跟随游戏 / 1 UTF-8 / 2 GBK / 3 CP932 / 4 BIG5 / 5 UTF-16LE / 6 GB18030 / 7 UTF-16BE
//   vgemu.setting.defaultEncoding  同上（全局兜底，仅单游戏为 0/未设置时生效）
//   vgemu.game.fontFile.<root>     每游戏外置字体文件绝对路径（Documents/FontAssist/ 下）
//   vgemu.setting.defaultFontFile  全局兜底外置字体文件绝对路径

namespace {

// 去掉首尾空白；过长（> maxLen 个 UTF-16 单元）返回 nil
NSString *VGTrimmed(NSString * _Nullable raw, NSUInteger maxLen) {
    if (!raw || raw.length == 0) return nil;
    NSString *trimmed = [raw stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    if (trimmed.length == 0 || trimmed.length > maxLen) return nil;
    return trimmed;
}

// 规范化为 core game_config 接受的规范编码名；"auto"、空串、未知名称返回 nil（视为未设置，unset env）
NSString *VGNormalizedAssistEncoding(NSString * _Nullable raw) {
    NSString *trimmed = VGTrimmed(raw, 32);
    if (!trimmed) return nil;
    NSString *upper = [trimmed uppercaseString];
    if ([upper isEqualToString:@"UTF-8"] || [upper isEqualToString:@"UTF8"]) return @"UTF-8";
    if ([upper isEqualToString:@"UTF-16LE"] || [upper isEqualToString:@"UTF16LE"] || [upper isEqualToString:@"UTF-16-LE"]) return @"UTF-16LE";
    if ([upper isEqualToString:@"UTF-16BE"] || [upper isEqualToString:@"UTF16BE"] || [upper isEqualToString:@"UTF-16-BE"]) return @"UTF-16BE";
    if ([upper isEqualToString:@"GBK"] || [upper isEqualToString:@"CP936"] || [upper isEqualToString:@"MS936"]) return @"GBK";
    if ([upper isEqualToString:@"GB18030"]) return @"GB18030";
    if ([upper isEqualToString:@"CP932"] || [upper isEqualToString:@"SHIFT_JIS"] || [upper isEqualToString:@"SHIFT-JIS"] ||
        [upper isEqualToString:@"SJIS"] || [upper isEqualToString:@"WINDOWS-31J"]) return @"CP932";
    if ([upper isEqualToString:@"BIG5"] || [upper isEqualToString:@"BIG-5"] || [upper isEqualToString:@"CP950"]) return @"BIG5";
    return nil;
}

// 与 VGFontFileStore.isValidFontFile 一致：普通文件、1 B..32 MiB、TTF/OTF/TTC/true/typ1 魔数
BOOL VGAssistFileIsSupportedFont(NSString * _Nullable path) {
    if (!path || path.length == 0 || path.length > 1024) return NO;
    const char *cpath = path.fileSystemRepresentation;
    if (!cpath || !*cpath) return NO;
    struct stat st;
    if (::stat(cpath, &st) != 0) return NO;
    if (!S_ISREG(st.st_mode)) return NO;
    if (st.st_size < 1 || (uint64_t)st.st_size > (32ull << 20)) return NO;
    FILE *fp = ::fopen(cpath, "rb");
    if (!fp) return NO;
    unsigned char head[4] = {0, 0, 0, 0};
    size_t n = ::fread(head, 1, 4, fp);
    ::fclose(fp);
    if (n != 4) return NO;
    if (head[0] == 0x00 && head[1] == 0x01 && head[2] == 0x00 && head[3] == 0x00) return YES; // TTF
    if (::memcmp(head, "OTTO", 4) == 0) return YES; // CFF/OTF
    if (::memcmp(head, "ttcf", 4) == 0) return YES; // TTC 集合
    if (::memcmp(head, "true", 4) == 0) return YES; // TrueType
    if (::memcmp(head, "typ1", 4) == 0) return YES; // Type 1 in sfnt
    return NO;
}

// 校验外置字体路径：绝对路径必须存在且魔数合法；相对路径由 core 按 game_root 解析，这里只拒绝空串/过长/含 ".."。
NSString *VGValidatedAssistFontFile(NSString * _Nullable raw) {
    NSString *trimmed = VGTrimmed(raw, 1024);
    if (!trimmed) return nil;
    if ([trimmed isAbsolutePath]) {
        return VGAssistFileIsSupportedFont(trimmed) ? trimmed : nil;
    }
    if ([trimmed containsString:@".."]) return nil;
    return trimmed;
}

// 交给 iOS 字形层的外置字体文件：游戏目录 vgemu_config.json 显式 font_file 优先（游戏内优先），
// 其次单游戏外置辅助，其次全局兜底；均无/无效 → nil（清除外置字体，回落字体方案 preset 与系统链）。
// 只读游戏目录配置与 App 自身 UserDefaults/FontAssist 副本，不写游戏目录。
NSString *VGResolveExternalFontForGame(NSString * _Nullable root) {
    if (!root || root.length == 0) return VGAssistResolveFontFilePath(nil);
    NSString *cfgPath = [root stringByAppendingPathComponent:@"vgemu_config.json"];
    if (![[NSFileManager defaultManager] fileExistsAtPath:cfgPath]) return VGAssistResolveFontFilePath(root);
    std::string sroot(root.UTF8String ?: "");
    if (sroot.empty()) return VGAssistResolveFontFilePath(root);
    vgemu::VgemuConfig cfg;
    bool loaded = vgemu::load_vgemu_config(sroot, cfg);
    if (loaded && cfg.text.font_source == "config") {
        std::string resolved;
        std::string err;
        if (vgemu::game_config_resolve_font(cfg, sroot, resolved, &err) && !resolved.empty()) {
            return [NSString stringWithUTF8String:resolved.c_str()];
        }
        return nil; // json 显式指定但文件无效：不以外置覆盖（由桥接层报告诊断并中止启动）
    }
    return VGAssistResolveFontFilePath(root);
}

// VGTextEncodingAssist 原始值 → 规范编码名（跟随游戏/未知 → nil）
NSString *VGEncodingRawNameForValue(NSInteger raw) {
    switch (raw) {
        case 1: return @"UTF-8";
        case 2: return @"GBK";
        case 3: return @"CP932";
        case 4: return @"BIG5";
        case 5: return @"UTF-16LE";
        case 6: return @"GB18030";
        case 7: return @"UTF-16BE";
        default: return nil;
    }
}

} // namespace

// 按 root 计算并应用 iOS 字形回退字体选项（CoreText 光栅；游戏内显式字体始终优先）。
//   全局：vgemu.setting.fontPreset 0..3；vgemu.setting.chineseFont；vgemu.setting.glyphSmoothing 0..2
//   每游戏：vgemu.game.fontAssist.<root> 0=跟随游戏（沿用全局回退）/ 1=跟随全局 / 2=MS Gothic→1 / 3=MS Mincho→2 / 4=中文字体→3
extern "C" void VGApplyFontSettingsForRoot(NSString * _Nullable root) {
    NSUserDefaults *defaults = [NSUserDefaults standardUserDefaults];
    NSString *font = VGTrimmed([defaults stringForKey:@"vgemu.setting.chineseFont"], 64);
    if (!font) font = @"苹方-简";
    NSInteger preset = [defaults objectForKey:@"vgemu.setting.fontPreset"]
        ? [defaults integerForKey:@"vgemu.setting.fontPreset"] : 0;
    if (preset < 0 || preset > 3) preset = 0;
    NSInteger smoothing = [defaults objectForKey:@"vgemu.setting.glyphSmoothing"]
        ? [defaults integerForKey:@"vgemu.setting.glyphSmoothing"] : 0;
    if (smoothing < 0 || smoothing > 2) smoothing = 0;
    if (root && root.length > 0) {
        NSString *key = [@"vgemu.game.fontAssist." stringByAppendingString:root];
        if ([defaults objectForKey:key]) {
            NSInteger assist = [defaults integerForKey:key];
            // 与 AppSettings.swift VGFontAssist 原始值对应：2=MS Gothic→1；3=MS Mincho→2；4=中文字体→3。
            // 0=跟随游戏 / 1=跟随全局：沿用全局外置方案（preset 可为 0=不干预；游戏显式字体仍优先）。
            if (assist == 2) preset = 1;
            else if (assist == 3) preset = 2;
            else if (assist == 4) preset = 3;
        }
    }
    vgemu::set_ios_font_options((int)preset, std::string(font.UTF8String ?: "苹方-简"), (int)smoothing);
    // R8-IOS-14：有效外置字体文件（vgemu_config.json 显式 > 单游戏辅助 > 全局兜底；无/无效 → 空串清除）
    // 交给 CoreText 字形层；与 set_ios_font_options 互不覆盖，加载失败由 GlyphRaster 自动回落 preset/系统链。
    NSString *fontFile = VGResolveExternalFontForGame(root);
    vgemu::set_ios_font_file_path(std::string(fontFile.UTF8String ?: ""));
}

// R6-01 约定：VGEMU_TEXT_ENCODING 接受 UTF-8 / GBK / CP932 / BIG5 / UTF-16LE 等规范名；
// VGEMU_FONT_FILE 接受绝对路径或相对 game root 路径。core 在 load_vgemu_config 时重新读取 getenv，
// 因此必须在 VGGameSession 创建/start 之前设置；仅作为最低优先级兜底（vgemu_config.json/游戏内显式优先）。
// R8：写入前规范化编码名并校验字体文件；非法输入一律 unset（不注入坏值），返回值只统计实际 setenv 的个数。
extern "C" int32_t VGApplyGameAssistEnvironment(NSString * _Nullable encoding, NSString * _Nullable fontFile) {
    int32_t count = 0;
    NSString *normalizedEncoding = VGNormalizedAssistEncoding(encoding);
    if (normalizedEncoding) {
        const char *value = normalizedEncoding.UTF8String;
        if (value && *value) {
            ::setenv("VGEMU_TEXT_ENCODING", value, 1);
            ++count;
        } else {
            ::unsetenv("VGEMU_TEXT_ENCODING");
        }
    } else {
        ::unsetenv("VGEMU_TEXT_ENCODING");
    }
    NSString *validatedFontFile = VGValidatedAssistFontFile(fontFile);
    if (validatedFontFile) {
        const char *value = validatedFontFile.UTF8String;
        if (value && *value) {
            ::setenv("VGEMU_FONT_FILE", value, 1);
            ++count;
        } else {
            ::unsetenv("VGEMU_FONT_FILE");
        }
    } else {
        ::unsetenv("VGEMU_FONT_FILE");
    }
    return count;
}

// R8 新增只读解析接口（供 CoreBridge / 诊断 / 其他 ObjC++ 调用；Swift 若需调用需由头文件声明）：
// 返回该 root 当前生效的外置编码规范名（单游戏 > 全局兜底；nil=跟随游戏/自动检测）。
extern "C" NSString * _Nullable VGAssistResolveEncodingName(NSString * _Nullable root) {
    NSUserDefaults *defaults = [NSUserDefaults standardUserDefaults];
    if (root && root.length > 0) {
        NSString *key = [@"vgemu.game.textEncoding." stringByAppendingString:root];
        if ([defaults objectForKey:key]) {
            NSString *name = VGEncodingRawNameForValue([defaults integerForKey:key]);
            if (name) return name;
        }
    }
    if ([defaults objectForKey:@"vgemu.setting.defaultEncoding"]) {
        return VGEncodingRawNameForValue([defaults integerForKey:@"vgemu.setting.defaultEncoding"]);
    }
    return nil;
}

// 返回该 root 当前生效的外置字体文件绝对路径（单游戏 > 全局兜底；文件缺失/无效时忽略；nil=未设置）。
extern "C" NSString * _Nullable VGAssistResolveFontFilePath(NSString * _Nullable root) {
    NSUserDefaults *defaults = [NSUserDefaults standardUserDefaults];
    if (root && root.length > 0) {
        NSString *key = [@"vgemu.game.fontFile." stringByAppendingString:root];
        NSString *perGame = [defaults stringForKey:key];
        if (perGame.length > 0 && VGAssistFileIsSupportedFont(perGame)) return perGame;
    }
    NSString *global = [defaults stringForKey:@"vgemu.setting.defaultFontFile"];
    if (global.length > 0 && VGAssistFileIsSupportedFont(global)) return global;
    return nil;
}

// 按当前持久化设置解析并写入/清理两个外置 env（返回实际 setenv 个数 0..2）；供桥接层在自定时机重放。
extern "C" int32_t VGApplyResolvedGameAssistEnvironment(NSString * _Nullable root) {
    return VGApplyGameAssistEnvironment(VGAssistResolveEncodingName(root), VGAssistResolveFontFilePath(root));
}

// 当前进程环境中的两个外置 env 快照（日志/诊断用，如 "VGEMU_TEXT_ENCODING=GBK VGEMU_FONT_FILE=unset"）。
extern "C" NSString *VGAssistEnvironmentSnapshot(void) {
    const char *enc = ::getenv("VGEMU_TEXT_ENCODING");
    const char *font = ::getenv("VGEMU_FONT_FILE");
    NSString *encText = (enc && *enc) ? [NSString stringWithUTF8String:enc] : nil;
    NSString *fontText = (font && *font) ? [NSString stringWithUTF8String:font] : nil;
    return [NSString stringWithFormat:@"VGEMU_TEXT_ENCODING=%@ VGEMU_FONT_FILE=%@",
            encText ?: @"unset", fontText ?: @"unset"];
}
