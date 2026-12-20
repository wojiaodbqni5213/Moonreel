// VGEmu core — ChihanaPackerVer2.0 `.chs` 补丁包只读读取（**合成约定 / 未对真实包验证**）
//
// 重要如实声明：
//   本轮在本机 D:/E: 全部游戏目录、仓库与公开来源中均未找到真实的 ChihanaPackerVer2.0 `.chs` 样本，
//   也没有公开的格式规范/解析实现（AetherKiri/Aether 仅在其 bridge/game_hooks/README 提到
//   “BGI mounts the default AlwaysLoad view of ChihanaPackerVer2.0 `.chs` packages”，未公开布局）。
//   因此本模块分两层：
//     1) chihanapack_probe()：只读识别 .chs 实际是什么——真实世界里大量 “.chs” 其实是 EVB 外部包
//        （如献神 kamikimi_ex.chs，EVB\0 魔数，由 evb.h 读取）、BGI ARC20 或其它格式，按魔数分流；
//        仅当头部出现 "ChihanaPacker" 字样但布局不是下述合成约定时，明确返回 unsupported，不猜测、不误读。
//     2) ChihanaPackArchive：解析**本轮自定的最小合成容器约定** "CHSPACK2"（producer 字段标注
//        "ChihanaPackerVer2.0"），用于接口/视图过滤（默认 AlwaysLoad；可选图片模块与全 CG 存档不自动挂载）/
//        自测（chihanapack_build_synthetic 生成夹具）。**不声称与真实 ChihanaPackerVer2.0 包兼容**；
//        将来若有真实样本，应按实测布局替换 ChihanaPackArchive 的解析部分，probe/视图/挂载接口保持不变。
//
// 合成约定 "CHSPACK2"（全部小端；仅 method=0 原样存储 被支持）：
//   Header 64 字节：
//     0x00 char[8]  magic "CHSPACK2"
//     0x08 u32      version = 2
//     0x0C u32      header_size = 0x40
//     0x10 u32      entry_count
//     0x14 u32      entry_table_offset (绝对文件偏移)
//     0x18 u32      string_table_offset
//     0x1C u32      string_table_size
//     0x20 u32      data_offset
//     0x24 u32      flags (0)
//     0x28 char[24] producer "ChihanaPackerVer2.0"（NUL 填充）
//   Entry table: entry_count × 40 字节：
//     u32 name_off (相对 string_table_offset)，u32 view_off (同上)，u32 data_offset (绝对)，
//     u32 stored_size，u32 original_size，u32 method (0=store)，u32 flags，u32 reserved
//   String table: string_table_size 字节，NUL 结尾 UTF-8 字符串。
//   Data: data_offset 起各条目 stored_size 字节（顺序/对齐任意，按绝对偏移引用）。
//   视图（view）：条目所属模块名，默认视图 "AlwaysLoad"；"ImagesOptional" 等可选图片模块与 "AllCGSave"
//   不随默认 view 挂载（与 Aether 对 ChihanaPacker 默认 AlwaysLoad 视图、排除可选图片模块和全 CG 存档的描述一致）。
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "vgemu/overlay.h"

namespace vgemu {

struct ChihanaPackEntry {
    std::string name;          // 虚拟路径（UTF-8，'/' 分隔）
    std::string view;          // 视图/模块名；默认视图为 "AlwaysLoad"
    uint32_t flags = 0;
    uint32_t method = 0;       // 0 = 原样存储
    uint64_t original_size = 0;
    uint64_t stored_size = 0;
    uint64_t data_offset = 0;
    std::string unavailable_reason;  // 非空表示该条目在合成约定中不可寻址/不支持的方法
};

struct ChihanaPackInfo {
    std::string path;
    uint64_t file_size = 0;
    uint32_t version = 0;
    std::string producer;
    uint32_t entry_count = 0;
    uint32_t flags = 0;
};

class ChihanaPackArchive {
public:
    static const char* default_view() { return "AlwaysLoad"; }

    ChihanaPackArchive();
    ~ChihanaPackArchive();
    ChihanaPackArchive(const ChihanaPackArchive&) = delete;
    ChihanaPackArchive& operator=(const ChihanaPackArchive&) = delete;

    // 仅接受 "CHSPACK2" 合成约定头；其它内容（包括头部含 "ChihanaPacker" 但布局未知的真实包）返回 false。
    bool open(const std::string& path, std::string* err = nullptr);
    void close();
    bool is_open() const;
    const ChihanaPackInfo& info() const;
    size_t size() const;
    const std::vector<ChihanaPackEntry>& entries() const;

    // 全部视图名（首次出现顺序，去重）。
    std::vector<std::string> views() const;
    // 指定视图的条目下标（view 为空 → 默认视图 "AlwaysLoad"）。
    std::vector<size_t> entries_in_view(const std::string& view) const;
    // ASCII 大小写不敏感、'/' 与 '\\' 等价；仅返回第一个匹配（任意视图）。找不到 -1。
    int find(const std::string& name) const;
    bool read(size_t index, std::vector<uint8_t>& out, std::string* err = nullptr) const;
    bool read_by_name(const std::string& name, std::vector<uint8_t>& out, std::string* err = nullptr) const;

    struct Impl;
private:
    std::unique_ptr<Impl> impl_;
};

std::shared_ptr<ChihanaPackArchive> chihanapack_open_shared(const std::string& path, std::string* err = nullptr);

// 为已打开归档生成某视图（默认 "AlwaysLoad"）的 OverlayEntry 列表（回调共享持有 archive，不落盘）。
// include_optional == false（默认）只取 AlwaysLoad 视图；true 时取所有视图条目。
std::vector<OverlayEntry> chihanapack_overlay_entries(const std::shared_ptr<ChihanaPackArchive>& archive,
                                                      const std::string& view = std::string(),
                                                      bool include_optional = false);

// 便捷：把 ChihanaPack 的默认视图（或指定 view）作为只读层注册进 OverlaySource。
bool chihanapack_mount(const std::shared_ptr<ChihanaPackArchive>& archive, OverlaySource& overlay,
                       const std::string& layer_name, int priority, const std::string& view = std::string(),
                       std::string* err = nullptr);

// 只读探测 .chs 实际容器类型（按魔数/头部字节，不依赖扩展名）：
//   "evb"（EVB\0 魔数 → 请用 evb.h，如献神 kamikimi_ex.chs）
//   "chihanapack-synthetic"（CHSPACK2，本模块合成约定）
//   "bgi-arc20"（"BURIKO ARC20"，BGI 原生归档）
//   "chihanapacker-unrecognized-layout"（头部含 ChihanaPacker 字样但非上述可解析布局 → 不支持，不猜测）
//   "not-found"（文件不可读）或 "unknown"
std::string chihanapack_probe(const std::string& path);

// 合成夹具构造（自测用）：把给定条目（name/view/data/flags）打包成 CHSPACK2 字节；不接触游戏目录。
struct ChihanaPackBuildEntry {
    std::string name;
    std::string view;  // 空 → "AlwaysLoad"
    std::vector<uint8_t> data;
    uint32_t flags = 0;
};
bool chihanapack_build_synthetic(const std::vector<ChihanaPackBuildEntry>& entries,
                                 std::vector<uint8_t>& out, std::string* err = nullptr);

}  // namespace vgemu
