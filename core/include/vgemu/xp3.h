// VGEmu core — XP3 归档（KiriKiri 引擎资源包）读取
// 格式参考 GARbro ArcFormats/KiriKiri/ArcXP3.cs：
//   magic "XP3\r\n \n\x1a\x8b\x67\x01"（11 字节）→ i64 目录偏移（相对 base）
//   目录处：u8 类型（0=未压缩头，1=zlib 压缩头）+ 长度字段；条目流为 [u32 签名][i64 长度][数据]
//   签名 "File"：子段 "info"（加密标志/解压大小/压缩大小/UTF-16LE 名称）、"segm"（段表：压缩标志/偏移/大小/打包大小）、"adlr"（hash）
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace vgemu {

struct Xp3Segment {
    bool compressed = false;
    uint64_t offset = 0;       // 绝对文件偏移
    uint64_t size = 0;         // 解压后大小
    uint64_t packed_size = 0;  // 存储大小
};

struct Xp3Entry {
    std::string name;  // UTF-8，'/' 分隔
    uint64_t size = 0;         // 解压后总大小
    bool encrypted = false;    // 条目被游戏自定义加密（不支持）
    uint32_t hash = 0;
    std::vector<Xp3Segment> segments;
    // Hxv4/CxdecV2：load_hxv4_keys() 解密映射表后填充
    bool hxv4_protected = false;  // 内容经过 FilterState XOR
    uint64_t hxv4_key = 0;        // 该条目的过滤器 key
    std::string hxv4_hash;        // BLAKE2s-256(UTF16LE(逻辑文件名+盐)) 小写十六进制
};

// Wamsoft Hxv4 / CxdecV2（KrkrZ 加密归档）的索引附加信息：
//   Hxv4 块为 14 字节描述符：u64 payload_offset + u32 payload_size + u16 flags（bit0 = open_flag），
//   负载为 XChaCha20-Poly1305 加密的「域名哈希 + 文件名哈希 + 条目序号 + 过滤器 key」映射表。
//   此类归档条目名一律是占位名 U+5000+i（entry 1 可能字面为 "startup.tjs"）。
struct Xp3Hxv4Info {
    bool present = false;
    uint64_t payload_offset = 0;
    uint32_t payload_size = 0;
    uint16_t flags = 0;
};

class Xp3Archive {
public:
    Xp3Archive();
    ~Xp3Archive();
    Xp3Archive(const Xp3Archive&) = delete;
    Xp3Archive& operator=(const Xp3Archive&) = delete;

    bool open(const std::string& path, std::string* err = nullptr);
    void close();
    bool is_open() const;
    const std::string& path() const;

    size_t size() const;
    const std::vector<Xp3Entry>& entries() const;

    // 忽略大小写、'/' 分隔查找，找不到返回 -1
    int find(const std::string& name) const;
    bool read(size_t index, std::vector<uint8_t>& out, std::string* err = nullptr) const;
    bool read_by_name(const std::string& name, std::vector<uint8_t>& out, std::string* err = nullptr) const;

    // Hxv4/CxdecV2 保护归档（只识别容器结构；映射表未解密时无法按真实文件名取条目）
    bool is_hxv4() const;
    const Xp3Hxv4Info& hxv4() const;
    // Hxv4 的条目序号基准：entry 1 字面为 "startup.tjs" 时为 1，否则 0（映射表记录序号 → 条目序号需 +base）
    int hxv4_entry_base() const;

    // 加载 Hxv4 密钥程序（cxdec-hxv4-static-analysis 的 FilterManagerDerive 生成的 drip_program.json）。
    // 成功后解密 Hxv4 映射表：给条目填充 hxv4_protected/hxv4_key/hxv4_hash，且 read() 会自动做过滤器 XOR。
    bool load_hxv4_keys(const std::string& drip_json_path, std::string* err = nullptr);
    // 可选：加载档名对照表（每行 "<64位小写hex>:<真实文件名>"），把 hxv4_hash 对应的条目改回真实名
    size_t load_hxv4_names(const std::string& names_lst_path);
    bool hxv4_decrypted() const;
    size_t hxv4_protected_count() const;

private:
    struct Impl;
    Impl* impl_;
};

bool is_xp3_archive(const std::string& path);

}  // namespace vgemu
