// VGEmu core — CMV 容器与 JBPD/JBPE 帧解码（移植自 cmvs-rs format/cmv.rs + format/jbpd.rs 标量路径）
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace vgemu {

struct CmvEntry {
    uint32_t sequence = 0;
    uint32_t stored_size = 0;
    uint32_t decoded_size = 0;
    uint32_t kind = 0;
    uint32_t offset = 0;
};

struct CmvIndex {
    uint32_t resource_offset = 0;
    uint32_t file_size = 0;
    uint32_t max_sequence = 0;
    uint32_t rate = 0, rate_time = 0;
    uint32_t width = 0, height = 0;
    uint32_t bit_count = 0, audio_flag = 0;
    bool alpha = false;
    std::vector<CmvEntry> entries;

    bool parse(const uint8_t* data, size_t size, bool allow_alpha, std::string* err);
    bool audio_entry(const uint8_t* data, size_t size, uint32_t& offset, uint32_t& length) const;
    // 解码第 frame 帧为 RGBA（width*height*4），失败返回 false 并写 err
    bool decode_frame(const uint8_t* data, size_t size, uint32_t frame,
                      std::vector<uint8_t>& rgba, std::string* err) const;
};

// JBPD（alpha=false，24 位不透明）/ JBPE（alpha=true，32 位带 alpha）自包含帧解码
bool jbpd_decode(const uint8_t* data, size_t size, bool alpha,
                 std::vector<uint8_t>& rgba, int& w, int& h, std::string* err);

}  // namespace vgemu
