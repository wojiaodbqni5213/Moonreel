// VGEmu core — BGI/Ethornell BF_Movie（.bm / 俗称 BMV）容器探测与元数据
//   现状（R9）：容器头可解析（magic "BF_Movie_______"、宽高、bpp、fps、帧数、u32 帧偏移表），
//   但帧数据为 BGI 私有压缩编码，公开资料只有运行时调用游戏自身解码函数的 DLL 注入工具
//   （vanilla-translation-group/BFMovieDumper，WTFPL，仅验证了头部布局），无独立解码器规格，
//   本 core 未内置帧解码 → BmvVideoFile::decode_next 返回 false（如实 blocked）。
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
