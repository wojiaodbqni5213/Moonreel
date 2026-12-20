// VGEmu core — 存档/读档（系统配置 save/system.dat + 剧情存档 save/saveNNN.dat）
// 文件头沿用 CSV2 布局（600 字节）：magic "CSV2"、label@16、comment@272、
// 元数据 word@528/532/536、payload 长度@540、缩略图标志@548、尺寸@550/552；
// 600 字节之后是本模拟器自定义的 VM 状态快照（无压缩）。
#include "vgemu/ps2a_vm.h"
#include "vgemu/fsutil.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>

namespace vgemu {
namespace {

struct BW {
    std::string b;
    void u8(uint8_t v) { b.push_back((char)v); }
    void u16(uint16_t v) { b.append((const char*)&v, 2); }
    void u32(uint32_t v) { b.append((const char*)&v, 4); }
    void i32(int32_t v) { u32((uint32_t)v); }
    void f32(float v) { uint32_t u; std::memcpy(&u, &v, 4); u32(u); }
    void str(const std::string& s) {
        u32((uint32_t)s.size());
        b.append(s);
    }
    void raw(const void* p, size_t n) {
        if (n) b.append((const char*)p, n);
    }
};

struct BR {
    const std::string& b;
    size_t p = 0;
    bool ok = true;
    explicit BR(const std::string& s) : b(s) {}
    void need(size_t n) {
        if (!ok || p + n > b.size()) ok = false;
    }
    uint8_t u8() { need(1); return ok ? (uint8_t)b[p++] : 0; }
    uint16_t u16() { need(2); uint16_t v = 0; if (ok) { std::memcpy(&v, b.data() + p, 2); p += 2; } return v; }
    uint32_t u32() { need(4); uint32_t v = 0; if (ok) { std::memcpy(&v, b.data() + p, 4); p += 4; } return v; }
    int32_t i32() { return (int32_t)u32(); }
    float f32() { uint32_t u = u32(); float v; std::memcpy(&v, &u, 4); return v; }
    std::string str() {
        uint32_t n = u32();
        if (n > (1u << 26)) { ok = false; return std::string(); }
        need(n);
        std::string s = ok ? b.substr(p, n) : std::string();
        if (ok) p += n;
        return s;
    }
    void raw(void* out, size_t n) {
        need(n);
        if (ok) { std::memcpy(out, b.data() + p, n); p += n; }
    }
};

void put32(std::vector<uint8_t>& v, size_t off, uint32_t x) {
    if (off + 4 <= v.size()) std::memcpy(v.data() + off, &x, 4);
}
uint32_t get32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
uint16_t get16(const uint8_t* p) { uint16_t v; std::memcpy(&v, p, 2); return v; }

// 由 "YYYY-MM-DD HH:MM:SS ..." 标签计算排序键（与 cmvs-rs SaveHeader::parse 相同）
bool parse_ordering_key(const std::string& label, uint32_t& key) {
    if (label.size() < 19) return false;
    if (label[4] != '-' || label[7] != '-' || label[10] != ' ' || label[13] != ':' || label[16] != ':') return false;
    for (size_t i = 0; i < 19; ++i) {
        if (i == 4 || i == 7 || i == 10 || i == 13 || i == 16) continue;
        if (label[i] < '0' || label[i] > '9') return false;
    }
    auto pair = [&](size_t i) -> uint32_t { return (uint32_t)(label[i] - '0') * 10 + (uint32_t)(label[i + 1] - '0'); };
    key = (pair(2) << 25) | ((pair(5) & 15) << 21) | ((pair(8) & 31) << 16) |
          ((pair(11) & 31) << 11) | ((pair(14) & 63) << 5) | ((pair(17) / 2) & 31);
    return true;
}

std::string now_label() {
    std::time_t t = std::time(nullptr);
    std::tm tmv{};
#ifdef _WIN32
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d",
                  tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    return buf;
}

void ser_object(BW& w, const SceneObject& o, bool top_level = false);
void deser_object(BR& r, SceneObject& o);

void ser_object(BW& w, const SceneObject& o, bool top_level) {
    w.u8(o.shown ? 1 : 0);
    w.u32(o.flags);
    w.str(o.image);
    w.u8(o.has_image ? 1 : 0);
    w.u32((uint32_t)o.inline_img.width);
    w.u32((uint32_t)o.inline_img.height);
    w.u8(o.inline_img.has_alpha ? 1 : 0);
    w.u32((uint32_t)o.inline_img.bgra.size());
    w.raw(o.inline_img.bgra.data(), o.inline_img.bgra.size());
    w.u8(o.has_draw ? 1 : 0);
    w.f32(o.depth_bias);
    // 顶层对象的 draw.words[21]（透明度因子）是过渡瞬时值：读档时 restore 归一为 256
    // （deserialize 中 "过渡状态不存档，读档时恢复完整不透明度"）。写入时同样归一，
    // 保证 存档→读档→再存档 字节稳定。
    if (top_level && o.has_draw) {
        uint32_t dw[sizeof(o.draw.words) / sizeof(o.draw.words[0])];
        std::memcpy(dw, o.draw.words, sizeof(dw));
        dw[21] = 256;
        w.raw(dw, sizeof(dw));
    } else {
        w.raw(o.draw.words, sizeof(o.draw.words));
    }
    w.u8(o.anim.playing ? 1 : 0);
    w.u32(o.anim.start);
    w.u32(o.anim.current);
    w.u32(o.anim.elapsed);
    for (int i = 0; i < 64; ++i) {
        w.i32(o.anim.frames[i].next);
        w.raw(o.anim.frames[i].words, sizeof(o.anim.frames[i].words));
        w.u32(o.anim.frames[i].duration);
    }
    w.u8(o.opacity.exists ? 1 : 0);
    w.u8(o.opacity.playing ? 1 : 0);
    w.i32(o.opacity.base);
    w.u32(o.opacity.start);
    w.u32(o.opacity.current);
    w.u32(o.opacity.elapsed);
    for (int i = 0; i < 8; ++i) {
        w.i32(o.opacity.keys[i].next);
        w.i32(o.opacity.keys[i].value);
        w.u32(o.opacity.keys[i].hold);
        w.u32(o.opacity.keys[i].duration);
    }
    w.i32(o.logical_size[0]);
    w.i32(o.logical_size[1]);
    w.u32((uint32_t)o.children.size());
    for (const auto& kv : o.children) {
        w.i32(kv.first);
        ser_object(w, kv.second);
    }
}

void deser_object(BR& r, SceneObject& o) {
    o.shown = r.u8() != 0;
    o.flags = r.u32();
    o.image = r.str();
    o.has_image = r.u8() != 0;
    o.inline_img.width = (int)r.u32();
    o.inline_img.height = (int)r.u32();
    o.inline_img.has_alpha = r.u8() != 0;
    uint32_t n = r.u32();
    if (n > (1u << 26)) { r.ok = false; return; }
    o.inline_img.bgra.resize(n);
    r.raw(o.inline_img.bgra.data(), n);
    o.has_draw = r.u8() != 0;
    o.depth_bias = r.f32();
    r.raw(o.draw.words, sizeof(o.draw.words));
    o.anim.playing = r.u8() != 0;
    o.anim.start = r.u32();
    o.anim.current = r.u32();
    o.anim.elapsed = r.u32();
    for (int i = 0; i < 64; ++i) {
        o.anim.frames[i].next = r.i32();
        r.raw(o.anim.frames[i].words, sizeof(o.anim.frames[i].words));
        o.anim.frames[i].duration = r.u32();
    }
    o.opacity.exists = r.u8() != 0;
    o.opacity.playing = r.u8() != 0;
    o.opacity.base = r.i32();
    o.opacity.start = r.u32();
    o.opacity.current = r.u32();
    o.opacity.elapsed = r.u32();
    for (int i = 0; i < 8; ++i) {
        o.opacity.keys[i].next = r.i32();
        o.opacity.keys[i].value = r.i32();
        o.opacity.keys[i].hold = r.u32();
        o.opacity.keys[i].duration = r.u32();
    }
    o.logical_size[0] = r.i32();
    o.logical_size[1] = r.i32();
    uint32_t cc = r.u32();
    if (cc > 4096) { r.ok = false; return; }
    o.children.clear();
    for (uint32_t i = 0; i < cc && r.ok; ++i) {
        int key = r.i32();
        SceneObject ch;
        deser_object(r, ch);
        o.children[key] = std::move(ch);
    }
}

}  // namespace

std::string Ps2aVm::serialize_vm_state() {
    BW w;
    w.u32(1);  // version
    // 脚本镜像名
    for (int i = 0; i < 4; ++i) w.str(images[i] ? images[i]->name : std::string());
    w.i32(slot);
    // 0x2b6 在 SYSTEM 指令处理中调用：快照应记录「命令完成后的状态」——pc 指向指令末尾、参数已弹出，
    // 否则读档后会重新执行 0x2b6 再次存档。
    uint32_t snap_pc = pc;
    std::vector<uint8_t> snap_stack = stack;
    if ((pending_cmd == 0x2b2 || pending_cmd == 0x2b6) && pending_pc == pc) {
        snap_pc = pending_end;
        size_t drop = (size_t)pending_nargs * 4;
        if (drop <= snap_stack.size()) snap_stack.resize(snap_stack.size() - drop);
    }
    w.u32(snap_pc);
    w.u32(repeat_count);
    // 变量区
    w.u32((uint32_t)integers.size());
    for (int32_t v : integers) w.i32(v);
    w.u32((uint32_t)bits.size());
    if (!bits.empty()) w.raw(bits.data(), bits.size());
    w.u32((uint32_t)floats.size());
    for (float f : floats) w.f32(f);
    w.u32((uint32_t)strings.size());
    for (const auto& s : strings) w.str(s);
    w.raw(sys_int, sizeof(sys_int));
    w.raw(sys_float, sizeof(sys_float));
    // 调用栈
    w.u32((uint32_t)snap_stack.size());
    if (!snap_stack.empty()) w.raw(snap_stack.data(), snap_stack.size());
    w.u32((uint32_t)frames.size());
    for (int64_t f : frames) w.u32((uint32_t)(uint64_t)f);
    w.u32((uint32_t)cross_calls.size());
    for (int c : cross_calls) w.i32(c);
    w.raw(timers, sizeof(timers));
    // 场景
    w.u32((uint32_t)objects.size());
    for (const auto& kv : objects) {
        w.i32(kv.first);
        ser_object(w, kv.second, true);
    }
    for (int i = 0; i < 12; ++i) {
        const TextObject& t = texts[i];
        w.u8(t.exists ? 1 : 0);
        w.i32(t.glyph_size);
        w.i32(t.spacing[0]); w.i32(t.spacing[1]);
        w.u32(t.color); w.u32(t.decoration_color);
        w.i32(t.decoration);
        w.i32(t.reveal[0]); w.i32(t.reveal[1]);
        w.i32(t.char_delay); w.i32(t.layer);
        w.u8(t.visible ? 1 : 0);
        for (int k = 0; k < 4; ++k) w.i32(t.area[k]);
        w.i32(t.cursor[0]); w.i32(t.cursor[1]);
        w.i32(t.pen[0]); w.i32(t.pen[1]);
        w.i32(t.position[0]); w.i32(t.position[1]);
        w.i32(t.logical_size[0]); w.i32(t.logical_size[1]);
        w.u32(t.outline_mode); w.u32(t.glyph_parameter);
        w.u8(t.ruby ? 1 : 0); w.u8(t.ruby_every_line ? 1 : 0);
        w.i32(t.ruby_size); w.i32(t.ruby_spacing);
        w.u32(t.glyph_capacity); w.u32(t.scale_bits);
        w.str(t.content); w.str(t.raw);
        w.u32((uint32_t)t.runs.size());
        for (const auto& run : t.runs) {
            w.i32(run.x); w.i32(run.y); w.str(run.raw);
        }
    }
    for (int i = 0; i < 8; ++i) {
        const MessageWindow& m = windows[i];
        w.u8(m.exists ? 1 : 0);
        w.i32(m.text);
        w.u8(m.visible ? 1 : 0); w.u8(m.hidden ? 1 : 0);
        w.i32(m.position[0]); w.i32(m.position[1]);
        w.i32(m.size[0]); w.i32(m.size[1]);
        for (int a = 0; a < 2; ++a) for (int b = 0; b < 2; ++b) w.i32(m.switch_positions[a][b]);
        w.u32(m.cursor_mode);
        w.i32(m.cursor_offset[0]); w.i32(m.cursor_offset[1]);
        w.u8(m.position_switch ? 1 : 0);
        ser_object(w, m.object);
        for (int b = 0; b < 32; ++b) {
            const WindowButton& wb = m.buttons[b];
            w.u8(wb.enabled ? 1 : 0);
            w.raw(wb.states, sizeof(wb.states));
            w.raw(wb.hit, sizeof(wb.hit));
            w.u32(wb.state_word);
        }
        w.i32(m.pressed_button);
    }
    for (int i = 0; i < 2; ++i) w.raw(cameras[i].words, sizeof(cameras[i].words));
    w.u32(clear_color);
    w.u8(popup_enabled ? 1 : 0);
    w.u8(second_group_enabled ? 1 : 0);
    for (int i = 0; i < 6; ++i) {
        const ButtonGroup& g = button_groups[i];
        w.u8(g.exists ? 1 : 0);
        w.i32(g.object);
        w.u32((uint32_t)g.buttons.size());
        for (const auto& b : g.buttons) {
            w.u32(b.id);
            w.u8(b.enabled ? 1 : 0);
            for (int k = 0; k < 4; ++k) w.i32(b.rect[k]);
            for (int k = 0; k < 4; ++k) w.i32(b.links[k]);
            for (int s = 0; s < 4; ++s) {
                w.i32(b.images[s].child);
                w.raw(b.images[s].crop, sizeof(b.images[s].crop));
                w.raw(b.images[s].origin, sizeof(b.images[s].origin));
            }
        }
        w.i32(g.current);
        w.u8(g.pressed_visual ? 1 : 0);
        w.i32(g.press_target);
    }
    // 渐变状态
    w.u8(fade.exists ? 1 : 0);
    w.u32(fade.direction); w.u32(fade.color); w.u32(fade.duration);
    w.i32(fade.order); w.u32(fade.elapsed);
    w.u8(fade.finished ? 1 : 0); w.i32(fade.opacity);
    // 可选尾部：3D 设备视图与效果槽（0x260..0x264 / 0x2a2 / 0x2a8）；旧存档无此段，读档时按标记探测
    w.raw("FEX1", 4);
    w.raw(view_words, sizeof(view_words));
    uint32_t fe = 0;
    for (int i = 0; i < 4; ++i)
        if (falling_effects[i].exists) ++fe;
    w.u32(fe);
    for (int i = 0; i < 4; ++i) {
        const auto& e = falling_effects[i];
        if (!e.exists) continue;
        w.i32(i);
        w.str(e.image);
        for (int k = 0; k < 4; ++k) w.u32(e.parameters[k]);
        w.u8(e.follow ? 1 : 0);
        w.u32((uint32_t)e.particles.size());
        for (const auto& p : e.particles) {
            for (int k = 0; k < 5; ++k) w.u32(p.words[k]);
            w.u32(p.opacity);
        }
    }
    uint32_t ge = 0;
    for (int i = 0; i < 4; ++i)
        if (fragment_effects[i].exists) ++ge;
    w.u32(ge);
    for (int i = 0; i < 4; ++i) {
        const auto& e = fragment_effects[i];
        if (!e.exists) continue;
        w.i32(i);
        w.u32(e.parameters[0]); w.u32(e.parameters[1]);
        w.u32(e.elapsed); w.u8(e.complete ? 1 : 0);
        ser_object(w, e.pool);
        w.u32((uint32_t)e.fragments.size());
        for (const auto& f : e.fragments) {
            for (int k = 0; k < 9; ++k) w.u32(f.words[k]);
            ser_object(w, f.object);
        }
    }
    // 可选尾部 CBX1：回调表 + 回调开关（0x89/0x8c）+ 手势状态（gesture_f）。
    // 存/读档菜单打开期间会把 0x89 设为 0、0x352（手势启用）设为 0，而 0x2b5 读档后菜单的
    // 恢复代码不会再执行（VM 状态已被快照替换）；不从快照恢复的话，读档后自动回调
    // （工具栏 cb[17]、intproc 轮询）和手势全部失效。
    // 回调项规范化（对应 cmvs-rs Callback::unused）：slot 0 + target=-1 + params 全 0 的条目
    // 与“从未注册”不可区分（0x8b 注销后留下的占位、或 0x88 注册空回调），读档时按 cmvs-rs
    // restore_callbacks 规则丢弃。写入时同样跳过，保证“存档→读档→再存档”字节稳定
    // （否则该占位在读档后消失，重序列化比存档少 25 B，如 FD 的 cb[3]）。
    auto cb_unused = [](const Callback& c) {
        return c.slot == 0 && c.target == 0xffffffffu && c.params[0] == 0 && c.params[1] == 0 && c.params[2] == 0;
    };
    uint32_t cb_count = 0;
    for (const auto& kv : callbacks)
        if (!cb_unused(kv.second)) ++cb_count;
    w.raw("CBX1", 4);
    w.u8(callbacks_enabled ? 1 : 0);
    w.u8(callbacks_suspended ? 1 : 0);
    w.u32(cb_count);
    for (const auto& kv : callbacks) {
        if (cb_unused(kv.second)) continue;
        w.u32(kv.first);
        w.i32(kv.second.slot);
        w.u32(kv.second.target);
        for (int k = 0; k < 3; ++k) w.u32(kv.second.params[k]);
        w.u8(kv.second.enabled ? 1 : 0);
    }
    // gesture_f 中的瞬时跟踪量（按压起点/滑动位移等）读档时由 gesture_reset_tracking() 清零；
    // 写入时按同一规范化处理，保证 存档→读档→再存档 字节稳定（配置项 0,4,8,12,16,20,24,28,... 保持原值）。
    {
        uint32_t gf[sizeof(gesture_f) / sizeof(gesture_f[0])];
        std::memcpy(gf, gesture_f, sizeof(gf));
        gf[44] = 0xffffffffu;
        gf[88] = 0xffffffffu;
        gf[172] = 0xffffffffu;
        for (int off : {48, 52, 72, 76, 80, 84, 92, 108, 120, 180, 184}) gf[off] = 0;
        w.raw(gf, sizeof(gf));
    }
    // 可选尾部 CNT1：各文本对象的汉化解码标志（读档后恢复的文字用 raw 里的 SJIS 码位重新光栅化，
    // 必须知道该用汉化映射表还是 CP932，否则会把汉化字画成 CP932 同码位的错字）
    w.raw("CNT1", 4);
    for (int i = 0; i < 12; ++i) w.u8(texts[i].cn);
    return w.b;
}

bool Ps2aVm::deserialize_vm_state(const std::string& data) {
    BR r(data);
    if (r.u32() != 1) return false;
    std::string names[4];
    for (int i = 0; i < 4; ++i) names[i] = r.str();
    if (!r.ok) return false;
    // 按需重新加载脚本镜像
    for (int i = 0; i < 4; ++i) {
        if (names[i].empty()) { images[i].reset(); continue; }
        if (images[i] && images[i]->name == names[i]) continue;
        if (!load_script_cb) return false;
        std::vector<uint8_t> raw;
        if (!load_script_cb(names[i], raw)) return false;
        auto sc = std::make_shared<Ps2aScript>();
        std::string e;
        if (!sc->parse(raw.data(), raw.size(), &e)) return false;
        auto im = std::make_shared<Ps2aImage>();
        if (!im->build(names[i], sc, &e)) return false;
        im->text_mode = load_text_mode;  // 保留脚本的文本解码模式（汉化映射表 / GBK / 日文）
        images[i] = im;
    }
    slot = r.i32();
    pc = r.u32();
    repeat_count = r.u32();
    if (slot < 0 || slot > 3 || !images[slot]) return false;
    uint32_t n = r.u32();
    if (n > (1u << 21)) return false;
    integers.resize(n);
    for (uint32_t i = 0; i < n; ++i) integers[i] = r.i32();
    n = r.u32();
    if (n > (1u << 21)) return false;
    bits.resize(n);
    if (n) r.raw(bits.data(), n);
    n = r.u32();
    if (n > (1u << 21)) return false;
    floats.resize(n);
    for (uint32_t i = 0; i < n; ++i) floats[i] = r.f32();
    n = r.u32();
    if (n > 4096) return false;
    strings.resize(n);
    for (uint32_t i = 0; i < n; ++i) strings[i] = r.str();
    r.raw(sys_int, sizeof(sys_int));
    r.raw(sys_float, sizeof(sys_float));
    n = r.u32();
    if (n > (1u << 24)) return false;
    stack.resize(n);
    if (n) r.raw(stack.data(), n);
    n = r.u32();
    if (n > 4096) return false;
    frames.resize(n);
    for (uint32_t i = 0; i < n; ++i) frames[i] = (int64_t)(uint32_t)r.u32();
    n = r.u32();
    if (n > 256) return false;
    cross_calls.resize(n);
    for (uint32_t i = 0; i < n; ++i) cross_calls[i] = r.i32();
    r.raw(timers, sizeof(timers));
    n = r.u32();
    if (n > 4096) return false;
    objects.clear();
    for (uint32_t i = 0; i < n && r.ok; ++i) {
        int key = r.i32();
        SceneObject o;
        deser_object(r, o);
        objects[key] = std::move(o);
    }
    for (int i = 0; i < 12; ++i) {
        TextObject& t = texts[i];
        t.exists = r.u8() != 0;
        t.glyph_size = r.i32();
        t.spacing[0] = r.i32(); t.spacing[1] = r.i32();
        t.color = r.u32(); t.decoration_color = r.u32();
        t.decoration = r.i32();
        t.reveal[0] = r.i32(); t.reveal[1] = r.i32();
        t.char_delay = r.i32(); t.layer = r.i32();
        t.visible = r.u8() != 0;
        for (int k = 0; k < 4; ++k) t.area[k] = r.i32();
        t.cursor[0] = r.i32(); t.cursor[1] = r.i32();
        t.pen[0] = r.i32(); t.pen[1] = r.i32();
        t.position[0] = r.i32(); t.position[1] = r.i32();
        t.logical_size[0] = r.i32(); t.logical_size[1] = r.i32();
        t.outline_mode = r.u32(); t.glyph_parameter = r.u32();
        t.ruby = r.u8() != 0; t.ruby_every_line = r.u8() != 0;
        t.ruby_size = r.i32(); t.ruby_spacing = r.i32();
        t.glyph_capacity = r.u32(); t.scale_bits = r.u32();
        t.content = r.str(); t.raw = r.str();
        t.glyphs.clear();  // 读档后的文本按已完全显示处理（渲染器回退到 layout_text）
        uint32_t rn = r.u32();
        if (rn > 4096) { r.ok = false; break; }
        t.runs.resize(rn);
        for (uint32_t k = 0; k < rn; ++k) {
            t.runs[k].x = r.i32(); t.runs[k].y = r.i32(); t.runs[k].raw = r.str();
        }
    }
    for (int i = 0; i < 8 && r.ok; ++i) {
        MessageWindow& m = windows[i];
        m.exists = r.u8() != 0;
        m.text = r.i32();
        m.visible = r.u8() != 0; m.hidden = r.u8() != 0;
        m.position[0] = r.i32(); m.position[1] = r.i32();
        m.size[0] = r.i32(); m.size[1] = r.i32();
        for (int a = 0; a < 2; ++a) for (int b = 0; b < 2; ++b) m.switch_positions[a][b] = r.i32();
        m.cursor_mode = r.u32();
        m.cursor_offset[0] = r.i32(); m.cursor_offset[1] = r.i32();
        m.position_switch = r.u8() != 0;
        deser_object(r, m.object);
        for (int b = 0; b < 32; ++b) {
            WindowButton& wb = m.buttons[b];
            wb.enabled = r.u8() != 0;
            r.raw(wb.states, sizeof(wb.states));
            r.raw(wb.hit, sizeof(wb.hit));
            wb.state_word = r.u32();
        }
        m.pressed_button = r.i32();
    }
    for (int i = 0; i < 2; ++i) r.raw(cameras[i].words, sizeof(cameras[i].words));
    clear_color = r.u32();
    popup_enabled = r.u8() != 0;
    second_group_enabled = r.u8() != 0;
    for (int i = 0; i < 6 && r.ok; ++i) {
        ButtonGroup& g = button_groups[i];
        g.exists = r.u8() != 0;
        g.object = r.i32();
        uint32_t bn = r.u32();
        if (bn > 1024) { r.ok = false; break; }
        g.buttons.resize(bn);
        for (uint32_t k = 0; k < bn; ++k) {
            ChoiceButton& b = g.buttons[k];
            b.id = r.u32();
            b.enabled = r.u8() != 0;
            for (int j = 0; j < 4; ++j) b.rect[j] = r.i32();
            for (int j = 0; j < 4; ++j) b.links[j] = r.i32();
            for (int s = 0; s < 4; ++s) {
                b.images[s].child = r.i32();
                r.raw(b.images[s].crop, sizeof(b.images[s].crop));
                r.raw(b.images[s].origin, sizeof(b.images[s].origin));
            }
        }
        g.current = r.i32();
        g.pressed_visual = r.u8() != 0;
        g.press_target = r.i32();
    }
    fade.exists = r.u8() != 0;
    fade.direction = r.u32(); fade.color = r.u32(); fade.duration = r.u32();
    fade.order = r.i32(); fade.elapsed = r.u32();
    fade.finished = r.u8() != 0; fade.opacity = r.i32();
    if (!r.ok) return false;
    // 设备视图与效果槽：默认复位，若存档带 FEX1 尾部则恢复
    for (int i = 0; i < 7; ++i) view_words[i] = 0;
    view_words[1] = 0x3f800000u;
    view_words[6] = 0x42340000u;
    for (int i = 0; i < 4; ++i) {
        falling_effects[i] = FallingEffect{};
        fragment_effects[i] = FragmentEffect{};
    }
    if (r.p + 4 <= r.b.size() && std::memcmp(r.b.data() + r.p, "FEX1", 4) == 0) {
        r.p += 4;
        r.raw(view_words, sizeof(view_words));
        uint32_t fe = r.u32();
        if (fe > 4) r.ok = false;
        for (uint32_t i = 0; i < fe && r.ok; ++i) {
            int slot = r.i32();
            FallingEffect e;
            e.exists = true;
            e.image = r.str();
            for (int k = 0; k < 4; ++k) e.parameters[k] = r.u32();
            e.follow = r.u8() != 0;
            uint32_t n = r.u32();
            if (n > 16384) { r.ok = false; break; }
            e.particles.resize(n);
            for (uint32_t k = 0; k < n && r.ok; ++k) {
                for (int j = 0; j < 5; ++j) e.particles[k].words[j] = r.u32();
                e.particles[k].opacity = r.u32();
            }
            if (r.ok && slot >= 0 && slot < 4) falling_effects[slot] = std::move(e);
        }
        uint32_t ge = r.u32();
        if (ge > 4) r.ok = false;
        for (uint32_t i = 0; i < ge && r.ok; ++i) {
            int slot = r.i32();
            FragmentEffect e;
            e.exists = true;
            e.parameters[0] = r.u32(); e.parameters[1] = r.u32();
            e.elapsed = r.u32(); e.complete = r.u8() != 0;
            deser_object(r, e.pool);
            uint32_t n = r.u32();
            if (n > 16384) { r.ok = false; break; }
            e.fragments.resize(n);
            for (uint32_t k = 0; k < n && r.ok; ++k) {
                for (int j = 0; j < 9; ++j) e.fragments[k].words[j] = r.u32();
                deser_object(r, e.fragments[k].object);
            }
            if (r.ok && slot >= 0 && slot < 4) fragment_effects[slot] = std::move(e);
        }
        if (!r.ok) return false;
    }
    // 可选尾部 CBX1：回调表/回调开关/手势状态（见 serialize_vm_state 注释）
    bool have_cbx = false;
    if (r.p + 4 <= r.b.size() && std::memcmp(r.b.data() + r.p, "CBX1", 4) == 0) {
        r.p += 4;
        const bool en = r.u8() != 0;
        const bool susp = r.u8() != 0;
        uint32_t cn = r.u32();
        if (cn > 64) r.ok = false;
        std::map<uint32_t, Callback> saved;
        for (uint32_t i = 0; i < cn && r.ok; ++i) {
            uint32_t idx = r.u32() & 63;
            Callback c;
            c.slot = r.i32();
            c.target = r.u32();
            for (int k = 0; k < 3; ++k) c.params[k] = r.u32();
            c.enabled = r.u8() != 0;
            saved[idx] = c;
        }
        if (r.ok) r.raw(gesture_f, sizeof(gesture_f));
        if (!r.ok) return false;
        // 对应 cmvs-rs ScriptControl::restore_callbacks：
        //  - 公共脚本（slot != 0）的回调保留当前活动表里的（它们由 intproc/intcode 启动时注册）
        //  - 主脚本（slot == 0）的回调按快照恢复（target != -1 即启用）
        //  - 快照里 slot != 0 但当前活动表没有的，以禁用形式保留（target = -1）
        std::map<uint32_t, Callback> merged;
        for (const auto& kv : callbacks)
            if (kv.second.slot != 0) merged[kv.first] = kv.second;
        for (const auto& kv : saved) {
            if (merged.count(kv.first)) continue;
            Callback c = kv.second;
            const bool unused = c.slot == 0 && c.target == 0xffffffffu && c.params[0] == 0 && c.params[1] == 0 && c.params[2] == 0;
            if (c.slot != 0) {
                c.target = 0xffffffffu;
                c.enabled = false;
            } else {
                c.enabled = c.target != 0xffffffffu;
                // 目标 pc 必须是恢复后脚本里的指令边界，否则自动回调会报错退出
                if (c.enabled && (c.slot < 0 || c.slot >= 4 || !images[c.slot] || !images[c.slot]->index.count(c.target)))
                    c.enabled = false;
            }
            if (unused) continue;
            merged[kv.first] = c;
        }
        callbacks = std::move(merged);
        callbacks_enabled = en;
        callbacks_suspended = susp;
        gesture_reset_tracking();  // 配置（0x350..0x368）来自快照，瞬时跟踪状态清零
        have_cbx = true;
    }
    // 可选尾部 CNT1：文本对象的汉化标志
    if (r.p + 4 <= r.b.size() && std::memcmp(r.b.data() + r.p, "CNT1", 4) == 0) {
        r.p += 4;
        for (int i = 0; i < 12 && r.p < r.b.size(); ++i) { uint8_t m = r.u8(); texts[i].cn = m <= 2 ? m : 1; }
    } else if (have_cbx) {
        // 旧存档（无 CNT1）：按当前运行脚本是否汉化推断（汉化版读档后屏幕上/后续都是汉化文本）
        int tm = current_text_mode();
        if (tm)
            for (int i = 0; i < 12; ++i)
                if (texts[i].exists) texts[i].cn = (uint8_t)tm;
    }
    if (!have_cbx) {
        // 旧存档（无 CBX1 段）：按旧行为停用 slot 0 回调，并把被存/读档菜单关掉的开关恢复成正常游玩值
        for (auto& kv : callbacks)
            if (kv.second.slot == 0) { kv.second.enabled = false; kv.second.target = 0xffffffffu; }
        callbacks_enabled = true;
        callbacks_suspended = false;
        if (gesture_f[8] == 0) gesture_f[8] = 1;  // 0x352 手势启用
        gesture_reset_tracking();
    }
    waiting = false;
    wait_auto_done = false;
    wait_elapsed = 0;
    wait_voice = -1;
    timed_wait = false;
    timed_done = false;
    timed_slot = -1;
    timed_win = -1;
    timed_pc = 0;
    timed_elapsed = 0;
    timed_voice = -1;
    text_out_wait = false;
    text_out_win = -1;
    text_out_slot = -1;
    text_out_pc = 0;
    image_changes.clear();
    for (auto& kv : objects)
        if (kv.second.has_draw) kv.second.draw.words[21] = 256;  // 过渡状态不存档，读档时恢复完整不透明度
    change_wait = -1;
    change_wait_slot = -1;
    change_wait_pc = 0;
    change_wait_skip = false;
    change_skip_result = false;
    wait_win = -1;
    fade_wait = false;
    resume_run = false;
    pending_cmd = 0;
    input_pressed_set.clear();
    input_released_set.clear();
    input_held_set.clear();
    // 读档清掉消息快进/自动推进（cmvs-rs MessageFlags::clear_for_load）与残留鼠标状态
    message_skip = false;
    auto_advance = false;
    for (int i = 0; i < 4; ++i) mouse_pressed[i] = mouse_held[i] = mouse_released[i] = false;
    return true;
}

bool Ps2aVm::write_system_save() {
    if (save_dir.empty()) return false;
    ensure_dir_utf8(save_dir);
    BW w;
    w.u32(1);
    w.str(font_face);
    w.u32(text_outline); w.u32(text_bold); w.u32(text_speed);
    w.u32(reveal_mode); w.u32(reveal_duration);
    w.u8(read_skip ? 1 : 0); w.u8(auto_advance ? 1 : 0); w.u8(active_draw ? 1 : 0);
    w.u32(auto_base); w.u32(auto_glyph); w.u32(auto_accel); w.u32(auto_voice_wait);
    w.u8(auto_voice_sync ? 1 : 0);
    w.u32(cursor_auto_clear); w.u32(voice_cut_mode); w.u32(aspect_mode);
    w.u8(aspect_scaling ? 1 : 0); w.u32(others_display_use); w.i32(cursor_id);
    w.u8(effects_enabled ? 1 : 0);
    w.u8(audio_bgm_enabled ? 1 : 0); w.u8(audio_se_enabled ? 1 : 0); w.u8(audio_voice_enabled ? 1 : 0);
    w.u32(audio_master); w.u32(audio_bgm); w.u32(audio_se); w.u32(audio_voice); w.u32(audio_movie);
    w.u32(duck_percent); w.u32(duck_fade_ms); w.u32(duck_wait_ms); w.u8(duck_include_fading ? 1 : 0);
    w.u32(save_header_words[0]); w.u32(save_header_words[1]); w.u32(save_header_words[2]);
    // 持久化变量区（与 start.ps3 bootstrap 范围一致，放宽到全部）
    w.u32((uint32_t)integers.size());
    for (int32_t v : integers) w.i32(v);
    w.u32((uint32_t)bits.size());
    if (!bits.empty()) w.raw(bits.data(), bits.size());
    w.u32((uint32_t)floats.size());
    for (float f : floats) w.f32(f);
    w.u32((uint32_t)strings.size());
    for (const auto& s : strings) w.str(s);
    std::string path = save_dir + "/system.dat";
    FILE* f = open_file_utf8(path, "wb");
    if (!f) return false;
    bool ok = std::fwrite(w.b.data(), 1, w.b.size(), f) == w.b.size();
    std::fclose(f);
    return ok;
}

bool Ps2aVm::read_system_save() {
    if (save_dir.empty()) return false;
    std::string path = save_dir + "/system.dat";
    std::vector<uint8_t> raw;
    if (!read_file_utf8(path, raw)) return false;
    std::string data((const char*)raw.data(), raw.size());
    BR r(data);
    if (r.u32() != 1) return false;
    std::string face = r.str();
    if (!face.empty() && face.size() < 32) font_face = face;
    text_outline = r.u32(); text_bold = r.u32(); text_speed = r.u32();
    reveal_mode = r.u32(); reveal_duration = r.u32();
    read_skip = r.u8() != 0; auto_advance = r.u8() != 0; active_draw = r.u8() != 0;
    auto_base = r.u32(); auto_glyph = r.u32(); auto_accel = r.u32(); auto_voice_wait = r.u32();
    auto_voice_sync = r.u8() != 0;
    cursor_auto_clear = r.u32(); voice_cut_mode = r.u32(); aspect_mode = r.u32();
    aspect_scaling = r.u8() != 0; others_display_use = r.u32(); cursor_id = r.i32();
    effects_enabled = r.u8() != 0;
    audio_bgm_enabled = r.u8() != 0; audio_se_enabled = r.u8() != 0; audio_voice_enabled = r.u8() != 0;
    audio_master = r.u32(); audio_bgm = r.u32(); audio_se = r.u32(); audio_voice = r.u32(); audio_movie = r.u32();
    duck_percent = r.u32(); duck_fade_ms = r.u32(); duck_wait_ms = r.u32(); duck_include_fading = r.u8() != 0;
    save_header_words[0] = r.u32(); save_header_words[1] = r.u32(); save_header_words[2] = r.u32();
    uint32_t cnt = r.u32();
    if (!r.ok || cnt > (1u << 21)) return false;
    integers.resize(cnt);
    for (uint32_t i = 0; i < cnt; ++i) integers[i] = r.i32();
    cnt = r.u32();
    if (!r.ok || cnt > (1u << 21)) return false;
    bits.resize(cnt);
    if (cnt) r.raw(bits.data(), cnt);
    cnt = r.u32();
    if (!r.ok || cnt > (1u << 21)) return false;
    floats.resize(cnt);
    for (uint32_t i = 0; i < cnt; ++i) floats[i] = r.f32();
    cnt = r.u32();
    if (!r.ok || cnt > 4096) return false;
    strings.resize(cnt);
    for (uint32_t i = 0; i < cnt; ++i) strings[i] = r.str();
    return r.ok;
}

bool Ps2aVm::read_save_header(int slot, std::vector<uint8_t>& header) {
    if (save_dir.empty() || slot < 0 || slot > 999) return false;
    char name[32];
    std::snprintf(name, sizeof(name), "/save%03d.dat", slot);
    std::string path = save_dir + name;
    std::vector<uint8_t> raw;
    if (!read_file_utf8(path, raw) || raw.size() < 600) return false;
    header.assign(raw.begin(), raw.begin() + 600);
    if (std::memcmp(header.data(), "CSV", 3) != 0 || header[3] < '2' || header[3] > '9') return false;
    return true;
}

bool Ps2aVm::patch_save_header(int slot, const uint8_t* data, size_t len, size_t offset) {
    if (save_dir.empty() || slot < 0 || slot > 999) return false;
    char name[32];
    std::snprintf(name, sizeof(name), "/save%03d.dat", slot);
    std::string path = save_dir + name;
    std::vector<uint8_t> raw;
    if (!read_file_utf8(path, raw) || raw.size() < 600 || offset + len > 600) return false;
    std::memcpy(raw.data() + offset, data, len);
    return write_file_utf8(path, raw.data(), raw.size());
}

bool Ps2aVm::write_save_slot(int slot) {
    if (save_dir.empty() || slot < 0 || slot > 999) return false;
    ensure_dir_utf8(save_dir);
    std::string payload = captured_snapshot.empty() ? serialize_vm_state() : captured_snapshot;
    std::vector<uint8_t> file(600, 0);
    std::memcpy(file.data(), "CSV2", 4);
    put32(file, 4, 600);
    std::string label = now_label();
    std::memcpy(file.data() + 16, label.c_str(), std::min<size_t>(label.size(), 255));
    // comment 由 0x2bc 单独写入；新存档先留空
    put32(file, 528, save_header_words[0]);
    put32(file, 532, save_header_words[1]);
    put32(file, 536, save_header_words[2]);
    put32(file, 540, (uint32_t)(600 + payload.size()));
    bool has_thumb = thumb_enabled && !thumbnail_rgba.empty();
    uint16_t tf = has_thumb ? 1 : 0;
    std::memcpy(file.data() + 548, &tf, 2);
    uint16_t tw = (uint16_t)thumb_width, th = (uint16_t)thumb_height;
    std::memcpy(file.data() + 550, &tw, 2);
    std::memcpy(file.data() + 552, &th, 2);
    put32(file, 560, (uint32_t)payload.size());
    // 缩略图附加在 payload 之后：先写 payload，再写缩略图尺寸/像素；为简化直接把缩略图放在 payload 前部
    std::string full;
    full.reserve(payload.size() + 8 + thumbnail_rgba.size());
    full += payload;
    if (has_thumb) {
        uint32_t tw32 = (uint32_t)thumb_width, th32 = (uint32_t)thumb_height;
        full.append((const char*)&tw32, 4);
        full.append((const char*)&th32, 4);
        full.append((const char*)thumbnail_rgba.data(), thumbnail_rgba.size());
        put32(file, 564, (uint32_t)thumbnail_rgba.size());
    }
    put32(file, 540, (uint32_t)(600 + full.size()));
    char name[32];
    std::snprintf(name, sizeof(name), "/save%03d.dat", slot);
    std::string path = save_dir + name;
    std::vector<uint8_t> out = file;
    out.insert(out.end(), full.begin(), full.end());
    bool ok = write_file_utf8(path, out.data(), out.size());
    if (ok) write_system_save();  // cmvs-rs：每次写剧情存档同时写系统存档
    return ok;
}

bool Ps2aVm::load_save_slot(int slot) {
    if (save_dir.empty() || slot < 0 || slot > 999) return false;
    char name[32];
    std::snprintf(name, sizeof(name), "/save%03d.dat", slot);
    std::string path = save_dir + name;
    std::vector<uint8_t> raw;
    if (!read_file_utf8(path, raw) || raw.size() < 600) return false;
    std::string data((const char*)raw.data(), raw.size());
    if (std::memcmp(data.data(), "CSV", 3) != 0) return false;
    uint32_t payload_len = get32((const uint8_t*)data.data() + 560);
    if (600 + payload_len > data.size()) return false;
    save_header_words[0] = get32((const uint8_t*)data.data() + 528);
    save_header_words[1] = 0;  // cmvs-rs: 读档后 offset 532 清零
    save_header_words[2] = get32((const uint8_t*)data.data() + 536);
    std::string payload = data.substr(600, payload_len);
    if (!deserialize_vm_state(payload)) return false;
    snapshot_loaded = true;
    return true;
}

int Ps2aVm::latest_save_slot(int start, int count) {
    if (start < 0 || count <= 0 || start + count > 1000) return -1;
    int latest = -1;
    uint32_t best = 0;
    for (int slot = start; slot < start + count; ++slot) {
        std::vector<uint8_t> header;
        if (!read_save_header(slot, header)) continue;
        std::string label;
        for (size_t i = 16; i < 272 && header[i]; ++i) label.push_back((char)header[i]);
        uint32_t key = 0;
        if (!parse_ordering_key(label, key)) continue;
        if (key > best) { best = key; latest = slot; }
    }
    return latest;
}

void Ps2aVm::apply_slot_info(int slot, int object, int child, uint32_t label_ref, uint32_t text_ref) {
    std::vector<uint8_t> header;
    if (!read_save_header(slot, header)) {
        sys_int[0] = 0;
        return;
    }
    std::string label, comment;
    for (size_t i = 16; i < 272 && header[i]; ++i) label.push_back((char)header[i]);
    for (size_t i = 272; i < 528 && header[i]; ++i) comment.push_back((char)header[i]);
    uint32_t key = 0;
    parse_ordering_key(label, key);
    if ((label_ref >> 30) == 2 && (label_ref & 0x3fffffffu) < strings.size())
        strings[label_ref & 0x3fffffffu] = label;
    if ((text_ref >> 30) == 2 && (text_ref & 0x3fffffffu) < strings.size())
        strings[text_ref & 0x3fffffffu] = comment;
    // 缩略图（如果有）附加在 payload 尾部
    if (get16((const uint8_t*)header.data() + 548) != 0) {
        char name[32];
        std::snprintf(name, sizeof(name), "/save%03d.dat", slot);
        std::string path = save_dir + name;
        std::vector<uint8_t> raw;
        if (read_file_utf8(path, raw)) {
            uint32_t payload_len = get32((const uint8_t*)header.data() + 560);
            size_t off = (size_t)600 + payload_len;
            if (off + 8 <= raw.size()) {
                uint32_t tw = 0, th = 0;
                std::memcpy(&tw, raw.data() + off, 4);
                std::memcpy(&th, raw.data() + off + 4, 4);
                size_t pix = (size_t)tw * th * 4;
                if (tw > 0 && th > 0 && tw <= 2048 && th <= 2048 && off + 8 + pix <= raw.size()) {
                    const uint8_t* rgba = raw.data() + off + 8;
                    SceneObject* target = nullptr;
                    auto oit = objects.find(object);
                    if (oit != objects.end()) {
                        if (child < 0) {
                            oit->second = SceneObject{};
                            target = &oit->second;
                        } else if (child < 768) {
                            target = &oit->second.children[child];
                        }
                    }
                    if (target) {
                        target->inline_img.width = (int)tw;
                        target->inline_img.height = (int)th;
                        target->inline_img.has_alpha = true;
                        target->inline_img.bgra.resize(pix);
                        for (uint32_t i = 0; i < tw * th; ++i) {
                            target->inline_img.bgra[i * 4 + 0] = rgba[i * 4 + 2];
                            target->inline_img.bgra[i * 4 + 1] = rgba[i * 4 + 1];
                            target->inline_img.bgra[i * 4 + 2] = rgba[i * 4 + 0];
                            target->inline_img.bgra[i * 4 + 3] = rgba[i * 4 + 3];
                        }
                    }
                }
            }
        }
    }
    sys_int[4] = get32((const uint8_t*)header.data() + 528);
    sys_int[5] = get32((const uint8_t*)header.data() + 532);
    sys_int[6] = get32((const uint8_t*)header.data() + 536);
    sys_int[1] = key;
    sys_int[0] = 1;
}

}  // namespace vgemu
