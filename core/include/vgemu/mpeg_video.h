// VGEmu core — MPEG-1 Program Stream（.mpg：MPEG-1 video + MPEG-1 Layer II audio）
//   封装 pl_mpeg（MIT，third_party/pl_mpeg，单文件库 + 本地 64 位文件偏移补丁）。
//   适用：BGI / Siglus / Artemis 等 engine 的 movie/*.mpg 过场动画（1280x720 / 1920x1080 常见）。
//   纯软件、跨平台（Windows / iOS 均可）。
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "vgemu/audio.h"

namespace vgemu {

class MpegVideoFile {
public:
    MpegVideoFile();
    ~MpegVideoFile();
    MpegVideoFile(const MpegVideoFile&) = delete;
    MpegVideoFile& operator=(const MpegVideoFile&) = delete;

    // 流式打开磁盘文件（FILE* 读取，64 位 seek；不整文件入内存）
    bool open_file(const std::string& path, std::string* err = nullptr);
    // 内存模式（归档内 .mpg）：拷贝字节到内部
    bool open(const std::vector<uint8_t>& bytes, std::string* err = nullptr);
    void close();

    bool valid() const;
    int width() const;
    int height() const;
    double fps() const;
    double duration_ms() const;
    const std::string& format() const;
    int decoded_count() const;
    bool finished() const;

    // 解下一帧；返回 true 时 frame_bgra() 有效（w*h*4，B,G,R,A，BT.601）
    bool decode_next(std::string* err = nullptr);
    const uint8_t* frame_bgra() const;

    // 音频（MPEG-1 Layer II）：流内采样率（0 = 无音频流）
    int audio_sample_rate() const;
    // 解出整段 MP2 音频为交错 int16（2 声道，sample_rate=audio_sample_rate()）
    bool decode_all_audio(OggPcm& out, std::string* err = nullptr);
    void rewind();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    int width_ = 0, height_ = 0;
    double fps_ = 0.0, duration_ms_ = 0.0;
    std::string format_;
    int decoded_ = 0;
};

}  // namespace vgemu
