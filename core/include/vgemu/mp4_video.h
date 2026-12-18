// VGEmu core — MP4/H.264 过场动画解码（自带 demux + edge264 软解，不依赖平台解码器）
//
// 用法：
//   Mp4VideoFile f;
//   if (f.open(bytes)) {
//       while (!f.finished()) {
//           int fr, done;
//           if (f.decode_next(&fr, &done)) {  // 解出一帧
//               const uint8_t* bgra = f.frame_bgra();  // w*h*4，B,G,R,A
//           }
//       }
//   }
#pragma once

#include <cstdint>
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

    // 解下一帧。返回 true 表示 frame_bgra() 有效。
    bool decode_next(std::string* err = nullptr);
    // 跳到第 n 个样本（用于按时间轴 seek）
    void seek_sample(size_t n);
    const uint8_t* frame_bgra() const { return frame_bgra_.empty() ? nullptr : frame_bgra_.data(); }

private:
    struct Sample { uint64_t off = 0; uint32_t size = 0; };
    bool parse_moov(const std::vector<uint8_t>& d, std::string* err);
    bool start_decoder(std::string* err);
    void shutdown_decoder();

    std::vector<uint8_t> data_;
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
