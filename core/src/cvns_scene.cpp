// VGEmu core — CVNS（PSS0 时代）场景子系统透传与软件光栅
// 规则移植自 cmvs-rs crates/cmvs-core/src/render/scene/cvns.rs 与 render/scene_render/cvns.rs
#include "vgemu/cvns_scene.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "vgemu/pb3.h"
#include "vgemu/ps2a_vm.h"

namespace vgemu {
namespace {

inline int32_t S32(uint32_t v) { return (int32_t)v; }
inline uint8_t R(uint32_t c) { return (uint8_t)((c >> 16) & 0xff); }
inline uint8_t G(uint32_t c) { return (uint8_t)((c >> 8) & 0xff); }
inline uint8_t B(uint32_t c) { return (uint8_t)(c & 0xff); }

void fill_layer(CvnsImageLayer& l, int w, int h, uint32_t color) {
    l.w = w;
    l.h = h;
    size_t n = (size_t)std::max(0, w) * (size_t)std::max(0, h);
    if (n > (size_t)64 * 1024 * 1024) n = 0;
    l.rgba.assign(n * 4, 0);
    for (size_t i = 0; i < n; ++i) {
        l.rgba[i * 4 + 0] = R(color);
        l.rgba[i * 4 + 1] = G(color);
        l.rgba[i * 4 + 2] = B(color);
        l.rgba[i * 4 + 3] = 255;
    }
}

// 取图并转为 RGBA（w×h×4）
bool fetch_layer(Ps2aVm& vm, const std::string& name, CvnsImageLayer& out) {
    if (!vm.image_fetch_cb) return false;
    const Image* im = vm.image_fetch_cb(name);
    if (!im || im->width <= 0 || im->height <= 0) return false;
    size_t n = (size_t)im->width * (size_t)im->height;
    if (im->bgra.size() < n * 4) return false;
    out.name = name;
    out.w = im->width;
    out.h = im->height;
    out.rgba.resize(n * 4);
    for (size_t i = 0; i < n; ++i) {
        out.rgba[i * 4 + 0] = im->bgra[i * 4 + 2];
        out.rgba[i * 4 + 1] = im->bgra[i * 4 + 1];
        out.rgba[i * 4 + 2] = im->bgra[i * 4 + 0];
        out.rgba[i * 4 + 3] = im->bgra[i * 4 + 3];
    }
    return true;
}

}  // namespace

// ---------------- CvnsSprite ----------------

void CvnsSprite::set_src_rect(int img_slot, int sx, int sy, int sw, int sh, int dims_w, int dims_h,
                              bool clamp_neg, bool mark_dirty) {
    int rx = (clamp_neg && sx < 0) ? 0 : sx;
    int ry = (clamp_neg && sy < 0) ? 0 : sy;
    int rw = (clamp_neg && sw < 0) ? dims_w : sw;
    int rh = (clamp_neg && sh < 0) ? dims_h : sh;
    image_slot = (int16_t)img_slot;
    src_rect[0] = rx;
    src_rect[1] = ry;
    src_rect[2] = (int)((int64_t)rx + rw);
    src_rect[3] = (int)((int64_t)ry + rh);
    w = rw;
    h = rh;
    (void)mark_dirty;
}

void CvnsSprite::apply_anim_frame(int frame_index) {
    if (frame_index < 0 || frame_index >= kCvnsAnimFrames) return;
    const CvnsAnimFrame& f = frames[frame_index];
    image_slot = f.image_slot;
    src_rect[0] = f.sx;
    src_rect[1] = f.sy;
    src_rect[2] = (int)f.sx + (int)f.sw;
    src_rect[3] = (int)f.sy + (int)f.sh;
    origin_x = f.ox;
    origin_y = f.oy;
    w = f.sw;
    h = f.sh;
}

void CvnsSprite::start_anim(int track) {
    if (track < 0 || track >= kCvnsPlaylists) return;
    int frame_idx = playlists[track];
    if (frame_idx < 0 || frame_idx >= kCvnsAnimFrames) return;
    uint32_t dur = (uint32_t)std::max<int>(0, frames[frame_idx].duration_ms);
    has_anim = true;
    anim_track = (int16_t)track;
    anim_frame = (int16_t)frame_idx;
    anim_remaining = dur;
    apply_anim_frame(frame_idx);
}

void CvnsSprite::stop_anim() {
    if (!has_anim) return;
    has_anim = false;
    if (playlists[0] >= 0) apply_anim_frame(playlists[0]);
}

bool CvnsSprite::finish_move() {
    if (!has_tween) return false;
    has_tween = false;
    x = tw_dst_x;
    y = tw_dst_y;
    alpha = (uint16_t)std::max(0, std::min(256, tw_dst_alpha));
    return (tw_flags & 0x10000000u) != 0;
}

// ---------------- 图像缓冲合成 ----------------

void CvnsImageBuffer::rebuild_composite() {
    bool any_overlay = false;
    for (int i = 1; i < kCvnsLayers; ++i)
        if (layers[i]) { any_overlay = true; break; }
    if (!any_overlay || !layers[0]) {
        composited.clear();
        comp_w = comp_h = 0;
        return;
    }
    const CvnsImageLayer& base = *layers[0];
    int w = base.w, h = base.h;
    if (w <= 0 || h <= 0) return;
    std::vector<uint8_t> out = base.rgba;
    out.resize((size_t)w * (size_t)h * 4, 0);
    for (size_t i = 0; i < (size_t)w * (size_t)h; ++i) out[i * 4 + 3] = 255;
    for (int li = 1; li < kCvnsLayers; ++li) {
        if (!layers[li]) continue;
        const CvnsImageLayer& ov = *layers[li];
        int sw = ov.w, sh = ov.h;
        if (sw <= 0 || sh <= 0) continue;
        int src_x0 = ov.dx < 0 ? std::min(-ov.dx, sw) : 0;
        int src_y0 = ov.dy < 0 ? std::min(-ov.dy, sh) : 0;
        int dst_x0 = std::max(ov.dx, 0);
        int dst_y0 = std::max(ov.dy, 0);
        int cw = std::min(sw - src_x0, w - dst_x0);
        int ch = std::min(sh - src_y0, h - dst_y0);
        if (cw <= 0 || ch <= 0) continue;
        for (int row = 0; row < ch; ++row) {
            size_t sy = (size_t)(src_y0 + row) * (size_t)sw;
            size_t dy = (size_t)(dst_y0 + row) * (size_t)w;
            for (int col = 0; col < cw; ++col) {
                size_t s = (sy + (size_t)(src_x0 + col)) * 4;
                size_t d = (dy + (size_t)(dst_x0 + col)) * 4;
                if (s + 3 >= ov.rgba.size()) continue;
                uint16_t a = ov.rgba[s + 3];
                if (a == 0) continue;
                if (a == 255) {
                    out[d] = ov.rgba[s];
                    out[d + 1] = ov.rgba[s + 1];
                    out[d + 2] = ov.rgba[s + 2];
                    out[d + 3] = 255;
                } else {
                    uint32_t inv = 256 - a;
                    for (int c = 0; c < 3; ++c)
                        out[d + c] = (uint8_t)((inv * out[d + c] + (uint32_t)a * ov.rgba[s + c]) >> 8);
                    out[d + 3] = 255;
                }
            }
        }
    }
    composited.swap(out);
    comp_w = w;
    comp_h = h;
}

// ---------------- 淡入淡出推进 ----------------

static void cvns_advance_sprite(CvnsSprite& sp, uint32_t ms) {
    if (sp.has_anim) {
        uint32_t rem = ms;
        int guard = 0;
        while (rem > 0 && sp.has_anim && guard++ < 64) {
            if (sp.anim_remaining > rem) {
                sp.anim_remaining -= rem;
                break;
            }
            rem -= sp.anim_remaining;
            int nf = (sp.anim_frame >= 0 && sp.anim_frame < kCvnsAnimFrames) ? sp.frames[sp.anim_frame].next_frame : -1;
            if (nf < 0 || nf >= kCvnsAnimFrames) {
                sp.has_anim = false;
                break;
            }
            sp.anim_frame = (int16_t)nf;
            sp.apply_anim_frame(nf);
            sp.anim_remaining = sp.frames[nf].duration_ms > 0 ? (uint32_t)sp.frames[nf].duration_ms : 16;
        }
    }
    if (sp.has_tween) {
        uint64_t el = (uint64_t)sp.tw_elapsed + ms;
        if (el >= sp.tw_duration) {
            sp.tw_elapsed = sp.tw_duration;
            bool del = sp.finish_move();
            if (del) sp.finished_delete = true;
        } else if (sp.tw_duration > 0) {
            sp.tw_elapsed = (uint32_t)el;
            int64_t e = (int64_t)sp.tw_elapsed, d = (int64_t)sp.tw_duration;
            sp.x = (int)(sp.tw_start_x + (int64_t)(sp.tw_dst_x - sp.tw_start_x) * e / d);
            sp.y = (int)(sp.tw_start_y + (int64_t)(sp.tw_dst_y - sp.tw_start_y) * e / d);
            sp.alpha = (uint16_t)(sp.tw_start_alpha + (int64_t)(sp.tw_dst_alpha - sp.tw_start_alpha) * e / d);
        }
    }
}

void cvns_advance(CvnsScene& s, uint32_t ms) {
    for (int i = 0; i < kCvnsSprites; ++i) {
        if (!s.sprites[i]) continue;
        cvns_advance_sprite(*s.sprites[i], ms);
        if (s.sprites[i]->finished_delete) s.sprites[i].reset();
    }
    for (int m = 0; m < 4; ++m) {
        if (!s.cv_msg[m].exists) continue;
        for (int j = 0; j < 20; ++j) {
            if (!s.cv_msg[m].local_sprites[j]) continue;
            cvns_advance_sprite(*s.cv_msg[m].local_sprites[j], ms);
            if (s.cv_msg[m].local_sprites[j]->finished_delete) s.cv_msg[m].local_sprites[j].reset();
        }
    }
    if (!s.fade_exists) return;
    uint64_t el = (uint64_t)s.fade_elapsed + ms;
    if (el > 0xffffffffull) el = 0xffffffffull;
    s.fade_elapsed = (uint32_t)el;
    bool done = s.fade_duration == 0 || s.fade_elapsed >= s.fade_duration;
    uint16_t alpha;
    if (done) {
        alpha = s.fade_to_normal ? 256 : 0;
    } else {
        uint32_t frac = (uint32_t)(((uint64_t)s.fade_elapsed << 8) / s.fade_duration);
        alpha = s.fade_to_normal ? (uint16_t)frac : (uint16_t)(256 - std::min<uint32_t>(frac, 256));
    }
    s.clear_color = s.fade_color;
    s.layer_fade_alpha = alpha;
    if (done) s.fade_exists = false;
}

// ---------------- CVNS 消息窗口文本 ----------------

namespace {

inline bool cvns_is_sjis_lead(uint8_t b) { return (b >= 0x81 && b <= 0x9f) || (b >= 0xe0 && b <= 0xfc); }

// 把 CVNS 窗口状态同步到 vm.texts[w]（复用 CMVS 文本光栅 draw_text_object）
void cvns_sync_text(Ps2aVm& vm, int w) {
    CvnsWindow& win = vm.cvns.cv_win[w];
    TextObject& t = vm.texts[w];
    if (!win.exists) {
        t.exists = false;
        return;
    }
    t.exists = true;
    t.position[0] = win.position[0];
    t.position[1] = win.position[1];
    t.area[0] = win.area[0];
    t.area[1] = win.area[1];
    t.area[2] = win.area[2];
    t.area[3] = win.area[3];
    t.cursor[0] = win.cursor[0];
    t.cursor[1] = win.cursor[1];
    t.glyph_size = win.glyph_size;
    t.spacing[0] = win.spacing[0];
    t.spacing[1] = win.spacing[1];
    t.color = win.colors[0] & 0xffffffu;
    t.decoration_color = win.colors[1] & 0xffffffu;
    t.decoration = (int)std::min<uint32_t>(win.gradient_dir, 3);
    t.reveal[0] = win.reveal[0];
    t.reveal[1] = win.reveal[1];
    t.char_delay = win.char_delay_ms;
    t.layer = win.z;
    t.visible = win.visible && !win.paused;
    // draw_text_object 只有 t.raw 非空时才走「已记录字形」绘制路径（内容本身不参与排版），
    // 因此这里放一个占位符，让 CVNS 记录的 glyphs 被绘制。
    t.raw = "cvns";
    t.runs.clear();
    t.logical_size[0] = 800;
    t.logical_size[1] = 600;
    t.outline_mode = 2;
    t.cn = 0;
}

// 写入文本到窗口 w（CVNS 排版：逐字光标 + 行宽换行 + 逐字显示计时），规则见 cmvs-rs write_text_to_window
void cvns_write_text(Ps2aVm& vm, int w, const std::string& bytes, bool animated, bool instant) {
    CvnsWindow& win = vm.cvns.cv_win[w];
    if (!win.exists) return;
    TextObject& t = vm.texts[w];
    t.glyphs.clear();
    int limit = win.area[0] + win.area[2] - (win.glyph_size + win.spacing[0]);
    int line_step = win.glyph_size + win.spacing[1];
    int full_step = win.glyph_size + win.spacing[0];
    int half_step = (win.glyph_size >> 1) + win.spacing[0];
    int base_step = 0;
    if (animated && !instant) {
        int spd = (int)vm.text_speed;
        switch (spd) {
            case 0: base_step = 0; break;
            case 1: base_step = win.char_delay_ms >> 1; break;
            case 2: base_step = win.char_delay_ms; break;
            case 3: base_step = win.char_delay_ms * 3 / 2; break;
            case 4: base_step = win.char_delay_ms * 2; break;
            default: base_step = win.char_delay_ms; break;
        }
    }
    uint32_t total_delay = 0;
    bool wc_instant = false;
    auto push = [&](uint32_t code, int px, int py) {
        if (t.glyphs.size() >= 4096) return;
        TextGlyph g;
        g.code = code;
        g.x = px;
        g.y = py;
        g.size = win.glyph_size;
        g.color = win.colors[0] & 0xffffffu;
        g.decoration_color = win.colors[1] & 0xffffffu;
        g.gradient = std::min<uint32_t>(win.gradient_dir, 3);
        g.outline_mode = 2;
        bool is_anim = animated && !instant && !wc_instant && base_step > 0;
        if (is_anim) {
            g.active = true;
            g.shown = (total_delay == 0);
            g.delay_ms = total_delay;
            g.elapsed_ms = 0;
            g.duration_ms = win.reveal[1] > 0 ? (uint32_t)win.reveal[1] : 0;
            if (win.reveal[0] == 1) {
                g.reveal_mode = 1;
                g.opacity = total_delay == 0 ? 255 : 0;
                g.reveal_width = (uint32_t)win.glyph_size + 4;
            } else if (win.reveal[0] == 2) {
                g.reveal_mode = 2;
                g.opacity = 255;
                g.reveal_width = total_delay == 0 ? (uint32_t)win.glyph_size + 4 : 0;
            } else {
                g.reveal_mode = 0;
                g.opacity = 255;
                g.reveal_width = (uint32_t)win.glyph_size + 4;
            }
            total_delay += (uint32_t)base_step;
        } else {
            g.active = false;
            g.shown = true;
            g.opacity = 255;
            g.reveal_width = (uint32_t)win.glyph_size + 4;
        }
        t.glyphs.push_back(g);
    };
    size_t i = 0, n = bytes.size();
    while (i < n && bytes[i] != 0) {
        uint8_t b = (uint8_t)bytes[i];
        if (b == '\\') {
            char nx = (i + 1 < n) ? bytes[i + 1] : 0;
            if (nx == 'n') {
                win.cursor[0] = win.area[0];
                win.cursor[1] += line_step;
                i += 2;
                continue;
            }
            if (nx == 'c') {
                t.glyphs.clear();
                win.cursor[0] = win.area[0];
                win.cursor[1] = win.area[1];
                i += 2;
                continue;
            }
            if (nx == 'w') {
                char m = (i + 2 < n) ? bytes[i + 2] : 0;
                if (m == 'c') { wc_instant = true; total_delay = 0; }
                else if (m == 's') wc_instant = false;
                i += 3;
                continue;
            }
            i += 1;
            continue;
        }
        if (b == '{') {
            ++i;
            while (i < n && bytes[i] != 0 && bytes[i] != '/') {
                if (cvns_is_sjis_lead((uint8_t)bytes[i]) && i + 1 < n && bytes[i + 1] != 0) {
                    uint32_t code = ((uint32_t)(uint8_t)bytes[i] << 8) | (uint8_t)bytes[i + 1];
                    push(code, win.cursor[0], win.cursor[1]);
                    win.cursor[0] += full_step;
                    i += 2;
                } else {
                    ++i;
                }
            }
            if (i < n && bytes[i] == '/') ++i;
            while (i < n && bytes[i] != 0 && bytes[i] != '}') ++i;
            if (i < n && bytes[i] == '}') ++i;
            continue;
        }
        if (cvns_is_sjis_lead(b) && i + 1 < n && bytes[i + 1] != 0) {
            uint32_t code = ((uint32_t)b << 8) | (uint8_t)bytes[i + 1];
            i += 2;
            if (win.cursor[0] >= limit) {
                win.cursor[0] = win.area[0];
                win.cursor[1] += line_step;
            }
            push(code, win.cursor[0], win.cursor[1]);
            win.cursor[0] += full_step;
        } else {
            uint32_t code = b;
            i += 1;
            if (win.cursor[0] >= limit) {
                win.cursor[0] = win.area[0];
                win.cursor[1] += line_step;
            }
            push(code, win.cursor[0], win.cursor[1]);
            win.cursor[0] += half_step;
        }
    }
    t.cursor[0] = win.cursor[0];
    t.cursor[1] = win.cursor[1];
}

void cvns_win_default(CvnsWindow& win) {
    win = CvnsWindow{};
}

}  // namespace

void cvns_msg_set_cursor(CvnsScene& sc, int msg_idx, bool active) {
    if (msg_idx < 0 || msg_idx >= 4 || !sc.cv_msg[msg_idx].exists) return;
    CvnsMessageBox& msg = sc.cv_msg[msg_idx];
    if (!msg.local_sprites[1]) return;
    CvnsSprite& cur = *msg.local_sprites[1];
    if (active) {
        if (!cur.visible) {
            cur.visible = true;
            cur.start_anim(1);
        }
        cur.x = msg.x + msg.wait_cursor_offset[0];
        cur.y = msg.y + msg.wait_cursor_offset[1];
    } else if (cur.visible) {
        cur.stop_anim();
        cur.visible = false;
    }
}

// 消息框显示/隐藏时的本地精灵状态（对应 cmvs-rs CvnsMessage::show）
void cvns_msg_show(CvnsScene& sc, int m, bool show) {
    if (m < 0 || m >= 4 || !sc.cv_msg[m].exists) return;
    CvnsMessageBox& msg = sc.cv_msg[m];
    msg.visible = show;
    msg.paused = false;
    if (msg.win_slot >= 0 && msg.win_slot < 8 && sc.cv_win[msg.win_slot].exists) {
        sc.cv_win[msg.win_slot].visible = show;
        sc.cv_win[msg.win_slot].paused = false;
    }
    if (msg.local_sprites[0]) {
        if (show) {
            msg.local_sprites[0]->x = msg.x;
            msg.local_sprites[0]->y = msg.y;
        }
        msg.local_sprites[0]->visible = show;
    }
    for (int bi = 0; bi < 12; ++bi) {
        CvnsInlineButton& btn = msg.buttons[bi];
        if (!btn.enabled || btn.sprite_slot >= 20 || !msg.local_sprites[btn.sprite_slot]) continue;
        CvnsSprite& sp = *msg.local_sprites[btn.sprite_slot];
        if (show && btn.prev_state < 6) {
            const CvnsButtonState& st = btn.states[btn.prev_state];
            int dw = st.sw, dh = st.sh;
            if (st.image_slot >= 0 && st.image_slot < 6 && msg.local_images[st.image_slot]) {
                dw = msg.local_images[st.image_slot]->w;
                dh = msg.local_images[st.image_slot]->h;
            }
            sp.set_src_rect(st.image_slot, st.sx, st.sy, st.sw, st.sh, dw, dh, false, false);
            sp.x = msg.x + st.dx;
            sp.y = msg.y + st.dy;
        }
        sp.visible = show;
    }
    if (!show && msg.local_sprites[1]) {
        msg.local_sprites[1]->visible = false;
        msg.local_sprites[1]->stop_anim();
    }
    for (int slot = 0; slot < 20; ++slot) {
        if (!msg.attached_flags[slot] || !msg.local_sprites[slot]) continue;
        if (show) {
            msg.local_sprites[slot]->x = msg.x + msg.attached_offsets[slot][0];
            msg.local_sprites[slot]->y = msg.y + msg.attached_offsets[slot][1];
        }
        msg.local_sprites[slot]->visible = show;
    }
}

// 在画布上叠加消息框本地精灵（RGBA 混合，alpha = 像素 alpha × 精灵 alpha）
void cvns_render_messages(const CvnsScene& scene, int width, int height, std::vector<uint8_t>& rgba) {
    if (width <= 0 || height <= 0) return;
    for (int mi = 0; mi < 4; ++mi) {
        const CvnsMessageBox& msg = scene.cv_msg[mi];
        if (!msg.exists || !msg.visible) continue;
        for (int si = 0; si < 20; ++si) {
            const CvnsSprite* sp = msg.local_sprites[si].get();
            if (!sp || !sp->visible || sp->finished_delete || sp->alpha == 0) continue;
            if (sp->kind == CvnsSprite::kVideo) continue;
            if (sp->kind == CvnsSprite::kSolid) {
                int sw = sp->src_rect[2] - sp->src_rect[0], sh = sp->src_rect[3] - sp->src_rect[1];
                if (sw <= 0 || sh <= 0) continue;
                int dx0 = std::max(0, sp->x - sp->origin_x), dy0 = std::max(0, sp->y - sp->origin_y);
                int dx1 = std::min(width, sp->x - sp->origin_x + sw), dy1 = std::min(height, sp->y - sp->origin_y + sh);
                uint8_t r = R(sp->solid_color), g = G(sp->solid_color), b = B(sp->solid_color);
                uint32_t a = std::min<uint32_t>(sp->alpha, 256);
                for (int y = dy0; y < dy1; ++y)
                    for (int x = dx0; x < dx1; ++x) {
                        uint8_t* d = &rgba[((size_t)y * width + x) * 4];
                        d[0] = (uint8_t)((a * r + (256 - a) * d[0]) >> 8);
                        d[1] = (uint8_t)((a * g + (256 - a) * d[1]) >> 8);
                        d[2] = (uint8_t)((a * b + (256 - a) * d[2]) >> 8);
                    }
                continue;
            }
            int img_i = sp->image_slot;
            if (img_i < 0 || img_i >= 6 || !msg.local_images[img_i]) continue;
            const CvnsLocalImage& li = *msg.local_images[img_i];
            int sx = sp->src_rect[0], sy = sp->src_rect[1], ex = sp->src_rect[2], ey = sp->src_rect[3];
            int dx = sp->x - sp->origin_x, dy = sp->y - sp->origin_y;
            int x0 = std::max(sx, 0), y0 = std::max(sy, 0);
            int x1 = std::min(ex, li.w), y1 = std::min(ey, li.h);
            if (x1 <= x0 || y1 <= y0) continue;
            dx += x0 - sx;
            dy += y0 - sy;
            uint32_t salpha = std::min<uint32_t>(sp->alpha, 256);
            for (int yy = y0; yy < y1; ++yy) {
                int ty = dy + (yy - y0);
                if (ty < 0 || ty >= height) continue;
                for (int xx = x0; xx < x1; ++xx) {
                    int tx = dx + (xx - x0);
                    if (tx < 0 || tx >= width) continue;
                    const uint8_t* s = &li.rgba[((size_t)yy * li.w + xx) * 4];
                    uint32_t pa = li.use_alpha ? s[3] : 255;
                    uint32_t a = (salpha * pa) >> 8;
                    if (a == 0) continue;
                    uint8_t* d = &rgba[((size_t)ty * width + tx) * 4];
                    if (a >= 256) {
                        d[0] = s[0]; d[1] = s[1]; d[2] = s[2];
                    } else {
                        uint32_t inv = 256 - a;
                        d[0] = (uint8_t)((inv * d[0] + a * s[0]) >> 8);
                        d[1] = (uint8_t)((inv * d[1] + a * s[1]) >> 8);
                        d[2] = (uint8_t)((inv * d[2] + a * s[2]) >> 8);
                    }
                }
            }
        }
    }
}

// ---------------- 命令处理（由 Ps2aVm::handle_system 调用） ----------------

int Ps2aVm::handle_cvns(uint32_t sys_pc, uint16_t cmd, int nargs) {
    (void)nargs;
    // 只接管 CVNS 专属场景/图像/淡入淡出命令；其余（含 0x412/0x42a/0x52c 等通用命令）交回 switch
    switch (cmd) {
        case 0x402: case 0x403: case 0x404: case 0x407: case 0x41c: case 0x41f:
        case 0x408: case 0x409: case 0x40b: case 0x40c: case 0x40d:
        case 0x425: case 0x426: case 0x42d: case 0x42f: case 0x417: case 0x42e:
        case 0x433: case 0x438: case 0x439: case 0x43a: case 0x43b: case 0x43c: case 0x43d:
        case 0x440: case 0x442: case 0x447: case 0x46b: case 0x46c: case 0x46e:
        case 0x450: case 0x451: case 0x452: case 0x453: case 0x455: case 0x456: case 0x457:
        case 0x458: case 0x459: case 0x45a: case 0x45b: case 0x45c: case 0x45d: case 0x45e:
        case 0x45f: case 0x461: case 0x462: case 0x463: case 0x464: case 0x465: case 0x466:
        case 0x467: case 0x618: case 0x61c: case 0x61e: case 0x61f:
        case 0x470: case 0x471: case 0x472: case 0x474: case 0x475: case 0x476: case 0x477:
        case 0x478: case 0x479: case 0x47a: case 0x47b: case 0x47c: case 0x47d: case 0x47e:
        case 0x47f: case 0x480: case 0x481: case 0x482: case 0x483: case 0x484: case 0x485:
        case 0x486: case 0x488: case 0x48b: case 0x490: case 0x491: case 0x492: case 0x493:
        case 0x494: case 0x498: case 0x499: case 0x49b: case 0x49c: case 0x49d:
        case 0x588: case 0x589: case 0x58a: case 0x58b: case 0x58c: case 0x58d: case 0x58e:
        case 0x58f: case 0x590: case 0x591: case 0x592: case 0x593: case 0x594: case 0x595:
        case 0x596:
        // CVNS 音频命令（映射到现有 AudioEvent 通道，由 CmvsEngine::process_audio_events 消费）
        case 0x4a0: case 0x4a4: case 0x4a7: case 0x4ac: case 0x4ad: case 0x4ae: case 0x4af:
        case 0x4b0: case 0x4b1: case 0x4b2: case 0x4b3: case 0x4b4: case 0x4b5: case 0x4b6:
        case 0x4b7: case 0x4b8: case 0x4b9: case 0x4ba: case 0x4bb: case 0x4bc: case 0x4bd:
        case 0x4be: case 0x4bf: case 0x4c0: case 0x4c5: case 0x4c6: case 0x4c7: case 0x4ef:
        case 0x4ff:
        // CVNS 消息窗口（0x4d0..）与消息框（0x510..）
        case 0x4d0: case 0x4d1: case 0x4d2: case 0x4d3: case 0x4d4: case 0x4d5: case 0x4d6:
        case 0x4d7: case 0x4d8: case 0x4d9: case 0x4dc: case 0x4dd: case 0x4de: case 0x4df:
        case 0x500: case 0x501: case 0x608: case 0x609: case 0x60a: case 0x60b: case 0x60f:
        case 0x510: case 0x511: case 0x512: case 0x513: case 0x514: case 0x515: case 0x516:
        case 0x517: case 0x518: case 0x519: case 0x51a: case 0x51b: case 0x51d: case 0x51e:
        case 0x51f: case 0x520: case 0x521: case 0x522: case 0x523: case 0x524: case 0x525:
        case 0x526: case 0x527: case 0x553: case 0x610: case 0x611: case 0x630: case 0x631:
        case 0x530: case 0x531: case 0x534: case 0x535: case 0x538: case 0x539: case 0x53a:
        case 0x53c: case 0x53d: case 0x53e: case 0x540: case 0x543: case 0x544: case 0x545:
        case 0x548: case 0x54f: case 0x550: case 0x551: case 0x554: case 0x555: case 0x556:
        case 0x557:
            break;
        // 0x4a0+ 音频 / 0x4c0 电影 / 消息窗口等在别处处理
        default:
            return -1;
    }
    auto A = [this](int i) -> uint32_t { return peek_u32(4 + i * 4); };
    CvnsScene& sc = cvns;
    auto check_img = [&](uint32_t slot) -> int {
        return slot < (uint32_t)kCvnsImages ? (int)slot : -1;
    };
    auto check_spr = [&](uint32_t slot) -> int {
        return slot < (uint32_t)kCvnsSprites ? (int)slot : -1;
    };
    auto str = [&](uint32_t ref) -> std::string {
        try {
            return resolve_strref(ref);
        } catch (const std::exception&) {
            return std::string();
        }
    };
    // 等待结束后重新执行同一条命令：跳过副作用直接完成
    if (cvns_wait_resume_cmd != 0 && cmd == cvns_wait_resume_cmd && sys_pc == cvns_wait_resume_pc) {
        cvns_wait_resume_cmd = 0;
        return 0;
    }
    switch (cmd) {
        // ---- 计时/启动/输入 ----
        case 0x402: sc.used = true; sys_int[0] = A(0); return 0;  // 帧间隔设置
        case 0x403: sys_int[0] = 17; return 0;
        case 0x404: return 0;
        case 0x407: sys_int[0] = 60; return 0;
        case 0x41c: sys_int[4] = 20260101; sys_int[5] = 0; sys_int[6] = 4; return 0;
        case 0x41f: return 0;
        case 0x425: case 0x426: case 0x42d: case 0x42f: return 0;
        case 0x417: case 0x42e: sys_int[0] = 1; return 0;
        case 0x433: set_pointer((int)S32(A(0)), (int)S32(A(1))); return 0;
        case 0x438: sys_int[0] = 0; return 0;
        case 0x439: case 0x43b: case 0x46e: return 0;
        case 0x43a: sys_int[0] = 0; return 0;
        case 0x43c: sys_int[0] = 1; return 0;
        case 0x43d: sys_int[0] = 0; return 0;
        case 0x440: {
            // 输入位掩码（bit0 左键按下边沿，bit2/3/5/6/7 确认/取消/等按住，bit24/25 左/右键按住）
            uint32_t mask = 0;
            if (input_pressed_set.count(0)) mask |= 1;
            if (input_pressed_set.count(20)) mask |= 2;
            if (input_held(0)) mask |= 1 << 24;
            if (input_held(20)) mask |= 1 << 25;
            sys_int[0] = mask;
            return 0;
        }
        case 0x442: {
            uint32_t code = A(0);
            uint32_t v = 0;
            if (code == 1) v = input_pressed_set.count(0) ? 1 : 0;
            else if (code == 2) v = input_pressed_set.count(20) ? 1 : 0;
            else if (code == 3) v = 0;
            else if (code >= 0x100 && code <= 0x106) {
                int a = (int)(code - 0x100);
                if (a == 0) v = input_held(0) ? 1 : 0;
                else if (a == 1) v = input_held(20) ? 1 : 0;
            }
            sys_int[0] = v;
            return 0;
        }
        case 0x447: sys_int[0] = (input_held(7) || input_held(8)) ? 1 : 0; return 0;
        case 0x46b: case 0x46c: return 0;

        // ---- 场景背景/清屏/淡入淡出图层（0x408/409/40b/40c/40d 在 handle_system 前不冲突，这里接管） ----
        case 0x408:  // 背景清屏开关
            sc.used = true;
            sc.backdrop_enabled = A(0) != 0;
            return 0;
        case 0x409: {  // 渐变叠层：alpha(4), color(8)
            sc.used = true;
            sc.clear_color = A(1) & 0x00ffffffu;
            sc.layer_fade_alpha = (uint16_t)std::min<uint32_t>(A(0), 256);
            sc.fade_exists = false;
            return 0;
        }
        case 0x40b:  // 填充清屏色
            sc.used = true;
            sc.clear_color = A(0) & 0x00ffffffu;
            return 0;
        case 0x40c: case 0x40d:
            return 0;
        case 0x450: {
            int idx = check_img(A(0));
            if (idx < 0) return 0;
            sc.used = true;
            int w = (int)S32(A(1)), h = (int)S32(A(2));
            auto buf = std::make_unique<CvnsImageBuffer>();
            auto l0 = std::make_unique<CvnsImageLayer>();
            fill_layer(*l0, w, h, 0);
            buf->layers[0] = std::move(l0);
            sc.images[idx] = std::move(buf);
            return 0;
        }
        case 0x451: case 0x452: case 0x465: {
            int idx = check_img(A(0));
            if (idx < 0) return 0;
            sc.used = true;
            std::string name = str(A(1));
            bool use_alpha = (cmd == 0x451) ? (A(2) != 0) : (A(3) != 0);
            auto l = std::make_unique<CvnsImageLayer>();
            fetch_layer(*this, name, *l);
            l->use_alpha = use_alpha;
            if (cmd == 0x452) l->part = std::to_string(A(2));
            auto buf = std::make_unique<CvnsImageBuffer>();
            buf->layers[0] = std::move(l);
            sc.images[idx] = std::move(buf);
            return 0;
        }
        case 0x453: case 0x464: {
            int idx = check_img(A(0));
            if (idx < 0 || !sc.images[idx]) return 0;
            sc.used = true;
            uint32_t layer = A(1);
            if (layer >= (uint32_t)kCvnsLayers) return 0;
            int dx = (int)S32(A(2)), dy = (int)S32(A(3));
            std::string name = str(A(4));
            bool use_alpha = (cmd == 0x453) ? (A(5) != 0) : (A(6) != 0);
            auto l = std::make_unique<CvnsImageLayer>();
            fetch_layer(*this, name, *l);
            l->dx = dx;
            l->dy = dy;
            l->use_alpha = use_alpha;
            sc.images[idx]->layers[layer] = std::move(l);
            return 0;
        }
        case 0x455: {
            int idx = check_img(A(0));
            if (idx >= 0) sc.images[idx].reset();
            return 0;
        }
        case 0x456:
            for (auto& b : sc.images) b.reset();
            sc.used = true;
            return 0;
        case 0x457: {
            int idx = check_img(A(0));
            uint32_t layer = A(1);
            if (idx < 0 || !sc.images[idx] || layer == 0 || layer >= (uint32_t)kCvnsLayers) return 0;
            sc.images[idx]->layers[layer].reset();
            bool any = false;
            for (int i = 1; i < kCvnsLayers; ++i)
                if (sc.images[idx]->layers[i]) { any = true; break; }
            if (!any) {
                sc.images[idx]->composited.clear();
                sc.images[idx]->comp_w = sc.images[idx]->comp_h = 0;
            }
            return 0;
        }
        case 0x458: {
            int idx = check_img(A(0));
            if (idx >= 0 && sc.images[idx]) sc.images[idx]->rebuild_composite();
            return 0;
        }
        case 0x459: {
            int idx = check_img(A(0));
            if (idx >= 0 && sc.images[idx] && sc.images[idx]->layers[0]) {
                sys_int[0] = 1;
                sys_int[1] = (uint32_t)sc.images[idx]->layers[0]->w;
                sys_int[2] = (uint32_t)sc.images[idx]->layers[0]->h;
            } else {
                sys_int[0] = 0;
            }
            return 0;
        }
        case 0x45a: {  // 截屏到图像槽：简化（未接渲染捕获）
            sc.used = true;
            sys_int[0] = 0;
            return 0;
        }
        case 0x45b: {
            int idx = check_img(A(0));
            sys_int[0] = (idx >= 0 && sc.images[idx]) ? 1 : 0;
            return 0;
        }
        case 0x45c: {
            int dst = check_img(A(0)), src = check_img(A(1));
            if (dst >= 0 && src >= 0 && sc.images[src]) sc.images[dst] = std::move(sc.images[src]);
            return 0;
        }
        case 0x45d: {
            int dst = check_img(A(0)), src = check_img(A(1));
            if (dst < 0 || src < 0) return 0;
            if (sc.images[src]) {
                auto buf = std::make_unique<CvnsImageBuffer>();
                for (int i = 0; i < kCvnsLayers; ++i)
                    if (sc.images[src]->layers[i])
                        buf->layers[i] = std::make_unique<CvnsImageLayer>(*sc.images[src]->layers[i]);
                buf->composited = sc.images[src]->composited;
                buf->comp_w = sc.images[src]->comp_w;
                buf->comp_h = sc.images[src]->comp_h;
                sc.images[dst] = std::move(buf);
            }
            return 0;
        }
        case 0x45e: case 0x45f: case 0x461: case 0x618:  // 过滤/着色：暂不实现
            return 0;
        case 0x462: {
            int idx = check_img(A(0));
            uint32_t layer = A(1);
            if (idx >= 0 && sc.images[idx] && layer < (uint32_t)kCvnsLayers && sc.images[idx]->layers[layer]) {
                sys_int[0] = 1;
                sys_int[1] = (uint32_t)sc.images[idx]->layers[layer]->w;
                sys_int[2] = (uint32_t)sc.images[idx]->layers[layer]->h;
            } else {
                sys_int[0] = 0;
            }
            return 0;
        }
        case 0x463: {
            int idx = check_img(A(0));
            uint32_t layer = A(1);
            if (idx < 0 || !sc.images[idx]) return 0;
            int dx = (int)S32(A(2)), dy = (int)S32(A(3));
            for (int i = 0; i < kCvnsLayers; ++i) {
                if (layer < (uint32_t)kCvnsLayers) {
                    if (i == (int)layer && sc.images[idx]->layers[i]) {
                        sc.images[idx]->layers[i]->dx = dx;
                        sc.images[idx]->layers[i]->dy = dy;
                    }
                    break;
                }
                if (!sc.images[idx]->layers[i]) break;
                sc.images[idx]->layers[i]->dx = dx;
                sc.images[idx]->layers[i]->dy = dy;
            }
            return 0;
        }
        case 0x466: {
            int idx = check_img(A(0));
            if (idx < 0 || !sc.images[idx] || !sc.images[idx]->layers[0]) return 0;
            CvnsImageLayer& l0 = *sc.images[idx]->layers[0];
            fill_layer(l0, l0.w, l0.h, A(1));
            return 0;
        }
        case 0x467: {
            int dst = check_img(A(0)), src = check_img(A(2));
            uint32_t dl = A(1), sl = A(3);
            if (dst < 0 || src < 0 || dl >= (uint32_t)kCvnsLayers || sl >= (uint32_t)kCvnsLayers) return 0;
            if (!sc.images[src] || !sc.images[dst] || !sc.images[src]->layers[sl]) return 0;
            auto cp = std::make_unique<CvnsImageLayer>(*sc.images[src]->layers[sl]);
            cp->dx = (int)S32(A(4));
            cp->dy = (int)S32(A(5));
            sc.images[dst]->layers[dl] = std::move(cp);
            return 0;
        }
        case 0x61c: {
            int idx = check_img(A(0));
            int x = (int)S32(A(1)), y = (int)S32(A(2));
            uint32_t rgb = 0;
            if (idx >= 0 && sc.images[idx] && sc.images[idx]->layers[0]) {
                const CvnsImageLayer& l0 = *sc.images[idx]->layers[0];
                if (x >= 0 && y >= 0 && x < l0.w && y < l0.h) {
                    size_t i = ((size_t)y * (size_t)l0.w + (size_t)x) * 4;
                    if (i + 3 < l0.rgba.size())
                        rgb = ((uint32_t)l0.rgba[i] << 16) | ((uint32_t)l0.rgba[i + 1] << 8) | l0.rgba[i + 2];
                }
            }
            sys_int[0] = rgb;
            return 0;
        }
        case 0x61e: {  // 加载掩码图：忽略
            sc.used = true;
            return 0;
        }
        case 0x61f:
            return 0;

        // ---- 精灵 ----
        case 0x470: case 0x471: {
            int slot = check_spr(A(0));
            sc.used = true;
            if (slot < 0) return 0;
            auto s = std::make_unique<CvnsSprite>();
            s->kind = (cmd == 0x471) ? CvnsSprite::kVideo : CvnsSprite::kImage;
            sc.sprites[slot] = std::move(s);
            return 0;
        }
        case 0x472: {
            int slot = check_spr(A(0));
            sc.used = true;
            if (slot < 0) return 0;
            auto s = std::make_unique<CvnsSprite>();
            s->kind = CvnsSprite::kSolid;
            s->solid_color = A(5);
            s->x = (int)S32(A(1));
            s->y = (int)S32(A(2));
            s->w = (int)S32(A(3));
            s->h = (int)S32(A(4));
            s->src_rect[0] = 0;
            s->src_rect[1] = 0;
            s->src_rect[2] = s->w;
            s->src_rect[3] = s->h;
            sc.sprites[slot] = std::move(s);
            return 0;
        }
        case 0x474: {
            int slot = check_spr(A(0));
            if (slot >= 0) sc.sprites[slot].reset();
            return 0;
        }
        case 0x475:
            for (auto& s : sc.sprites) s.reset();
            sc.used = true;
            return 0;
        case 0x476: case 0x477: {
            int slot = check_spr(A(0));
            if (slot < 0 || !sc.sprites[slot]) return 0;
            sc.used = true;
            uint32_t img = A(1);
            int sx = (int)S32(A(2)), sy = (int)S32(A(3)), sw = (int)S32(A(4)), sh = (int)S32(A(5));
            if (img >= (uint32_t)kCvnsImages || !sc.images[img] || !sc.images[img]->layers[0]) return 0;
            int dw = sc.images[img]->layers[0]->w, dh = sc.images[img]->layers[0]->h;
            CvnsSprite& sp = *sc.sprites[slot];
            if (sp.kind == CvnsSprite::kSolid) return 0;
            sp.set_src_rect((int)img, sx, sy, sw, sh, dw, dh, cmd == 0x476, cmd == 0x477);
            return 0;
        }
        case 0x478: {
            int slot = check_spr(A(0)), img = check_img(A(1));
            if (slot < 0 || img < 0 || !sc.sprites[slot] || !sc.images[img]) return 0;
            sc.sprites[slot]->image_slot = (int16_t)img;
            return 0;
        }
        case 0x479: case 0x47a: {
            int slot = check_spr(A(0));
            if (slot < 0 || !sc.sprites[slot]) return 0;
            sc.used = true;
            CvnsSprite& sp = *sc.sprites[slot];
            sp.x = (int)S32(A(1));
            sp.y = (int)S32(A(2));
            if (cmd == 0x479) {
                int sw = sp.src_rect[2] - sp.src_rect[0];
                int sh = sp.src_rect[3] - sp.src_rect[1];
                sp.w = std::max(0, sw);
                sp.h = std::max(0, sh);
            }
            return 0;
        }
        case 0x47b: {
            int slot = check_spr(A(0));
            if (slot < 0 || !sc.sprites[slot]) return 0;
            int z = (int)S32(A(1));
            if (z >= 0 && z < kCvnsZBuckets) sc.sprites[slot]->z = z;
            return 0;
        }
        case 0x47c: {
            int slot = check_spr(A(0));
            if (slot < 0 || !sc.sprites[slot]) return 0;
            uint32_t a = A(1);
            sc.sprites[slot]->alpha = (uint16_t)std::min<uint32_t>(a, 256);
            return 0;
        }
        case 0x47d: {
            int slot = check_spr(A(0));
            if (slot < 0 || !sc.sprites[slot]) return 0;
            sc.sprites[slot]->blend_mode = (int16_t)S32(A(1));
            return 0;
        }
        case 0x47e: {
            int slot = check_spr(A(0));
            if (slot < 0 || !sc.sprites[slot]) return 0;
            sc.sprites[slot]->color = A(1) & 0x00ffffffu;
            sc.sprites[slot]->color_strength = (int16_t)S32(A(2));
            return 0;
        }
        case 0x47f: {
            int slot = check_spr(A(0));
            if (slot < 0 || !sc.sprites[slot]) return 0;
            sc.sprites[slot]->origin_x = (int)S32(A(1));
            sc.sprites[slot]->origin_y = (int)S32(A(2));
            return 0;
        }
        case 0x480: {
            int slot = check_spr(A(0));
            if (slot < 0 || !sc.sprites[slot]) return 0;
            int deg = (int)S32(A(1));
            if (deg < 0) deg = -deg;
            sc.sprites[slot]->rotation = deg % 360;
            return 0;
        }
        case 0x481: {
            int slot = check_spr(A(0));
            if (slot < 0 || !sc.sprites[slot]) return 0;
            sc.sprites[slot]->scale_x = (int)S32(A(1));
            sc.sprites[slot]->scale_y = (int)S32(A(2));
            return 0;
        }
        case 0x482: {
            int slot = check_spr(A(0));
            if (slot < 0 || !sc.sprites[slot]) return 0;
            sc.sprites[slot]->visible = A(1) != 0;
            return 0;
        }
        case 0x483: {
            int slot = check_spr(A(0));
            sys_int[0] = (slot >= 0 && sc.sprites[slot]) ? 1 : 0;
            return 0;
        }
        case 0x484: case 0x485: case 0x486: {
            int slot = check_spr(A(0));
            if (slot < 0 || !sc.sprites[slot]) return 0;
            const CvnsSprite& sp = *sc.sprites[slot];
            if (cmd == 0x484) {
                sys_int[1] = (uint32_t)sp.x;
                sys_int[2] = (uint32_t)sp.y;
            } else if (cmd == 0x485) {
                sys_int[1] = (uint32_t)sp.w;
                sys_int[2] = (uint32_t)sp.h;
            } else {
                sys_int[0] = (uint32_t)sp.z;
            }
            return 0;
        }
        case 0x488: {
            int dst = check_spr(A(0)), src = check_spr(A(1));
            if (dst >= 0 && src >= 0 && sc.sprites[src]) sc.sprites[dst] = std::move(sc.sprites[src]);
            return 0;
        }
        case 0x48b: {
            int slot = check_spr(A(0));
            if (slot >= 0 && sc.sprites[slot]) sc.sprites[slot]->flags = A(1);
            return 0;
        }
        case 0x490: case 0x491: {
            int slot = check_spr(A(0));
            if (slot < 0 || !sc.sprites[slot]) return 0;
            uint32_t frame = A(1);
            if (frame >= (uint32_t)kCvnsAnimFrames) return 0;
            CvnsSprite& sp = *sc.sprites[slot];
            CvnsAnimFrame f;
            f.next_frame = (int16_t)S32(A(2));
            f.duration_ms = (int16_t)S32(A(3));
            f.image_slot = (int16_t)S32(A(4));
            f.sx = (int16_t)S32(A(5));
            f.sy = (int16_t)S32(A(6));
            f.sw = (int16_t)S32(A(7));
            f.sh = (int16_t)S32(A(8));
            f.ox = (int16_t)S32(A(9));
            f.oy = (int16_t)S32(A(10));
            if (cmd == 0x490) {
                int pl = (int)S32(A(11));
                if (pl >= 0 && pl < kCvnsPlaylists) sp.playlists[pl] = (int16_t)frame;
            }
            sp.frames[frame] = f;
            return 0;
        }
        case 0x492: {
            int slot = check_spr(A(0));
            if (slot >= 0 && sc.sprites[slot]) sc.sprites[slot]->start_anim((int16_t)S32(A(1)));
            return 0;
        }
        case 0x493: {
            int slot = check_spr(A(0));
            if (slot >= 0 && sc.sprites[slot]) sc.sprites[slot]->stop_anim();
            return 0;
        }
        case 0x494: {
            int slot = check_spr(A(0));
            if (slot < 0 || !sc.sprites[slot]) return 0;
            sys_int[0] = (uint32_t)(int32_t)(sc.sprites[slot]->has_anim ? sc.sprites[slot]->anim_track : -1);
            return 0;
        }
        case 0x498: case 0x49c: {
            int slot = check_spr(A(0));
            if (slot < 0 || !sc.sprites[slot]) return 0;
            sc.used = true;
            CvnsSprite& sp = *sc.sprites[slot];
            int dst_x = (int)S32(A(1)), dst_y = (int)S32(A(2));
            int sh = (cmd == 0x49c) ? 2 : 0;
            int ctrl_x = (cmd == 0x49c) ? (int)S32(A(3)) : 0;
            int ctrl_y = (cmd == 0x49c) ? (int)S32(A(4)) : 0;
            int dst_alpha = (int)S32(A(3 + sh));
            uint32_t flags = A(4 + sh);
            bool show = A(5 + sh) != 0;
            uint32_t duration = A(6 + sh);
            sp.has_tween = true;
            sp.tw_start_x = sp.x;
            sp.tw_start_y = sp.y;
            sp.tw_start_alpha = sp.alpha;
            sp.tw_dst_x = dst_x;
            sp.tw_dst_y = dst_y;
            sp.tw_ctrl_x = ctrl_x;
            sp.tw_ctrl_y = ctrl_y;
            sp.tw_dst_alpha = dst_alpha;
            sp.tw_flags = flags;
            sp.tw_duration = duration;
            sp.tw_elapsed = 0;  // 由 cvns_advance 按帧推进（0x49b 查询剩余、0x499 立即完成）
            sp.tw_delay = 0;
            if (sp.tw_duration == 0) {
                sp.x = dst_x;
                sp.y = dst_y;
                sp.alpha = (uint16_t)std::max(0, std::min(256, dst_alpha));
            }
            if (show) sp.visible = true;
            return 0;
        }
        case 0x499: {
            int slot = check_spr(A(0));
            if (slot < 0) return 0;
            bool remove = false;
            if (sc.sprites[slot]) remove = sc.sprites[slot]->finish_move();
            if (remove) sc.sprites[slot].reset();
            return 0;
        }
        case 0x49b: {
            int slot = check_spr(A(0));
            int rem = -1;
            if (slot >= 0 && sc.sprites[slot] && sc.sprites[slot]->has_tween) {
                uint32_t d = sc.sprites[slot]->tw_duration, e = sc.sprites[slot]->tw_elapsed;
                rem = (int)(d > e ? d - e : 0);
            }
            sys_int[0] = (uint32_t)rem;
            return 0;
        }
        case 0x49d: return 0;
        case 0x588: case 0x589:  // 遮罩转场：暂不实现
            sc.used = true;
            sys_int[0] = 0;
            return 0;
        case 0x58a: sys_int[0] = 0xffffffffu; return 0;
        case 0x58b: return 0;
        case 0x58c: sys_int[0] = 0; return 0;
        case 0x58d:  // 幕布：忽略
            sc.used = true;
            return 0;
        case 0x58e: sys_int[0] = 0; return 0;
        case 0x58f: {  // 开始渐变：arg0 = to_normal(0 淡入颜色/1 淡回正常), arg1 = 颜色, arg2 = 时长 ms
            sc.used = true;
            sc.fade_exists = true;
            sc.fade_to_normal = A(0) != 0;
            sc.fade_color = A(1) & 0x00ffffffu;
            sc.fade_duration = A(2);
            sc.fade_elapsed = 0;
            sys_int[0] = 1;
            return 0;
        }
        case 0x590: {
            if (!sc.fade_exists) sys_int[0] = 0xffffffffu;
            else sys_int[0] = sc.fade_duration > sc.fade_elapsed ? sc.fade_duration - sc.fade_elapsed : 0;
            return 0;
        }
        case 0x591: {  // 停止渐变：立即到达终点
            if (sc.fade_exists) {
                sc.clear_color = sc.fade_color;
                sc.layer_fade_alpha = sc.fade_to_normal ? 256 : 0;
                sc.fade_exists = false;
            }
            return 0;
        }
        case 0x592: {  // 等待渐变结束
            sys_int[0] = 0;
            if (!sc.fade_exists) return 0;
            cvns_wait_slot = slot;
            cvns_wait_pc = sys_pc;
            cvns_wait_cmd = cmd;
            return 1;
        }
        // ---- CVNS 消息窗口 0x4d0.. / 消息框 0x510.. ----
        case 0x4d0: {  // 创建消息窗口
            int w = (int)A(0);
            if (w >= 0 && w < 8) {
                sc.used = true;
                cvns_win_default(sc.cv_win[w]);
                sc.cv_win[w].exists = true;
                cvns_sync_text(*this, w);
            }
            return 0;
        }
        case 0x4d1: {  // 删除消息窗口
            int w = (int)A(0);
            if (w >= 0 && w < 8) {
                sc.cv_win[w].exists = false;
                cvns_sync_text(*this, w);
            }
            return 0;
        }
        case 0x4d2: {  // 窗口位置
            int w = (int)A(0);
            if (w < 0 || w >= 8 || !sc.cv_win[w].exists) return 0;
            sc.cv_win[w].position[0] = (int)S32(A(1));
            sc.cv_win[w].position[1] = (int)S32(A(2));
            cvns_sync_text(*this, w);
            return 0;
        }
        case 0x4d3: {  // 窗口尺寸
            int w = (int)A(0);
            if (w < 0 || w >= 8 || !sc.cv_win[w].exists) return 0;
            sc.cv_win[w].size[0] = (int)S32(A(1));
            sc.cv_win[w].size[1] = (int)S32(A(2));
            return 0;
        }
        case 0x4d4: {  // 文本区域
            int w = (int)A(0);
            if (w < 0 || w >= 8 || !sc.cv_win[w].exists) return 0;
            CvnsWindow& win = sc.cv_win[w];
            win.area[0] = (int)S32(A(1)); win.area[1] = (int)S32(A(2));
            win.area[2] = (int)S32(A(3)); win.area[3] = (int)S32(A(4));
            win.cursor[0] = win.area[0]; win.cursor[1] = win.area[1];
            cvns_sync_text(*this, w);
            return 0;
        }
        case 0x4d5: {  // 清空窗口文本
            int w = (int)A(0);
            if (w < 0 || w >= 8 || !sc.cv_win[w].exists) return 0;
            texts[w].glyphs.clear();
            sc.cv_win[w].cursor[0] = sc.cv_win[w].area[0];
            sc.cv_win[w].cursor[1] = sc.cv_win[w].area[1];
            cvns_sync_text(*this, w);
            return 0;
        }
        case 0x4d6: {  // 字体大小/字距/行距
            int w = (int)A(0);
            if (w < 0 || w >= 8 || !sc.cv_win[w].exists) return 0;
            int size = (int)S32(A(1)), sx = (int)S32(A(2)), sy = (int)S32(A(3));
            if (size > 0) sc.cv_win[w].glyph_size = size;
            if (sx >= 0) sc.cv_win[w].spacing[0] = sx;
            if (sy >= 0) sc.cv_win[w].spacing[1] = sy;
            cvns_sync_text(*this, w);
            return 0;
        }
        case 0x4d7: {  // 字体名
            int w = (int)A(0);
            if (w < 0 || w >= 8 || !sc.cv_win[w].exists) return 0;
            sc.cv_win[w].face = str(A(1));
            cvns_sync_text(*this, w);
            return 0;
        }
        case 0x4d8: {  // 文本颜色（上/下渐变）
            int w = (int)A(0);
            if (w < 0 || w >= 8 || !sc.cv_win[w].exists) return 0;
            uint32_t top = A(1), bottom = A(2);
            if ((top & 0xff000000u) == 0) sc.cv_win[w].colors[0] = top;
            if ((bottom & 0xff000000u) == 0) sc.cv_win[w].colors[1] = bottom;
            cvns_sync_text(*this, w);
            return 0;
        }
        case 0x4d9: {  // 禁则开关
            int w = (int)A(0);
            if (w >= 0 && w < 8 && sc.cv_win[w].exists) sc.cv_win[w].kinsoku = A(1) != 0;
            return 0;
        }
        case 0x4dc: {  // 逐字显示模式/时长
            int w = (int)A(0);
            if (w < 0 || w >= 8 || !sc.cv_win[w].exists) return 0;
            sc.cv_win[w].reveal[0] = (int)S32(A(1));
            sc.cv_win[w].reveal[1] = (int)S32(A(2));
            cvns_sync_text(*this, w);
            return 0;
        }
        case 0x4dd: {  // 逐字间隔
            int w = (int)A(0);
            if (w < 0 || w >= 8 || !sc.cv_win[w].exists) return 0;
            sc.cv_win[w].char_delay_ms = (int)S32(A(1));
            cvns_sync_text(*this, w);
            return 0;
        }
        case 0x4de: {  // 光标位置
            int w = (int)A(0);
            if (w < 0 || w >= 8 || !sc.cv_win[w].exists) return 0;
            sc.cv_win[w].cursor[0] = (int)S32(A(1));
            sc.cv_win[w].cursor[1] = (int)S32(A(2));
            cvns_sync_text(*this, w);
            return 0;
        }
        case 0x4df: {  // 立即显示窗口文本
            int w = (int)A(0);
            if (w < 0 || w >= 8 || !sc.cv_win[w].exists) return 0;
            sc.used = true;
            cvns_write_text(*this, w, str(A(1)), false, true);
            cvns_sync_text(*this, w);
            return 0;
        }
        case 0x500: {  // 渐变方向
            int w = (int)A(0);
            if (w >= 0 && w < 8 && sc.cv_win[w].exists) {
                sc.cv_win[w].gradient_dir = A(1);
                cvns_sync_text(*this, w);
            }
            return 0;
        }
        case 0x501: {  // Z 优先级
            int w = (int)A(0);
            if (w >= 0 && w < 8 && sc.cv_win[w].exists) {
                sc.cv_win[w].z = (int)S32(A(1));
                cvns_sync_text(*this, w);
            }
            return 0;
        }
        case 0x608: case 0x609: case 0x60a: case 0x60b:  // ruby 开关/尺寸/间距/强制
            return 0;
        case 0x60f:  // 行数查询：粗略按区域高度/行高
            sys_int[0] = 1;
            return 0;
        case 0x510: {  // 创建消息框：msg(A0), win(A1), x,y,w,h
            int m = (int)A(0), w = (int)A(1);
            if (m < 0 || m >= 4 || w < 0 || w >= 8) return 0;
            sc.used = true;
            cvns_win_default(sc.cv_win[w]);
            CvnsWindow& win = sc.cv_win[w];
            win.exists = true;
            win.visible = true;
            win.size[0] = (int)S32(A(4));
            win.size[1] = (int)S32(A(5));
            win.position[0] = (int)S32(A(2));
            win.position[1] = (int)S32(A(3));
            win.area[0] = 0; win.area[1] = 0;
            win.area[2] = win.size[0]; win.area[3] = win.size[1];
            win.cursor[0] = 0; win.cursor[1] = 0;
            win.glyph_size = 24;
            win.colors[0] = 0xffffff; win.colors[1] = 0xffffff;
            win.gradient_dir = 0;
            win.char_delay_ms = 30;
            win.reveal[0] = 0; win.reveal[1] = 0;
            win.kinsoku = true;
            win.z = 1;
            win.paused = false;
            cvns_sync_text(*this, w);
            CvnsMessageBox& msg = sc.cv_msg[m];
            msg = CvnsMessageBox{};
            msg.exists = true;
            msg.win_slot = w;
            msg.x = (int)S32(A(2)); msg.y = (int)S32(A(3));
            msg.w = (int)S32(A(4)); msg.h = (int)S32(A(5));
            msg.visible = false;
            msg.paused = false;
            return 0;
        }
        case 0x511: {  // 显示/隐藏消息框：msg(A0), show(A1)
            int m = (int)A(0);
            if (m < 0 || m >= 4 || !sc.cv_msg[m].exists) return 0;
            bool show = A(1) != 0;
            if (sc.cv_msg[m].visible != show) cvns_msg_show(sc, m, show);
            sc.cv_msg[m].paused = false;
            int w = sc.cv_msg[m].win_slot;
            if (w >= 0 && w < 8 && sc.cv_win[w].exists) cvns_sync_text(*this, w);
            return 0;
        }
        case 0x512: case 0x610: {  // 输出消息文本并等待：0x512(msg, read_id, text) / 0x610(msg, text)
            int m = (int)A(0);
            if (m < 0 || m >= 4 || !sc.cv_msg[m].exists) return 0;
            sc.used = true;
            CvnsMessageBox& msg = sc.cv_msg[m];
            int w = msg.win_slot;
            if (w < 0 || w >= 8 || !sc.cv_win[w].exists) return 0;
            uint32_t txt_ref = (cmd == 0x512) ? A(2) : A(1);
            cvns_write_text(*this, w, str(txt_ref), true, false);
            cvns_sync_text(*this, w);
            bool active = false;
            for (const auto& g : texts[w].glyphs)
                if (g.active) { active = true; break; }
            if (!active) return 0;
            cvns_wait_slot = slot;
            cvns_wait_pc = sys_pc;
            cvns_wait_cmd = cmd;
            cvns_wait_win = w;
            return 1;
        }
        case 0x520: case 0x611: {  // 等待点击/自动推进：0x520(msg, read_id, voice) / 0x611(msg, voice)
            int m = (int)A(0);
            if (m < 0 || m >= 4 || !sc.cv_msg[m].exists) return 0;
            if (input_pressed_set.count(0) || input_pressed_set.count(20) || message_skip || input_held(7) ||
                input_held(8)) {
                input_pressed_set.erase(0);
                input_pressed_set.erase(20);
                input_released_set.erase(0);
                input_released_set.erase(20);
                return 0;
            }
            cvns_wait_slot = slot;
            cvns_wait_pc = sys_pc;
            cvns_wait_cmd = cmd;
            cvns_wait_win = sc.cv_msg[m].win_slot;
            cvns_wait_msg = m;
            cvns_msg_set_cursor(sc, m, true);
            return 1;
        }
        case 0x513: {  // 销毁消息框
            int m = (int)A(0);
            if (m >= 0 && m < 4 && sc.cv_msg[m].exists) {
                int w = sc.cv_msg[m].win_slot;
                sc.cv_msg[m] = CvnsMessageBox{};
                if (w >= 0 && w < 8) {
                    sc.cv_win[w].exists = false;
                    cvns_sync_text(*this, w);
                }
            }
            return 0;
        }
        case 0x514: {  // 消息字体大小
            int m = (int)A(0);
            if (m < 0 || m >= 4 || !sc.cv_msg[m].exists) return 0;
            int w = sc.cv_msg[m].win_slot;
            int size = (int)S32(A(1));
            if (w >= 0 && w < 8 && sc.cv_win[w].exists && size > 0) {
                sc.cv_win[w].glyph_size = size;
                cvns_sync_text(*this, w);
            }
            return 0;
        }
        case 0x515: {  // 附属本地精灵：msg(A0), sp(A1), attach(A2)
            int m = (int)A(0), sp = (int)A(1);
            if (m < 0 || m >= 4 || !sc.cv_msg[m].exists || sp < 0 || sp >= 20) return 0;
            CvnsMessageBox& msg = sc.cv_msg[m];
            bool attach = A(2) != 0;
            msg.attached_flags[sp] = attach;
            if (attach && msg.local_sprites[sp]) {
                CvnsSprite& s = *msg.local_sprites[sp];
                if (!msg.visible || msg.paused) s.visible = false;
                else {
                    s.x = msg.x + msg.attached_offsets[sp][0];
                    s.y = msg.y + msg.attached_offsets[sp][1];
                    s.visible = true;
                }
            }
            return 0;
        }
        case 0x516: {  // 附属偏移：msg(A0), sp(A1), dx(A2), dy(A3)
            int m = (int)A(0), sp = (int)A(1);
            if (m < 0 || m >= 4 || !sc.cv_msg[m].exists || sp < 0 || sp >= 20) return 0;
            sc.cv_msg[m].attached_offsets[sp][0] = (int16_t)S32(A(2));
            sc.cv_msg[m].attached_offsets[sp][1] = (int16_t)S32(A(3));
            return 0;
        }
        case 0x517: {  // 立即显示消息文本：msg(A0), text(A1)
            int m = (int)A(0);
            if (m < 0 || m >= 4 || !sc.cv_msg[m].exists) return 0;
            int w = sc.cv_msg[m].win_slot;
            if (w < 0 || w >= 8 || !sc.cv_win[w].exists) return 0;
            sc.used = true;
            cvns_write_text(*this, w, str(A(1)), false, true);
            cvns_sync_text(*this, w);
            return 0;
        }
        case 0x518: {  // 消息字距/行距
            int m = (int)A(0);
            if (m < 0 || m >= 4 || !sc.cv_msg[m].exists) return 0;
            int w = sc.cv_msg[m].win_slot;
            int sx = (int)S32(A(1)), sy = (int)S32(A(2));
            if (w >= 0 && w < 8 && sc.cv_win[w].exists) {
                if (sx >= 0) sc.cv_win[w].spacing[0] = sx;
                if (sy >= 0) sc.cv_win[w].spacing[1] = sy;
                cvns_sync_text(*this, w);
            }
            return 0;
        }
        case 0x519: {  // 消息逐字间隔
            int m = (int)A(0);
            if (m < 0 || m >= 4 || !sc.cv_msg[m].exists) return 0;
            int w = sc.cv_msg[m].win_slot;
            if (w >= 0 && w < 8 && sc.cv_win[w].exists) {
                sc.cv_win[w].char_delay_ms = (int)S32(A(1));
                cvns_sync_text(*this, w);
            }
            return 0;
        }
        case 0x51a: {  // 等待光标：msg(A0), mode(A1), ox(A2), oy(A3)
            int m = (int)A(0);
            if (m < 0 || m >= 4 || !sc.cv_msg[m].exists) return 0;
            CvnsMessageBox& msg = sc.cv_msg[m];
            msg.wait_cursor_mode = (uint16_t)A(1);
            if (msg.wait_cursor_mode == 1) {
                msg.wait_cursor_offset[0] = (int16_t)S32(A(2));
                msg.wait_cursor_offset[1] = (int16_t)S32(A(3));
            } else {
                msg.wait_cursor_offset[0] = 0;
                msg.wait_cursor_offset[1] = 0;
            }
            return 0;
        }
        case 0x51b: {  // 暂停/恢复消息文本显示：msg(A0), paused(A1)
            int m = (int)A(0);
            if (m < 0 || m >= 4 || !sc.cv_msg[m].exists) return 0;
            CvnsMessageBox& msg = sc.cv_msg[m];
            int w = msg.win_slot;
            if (msg.visible && w >= 0 && w < 8 && sc.cv_win[w].exists) {
                msg.paused = A(1) != 0;
                sc.cv_win[w].paused = msg.paused;
                cvns_sync_text(*this, w);
            }
            return 0;
        }
        case 0x51d: {  // 消息文本区域：msg(A0), x,y,w,h
            int m = (int)A(0);
            if (m < 0 || m >= 4 || !sc.cv_msg[m].exists) return 0;
            int w = sc.cv_msg[m].win_slot;
            if (w >= 0 && w < 8 && sc.cv_win[w].exists) {
                CvnsWindow& win = sc.cv_win[w];
                win.area[0] = (int)S32(A(1)); win.area[1] = (int)S32(A(2));
                win.area[2] = (int)S32(A(3)); win.area[3] = (int)S32(A(4));
                win.cursor[0] = win.area[0]; win.cursor[1] = win.area[1];
                cvns_sync_text(*this, w);
            }
            return 0;
        }
        case 0x51e: {  // 消息文本颜色
            int m = (int)A(0);
            if (m < 0 || m >= 4 || !sc.cv_msg[m].exists) return 0;
            int w = sc.cv_msg[m].win_slot;
            if (w >= 0 && w < 8 && sc.cv_win[w].exists) {
                uint32_t top = A(1), bottom = A(2);
                if ((top & 0xff000000u) == 0) sc.cv_win[w].colors[0] = top;
                if ((bottom & 0xff000000u) == 0) sc.cv_win[w].colors[1] = bottom;
                cvns_sync_text(*this, w);
            }
            return 0;
        }
        case 0x51f: {  // 查询是否暂停
            int m = (int)A(0);
            sys_int[0] = (m >= 0 && m < 4 && sc.cv_msg[m].exists && sc.cv_msg[m].paused) ? 1 : 0;
            return 0;
        }
        case 0x521: {  // 清空消息文本
            int m = (int)A(0);
            if (m < 0 || m >= 4 || !sc.cv_msg[m].exists) return 0;
            int w = sc.cv_msg[m].win_slot;
            if (w >= 0 && w < 8 && sc.cv_win[w].exists) {
                texts[w].glyphs.clear();
                sc.cv_win[w].cursor[0] = sc.cv_win[w].area[0];
                sc.cv_win[w].cursor[1] = sc.cv_win[w].area[1];
                cvns_sync_text(*this, w);
            }
            return 0;
        }
        case 0x522: {  // 文本光标位置
            int m = (int)A(0);
            if (m < 0 || m >= 4 || !sc.cv_msg[m].exists) return 0;
            int w = sc.cv_msg[m].win_slot;
            if (w >= 0 && w < 8 && sc.cv_win[w].exists) {
                sc.cv_win[w].cursor[0] = (int)S32(A(1));
                sc.cv_win[w].cursor[1] = (int)S32(A(2));
                cvns_sync_text(*this, w);
            }
            return 0;
        }
        case 0x523: {  // 逐字显示模式/时长
            int m = (int)A(0);
            if (m < 0 || m >= 4 || !sc.cv_msg[m].exists) return 0;
            int w = sc.cv_msg[m].win_slot;
            if (w >= 0 && w < 8 && sc.cv_win[w].exists) {
                sc.cv_win[w].reveal[0] = (int)S32(A(1));
                sc.cv_win[w].reveal[1] = (int)S32(A(2));
                cvns_sync_text(*this, w);
            }
            return 0;
        }
        case 0x524: {  // 渐变方向
            int m = (int)A(0);
            if (m < 0 || m >= 4 || !sc.cv_msg[m].exists) return 0;
            int w = sc.cv_msg[m].win_slot;
            if (w >= 0 && w < 8 && sc.cv_win[w].exists) {
                sc.cv_win[w].gradient_dir = A(1);
                cvns_sync_text(*this, w);
            }
            return 0;
        }
        case 0x525: {  // Z 优先级
            int m = (int)A(0);
            if (m < 0 || m >= 4 || !sc.cv_msg[m].exists) return 0;
            int w = sc.cv_msg[m].win_slot;
            if (w >= 0 && w < 8 && sc.cv_win[w].exists) {
                sc.cv_win[w].z = (int)S32(A(1));
                cvns_sync_text(*this, w);
            }
            return 0;
        }
        case 0x526: {  // 移动消息框：msg(A0), mode(A1), x(A2), y(A3)
            int m = (int)A(0);
            if (m < 0 || m >= 4 || !sc.cv_msg[m].exists) return 0;
            CvnsMessageBox& msg = sc.cv_msg[m];
            int mode = (int)S32(A(1)), x = (int)S32(A(2)), y = (int)S32(A(3));
            int nx = msg.x, ny = msg.y;
            if (mode == 0) { nx = x; ny = y; }
            else if (mode == 1) { nx = msg.x + x; ny = msg.y + y; }
            msg.x = nx; msg.y = ny;
            int w = msg.win_slot;
            if (w >= 0 && w < 8 && sc.cv_win[w].exists) {
                sc.cv_win[w].position[0] = nx;
                sc.cv_win[w].position[1] = ny;
                cvns_sync_text(*this, w);
            }
            return 0;
        }
        case 0x527: {  // 消息框是否激活
            int m = (int)A(0);
            sys_int[0] = (m >= 0 && m < 4 && sc.cv_msg[m].exists) ? 1 : 0;
            return 0;
        }
        // ---- 消息框本地图像 0x530.. / 本地精灵 0x538.. / 内嵌按钮 0x550.. ----
        case 0x530: {  // 加载本地消息图：msg(A0), slot(A1), name(A2), alpha_flag(A3)
            int m = (int)A(0), slot = (int)A(1);
            if (m < 0 || m >= 4 || !sc.cv_msg[m].exists || slot < 0 || slot >= 6) return 0;
            sc.used = true;
            auto li = std::make_unique<CvnsLocalImage>();
            CvnsImageLayer lay;
            std::string nm = str(A(2));
            bool ok = fetch_layer(*this, nm, lay);
            if (ok) {
                li->name = nm;
                li->rgba = std::move(lay.rgba);
                li->w = lay.w;
                li->h = lay.h;
            } else {
                li->name = nm;
            }
            li->use_alpha = A(3) != 0;
            if (!li->use_alpha) {
                for (size_t i = 0; i + 3 < li->rgba.size(); i += 4) li->rgba[i + 3] = 255;
            }
            sc.cv_msg[m].local_images[slot] = std::move(li);
            return 0;
        }
        case 0x531: {  // 释放本地消息图
            int m = (int)A(0), slot = (int)A(1);
            if (m >= 0 && m < 4 && sc.cv_msg[m].exists && slot >= 0 && slot < 6)
                sc.cv_msg[m].local_images[slot].reset();
            return 0;
        }
        case 0x534: {  // 查询本地消息图尺寸
            int m = (int)A(0), slot = (int)A(1);
            if (m >= 0 && m < 4 && sc.cv_msg[m].exists && slot >= 0 && slot < 6 &&
                sc.cv_msg[m].local_images[slot]) {
                sys_int[0] = 1;
                sys_int[1] = (uint32_t)sc.cv_msg[m].local_images[slot]->w;
                sys_int[2] = (uint32_t)sc.cv_msg[m].local_images[slot]->h;
            } else {
                sys_int[0] = 0;
            }
            return 0;
        }
        case 0x535:  // HSL 着色：忽略
            return 0;
        case 0x538: {  // 创建本地消息精灵：msg(A0), sp(A1)
            int m = (int)A(0), sp = (int)A(1);
            if (m < 0 || m >= 4 || !sc.cv_msg[m].exists || sp < 0 || sp >= 20) return 0;
            auto s = std::make_unique<CvnsSprite>();
            s->visible = false;
            sc.cv_msg[m].local_sprites[sp] = std::move(s);
            return 0;
        }
        case 0x539: {
            int m = (int)A(0), sp = (int)A(1);
            if (m >= 0 && m < 4 && sc.cv_msg[m].exists && sp >= 0 && sp < 20)
                sc.cv_msg[m].local_sprites[sp].reset();
            return 0;
        }
        case 0x53a: {  // 设本地精灵源：msg,sp,img,sx,sy,sw,sh
            int m = (int)A(0), sp = (int)A(1), img = (int)A(2);
            if (m < 0 || m >= 4 || !sc.cv_msg[m].exists || sp < 0 || sp >= 20) return 0;
            CvnsMessageBox& msg = sc.cv_msg[m];
            if (!msg.local_sprites[sp] || img < 0 || img >= 6 || !msg.local_images[img]) return 0;
            int dw = msg.local_images[img]->w, dh = msg.local_images[img]->h;
            msg.local_sprites[sp]->set_src_rect(img, (int)S32(A(3)), (int)S32(A(4)), (int)S32(A(5)),
                                                 (int)S32(A(6)), dw, dh, true, true);
            return 0;
        }
        case 0x53c: {
            int m = (int)A(0), sp = (int)A(1);
            if (m >= 0 && m < 4 && sc.cv_msg[m].exists && sp >= 0 && sp < 20 && sc.cv_msg[m].local_sprites[sp]) {
                sc.cv_msg[m].local_sprites[sp]->x = (int)S32(A(2));
                sc.cv_msg[m].local_sprites[sp]->y = (int)S32(A(3));
            }
            return 0;
        }
        case 0x53d: {
            int m = (int)A(0), sp = (int)A(1);
            if (m >= 0 && m < 4 && sc.cv_msg[m].exists && sp >= 0 && sp < 20 && sc.cv_msg[m].local_sprites[sp]) {
                int z = (int)S32(A(2));
                if (z >= 0 && z < 128) sc.cv_msg[m].local_sprites[sp]->z = z;
            }
            return 0;
        }
        case 0x53e: {
            int m = (int)A(0), sp = (int)A(1);
            if (m >= 0 && m < 4 && sc.cv_msg[m].exists && sp >= 0 && sp < 20 && sc.cv_msg[m].local_sprites[sp])
                sc.cv_msg[m].local_sprites[sp]->alpha = (uint16_t)std::min<uint32_t>(A(2), 256);
            return 0;
        }
        case 0x540: {
            int m = (int)A(0), sp = (int)A(1);
            if (m >= 0 && m < 4 && sc.cv_msg[m].exists && sp >= 0 && sp < 20 && sc.cv_msg[m].local_sprites[sp]) {
                sc.cv_msg[m].local_sprites[sp]->origin_x = (int)S32(A(2));
                sc.cv_msg[m].local_sprites[sp]->origin_y = (int)S32(A(3));
            }
            return 0;
        }
        case 0x543: {
            int m = (int)A(0), sp = (int)A(1);
            if (m >= 0 && m < 4 && sc.cv_msg[m].exists && sp >= 0 && sp < 20 && sc.cv_msg[m].local_sprites[sp])
                sc.cv_msg[m].local_sprites[sp]->visible = A(2) != 0;
            return 0;
        }
        case 0x544: case 0x545: {  // 本地精灵关键帧：msg,sp,frame,next_frame,dur,img,sx,sy,sw,sh,ox,oy[,playlist]
            int m = (int)A(0), sp = (int)A(1);
            if (m < 0 || m >= 4 || !sc.cv_msg[m].exists || sp < 0 || sp >= 20 || !sc.cv_msg[m].local_sprites[sp])
                return 0;
            uint32_t frame = A(2);
            if (frame >= (uint32_t)kCvnsAnimFrames) return 0;
            CvnsSprite& s = *sc.cv_msg[m].local_sprites[sp];
            CvnsAnimFrame f;
            f.next_frame = (int16_t)S32(A(3));
            f.duration_ms = (int16_t)S32(A(4));
            f.image_slot = (int16_t)S32(A(5));
            f.sx = (int16_t)S32(A(6)); f.sy = (int16_t)S32(A(7));
            f.sw = (int16_t)S32(A(8)); f.sh = (int16_t)S32(A(9));
            f.ox = (int16_t)S32(A(10)); f.oy = (int16_t)S32(A(11));
            if (cmd == 0x544) {
                int pl = (int)S32(A(12));
                if (pl >= 0 && pl < kCvnsPlaylists) s.playlists[pl] = (int16_t)frame;
            }
            s.frames[frame] = f;
            return 0;
        }
        case 0x548: {  // 本地精灵原始源：msg,sp,img,sx,sy,sw,sh
            int m = (int)A(0), sp = (int)A(1), img = (int)A(2);
            if (m < 0 || m >= 4 || !sc.cv_msg[m].exists || sp < 0 || sp >= 20 || !sc.cv_msg[m].local_sprites[sp])
                return 0;
            int dw = 0, dh = 0;
            if (img >= 0 && img < 6 && sc.cv_msg[m].local_images[img]) {
                dw = sc.cv_msg[m].local_images[img]->w;
                dh = sc.cv_msg[m].local_images[img]->h;
            }
            sc.cv_msg[m].local_sprites[sp]->set_src_rect(img, (int16_t)S32(A(3)), (int16_t)S32(A(4)),
                                                         (int16_t)S32(A(5)), (int16_t)S32(A(6)), dw, dh, false, true);
            return 0;
        }
        case 0x54f: {
            int m = (int)A(0), sp = (int)A(1);
            sys_int[0] = (m >= 0 && m < 4 && sc.cv_msg[m].exists && sp >= 0 && sp < 20 &&
                          sc.cv_msg[m].local_sprites[sp]) ? 1 : 0;
            return 0;
        }
        case 0x550: {  // 设置内嵌按钮某状态的显示：msg,btn,state,sp,img,sx,sy,sw,sh,dx,dy
            int m = (int)A(0), bi = (int)A(1), st = (int)A(2);
            if (m < 0 || m >= 4 || !sc.cv_msg[m].exists || bi < 0 || bi >= 12 || st < 0 || st >= 6) return 0;
            CvnsInlineButton& btn = sc.cv_msg[m].buttons[bi];
            btn.sprite_slot = (uint16_t)A(3);
            CvnsButtonState bs;
            bs.image_slot = (int16_t)S32(A(4));
            bs.sx = (int16_t)S32(A(5)); bs.sy = (int16_t)S32(A(6));
            bs.sw = (int16_t)S32(A(7)); bs.sh = (int16_t)S32(A(8));
            bs.dx = (int16_t)S32(A(9)); bs.dy = (int16_t)S32(A(10));
            btn.states[st] = bs;
            return 0;
        }
        case 0x551: {  // 命中矩形（相对消息框）：msg,btn,x,y,w,h
            int m = (int)A(0), bi = (int)A(1);
            if (m < 0 || m >= 4 || !sc.cv_msg[m].exists || bi < 0 || bi >= 12) return 0;
            CvnsMessageBox& msg = sc.cv_msg[m];
            msg.buttons[bi].hit[0] = msg.x + (int)S32(A(2));
            msg.buttons[bi].hit[1] = msg.y + (int)S32(A(3));
            msg.buttons[bi].hit[2] = (int)S32(A(4));
            msg.buttons[bi].hit[3] = (int)S32(A(5));
            return 0;
        }
        case 0x553: {  // 轮询内嵌按钮：sys_int[4]=命中序号(-1)，sys_int[5]=点击
            int m = (int)A(0);
            int hit_idx = -1;
            bool clicked = false;
            if (m >= 0 && m < 4 && sc.cv_msg[m].exists) {
                CvnsMessageBox& msg = sc.cv_msg[m];
                int px = pointer[0], py = pointer[1];
                bool press = input_pressed_set.count(0) != 0;
                for (int bi = 0; bi < 12; ++bi) {
                    CvnsInlineButton& btn = msg.buttons[bi];
                    if (!btn.enabled) continue;
                    if (px >= btn.hit[0] && py >= btn.hit[1] && px < btn.hit[0] + btn.hit[2] &&
                        py < btn.hit[1] + btn.hit[3]) {
                        hit_idx = bi;
                        if (press) {
                            clicked = true;
                            input_pressed_set.erase(0);
                            input_released_set.erase(0);
                        }
                    }
                }
            }
            sys_int[4] = (uint32_t)hit_idx;
            sys_int[5] = clicked ? 1 : 0;
            return 0;
        }
        case 0x554: {
            int m = (int)A(0), bi = (int)A(1);
            sys_int[0] = (m >= 0 && m < 4 && sc.cv_msg[m].exists && bi >= 0 && bi < 12 &&
                          sc.cv_msg[m].buttons[bi].enabled) ? 1 : 0;
            return 0;
        }
        case 0x555: {  // 启用内嵌按钮：msg,btn,init_state
            int m = (int)A(0), bi = (int)A(1);
            if (m < 0 || m >= 4 || !sc.cv_msg[m].exists || bi < 0 || bi >= 12) return 0;
            CvnsInlineButton& btn = sc.cv_msg[m].buttons[bi];
            btn.enabled = true;
            btn.prev_state = (uint16_t)A(2);
            return 0;
        }
        case 0x556: {  // 切换内嵌按钮状态：msg,btn,state
            int m = (int)A(0), bi = (int)A(1);
            if (m < 0 || m >= 4 || !sc.cv_msg[m].exists || bi < 0 || bi >= 12) return 0;
            CvnsMessageBox& msg = sc.cv_msg[m];
            CvnsInlineButton& btn = msg.buttons[bi];
            uint16_t st = (uint16_t)A(2);
            btn.cur_state = st;
            if (btn.prev_state != st && st < 6 && btn.sprite_slot < 20 && msg.local_sprites[btn.sprite_slot]) {
                const CvnsButtonState& bs = btn.states[st];
                int dw = bs.sw, dh = bs.sh;
                if (bs.image_slot >= 0 && bs.image_slot < 6 && msg.local_images[bs.image_slot]) {
                    dw = msg.local_images[bs.image_slot]->w;
                    dh = msg.local_images[bs.image_slot]->h;
                }
                msg.local_sprites[btn.sprite_slot]->set_src_rect(bs.image_slot, bs.sx, bs.sy, bs.sw, bs.sh, dw, dh,
                                                                 false, true);
            }
            btn.prev_state = st;
            return 0;
        }
        case 0x557: {
            int m = (int)A(0), bi = (int)A(1);
            if (m >= 0 && m < 4 && sc.cv_msg[m].exists && bi >= 0 && bi < 12)
                sc.cv_msg[m].buttons[bi].enabled = false;
            return 0;
        }
        case 0x630: {  // 消息框矩形
            int m = (int)A(0);
            if (m < 0 || m >= 4 || !sc.cv_msg[m].exists) return 0;
            const CvnsMessageBox& msg = sc.cv_msg[m];
            sys_int[1] = (uint32_t)msg.x;
            sys_int[2] = (uint32_t)msg.y;
            sys_int[3] = (uint32_t)msg.w;
            sys_int[4] = (uint32_t)msg.h;
            return 0;
        }
        case 0x631: {  // 消息框相对矩形命中测试：msg(A0), x,y,w,h(A1..A4)
            int m = (int)A(0);
            if (m < 0 || m >= 4 || !sc.cv_msg[m].exists) {
                sys_int[0] = 0;
                return 0;
            }
            const CvnsMessageBox& msg = sc.cv_msg[m];
            int rx = msg.x + (int)S32(A(1)), ry = msg.y + (int)S32(A(2));
            int rw = (int)S32(A(3)), rh = (int)S32(A(4));
            int px = pointer[0], py = pointer[1];
            sys_int[0] = (px >= rx && py >= ry && px < rx + rw && py < ry + rh) ? 1 : 0;
            return 0;
        }
        // ---- CVNS 音频（0x4a0..0x4c7）：转成现有 AudioEvent（0xa0/BGM、0xb0/SE、0xa6/语音） ----
        case 0x4a0: case 0x4a7: {  // 播放 BGM：name(4), fade_ms(8), loop(12)
            AudioEvent e;
            e.cmd = 0xa0;
            e.name = str(A(0));
            e.fade_ms = (int)S32(A(1));
            e.loop = A(2) != 0;
            audio_events.push_back(e);
            return 0;
        }
        case 0x4a4:  // BGM 位置查询
            sys_int[0] = 0xffffffffu;
            return 0;
        case 0x4ad: case 0x4b0: {  // 播放 SE：ch(4), name(8), volume(12), loop(16 [+4 for 0x4ad])
            AudioEvent e;
            e.cmd = 0xb0;
            e.channel = (int)S32(A(0)) % 6;
            e.name = str(A(1));
            e.volume = (int)S32(A(2));
            e.loop = A(cmd == 0x4ad ? 4 : 3) != 0;
            if (e.channel < 0) e.channel += 6;
            audio_events.push_back(e);
            return 0;
        }
        case 0x4ae: case 0x4b1: {  // 启动 SE：ch(4), loop(8)
            AudioEvent e;
            e.cmd = 0xb1;
            e.channel = (int)S32(A(0)) % 6;
            if (e.channel < 0) e.channel += 6;
            e.loop = A(1) != 0;
            audio_events.push_back(e);
            return 0;
        }
        case 0x4b2: case 0x4b3: case 0x4b5: {  // 暂停/停止/淡出 SE：ch(4)
            AudioEvent e;
            e.cmd = 0xb3;
            e.channel = (int)S32(A(0)) % 6;
            if (e.channel < 0) e.channel += 6;
            e.fade_ms = (cmd == 0x4b5) ? (int)S32(A(1)) : 0;
            audio_events.push_back(e);
            return 0;
        }
        case 0x4b4: {  // 停止全部 SE
            AudioEvent e;
            e.cmd = 0xb5;
            audio_events.push_back(e);
            return 0;
        }
        case 0x4b8: case 0x4b9: {  // 播放语音：ch(4), name(8), volume(12), ...[loop]
            std::string name = str(A(1));
            if (!name.empty()) {
                AudioEvent e;
                e.cmd = 0xa6;
                e.channel = (int)S32(A(0));
                e.name = name;
                e.volume = (int)S32(A(2));
                e.loop = false;
                audio_events.push_back(e);
            }
            return 0;
        }
        case 0x4ba: case 0x4bb: {  // 停止/淡出语音
            AudioEvent e;
            e.cmd = 0xa8;
            e.fade_ms = (cmd == 0x4bb) ? (int)S32(A(1)) : 0;
            audio_events.push_back(e);
            return 0;
        }
        case 0x4ac: case 0x4af: case 0x4b6: case 0x4b7: case 0x4bc: case 0x4bd: case 0x4be:
        case 0x4c6:
            sys_int[0] = 0xffffffffu;
            if (cmd == 0x4b6 || cmd == 0x4bc) sys_int[0] = 0;
            return 0;
        case 0x4bf: case 0x4ff:
            sys_int[0] = 0;
            return 0;
        case 0x4c5: {  // 辅助 SE 播放：ch(4), name(8), volume(12), loop/flag
            AudioEvent e;
            e.cmd = 0xb0;
            e.channel = ((int)S32(A(0)) + 3) % 6;
            e.name = str(A(1));
            e.volume = (int)S32(A(2));
            e.loop = A(3) != 0;
            if (e.channel < 0) e.channel += 6;
            audio_events.push_back(e);
            return 0;
        }
        case 0x4c7: {  // 辅助 SE 停止
            AudioEvent e;
            e.cmd = 0xb3;
            e.channel = ((int)S32(A(0)) + 3) % 6;
            if (e.channel < 0)e.channel += 6;
            audio_events.push_back(e);
            return 0;
        }
        case 0x4ef:  // 辅助 SE 增益：忽略
            return 0;
        case 0x4c0: {  // 全屏电影：打开 CMV（与 CMVS 0xc0 同一通道）
            std::string name = str(A(0));
            full_movie = FullMovie{};
            bool opened = false;
            if (!name.empty() && movie_load_cb) {
                std::vector<uint8_t> data;
                if (movie_load_cb(name, data)) {
                    CmvIndex index;
                    std::string err;
                    if (index.parse(data.data(), data.size(), true, &err) && index.max_sequence > 0) {
                        std::vector<uint8_t> rgba;
                        if (index.decode_frame(data.data(), data.size(), 0, rgba, &err)) {
                            full_movie.active = true;
                            full_movie.name = name;
                            full_movie.data = std::move(data);
                            full_movie.index = index;
                            full_movie.frame = 0;
                            full_movie.elapsed = 0;
                            full_movie.rgba = std::move(rgba);
                            full_movie.w = (int)index.width;
                            full_movie.h = (int)index.height;
                            opened = true;
                        }
                    }
                }
            }
            sys_int[0] = opened ? 1 : 0;
            return 0;
        }
        case 0x593:  // 震屏：忽略
            sc.used = true;
            return 0;
        case 0x594: sys_int[0] = 1; return 0;
        case 0x595: return 0;
        case 0x596: sys_int[0] = 0xffffffffu; return 0;
        default:
            return -1;
    }
}

// ---------------- 软件光栅（RGBA 画布） ----------------

namespace {

struct CvnsShade {
    uint16_t alpha;
    uint8_t tint[3];
    uint16_t weight;
    bool additive;
};

CvnsShade resolve_shade(const CvnsSprite& sp, uint32_t fade_color, uint16_t fade_level) {
    uint16_t sp_strength = (uint16_t)std::max(0, std::min(256, (int)sp.color_strength));
    uint8_t sp_rgb[3] = {R(sp.color), G(sp.color), B(sp.color)};
    uint8_t fd_rgb[3] = {R(fade_color), G(fade_color), B(fade_color)};
    CvnsShade out;
    bool exempt = (sp.flags & 1u) != 0;
    if (exempt || fade_level >= 256) {
        for (int c = 0; c < 3; ++c) out.tint[c] = sp_rgb[c];
        out.weight = sp_strength;
    } else if (fade_level == 0) {
        for (int c = 0; c < 3; ++c) out.tint[c] = fd_rgb[c];
        out.weight = 0;
    } else if (sp_strength == 256) {
        for (int c = 0; c < 3; ++c) out.tint[c] = fd_rgb[c];
        out.weight = fade_level;
    } else {
        int inv = 256 - (int)fade_level;
        for (int c = 0; c < 3; ++c) {
            int s = sp_rgb[c];
            int f = fd_rgb[c];
            int v = s + ((inv * (f - s)) >> 8);
            out.tint[c] = (uint8_t)std::max(0, std::min(255, v));
        }
        out.weight = (uint16_t)((int)sp_strength - ((inv * (int)sp_strength) >> 8));
    }
    out.alpha = std::min<uint16_t>(sp.alpha, 256);
    out.additive = sp.blend_mode == 1;
    return out;
}

inline void apply_tint(const uint8_t rgb[3], const CvnsShade& sh, uint8_t out[3]) {
    if (sh.weight >= 256) {
        out[0] = rgb[0];
        out[1] = rgb[1];
        out[2] = rgb[2];
        return;
    }
    if (sh.weight == 0) {
        out[0] = sh.tint[0];
        out[1] = sh.tint[1];
        out[2] = sh.tint[2];
        return;
    }
    uint32_t w = sh.weight, inv = 256 - w;
    for (int c = 0; c < 3; ++c)
        out[c] = (uint8_t)((w * rgb[c] + inv * sh.tint[c]) >> 8);
}

inline void blend_pixel(uint8_t* dst, const uint8_t rgb[3], uint16_t src_alpha, const CvnsShade& sh) {
    if (src_alpha == 0 || sh.alpha == 0) return;
    uint16_t eff = (src_alpha == 255) ? sh.alpha : (uint16_t)((sh.alpha * src_alpha) >> 8);
    if (eff == 0) return;
    uint8_t c[3];
    apply_tint(rgb, sh, c);
    if (sh.additive) {
        for (int ch = 0; ch < 3; ++ch) {
            uint16_t add = eff >= 256 ? c[ch] : (uint16_t)((eff * c[ch]) >> 8);
            dst[ch] = (uint8_t)std::min<int>(255, dst[ch] + add);
        }
        return;
    }
    if (eff >= 256) {
        dst[0] = c[0];
        dst[1] = c[1];
        dst[2] = c[2];
        dst[3] = 255;
        return;
    }
    uint32_t inv = 256 - eff;
    for (int ch = 0; ch < 3; ++ch)
        dst[ch] = (uint8_t)((inv * dst[ch] + eff * c[ch]) >> 8);
    dst[3] = 255;
}

inline bool clip_axis(int start, int end, long long dest, int image, int screen, int& src_start, int& dst_start,
                      int& dst_end) {
    long long first = std::max(0LL, std::max(-(long long)start, -dest));
    long long last = std::min((long long)std::min(end, image) - start, (long long)screen - dest);
    if (first >= last) return false;
    src_start = (int)(start + first);
    dst_start = (int)(dest + first);
    dst_end = (int)(dest + last);
    return true;
}

}  // namespace

void cvns_render_scene(const CvnsScene& scene, int width, int height, std::vector<uint8_t>& rgba) {
    if (width <= 0 || height <= 0) return;
    size_t n = (size_t)width * (size_t)height;
    rgba.resize(n * 4);  // R9 性能：单趟写满（原先 assign(0) 清零 + 再写底色两趟 1.9MB）
    uint8_t br = 0, bg = 0, bb = 0;
    if (scene.backdrop_enabled) {
        br = R(scene.clear_color);
        bg = G(scene.clear_color);
        bb = B(scene.clear_color);
    }
    uint32_t fill = (uint32_t)br | ((uint32_t)bg << 8) | ((uint32_t)bb << 16) | 0xFF000000u;
    uint32_t* p32 = reinterpret_cast<uint32_t*>(rgba.data());
    for (size_t i = 0; i < n; ++i) p32[i] = fill;
    std::vector<const CvnsSprite*> list;
    list.reserve(64);
    for (int s = kCvnsSprites - 1; s >= 0; --s) {
        const auto& sp = scene.sprites[s];
        if (!sp || !sp->visible || sp->finished_delete) continue;
        if (sp->z < 0 || sp->z >= kCvnsZBuckets) continue;
        list.push_back(sp.get());
    }
    std::stable_sort(list.begin(), list.end(),
                     [](const CvnsSprite* a, const CvnsSprite* b) { return a->z > b->z; });
    const uint32_t fade_color = scene.clear_color;
    const uint16_t fade_level = scene.layer_fade_alpha;
    for (const CvnsSprite* sp : list) {
        if (sp->alpha == 0 && sp->mask_mode < 0) continue;
        CvnsShade shade = resolve_shade(*sp, fade_color, fade_level);
        if (sp->kind == CvnsSprite::kSolid) {
            if (sp->alpha == 0) continue;
            uint8_t rgb[3] = {R(sp->solid_color), G(sp->solid_color), B(sp->solid_color)};
            long long sw = (long long)sp->src_rect[2] - sp->src_rect[0];
            long long shh = (long long)sp->src_rect[3] - sp->src_rect[1];
            if (sw <= 0 || shh <= 0 || sp->scale_x == 0 || sp->scale_y == 0) continue;
            long long dx0 = (long long)sp->x - (long long)sp->origin_x * sp->scale_x / 1000;
            long long dy0 = (long long)sp->y - (long long)sp->origin_y * sp->scale_y / 1000;
            long long dw = sw * sp->scale_x / 1000;
            long long dh = shh * sp->scale_y / 1000;
            int x0 = (int)std::max(0LL, dx0), y0 = (int)std::max(0LL, dy0);
            int x1 = (int)std::min((long long)width, dx0 + dw);
            int y1 = (int)std::min((long long)height, dy0 + dh);
            if (x1 <= x0 || y1 <= y0) continue;
            for (int y = y0; y < y1; ++y)
                for (int x = x0; x < x1; ++x) blend_pixel(&rgba[((size_t)y * width + x) * 4], rgb, 255, shade);
            continue;
        }
        if (sp->kind == CvnsSprite::kVideo) continue;
        int img_idx = sp->image_slot;
        if (img_idx < 0 || img_idx >= kCvnsImages) continue;
        const CvnsImageBuffer* buf = scene.images[img_idx].get();
        if (!buf || !buf->layers[0]) continue;
        const CvnsImageLayer& base = *buf->layers[0];
        const uint8_t* pix = nullptr;
        int iw = 0, ih = 0;
        if (!buf->composited.empty()) {
            pix = buf->composited.data();
            iw = buf->comp_w;
            ih = buf->comp_h;
        } else {
            pix = base.rgba.data();
            iw = base.w;
            ih = base.h;
        }
        if (!pix || iw <= 0 || ih <= 0) continue;
        bool use_alpha = base.use_alpha;
        int sx = sp->src_rect[0], sy = sp->src_rect[1], ex = sp->src_rect[2], ey = sp->src_rect[3];
        long long dx = (long long)sp->x - sp->origin_x;
        long long dy = (long long)sp->y - sp->origin_y;
        int sx0, dx0, dx1, sy0, dy0, dy1;
        if (!clip_axis(sx, ex, dx, iw, width, sx0, dx0, dx1)) continue;
        if (!clip_axis(sy, ey, dy, ih, height, sy0, dy0, dy1)) continue;
        if (shade.alpha == 0) continue;
        for (int y = dy0; y < dy1; ++y) {
            int src_y = sy0 + (y - dy0);
            if (src_y < 0 || src_y >= ih) continue;
            for (int x = dx0; x < dx1; ++x) {
                int src_x = sx0 + (x - dx0);
                if (src_x < 0 || src_x >= iw) continue;
                const uint8_t* px = &pix[((size_t)src_y * iw + src_x) * 4];
                uint16_t sa = use_alpha ? px[3] : 255;
                if (sa == 0) continue;
                uint8_t rgb[3] = {px[0], px[1], px[2]};
                blend_pixel(&rgba[((size_t)y * width + x) * 4], rgb, sa, shade);
            }
        }
    }
}

}  // namespace vgemu
