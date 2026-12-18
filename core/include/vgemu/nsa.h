// VGEmu core — NScripter / ONScripter NSA 归档读取
// 格式参考 ogap ee/onscripter 的 SarReader.cpp / NsaReader.cpp / DirectReader.cpp：
//   头部：u16(大端) 文件数 + u32(大端) base_offset
//   每条：文件名(以 0 结尾，引擎内转大写) + u8 compression_type + u32 offset(+base_offset) + u32 length + u32 original_length
//   compression_type：0=不压缩 1=SPB(图像) 2=LZSS 4=NBZ(bzip2)；type=0 时按扩展名 .NBZ/.SPB 再判定
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace vgemu {

struct NsaEntry {
    std::string name;           // 归档内原始文件名（保留大小写，'/' 分隔）
    uint8_t compression = 0;    // 0/1/2/4
    uint64_t offset = 0;        // 绝对文件偏移
    uint32_t length = 0;        // 压缩后长度
    uint32_t original_length = 0;
};

class NsaArchive {
public:
    bool open(const std::string& path, std::string* err = nullptr);
    void close();
    bool is_open() const { return open_; }
    const std::string& path() const { return path_; }
    const std::vector<NsaEntry>& entries() const { return entries_; }
    uint64_t base_offset() const { return base_offset_; }
    int find(const std::string& name) const;  // 忽略大小写与 '/' '\\' 差异；找不到返回 -1
    bool read(size_t index, std::vector<uint8_t>& out, std::string* err = nullptr) const;
    bool read_by_name(const std::string& name, std::vector<uint8_t>& out, std::string* err = nullptr) const;

private:
    std::string path_;
    bool open_ = false;
    uint64_t base_offset_ = 0;
    std::vector<NsaEntry> entries_;
};

// LZSS（EI=8, EJ=4, P=1：窗口 256、前瞻 17，MSB 优先位流）
bool nsa_lzss_decompress(const uint8_t* in, size_t in_size, size_t original_length, std::vector<uint8_t>& out,
                         std::string* err = nullptr);
// SPB 图像压缩 → 24 位 BMP 字节（可直接交给 decode_image_auto）
bool nsa_spb_to_bmp(const uint8_t* in, size_t in_size, std::vector<uint8_t>& bmp, std::string* err = nullptr);

}  // namespace vgemu
