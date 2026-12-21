#pragma once

#include <array>
#include <unordered_map>
#include "vgemu/engine.h"
#include "vgemu/pb3.h"

namespace vgemu::siglus {

using Bytes = std::vector<uint8_t>;
using Key = std::array<uint8_t, 16>;
extern const Key rewrite_key, stella_key, tsukikana_key, ssr_key, ysyy_key;
// 内置已知密钥表（Rewrite+、終のステラ、在月之彼岸邂逅、月彼 SSR、银色遥远）；key.toml 优先。
const std::vector<Key>& builtin_keys();
uint16_t le16(const uint8_t* b);
uint32_t le32(const uint8_t* b);
std::string lower_ascii(std::string s);
std::string utf16le(const uint8_t* p, size_t units, uint16_t xor_mask = 0);
bool read_key(const GameSource& src, Key& key);
bool config(const GameSource& src, const Key& key, std::string& out);

struct Scene {
    Bytes code;
    std::vector<std::string> strings;
    std::vector<uint32_t> labels, zlabels, flag_lines;
};
struct Archive {
    bool open(Bytes bytes);
    bool has(const std::string& name) const;
    bool scene(const std::string& name, const Key& key, Scene& out) const;
    // 该归档是否真正用 16 字节 EXE 密钥加密场景代码（header[22] 非 0 且 header[21] 非 0）。
    bool keyed() const { return header[22] != 0 && header[21] != 0; }
    // 用候选密钥试解少量场景以校验（长度头/解压/场景头一致性），不需要完整执行。
    bool probe_key(const Key& key) const;
    const std::string& name_at(size_t i) const;
    size_t scene_count() const { return order.size(); }
    // 存档包级用户命令表（inc_cmd）：名称为 "$$xxx"，目标为 (场景号, 代码偏移)。
    size_t inc_cmd_count() const { return inc_cmds.size(); }
    const std::string& cmd_name(size_t i) const;
    bool inc_cmd_target(size_t i, int32_t& scene_no, int32_t& offset) const;
    bool scene_by_index(size_t i, const Key& key, Scene& out) const;
private:
    Bytes packed;
    std::array<uint32_t, 23> header{};
    std::unordered_map<std::string, uint32_t> ids;
    std::vector<std::string> order;
    std::vector<std::string> cmd_names;
    std::vector<std::pair<int32_t, int32_t>> inc_cmds;
};
struct G00Cut {
    Image image;
    int cx = 0, cy = 0, x = 0, y = 0;
};
bool g00(Bytes data, uint32_t index, G00Cut& out);
// 页级解码：type 2（多 cut 图集，如 _mj_SE30_/SE75_ 位图字形页）解压一次后可快速抽取任意 cut；
// 其它类型保留原始字节，g00_cut 回退到 g00()。
struct G00Page {
    int type = -1;
    int w = 0, h = 0;
    uint32_t cut_count = 0;
    Bytes raw;
    Bytes plain;
};
bool g00_open(Bytes data, G00Page& out);
bool g00_cut(const G00Page& page, uint32_t index, G00Cut& out);

}  // namespace vgemu::siglus
