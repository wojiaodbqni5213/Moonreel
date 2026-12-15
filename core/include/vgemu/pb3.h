// VGEmu core — PB3 图像解码（CMVS / Purple Software）
// 算法参考 GARbro ArcFormats/Cmvs/ImagePB3.cs (MIT)，已在 Python 原型 tools/pb3_decode.py 上逐像素验证
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace vgemu {

// 解码后的图像：4 字节/像素，BGRA 顺序（与 GARbro/游戏内存一致）
struct Image {
    int width = 0;
    int height = 0;
    bool has_alpha = false;
    std::vector<uint8_t> bgra;

    // 转成引擎对外输出用的 RGBA 缓冲
    std::vector<uint8_t> to_rgba() const;
};

struct Pb3Meta {
    int input_size = 0;
    int subtype = 0;
    int type = 0;
    int width = 0;
    int height = 0;
    int bpp = 0;
};

// data 必须是已经过 CPZ 条目解密 + decrypt_pb3（头 0x08..0x33 已还原）的完整 PB3 文件字节
bool pb3_read_meta(const uint8_t* data, size_t size, Pb3Meta& out);

// Type 6/8 的底图加载回调：name 为同目录底图文件名（如 "st-sa_a101.pb3"），返回完整原始文件字节
using Pb3BaseLoader = std::function<bool(const std::string& name, std::vector<uint8_t>& raw)>;

bool pb3_decode(const uint8_t* data, size_t size, Image& out,
                const Pb3BaseLoader& base_loader = nullptr, std::string* err = nullptr);

}  // namespace vgemu
