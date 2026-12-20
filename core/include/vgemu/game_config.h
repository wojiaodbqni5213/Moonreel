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
//
// 外置辅助通道（R6-01，最低优先级，可供 iOS/桌面壳在启动游戏前 setenv）：
//   VGEMU_TEXT_ENCODING = "UTF-8" | "UTF-16LE" | "UTF-16BE" | "GBK" | "GB18030" | "CP932" | "BIG5"（及别名）
//   VGEMU_FONT_FILE     = 字体文件绝对路径，或相对 game_root 的相对路径（TTF/OTF/TTC，1 B..32 MiB）
//   优先级：vgemu_config.json 显式字段（游戏内/文件） > 环境变量（外置辅助） > 自动检测（BOM/严格检测）。
//   - env 仅当 vgemu_config.json 未显式设置对应字段时才生效；json 已设置时 env 被忽略并记 note。
//   - env 为空串/"auto"（编码）或空串（字体）视为未设置；非法值被忽略并记日志/note，不影响启动。
//   - load_vgemu_config() 每次调用都重新读取 getenv（无缓存），因此 setenv/unsetenv 时序即时生效。
//   - 日志：VgemuConfig::notes 收集诊断；默认写 stderr("[vgemu_config] ...")，可用 game_config_set_log_sink 接管。
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "vgemu/overlay.h"

namespace vgemu {

constexpr size_t kVgemuConfigMaxBytes = 1u << 20;           // 1 MiB
constexpr uint64_t kVgemuFontMaxBytes = 32ull << 20;        // 32 MiB
constexpr const char* kVgemuEnvTextEncoding = "VGEMU_TEXT_ENCODING";  // 外置辅助编码（最低优先级）
constexpr const char* kVgemuEnvFontFile = "VGEMU_FONT_FILE";          // 外置辅助字体（最低优先级）

struct GameTextSettings {
    std::string encoding_name;                       // 规范编码名（如 "GBK"）；空 = 自动
    TextEncoding encoding = TextEncoding::Unknown;   // Unknown = 自动检测
    std::string font_file;                           // 配置文件: 规范化相对路径；env: 原始值；空 = 未配置
    bool has_encoding = false;                       // 用户显式指定了具体编码（json 或 env）
    bool has_font_file = false;                      // 用户显式指定了字体文件（json 或 env）
    std::string encoding_source = "auto";            // "auto" | "config" | "env"
    std::string font_source = "none";                // "none" | "config" | "env"
    std::string font_path;                           // 已解析并校验通过的字体磁盘路径（空 = 无）
};

struct VgemuConfig {
    bool present = false;   // vgemu_config.json 存在并成功解析
    bool valid = true;      // 内容合法；false 时 error 非空
    std::string path;       // 实际读取的配置文件路径（或内存解析时的 "<memory>"）
    GameTextSettings text;
    std::string error;      // 诊断信息（含 JSON 位置 / 字段名）
    std::vector<std::string> notes;  // 外置 env 通道等诊断日志（无效值忽略/被 json 覆盖等）
};

// 外置辅助 env 通道快照（默认由 game_config_env_from_process() 读取进程环境 getenv）。
struct GameConfigEnv {
    std::string text_encoding;  // VGEMU_TEXT_ENCODING 原始值（未设置/空）
    std::string font_file;      // VGEMU_FONT_FILE 原始值（未设置/空）
};

// 读取进程环境变量 VGEMU_TEXT_ENCODING / VGEMU_FONT_FILE（每次调用实时 getenv，无缓存）。
GameConfigEnv game_config_env_from_process();

// 日志接收器（默认写 stderr；传入空 function 恢复默认）。线程安全（简单互斥）。
using GameConfigLogSink = std::function<void(const std::string& line)>;
void game_config_set_log_sink(GameConfigLogSink sink);

// 读取 GAME_ROOT/vgemu_config.json，再按最低优先级合并外置 env 辅助通道（env == nullptr 时读进程 getenv）：
//   文件不存在 → true，out.present=false（后续 env 仍可生效 → encoding_source="env" 等）
//   成功        → true，out.present=true, out.valid=true
//   读取/解析/校验失败 → false，out.error 给出诊断（out.present 表示文件是否存在；此时不应用 env）
//   env 无效值 → 忽略 + notes 记录，不影响返回值
bool load_vgemu_config(const std::string& game_root, VgemuConfig& out, const GameConfigEnv* env = nullptr);

// 仅把 env 辅助通道合并进已解析的 cfg（json 显式字段优先；game_root 用于解析相对字体路径）。
// 供已自行解析 json 的调用方（parse_vgemu_config_json）补上 env 通道；可重复调用（幂等）。
void apply_game_config_env(VgemuConfig& cfg, const std::string& game_root, const GameConfigEnv& env);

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

// 解析字体文件的磁盘路径并重新校验（存在/普通文件/大小/字体魔数）。
// vgemu_config.json 来源：game_root + '/' + font_file；env 来源：绝对路径原样，相对路径 game_root + '/' + 值。
// 未配置字体 → false，err = "no font_file configured"。
bool game_config_resolve_font(const VgemuConfig& cfg, const std::string& game_root,
                              std::string& out_path, std::string* err = nullptr);

// 供引擎启动时自检：检查字体文件头是否像 TTF/OTF/TTC（0x00010000 / 'OTTO' / 'ttcf' / 'true' / 'typ1'）。
bool is_supported_font_file(const std::string& path, std::string* err = nullptr);

}  // namespace vgemu
