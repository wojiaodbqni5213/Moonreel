// VGEmu core — MP4/H.264 过场动画解码（自带 demux + edge264 软解，不依赖平台解码器）
//
// 用法：
//   Mp4VideoFile f;
//   if (f.open_file(path)) {              // 流式：只读 moov + 当前访问单元，不整文件入内存
//       while (!f.finished()) {
//           if (f.decode_next()) {        // 解出一帧
//               const uint8_t* bgra = f.frame_bgra();  // w*h*4，B,G,R,A
//           }
//       }
//   }
//   open(bytes) 仍支持内存模式（归档内视频）。
#pragma once

#include <cstdint>
#include <cstdio>
#include <deque>
#include <string>
#include <vector>

namespace vgemu {

class Mp4VideoFile {
public:
    Mp4VideoFile();
    ~Mp4VideoFile();
    Mp4VideoFile(const Mp4VideoFile&) = delete;
    Mp4VideoFile& operator=(const Mp4VideoFile&) = delete;

    // 解析 MP4 容器（只需 ftyp/moov，mdat 位置在文件内）
    bool open(const std::vector<uint8_t>& file, std::string* err = nullptr);
    // 流式打开磁盘文件：只读 moov 与解码所需的样本字节（支持 moov 在文件尾 / 64 位 box / >2GiB）
    bool open_file(const std::string& path, std::string* err = nullptr);
    // 直接喂一个 Annex-B / length-prefixed 裸 H.264 流（无容器）
    bool open_raw(std::vector<uint8_t> stream, std::string* err = nullptr);
    void close();

    bool valid() const { return valid_; }
    int width() const { return width_; }
    int height() const { return height_; }
    double fps() const { return fps_; }
    double duration_ms() const { return duration_ms_; }
    size_t sample_count() const { return samples_.size(); }
    size_t sync_samples_hint() const { return sync_samples_.size(); }
    size_t decoded_count() const { return decoded_; }
    bool finished() const { return next_sample_ >= samples_.size(); }
    const std::string& format() const { return format_; }

    // 流式统计：open_file 时为文件总字节数 / 实际从磁盘读取的字节数（moov + 已解样本）
    bool streaming() const { return fp_ != nullptr; }
    uint64_t file_bytes() const { return file_size_; }
    uint64_t bytes_read() const { return bytes_read_; }

    // 解下一帧。返回 true 表示 frame_bgra() 有效。
    bool decode_next(std::string* err = nullptr);
    // 跳到第 n 个样本（用于按时间轴 seek）
    void seek_sample(size_t n);
    const uint8_t* frame_bgra() const { return frame_bgra_.empty() ? nullptr : frame_bgra_.data(); }

private:
    struct Sample { uint64_t off = 0; uint32_t size = 0; };
    bool parse_moov(const uint8_t* d, size_t n, std::string* err);
    bool open_memory(const std::vector<uint8_t>& file, std::string* err);
    bool read_sample_bytes(uint64_t off, uint32_t size, std::vector<uint8_t>& out, std::string* err);
    bool start_decoder(std::string* err);
    void shutdown_decoder();
    void close_file();

    std::vector<uint8_t> data_;      // 内存模式：整文件字节（open(bytes)）
    FILE* fp_ = nullptr;             // 流式模式：磁盘文件句柄（open_file）
    bool stream_mode_ = false;       // true = 样本从 fp_ 读取（内存模式为 false）
    uint64_t file_size_ = 0;         // 文件总字节数
    uint64_t bytes_read_ = 0;        // 实际读取字节数（fread 累计）
    std::vector<uint8_t> sample_buf_;  // 复用样本读取缓冲
    std::vector<Sample> samples_;
    std::vector<uint32_t> sample_sizes_;   // stsz
    std::vector<uint32_t> sync_samples_;   // stss（1-based）
    std::string format_;
    size_t next_sample_ = 0;
    size_t decoded_ = 0;
    int width_ = 0, height_ = 0;
    double fps_ = 0.0, duration_ms_ = 0.0;
    bool valid_ = false;
    bool raw_mode_ = false;

    void yuv_to_bgra(const void* frame);
    void* decoder_ = nullptr;        // Edge264Decoder*
    int frame_w_ = 0, frame_h_ = 0;
    std::vector<uint8_t> frame_bgra_;
    std::vector<uint8_t> annexb_;
    std::vector<uint8_t> sps_pps_;
    std::deque<std::vector<uint8_t>> pending_;  // 已解出待取帧（显示顺序）
    bool stream_ended_ = false;
    std::vector<uint8_t> raw_stream_;
    size_t raw_pos_ = 0;
};

}  // namespace vgemu
