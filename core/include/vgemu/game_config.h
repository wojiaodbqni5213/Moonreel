// VGEmu core — per-game 外部配置 vgemu_config.json（text.encoding / text.font_file）
//
// 设计目标（与 hitode / Aether 的 per-game text settings 范式对齐）：
//   - 用户对每个游戏单独显式指定文本编码与字体；**非空用户选择优先于任何自动检测**（BOM/字节启发/评分）。
//   - 配置文件放在游戏根目录 `vgemu_config.json`（只读；不写游戏目录）。缺失 = 全部沿用引擎自动行为。
//   - 解码一律走严格路径：非法序列/截断字符/孤立代理 → 报错，绝不输出替换符或悄悄回退到别的编码。
//
// 文件格式（UTF-8 JSON，≤ 1 MiB；未知字段忽略以保持向前兼容）：
//   {
//     "text": {
//       "encoding": "GBK",                              // "" 或 "auto" = 自动检测
//       "font_file": "fonts/SourceHanSansCN.otf"        // "" = 不覆盖；相对游戏根目录
//     }
//   }
//   encoding 接受：UTF-8 | UTF-16LE | UTF-16BE | GBK | GB18030 | CP932 | BIG5（及常见别名，见 text_encoding_from_name）。
//   font_file 校验：相对路径（拒绝绝对路径/盘符/'..'）、普通文件、1 B..32 MiB、TTF/OTF/TTC 字体魔数。
//   配置非法（JSON 错误、未知编码名、字体不存在/非法）→ load_vgemu_config 返回 false 且 error 给出诊断；
//   引擎应按 Aether 范式报告诊断并停止原生启动，而不是悄悄忽略。
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "vgemu/overlay.h"

namespace vgemu {

constexpr size_t kVgemuConfigMaxBytes = 1u << 20;           // 1 MiB
constexpr uint64_t kVgemuFontMaxBytes = 32ull << 20;        // 32 MiB

struct GameTextSettings {
    std::string encoding_name;                       // 规范编码名（如 "GBK"）；空 = 自动
    TextEncoding encoding = TextEncoding::Unknown;   // Unknown = 自动检测
    std::string font_file;                           // 规范化相对路径（UTF-8，'/' 分隔）；空 = 未配置
    bool has_encoding = false;                       // 用户显式指定了具体编码
    bool has_font_file = false;                      // 用户显式指定了字体文件
};

struct VgemuConfig {
    bool present = false;   // vgemu_config.json 存在并成功解析
    bool valid = true;      // 内容合法；false 时 error 非空
    std::string path;       // 实际读取的配置文件路径（或内存解析时的 "<memory>"）
    GameTextSettings text;
    std::string error;      // 诊断信息（含 JSON 位置 / 字段名）
};

// 读取 GAME_ROOT/vgemu_config.json：
//   文件不存在 → true，out.present=false（默认自动行为）
//   成功        → true，out.present=true, out.valid=true
//   读取/解析/校验失败 → false，out.error 给出诊断（out.present 表示文件是否存在）
bool load_vgemu_config(const std::string& game_root, VgemuConfig& out);

// 从内存 JSON 解析并按 game_root 校验（game_root 为空字符串时仅做语法/字段校验，不检查字体磁盘存在性）。
bool parse_vgemu_config_json(const std::string& json, const std::string& game_root, VgemuConfig& out);

// 首选编码：用户显式配置 → 该具体编码；否则 TextEncoding::Unknown（自动严格检测）。
TextEncoding game_config_preferred_encoding(const VgemuConfig& cfg);

// 按 per-game 配置严格解码文本：
//   - 用户 encoding 非空：只按该编码严格解码；失败即 false（err 含编码名与原因，不回退）。
//   - 未配置/auto：严格自动检测 + 严格解码。
//   - 配置本身非法（valid=false）→ false（err = cfg.error）。
bool game_config_decode_text(const VgemuConfig& cfg, const uint8_t* bytes, size_t size,
                             std::string& out_utf8, TextEncoding* used = nullptr, std::string* err = nullptr);

// 解析 font_file 的磁盘路径（game_root + '/' + font_file）并重新校验（存在/普通文件/大小/字体魔数）。
// 未配置字体 → false，err = "no font_file configured"。
bool game_config_resolve_font(const VgemuConfig& cfg, const std::string& game_root,
                              std::string& out_path, std::string* err = nullptr);

// 供引擎启动时自检：检查字体文件头是否像 TTF/OTF/TTC（0x00010000 / 'OTTO' / 'ttcf' / 'true' / 'typ1'）。
bool is_supported_font_file(const std::string& path, std::string* err = nullptr);

}  // namespace vgemu
