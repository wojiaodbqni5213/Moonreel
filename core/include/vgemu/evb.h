// VGEmu core — Enigma Virtual Box (EVB) 容器只读解析（补丁包/封装 exe 的虚拟文件系统）
//
// 用途：玩家自带的汉化/机翻补丁常以 Enigma Virtual Box 打包成两类文件：
//   1) 外部包（如 kamikimi_ex.chs，文件头即 "EVB\0"）；
//   2) 被 EVB 封装的 exe（PE 含 .enigma1/.enigma2 节，EVB 树位于节内）。
// 本模块只读解析 EVB 的虚拟文件系统目录树并按需读取文件内容；不解包到磁盘、不修改游戏目录、
// 不恢复 PE、不涉及任何保护/授权绕过（只读取补丁容器内层文件列表 + 数据）。
//
// 容器布局（由开源 evbunpack（MIT）参考实现与真实样本核对）：
//   [u32? magic "EVB\0"] 2 字节对齐无要求，可为文件内首次出现位置（PE: .enigma1 内）
//   magic+0x00: 64 字节打包头（"EVB\0" + u32 0x40 + 49 字节其他字段 + u32 ...）
//   magic+0x40: 16 字节主节点：u32 main_size; 8 字节；u32 top_objects
//   节点流从 magic+0x4F 开始（主节点读取 16 字节后回退 1 字节，与 evbunpack pe_external_tree 一致）：
//     header_node(16B): u32 size; 8B; u32 objects_count
//     named_node: UTF-16LE 名称，u16 0 结尾；随后 1 字节 type（2=文件, 3=目录；其他=终止/不支持）
//       文件: 53 字节可选块（+2: u32 original_size；+49: u32 stored_size；其余为时间/句柄字段，忽略）
//       目录: 跳过 25 字节，随后 objects_count 个子节点按前序（深度优先）连续存放
//     文件数据区起点 = magic + 0x40 + 16 + main_size - 12；按节点流顺序依次紧邻（仅在需要读取时访问）。
//   文件存储：
//     original_size == stored_size → 原样字节；
//     original_size != stored_size → aPLib 分块压缩：
//        [u32 block_size][u32 pad] 后为 block_size-8 字节分块表；表内每 12 字节 3 个 u32 的第 1 个为
//        该块压缩长度（最后一块可能只有 8 字节）；压缩数据从 offset+block_size 起逐块 aPLib 解压，
//        拼接后长度必须等于 original_size。
//
// 说明：
//   - 64 位小端；对越界偏移/尺寸、非法 UTF-16、解压溢出/截断均报错而不崩溃；单文件解压上限由 original_size 约束。
//   - 路径一律以 '/' 分隔、相对容器根（例如 "data/scenario/00_01.ks"、"g00/_mj_SE30_0011.g01"），
//     "%DEFAULT FOLDER%" 根目录名不进入虚拟路径。
//   - 接入 OverlaySource 后，高优先级 EVB 层即成为补丁覆盖层（只读，见 evb_mount）。
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "vgemu/overlay.h"

namespace vgemu {

struct EvbEntry {
    std::string name;            // 虚拟路径（UTF-8，'/' 分隔，无前导 '/'）
    uint64_t original_size = 0;  // 解压后大小
    uint64_t stored_size = 0;    // 容器内实际存储字节数
    uint64_t data_offset = 0;    // 存储数据在容器文件中的绝对偏移
    uint64_t node_offset = 0;    // 该文件节点记录在容器中的偏移（审计用）
    bool compressed = false;     // true = aPLib 分块压缩（stored != original）
};

struct EvbInfo {
    std::string path;
    uint64_t file_size = 0;
    uint64_t magic_offset = 0;   // EVB\0 在文件中的偏移（外部包通常为 0；封装 exe 在 .enigma1 内）
    uint32_t header_field = 0;   // magic+4 的 u32（常见 0x40）
    uint32_t top_objects = 0;    // 主节点 objects_count
    uint64_t table_end = 0;      // 目录树解析结束位置
    uint64_t data_start = 0;     // 文件数据区起点
    uint64_t data_end = 0;       // 各文件 stored 区段累计结束位置
    uint32_t folder_count = 0;   // 目录节点数
    bool tree_truncated = false; // 目录树在文件尾/未知节点处提前结束（仍保留已解析条目）
    std::string tree_note;       // 提前结束/未知节点说明（审计诊断）
};

// aPLib 原始流解压（aPLib 1.x by Jørgen Ibsen；算法移植自公开的 Python 实现/原 C 源码）。
// max_out == 0 表示仅以 1 GiB 硬上限保护；成功时 out 为解压结果。
bool aplib_decompress(const uint8_t* src, size_t src_size, std::vector<uint8_t>& out,
                      size_t max_out = 0, std::string* err = nullptr);

// 扫描文件中首个 "EVB\0" 魔数偏移；未找到返回 false（err 说明）。
bool evb_find_magic(const std::string& path, uint64_t& offset, std::string* err = nullptr);

class EvbArchive {
public:
    EvbArchive();
    ~EvbArchive();
    EvbArchive(const EvbArchive&) = delete;
    EvbArchive& operator=(const EvbArchive&) = delete;

    // 只读打开并解析 EVB 目录树（不读取文件内容）。找不到魔数/格式损坏/节点越界 → false + err。
    // 注意：若 EVB 仅包含注册表/配置节点（例如某些封装 exe，文件放在同名 .chs 外部包里），
    // open 成功但 entries() 为空，info().tree_note 会说明。
    bool open(const std::string& path, std::string* err = nullptr);
    void close();
    bool is_open() const;
    const std::string& path() const;
    const EvbInfo& info() const;

    size_t size() const;
    const std::vector<EvbEntry>& entries() const;

    // 忽略 ASCII 大小写、'/' 与 '\\' 等价查找；找不到返回 -1。
    int find(const std::string& name) const;
    // 读取第 index 个条目（未压缩直接读；压缩则逐块 aPLib 解压并校验长度）。
    bool read(size_t index, std::vector<uint8_t>& out, std::string* err = nullptr) const;
    bool read_by_name(const std::string& name, std::vector<uint8_t>& out, std::string* err = nullptr) const;

    struct Impl;
private:
    std::unique_ptr<Impl> impl_;
};

std::shared_ptr<EvbArchive> evb_open_shared(const std::string& path, std::string* err = nullptr);

// 为已打开的 EVB 生成 OverlayEntry 列表（回调共享持有 archive，不落盘）。
std::vector<OverlayEntry> evb_overlay_entries(const std::shared_ptr<EvbArchive>& archive);

// 便捷：把 EVB 作为一层注册进 OverlaySource（name 如 "evb_patch"，priority 越大越优先，例如 200/201）。
bool evb_mount(const std::shared_ptr<EvbArchive>& archive, OverlaySource& overlay,
               const std::string& layer_name, int priority, std::string* err = nullptr);

}  // namespace vgemu
