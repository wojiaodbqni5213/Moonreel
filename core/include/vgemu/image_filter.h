// 图像滤镜（0x3b image filter，对应 cmvs-rs render/scene.rs ObjectImage::apply_filter / filter_rows）
//   mode 256 : 横向三角权重模糊（radius = extra & 0xffff，step = extra >> 16，权重 radius+1-|offset|）
//   mode 512 : 横向均匀权重模糊（同样按 radius/step 采样）
//   mode 1   : 灰度均值 (R+G+B)/3+1 后乘 color/256
//   mode 17  : 灰度 (76R+150G+29B)>>8 后乘 color/256
//   mode 2   : 各通道乘 color/128（饱和到 255），alpha 不变
#pragma once

#include <cstdint>
#include <string>

#include "vgemu/pb3.h"

namespace vgemu {

// 支持的滤镜模式（与 cmvs-rs 验证过的模式一致：1/2/17/256/512）
bool image_filter_supported(uint32_t mode);

// 对 BGRA 图像原地应用滤镜。成功返回 true；不支持的 mode 返回 false 且不修改图像。
bool apply_image_filter(Image& img, uint32_t mode, uint32_t color, uint32_t extra);

// 滤镜图像键：把 (name, mode, color, extra) 编成一个字符串作为 SceneObject::image 保存，
// 由引擎 fetch_image 识别并解码后缓存（不把 3.7MB 的像素拷进 VM 状态/存档）。
std::string encode_filtered_image_key(const std::string& name, uint32_t mode, uint32_t color, uint32_t extra);

// 解析滤镜键；不是滤镜键时返回 false。
bool decode_filtered_image_key(const std::string& key, std::string& name, uint32_t& mode, uint32_t& color,
                               uint32_t& extra);

}  // namespace vgemu
