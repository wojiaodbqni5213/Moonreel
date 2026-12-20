// VGEmu iOS — R6-10 每游戏外置辅助桥接：启动前 env 通道 + 按 root 的 iOS 字形回退字体
// 本文件不修改 core；环境变量按 R6-01 game_config 约定读取（引擎未接入时仅保留记录，不影响启动）。
#import "CoreBridge.h"

#include <stdlib.h>
#include <string>

#include "GlyphRaster.h"

extern "C" void VGApplyFontSettingsForRoot(NSString * _Nullable root) {
    NSUserDefaults *defaults = [NSUserDefaults standardUserDefaults];
    NSString *font = [defaults stringForKey:@"vgemu.setting.chineseFont"];
    if (!font || font.length == 0) font = @"苹方-简";
    NSInteger preset = [defaults objectForKey:@"vgemu.setting.fontPreset"]
        ? [defaults integerForKey:@"vgemu.setting.fontPreset"] : 0;
    NSInteger smoothing = [defaults objectForKey:@"vgemu.setting.glyphSmoothing"]
        ? [defaults integerForKey:@"vgemu.setting.glyphSmoothing"] : 0;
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
}

// R6-01 约定：VGEMU_TEXT_ENCODING 接受 UTF-8 / GBK / CP932 / BIG5 / UTF-16LE 等规范名；
// VGEMU_FONT_FILE 接受绝对路径或相对 game root 路径。core 在 load_vgemu_config 时重新读取 getenv，
// 因此必须在 VGGameSession 创建/start 之前设置；仅作为最低优先级兜底（vgemu_config.json/游戏内显式优先）。
extern "C" int32_t VGApplyGameAssistEnvironment(NSString * _Nullable encoding, NSString * _Nullable fontFile) {
    int32_t count = 0;
    if (encoding && encoding.length > 0) {
        const char *value = encoding.UTF8String;
        if (value && *value) {
            ::setenv("VGEMU_TEXT_ENCODING", value, 1);
            ++count;
        }
    } else {
        ::unsetenv("VGEMU_TEXT_ENCODING");
    }
    if (fontFile && fontFile.length > 0) {
        const char *value = fontFile.UTF8String;
        if (value && *value) {
            ::setenv("VGEMU_FONT_FILE", value, 1);
            ++count;
        }
    } else {
        ::unsetenv("VGEMU_FONT_FILE");
    }
    return count;
}
