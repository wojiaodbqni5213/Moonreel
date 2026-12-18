// VGEmu core — Artemis Engine PFS (PF6 / PF8) 归档读取
// 格式参考 frelixir/pfs_rs (pf8 crate)、liulifox233/pfs_unpacker、jhq223/pfs_rs：
//   magic 'pf6'/'pf8' | index_size u32 @0x03（从 0x07 起算） | index_count u32 @0x07
//   entries[]: name_len u32, name(\0 结尾), 4 zero bytes, offset u32, size u32
//   PF8 加密：key = SHA1(data[0x07 .. 0x07+index_size])（20 字节）
//             文件数据 XOR key[i % 20]（i 为文件内偏移）；文件名含 mp4/flv 的条目不加密
#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace vgemu {

struct PfsEntry {
    std::string name;       // 归档内原始名（反斜杠）
    std::string norm;       // 归一化为小写 + '/'
    uint32_t offset = 0;    // 数据在归档中的绝对偏移
    uint32_t size = 0;
    bool encrypted = true;
};

class PfsArchive {
public:
    ~PfsArchive();
    bool open(const std::string& path, std::string* err = nullptr);
    void close();

    bool is_open() const { return ok_; }
    bool is_pf8() const { return pf8_; }
    uint32_t index_size() const { return index_size_; }
    size_t count() const { return entries_.size(); }
    const std::vector<PfsEntry>& entries() const { return entries_; }
    std::string key_hex() const;

    // 大小写/斜杠不敏感查找
    const PfsEntry* find(const std::string& name) const;
    // 解密读取（PF6 直接读）
    bool read(const std::string& name, std::vector<uint8_t>& out, std::string* err = nullptr) const;
    bool read_at(const PfsEntry& e, std::vector<uint8_t>& out, std::string* err = nullptr) const;

private:
    std::string path_;
    bool ok_ = false;
    bool pf8_ = false;
    uint32_t index_size_ = 0;
    uint8_t key_[20] = {};
    std::vector<PfsEntry> entries_;
    std::unordered_map<std::string, size_t> index_;
};

// 精简 SHA1（PF8 密钥派生）
void pfs_sha1(const uint8_t* data, size_t len, uint8_t out[20]);

}  // namespace vgemu
