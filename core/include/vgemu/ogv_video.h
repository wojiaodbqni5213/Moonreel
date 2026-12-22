// VGEmu core — Ogg Theora (.ogv) demux + 解码（libogg + libtheora 解码子集，纯 C 编译）
// 用于 Artemis 的 image/anime/*.ogv 动画过场（bg 命令 movie=1, path=":ani/"）。
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace vgemu {

class OgvVideoFile {
public:
    OgvVideoFile();
    ~OgvVideoFile();

    // 打开内存中的完整 .ogv 数据（OggS 页流）
    bool open(const std::vector<uint8_t>& data, std::string* err);
    // 流式打开磁盘文件：按页增量读取，只保留当前页/当前包；不整读（支持 >2GiB 64 位偏移）
    bool open_file(const std::string& path, std::string* err);
    // 流式统计：open_file 时为 true；file_bytes = 文件总字节数；bytes_read = 实际读取字节数
    bool streaming() const;
    uint64_t file_bytes() const;
    uint64_t bytes_read() const;

    bool valid() const { return impl_ != nullptr; }
    int width() const;
    int height() const;
    double fps() const;

    // 解码下一帧；失败/流结束返回 false
    bool decode_next();
    // 当前帧 BGRA（width()*height()*4）
    const uint8_t* frame_bgra() const { return frame_bgra_.data(); }
    int decoded_count() const { return decoded_; }
    int frame_count() const { return frame_count_; }
    bool finished() const;
    void rewind();  // 回到开头（循环播放时用）

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::vector<uint8_t> frame_bgra_;
    int width_ = 0, height_ = 0;
    int pic_x_ = 0, pic_y_ = 0;
    double fps_ = 25.0;
    int decoded_ = 0;
    int frame_count_ = 0;
    int next_packet_ = 0;
};

}  // namespace vgemu
