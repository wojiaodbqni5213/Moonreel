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

private:
    struct Impl;
    Impl* impl_;
};

bool is_xp3_archive(const std::string& path);

}  // namespace vgemu
