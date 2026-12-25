// VGEmu core — BGI/Ethornell BF_Movie（.bm / 俗称 BMV）容器探测与元数据
//   状态（R9 → R10）：容器头可解析（magic "BF_Movie_______"、宽高、bpp、fps、帧数、u32 帧偏移表），
//   R10 追加（对 D:/dgg data02000.arc 内真实样本 heat5.bm 的只读取证）：
//     - 头后 0x40..0x7F / 0x80..0xBF 为两张 8x8 量化表，逐字节等于 JPEG Annex K 标准亮度/色度表 floor(/5)
//       （max abs diff 0）→ 帧数据是类 JPEG 的 8x8 DCT 系数 + 自适应算术编码（头内无 Huffman 码表）。
//     - dword8(0x2C)=5 与实测关键帧间隔一致：k%5==0 的 30 帧体积 251,559..268,322B（byte[18]==1），
//       其余 120 帧 84,625..103,121B，且每帧尾部固定 762 字节 0x00（末 8 非零字节恒为 0000d20f0000d21f）；
//       关键帧尾恒为 a1fea1fea1fea1c0。
//   帧解码仍为 blocked：BGI 私有算术编码无公开规格，现有公开工具（BFMovieDumper，WTFPL）只能注入进程
//   调用游戏 EXE 自身解码函数；本机 startup.exe/liptrip.exe 为去节名/高压缩加壳（无 "BF_Movie" 字符串、
//   无 BFMovieDumper 特征码），无法离线调用。本 core 不内置帧解码 → decode_next 返回 false（如实 blocked）。
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace vgemu {

struct BmvHeaderInfo {
    std::string magic;            // "BF_Movie_______"
    uint32_t dword1 = 0;         // 0x00010001
    int width = 0;
    int height = 0;
    int bpp = 0;                  // 32 = 带 alpha
    int dword5 = 0;               // 未知（常见 2）
    int fps = 0;                  // dword6
    int frame_count = 0;
    int dword8 = 0;
    int dword9 = 0, dword10 = 0, dword11 = 0, dword12 = 0;
    uint64_t file_size = 0;
    bool has_offset_table = false;
    std::vector<uint64_t> frame_offsets;  // u32 表（@0xC0，frame_count 项）；需满足单调且 < file_size
    // R10 取证字段（不参与合法性判定）：@0x40/@0x80 两张 8x8 量化表（行优先，8 字节/行）
    bool has_quant_tables = false;
    uint8_t quant_tables[2][64] = {};
    bool quant_tables_jpeg_div5 = false;  // 两表逐字节等于 JPEG Annex K 标准表 floor(/5)
    int key_interval = 0;                 // dword8（样本实测 = 关键帧间隔 5）
};

// 解析 .bm 容器（内存 / 文件）。仅元数据，不解帧。
bool probe_bmv(const uint8_t* data, size_t size, BmvHeaderInfo& info, std::string* err = nullptr,
               uint64_t total_size = 0);  // total_size=0 时以 size 为文件总长（文件模式可只传头+表缓冲）
bool probe_bmv_file(const std::string& path, BmvHeaderInfo& info, std::string* err = nullptr);

// 统一视频接口形状的占位类（元数据可用，帧解码 blocked）。后续若逆出私有编解码可替换实现。
class BmvVideoFile {
public:
    BmvVideoFile();
    ~BmvVideoFile();
    BmvVideoFile(const BmvVideoFile&) = delete;
    BmvVideoFile& operator=(const BmvVideoFile&) = delete;

    bool open_file(const std::string& path, std::string* err = nullptr);
    void close();
    bool valid() const { return valid_; }
    int width() const { return info_.width; }
    int height() const { return info_.height; }
    double fps() const { return info_.fps > 0 ? (double)info_.fps : 25.0; }
    int frame_count() const { return info_.frame_count; }
    const std::string& format() const;
    const BmvHeaderInfo& header() const { return info_; }
    // 帧解码：本 core 未实现 BGI 私有帧编码 → 恒 false，err 给出原因
    bool decode_next(std::string* err = nullptr);
    const uint8_t* frame_bgra() const { return nullptr; }
    static bool codec_available() { return false; }

private:
    bool valid_ = false;
    BmvHeaderInfo info_;
};

}  // namespace vgemu
