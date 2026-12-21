#pragma once

#include <string>

#include "vgemu/cmvs_render.h"
#include "vgemu/krkr_host.h"
#include "vgemu/soft_surface.h"
#include "vgemu/siglus_engine.h"

namespace vgemu {

// iOS 字形光栅器（CoreText，R8）：
//  - 统一 CoreText 单字形光栅（CTFontGetGlyphsForCharacters + CTFontDrawGlyphs，整数笔位、关闭亚像素定位）
//  - 显式 CJK 回退链：日文 Hiragino Sans / 中文苹方-简（PingFang SC）/ 宋体 / 黑体 / 系统 ja、zh-Hans / Apple Symbols
//  - 外置 TTF/OTF/TTC 字体文件（CTFontManagerRegisterFontsForURL 进程级注册，多 face 取全部描述符）
//  - 线程安全：全部回调与设置 API 由同一递归互斥锁串行化；CF 字体链与字形位图按 generation 缓存
//  - 缺字/回退/外置字体加载结果写日志（stderr + Documents/vgemu.log，行前缀 "[ios.font]"）

// iOS 字形光栅器：CMVS（CP932 / 汉化映射表 / GBK 字符码 → size+4 方形覆盖度位图，2px 边距，顶向下）
GlyphRaster make_ios_glyph_raster();

// iOS KiriKiri 字形光栅器：CoreText 按 Font.face/字号/粗斜体把 Unicode 码点画成紧致包围盒覆盖度位图
KrkrGlyphRaster make_ios_krkr_glyph_raster();

// iOS ONS / TyranoScript / 其它 SoftGlyphRaster 引擎共用：CoreText 按 Unicode 码点画成覆盖度位图（2px 边距）
SoftGlyphRaster make_ios_soft_glyph_raster();

// iOS Siglus 字形光栅器：CoreText 按 face_utf8 选真实中文字体（字体切换在画面上有可见差异）
SiglusFontRaster make_ios_siglus_font_raster();

// ---------------------------------------------------------------------------
// 外置辅助字体设置（仅作映射/回退；游戏内显式字体优先；不写游戏目录）
// ---------------------------------------------------------------------------

// 字体方案 + 平滑：
//   preset 0 跟随游戏（日文 Hiragino Sans；CMVS 中文模式/汉化映射用苹方-简；有外置字体文件时外置文件优先）
//   preset 1 MS Gothic → Hiragino Sans W3/W6     preset 2 MS Mincho → Hiragino Mincho ProN W3/W6
//   preset 3 中文字体映射（chinese_font 名称/角色，如 "苹方-简"、"宋体-简"、"楷体-简"；默认苹方-简）
//   smoothing 0 默认（灰度抗锯齿）/ 1 强制开 / 2 强制关（关闭抗锯齿，无抗锯齿二值栅格化）
// 线程安全；可从主线程/渲染线程任意时刻调用。选项值未变化时为无操作（不失效缓存）；
// 变化时递增 generation、清空字体链与字形缓存（下次光栅按新设置重建）。
void set_ios_font_options(int preset, const std::string& chinese_font, int smoothing);

// 外置字体文件（TTF/OTF/TTC 绝对路径；空串 = 清除）。校验普通文件/大小 1B..32MiB/字体魔数，
// 进程级注册后取其全部 face 描述符。失败不抛异常：保持未加载并记日志 `ios.font.file.fail reason=...`，
// 光栅自动回落到 preset/系统回退链。
// 生效范围（全局进程级，iOS 单会话；换游戏时重设或清空）：
//   - 无明确游戏字体的路径（Soft 全部 / CMVS / 空 face 的 Krkr/Siglus）→ 外置文件为首选主字体；
//   - Krkr/Siglus 的通用 Windows 默认字体名（MS Gothic、MS Mincho、Meiryo、SimHei、微软雅黑、宋体…）→ 外置文件覆盖其映射结果；
//   - 可在 iOS 原生解析的明确字体名（如 "Hiragino Sans"）→ 游戏字体优先，外置文件作为缺字时第一回退；
//   - preset(1..3) 在外置文件未加载时生效；两者同时存在时顺序为 外置文件 → preset → 语言默认。
// 线程安全；同一路径重复调用为无操作（不重载、不失效缓存）。
void set_ios_font_file_path(const std::string& path);

// 查询外置字体状态：当前配置路径 / 是否已成功加载 / 已加载主 face 的 PostScript 名（未加载为空串）。线程安全。
std::string ios_font_file_path();
bool ios_font_file_loaded();
std::string ios_font_file_name();

// 桥接便捷入口：按 core game_config 规则为该游戏解析外置字体并注入。
// 内部调用 load_vgemu_config(game_root, cfg)（vgemu_config.json 优先，其次进程环境 VGEMU_FONT_FILE）
// 与 game_config_resolve_font(cfg, game_root, out, &err)；成功 → set_ios_font_file_path(out) 并返回 true；
// 未配置或非法 → 清除外置字体并返回 false（原因写日志 `ios.font.game resolved=0 ...`）。不写游戏目录。
// 建议调用时机：每个游戏会话启动前（VGApplyFontSettingsForRoot(root) 之后、引擎 start 之前）。
bool ios_font_load_for_game(const std::string& game_root);

// 手动清空字体链/字形缓存（设置变化与清理时会自动调用）。线程安全。
void ios_font_clear_caches();

// 诊断单行：`[ios.font] preset=.. smoothing=.. chinese=.. external=loaded|failed|none name=.. faces=..
// chains=.. glyphs=.. glyphBytes=.. hits=.. misses=.. fallbacks=.. missing=.. gen=..`。线程安全。
std::string ios_font_compose_status();

}  // namespace vgemu
