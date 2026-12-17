// VGEmu core — CPZ5 归档（CMVS / Purple Software）
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace vgemu {

struct CpzEntry {
    std::string name;
    std::string dir;
    uint64_t offset = 0;
    uint32_t size = 0;
    uint32_t checksum = 0;
    uint32_t ekey = 0;   // CPZ5: ekey(+dir_key)；CPZ6: file_key
    uint32_t dkey = 0;   // CPZ6: 目录 key
};

struct CpzDir {
    std::string name;
    uint32_t key = 0;
    std::vector<CpzEntry> files;
};

struct CpzHeader {
    int version = 0;
    uint32_t dir_count = 0;
    uint32_t dir_entries_size = 0;
    uint32_t file_entries_size = 0;
    uint32_t master_key = 0;
    uint32_t is_encrypted = 0;
    uint32_t cmvs_md5[4] = {0};
};

// CPZ7 每包密钥参数（由 start.ps3 的归档注册命令 0x2268..0x226e 提供；青鸟/アオイトリ 为全 0，
// リアライブ/青春フラジャイル/クナド国記 等非 0）
struct Cpz7Params {
    uint32_t directory_step_xor = 0;
    uint32_t file_step_xor = 0;
    uint32_t seed_add = 0;
    uint32_t resource_seed_xor = 0;
    bool operator==(const Cpz7Params& o) const {
        return directory_step_xor == o.directory_step_xor && file_step_xor == o.file_step_xor &&
               seed_add == o.seed_add && resource_seed_xor == o.resource_seed_xor;
    }
    bool operator!=(const Cpz7Params& o) const { return !(*this == o); }
};

class CpzArchive {
public:
    CpzArchive() = default;
    ~CpzArchive();
    CpzArchive(const CpzArchive&) = delete;
    CpzArchive& operator=(const CpzArchive&) = delete;

    bool open(const std::string& path, std::string* err = nullptr, const Cpz7Params& p7 = Cpz7Params());
    void close();
    bool is_open() const { return fp_ != nullptr; }
    const CpzHeader& header() const { return hdr_; }
    int cpz5_mode() const { return cpz5_mode_; }  // CPZ5 打包模式（5..9，自动探测）
    const std::vector<CpzDir>& dirs() const { return dirs_; }
    size_t file_count() const;
    const CpzEntry* find(const std::string& name, const std::string& dir = "") const;

    // 条目解密 + 后处理（PS2A -> decrypt_ps2 + LZSS；PB3B -> 还原 0x08..0x33 头）
    bool extract(const CpzEntry& e, std::vector<uint8_t>& out) const;
    bool extract_by_name(const std::string& name, std::vector<uint8_t>& out) const;

private:
    FILE* fp_ = nullptr;
    CpzHeader hdr_;
    std::vector<CpzDir> dirs_;
    uint32_t cmvs_[4] = {0};
    uint8_t entry_table_[256] = {0};  // 结尾 Init(cmvs[3], MasterKey) 的表，条目数据解密用
    // ---- 早期格式（CPZ1/2/3 平坦索引 / CPZ5 模式 5..9）----
    int legacy_ver_ = 5;         // 1=CPZ1 2=CPZ2 3=CPZ3 5=CPZ5
    int cpz5_mode_ = 9;          // CPZ5 打包模式（5..9，自动探测；9=ハピメア 等）
    // ---- CPZ6（cmvs-rs format/cpz/cpz6.rs + crypto.rs）----
    bool cpz6_ = false;
    bool cpz7_ = false;          // CPZ7（青鸟/アオイトリ 等）：索引带 Huffman 压缩的 index_key + md5 校验
    Cpz7Params cpz7_params_;     // CPZ7 每包参数
    uint32_t c6_enc_mode_ = 1;   // CPZ7 允许 encryption_mode 0（不加密资源）
    uint32_t c6_key_ = 0, c6_seed_ = 0, c6_digest_[4] = {0};
    uint32_t c6_dircount_ = 0;
    uint8_t c6_table_[256] = {0};
    uint32_t c6_base_[16] = {0};
};


// 解包松散的 PS2A 脚本文件（如 data/pack/start.ps3：PS2A 头 + decrypt_ps2 + LZSS 压缩流）；已解包返回 false
bool unpack_ps2a_script(std::vector<uint8_t>& data);
// 解包 CVNS-era PSS0 脚本（PSS0 头 + 原始 LZSS 流，不应用 PS2A 字节变换）。
bool unpack_pss0_script(std::vector<uint8_t>& data);

// ---- PKP 容器（CMVS 2016+ / 天津罪汉化补丁 Pk/Scripts.pk 等）：raw deflate 压缩的脚本/资源包 ----
struct PkpEntry {
    std::string name;
    uint32_t offset = 0;
    uint32_t usize = 0;   // 解压后大小
    uint32_t csize = 0;   // 存储大小（raw deflate）
};

class PkpArchive {
public:
    PkpArchive() = default;
    ~PkpArchive();
    PkpArchive(const PkpArchive&) = delete;
    PkpArchive& operator=(const PkpArchive&) = delete;

    bool open(const std::string& path, std::string* err = nullptr);
    void close();
    bool is_open() const { return fp_ != nullptr; }
    const std::vector<PkpEntry>& entries() const { return entries_; }
    const PkpEntry* find(const std::string& name) const;
    // 解压条目；PS2A 脚本会再做 LZSS 解包（按需 decrypt_ps2）
    bool extract(const PkpEntry& e, std::vector<uint8_t>& out, bool ps2_unpack = true) const;
    bool extract_by_name(const std::string& name, std::vector<uint8_t>& out, bool ps2_unpack = true) const;

private:
    FILE* fp_ = nullptr;
    std::vector<PkpEntry> entries_;
};


// ---- Longinus.dat（Yggdrasill-Moe/Longinus 汉化 hook 的文件封包 V4）：按文件名 BKDR 哈希索引的替换文件包 ----
class LonginusDat {
public:
    LonginusDat() = default;
    ~LonginusDat();
    LonginusDat(const LonginusDat&) = delete;
    LonginusDat& operator=(const LonginusDat&) = delete;
    bool open(const std::string& path, std::string* err = nullptr);
    void close();
    bool is_open() const { return fp_ != nullptr; }
    static uint32_t name_hash(const std::string& name);  // BKDRHash(name.upper())，按 UTF-16LE 码元（低字节在前），seed 131
    bool find(const std::string& name) const;
    bool extract(const std::string& name, std::vector<uint8_t>& out) const;

private:
    FILE* fp_ = nullptr;
    std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> index_;  // hash -> (size, offset)
};

}  // namespace vgemu
