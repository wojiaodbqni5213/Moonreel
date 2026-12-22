// VGEmu core — WMV3/ASF（以及其它 Windows Media Foundation 能解的格式）视频/音频解码
//   Windows：动态加载 mfplat.dll / mfreadwrite.dll（LoadLibrary + GetProcAddress），
//            用 IMFSourceReader 同步读样本 → RGB32(BGRA) / PCM16。不静态链接 MF 导入库。
//   非 Windows（iOS 等）：全部返回 false（平台无 Media Foundation；由上层决定其它解码器路径）。
//   R9 媒体：WMV3/ASF 过场（Siglus / BGI / 其它）、AAC-LC .m4a、MPEG-2/VC-1 等兜底验证。
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "vgemu/audio.h"

namespace vgemu {

class WmvMfVideoFile {
public:
    WmvMfVideoFile();
    ~WmvMfVideoFile();
    WmvMfVideoFile(const WmvMfVideoFile&) = delete;
    WmvMfVideoFile& operator=(const WmvMfVideoFile&) = delete;

    // 打开文件并初始化解码器。失败时 err 给出原因（含 "MF unavailable on this platform"）。
    bool open_file(const std::string& path, std::string* err = nullptr);
    void close();

    bool valid() const;
    int width() const;
    int height() const;
    double fps() const;
    double duration_ms() const;
    // 原生编码 fourcc（如 "WMV3"/"MPG2"/"H264"）与输出像素格式（"RGB32"/"NV12"）
    const std::string& codec() const;
    const std::string& pixel_format() const;
    const std::string& format() const;  // 例："wmv3/mf"
    size_t decoded_count() const;

    // 解下一帧；返回 true 时 frame_bgra() 有效（w*h*4，B,G,R,A）
    bool decode_next(std::string* err = nullptr);
    const uint8_t* frame_bgra() const;
    int frame_w() const;
    int frame_h() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    int width_ = 0, height_ = 0;
    double fps_ = 0.0, duration_ms_ = 0.0;
    std::string codec_, pixel_format_, format_;
    std::vector<uint8_t> bgra_;
    size_t decoded_ = 0;
};

// 用 Media Foundation SourceReader 解音频（AAC-LC / WMA / MP3 等）为交错 int16 PCM（优先用于 .m4a AAC-LC）
bool mf_decode_audio_file(const std::string& path, OggPcm& out, std::string* err = nullptr);

// 当前平台/动态库是否可用（Windows 且 mfplat/mfreadwrite 可加载）
bool mf_available();

}  // namespace vgemu
