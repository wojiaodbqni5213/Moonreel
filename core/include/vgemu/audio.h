// VGEmu core — 音频：Ogg Vorbis 解码（基于 stb_vorbis）
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace vgemu {

struct OggPcm {
    int sample_rate = 0;
    int channels = 0;
    std::vector<int16_t> pcm;  // 交错采样（channels 个一组）
    size_t frames() const { return channels > 0 ? pcm.size() / (size_t)channels : 0; }
};

// 解码整段 Ogg Vorbis 到交错 int16 PCM
bool decode_ogg(const uint8_t* data, size_t size, OggPcm& out);
bool decode_ogg_file(const std::string& path, OggPcm& out);

}  // namespace vgemu
