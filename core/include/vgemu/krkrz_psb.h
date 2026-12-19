// VGEmu core — KrkrZ PSB (FreeMote/M2 PSB v3/v4) 最小解析器
// 参考 out/net/hxv4src/psb.py（hktkqj/cxdec-hxv4-static-analysis）与 FreeMoteToolkit 格式：
//   file = 'PSB\0' + u16 version + u16 flags + 8×u32 段位移
//   值编码：tagged binary（int 0x04..0x0C / packed-int-array 0x0D..0x14 / string-ref 0x15..0x18 /
//   resource-ref 0x19..0x1C / float 0x1D..0x1F / list 0x20 / dict 0x21）
// 用途：解析 *.txt.scn 场景（{name, scenes:[{label, lines, texts, spCount, title}]}），
//       lines/texts 为 Wamsoft 场景 VM 的指令/文本序列。
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace vgemu {

struct KrkrzPsbValue;

// 变体值：null/bool/int/double/string/list/dict
struct KrkrzPsbValue {
    enum class Type { Null, Bool, Int, Double, String, List, Dict, Resource };
    Type type = Type::Null;
    bool b = false;
    int64_t i = 0;
    double d = 0.0;
    std::string s;
    std::vector<KrkrzPsbValue> list;
    std::vector<std::pair<std::string, KrkrzPsbValue>> dict;  // 保持插入顺序

    bool is_null() const { return type == Type::Null; }
    bool is_dict() const { return type == Type::Dict; }
    bool is_list() const { return type == Type::List; }
    bool is_string() const { return type == Type::String; }
    bool is_number() const { return type == Type::Int || type == Type::Double; }
    int64_t as_int(int64_t def = 0) const { return type == Type::Int ? i : (type == Type::Double ? (int64_t)d : def); }
    double as_double(double def = 0.0) const { return type == Type::Double ? d : (type == Type::Int ? (double)i : def); }
    const std::string& as_string() const { return s; }

    const KrkrzPsbValue* find(const std::string& key) const {
        if (type != Type::Dict) return nullptr;
        for (const auto& kv : dict)
            if (kv.first == key) return &kv.second;
        return nullptr;
    }
};

class KrkrzPsb {
public:
    KrkrzPsb();
    ~KrkrzPsb();
    KrkrzPsb(const KrkrzPsb&) = delete;
    KrkrzPsb& operator=(const KrkrzPsb&) = delete;

    // 解析完整 PSB 文件字节；失败返回 false（err 给出原因）
    bool parse(const uint8_t* data, size_t size, std::string* err = nullptr);

    const KrkrzPsbValue& root() const { return *root_; }

    // 资源表：index → (offset, length)（相对 chunk data 段）
    size_t resource_count() const { return res_offs_.size(); }
    bool resource(size_t index, size_t* offset, size_t* length) const;
    // 取资源字节（PSB 文件内嵌资源，如图像）
    bool resource_bytes(size_t index, std::vector<uint8_t>& out) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::unique_ptr<KrkrzPsbValue> root_;
    std::vector<uint64_t> res_offs_;
    std::vector<uint64_t> res_lens_;
    const uint8_t* data_ = nullptr;
    size_t size_ = 0;
    uint64_t chunk_data_base_ = 0;
};

}  // namespace vgemu
