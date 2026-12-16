// VGEmu core — ZIP 压缩包读取与解压（基于 miniz 3.0.2）
// 说明：
//  - 只做读取/解压，不做写包；加密条目（zipcrypto/AES）miniz 不支持，open 后可用 has_encrypted() 检测。
//  - 条目名按 ZIP 规范处理：bit 11(0x800) 表示 UTF-8；否则在 Windows 上按 CP932（Shift-JIS）→ GBK 顺序尝试转 UTF-8。
//  - 解压时做路径安全清洗（去掉 ../、绝对路径、盘符），并跳过 __MACOSX/ 与 .DS_Store。
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace vgemu {

struct ZipEntry {
    std::string name;       // 解码后的 UTF-8 名称，统一用 '/' 分隔
    std::string raw_name;   // 压缩包里的原始字节
    uint64_t size = 0;      // 解压后大小
    uint64_t compressed_size = 0;
    uint32_t crc32 = 0;
    uint16_t method = 0;    // 0=store 8=deflate ...
    bool is_dir = false;
    bool encrypted = false;
    bool supported = true;  // 压缩方式是否被支持
    uint64_t local_header_ofs = 0;  // 本地文件头偏移（ZipCrypto 解密用）
    uint16_t flags = 0;
};

class ZipArchive {
public:
    ZipArchive();
    ~ZipArchive();
    ZipArchive(const ZipArchive&) = delete;
    ZipArchive& operator=(const ZipArchive&) = delete;

    bool open(const std::string& path, std::string* err = nullptr);
    void close();
    bool is_open() const;

    size_t size() const;
    const std::vector<ZipEntry>& entries() const;
    bool has_encrypted() const;
    bool has_aes_encryption() const;     // 存在 WinZip AES 加密条目（不支持）
    uint64_t total_uncompressed() const;
    void set_password(const std::string& pwd);  // ZipCrypto 密码
    bool verify_password() const;               // 用密码校验第一个加密条目的 12 字节头

    // 按索引读出解压后的字节
    bool read(size_t index, std::vector<uint8_t>& out, std::string* err = nullptr) const;
    // 按名字查找（'/' 分隔，忽略大小写），找不到返回 -1
    int find(const std::string& name) const;
    bool read_by_name(const std::string& name, std::vector<uint8_t>& out, std::string* err = nullptr) const;

    // 解压全部条目到目录（UTF-8 路径），返回成功写出的文件数
    bool extract_all(const std::string& out_dir, std::string* err = nullptr, int* files_out = nullptr) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// 编码工具：原始条目名 → UTF-8
std::string decode_zip_name(const std::string& raw, bool utf8_flag, bool prefer_gbk = false);
std::string cp932_to_utf8(const std::string& bytes, bool* ok = nullptr);
std::string gbk_to_utf8(const std::string& bytes, bool* ok = nullptr);
bool is_valid_utf8(const std::string& s);

// 路径工具（均为 UTF-8 字符串，Windows 内部转宽字符，避免中文路径乱码）
// 清洗 zip 内相对路径：返回空串表示不安全/需要跳过
std::string sanitize_zip_relpath(const std::string& name);
std::string zip_stem(const std::string& archive_path);
bool is_zip_archive(const std::string& path);

}  // namespace vgemu
