// VGEmu core — CPZ5 归档（CMVS / Purple Software）
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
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

class CpzArchive {
public:
    CpzArchive() = default;
    ~CpzArchive();
    CpzArchive(const CpzArchive&) = delete;
    CpzArchive& operator=(const CpzArchive&) = delete;

    bool open(const std::string& path, std::string* err = nullptr);
    void close();
    bool is_open() const { return fp_ != nullptr; }
    const CpzHeader& header() const { return hdr_; }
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
    // ---- CPZ6（cmvs-rs format/cpz/cpz6.rs + crypto.rs）----
    bool cpz6_ = false;
    uint32_t c6_key_ = 0, c6_seed_ = 0, c6_digest_[4] = {0};
    uint32_t c6_dircount_ = 0;
    uint8_t c6_table_[256] = {0};
    uint32_t c6_base_[16] = {0};
};

}  // namespace vgemu
