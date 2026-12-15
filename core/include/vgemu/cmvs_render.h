// VGEmu core — CMVS 软件光栅器（把 VM 的场景对象 + 消息窗口合成 RGBA8 帧）
// 规则移植自 cmvs-rs crates/cmvs-core/src/render/scene_render.rs（image_layer/child_layer/solid_layer/draw）
#pragma once

#include <functional>
#include <vector>

#include "vgemu/engine.h"
#include "vgemu/pb3.h"
#include "vgemu/ps2a_vm.h"

namespace vgemu {

// 取图回调：按图像名返回已解码图像（BGRA），找不到返回 nullptr
using ImageFetch = std::function<const Image*(const std::string& name)>;

// 字形位图（覆盖度 alpha，width×height，0..255）
struct GlyphBitmap {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> alpha;
};

// 字形光栅回调：code 为 CP932 字符码（双字节 0x8140..0xFCFC 或单字节），size 为字号像素
using GlyphRaster = std::function<bool(uint32_t code, int size, GlyphBitmap& out)>;

// 把 VM 当前场景与消息窗口对象软件光栅到 RGBA8 帧（width×height）
// glyph 为空时不绘制文本字形（仍绘制窗口对象与背景）
void render_vm_frame(const Ps2aVm& vm, int width, int height, Frame& out, const ImageFetch& fetch,
                     const GlyphRaster& glyph = nullptr);

}  // namespace vgemu
