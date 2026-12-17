// VGEmu core — CVNS（PSS0 时代）场景子系统：图像缓冲 / 精灵 / 淡入淡出 / 合成
// 规则移植自 cmvs-rs crates/cmvs-core/src/render/scene/cvns.rs 与 render/scene_render/cvns.rs
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace vgemu {

class Ps2aVm;

constexpr int kCvnsImages = 128;
constexpr int kCvnsLayers = 16;
constexpr int kCvnsSprites = 1536;
constexpr int kCvnsAnimFrames = 64;
constexpr int kCvnsPlaylists = 6;
constexpr int kCvnsZBuckets = 128;

// 一个图层：RGBA 像素（w*h*4）
struct CvnsImageLayer {
    std::string name, part;
    std::vector<uint8_t> rgba;
    int w = 0, h = 0;
    int dx = 0, dy = 0;
    bool use_alpha = false;
};

struct CvnsImageBuffer {
    std::unique_ptr<CvnsImageLayer> layers[kCvnsLayers];
    // 已合成的显示像素（层 1..15 叠在层 0 上）；为空表示直接显示层 0
    std::vector<uint8_t> composited;
    int comp_w = 0, comp_h = 0;

    void rebuild_composite();
};

struct CvnsAnimFrame {
    int16_t image_slot = 0, sx = 0, sy = 0, sw = 0, sh = 0, ox = 0, oy = 0;
    int16_t duration_ms = 0, next_frame = 0;
};

struct CvnsSprite {
    enum Kind { kImage = 0, kVideo = 1, kSolid = 2 } kind = kImage;
    uint32_t solid_color = 0;
    bool visible = true;
    bool finished_delete = false;
    int16_t image_slot = -1;
    int src_rect[4] = {0, 0, 0, 0};  // sx, sy, ex, ey
    int x = 0, y = 0, w = 0, h = 0;
    int origin_x = 0, origin_y = 0;
    int scale_x = 1000, scale_y = 1000;
    int rotation = 0;
    int z = 1;
    int16_t blend_mode = 0;
    int16_t color_strength = 256;
    uint32_t color = 0;
    uint16_t alpha = 256;
    uint32_t flags = 0;
    int16_t mask_mode = -1;
    bool has_anim = false;
    int16_t anim_track = -1;
    int16_t anim_frame = 0;
    uint32_t anim_remaining = 0;
    int16_t playlists[kCvnsPlaylists] = {-1, -1, -1, -1, -1, -1};
    CvnsAnimFrame frames[kCvnsAnimFrames];
    // 移动补间（0x498/0x49c）
    bool has_tween = false;
    int tw_start_x = 0, tw_start_y = 0, tw_start_alpha = 0;
    int tw_dst_x = 0, tw_dst_y = 0, tw_ctrl_x = 0, tw_ctrl_y = 0, tw_dst_alpha = 0;
    uint32_t tw_flags = 0, tw_duration = 0, tw_elapsed = 0, tw_delay = 0;

    void set_src_rect(int img_slot, int sx, int sy, int sw, int sh, int dims_w, int dims_h,
                      bool clamp_neg, bool mark_dirty);
    void apply_anim_frame(int frame_index);
    void start_anim(int track);
    void stop_anim();
    bool finish_move();
};

// CVNS 消息窗口（0x4d0..，8 个）与消息框（0x510..，4 个）
struct CvnsWindow {
    bool exists = false;
    int position[2] = {0, 0};
    int size[2] = {0, 0};
    int area[4] = {0, 0, 0, 0};
    int cursor[2] = {0, 0};
    int glyph_size = 24;
    int spacing[2] = {0, 0};
    std::string face;
    uint32_t colors[2] = {0xffffff, 0xffffff};
    uint32_t gradient_dir = 0;
    int char_delay_ms = 30;
    int reveal[2] = {0, 0};
    bool kinsoku = true;
    bool visible = true;
    bool paused = false;
    int z = 1;
};

struct CvnsLocalImage {
    std::string name;
    std::vector<uint8_t> rgba;  // RGBA
    int w = 0, h = 0;
    bool use_alpha = false;
};

struct CvnsButtonState {
    int16_t image_slot = 0, sx = 0, sy = 0, sw = 0, sh = 0, dx = 0, dy = 0;
};

struct CvnsInlineButton {
    bool enabled = false;
    uint16_t sprite_slot = 0, cur_state = 0, prev_state = 0;
    int hit[4] = {0, 0, 0, 0};  // 屏幕坐标 x,y,w,h
    CvnsButtonState states[6];
};

struct CvnsMessageBox {
    bool exists = false;
    int win_slot = -1;
    int x = 0, y = 0, w = 0, h = 0;
    bool visible = false;
    bool paused = false;
    uint16_t wait_cursor_mode = 0;
    int16_t wait_cursor_offset[2] = {0, 0};
    std::unique_ptr<CvnsLocalImage> local_images[6];
    std::unique_ptr<CvnsSprite> local_sprites[20];
    bool attached_flags[20] = {};
    int16_t attached_offsets[20][2] = {};
    CvnsInlineButton buttons[12];
};

struct CvnsScene {
    std::unique_ptr<CvnsImageBuffer> images[kCvnsImages];
    std::unique_ptr<CvnsSprite> sprites[kCvnsSprites];
    bool backdrop_enabled = true;   // 0x408
    uint32_t clear_color = 0;       // 0x40b / 0x409 / fade.color
    uint16_t layer_fade_alpha = 256;  // 0x409 / fade level
    bool fade_exists = false;       // 0x58f..0x592
    bool fade_to_normal = true;
    uint32_t fade_color = 0;
    uint32_t fade_duration = 0;
    uint32_t fade_elapsed = 0;
    bool used = false;              // 是否执行过 CVNS 场景命令
    CvnsWindow cv_win[8];
    CvnsMessageBox cv_msg[4];
};

// 推进一帧（delta ms）：淡入淡出进度
void cvns_advance(CvnsScene& scene, uint32_t ms);

// 把场景合成到 RGBA 画布（width×height，RGBA8，不透明）
void cvns_render_scene(const CvnsScene& scene, int width, int height, std::vector<uint8_t>& rgba);
// 在已渲染画布上叠加可见消息框的本地精灵（消息框底图/名牌/按钮等）
void cvns_render_messages(const CvnsScene& scene, int width, int height, std::vector<uint8_t>& rgba);
// 显示/隐藏消息框等待光标（本地精灵 1）
void cvns_msg_set_cursor(CvnsScene& scene, int msg_idx, bool active);

}  // namespace vgemu
