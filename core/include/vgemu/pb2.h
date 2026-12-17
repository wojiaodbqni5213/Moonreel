// VGEmu core — PB2A 图像解码（CVNS 时代 .pb2；移植自 cmvs-rs format/pb2.rs + format/jbp1.rs 标量路径）
#pragma once

#include <cstdint>
#include <string>

namespace vgemu {

struct Image;  // pb3.h

// 输入为 CPZ 条目解密后的完整 PB2A 文件字节；成功时 out 为 BGRA（4 字节/像素）
bool pb2_decode(const uint8_t* data, size_t size, Image& out, std::string* err = nullptr);

}  // namespace vgemu
