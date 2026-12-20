// VGEmu core — PS2A (CMVS) 脚本虚拟机实现
// 移植自 tools/ps2a_vm.py（语义参考 cmvs-rs crates/cmvs-core/src/vm/*）
#include "vgemu/ps2a_vm.h"
#include "vgemu/fsutil.h"
#include "vgemu/image_filter.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <stdexcept>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#else
#include <iconv.h>
#endif

namespace vgemu {

#include "cn_sjis_map.inc"

static int g_glyph_mode = 0;  // 0=日文 CP932 / 1=汉化映射表 / 2=GBK
int g_vg_frame = 0;  // 测试用：当前 vgtest 帧号（仅调试日志）
void set_vg_debug_frame(int f) { g_vg_frame = f; }

#include "cvns_map.inc"

// CVNS (PSS0) scripts encode system commands with the older CVNS numbering.
// Translate through the reviewed cvns-20050216 table (generated from cmvs-rs
// profile; see tools/gen_cvns_map.py). 0x7fe = reviewed no-op stub, 0x7ff =
// unreviewed command (no effect). PS2A scripts skip this translation.
static uint16_t cvns_runtime_command(uint16_t source) {
    if (source < 0x230) return kCvnsRuntimeMap[source];
    return 0x7ff;
}

void set_glyph_mode(int mode) { g_glyph_mode = mode; }
int glyph_mode() { return g_glyph_mode; }

// 文本双字节首字节判断：SJIS（0x81-0x9F / 0xE0-0xFC）或 GBK（0x81-0xFE，模式 2）
static inline bool text_lead(uint8_t b, int mode) {
    if (mode == 2) return b >= 0x81;
    return (b >= 0x81 && b <= 0x9f) || (b >= 0xe0 && b <= 0xfc);
}

static void append_utf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) {
        out.push_back((char)cp);
    } else if (cp < 0x800) {
        out.push_back((char)(0xC0 | (cp >> 6)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back((char)(0xE0 | (cp >> 12)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else {
        out.push_back((char)(0xF0 | (cp >> 18)));
        out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    }
}

// 可选的每游戏借字映射表覆盖（见 ps2a_vm.h）。默认用从 ハピメア PC 汉化版内存导出的 kCnSjisMap；
// 不同汉化补丁（如 FD）的借字码位分配不同，可由外部文件提供自己的 65536 项表。
static uint16_t g_cn_map_override[65536];
static bool g_cn_map_custom = false;

bool ps2a_load_cn_map_file(const std::string& path, std::string* err) {
    std::vector<uint8_t> raw;
    if (!read_file_utf8(path, raw)) {
        if (err) *err = "cannot read: " + path;
        return false;
    }
    if (raw.size() != 65536u * 2u) {
        if (err) *err = "bad size (expect 131072 bytes for 65536 uint16 LE): " + std::to_string(raw.size());
        return false;
    }
    for (size_t i = 0; i < 65536; ++i)
        g_cn_map_override[i] = (uint16_t)(raw[i * 2] | (raw[i * 2 + 1] << 8));
    g_cn_map_custom = true;
    return true;
}

void ps2a_reset_cn_map() { g_cn_map_custom = false; }
bool ps2a_cn_map_is_custom() { return g_cn_map_custom; }

std::string cn_code_to_utf8(uint32_t code) {
    if (code > 0xFFFF) return {};
    uint16_t u = g_cn_map_custom ? g_cn_map_override[code] : kCnSjisMap[code];
    if (u == 0) return {};
    std::string out;
    append_utf8(out, u);
    return out;
}

static std::string cp932_code_to_utf8(uint32_t code) {
    std::string b;
    if (code <= 0xFF) {
        b.push_back((char)code);
    } else {
        b.push_back((char)((code >> 8) & 0xFF));
        b.push_back((char)(code & 0xFF));
    }
    return cp932_to_utf8(b);
}

static std::string gbk_code_to_utf8(uint32_t code) {
    std::string b;
    if (code <= 0xFF) {
        b.push_back((char)code);
    } else {
        b.push_back((char)((code >> 8) & 0xFF));
        b.push_back((char)(code & 0xFF));
    }
    return gbk_to_utf8(b);
}

std::string glyph_code_to_utf8(uint32_t code) {
    if (g_glyph_mode == 1 && code <= 0xFFFF) {
        std::string s = cn_code_to_utf8(code);
        if (!s.empty()) return s;
    } else if (g_glyph_mode == 2) {
        std::string s = gbk_code_to_utf8(code);
        if (!s.empty()) return s;
    }
    return cp932_code_to_utf8(code);
}

// 按字节串解码文本：mode 0=日文 CP932；1=汉化映射表（ASCII 与单字节按 CP932，双字节查表）；2=GBK
static std::string decode_text_bytes(const std::string& bytes, int mode) {
    if (mode == 0) return cp932_to_utf8(bytes);
    if (mode == 2) return gbk_to_utf8(bytes);
    std::string out;
    for (size_t i = 0; i < bytes.size();) {
        uint8_t b = (uint8_t)bytes[i];
        if (b < 0x80) {
            out.push_back((char)b);
            ++i;
        } else if (b >= 0x81 && b <= 0x9f) {
            if (i + 1 >= bytes.size()) break;
            uint32_t code = ((uint32_t)b << 8) | (uint8_t)bytes[i + 1];
            std::string u = cn_code_to_utf8(code);
            if (u.empty()) u = cp932_code_to_utf8(code);
            out += u;
            i += 2;
        } else if (b >= 0xa1 && b <= 0xdf) {
            out += cp932_code_to_utf8(b);
            ++i;
        } else if (b >= 0xe0 && b <= 0xfc) {
            if (i + 1 >= bytes.size()) break;
            uint32_t code = ((uint32_t)b << 8) | (uint8_t)bytes[i + 1];
            std::string u = cn_code_to_utf8(code);
            if (u.empty()) u = cp932_code_to_utf8(code);
            out += u;
            i += 2;
        } else {
            out.push_back((char)b);
            ++i;
        }
    }
    return out;
}

namespace {

inline uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
inline uint32_t rd32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
inline void wr32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

inline int32_t s32(uint32_t v) { return (int32_t)v; }
inline uint32_t u32(int32_t v) { return (uint32_t)v; }
inline uint32_t f32_bits(float f) { uint32_t b; memcpy(&b, &f, 4); return b; }
inline float bits_f32(uint32_t b) { float f; memcpy(&f, &b, 4); return f; }

int32_t trunc_i32(float v) {
    double d = (double)v;
    if (!(d >= -2147483648.0) || !(d < 2147483648.0)) return INT32_MIN;
    return (int32_t)d;
}

[[noreturn]] void fail(const std::string& msg) { throw std::runtime_error(msg); }

// 计算窗口文本追加后的笔位终点（与 cmvs-rs append 末尾 text.cursor = [x,y] 对应，供等待光标定位）
void compute_text_pen(const TextObject& t, const std::string& raw, int out_pen[2]) {
    auto lead = [&](uint8_t b) { return text_lead(b, t.cn); };
    auto no_break = [](uint32_t code) {
        return code == 0x8141 || code == 0x8142 || code == 0x8176 || code == 0x8178;
    };
    int size = t.glyph_size > 0 ? t.glyph_size : 27;
    int spx = t.spacing[0] > 0 ? t.spacing[0] : 0;
    int spy = t.spacing[1] > 0 ? t.spacing[1] : 0;
    int area_x = t.area[0], area_y = t.area[1], area_w = t.area[2];
    if (area_w < size * 4) area_w = std::max(size * 4, 1280 - area_x * 2);
    int limit = area_x + area_w - spx - size;
    bool ruby = t.ruby;
    int ruby_size = t.ruby_size > 0 ? t.ruby_size : 0;
    bool marks[32] = {};
    if (ruby) {
        int x = t.cursor[0], line = 0;
        for (size_t i = 0; i < raw.size();) {
            uint8_t b = (uint8_t)raw[i];
            if (b == '\\') {
                uint8_t n = (i + 1 < raw.size()) ? (uint8_t)raw[i + 1] : 0;
                if (n == 'n') { x = area_x; if (line < 31) ++line; i += 2; }
                else if (n == 'c') { x = area_x; i += 2; }
                else if (n == 't') i += 2;
                else if (n == 'w') i += 3;
                else i += 2;
                continue;
            }
            if (b == '{') {
                if (x >= limit) { x = area_x; if (line < 31) ++line; }
                if (line < 32) marks[line] = true;
                size_t j = i + 1;
                bool in_ruby = false;
                while (j < raw.size()) {
                    uint8_t c = (uint8_t)raw[j];
                    if (c == '/') { in_ruby = true; ++j; continue; }
                    if (c == '}') { ++j; break; }
                    if (lead(c)) {
                        if (!in_ruby) x += size + spx;
                        j += (j + 1 < raw.size()) ? 2 : 1;
                    } else {
                        ++j;
                    }
                }
                i = j;
                continue;
            }
            if (lead(b)) {
                if (i + 1 >= raw.size()) break;
                uint32_t code = ((uint32_t)b << 8) | (uint8_t)raw[i + 1];
                i += 2;
                if (x >= limit && !no_break(code)) { x = area_x; if (line < 31) ++line; }
                x += size + spx;
            } else {
                ++i;
                if (x >= limit) { x = area_x; if (line < 31) ++line; }
                x += (size >> 1) + spx;
            }
        }
    }
    int x = t.cursor[0], y = t.cursor[1], line = 0;
    auto marked = [&](int ln) { return ruby && (t.ruby_every_line || (ln >= 0 && ln < 32 && marks[ln])); };
    if (ruby && marks[0]) y += ruby_size;
    auto new_line = [&]() {
        ++line;
        if (marked(line)) y += ruby_size;
        x = area_x;
        y += size + spy;
    };
    for (size_t i = 0; i < raw.size();) {
        uint8_t b = (uint8_t)raw[i];
        if (b == '\\') {
            uint8_t n = (i + 1 < raw.size()) ? (uint8_t)raw[i + 1] : 0;
            if (n == 'n') { new_line(); i += 2; }
            else if (n == 'c') { x = area_x; y = area_y; i += 2; }
            else if (n == 't') i += 2;
            else if (n == 'w') i += (i + 2 < raw.size()) ? 3 : (raw.size() - i);
            else i += 2;
            continue;
        }
        if (b == '{') {
            if (x >= limit) new_line();
            size_t j = i + 1;
            bool in_ruby = false;
            while (j < raw.size()) {
                uint8_t c = (uint8_t)raw[j];
                if (c == '/') { in_ruby = true; ++j; continue; }
                if (c == '}') { ++j; break; }
                if (lead(c)) {
                    if (!in_ruby) x += size + spx;
                    j += (j + 1 < raw.size()) ? 2 : 1;
                } else {
                    ++j;
                }
            }
            i = j;
            continue;
        }
        if (lead(b)) {
            if (i + 1 >= raw.size()) break;
            uint32_t code = ((uint32_t)b << 8) | (uint8_t)raw[i + 1];
            i += 2;
            if (x >= limit && !no_break(code)) new_line();
            x += size + spx;
        } else {
            ++i;
            if (x >= limit) new_line();
            x += (size >> 1) + spx;
        }
    }
    out_pen[0] = x;
    out_pen[1] = y;
}

}  // namespace

// 0x152 追加文本时排版并记录字形（对应 cmvs-rs render/message/output.rs append/retime/push）：
// 几何与渲染器 layout_text 完全一致；同时按 0x147 字间延迟 / 0x2e1 速度 / 0x2e2 显示方式 / 0x2e3 时长
// 为每个字形写入逐字显示计时（隐藏 → 淡入/擦除 → 显示）。
void Ps2aVm::append_text_glyphs(TextObject& t, const std::string& raw, bool skip) {
    auto lead = [&](uint8_t b) { return text_lead(b, t.cn); };
    auto no_break = [](uint32_t code) {
        return code == 0x8141 || code == 0x8142 || code == 0x8176 || code == 0x8178;
    };
    int size = t.glyph_size > 0 ? t.glyph_size : 27;
    int spx = t.spacing[0] > 0 ? t.spacing[0] : 0;
    int spy = t.spacing[1] > 0 ? t.spacing[1] : 0;
    int area_x = t.area[0], area_y = t.area[1], area_w = t.area[2];
    if (area_w < size * 4) area_w = std::max(size * 4, 1280 - area_x * 2);
    int limit = area_x + area_w - spx - size;
    bool ruby = t.ruby;
    int ruby_size = t.ruby_size > 0 ? t.ruby_size : 0;
    bool marks[32] = {};
    if (ruby) {
        int mx = t.cursor[0], mline = 0;
        for (size_t i = 0; i < raw.size();) {
            uint8_t b = (uint8_t)raw[i];
            if (b == '\\') {
                uint8_t n = (i + 1 < raw.size()) ? (uint8_t)raw[i + 1] : 0;
                if (n == 'n') { mx = area_x; if (mline < 31) ++mline; i += 2; }
                else if (n == 'c') { mx = area_x; i += 2; }
                else if (n == 't') i += 2;
                else if (n == 'w') i += 3;
                else i += 2;
                continue;
            }
            if (b == '{') {
                if (mx >= limit) { mx = area_x; if (mline < 31) ++mline; }
                if (mline < 32) marks[mline] = true;
                size_t j = i + 1;
                bool in_ruby = false;
                while (j < raw.size()) {
                    uint8_t c = (uint8_t)raw[j];
                    if (c == '/') { in_ruby = true; ++j; continue; }
                    if (c == '}') { ++j; break; }
                    if (lead(c)) {
                        if (!in_ruby) mx += size + spx;
                        j += (j + 1 < raw.size()) ? 2 : 1;
                    } else {
                        ++j;
                    }
                }
                i = j;
                continue;
            }
            if (lead(b)) {
                if (i + 1 >= raw.size()) break;
                uint32_t code = ((uint32_t)b << 8) | (uint8_t)raw[i + 1];
                i += 2;
                if (mx >= limit && !no_break(code)) { mx = area_x; if (mline < 31) ++mline; }
                mx += size + spx;
            } else {
                ++i;
                if (mx >= limit) { mx = area_x; if (mline < 31) ++mline; }
                mx += (size >> 1) + spx;
            }
        }
    }
    int x = t.cursor[0], y = t.cursor[1], line = 0;
    auto marked = [&](int ln) { return ruby && (t.ruby_every_line || (ln >= 0 && ln < 32 && marks[ln])); };
    if (ruby && marks[0]) y += ruby_size;
    auto new_line = [&]() {
        ++line;
        if (marked(line)) y += ruby_size;
        x = area_x;
        y += size + spy;
    };
    uint32_t interval = skip ? 0u : (uint32_t)((uint64_t)text_speed * (uint64_t)std::max(0, t.char_delay) / 10);
    // 逐字渐变时长（ms）：比原实现更短，文字更快变实（0x2e3 EFFECT_TIMER 0..4）
    static const uint32_t kDurations[5] = {0, 80, 140, 200, 260};
    uint32_t duration_ms = kDurations[reveal_duration <= 4 ? reveal_duration : 2];
    uint32_t mode = reveal_mode <= 2 ? reveal_mode : 0;
    uint32_t delay = 0;
    bool instant = false;
    int last = -1;
    auto push = [&](uint32_t code, int gx, int gy, int gsize) -> int {
        if (t.glyphs.size() >= 4096) return -1;
        TextGlyph g;
        g.code = code;
        g.x = gx;
        g.y = gy;
        g.size = gsize;
        g.color = t.color;
        g.decoration_color = t.decoration_color;
        g.gradient = (t.decoration >= 1 && t.decoration <= 3) ? (uint32_t)t.decoration : 0u;
        g.outline_mode = t.outline_mode;
        g.delay_ms = 0; g.elapsed_ms = 0; g.duration_ms = 350;
        g.active = false; g.shown = true; g.opacity = 255; g.reveal_mode = 0;
        g.reveal_width = (uint32_t)gsize + 4;
        t.glyphs.push_back(g);
        return (int)t.glyphs.size() - 1;
    };
    auto retime = [&](int gi, uint32_t d, bool inst) -> uint32_t {
        if (inst) return 0;
        if (interval == 0) return d;
        if (gi < 0 || gi >= (int)t.glyphs.size()) return d;
        TextGlyph& g = t.glyphs[(size_t)gi];
        g.delay_ms = d;
        g.elapsed_ms = 0;
        g.active = true;
        g.shown = false;
        g.reveal_mode = mode;
        g.duration_ms = duration_ms;
        g.opacity = mode == 1 ? 0u : 255u;
        g.reveal_width = mode == 2 ? 0u : (uint32_t)g.size + 4;
        return d + interval;
    };
    for (size_t i = 0; i < raw.size();) {
        uint8_t b = (uint8_t)raw[i];
        if (b == '\\') {
            uint8_t n = (i + 1 < raw.size()) ? (uint8_t)raw[i + 1] : 0;
            if (n == 'n') {
                new_line();
                i += 2;
            } else if (n == 'c') {
                t.glyphs.clear();
                last = -1;
                x = area_x;
                y = area_y;
                i += 2;
            } else if (n == 't') {
                delay = 0;
                i += 2;
            } else if (n == 'w') {
                uint8_t sel = (i + 2 < raw.size()) ? (uint8_t)raw[i + 2] : 0;
                if (sel == 'c') { instant = true; delay = 0; }
                else if (sel == 's') instant = false;
                i += (i + 2 < raw.size()) ? 3 : (raw.size() - i);
            } else {
                i += 2;
            }
            continue;
        }
        if (b == '{') {
            if (x >= limit) new_line();
            std::vector<uint32_t> base, rub;
            size_t j = i + 1;
            bool in_ruby = false;
            while (j < raw.size()) {
                uint8_t c = (uint8_t)raw[j];
                if (c == '/') { in_ruby = true; ++j; continue; }
                if (c == '}') { ++j; break; }
                if (lead(c)) {
                    if (j + 1 >= raw.size()) { ++j; break; }
                    uint32_t code = ((uint32_t)c << 8) | (uint8_t)raw[j + 1];
                    (in_ruby ? rub : base).push_back(code);
                    j += 2;
                } else {
                    ++j;
                }
            }
            int start = x;
            int ruby_y = y - ruby_size;
            uint32_t group_delay = delay;
            for (uint32_t code : base) {
                last = push(code, x, y, size);
                x += size + spx;
                delay = retime(last, delay, instant);
            }
            if (ruby && !rub.empty() && ruby_size > 0) {
                int count = (int)rub.size();
                long long width = (long long)(x - start) << 10;
                long long total = (long long)count * ruby_size << 10;
                long long rx, step;
                if (total <= width) {
                    long long gap = (width - total) / (count * 2);
                    step = (((long long)ruby_size << 9) + gap) * 2;
                    rx = ((long long)start << 10) + gap;
                } else {
                    rx = ((long long)start << 10) - ((total - width) >> 1);
                    step = (long long)ruby_size << 10;
                }
                step += t.ruby_spacing;
                uint32_t ruby_delay = group_delay;
                for (uint32_t code : rub) {
                    last = push(code, (int)(rx >> 10), ruby_y, ruby_size);
                    rx += step;
                    ruby_delay = retime(last, ruby_delay, instant);
                }
            }
            i = j;
            continue;
        }
        if (lead(b)) {
            if (i + 1 >= raw.size()) break;
            uint32_t code = ((uint32_t)b << 8) | (uint8_t)raw[i + 1];
            i += 2;
            if (x >= limit && !no_break(code)) new_line();
            last = push(code, x, y, size);
            delay = retime(last, delay, instant);
            x += size + spx;
        } else {
            ++i;
            if (x >= limit) new_line();
            last = push(b, x, y, size);
            delay = retime(last, delay, instant);
            x += (size >> 1) + spx;
        }
    }
}

// 自动送り等待时长（cmvs-rs AutoAdvanceSettings::text_delay_ms / 0x14005e220）：
// linear = 5 * (glyphs * per_glyph + 20 * base)；有加速时按 0.25*accel 递增步长削减，结果夹在 [base*100, 65535]。
uint32_t Ps2aVm::text_delay_ms(size_t glyphs) const {
    uint32_t g = (uint32_t)std::min<size_t>(glyphs, 4096);
    uint32_t linear = 5u * (g * auto_glyph + 20u * auto_base);
    if (auto_accel == 0 || auto_glyph == 0) return linear;
    float target = (float)(int32_t)(auto_glyph * 5u);
    float increment = (float)(int32_t)auto_accel * 0.25f;
    float sum = 0.0f, step = 0.0f;
    for (uint32_t i = 0; i < g; ++i) {
        sum += step;
        if (target > step) step += increment;
    }
    int32_t reduction = (int32_t)sum;
    uint32_t result = linear - (uint32_t)reduction;
    if (result > 65535u) result = linear;
    uint32_t minimum = auto_base * 100u;
    return result > minimum ? result : minimum;
}

// 文本字形数（用于自动送り计时）：优先用 0x152 记录的字形表；读档回退等情况按 raw 粗算
size_t Ps2aVm::message_glyph_count(const MessageWindow* win) const {
    if (!win) return 0;
    int ti = win->text;
    if (ti < 0 || ti >= 12) return 0;
    const TextObject& t = texts[ti];
    if (!t.glyphs.empty()) return t.glyphs.size();
    size_t n = 0;
    for (size_t i = 0; i < t.raw.size();) {
        uint8_t b = (uint8_t)t.raw[i];
        if (b == '\\') {
            uint8_t e = (i + 1 < t.raw.size()) ? (uint8_t)t.raw[i + 1] : 0;
            i += (e == 'w') ? 3 : 2;
            continue;
        }
        if (b == '{') {
            ++i;
            while (i < t.raw.size() && t.raw[i] != '}') {
                uint8_t c = (uint8_t)t.raw[i];
                if (c == '/') { ++i; continue; }
                if (c == '}') break;
                if (text_lead(c, t.cn)) { ++n; i += 2; }
                else ++i;
            }
            if (i < t.raw.size()) ++i;
            continue;
        }
        if (text_lead(b, t.cn)) { ++n; i += 2; }
        else { ++n; ++i; }
    }
    return n;
}

// 等待光标（红白方块 child 2/3）：显示时定位到 text.pen + cursor_offset（cursor_mode==3）
void Ps2aVm::set_window_wait_cursor(MessageWindow* win, bool shown) {
    if (!win) return;
    for (int id : {2, 3}) {
        auto it = win->object.children.find((uint16_t)id);
        if (it == win->object.children.end()) continue;
        SceneObject& ch = it->second;
        if (shown && win->cursor_mode == 3 && ch.has_draw) {
            int ti = win->text;
            int px = 0, py = 0;
            if (ti >= 0 && ti < 12) {
                px = texts[ti].pen[0] + win->cursor_offset[0];
                py = texts[ti].pen[1] + win->cursor_offset[1];
            }
            ch.draw.words[8] = (uint32_t)px;
            ch.draw.words[9] = (uint32_t)py;
        }
        ch.shown = shown;
    }
    // 羽毛笔（child 9）：PC 原版在等待点击时显示（int[0x8c2] 为羽毛笔开关）。
    // 本作脚本在移植版 VM 中该分支条件位未命中，这里直接按等待状态显示。
    auto pit = win->object.children.find((uint16_t)9);
    if (pit != win->object.children.end()) {
        SceneObject& pen = pit->second;
        bool enabled = true;
        if ((int)integers.size() > 0x8c2) enabled = integers[0x8c2] != 0;
        if (enabled && pen.has_draw) pen.shown = shown;
    }
}

namespace {

std::string fmt_hex(uint32_t v) {
    char b[32];
    std::snprintf(b, sizeof(b), "%#x", v);
    return b;
}

int32_t binary_int(uint16_t op, int32_t l, int32_t r) {
    switch (op) {
        case 0x160: return (int32_t)((uint32_t)l * (uint32_t)r);
        case 0x161: {
            if (r == 0) fail("int division by zero");
            int64_t q = (int64_t)l / (int64_t)r;
            return (int32_t)q;
        }
        case 0x162: {
            if (r == 0) fail("int rem by zero");
            int64_t q = (int64_t)l / (int64_t)r;
            return (int32_t)((int64_t)l - q * (int64_t)r);
        }
        case 0x163: return (int32_t)((uint32_t)l + (uint32_t)r);
        case 0x164: return (int32_t)((uint32_t)l - (uint32_t)r);
        case 0x165: return l & r;
        case 0x166: return l | r;
        case 0x167: return l ^ r;
        case 0x168: return (int32_t)((uint32_t)l << (r & 31));
        case 0x169: return l >> (r & 31);
        case 0x16a: return l > r ? 1 : 0;
        case 0x16b: return l >= r ? 1 : 0;
        case 0x16c: return l < r ? 1 : 0;
        case 0x16d: return l <= r ? 1 : 0;
        case 0x16e: return (l != 0 && r != 0) ? 1 : 0;
        case 0x16f: return (l != 0 || r != 0) ? 1 : 0;
        case 0x171: return l == r ? 1 : 0;
        case 0x172: return l != r ? 1 : 0;
        default: fail("bad int op " + fmt_hex(op));
    }
}

float binary_float(uint16_t op, float l, float r) {
    switch (op) {
        case 0x160: return l * r;
        case 0x161: return r != 0.0f ? l / r : std::nanf("");
        case 0x163: return l + r;
        case 0x164: return l - r;
        case 0x162:
        case 0x165: case 0x166: case 0x167: case 0x168: case 0x169:
            return (float)binary_int(op, trunc_i32(l), trunc_i32(r));
        case 0x16a: return l > r ? 1.0f : 0.0f;
        case 0x16b: return l >= r ? 1.0f : 0.0f;
        case 0x16c: return l < r ? 1.0f : 0.0f;
        case 0x16d: return l <= r ? 1.0f : 0.0f;
        case 0x16e: return (l != 0.0f && r != 0.0f) ? 1.0f : 0.0f;
        case 0x16f: return (l != 0.0f || r != 0.0f) ? 1.0f : 0.0f;
        case 0x171: return l == r ? 1.0f : 0.0f;
        case 0x172: return l != r ? 1.0f : 0.0f;
        default: fail("bad float op " + fmt_hex(op));
    }
}

uint16_t compound_op(uint16_t op) {
    switch (op) {
        case 0x175: return 0x163;
        case 0x176: return 0x164;
        case 0x177: return 0x160;
        case 0x178: return 0x161;
        case 0x179: return 0x165;
        case 0x17a: return 0x166;
        case 0x17b: return 0x162;
        case 0x17c: return 0x167;
        case 0x17d: return 0x168;
        case 0x17e: return 0x169;
        default: return op;
    }
}
inline bool is_compound(uint16_t op) { return op >= 0x175 && op <= 0x17e; }

// ---------------- 解码器 ----------------
struct Decoder {
    const std::vector<uint8_t>& code;

    uint16_t word(uint32_t pos) const {
        if ((size_t)pos + 2 > code.size()) fail("truncated word at " + fmt_hex(pos));
        return rd16(code.data() + pos);
    }
    uint32_t dword(uint32_t pos) const {
        if ((size_t)pos + 4 > code.size()) fail("truncated dword at " + fmt_hex(pos));
        return rd32(code.data() + pos);
    }

    std::shared_ptr<Ps2aExpr> expr(uint32_t pos, uint32_t& out_end, int depth = 0) const {
        if (depth >= 64) fail("expr depth at " + fmt_hex(pos));
        uint32_t start = pos;
        uint16_t kind = word(pos);
        pos += 2;
        if (kind < 0x200 || kind > 0x202) fail("expected expr prefix at " + fmt_hex(start));
        auto e = std::make_shared<Ps2aExpr>();
        e->pc = start;
        e->kind = kind;
        while (true) {
            uint32_t at = pos;
            uint16_t tag = word(pos);
            pos += 2;
            if (tag == 0x20f) {
                e->end = pos;
                out_end = pos;
                return e;
            }
            if (e->terms.size() >= 128) fail("expr term limit at " + fmt_hex(at));
            Ps2aTerm t;
            if (tag == 0x200 && kind != 0x201) {
                uint32_t ne;
                t.kind = 1; t.tag = tag; t.sub = expr(at, ne, depth + 1); pos = ne;
                e->terms.push_back(std::move(t));
            } else if ((tag == 0x101 || tag == 0x102 || tag == 0x12b) && kind != 0x201) {
                uint32_t ne;
                t.kind = 1; t.tag = tag; t.sub = expr(pos, ne, depth + 1); pos = ne;
                e->terms.push_back(std::move(t));
            } else if (tag == 0x121 && kind == 0x201) {
                uint32_t ne;
                t.kind = 1; t.tag = tag; t.sub = expr(pos, ne, depth + 1); pos = ne;
                e->terms.push_back(std::move(t));
            } else if ((tag == 0x105 || tag == 0x109 || tag == 0x110 || tag == 0x112 || tag == 0x12d ||
                        tag == 0x12f) && kind != 0x201) {
                t.kind = 2; t.tag = tag; t.raw = dword(pos); t.stride = 4; pos += 4;
                uint32_t ne;
                t.idx.push_back(expr(pos, ne, depth + 1)); pos = ne;
                e->terms.push_back(std::move(t));
            } else if ((tag == 0x107 || tag == 0x10b || tag == 0x111 || tag == 0x113) && kind != 0x201) {
                t.kind = 2; t.tag = tag; t.raw = dword(pos); pos += 4;
                t.stride = word(pos); pos += 2;
                uint32_t ne;
                t.idx.push_back(expr(pos, ne, depth + 1)); pos = ne;
                if (tag == 0x111 || tag == 0x113) {
                    t.idx.push_back(expr(pos, ne, depth + 1)); pos = ne;
                }
                e->terms.push_back(std::move(t));
            } else if (tag >= 0x160 && tag <= 0x17e && (kind != 0x201 || tag <= 0x172)) {
                t.kind = 3; t.tag = tag;
                e->terms.push_back(std::move(t));
            } else if ((tag == 0x120 || tag == 0x122 || tag == 0x125 || tag == 0x127) && kind == 0x201) {
                t.kind = 0; t.tag = tag; t.raw = dword(pos); pos += 4;
                e->terms.push_back(std::move(t));
            } else if ((tag == 0x100 || tag == 0x103 || tag == 0x104 || tag == 0x106 || tag == 0x108 ||
                        tag == 0x10a || tag == 0x10e || tag == 0x10f || tag == 0x129 || tag == 0x12a ||
                        tag == 0x12c || tag == 0x12e) && kind != 0x201) {
                t.kind = 0; t.tag = tag; t.raw = dword(pos); pos += 4;
                e->terms.push_back(std::move(t));
            } else {
                fail("unsupported expr token " + fmt_hex(tag) + " at " + fmt_hex(at));
            }
        }
    }

    Ps2aInsn decode(uint32_t pc) const {
        Ps2aInsn ins;
        ins.pc = pc;
        uint16_t op = word(pc);
        ins.op = op;
        uint32_t pos = pc + 2;
        if (op >= 0x200 && op <= 0x202) {
            uint32_t ne;
            ins.kind = Ps2aInsn::Expr;
            ins.expr = expr(pc, ne, 0);
            ins.end = ne;
            return ins;
        }
        if (op == 0x400) {
            ins.kind = Ps2aInsn::Jump; ins.a = dword(pos); ins.end = pos + 4; return ins;
        }
        if (op == 0x401 || op == 0x402) {
            ins.kind = Ps2aInsn::CJump; ins.a = dword(pos); ins.end = pos + 4; return ins;
        }
        if (op == 0x403) {
            ins.kind = Ps2aInsn::CmpJump; ins.a = dword(pos); ins.b = dword(pos + 4); ins.end = pos + 8;
            return ins;
        }
        if (op == 0x407) {
            ins.kind = Ps2aInsn::LongJump; ins.a = dword(pos); ins.b = dword(pos + 4); ins.end = pos + 8;
            return ins;
        }
        if (op == 0x405 || op == 0x410) {
            ins.kind = Ps2aInsn::Label; ins.a = word(pos); ins.end = pos + 2; return ins;
        }
        if (op == 0x411 || op == 0x412 || op == 0x413) {
            ins.kind = Ps2aInsn::StackAdj; ins.a = word(pos); ins.end = pos + 2; return ins;
        }
        if (op == 0x414) {
            ins.kind = Ps2aInsn::SRet; ins.a = word(pos); ins.end = pos + 2; return ins;
        }
        if (op == 0x416 || op == 0x430) {
            ins.kind = Ps2aInsn::Simple; ins.end = pos; return ins;
        }
        if (op == 0x440 || op == 0x442) {
            ins.kind = Ps2aInsn::StackImm; ins.a = word(pos); ins.b = dword(pos + 2); ins.end = pos + 6;
            return ins;
        }
        if (op >= 0x2000 && op <= 0x27ff) {
            ins.kind = Ps2aInsn::System; ins.a = op & 0x7ff; ins.end = pos; return ins;
        }
        fail("unsupported instruction " + fmt_hex(op) + " at " + fmt_hex(pc));
    }
};

int action_of(uint16_t cmd) {
    switch (cmd) {
        case 0x19c: return 15;
        case 0x19e: return 16;
        case 0x1a0: return 0;
        case 0x1a2: return 1;
        case 0x1a4: return 7;
        case 0x1a6: return 8;
        case 0x1a8: return 6;
        case 0x1aa: return 9;
        case 0x1ac: return 10;
        case 0x1ae: return 11;
        case 0x1b0: return 12;
        case 0x1b2: return 13;
        case 0x1b4: return 14;
        case 0x1b6: return 2;
        case 0x1b8: return 3;
        case 0x1ba: return 4;
        case 0x1bc: return 5;
        case 0x344: return 22;
        case 0x346: return 23;
        case 0x34a: return 20;
        default: return -1;
    }
}

bool is_input_query(uint16_t cmd) {
    switch (cmd) {
        case 0x19c: case 0x19e: case 0x1a0: case 0x1a2: case 0x1a4: case 0x1a6: case 0x1a8:
        case 0x1aa: case 0x1ac: case 0x1ae: case 0x1b0: case 0x1b2: case 0x1b4: case 0x1b6:
        case 0x1b8: case 0x1ba: case 0x1bc: case 0x344: case 0x346: case 0x34a:
            return true;
        default: return false;
    }
}

bool is_input_consume(uint16_t cmd) {
    switch (cmd) {
        case 0x19d: case 0x19f: case 0x1a1: case 0x1a3: case 0x1a5: case 0x1a7: case 0x1a9:
        case 0x1ab: case 0x1ad: case 0x1af: case 0x1b1: case 0x1b3: case 0x1b5: case 0x1b7:
        case 0x1b9: case 0x1bb: case 0x1bd: case 0x345: case 0x347: case 0x34b:
            return true;
        default: return false;
    }
}

}  // namespace

// ---------------- Shift-JIS -> UTF-8 ----------------
std::string cp932_to_utf8(const std::string& in) {
#ifdef _WIN32
    if (in.empty()) return {};
    int wn = MultiByteToWideChar(932, 0, in.data(), (int)in.size(), nullptr, 0);
    if (wn <= 0) return in;
    std::wstring w((size_t)wn, L'\0');
    MultiByteToWideChar(932, 0, in.data(), (int)in.size(), &w[0], wn);
    int un = WideCharToMultiByte(CP_UTF8, 0, w.data(), wn, nullptr, 0, nullptr, nullptr);
    if (un <= 0) return in;
    std::string out((size_t)un, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), wn, &out[0], un, nullptr, nullptr);
    return out;
#elif defined(__APPLE__)
    if (in.empty()) return {};
    auto cf = [&](CFStringEncoding enc) -> std::string {
        CFStringRef str = CFStringCreateWithBytes(kCFAllocatorDefault, (const UInt8*)in.data(), (CFIndex)in.size(),
                                                  enc, false);
        if (!str) return {};
        CFIndex len = CFStringGetLength(str);
        CFIndex maxBytes = len * 4 + 1;
        std::string out((size_t)maxBytes, '\0');
        CFIndex used = 0;
        Boolean res = CFStringGetBytes(str, CFRangeMake(0, len), kCFStringEncodingUTF8, 0, false,
                                       (UInt8*)&out[0], maxBytes, &used);
        CFRelease(str);
        if (!res) return {};
        out.resize((size_t)used);
        return out;
    };
    std::string out = cf(kCFStringEncodingDOSJapanese);
    if (out.empty()) out = cf(kCFStringEncodingShiftJIS);
    return out.empty() ? in : out;
#else
    if (in.empty()) return {};
    iconv_t cd = iconv_open("UTF-8", "CP932");
    if (cd == (iconv_t)-1) cd = iconv_open("UTF-8", "SHIFT_JIS");
    if (cd == (iconv_t)-1) return in;
    std::string out(in.size() * 4 + 16, '\0');
    char* inbuf = const_cast<char*>(in.data());
    size_t inleft = in.size();
    char* outbuf = &out[0];
    size_t outleft = out.size();
    size_t r = iconv(cd, &inbuf, &inleft, &outbuf, &outleft);
    iconv_close(cd);
    if (r == (size_t)-1 || inleft != 0) return in;
    out.resize(out.size() - outleft);
    return out;
#endif
}

// GBK（CP936）→ UTF-8：天津罪汉化补丁 Pk/Scripts.pk 的中文文本段用 GBK 编码
std::string gbk_to_utf8(const std::string& in) {
#ifdef _WIN32
    if (in.empty()) return {};
    int wn = MultiByteToWideChar(936, 0, in.data(), (int)in.size(), nullptr, 0);
    if (wn <= 0) return in;
    std::wstring w((size_t)wn, L'\0');
    MultiByteToWideChar(936, 0, in.data(), (int)in.size(), &w[0], wn);
    int un = WideCharToMultiByte(CP_UTF8, 0, w.data(), wn, nullptr, 0, nullptr, nullptr);
    if (un <= 0) return in;
    std::string out((size_t)un, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), wn, &out[0], un, nullptr, nullptr);
    return out;
#elif defined(__APPLE__)
    if (in.empty()) return {};
    CFStringRef str = CFStringCreateWithBytes(kCFAllocatorDefault, (const UInt8*)in.data(), (CFIndex)in.size(),
                                              kCFStringEncodingGB_18030_2000, false);
    if (!str) return in;
    CFIndex len = CFStringGetLength(str);
    CFIndex maxBytes = len * 4 + 1;
    std::string out((size_t)maxBytes, '\0');
    CFIndex used = 0;
    Boolean res = CFStringGetBytes(str, CFRangeMake(0, len), kCFStringEncodingUTF8, 0, false,
                                   (UInt8*)&out[0], maxBytes, &used);
    CFRelease(str);
    if (!res) return in;
    out.resize((size_t)used);
    return out;
#else
    if (in.empty()) return {};
    iconv_t cd = iconv_open("UTF-8", "GBK");
    if (cd == (iconv_t)-1) cd = iconv_open("UTF-8", "GB18030");
    if (cd == (iconv_t)-1) return in;
    std::string out(in.size() * 4 + 16, '\0');
    char* inbuf = const_cast<char*>(in.data());
    size_t inleft = in.size();
    char* outbuf = &out[0];
    size_t outleft = out.size();
    size_t r = iconv(cd, &inbuf, &inleft, &outbuf, &outleft);
    iconv_close(cd);
    if (r == (size_t)-1 && inleft != 0) return in;
    out.resize(out.size() - outleft);
    return out;
#endif
}

// ---------------- Ps2aScript ----------------
bool Ps2aScript::parse(const uint8_t* raw, size_t len, std::string* err) {
    auto bad = [&](const char* m) {
        if (err) *err = m;
        return false;
    };
    if (len < 0x30) return bad("short PS2A header");
    if (memcmp(raw, "PS2A", 4) != 0 && memcmp(raw, "PSS0", 4) != 0) return bad("bad PS2A magic");
    is_pss0 = memcmp(raw, "PSS0", 4) == 0;
    uint32_t hdr = rd32(raw + 4);
    version_raw = rd32(raw + 8);
    key = rd32(raw + 0xc);
    label_count = rd32(raw + 0x10);
    code_size = rd32(raw + 0x14);
    data_size = rd32(raw + 0x18);
    text_size = rd32(raw + 0x1c);
    entry_pc = rd32(raw + 0x20);
    compressed_size = rd32(raw + 0x24);
    decoded_size = rd32(raw + 0x28);
    reserved = rd32(raw + 0x2c);
    (void)hdr;
    uint64_t p = 0x30;
    uint64_t total = p + (uint64_t)label_count * 4 + (uint64_t)code_size + (uint64_t)data_size + text_size;
    // 汉化脚本（如青鸟 Longinus.dat）里文本段声明长度可能比实际文件多 1~2 字节（末尾 NUL 填充省略），放宽少量容差
    if (total > len + 8) return bad("PS2A segments exceed file size");
    labels.resize(label_count);
    for (uint32_t i = 0; i < label_count; ++i) labels[i] = rd32(raw + p + (size_t)i * 4);
    p += (uint64_t)label_count * 4;
    code.assign(raw + p, raw + p + code_size); p += code_size;
    data.assign(raw + p, raw + p + data_size); p += data_size;
    {
        size_t avail = len > p ? (size_t)(len - p) : 0;
        size_t take = text_size < avail ? (size_t)text_size : avail;
        text.assign(raw + p, raw + p + take);
    }
    return true;
}

bool Ps2aScript::text_cstring(uint32_t off, std::string& out) const {
    if (off >= text.size()) return false;
    size_t e = off;
    while (e < text.size() && text[e] != 0) ++e;
    if (e >= text.size()) return false;
    out.assign((const char*)text.data() + off, e - off);
    return true;
}

bool Ps2aScript::data_cstring(uint32_t off, std::string& out) const {
    if (off >= data.size()) return false;
    size_t e = off;
    while (e < data.size() && data[e] != 0) ++e;
    if (e >= data.size()) return false;
    out.assign((const char*)data.data() + off, e - off);
    return true;
}

// ---------------- Ps2aImage ----------------
bool Ps2aImage::build(const std::string& n, std::shared_ptr<Ps2aScript> sc, std::string* err) {
    try {
        name = n;
        script = std::move(sc);
        data = script->data;
        insns.clear();
        pcs.clear();
        index.clear();
        targets.clear();
        Decoder dec{script->code};
        uint32_t pc = 0;
        while (pc < script->code.size()) {
            Ps2aInsn ins = dec.decode(pc);
            index[pc] = (uint32_t)insns.size();
            pcs.push_back(pc);
            pc = ins.end;
            insns.push_back(std::move(ins));
        }
        for (auto& ins : insns) {
            if (ins.kind == Ps2aInsn::Jump || ins.kind == Ps2aInsn::CJump) targets.insert(ins.a);
            else if (ins.kind == Ps2aInsn::CmpJump || ins.kind == Ps2aInsn::LongJump) targets.insert(ins.b);
        }
        for (uint32_t l : script->labels) targets.insert(l);
        return true;
    } catch (const std::exception& e) {
        if (err) *err = e.what();
        return false;
    }
}

// ---------------- Ps2aVm ----------------
Ps2aVm::Ps2aVm(std::shared_ptr<Ps2aScript> entry_script) {
    auto im = std::make_shared<Ps2aImage>();
    std::string e;
    im->build("entry.ps3", std::move(entry_script), &e);
    im->text_mode = 0;
    images[0] = im;
    slot = 0;
    pc = images[0]->script->entry_pc;
    strings.assign(128, std::string());
    repeat_count = 0;
    gesture_reset();
}

int Ps2aVm::current_text_mode() const {
    if (slot < 0 || slot >= 4) return 0;
    return images[slot] ? (int)images[slot]->text_mode : 0;
}

void Ps2aVm::offer_frame_for_capture(const uint8_t* rgba, int w, int h) {
    if (!capture_requested || capture_valid || !rgba || w <= 0 || h <= 0) return;
    size_t n = (size_t)w * (size_t)h;
    capture_image.width = w;
    capture_image.height = h;
    capture_image.has_alpha = false;
    capture_image.bgra.resize(n * 4);
    for (size_t i = 0; i < n; ++i) {
        capture_image.bgra[i * 4 + 0] = rgba[i * 4 + 2];
        capture_image.bgra[i * 4 + 1] = rgba[i * 4 + 1];
        capture_image.bgra[i * 4 + 2] = rgba[i * 4 + 0];
        capture_image.bgra[i * 4 + 3] = 255;
    }
    capture_valid = true;
    capture_requested = false;
    if (std::getenv("VG_TRACE_FLAGS"))
        std::fprintf(stderr, "[cap taken] frame=%d sys=%llu fade(ex=%d fin=%d op=%d) strip=%d movie=%d\n", g_vg_frame,
                     (unsigned long long)sys_calls, (int)fade.exists, (int)fade.finished, fade.opacity,
                     (int)strip.exists, (int)full_movie.active);
}

// ---- 状态访问 ----
int32_t Ps2aVm::get_int(uint32_t i) const { return i < integers.size() ? integers[i] : 0; }
void Ps2aVm::set_int(uint32_t i, int32_t v) {
    if (i >= integers.size()) {
        if (i > (1u << 20)) fail("integer index out of range " + fmt_hex(i));
        integers.resize(i + 1, 0);
    }
    if (i == 0x6e && std::getenv("VG_TRACE_INT6E"))
        std::fprintf(stderr, "[int6e] %d -> %d sys=%llu slot=%d pc=%#x\n", (int)integers[i], (int)v,
                     (unsigned long long)sys_calls, slot, pc);
    integers[i] = v;
}
bool Ps2aVm::get_bit(uint32_t i) const { return i < bits.size() ? bits[i] != 0 : false; }
void Ps2aVm::set_bit(uint32_t i, bool v) {
    if (i >= bits.size()) {
        if (i > (1u << 20)) fail("bit index out of range " + fmt_hex(i));
        bits.resize(i + 1, 0);
    }
    bits[i] = v ? 1 : 0;
}
float Ps2aVm::get_float(uint32_t i) const { return i < floats.size() ? floats[i] : 0.0f; }
void Ps2aVm::set_float(uint32_t i, float v) {
    if (i >= floats.size()) {
        if (i > (1u << 20)) fail("float index out of range " + fmt_hex(i));
        floats.resize(i + 1, 0.0f);
    }
    floats[i] = v;
}

// ---- 栈 ----
uint32_t Ps2aVm::push_u32(uint32_t v) {
    uint8_t b[4];
    wr32(b, v);
    stack.insert(stack.end(), b, b + 4);
    return v;
}

void Ps2aVm::reserve(uint32_t raw, int count) {
    if (count < 0) fail("negative reserve");
    uint8_t b[4];
    wr32(b, raw);
    if (count <= 4) {
        stack.insert(stack.end(), b, b + count);
    } else {
        stack.insert(stack.end(), b, b + 4);
        stack.insert(stack.end(), (size_t)(count - 4), 0);
    }
}

uint32_t Ps2aVm::peek_u32(int dist) {
    if ((int)stack.size() < dist) fail("stack underflow (peek)");
    return rd32(stack.data() + stack.size() - (size_t)dist);
}

uint32_t Ps2aVm::read_at(int64_t off) {
    if (off < 0 || (uint64_t)off + 4 > stack.size())
        fail("stack read outside live bytes at " + std::to_string((long long)off));
    return rd32(stack.data() + (size_t)off);
}

void Ps2aVm::write_at(int64_t off, uint32_t v) {
    if (off < 0 || (uint64_t)off + 4 > stack.size())
        fail("stack write outside live bytes at " + std::to_string((long long)off));
    wr32(stack.data() + (size_t)off, v);
}

void Ps2aVm::discard(int n) {
    if (n < 0 || (size_t)n > stack.size()) fail("stack discard underflow");
    stack.resize(stack.size() - (size_t)n);
}

int64_t Ps2aVm::frame_base() const { return frames.empty() ? 0 : frames.back(); }

int64_t Ps2aVm::frame_off(uint16_t tag, uint32_t raw) const {
    int64_t base = frame_base();
    bool below = (tag == 0x103 || tag == 0x129);
    int64_t r = s32(raw);
    return below ? base - r : base + r;
}

int64_t Ps2aVm::frame_word(uint32_t distance) { return read_at(frame_off(0x103, distance)); }

std::string Ps2aVm::resolve_strref(uint32_t raw) {
    for (int depth = 0; depth < 16; ++depth) {
        uint32_t off = raw & 0x3fffffff;
        uint32_t sel = raw >> 30;
        if (sel == 0) {
            std::string s;
            if (!images[slot]->script->text_cstring(off, s))
                fail("bad text string offset " + fmt_hex(off));
            return s;
        }
        if (sel == 1) {
            std::string s;
            if (!images[slot]->script->data_cstring(off, s))
                fail("bad data string offset " + fmt_hex(off));
            return s;
        }
        if (sel == 2) return off < strings.size() ? strings[off] : std::string();
        raw = (uint32_t)frame_word(off);
    }
    fail("string reference recursion");
}

int32_t Ps2aVm::data_word(int64_t off) {
    auto& d = images[slot]->data;
    if (off < 0 || (uint64_t)off + 4 > d.size())
        fail("data word outside segment at " + std::to_string((long long)off));
    return rd32(d.data() + (size_t)off);
}

void Ps2aVm::set_data_word(int64_t off, int32_t v) {
    auto& d = images[slot]->data;
    if (off < 0 || (uint64_t)off + 4 > d.size())
        fail("data word outside segment at " + std::to_string((long long)off));
    wr32(d.data() + (size_t)off, (uint32_t)v);
}

// ---- 整数表达式 ----
int32_t Ps2aVm::read_cell(const Cell& c) {
    switch (c.kind) {
        case Cell::Val: case Cell::Lit: return c.val;
        case Cell::Frame: return s32(read_at(c.off));
        case Cell::Data: return data_word(c.off);
        case Cell::IntVar: return get_int(c.idx);
        case Cell::BitVar: return get_bit(c.idx) ? 1 : 0;
    }
    fail("bad cell");
}

void Ps2aVm::write_cell(const Cell& c, int32_t v) {
    switch (c.kind) {
        case Cell::Data: set_data_word(c.off, v); break;
        case Cell::Frame: write_at(c.off, (uint32_t)v); break;
        case Cell::IntVar: set_int(c.idx, v); break;
        case Cell::BitVar: set_bit(c.idx, v != 0); break;
        case Cell::Lit: case Cell::Val: break;
    }
}

int32_t Ps2aVm::finish_int(int32_t value) {
    set_int(4096, value);
    result = (uint32_t)value;
    condition = (value != 0);
    return value;
}

int32_t Ps2aVm::eval_int(const Ps2aExpr& e, int depth) {
    if (depth >= 64) fail("eval depth");
    if (e.kind != 0x200) fail("not an int expr");
    std::vector<Cell> cells;
    cells.reserve(16);
    auto& sc = *images[slot]->script;
    for (const auto& t : e.terms) {
        if (t.kind == 0) {
            Cell c;
            switch (t.tag) {
                case 0x100: c.kind = Cell::Lit; c.val = s32(t.raw); break;
                case 0x10e:
                    if (t.raw >= sc.labels.size()) fail("label operand oob");
                    c.kind = Cell::Val; c.val = (int32_t)sc.labels[t.raw];
                    break;
                case 0x10f:
                    c.kind = Cell::Val;
                    if (t.raw <= 6) c.val = s32(sys_int[t.raw]);
                    else if (t.raw <= 10) c.val = trunc_i32(bits_f32(sys_float[t.raw - 7]));
                    else c.val = 0;
                    break;
                case 0x103: case 0x108: case 0x10a: case 0x129: case 0x12c:
                    c.kind = Cell::Frame; c.off = frame_off(t.tag, t.raw);
                    break;
                case 0x104: case 0x106:
                    c.kind = Cell::Data; c.off = s32(t.raw);
                    break;
                default: fail("int scalar tag " + fmt_hex(t.tag) + " unsupported");
            }
            cells.push_back(c);
        } else if (t.kind == 2) {
            bool two_d = (t.tag == 0x111 || t.tag == 0x113);
            uint32_t raw;
            if (!two_d && t.idx.size() == 1) {
                int32_t i0 = eval_int(*t.idx[0], depth + 1);
                raw = t.raw + (uint32_t)i0 * (uint32_t)t.stride;
            } else if (two_d && t.idx.size() == 2) {
                int32_t i0 = eval_int(*t.idx[0], depth + 1);
                int32_t i1 = eval_int(*t.idx[1], depth + 1);
                raw = t.raw + (uint32_t)i0 * (uint32_t)t.stride + (uint32_t)i1 * 4u;
            } else {
                fail("bad indexed arity");
            }
            Cell c;
            if (t.tag == 0x105 || t.tag == 0x110 || t.tag == 0x107 || t.tag == 0x111) {
                c.kind = Cell::Data; c.off = s32(raw);
            } else if (t.tag == 0x109) {
                c.kind = Cell::Frame; c.off = frame_off(0x108, raw);
            } else if (t.tag == 0x112) {
                c.kind = Cell::Frame; c.off = frame_off(0x10a, raw);
            } else {
                c.kind = Cell::Frame; c.off = frame_off(0x10b, raw);
            }
            cells.push_back(c);
        } else if (t.kind == 1) {
            int32_t v = eval_int(*t.sub, depth + 1);
            Cell c;
            if (t.tag == 0x200) { c.kind = Cell::Val; c.val = v; }
            else if (t.tag == 0x101) { c.kind = Cell::IntVar; c.idx = (uint32_t)v; }
            else if (t.tag == 0x102) { c.kind = Cell::BitVar; c.idx = (uint32_t)v; }
            else fail("nested tag " + fmt_hex(t.tag) + " unsupported in int expr");
            cells.push_back(c);
        } else {
            uint16_t op = t.tag;
            if (op == 0x173 || op == 0x174) {
                if (cells.empty()) fail("int expr stack underflow");
                Cell c = cells.back();
                int32_t old = read_cell(c);
                int32_t v = (int32_t)((uint32_t)old + (op == 0x173 ? 1u : (uint32_t)-1));
                write_cell(c, v);
                cells.back() = Cell{};
                cells.back().kind = Cell::Val;
                cells.back().val = v;
            } else if (op == 0x170) {
                if (cells.size() < 2) fail("int expr stack underflow");
                Cell rc = cells.back(); cells.pop_back();
                Cell lc = cells.back();
                int32_t v = read_cell(rc);
                write_cell(lc, v);
                cells.back() = Cell{};
                cells.back().kind = Cell::Val;
                cells.back().val = v;
            } else {
                if (cells.size() < 2) fail("int expr stack underflow");
                Cell rc = cells.back(); cells.pop_back();
                Cell lc = cells.back();
                int32_t l = read_cell(lc);
                int32_t r = read_cell(rc);
                uint16_t bop = compound_op(op);
                int32_t v = binary_int(bop, l, r);
                if (is_compound(op)) write_cell(lc, v);
                cells.back() = Cell{};
                cells.back().kind = Cell::Val;
                cells.back().val = v;
            }
        }
    }
    if (cells.size() != 1) fail("int expr produced wrong value count at " + fmt_hex(e.pc));
    return finish_int(read_cell(cells[0]));
}

// ---- 字符串表达式 ----
void Ps2aVm::append_operand(std::string& buf, const StrEntry& ent) {
    if (ent.tag == 0) return;
    std::string b;
    auto& sc = *images[slot]->script;
    switch (ent.tag) {
        case 0x120:
            if (!sc.text_cstring(ent.val, b)) fail("bad text string offset " + fmt_hex(ent.val));
            break;
        case 0x125:
            if (!sc.data_cstring(ent.val, b)) fail("bad data string offset " + fmt_hex(ent.val));
            break;
        case 0x121: {
            uint32_t idx = ent.val & 0x3fffffff;
            if (idx >= strings.size()) return;
            b = strings[idx];
            break;
        }
        case 0x122:
            b = resolve_strref((uint32_t)frame_word(ent.val));
            break;
        default: fail("string operand tag " + fmt_hex(ent.tag) + " unsupported");
    }
    if (buf.size() + b.size() > 1023) fail("string accumulator overflow");
    buf += b;
}

std::string Ps2aVm::eval_string(const Ps2aExpr& e) {
    std::vector<StrEntry> entries;
    std::string buf;
    auto& sc = *images[slot]->script;
    for (const auto& t : e.terms) {
        if (t.kind == 1 && t.tag == 0x121) {
            int32_t idx = eval_int(*t.sub, 0);
            entries.push_back({0x121, (uint32_t)idx | 0x80000000u, t.sub->pc});
        } else if (t.kind == 0) {
            entries.push_back({t.tag, t.raw, e.pc});
        } else if (t.kind == 3 && t.tag >= 0x160 && t.tag <= 0x172) {
            if (entries.size() < 2) fail("string expr underflow");
            StrEntry top = entries.back(); entries.pop_back();
            StrEntry second = entries.back();
            if (t.tag == 0x170) {
                append_operand(buf, top);
                if (second.tag == 0x121) {
                    uint32_t idx = second.val & 0x3fffffff;
                    if (idx < strings.size()) strings[idx] = buf;
                } else {
                    fail("string assign target tag " + fmt_hex(second.tag) + " unsupported");
                }
            } else {
                append_operand(buf, second);
                append_operand(buf, top);
            }
            entries.back() = {0, 0, e.pc};
        } else {
            fail("string expr term unsupported");
        }
    }
    if (entries.empty()) fail("empty string expr");
    uint16_t tag = entries[0].tag;
    uint32_t val = entries[0].val;
    bool has_res = false;
    uint32_t res = 0;
    switch (tag) {
        case 0x120: {
            std::string tmp;
            if (!sc.text_cstring(val, tmp)) fail("bad text string offset " + fmt_hex(val));
            res = val; has_res = true;
            break;
        }
        case 0x121: res = val; has_res = true; break;
        case 0x122: res = (uint32_t)frame_word(val); has_res = true; break;
        case 0x125: res = val | 0x40000000u; has_res = true; break;
        case 0x127: res = val | 0xc0000000u; has_res = true; break;
        default: break;
    }
    if (has_res) result = res;
    string_buffer = buf;
    return string_buffer;
}

// ---- 浮点表达式 ----
float Ps2aVm::read_fcell(const FCell& c) {
    switch (c.kind) {
        case FCell::Val: return c.val;
        case FCell::IntVar: return (float)get_int(c.idx);
        case FCell::BitVar: return get_bit(c.idx) ? 1.0f : 0.0f;
        case FCell::FloatVar: return get_float(c.idx);
        case FCell::FInt: return (float)s32(read_at(c.off));
        case FCell::FFloat: return bits_f32(read_at(c.off));
        case FCell::Sys:
            if (c.idx <= 6) return (float)s32(sys_int[c.idx]);
            if (c.idx <= 10) return bits_f32(sys_float[c.idx - 7]);
            return 0.0f;
    }
    fail("bad fcell");
}

void Ps2aVm::write_fcell(const FCell& c, float v) {
    switch (c.kind) {
        case FCell::IntVar: set_int(c.idx, trunc_i32(v)); break;
        case FCell::BitVar: set_bit(c.idx, trunc_i32(v) != 0); break;
        case FCell::FloatVar: set_float(c.idx, v); break;
        case FCell::FInt: write_at(c.off, (uint32_t)trunc_i32(v)); break;
        case FCell::FFloat: write_at(c.off, f32_bits(v)); break;
        case FCell::Sys:
            if (c.idx <= 6) sys_int[c.idx] = (uint32_t)trunc_i32(v);
            else if (c.idx <= 10) sys_float[c.idx - 7] = f32_bits(v);
            break;
        default: fail("cannot assign fcell");
    }
}

float Ps2aVm::eval_float(const Ps2aExpr& e) {
    if (e.kind != 0x202) fail("not float expr");
    std::vector<FCell> cells;
    cells.reserve(16);
    for (const auto& t : e.terms) {
        if (t.kind == 0) {
            FCell c;
            switch (t.tag) {
                case 0x100: c.kind = FCell::Val; c.val = (float)s32(t.raw); break;
                case 0x12a: c.kind = FCell::Val; c.val = bits_f32(t.raw); break;
                case 0x10f: c.kind = FCell::Sys; c.idx = t.raw; break;
                case 0x103: case 0x108: c.kind = FCell::FInt; c.off = frame_off(t.tag, t.raw); break;
                case 0x129: case 0x12c: c.kind = FCell::FFloat; c.off = frame_off(t.tag, t.raw); break;
                default: fail("float scalar tag " + fmt_hex(t.tag) + " unsupported");
            }
            cells.push_back(c);
        } else if (t.kind == 1 && (t.tag == 0x200 || t.tag == 0x101 || t.tag == 0x102 || t.tag == 0x12b)) {
            int32_t v = eval_int(*t.sub, 1);
            FCell c;
            if (t.tag == 0x200) { c.kind = FCell::Val; c.val = (float)v; }
            else if (t.tag == 0x101) { c.kind = FCell::IntVar; c.idx = (uint32_t)v; }
            else if (t.tag == 0x102) { c.kind = FCell::BitVar; c.idx = (uint32_t)v; }
            else { c.kind = FCell::FloatVar; c.idx = (uint32_t)v; }
            cells.push_back(c);
        } else if (t.kind == 3) {
            uint16_t op = t.tag;
            if (op == 0x173 || op == 0x174) {
                if (cells.empty()) fail("float expr stack underflow");
                FCell c = cells.back();
                float old = read_fcell(c);
                float v = old + (op == 0x173 ? 1.0f : -1.0f);
                write_fcell(c, v);
                cells.back() = FCell{};
                cells.back().kind = FCell::Val;
                cells.back().val = v;
            } else if (op == 0x170) {
                if (cells.size() < 2) fail("float expr stack underflow");
                FCell rc = cells.back(); cells.pop_back();
                FCell lc = cells.back();
                float v = read_fcell(rc);
                write_fcell(lc, v);
                cells.back() = FCell{};
                cells.back().kind = FCell::Val;
                cells.back().val = v;
            } else {
                if (cells.size() < 2) fail("float expr stack underflow");
                FCell rc = cells.back(); cells.pop_back();
                FCell lc = cells.back();
                float v;
                if (is_compound(op)) {
                    float r = read_fcell(rc), l = read_fcell(lc);
                    v = binary_float(compound_op(op), l, r);
                    write_fcell(lc, v);
                } else {
                    float l = read_fcell(lc), r = read_fcell(rc);
                    v = binary_float(op, l, r);
                }
                cells.back() = FCell{};
                cells.back().kind = FCell::Val;
                cells.back().val = v;
            }
        } else {
            fail("float term unsupported");
        }
    }
    if (cells.size() != 1) fail("float expr produced wrong value count");
    float v = read_fcell(cells[0]);
    result = f32_bits(v);
    condition = (v != 0.0f);
    return v;
}

// ---- 输入 ----
void Ps2aVm::press(int action, bool down) {
    if (down) { input_pressed_set.insert(action); input_held_set.insert(action); }
    else { input_held_set.erase(action); input_released_set.insert(action); }
    // 同步原始鼠标按键状态（手势识别用）：左键/右键/滚轮上/滚轮下
    int m = -1;
    if (action == 0) m = 0;
    else if (action == 1 || action == 6) m = 1;
    else if (action == 10 || action == 16 || action == 23) m = 2;
    else if (action == 17 || action == 24 || action == 20) m = 3;
    if (m >= 0) {
        if (down) { mouse_pressed[m] = true; mouse_held[m] = true; }
        else { mouse_held[m] = false; mouse_released[m] = true; }
    }
}
bool Ps2aVm::input_released(int action) const { return input_released_set.count(action) != 0; }
bool Ps2aVm::input_pressed(int action) const { return input_pressed_set.count(action) != 0; }
bool Ps2aVm::input_held(int action) const { return input_held_set.count(action) != 0; }
void Ps2aVm::press_function_key(int key) {
    if (!function_keys_enabled) return;
    if (key >= 1 && key <= 12) function_key = (uint32_t)key;
}

// ---- 计时/随机/回调 ----
void Ps2aVm::advance_clock(uint32_t ms) {
    now_ms += ms;
    cvns_advance(cvns, ms);
    for (auto& t : texts)
        for (auto& g : t.glyphs) g.advance(ms);
    for (auto& t : timers) t += ms;
    for (auto& c : cameras) c.advance_move(ms);
    advance_effects(ms);
    advance_world_motions(ms);
    advance_image_changes(ms);
    advance_animations(ms);
    advance_movies(ms);
    advance_masks(ms);
    advance_strip(ms);
    advance_sequence(ms);
    if (system_save_dirty) {
        system_save_dirty = false;
        write_system_save();
    }
    if (fade.exists && !fade.finished) {
        fade.elapsed += ms;
        if (fade.duration == 0 || fade.elapsed >= fade.duration) {
            fade.finished = true;
            fade.opacity = fade.direction == 0 ? 255 : 0;
            if (fade.direction == 1) fade.exists = false;
        } else {
            uint32_t v = (uint32_t)((255ull * fade.elapsed) / fade.duration);
            v = fade.direction == 0 ? v : 255 - v;
            fade.opacity = (int)std::min<uint32_t>(v, 255);
        }
    }
}

// ---- 脚本切换 ----
uint16_t Ps2aVm::runtime_command(uint16_t source) const {
    const Ps2aImage* active = img();
    return active && active->script && active->script->is_pss0
        ? cvns_runtime_command(source) : source;
}

void Ps2aVm::enter_common(uint32_t slot_arg, const std::string& name, int argument_bytes) {
    if (slot_arg >= 3) fail("common slot out of range");
    uint32_t target = slot_arg + 1;
    if ((uint32_t)slot == target || std::find(cross_calls.begin(), cross_calls.end(), (int)target) != cross_calls.end())
        fail("cannot replace active common script");
    if (!load_script_cb) fail("no script loader");
    std::vector<uint8_t> raw;
    if (!load_script_cb(name, raw)) fail("script not found: " + name);
    auto sc = std::make_shared<Ps2aScript>();
    std::string e;
    if (!sc->parse(raw.data(), raw.size(), &e)) fail("parse " + name + ": " + e);
    auto im = std::make_shared<Ps2aImage>();
    if (!im->build(name, sc, &e)) fail("decode " + name + ": " + e);
    im->text_mode = load_text_mode;
    if (argument_bytes != 4 && argument_bytes != 8)
        fail("invalid common-script argument size");
    discard(argument_bytes);
    push_u32(repeat_count);
    push_u32(pc + 2);
    push_u32((uint32_t)slot);
    images[target] = im;
    cross_calls.push_back(slot);
    slot = (int)target;
    pc = sc->entry_pc;
    repeat_count = 0;
}

void Ps2aVm::replace_main(const std::string& name_in) {
    std::string name = name_in;
    if (script_redirect_cb) name = script_redirect_cb(name);
    if (!load_script_cb) fail("no script loader");
    std::vector<uint8_t> raw;
    if (!load_script_cb(name, raw)) fail("script not found: " + name);
    auto sc = std::make_shared<Ps2aScript>();
    std::string e;
    if (!sc->parse(raw.data(), raw.size(), &e)) fail("parse " + name + ": " + e);
    auto im = std::make_shared<Ps2aImage>();
    if (!im->build(name, sc, &e)) fail("decode " + name + ": " + e);
    im->text_mode = load_text_mode;
    if (std::getenv("VG_TRACE_VM"))
        std::fprintf(stderr, "[VM replace_main] req=%s -> name=%s bytes=%zu entry=%#x code=%#x labels=%u\n",
                     name_in.c_str(), name.c_str(), raw.size(), sc->entry_pc, sc->code_size, sc->label_count);
    images[0] = im;
    slot = 0;
    pc = sc->entry_pc;
    repeat_count = 0;
    stack.clear();
    frames.clear();
    cross_calls.clear();
    // 0x2080：替换 main 时只停用 slot 0 注册的回调（cmvs-rs ScriptControl::main_replaced）
    for (auto& kv : callbacks) {
        if (kv.second.slot == 0) {
            kv.second.enabled = false;
            kv.second.target = 0xffffffffu;
        }
    }
}

// 自动回调：每次运行入口（首次运行 / yield 后）按 cmvs-rs 规则找出到期回调，
// 依次压入返回帧，先执行最后一个，返回时逐个执行前面的，最后回到原上下文。
//  - 暂停（0x8c）时不派发
//  - 未开启自动回调（0x89）时只派发 slot 28
//  - 开启时：3..6、28 总是派发；10..17 在对应窗口可见时派发
bool Ps2aVm::dispatch_due_callbacks(bool* dispatched) {
    if (dispatched) *dispatched = false;
    if (callbacks_suspended) return true;
    std::vector<std::pair<int, uint32_t>> due;
    auto add = [&](uint32_t idx) {
        auto it = callbacks.find(idx);
        if (it != callbacks.end() && it->second.enabled) due.emplace_back(it->second.slot, it->second.target);
    };
    if (!callbacks_enabled) {
        add(28);
    } else {
        for (uint32_t idx = 0; idx < 32; ++idx) {
            if ((idx >= 3 && idx <= 6) || idx == 28) add(idx);
            else if (idx >= 10 && idx <= 17) {
                int w = (int)idx - 10;
                if (w < 8 && windows[w].exists && windows[w].visible) add(idx);
            }
        }
    }
    if (due.empty()) return true;
    if (dispatched) *dispatched = true;
    for (const auto& d : due) {
        if (d.first < 0 || d.first >= 4) {
            error = "callback script slot out of range";
            return false;
        }
        Ps2aImage* im = images[d.first].get();
        if (!im || !im->index.count(d.second)) {
            error = "callback target is not an instruction boundary";
            return false;
        }
    }
    try {
        // 当前上下文返回帧：(repeat, pc, slot)
        push_u32(repeat_count);
        push_u32(pc);
        push_u32((uint32_t)slot);
        cross_calls.push_back(slot);
        // 前 n-1 个回调的返回帧：返回时从 due[n-2] 依次执行到 due[0]
        for (size_t i = 0; i + 1 < due.size(); ++i) {
            push_u32(0);
            push_u32(due[i].second);
            push_u32((uint32_t)due[i].first);
            cross_calls.push_back(due[i].first);
        }
        slot = due.back().first;
        pc = due.back().second;
        repeat_count = 0;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
    return true;
}

void Ps2aVm::reset_runtime() {
    // SYSTEM 0003（cmvs-rs Runtime::finish_reset）：停音频、清空场景/消息/按钮/回调/变量，然后重新加载 start.ps3
    { AudioEvent e; e.cmd = 0xa1; audio_events.push_back(e); }
    { AudioEvent e; e.cmd = 0xb5; audio_events.push_back(e); }
    { AudioEvent e; e.cmd = 0xa9; audio_events.push_back(e); }
    objects.clear();
    for (auto& t : texts) t = TextObject{};
    for (auto& w : windows) w = MessageWindow{};
    for (auto& g : button_groups) g = ButtonGroup{};
    for (auto& c : cameras) c = Camera{};
    for (int i = 0; i < 7; ++i) view_words[i] = 0;
    view_words[1] = 0x3f800000u;
    view_words[6] = 0x42340000u;
    for (int i = 0; i < 4; ++i) {
        falling_effects[i] = FallingEffect{};
        fragment_effects[i] = FragmentEffect{};
    }
    callbacks.clear();
    callbacks_enabled = false;
    callbacks_suspended = false;
    for (auto& v : timers) v = 0;
    integers.clear();
    bits.clear();
    floats.clear();
    strings.assign(128, std::string());  // 与构造时一致：0x94 bootstrap 只写入已存在的槽位
    for (auto& v : sys_int) v = 0;
    for (auto& v : sys_float) v = 0;
    result = 0;
    condition = false;
    string_buffer.clear();
    clear_color = 0;
    fade = FadeState{};
    fade_wait = false;
    cvns_wait_slot = -1;
    cvns_wait_cmd = 0;
    cvns_wait_resume_cmd = 0;
    effects_enabled = true;
    // 注意：字体/音量/文本/自动播放/ducking 等设置属于用户偏好，reset 时保留（对应 cmvs-rs reset 保留 settings/fonts）
    pointer_moved = false;
    popup_enabled = false;
    second_group_enabled = false;
    function_keys_enabled = false;
    function_key = 0;
    fullscreen = false;
    render_mode = 0;
    confirm_dialog[0] = confirm_dialog[1] = false;
    input_released_set.clear();
    input_pressed_set.clear();
    input_held_set.clear();
    waiting = false;
    wait_auto_done = false;
    wait_elapsed = 0;
    wait_voice = -1;
    wait_win = -1;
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
    change_wait = -1;
    change_wait_slot = -1;
    change_wait_pc = 0;
    change_wait_skip = false;
    change_skip_result = false;
    text_log.clear();
    resume_run = false;
    snapshot_loaded = false;
    captured_snapshot.clear();
    for (auto& m : scene_movies) m = SceneMovie{};
    full_movie = FullMovie{};
    movie_clock_ms = 0;
    for (auto& m : masks) m = MaskTransition{};
    mask_wait = -1;
    mask_wait_skip = false;
    mask_skip_result = false;
    fade_skip_result = false;
    strip = StripWipe{};
    strip_wait = false;
    strip_wait_skip = false;
    strip_skip_result = false;
    seq_clock = 0;
    seq_active = seq_count = seq_index = seq_start = seq_waited = 0;
    replace_main("start.ps3");  // 重新走 start.ps3 启动流程（加载 intproc/intcode 并注册回调 → main/logo/menu）
}

void Ps2aVm::script_return() {
    uint32_t ret_slot = peek_u32(4);
    uint32_t nxt = peek_u32(8);
    uint32_t repeat = peek_u32(12);
    if (ret_slot > 3 || cross_calls.empty() || cross_calls.back() != (int)ret_slot)
        fail("invalid cross-script return");
    discard(12);
    slot = (int)ret_slot;
    repeat_count = repeat;
    cross_calls.pop_back();
    pc = nxt;
}

// ---- 步进 ----
int Ps2aVm::step() {
    // 运行入口（首次运行 / 每次 yield 后）：先更新手势识别（先于 VM 回调消费输入边沿），再派发到期自动回调
    bool cb_dispatched = false;
    if (resume_run) {
        gesture_frame(now_ms);
        resume_run = false;
        if (!dispatch_due_callbacks(&cb_dispatched)) return -1;
    }
    // 逐字显示等待（0x152）：字形尚未显示完时每帧推进时钟并让出；点击/快进可立即完成（在命令处理里收尾）
    if (text_out_wait && slot == text_out_slot && pc == text_out_pc) {
        bool glyph_active = false;
        for (int i = 0; i < 12 && !glyph_active; ++i)
            for (const auto& g : texts[i].glyphs)
                if (g.active) { glyph_active = true; break; }
        bool click = input_released_set.count(0) || input_released_set.count(20);
        if (click && message_skip) { message_skip = false; if (std::getenv("VG_TRACE_FLAGS")) std::fprintf(stderr, "[skip off] text_out_wait click\n"); }
        bool skip = message_skip || input_held(7) || input_held(8);
        if (glyph_active && !click && !skip) {
            advance_clock(16);
            resume_run = true;
            return 1;
        }
    }
    // 对白等待（0x153）：主脚本停在等待指令处时让出帧边界（自动回调照常执行）；
    // 点击/快进/自动送り完成时落到下面重新执行 0x153 收尾
    if (waiting && slot == wait_slot && pc == wait_pc) {
        bool click = input_released_set.count(0) || input_released_set.count(20);
        if (click && message_skip) { message_skip = false; if (std::getenv("VG_TRACE_FLAGS")) std::fprintf(stderr, "[skip off] wait153-loop click\n"); }
        bool skip = input_held(7) || ((message_skip || input_held(8)) && read_skip);
        bool auto_done = false;
        if (!click && !skip && auto_advance) {
            wait_elapsed += 16;
            MessageWindow* win = (wait_win >= 0 && wait_win < 8) ? &windows[wait_win] : nullptr;
            if (wait_voice >= 0 && auto_voice_sync) {
                bool playing = voice_playing_cb && voice_playing_cb(wait_voice % 4);
                if (playing) {
                    wait_elapsed = 0;
                } else {
                    auto_done = wait_elapsed >= auto_voice_wait * 100u + 250u;
                }
            } else {
                auto_done = wait_elapsed >= text_delay_ms(message_glyph_count(win));
            }
        }
        if (!click && !skip && !auto_done) {
            advance_clock(16);
            resume_run = true;
            return 1;
        }
        if (auto_done) wait_auto_done = true;
    }
    // 定时图像替换等待（0x2c7）：过渡未结束时每帧推进时钟并让出；skippable 时点击/快进可跳过
    if (change_wait >= 0 && slot == change_wait_slot && pc == change_wait_pc) {
        if (!image_change_active(change_wait)) {
            change_wait = -1;
        } else {
            bool click = input_released_set.count(0) || input_released_set.count(20);
            bool skip = !effects_enabled || message_skip || input_held(7) || input_held(8);
            if (change_wait_skip && (skip || click)) {
                if (click) {
                    input_released_set.erase(0);
                    input_released_set.erase(20);
                }
                cancel_image_change(change_wait);
                change_wait = -1;
                change_skip_result = true;
                if (std::getenv("VG_TRACE_FLAGS")) std::fprintf(stderr, "[0x2c7 skip] pc=%#x\n", pc);
            } else {
                advance_clock(16);
                resume_run = true;
                return 1;
            }
        }
    }
    // 无点击定时等待（0x158）：每帧累计 16ms，到时长（或语音播完 + 0x2f8*100+250）后重新执行 0x158 收尾
    if (timed_wait && slot == timed_slot && pc == timed_pc) {
        timed_elapsed += 16;
        bool done;
        if (timed_voice >= 0 && auto_voice_sync) {
            bool playing = voice_playing_cb && voice_playing_cb(timed_voice % 4);
            if (playing) {
                timed_elapsed = 0;
                done = false;
            } else {
                done = timed_elapsed >= auto_voice_wait * 100u + 250u;
            }
        } else {
            MessageWindow* tw = (timed_win >= 0 && timed_win < 8) ? &windows[timed_win] : nullptr;
            done = timed_elapsed >= text_delay_ms(message_glyph_count(tw));
        }
        if (!done) {
            advance_clock(16);
            resume_run = true;
            return 1;
        }
        timed_done = true;
    }
    // CVNS 场景/消息等待（0x592 渐变、0x512/0x610 逐字显示、0x520/0x611 等待点击）：未完成时每帧推进时钟并让出
    static const bool cvns_wait_dbg = std::getenv("VG_TRACE_CVNS") != nullptr;
    if (cvns_wait_dbg && cvns_wait_slot >= 0) {
        static int dbgn = 0;
        if (dbgn++ < 20 || dbgn % 200 == 0)
            std::fprintf(stderr, "[cvns wait] slot=%d(pc=%#x) wait_slot=%d wait_pc=%#x cmd=%#x win=%d active=%d\n",
                         slot, pc, cvns_wait_slot, cvns_wait_pc, (unsigned)cvns_wait_cmd, cvns_wait_win,
                         (cvns_wait_win >= 0 && cvns_wait_win < 8) ? (int)texts[cvns_wait_win].glyphs.size() : -1);
    }
    if (cvns_wait_slot >= 0 && slot == cvns_wait_slot && pc == cvns_wait_pc) {
        bool done = true;
        uint16_t wc = cvns_wait_cmd;
        int ww = cvns_wait_win;
        if (wc == 0x592) {
            done = !cvns.fade_exists;
        } else if (wc == 0x512 || wc == 0x610) {
            done = true;
            if (ww >= 0 && ww < 8) {
                for (const auto& g : texts[ww].glyphs)
                    if (g.active) { done = false; break; }
                if (cvns_wait_dbg && !done) {
                    static int d2 = 0;
                    if (d2++ % 100 == 0) {
                        int nact = 0; uint32_t mind = 0xffffffffu, dur = 0; uint32_t cd = 0;
                        for (const auto& g : texts[ww].glyphs)
                            if (g.active) { ++nact; if (g.delay_ms < mind) mind = g.delay_ms; dur = g.duration_ms; }
                        std::fprintf(stderr, "[cvns wait512] pc=%#x win=%d glyphs=%zu active=%d min_delay=%u dur=%u delaycfg=%d speed=%u\n",
                                     pc, ww, texts[ww].glyphs.size(), nact, mind, dur, texts[ww].char_delay, text_speed);
                    }
                }
            }
            bool click = input_pressed_set.count(0) != 0 || input_released_set.count(0) != 0 ||
                         input_pressed_set.count(20) != 0 || input_released_set.count(20) != 0;
            bool skip = message_skip || input_held(7) || input_held(8);
            if (click || skip) done = true;
            if (done) {
                if (ww >= 0 && ww < 8)
                    for (auto& g : texts[ww].glyphs) {
                        g.active = false;
                        g.delay_ms = 0;
                        g.shown = true;
                        g.opacity = 255;
                        g.reveal_width = (uint32_t)g.size + 4;
                    }
                if (click) {
                    input_pressed_set.erase(0);
                    input_pressed_set.erase(20);
                    input_released_set.erase(0);
                    input_released_set.erase(20);
                }
            }
        } else if (wc == 0x520 || wc == 0x611) {
            bool click = input_pressed_set.count(0) != 0 || input_pressed_set.count(20) != 0;
            bool skip = message_skip || input_held(7) || input_held(8);
            done = click || skip;
            if (done && click) {
                input_pressed_set.erase(0);
                input_pressed_set.erase(20);
                input_released_set.erase(0);
                input_released_set.erase(20);
            }
        }
        if (!done) {
            advance_clock(16);
            resume_run = true;
            return 1;
        }
        if (wc == 0x520 || wc == 0x611) cvns_msg_set_cursor(cvns, cvns_wait_msg, false);
        cvns_wait_resume_cmd = wc;
        cvns_wait_resume_pc = cvns_wait_pc;
        cvns_wait_slot = -1;
    }
    // 渐变等待（0x224）：渐变未完成时每帧推进时钟并让出；skippable 时点击可跳过
    if (fade_wait && slot == fade_slot && pc == fade_pc) {
        if (!fade.exists || fade.finished) {
            fade_wait = false;
        } else {
            bool click = input_released_set.count(0) != 0 || input_released_set.count(20) != 0;
            if (!effects_enabled || click) {
                if (click) {
                    input_released_set.erase(0);
                    input_released_set.erase(20);
                }
                fade.finished = true;
                fade.opacity = fade.direction == 0 ? 255 : 0;
                if (fade.direction == 1) fade.exists = false;
                fade_wait = false;
                fade_skip_result = true;
            } else {
                advance_clock(16);
                resume_run = true;
                return 1;
            }
        }
    }
    // 遮罩转场等待（0x22b/0x235）：skippable 时点击跳过
    if (mask_wait >= 0 && slot == mask_slot && pc == mask_pc) {
        if (mask_wait >= 2 || !masks[mask_wait].exists) {
            mask_wait = -1;
        } else {
            bool click = input_released_set.count(0) != 0 || input_released_set.count(20) != 0;
            if (!effects_enabled || (mask_wait_skip && click)) {
                if (click) {
                    input_released_set.erase(0);
                    input_released_set.erase(20);
                }
                int ch = mask_wait;
                finish_mask(ch);
                mask_wait = -1;
                mask_skip_result = true;
            } else {
                advance_clock(16);
                resume_run = true;
                return 1;
            }
        }
    }
    // 条带擦除等待（0x233）：skippable 时点击跳过
    if (strip_wait && slot == strip_slot && pc == strip_pc) {
        if (!strip.exists || strip.finished) {
            strip_wait = false;
        } else {
            bool click = input_released_set.count(0) != 0 || input_released_set.count(20) != 0;
            if (!effects_enabled || (strip_wait_skip && click)) {
                if (click) {
                    input_released_set.erase(0);
                    input_released_set.erase(20);
                }
                finish_strip();
                strip_wait = false;
                strip_skip_result = true;
            } else {
                advance_clock(16);
                resume_run = true;
                return 1;
            }
        }
    }
    try {
        Ps2aImage* im = img();
        if (!im) fail("no active image");
        auto it = im->index.find(pc);
        if (it == im->index.end()) fail("pc " + fmt_hex(pc) + " not an instruction boundary");
        uint32_t idx = it->second;
        const Ps2aInsn& ins = im->insns[idx];
        uint32_t next_pc = ins.end;
        ++steps;
        switch (ins.kind) {
            case Ps2aInsn::Expr:
                if (ins.expr->kind == 0x200) eval_int(*ins.expr);
                else if (ins.expr->kind == 0x201) eval_string(*ins.expr);
                else if (ins.expr->kind == 0x202) eval_float(*ins.expr);
                break;
            case Ps2aInsn::Jump:
                next_pc = ins.a;
                break;
            case Ps2aInsn::LongJump:
                next_pc = ins.b;
                break;
            case Ps2aInsn::CJump:
                if ((ins.op == 0x401 && !condition) || (ins.op == 0x402 && condition)) next_pc = ins.a;
                break;
            case Ps2aInsn::CmpJump:
                if (result == ins.a) next_pc = ins.b;
                break;
            case Ps2aInsn::Label: {
                uint32_t lidx = ins.a;
                if (lidx >= im->script->labels.size()) fail("label index out of range");
                next_pc = im->script->labels[lidx];
                if (ins.op == 0x410) {
                    push_u32(ins.end);
                    frames.push_back((int64_t)stack.size());
                }
                break;
            }
            case Ps2aInsn::StackAdj: {
                uint16_t op = ins.op;
                int n = (int)ins.a;
                if (op == 0x412) {
                    discard(n);
                } else if (op == 0x411 || op == 0x413) {
                    if (frames.empty()) fail("return without caller");
                    int discard_args = (op == 0x411) ? n : (int)((result & 0xffffu) * 4u);
                    uint32_t ret = peek_u32(4);
                    discard(4 + discard_args);
                    frames.pop_back();
                    next_pc = ret;
                }
                break;
            }
            case Ps2aInsn::Simple:
                if (ins.op == 0x430) push_u32(result);
                break;
            case Ps2aInsn::StackImm:
                reserve(ins.b, (int)ins.a);
                break;
            case Ps2aInsn::SRet:
                script_return();
                return 0;
            case Ps2aInsn::System: {
                uint16_t source_cmd = (uint16_t)ins.a;
                uint16_t cmd = runtime_command(source_cmd);
                if (source_cmd != cmd && std::getenv("VG_TRACE_VM"))
                    std::fprintf(stderr, "[CVNS map pc=%#x] source=%#x runtime=%#x\n", pc, source_cmd, cmd);
                if (cmd == 0) {
                    pc = ins.end;
                    repeat_count = 0;
                    advance_clock(16);  // 时钟按帧推进（每帧 16ms），而非每个 SYSTEM 调用都推进
                    resume_run = true;  // yield：下一次 step 视为运行入口
                    return 1;
                }
                pending_pc = pc;
                pending_cmd = cmd;
                pending_source_cmd = source_cmd;
                pending_end = ins.end;
                pending_nargs = count_args(idx);
                return 2;
            }
        }
        pc = next_pc;
        return 0;
    } catch (const std::exception& e) {
        error = e.what();
        return -1;
    }
}

int Ps2aVm::count_args(uint32_t idx) const {
    const Ps2aImage* im = img();
    int n = 0;
    int64_t i = (int64_t)idx - 1;
    while (i >= 0) {
        if (im->targets.count(im->pcs[(size_t)i])) break;
        const Ps2aInsn& ins = im->insns[(size_t)i];
        if (ins.kind == Ps2aInsn::Simple && ins.op == 0x430) n += 1;
        else if (ins.kind == Ps2aInsn::Expr) { /* push value expr, no arg count */ }
        else break;
        --i;
    }
    return n;
}

// ---- 系统命令 ----
void Ps2aVm::handle_bootstrap(uint16_t cmd, int nargs) {
    if (nargs < 3) fail("bootstrap expects 3 args");
    uint32_t start = peek_u32(4), count = peek_u32(8), raw = peek_u32(12);
    if ((int32_t)start < 0 || (int32_t)count < 0) fail("negative initialization range");
    if (cmd == 0x91) {
        for (uint32_t i = 0; i < count; ++i) set_bit(start + i, raw != 0);
    } else if (cmd == 0x92) {
        for (uint32_t i = 0; i < count; ++i) set_int(start + i, (int32_t)raw);
    } else if (cmd == 0x93) {
        float f = bits_f32(raw);
        for (uint32_t i = 0; i < count; ++i) set_float(start + i, f);
    } else if (cmd == 0x94) {
        std::string s = resolve_strref(raw);
        for (uint32_t i = 0; i < count; ++i)
            if (start + i < strings.size()) strings[start + i] = s;
    }
}

// ---------------- 摄像机（对应 cmvs-rs render/camera.rs） ----------------
namespace {
float hundredths(float v) { return (float)trunc_i32(v * 100.0f) / 100.0f; }
}  // namespace

Camera::Camera() {
    for (auto& w : words) w = 0;
    words[0] = 1;
    setf(2, 3.0f);
    setf(6, 10.0f);
    setf(7, 10.0f);
    setf(8, 6.0f);
    setf(9, 1280.0f);
    setf(10, 720.0f);
    setf(11, 24.0f);
    setf(15, 640.0f);
    setf(16, 360.0f);
    setf(17, 1.0f);
    setf(18, 1.0f);
}

float Camera::f(int i) const { return bits_f32(words[i]); }
void Camera::setf(int i, float v) { words[i] = f32_bits(v); }

void Camera::stop_move(bool finish) {
    if (words[21] == 0) return;
    words[21] = 0;
    if (!finish) return;
    for (int i = 0; i < 3; ++i) words[1 + i] = words[23 + i];
    uint32_t fl = words[22];
    if (fl & 0x80000000u) words[12] = words[26];
    if (fl & 0x40000000u) words[13] = words[27];
    if (fl & (1u << 29)) words[14] = words[28];
}

void Camera::advance_move(uint32_t delta) {
    if (words[21] == 0) return;
    words[36] = words[36] + delta;
    uint32_t elapsed = words[36];
    uint32_t duration = words[29];
    if (elapsed >= duration) {
        stop_move(true);
        return;
    }
    float time = (float)elapsed;
    float total = (float)duration;
    struct Item { int field, target, base, shift; };
    Item items[4] = {{1, 23, 30, 16}, {2, 24, 31, 8}, {3, 25, 32, 0}, {14, 28, 35, 0}};
    for (int k = 0; k < 4; ++k) {
        if (k == 3 && (words[22] & (1u << 29)) == 0) continue;
        float base = f(items[k].base), target = f(items[k].target);
        if (target == base) continue;
        uint32_t mode = (words[22] >> items[k].shift) & 0xff;
        float value;
        if (mode == 0) {
            value = hundredths((target - base) * time / total) + base;
        } else if (mode == 1) {
            double remaining = 1.0 - (double)time / (double)total;
            float v = (float)((remaining * remaining) * (double)(target - base) * 100.0);
            int32_t integer = (v == v && v >= -2147483648.0f && v < 2147483648.0f) ? (int32_t)v : INT32_MIN;
            value = target - ((float)integer / 100.0f);
        } else {
            float degrees = hundredths((time * 90.0f) / total);
            double radians = (double)(degrees / 180.0f * 3.14159265358979323846f);
            float distance = target - base;
            float remaining = hundredths((float)(std::cos(radians) * (double)distance));
            value = (distance - remaining) + base;
        }
        setf(items[k].field, value);
    }
}

void Camera::project(uint32_t mode, float x, float y, float z, float offset, float reference,
                     float out[3]) const {
    if (words[0] != 3) {
        out[0] = x;
        out[1] = y;
        out[2] = z;
        return;
    }
    int base = (mode == 1 && words[21] != 0) ? 23 : 1;
    float depth = z - f(base + 2);
    float ratio = reference / depth;
    float shift = 0.0f;
    if (f(13) != 0.0f) shift = ((f(7) * 0.5f) * (f(13) / 45.0f)) * (depth / f(6));
    float relative = depth / f(6);
    float vertical = ((f(base + 1) - y) * ratio) + offset;
    float horizontal = (x - (shift + f(base))) * ratio;
    float scale_y = (f(10) / (relative * f(8))) / f(18);
    float scale_x = (f(9) / (relative * f(7))) / f(17);
    out[0] = (scale_x * horizontal) + f(15);
    out[1] = ((scale_y * vertical) + f(16)) + ((reference - depth) * f(11));
    out[2] = 0.0f;
}

bool Ps2aVm::handle_camera(uint16_t cmd, int nargs) {
    (void)nargs;
    auto cam_at = [this](int idx) -> Camera* {
        return (idx >= 0 && idx < 2) ? &cameras[idx] : nullptr;
    };
    if (cmd == 0x56) {
        int idx = (int)s32(peek_u32(4));
        uint32_t mode = peek_u32(8);
        float x = bits_f32(peek_u32(12)), y = bits_f32(peek_u32(16)), z = bits_f32(peek_u32(20));
        float offset = bits_f32(peek_u32(24)), reference = bits_f32(peek_u32(28));
        Camera* c = cam_at(idx);
        float out[3] = {x, y, z};
        if (c) c->project(mode, x, y, z, offset, reference, out);
        for (int i = 0; i < 3; ++i) sys_int[1 + i] = (uint32_t)trunc_i32(out[i]);
        return true;
    }
    if (cmd == 0x6a) {
        sys_int[0] = cameras[0].words[21] != 0 ? 1 : 0;
        return true;
    }
    if (cmd == 0x126) {
        sys_int[1] = 1280;
        sys_int[2] = 720;
        return true;
    }
    if (cmd >= 0x260 && cmd <= 0x264) {  // 3D 设备视图：0x260 位置 xyz，0x261/262/263 角度 x/y/z，0x264 视场角
        if (cmd == 0x260) {
            view_words[0] = peek_u32(4);
            view_words[1] = peek_u32(8);
            view_words[2] = peek_u32(12);
        } else {
            view_words[3 + (cmd - 0x261)] = peek_u32(4);
        }
        return true;
    }
    if (cmd == 0x68) {
        cameras[0].stop_move(peek_u32(4) != 0);
        return true;
    }
    if (cmd >= 0x6b && cmd <= 0x6e) {
        // 0x6b: XYZ mode x z dur? 参数表见 camera.rs argument_names
        // 0x6b => [mode, x, z, duration] (4)
        // 0x6c => [mode, x, y, z, duration] (5)
        // 0x6d => [mode, y, duration] (3)
        // 0x6e => [mode, x, duration] (3)
        uint32_t mode = peek_u32(4);
        uint32_t target[3] = {cameras[0].words[1], cameras[0].words[2], cameras[0].words[3]};
        uint32_t duration = 0;
        auto q = [](uint32_t bits) { return f32_bits(hundredths(bits_f32(bits))); };
        if (cmd == 0x6b) {
            target[0] = q(peek_u32(8));
            target[2] = q(peek_u32(12));
            duration = peek_u32(16);
        } else if (cmd == 0x6c) {
            target[0] = q(peek_u32(8));
            target[1] = q(peek_u32(12));
            target[2] = q(peek_u32(16));
            duration = peek_u32(20);
        } else if (cmd == 0x6d) {
            target[1] = q(peek_u32(8));
            duration = peek_u32(12);
        } else {
            target[0] = q(peek_u32(8));
            duration = peek_u32(12);
        }
        Camera& c = cameras[0];
        c.words[22] = mode * 0x00010101u;
        for (int i = 0; i < 3; ++i) c.words[23 + i] = target[i];
        c.words[26] = c.words[12];
        c.words[27] = c.words[13];
        c.words[28] = c.words[14];
        c.words[29] = duration;
        for (int i = 0; i < 3; ++i) c.words[30 + i] = c.words[1 + i];
        for (int i = 0; i < 3; ++i) c.words[33 + i] = c.words[12 + i];
        c.words[36] = 0;
        c.words[21] = 1;
        return true;
    }
    if (cmd == 0x7d) return true;  // roll move：忽略
    // 0x58..0x67 / 0x9c
    if (cmd < 0x58 || cmd > 0x67) {
        if (cmd == 0x9c) {
            Camera* c = cam_at((int)s32(peek_u32(4)));
            if (c) c->words[38] = peek_u32(8);
            return true;
        }
        return false;
    }
    bool indexed = !(cmd >= 0x60 && cmd <= 0x65) && cmd != 0x68;
    int value_count = (cmd == 0x58 || cmd == 0x5a || cmd == 0x60 || cmd == 0x62) ? 3
                      : (cmd == 0x59 || cmd == 0x5d || cmd == 0x61 || cmd == 0x65 || cmd == 0x67) ? 2
                                                                                                  : 1;
    int base = indexed ? 8 : 4;
    Camera* c = indexed ? cam_at((int)s32(peek_u32(4))) : &cameras[0];
    if (!c) return true;
    uint32_t a = peek_u32(base), b = peek_u32(base + 4), d = peek_u32(base + 8);
    (void)value_count;
    switch (cmd) {
        case 0x58: case 0x60:
            c->setf(7, bits_f32(a)); c->setf(8, bits_f32(b)); c->setf(6, bits_f32(d));
            break;
        case 0x59: case 0x61:
            c->setf(9, bits_f32(a)); c->setf(10, bits_f32(b));
            c->setf(15, bits_f32(a) * 0.5f); c->setf(16, bits_f32(b) * 0.5f);
            break;
        case 0x5a: case 0x62:
            for (int i = 0; i < 3; ++i) c->setf(1 + i, hundredths(bits_f32(i == 0 ? a : (i == 1 ? b : d))));
            break;
        case 0x5b: case 0x63: {
            int32_t centi = trunc_i32(bits_f32(a) * 100.0f);
            uint32_t mag = centi < 0 ? (uint32_t)(-(int64_t)centi) : (uint32_t)centi;
            c->setf(14, (float)(mag % 36000u) / 100.0f);
            break;
        }
        case 0x5c: case 0x64: c->setf(11, bits_f32(a)); break;
        case 0x5d: case 0x65: c->setf(15, bits_f32(a)); c->setf(16, bits_f32(b)); break;
        case 0x5e: c->words[37] = a; break;
        case 0x5f: c->words[0] = a; break;
        case 0x66: c->words[39] = a; break;
        case 0x67: c->setf(17, bits_f32(a)); c->setf(18, bits_f32(b)); break;
        default: break;
    }
    return true;
}

void Ps2aVm::handle_scene(uint16_t cmd, int nargs) {
    (void)nargs;
    auto find_obj = [this](int slot) -> SceneObject* {
        auto it = objects.find(slot);
        return it == objects.end() ? nullptr : &it->second;
    };
    switch (cmd) {
        case 0x20: {
            int slot_ = (int)s32(peek_u32(4));
            if (std::getenv("VG_TRACE_VM")) std::fprintf(stderr, "[obj 0x20 create] slot=%d\n", slot_);
            if (slot_ < 0 || slot_ >= 256) break;
            objects[slot_] = SceneObject{};
            break;
        }
        case 0x21: {
            int slot_ = (int)s32(peek_u32(4));
            if (std::getenv("VG_TRACE_VM")) std::fprintf(stderr, "[obj 0x21 erase] slot=%d\n", slot_);
            objects.erase(slot_);
            break;
        }
        case 0x22: {
            int slot_ = (int)s32(peek_u32(4));
            uint32_t raw_child = peek_u32(8);
            SceneObject* parent = find_obj(slot_);
            if (!parent || raw_child >= 768) break;
            SceneObject ch;
            ch.flags = parent->has_draw ? 0x7fffffffu : 0u;
            ch.shown = true;
            parent->children[(int)raw_child] = ch;
            parent->flags |= 0x80000000u;
            break;
        }
        case 0x23: {
            int slot_ = (int)s32(peek_u32(4));
            uint32_t raw_child = peek_u32(8);
            SceneObject* parent = find_obj(slot_);
            if (parent && raw_child < 768) parent->children.erase((int)raw_child);
            break;
        }
        case 0x25: case 0x2d: {
            int slot_ = (int)s32(peek_u32(4));
            int child = (int)s32(peek_u32(8));
            SceneObject* parent = find_obj(slot_);
            SceneObject* t = parent ? parent->target(child) : nullptr;
            if (!t) break;
            if (cmd == 0x2d) t->flags |= 2u; else t->flags &= ~2u;
            break;
        }
        case 0x26: {
            int slot_ = (int)s32(peek_u32(4));
            int child = (int)s32(peek_u32(8));
            bool shown = peek_u32(12) != 0;
            SceneObject* parent = find_obj(slot_);
            SceneObject* t = parent ? parent->target(child) : nullptr;
            if (t) t->shown = shown;
            break;
        }
        case 0x2e: {
            int slot_ = (int)s32(peek_u32(4));
            int child = (int)s32(peek_u32(8));
            SceneObject* parent = find_obj(slot_);
            SceneObject* t = parent ? parent->target(child) : nullptr;
            if (t) t->flags &= ~0x100u;
            break;
        }
        case 0x2a: {
            int slot_ = (int)s32(peek_u32(4));
            int child = (int)s32(peek_u32(8));
            SceneObject* parent = find_obj(slot_);
            SceneObject* t = parent ? parent->target(child) : nullptr;
            if (t) {
                t->logical_size[0] = peek_u32(12);
                t->logical_size[1] = peek_u32(16);
            }
            break;
        }
        case 0x2f:
            objects.clear();
            break;
        case 0x2cb:
            clear_color = peek_u32(4);
            break;
        case 0x250:
            break;
        case 0x27: {
            int slot_ = (int)s32(peek_u32(4));
            int second = (int)s32(peek_u32(8));
            bool exists = false;
            auto it = objects.find(slot_);
            if (it != objects.end()) {
                if (second < 0) exists = true;
                else exists = it->second.children.count(second) != 0;
            }
            sys_int[0] = exists ? 1 : 0;
            break;
        }
        case 0x28: {
            int slot_ = (int)s32(peek_u32(4));
            int src = (int)s32(peek_u32(8));
            objects.erase(slot_);
            auto it = objects.find(src);
            if (it != objects.end()) {
                objects[slot_] = it->second;
                objects.erase(it);
            }
            break;
        }
        case 0x30: case 0x32: case 0x35: case 0x3b: {
            int slot_ = (int)s32(peek_u32(4));
            std::string name = resolve_strref(peek_u32(8));
            bool ok = image_exists_cb ? image_exists_cb(name) : false;
            if (std::getenv("VG_TRACE_VM")) std::fprintf(stderr, "[img %#x] slot=%d name=%s ok=%d\n", cmd, slot_, name.c_str(), (int)ok);
            if (cmd == 0x3b && std::getenv("VG_TRACE_FLAGS"))
                std::fprintf(stderr, "[img 0x3b] sys=%llu slot=%d name=%s mode=%u color=%#x extra=%u\n", (unsigned long long)sys_calls, slot_, name.c_str(), peek_u32(12), peek_u32(16), peek_u32(20));
            if (cmd != 0x35) {
                SceneObject* t = find_obj(slot_);
                if (t) {
                    t->image = ok ? name : std::string();
                    t->has_image = ok;
                    t->inline_img = Image{};  // 新图替换内联图（截屏/视频帧）
                    if (cmd == 0x3b && ok) {
                        // 图像滤镜：mode(12) color(16) extra(20)。像素过滤由引擎在 fetch_image 里按滤镜键完成并缓存。
                        uint32_t fm = peek_u32(12), fc = peek_u32(16), fe = peek_u32(20);
                        if (image_filter_supported(fm)) {
                            t->image = encode_filtered_image_key(name, fm, fc, fe);
                        } else if (std::getenv("VG_TRACE_FLAGS")) {
                            std::fprintf(stderr, "[img 0x3b] unsupported filter mode=%u name=%s (kept unfiltered)\n", fm, name.c_str());
                        }
                    }
                }
            }
            sys_int[0] = ok ? 1 : 0;
            break;
        }
        case 0x38: {
            int slot_ = (int)s32(peek_u32(4));
            int child = (int)s32(peek_u32(8));
            std::string name = resolve_strref(peek_u32(12));
            bool ok = image_exists_cb ? image_exists_cb(name) : false;
            if (std::getenv("VG_TRACE_VM")) std::fprintf(stderr, "[img 0x38] slot=%d child=%d name=%s ok=%d\n", slot_, child, name.c_str(), (int)ok);
            SceneObject* parent = find_obj(slot_);
            SceneObject* t = parent ? parent->target(child) : nullptr;
            if (t) { t->image = ok ? name : std::string(); t->has_image = ok; }
            sys_int[0] = ok ? 1 : 0;
            break;
        }
        case 0x3f:
            break;
        case 0x33: {
            int slot_ = (int)s32(peek_u32(4));
            SceneObject* t = find_obj(slot_);
            int w = 0, h = 0;
            bool alpha = false;
            bool ok = false;
            if (t && t->inline_img.width > 0 && t->inline_img.height > 0) {
                ok = true;
                w = t->inline_img.width;
                h = t->inline_img.height;
                alpha = t->inline_img.has_alpha;
            } else if (t && t->has_image && image_meta_cb) {
                ok = image_meta_cb(t->image, w, h, alpha);
            }
            if (ok) {
                sys_int[0] = 1;
                sys_int[1] = (uint32_t)w;
                sys_int[2] = (uint32_t)h;
                sys_int[3] = alpha ? 1 : 0;
            } else {
                sys_int[0] = 0;
            }
            break;
        }
        case 0x34:
            sys_int[0] = 0;
            break;
        case 0x40: {
            int slot_ = (int)s32(peek_u32(4));
            SceneObject* t = find_obj(slot_);
            if (t) { t->has_draw = true; t->depth_bias = 0; t->draw = ObjDrawState(); t->anim = DrawAnimation(); t->opacity = OpacityTrack(); }
            break;
        }
        case 0x50: {
            int slot_ = (int)s32(peek_u32(4));
            int child = (int)s32(peek_u32(8));
            SceneObject* parent = find_obj(slot_);
            SceneObject* t = parent ? parent->target(child) : nullptr;
            if (t) { t->has_draw = true; t->depth_bias = 0; t->draw = ObjDrawState(); t->anim = DrawAnimation(); t->opacity = OpacityTrack(); }
            break;
        }
        case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47: case 0x48: case 0x49:
        case 0x4a: case 0x4b: case 0x4c: case 0x70: case 0x71: case 0x72: case 0x73: case 0x74:
        case 0x75: {
            int slot_ = (int)s32(peek_u32(4));
            int child = (int)s32(peek_u32(8));
            SceneObject* parent = find_obj(slot_);
            SceneObject* t = parent ? parent->target(child) : nullptr;
            if (!t || !t->has_draw) break;
            ObjDrawState& d = t->draw;
            uint32_t a = peek_u32(12), b = peek_u32(16), c = peek_u32(20), e = peek_u32(24), f = peek_u32(28);
            switch (cmd) {
                case 0x42: d.words[0] = 2; break;
                case 0x43: d.words[2] = 0; d.words[3] = 0; d.words[4] = a; d.words[5] = b; d.words[14] = c | 0xff000000u; break;
                case 0x44: d.set_source(a, b, c, e); break;
                case 0x45: d.set_position(a, b); break;
                case 0x46: d.set_origin(a, b); break;
                case 0x47: d.set_layer(a); break;
                case 0x48: d.set_opacity(a); break;
                case 0x49: d.words[18] = a; d.words[19] = b; break;
                case 0x4a: {
                    int32_t deg = s32(a);
                    uint32_t mag = deg < 0 ? (uint32_t)(-(int64_t)deg) : (uint32_t)deg;
                    d.words[20] = (mag % 360u) * 100u;
                    break;
                }
                case 0x4b: if (a <= 3) d.words[1] = a; break;
                case 0x4c: d.words[0] = a != 0 ? 3 : 2; break;
                case 0x70: case 0x71: d.words[15 + (cmd - 0x70)] = a; break;
                case 0x72: case 0x73: case 0x74: d.words[11 + (cmd - 0x72)] = a; break;
                case 0x75: t->depth_bias = bits_f32(a); break;
                default: break;
            }
            (void)f;
            break;
        }
        case 0x1f4: case 0x1f5: case 0x1f6: case 0x1f7: case 0x1f8: {
            int slot_ = (int)s32(peek_u32(4));
            int child = (int)s32(peek_u32(8));
            SceneObject* parent = find_obj(slot_);
            SceneObject* t = parent ? parent->target(child) : nullptr;
            if (!t || !t->has_draw) {
                if (cmd == 0x1f8) sys_int[0] = 0xffffffffu;
                return;
            }
            PositionMotion& m = t->pos_motion;
            if (cmd == 0x1f4) {
                m = PositionMotion{};
                m.exists = true;
            } else if (cmd == 0x1f5) {
                if (m.exists) {
                    uint32_t key = peek_u32(12) & 15u;
                    m.keys[key].next = (int32_t)peek_u32(16);
                    m.keys[key].mode = peek_u32(20);
                    m.keys[key].duration = peek_u32(24);
                    m.keys[key].xy[0] = (int16_t)(peek_u32(28) & 0xffff);
                    m.keys[key].xy[1] = (int16_t)(peek_u32(32) & 0xffff);
                }
            } else if (cmd == 0x1f6) {
                if (m.exists) m.start_at(t->draw, peek_u32(12) & 15u);
            } else if (cmd == 0x1f7) {
                if (m.exists && m.playing && m.current < 16) {
                    t->draw.words[8] = (uint32_t)(int32_t)m.keys[m.current].xy[0];
                    t->draw.words[9] = (uint32_t)(int32_t)m.keys[m.current].xy[1];
                }
                m = PositionMotion{};
            } else {  // 0x1f8
                if (!m.exists) sys_int[0] = 0xffffffffu;
                else if (!m.playing) sys_int[0] = 0xfffffffeu;
                else sys_int[0] = m.current;
            }
            return;
        }
        case 0x1ea: {
            int slot_ = (int)s32(peek_u32(4));
            int child = (int)s32(peek_u32(8));
            int32_t a = s32(peek_u32(12));
            SceneObject* parent = find_obj(slot_);
            SceneObject* t = parent ? parent->target(child) : nullptr;
            if (t && t->has_draw) {
                t->opacity = OpacityTrack();
                t->opacity.exists = true;
                int32_t mag = a < 0 ? -a : a;
                t->opacity.base = mag % 256;
            }
            break;
        }
        case 0x1eb: {
            int slot_ = (int)s32(peek_u32(4));
            int child = (int)s32(peek_u32(8));
            int32_t a = s32(peek_u32(12)), b = s32(peek_u32(16)), c = s32(peek_u32(20)), dd = s32(peek_u32(24)), e = s32(peek_u32(28));
            SceneObject* parent = find_obj(slot_);
            SceneObject* t = parent ? parent->target(child) : nullptr;
            if (t && t->has_draw && t->opacity.exists && a >= 0 && a < 8) {
                OpacityKey& k = t->opacity.keys[a];
                k.next = b;
                int32_t mag = e < 0 ? -e : e;
                k.value = mag % 256;
                k.hold = (uint32_t)c;
                k.duration = (uint32_t)dd;
            }
            break;
        }
        case 0x1ec: {
            int slot_ = (int)s32(peek_u32(4));
            int child = (int)s32(peek_u32(8));
            int32_t a = s32(peek_u32(12));
            SceneObject* parent = find_obj(slot_);
            SceneObject* t = parent ? parent->target(child) : nullptr;
            if (t && t->has_draw && t->opacity.exists) {
                t->opacity.playing = true;
                t->opacity.start = (uint32_t)a;
                t->opacity.current = (uint32_t)a;
                t->opacity.elapsed = 0;
            }
            break;
        }
        case 0x1ed: {
            int slot_ = (int)s32(peek_u32(4));
            int child = (int)s32(peek_u32(8));
            SceneObject* parent = find_obj(slot_);
            SceneObject* t = parent ? parent->target(child) : nullptr;
            if (t && t->has_draw && t->opacity.exists) {
                if (t->opacity.playing) t->draw.words[17] = (uint32_t)t->opacity.keys[t->opacity.current].value;
                t->opacity.exists = false;
                t->opacity.playing = false;
            }
            break;
        }
        case 0x1ee: {
            int slot_ = (int)s32(peek_u32(4));
            int child = (int)s32(peek_u32(8));
            SceneObject* parent = find_obj(slot_);
            SceneObject* t = parent ? parent->target(child) : nullptr;
            if (!t || !t->has_draw || !t->opacity.exists) sys_int[0] = 0xffffffffu;
            else if (!t->opacity.playing) sys_int[0] = 0xfffffffeu;
            else sys_int[0] = t->opacity.current;
            break;
        }
        case 0x1ef: case 0x1f0: case 0x1f1: case 0x1f2: case 0x1f3: {
            // 帧动画（对应 cmvs-rs scene/animation.rs）：
            // 0x1ef 创建（清空） 0x1f0 设帧 (slot,child,frame,next,duration,sx,sy,w,h,ox,oy)
            // 0x1f1 开始播放(slot,child,start) 0x1f2 停止 0x1f3 查询（sys_int[0]=当前帧，未播放=-1）
            int slot_ = (int)s32(peek_u32(4));
            int child = (int)s32(peek_u32(8));
            SceneObject* parent = find_obj(slot_);
            SceneObject* t = parent ? parent->target(child) : nullptr;
            if (!t || !t->has_draw) break;
            if (cmd == 0x1ef) {
                t->anim = DrawAnimation();
            } else if (cmd == 0x1f0) {
                int32_t frame = s32(peek_u32(12));
                if (frame < 0 || frame >= 64) break;
                AnimFrame& fr = t->anim.frames[frame];
                fr.next = s32(peek_u32(16));
                fr.duration = peek_u32(20);
                for (int i = 0; i < 6; ++i) fr.words[i] = (int16_t)(uint16_t)peek_u32(24 + 4 * i);
            } else if (cmd == 0x1f1) {
                int32_t start = s32(peek_u32(12));
                if (start >= 0 && start < 64) t->anim.start_at((uint32_t)start, t->draw);
            } else if (cmd == 0x1f2) {
                t->anim.playing = false;
            } else {
                sys_int[0] = t->anim.playing ? t->anim.current : 0xffffffffu;
            }
            break;
        }
        default:
            break;
    }
}

// ---------------- 消息窗口 / 文本对象 ----------------
void Ps2aVm::window_create(int slot, int text, int x, int y, int w, int h, int lw, int lh) {
    if (slot < 0 || slot >= 8 || text < 0 || text >= 12) return;
    MessageWindow& win = windows[slot];
    win = MessageWindow{};
    win.exists = true;
    win.text = text;
    win.position[0] = x; win.position[1] = y;
    win.size[0] = w; win.size[1] = h;
    win.switch_positions[0][0] = x; win.switch_positions[0][1] = y;
    win.switch_positions[1][0] = x; win.switch_positions[1][1] = y;
    TextObject& t = texts[text];
    t = TextObject{};
    t.exists = true;
    t.glyph_size = 27;
    t.color = 0xffffff;
    t.decoration_color = 0xffffff;
    t.outline_mode = 2;
    t.char_delay = 100;
    t.layer = 1;
    t.visible = true;
    t.glyph_capacity = 196;
    t.logical_size[0] = lw; t.logical_size[1] = lh;
    t.position[0] = x; t.position[1] = y;
    t.area[0] = 0; t.area[1] = 0; t.area[2] = w; t.area[3] = h;
    t.cursor[0] = 0; t.cursor[1] = 0;
}

void Ps2aVm::window_load_image(int slot, int child, const std::string& name) {
    if (slot < 0 || slot >= 8 || !windows[slot].exists) return;
    SceneObject* t = windows[slot].object.target(child);
    if (!t) return;
    bool ok = image_exists_cb ? image_exists_cb(name) : true;
    if (std::getenv("VG_TRACE_WIN"))
        std::fprintf(stderr, "[win image] slot=%d child=%d name=%s ok=%d\n", slot, child, name.c_str(), (int)ok);
    if (ok) { t->image = name; t->has_image = true; }
    else { t->image.clear(); t->has_image = false; }
}

bool Ps2aVm::handle_window(uint16_t cmd, int nargs) {
    if (std::getenv("VG_TRACE_WIN") &&
        (cmd == 0x170 || cmd == 0x176 || cmd == 0x178 || cmd == 0x17f || cmd == 0x180 || cmd == 0x182 ||
         cmd == 0x183 || cmd == 0x184 || cmd == 0x185 || cmd == 0x186 || cmd == 0x187 || cmd == 0x18b ||
         cmd == 0x150 || cmd == 0x15d || cmd == 0x145 || cmd == 0x14e || cmd == 0x14f)) {
        std::fprintf(stderr, "[win %#x] nargs=%d", cmd, nargs);
        for (int k = 0; k < nargs && k < 6; ++k) std::fprintf(stderr, " a%d=%d", k + 1, (int)s32(peek_u32(4 + k * 4)));
        std::fprintf(stderr, "\n");
    }
    (void)nargs;
    auto W = [this](int slot) -> MessageWindow* {
        return (slot >= 0 && slot < 8 && windows[slot].exists) ? &windows[slot] : nullptr;
    };
    switch (cmd) {
        case 0x15d: case 0x140: {
            int slot = (int)s32(peek_u32(4));
            int text = (int)s32(peek_u32(8));
            int x = (int)s32(peek_u32(12)), y = (int)s32(peek_u32(16));
            int w = (int)s32(peek_u32(20)), h = (int)s32(peek_u32(24));
            int lw = (cmd == 0x140) ? 1280 : (int)s32(peek_u32(28));
            int lh = (cmd == 0x140) ? 720 : (int)s32(peek_u32(32));
            window_create(slot, text, x, y, w, h, lw, lh);
            return true;
        }
        case 0x141: {
            int slot = (int)s32(peek_u32(4));
            if (slot >= 0 && slot < 8 && windows[slot].exists) {
                int ti = windows[slot].text;
                if (ti >= 0 && ti < 12) texts[ti].exists = false;
                windows[slot].exists = false;
            }
            return true;
        }
        case 0x142: case 0x143: case 0x144: case 0x145: case 0x146: case 0x147: case 0x148:
        case 0x149: case 0x14f: case 0x15b: {
            int slot = (int)s32(peek_u32(4));
            MessageWindow* win = W(slot);
            if (!win) return true;
            TextObject& t = texts[win->text];
            int32_t a = s32(peek_u32(8)), b = s32(peek_u32(12)), c = s32(peek_u32(16)), d = s32(peek_u32(20));
            switch (cmd) {
                case 0x15b: win->position_switch = a != 0; break;
                case 0x142: t.layer = a; break;
                case 0x143: if (a > 0) t.glyph_size = a; break;
                case 0x144: if (a >= 0) t.spacing[0] = a; if (b >= 0) t.spacing[1] = b; break;
                case 0x145: t.area[0] = a; t.area[1] = b; t.area[2] = c; t.area[3] = d; t.cursor[0] = a; t.cursor[1] = b;
                    t.pen[0] = a; t.pen[1] = b; break;
                case 0x146:
                    if (((uint32_t)a & 0xff000000u) == 0) t.color = (uint32_t)a;
                    if (((uint32_t)b & 0xff000000u) == 0) t.decoration_color = (uint32_t)b;
                    break;
                case 0x147: t.char_delay = a; break;
                case 0x148: t.reveal[0] = a; t.reveal[1] = b; break;
                case 0x149: t.decoration = a; break;
                case 0x14f: t.cursor[0] = a; t.cursor[1] = b; t.pen[0] = a; t.pen[1] = b; break;
                default: break;
            }
            return true;
        }
        case 0x14a: {
            int slot = (int)s32(peek_u32(4));
            MessageWindow* win = W(slot);
            if (win) {
                TextObject& t = texts[win->text];
                t.cursor[0] = t.area[0]; t.cursor[1] = t.area[1];
                t.pen[0] = t.cursor[0]; t.pen[1] = t.cursor[1];
                t.content.clear();
                t.raw.clear();
                t.runs.clear();
                t.glyphs.clear();
            }
            return true;
        }
        case 0x14b: {
            int slot = (int)s32(peek_u32(4));
            sys_int[0] = W(slot) ? 1 : 0;
            return true;
        }
        case 0x14d: {
            int slot = (int)s32(peek_u32(4));
            MessageWindow* win = W(slot);
            sys_int[0] = win && win->hidden ? 1 : 0;
            return true;
        }
        case 0x14c: {
            int slot = (int)s32(peek_u32(4));
            bool hidden = peek_u32(8) != 0;
            MessageWindow* win = W(slot);
            if (win && win->visible) {
                win->hidden = hidden;
                win->object.shown = !hidden;
                if (win->text >= 0 && win->text < 12) texts[win->text].visible = !hidden;
            }
            return true;
        }
        case 0x14e: {
            int slot = (int)s32(peek_u32(4));
            bool shown = peek_u32(8) != 0;
            MessageWindow* win = W(slot);
            if (!win) return true;
            if (win->visible != shown) {
                win->visible = shown;
                win->hidden = false;
                win->object.shown = shown;
                TextObject& t = texts[win->text];
                t.visible = shown;
                // cmvs-rs: show 时 text.position = window.position
                if (shown) { t.position[0] = win->position[0]; t.position[1] = win->position[1]; }
            }
            return true;
        }
        case 0x150: {
            int slot = (int)s32(peek_u32(4));
            int mode = (int)s32(peek_u32(8));
            int x = (int)s32(peek_u32(12)), y = (int)s32(peek_u32(16));
            MessageWindow* win = W(slot);
            if (!win || mode > 1) return true;
            int px = mode == 0 ? x : win->position[0] + x;
            int py = mode == 0 ? y : win->position[1] + y;
            win->position[0] = px; win->position[1] = py;
            win->switch_positions[0][0] = px; win->switch_positions[0][1] = py;
            if (win->object.has_draw) win->object.draw.set_position((uint32_t)px, (uint32_t)py);
            // cmvs-rs: texts[window.text].position = point（文本随窗口一起移动）
            if (win->text >= 0 && win->text < 12) {
                texts[win->text].position[0] = px;
                texts[win->text].position[1] = py;
            }
            return true;
        }
        case 0x151: {
            int slot = (int)s32(peek_u32(4));
            MessageWindow* win = W(slot);
            if (!win) return true;
            win->cursor_mode = (uint16_t)peek_u32(8);
            int16_t x = (int16_t)(uint16_t)peek_u32(12), y = (int16_t)(uint16_t)peek_u32(16);
            if (win->cursor_mode == 1 || win->cursor_mode == 3) { win->cursor_offset[0] = x; win->cursor_offset[1] = y; }
            else if (win->cursor_mode == 0 || win->cursor_mode == 2) { win->cursor_offset[0] = 0; win->cursor_offset[1] = 0; }
            return true;
        }
        case 0x155: {
            int slot = (int)s32(peek_u32(4));
            MessageWindow* win = W(slot);
            if (win) texts[win->text].glyph_parameter = peek_u32(8);
            return true;
        }
        case 0x15a: {
            int slot = (int)s32(peek_u32(4));
            MessageWindow* win = W(slot);
            if (win) {
                win->switch_positions[1][0] = (int)s32(peek_u32(8));
                win->switch_positions[1][1] = (int)s32(peek_u32(12));
            }
            return true;
        }
        case 0x15e: {
            int slot = (int)s32(peek_u32(4));
            MessageWindow* win = W(slot);
            if (win) {
                sys_int[1] = (uint32_t)win->position[0];
                sys_int[2] = (uint32_t)win->position[1];
            } else {
                sys_int[1] = 0; sys_int[2] = 0;
            }
            return true;
        }
        case 0x170: {
            int slot = (int)s32(peek_u32(4));
            std::string name = resolve_strref(peek_u32(8));
            window_load_image(slot, -1, name);
            sys_int[0] = 0;
            return true;
        }
        case 0x171: {
            int slot = (int)s32(peek_u32(4));
            MessageWindow* win = W(slot);
            if (win) { win->object.image.clear(); win->object.has_image = false; }
            return true;
        }
        case 0x176: {
            int slot = (int)s32(peek_u32(4));
            int child = (int)s32(peek_u32(8));
            std::string name = resolve_strref(peek_u32(12));
            window_load_image(slot, child, name);
            return true;
        }
        case 0x178: {
            int slot = (int)s32(peek_u32(4));
            int child = (int)s32(peek_u32(8));
            MessageWindow* win = W(slot);
            if (!win) return true;
            if (child < 0) {
                win->object = SceneObject{};
                win->object.shown = false;
            } else if (child < 768) {
                SceneObject ch;
                ch.flags = win->object.has_draw ? 0x7fffffffu : 0u;
                ch.shown = false;
                win->object.children[child] = ch;
                win->object.flags |= 0x80000000u;
            }
            return true;
        }
        case 0x179: {
            int slot = (int)s32(peek_u32(4));
            int child = (int)s32(peek_u32(8));
            MessageWindow* win = W(slot);
            if (win && child >= 0 && child < 768) win->object.children.erase(child);
            return true;
        }
        case 0x17b: {
            int slot = (int)s32(peek_u32(4));
            int child = (int)s32(peek_u32(8));
            MessageWindow* win = W(slot);
            bool exists = false;
            if (win) exists = win->object.target(child) != nullptr;
            sys_int[0] = exists ? 1 : 0;
            return true;
        }
        case 0x17f: {
            int slot = (int)s32(peek_u32(4));
            int child = (int)s32(peek_u32(8));
            MessageWindow* win = W(slot);
            SceneObject* t = win ? win->object.target(child) : nullptr;
            if (t) t->flags &= ~0x100u;
            return true;
        }
        case 0x17a: case 0x17c: case 0x180: case 0x182: case 0x183: case 0x184: case 0x185:
        case 0x186: case 0x187: case 0x18b: {
            int slot = (int)s32(peek_u32(4));
            int child = (int)s32(peek_u32(8));
            MessageWindow* win = W(slot);
            SceneObject* t = win ? win->object.target(child) : nullptr;
            if (!t) return true;
            uint32_t a = peek_u32(12), b = peek_u32(16), c = peek_u32(20), d = peek_u32(24);
            switch (cmd) {
                case 0x17a: t->shown = a != 0; break;
                case 0x17c: t->logical_size[0] = a; t->logical_size[1] = b; break;
                case 0x180: t->has_draw = true; t->depth_bias = 0; t->draw = ObjDrawState(); t->anim = DrawAnimation(); t->opacity = OpacityTrack(); break;
                case 0x182: if (t->has_draw) t->draw.set_source(a, b, c, d); break;
                case 0x183: if (t->has_draw) t->draw.set_position(a, b); break;
                case 0x184: if (t->has_draw) t->draw.set_layer(a); break;
                case 0x185: if (t->has_draw) t->draw.set_origin(a, b); break;
                case 0x186: if (t->has_draw) t->draw.set_opacity(a); break;
                case 0x187: if (t->has_draw && a <= 3) t->draw.words[1] = a; break;
                case 0x18b: if (t->has_draw) { t->draw.words[18] = a; t->draw.words[19] = b; } break;
                default: break;
            }
            return true;
        }
        case 0x18d: {
            int slot = (int)s32(peek_u32(4));
            int child = (int)s32(peek_u32(8));
            MessageWindow* win = W(slot);
            SceneObject* t = win ? win->object.target(child) : nullptr;
            if (t && t->has_draw) {
                const uint32_t* w = t->draw.words;
                sys_int[0] = w[17];
                sys_int[1] = w[8];
                sys_int[2] = w[9];
                sys_int[3] = w[10];
                sys_float[1] = w[18];
                sys_float[2] = w[19];
            }
            return true;
        }
        case 0x1cf: case 0x1d0: case 0x1d1: {
            int slot = (int)s32(peek_u32(4));
            int child = (int)s32(peek_u32(8));
            MessageWindow* win = W(slot);
            SceneObject* t = win ? win->object.target(child) : nullptr;
            if (!t || !t->has_draw) return true;
            if (cmd == 0x1cf) {
                t->anim = DrawAnimation();
            } else if (cmd == 0x1d1) {
                uint32_t frame = peek_u32(12);
                if (frame < 64) t->anim.start_at(frame, t->draw);
            } else {
                int32_t frame = s32(peek_u32(12));
                int32_t next = s32(peek_u32(16));
                uint32_t dur = peek_u32(20);
                if (frame >= 0 && frame < 64) {
                    AnimFrame& fr = t->anim.frames[frame];
                    fr.next = next;
                    fr.duration = dur;
                    for (int i = 0; i < 6; ++i) fr.words[i] = (int16_t)(uint16_t)peek_u32(24 + 4 * i);
                }
            }
            return true;
        }
        case 0xec: {
            int slot = (int)s32(peek_u32(4));
            uint32_t raw = peek_u32(8);
            MessageWindow* win = W(slot);
            if (!win) return true;
            float sc = bits_f32(raw);
            // 0 与 [0.95,1.05] 都归一为 1.0（脚本每句开头 0xec 0 表示"默认缩放"）
            uint32_t bits = (sc == 0.0f || (sc >= 0.95f && sc <= 1.05f)) ? 0x3f800000u : raw;
            if (win->object.has_draw) {
                win->object.draw.words[18] = bits;
                win->object.draw.words[19] = bits;
                win->object.draw.words[20] = bits;
            }
            if (win->text >= 0 && win->text < 12) texts[win->text].scale_bits = bits;
            return true;
        }
        case 0x15f: {
            // 窗口指针命中：命中矩形相对窗口位置；指针按 text.logical_size / 1280x720 缩放
            int slot = (int)s32(peek_u32(4));
            MessageWindow* win = W(slot);
            if (!win) return true;
            int x = (int)s32(peek_u32(8)), y = (int)s32(peek_u32(12));
            int w = (int)s32(peek_u32(16)), h = (int)s32(peek_u32(20));
            int lw = 1280, lh = 720;
            if (win->text >= 0 && win->text < 12 && texts[win->text].exists) {
                lw = texts[win->text].logical_size[0];
                lh = texts[win->text].logical_size[1];
            }
            int px = lw > 0 ? (int)((uint32_t)pointer[0] * (uint32_t)lw / 1280u) : pointer[0];
            int py = lh > 0 ? (int)((uint32_t)pointer[1] * (uint32_t)lh / 720u) : pointer[1];
            int left = x + win->position[0], top = y + win->position[1];
            bool hit = left <= px && top <= py && left + w > px && top + h > py;
            sys_int[0] = hit ? 1 : 0;
            return true;
        }
        case 0x190: case 0x191: case 0x192: case 0x195: case 0x196: case 0x197: {
            // 窗口按钮定义与状态（对应 cmvs-rs MessageHost::button / button_state）
            int slot = (int)s32(peek_u32(4));
            int idx = (int)s32(peek_u32(8));
            MessageWindow* win = W(slot);
            if (!win || idx < 0 || idx >= 32) return true;
            WindowButton& btn = win->buttons[idx];
            if (cmd == 0x190) {
                int state = (int)s32(peek_u32(12));
                if (state < 0 || state >= 5) return true;
                for (int i = 0; i < 6; ++i) btn.states[state][i] = (uint16_t)s32(peek_u32(16 + i * 4));
            } else if (cmd == 0x191) {
                for (int i = 0; i < 4; ++i) btn.hit[i] = (uint16_t)s32(peek_u32(12 + i * 4));
            } else if (cmd == 0x192) {
                btn.enabled = true;
                SceneObject* child = win->object.target(idx + 16);
                if (child) child->shown = true;
            } else if (cmd == 0x195) {
                sys_int[0] = btn.enabled ? 1 : 0;
            } else if (cmd == 0x197) {
                sys_int[0] = btn.state_word & 0xffff;
            } else if (cmd == 0x196) {
                uint32_t state = peek_u32(12) & 0xffff;
                if (state != (btn.state_word & 0xffff)) {
                    if (state < 5) {
                        SceneObject* child = win->object.target(idx + 16);
                        if (child && child->has_draw) {
                            for (int i = 0; i < 4; ++i)
                                child->draw.words[2 + i] = (uint32_t)(int32_t)(int16_t)btn.states[state][i];
                        }
                    }
                    btn.state_word = (btn.state_word & 0xffff0000u) | state;
                }
            }
            return true;
        }
        case 0x194: {
            // 窗口按钮输入：sys_int[4]=悬停索引(无则 -1)，[5]=本帧点击，[6]=按住
            int slot = (int)s32(peek_u32(4));
            MessageWindow* win = W(slot);
            if (!win) return true;
            int lw = 1280, lh = 720;
            if (win->text >= 0 && win->text < 12 && texts[win->text].exists) {
                lw = texts[win->text].logical_size[0];
                lh = texts[win->text].logical_size[1];
            }
            int px = lw > 0 ? (int)((int64_t)pointer[0] * lw / 1280) : pointer[0];
            int py = lh > 0 ? (int)((int64_t)pointer[1] * lh / 720) : pointer[1];
            uint32_t hovered = 0xffffffffu, clicked = 0, held = 0;
            bool pressed0 = input_pressed_set.count(0) != 0;
            bool released0 = input_released_set.count(0) != 0;
            bool held0 = input_held_set.count(0) != 0;
            if (pressed0) win->pressed_button = -1;
            for (int index = 0; index < 32; ++index) {
                const WindowButton& b = win->buttons[index];
                if (!b.enabled) continue;
                int x = (int)(int16_t)b.hit[0], y = (int)(int16_t)b.hit[1];
                int w = (int)b.hit[2], h = (int)b.hit[3];
                int left = win->position[0] + x, top = win->position[1] + y;
                if (!(left <= px && top <= py && left + w >= px && top + h >= py)) continue;
                if (pressed0) win->pressed_button = index;
                hovered = (uint32_t)index;
                if (released0) {
                    input_released_set.erase(0);
                    input_pressed_set.erase(0);
                    if (win->pressed_button == index) clicked = 1;
                }
                if (held0) held = 1;
            }
            if (released0 && win->pressed_button >= 0) {
                input_released_set.erase(0);
                input_pressed_set.erase(0);
                win->pressed_button = -1;
            }
            if (!held0) win->pressed_button = -1;
            sys_int[4] = hovered;
            sys_int[5] = clicked;
            sys_int[6] = held;
            if (std::getenv("VG_DBG_BTN") && slot == 7)
                std::fprintf(stderr, "[toolbar] ptr=(%d,%d) scaled=(%d,%d) hovered=%d clicked=%u held=%u\n", pointer[0], pointer[1], px, py, (int)hovered, clicked, held);
            return true;
        }
        default:
            return false;
    }
}

bool Ps2aVm::handle_text_object(uint16_t cmd, int nargs) {
    (void)nargs;
    switch (cmd) {
        case 0x100: {
            // 创建独立文本对象 (index, face, capacity)
            int idx = (int)s32(peek_u32(4));
            if (idx < 0 || idx >= 12) return true;
            TextObject& t = texts[idx];
            t = TextObject{};
            t.exists = true;
            t.glyph_size = 0;
            t.glyph_capacity = peek_u32(12);
            t.logical_size[0] = 1280; t.logical_size[1] = 720;
            sys_int[0] = 1;
            return true;
        }
        case 0x101: {
            int idx = (int)s32(peek_u32(4));
            if (idx >= 0 && idx < 12) texts[idx].exists = false;
            return true;
        }
        case 0x102: case 0x103: case 0x104: case 0x105: case 0x107: case 0x10c: case 0x10d:
        case 0x10e: case 0x10f: case 0x110: case 0x113: case 0x11a: {
            int idx = (int)s32(peek_u32(4));
            if (idx < 0 || idx >= 12 || !texts[idx].exists) return true;
            TextObject& t = texts[idx];
            int32_t a = s32(peek_u32(8)), b = s32(peek_u32(12)), c = s32(peek_u32(16)), d = s32(peek_u32(20));
            switch (cmd) {
                case 0x102: t.position[0] = a; t.position[1] = b; break;
                case 0x103: t.area[0] = a; t.area[1] = b; t.area[2] = c; t.area[3] = d; t.cursor[0] = a; t.cursor[1] = b; break;
                case 0x104: t.cursor[0] = t.area[0]; t.cursor[1] = t.area[1]; t.content.clear(); t.raw.clear(); t.runs.clear(); t.glyphs.clear(); break;
                case 0x105: if (a > 0) t.glyph_size = a; if (b >= 0) t.spacing[0] = b; if (c >= 0) t.spacing[1] = c; break;
                case 0x107:
                    if (((uint32_t)a & 0xff000000u) == 0) t.color = (uint32_t)a;
                    if (((uint32_t)b & 0xff000000u) == 0) t.decoration_color = (uint32_t)b;
                    break;
                case 0x10c: t.cursor[0] = a; t.cursor[1] = b; break;
                case 0x10d: t.reveal[0] = a; t.reveal[1] = b; break;
                case 0x10e: t.char_delay = a; break;
                case 0x10f: t.decoration = a; break;
                case 0x110: t.layer = a; break;
                case 0x113: t.outline_mode = (uint32_t)a; break;
                default: t.glyph_parameter = (uint32_t)a; break;
            }
            return true;
        }
        case 0x10b: {
            // 直接文本：0x10b(text_slot, string) 在当前笔位 (0x10c) 放置一段文本
            int idx = (int)s32(peek_u32(4));
            uint32_t raw = peek_u32(8);
            std::string bytes;
            try { bytes = resolve_strref(raw); } catch (const std::exception&) { bytes.clear(); }
            if (idx >= 0 && idx < 12 && texts[idx].exists) {
                TextObject& t = texts[idx];
                TextObject::TextRun run;
                run.x = t.cursor[0];
                run.y = t.cursor[1];
                run.raw = bytes;
                t.runs.push_back(std::move(run));
                int cmode = current_text_mode();
                t.cn = (uint8_t)cmode;
                t.content += decode_text_bytes(bytes, cmode);
            }
            return true;
        }
        case 0x114: case 0x115: case 0x116: case 0x117: {
            int idx = (int)s32(peek_u32(4));
            if (idx < 0 || idx >= 12 || !texts[idx].exists) return true;
            TextObject& t = texts[idx];
            uint32_t v = peek_u32(8);
            if (cmd == 0x114) t.ruby = v != 0;
            else if (cmd == 0x115) t.ruby_size = (int)s32(v);
            else if (cmd == 0x116) t.ruby_spacing = (int)s32(v);
            else t.ruby_every_line = v != 0;
            return true;
        }
        case 0x119: {
            // encoded_length: 文本在排版中占用的字节单元数（全角 2 / 半角 1，跳过转义与 ruby 注音）
            uint32_t ref = peek_u32(8);
            std::string bytes;
            try { bytes = resolve_strref(ref); } catch (const std::exception&) { bytes.clear(); }
            int tmode = current_text_mode();
            auto lead = [&](uint8_t b) { return text_lead(b, tmode); };
            uint32_t count = 0;
            size_t i = 0, n = bytes.size();
            while (i < n && bytes[i] != 0) {
                uint8_t b = (uint8_t)bytes[i];
                if (b == '\\') {
                    if (i + 1 >= n) break;
                    uint8_t c = (uint8_t)bytes[i + 1];
                    if (c == 'c' || c == 'n' || c == 't') i += 2;
                    else if (c == 'w') i += (i + 2 < n) ? 3 : 2;
                    else i += 2;
                } else if (b == '{') {
                    ++i;
                    while (i < n && bytes[i] != 0 && bytes[i] != '/') {
                        if (lead((uint8_t)bytes[i]) && i + 1 < n) { count += 2; i += 2; }
                        else ++i;
                    }
                    if (i < n && bytes[i] == '/') ++i;
                    while (i < n && bytes[i] != 0 && bytes[i] != '}') {
                        if (lead((uint8_t)bytes[i]) && i + 1 < n) i += 2; else ++i;
                    }
                    if (i < n && bytes[i] == '}') ++i;
                } else if (lead(b) && i + 1 < n) {
                    count += 2; i += 2;
                } else {
                    count += 1; i += 1;
                }
            }
            sys_int[0] = count;
            if (std::getenv("VG_TRACE_ALL")) std::fprintf(stderr, "[encoded_length] len=%u\n", count);
            return true;
        }
        case 0x112: {
            // measure_layout: 只读排版查询，sys[0]=行数 sys[1]=单行最大字节数 sys[4]=末行字节数
            int idx = (int)s32(peek_u32(4));
            uint32_t ref = peek_u32(8);
            std::string bytes;
            try { bytes = resolve_strref(ref); } catch (const std::exception&) { bytes.clear(); }
            if (idx < 0 || idx >= 12 || !texts[idx].exists) return true;
            const TextObject& t = texts[idx];
            auto lead = [&](uint8_t b) { return text_lead(b, t.cn); };
            uint32_t size = t.glyph_size > 0 ? (uint32_t)t.glyph_size : 27u;
            uint32_t spx = t.spacing[0] > 0 ? (uint32_t)t.spacing[0] : 0u;
            uint32_t ax = (uint32_t)t.area[0];
            uint32_t limit = ax + (uint32_t)t.area[2] - spx - size;
            uint32_t x = (uint32_t)t.cursor[0], line = 0, count = 0, maxc = 0;
            size_t i = 0, n = bytes.size();
            auto no_break = [](uint16_t code) {
                return code == 0x8141 || code == 0x8142 || code == 0x8176 || code == 0x8178;
            };
            while (i < n && bytes[i] != 0) {
                uint8_t b = (uint8_t)bytes[i];
                if (b == '\\') {
                    if (i + 1 >= n) break;
                    uint8_t c = (uint8_t)bytes[i + 1];
                    if (c == 'n') { x = ax; ++line; count = 0; i += 2; }
                    else if (c == 'c' || c == 't') i += 2;
                    else if (c == 'w') i += (i + 2 < n) ? 3 : 2;
                    else i += 2;
                    continue;
                }
                if (b == '{') {
                    if (x >= limit) { x = ax; ++line; count = 0; }
                    ++i;
                    while (i < n && bytes[i] != 0 && bytes[i] != '/') {
                        if (lead((uint8_t)bytes[i]) && i + 1 < n) {
                            x += size + spx; count += 2; if (count > maxc) maxc = count; i += 2;
                        } else ++i;
                    }
                    if (i < n && bytes[i] == '/') ++i;
                    while (i < n && bytes[i] != 0 && bytes[i] != '}') {
                        if (lead((uint8_t)bytes[i]) && i + 1 < n) i += 2; else ++i;
                    }
                    if (i < n && bytes[i] == '}') ++i;
                    continue;
                }
                if (lead(b) && i + 1 < n) {
                    uint16_t code = (uint16_t)((b << 8) | (uint8_t)bytes[i + 1]);
                    if (x >= limit && !no_break(code)) { x = ax; ++line; count = 0; }
                    x += size + spx; count += 2; if (count > maxc) maxc = count; i += 2;
                } else {
                    if (x >= limit) { x = ax; ++line; count = 0; }
                    x += (size >> 1) + spx; count += 1; if (count > maxc) maxc = count; i += 1;
                }
            }
            sys_int[0] = line + 1;
            sys_int[1] = maxc;
            sys_int[4] = count;
            if (std::getenv("VG_TRACE_ALL"))
                std::fprintf(stderr, "[measure_layout] lines=%u max=%u count=%u area=(%d,%d,%d,%d) cursor=(%d,%d)\n",
                             line + 1, maxc, count, t.area[0], t.area[1], t.area[2], t.area[3], t.cursor[0],
                             t.cursor[1]);
            return true;
        }
        default:
            return false;
    }
}

// ---- 定时图像替换（0x2c4..0x2c7，cmvs-rs render/scene/change.rs）----
const Image* Ps2aVm::vm_obj_image(const SceneObject& o) {
    if (o.inline_img.width > 0) return &o.inline_img;
    if (o.has_image && !o.image.empty() && image_fetch_cb) return image_fetch_cb(o.image);
    return nullptr;
}

bool Ps2aVm::image_change_active(int slot) const {
    auto it = image_changes.find(slot);
    return it != image_changes.end() && it->second.active;
}

void Ps2aVm::cancel_image_change(int slot) {
    auto it = image_changes.find(slot);
    if (it == image_changes.end()) return;
    if (it->second.active) {
        auto oit = objects.find(slot);
        if (oit != objects.end() && oit->second.has_draw) oit->second.draw.words[21] = 256;
    }
    image_changes.erase(it);
}

void Ps2aVm::advance_image_changes(uint32_t ms) {
    for (auto& kv : image_changes) {
        ImageChangeState& ch = kv.second;
        if (!ch.active) continue;
        auto it = objects.find(kv.first);
        if (it == objects.end() || !it->second.has_draw) {
            ch = ImageChangeState{};
            continue;
        }
        SceneObject& obj = it->second;
        ch.elapsed += ms;
        if (ch.elapsed >= ch.duration) {
            obj.draw.words[21] = 256;
            ch = ImageChangeState{};
            continue;
        }
        // 旧对象/公共区跟随新对象的 位置/层级/世界坐标（words[8..14)）
        for (int i = 8; i < 14; ++i) {
            ch.previous.draw.words[i] = obj.draw.words[i];
            if (ch.has_common) ch.common.draw.words[i] = obj.draw.words[i];
        }
        uint32_t factor = ch.duration ? (uint32_t)(((uint64_t)ch.elapsed << 8) / ch.duration) : 256u;
        obj.draw.words[21] = factor;
        ch.previous.draw.words[21] = 256u - factor;
        if (ch.has_common) ch.common.draw.words[21] = 256u;
    }
}

// ---- 效果槽（0x2a0 释放 / 0x2a2 落粒子 / 0x2a8 碎片 / 0x2ae 查询，cmvs-rs render/scene/effects/{falling,fragments}.rs）----
void Ps2aVm::FallingEffect::advance(uint32_t delta, const float view[3]) {
    float width = bits_f32(parameters[0]), height = bits_f32(parameters[1]);
    float distance = bits_f32(parameters[3]);
    uint32_t d = delta < 500 ? delta : 500;
    for (auto& p : particles) {
        float x = bits_f32(p.words[1]), y = bits_f32(p.words[2]), z = bits_f32(p.words[3]);
        float speed = bits_f32(p.words[4]);
        y -= (float)d * width / speed;
        if (y <= 0.0f) y += height;
        if (follow) {
            float diff = x - view[0];
            if (std::fabs(diff) > width * 0.5f) x = diff < 0.0f ? width + x : x - width;
            diff = z - view[2];
            if (std::fabs(diff) > width * 0.5f) z = diff < 0.0f ? width + z : z - width;
        }
        float dx = x - view[0], dy = y - view[1], dz = z - view[2];
        float dist = std::sqrt(dy * dy + dx * dx + dz * dz);
        if (dist > distance) {
            float excess = dist - distance;
            p.opacity = excess <= 1.0f ? (uint32_t)(int32_t)((1.0f - excess) * 255.0f) : 0u;
        } else if (y < 0.5f) {
            int32_t v = (int32_t)(y * 510.0f);
            p.opacity = (uint32_t)std::max(0, std::min(255, v));
        } else {
            p.opacity = 255;
        }
        p.words[1] = f32_bits(x);
        p.words[2] = f32_bits(y);
        p.words[3] = f32_bits(z);
    }
}

void Ps2aVm::FragmentEffect::advance(uint32_t delta) {
    elapsed = elapsed + delta;
    bool running = false;
    for (auto& f : fragments) {
        uint32_t* w = f.words;
        if (elapsed < w[2]) {
            running = true;
            continue;
        }
        uint32_t time = elapsed - w[2];
        float drift = bits_f32(w[7]) + bits_f32(w[8]);
        w[7] = f32_bits(drift);
        float dist = (float)time / bits_f32(w[6]);
        int32_t y = (int32_t)w[4] + (int32_t)dist;
        ObjDrawState& draw = f.object.draw;
        draw.words[8] = w[3] + (uint32_t)(int32_t)drift;
        draw.words[9] = (uint32_t)y;
        draw.words[20] = (360u * time / 10000u % 360u) * 100u;
        float ratio = (float)time / 7500.0f;
        if (ratio < 0.0f) ratio = 0.0f;
        if (ratio > 1.0f) ratio = 1.0f;
        float scale = 1.0f - ratio;
        draw.words[18] = f32_bits(scale);
        draw.words[19] = f32_bits(scale);
        running = running || y <= (int32_t)pool.logical_size[1] + 32;
    }
    if (!running) complete = true;
}

bool Ps2aVm::effect_slot_used(int slot) const {
    return (slot >= 0 && slot < 4) && (falling_effects[slot].exists || fragment_effects[slot].exists);
}

void Ps2aVm::release_effect_slot(int slot) {
    if (slot < 0 || slot >= 4) return;
    if (std::getenv("VG_TRACE_FLAGS") && (falling_effects[slot].exists || fragment_effects[slot].exists))
        std::fprintf(stderr, "[fx release] frame=%d sys=%llu slot=%d falling=%d fragment=%d\n", g_vg_frame,
                     (unsigned long long)sys_calls, slot, (int)falling_effects[slot].exists,
                     (int)fragment_effects[slot].exists);
    falling_effects[slot] = FallingEffect{};
    fragment_effects[slot] = FragmentEffect{};
}

void Ps2aVm::advance_effects(uint32_t ms) {
    float view[3] = {bits_f32(view_words[0]), bits_f32(view_words[1]), bits_f32(view_words[2])};
    for (int s = 0; s < 4; ++s) {
        if (falling_effects[s].exists) falling_effects[s].advance(ms, view);
        if (fragment_effects[s].exists) fragment_effects[s].advance(ms);
    }
}

// ---- 3D 世界坐标运动（0x289/0x28a，cmvs-rs render/scene/world_motion.rs 现代路径）----
void WorldMotion::advance(uint32_t delta, uint32_t* words) {
    if (!active) return;
    elapsed += delta < 200 ? delta : 200;
    auto to_hundredths = [](double v) -> float {
        double scaled = v * 100.0;
        int32_t iv = (scaled >= -2147483648.0 && scaled < 2147483648.0) ? (int32_t)scaled : INT32_MIN;
        return (float)iv / 100.0f;
    };
    if (duration > elapsed) {
        float base[3], target[3];
        for (int i = 0; i < 3; ++i) {
            base[i] = bits_f32(this->base[i]);
            target[i] = bits_f32(xyz[i]);
        }
        float et = (float)elapsed, dt = (float)duration;
        uint32_t low = mode & 0xff;
        auto setf = [&](int idx, float v) { words[11 + idx] = f32_bits(v); };
        // 正弦摆动类（Y 半圈/整圈、X 整圈；旧式 0x20/0x21/0x30/0x40 也一并支持）
        if (low == 0x20 || low == 0x21 || low == 0x30 || low == 0x40) {
            double amplitude = low == 0x20 ? 1.0 : (low == 0x21 ? 0.25 : (double)(mode >> 16) / 100.0);
            double turn = low == 0x40 ? 360.0 : 180.0;
            double degrees = (double)(elapsed % duration) * turn / (double)duration;
            double radians = degrees / 180.0 * 3.14159265358979323846;
            float offset = to_hundredths(std::sin(radians) * amplitude);
            setf(0, base[0]);
            if (low == 0x40) {
                setf(0, base[0] + offset);
                setf(1, base[1]);
                setf(2, base[2]);
                return;
            }
            setf(1, low == 0x30 ? base[1] - offset : base[1] + offset);
            setf(2, base[2]);
            return;
        }
        if (low == 0x22 || low == 0x31 || low == 0x38 || low == 0x39 || low == 0x41 || low == 0x48) {
            bool single = (low == 0x22 || low == 0x31 || low == 0x41);
            uint32_t phase = single ? (elapsed % duration)
                                    : ((uint32_t)(elapsed * (mode >> 28)) % duration);
            double turn = (low == 0x41 || low == 0x48) ? 360.0 : 180.0;
            double degrees = (double)phase * turn / (double)duration;
            double radians = degrees / 180.0 * 3.14159265358979323846;
            double amplitude = single ? (double)(mode >> 16) / 100.0
                                      : (double)((mode >> 16) & 0xfff) / 100.0;
            float offset = to_hundredths(std::sin(radians) * amplitude);
            if (low == 0x48) {
                setf(0, base[0] + offset);
                setf(1, base[1]);
                setf(2, base[2]);
                return;
            }
            setf(0, base[0]);
            setf(1, low == 0x38 ? base[1] - offset : base[1] + offset);
            setf(2, base[2]);
            return;
        }
        for (int i = 0; i < 3; ++i) {
            float b = base[i], t = target[i];
            if (low == 1) {  // 绝对二次缓出：target - (target-base)*(1-t)^2
                double remaining = 1.0 - (double)et / (double)dt;
                double scaled = (double)(t - b) * (remaining * remaining) * 100.0;
                int32_t iv = (scaled >= -2147483648.0 && scaled < 2147483648.0) ? (int32_t)scaled : INT32_MIN;
                setf(i, t - (float)iv / 100.0f);
                continue;
            }
            // 线性（0x8000 为相对位移）
            double stepv = (mode & 0x8000u) ? ((double)et * (double)t / (double)dt)
                                            : ((double)(t - b) * (double)et / (double)dt);
            setf(i, to_hundredths(stepv) + b);
        }
        return;
    }
    for (int i = 0; i < 3; ++i) words[11 + i] = xyz[i];
    active = false;
}

void Ps2aVm::start_world_motion(SceneObject& obj, const uint32_t xyz[3], uint32_t mode, uint32_t duration) {
    if (!obj.has_draw) return;
    WorldMotion& m = obj.world_motion;
    m = WorldMotion{};
    for (int i = 0; i < 3; ++i) {
        m.base[i] = obj.draw.words[11 + i];
        m.xyz[i] = xyz[i];
    }
    m.mode = mode;
    m.duration = duration;
    m.elapsed = 0;
    if (duration == 0) {
        for (int i = 0; i < 3; ++i) obj.draw.words[11 + i] = xyz[i];
        return;
    }
    m.active = true;
}

void Ps2aVm::advance_world_motions(uint32_t ms) {
    for (auto& kv : objects) {
        SceneObject& o = kv.second;
        if (o.world_motion.active && o.has_draw) o.world_motion.advance(ms, o.draw.words);
    }
}

// 0x287 序列镜头运动（cmvs-rs CameraHost::sequence_move）：mode 0 线性 / 1 缓出；finish 或时长 0 直接到位
void Ps2aVm::camera_sequence_move(const uint32_t xyz[3], uint32_t mode, uint32_t duration, bool finish) {
    Camera& c = cameras[0];
    auto q = [](uint32_t bits) { return f32_bits(hundredths(bits_f32(bits))); };
    uint32_t target[3] = {q(xyz[0]), q(xyz[1]), q(xyz[2])};
    if (finish || duration == 0) {
        for (int i = 0; i < 3; ++i) c.words[1 + i] = target[i];
        return;
    }
    uint32_t m = mode > 1 ? 1u : mode;
    c.words[22] = m * 0x00010101u;
    for (int i = 0; i < 3; ++i) c.words[23 + i] = target[i];
    for (int i = 0; i < 3; ++i) c.words[26 + i] = c.words[12 + i];
    c.words[29] = duration;
    for (int i = 0; i < 3; ++i) c.words[30 + i] = c.words[1 + i];
    for (int i = 0; i < 3; ++i) c.words[33 + i] = c.words[12 + i];
    c.words[36] = 0;
    c.words[21] = 1;
}

void Ps2aVm::run_sequence(bool finish) {
    if (!seq_active || seq_index >= seq_count) return;
    while (seq_index < seq_count) {
        SeqEntry& e = seq_entries[seq_index];
        if (e.type == 0) {  // wait
            if (!finish) {
                uint32_t elapsed = seq_clock - seq_start - seq_waited;
                if (elapsed < e.duration) return;
                seq_waited += e.duration;
            }
        } else if (e.type == 4) {  // replace scene image
            auto it = objects.find((int)e.args[0]);
            if (it != objects.end() && !e.name.empty()) {
                it->second.image = e.name;
                it->second.has_image = true;
                it->second.inline_img = Image{};
            }
        } else if (e.type == 5) {  // replace message window child image
            if (e.args[0] < 8 && windows[e.args[0]].exists && !e.name.empty()) {
                auto it = windows[e.args[0]].object.children.find((uint16_t)(seq_index + 1));
                (void)it;
            }
        } else if (e.type == 1) {  // camera motion（0x287）：立即提交镜头运动，由 advance_move 逐帧插值
            camera_sequence_move(&e.args[1], e.args[0], e.duration, finish);
        } else if (e.type == 2 || e.type == 3) {  // world motion（0x289 快进吸附 / 0x28a 动画）
            auto it = objects.find((int)e.args[0]);
            if (it != objects.end() && it->second.has_draw) {
                if (finish) {
                    if (e.type == 2) {  // 0x289 快速完成：停止并吸附到目标 XYZ
                        for (int i = 0; i < 3; ++i) it->second.draw.words[11 + i] = e.args[1 + i];
                        it->second.world_motion.active = false;
                    }
                    // 0x28a 快速完成：不改动（由运动自身收尾）
                } else {
                    start_world_motion(it->second, &e.args[1], e.mode, e.duration);
                }
            }
        }
        ++seq_index;
    }
    seq_active = 0;
}

void Ps2aVm::advance_sequence(uint32_t ms) {
    seq_clock += ms;
    if (seq_active) run_sequence(false);
}

void Ps2aVm::finish_mask(int channel) {
    if (channel < 0 || channel >= 2) return;
    if (std::getenv("VG_TRACE_MASK"))
        std::fprintf(stderr, "[finish_mask] frame=%d ch=%d exists=%d put=%d slot=%d elapsed=%u dur=%u\n", (int)g_vg_frame, channel,
                     (int)masks[channel].exists, (int)masks[channel].put, masks[channel].slot, masks[channel].elapsed, masks[channel].duration);
    if (masks[channel].exists && !masks[channel].put) {
        auto it = objects.find(masks[channel].slot);
        if (it != objects.end()) objects.erase(it);
    }
    masks[channel] = MaskTransition{};
}

void Ps2aVm::finish_strip() {
    if (!strip.exists) return;
    if (strip.mode < 10) {
        strip.cover = true;
        strip.exists = false;
    } else {
        strip = StripWipe{};
    }
    strip_wait = false;
}

void Ps2aVm::advance_strip(uint32_t ms) {
    if (!strip.exists || strip.finished) return;
    uint64_t next = (uint64_t)strip.elapsed + ms;
    if (next >= strip.duration) {
        strip.elapsed = strip.duration;
        finish_strip();
        return;
    }
    strip.elapsed = (uint32_t)next;
    uint32_t count = (uint32_t)strip.strips.size();
    uint64_t progress = (uint64_t)strip.elapsed * (uint64_t)(count + strip.size) / strip.duration;
    for (uint32_t i = 0; i < count; ++i) {
        if (progress <= i) continue;
        uint32_t n = (uint32_t)std::min<uint64_t>(progress - i, strip.size);
        StripWipe::Strip& st = strip.strips[i];
        if (strip.mode == 0) {
            st.sz[0] = n; st.sz[1] = 720;
        } else if (strip.mode == 2) {
            st.sz[0] = 1280; st.sz[1] = n;
        } else if (strip.mode == 10) {
            st.sz[0] = strip.size - n; st.sz[1] = 720;
            st.pos[0] = st.base[0] + n; st.pos[1] = st.base[1];
        } else {
            st.sz[0] = 1280; st.sz[1] = strip.size - n;
            st.pos[0] = st.base[0]; st.pos[1] = st.base[1] + n;
        }
    }
}

void Ps2aVm::advance_masks(uint32_t ms) {
    for (int ch = 0; ch < 2; ++ch) {
        MaskTransition& m = masks[ch];
        if (!m.exists) continue;
        uint64_t next = (uint64_t)m.elapsed + ms;
        if (next >= m.duration) {
            finish_mask(ch);
            if (mask_wait == ch) mask_wait = -1;
        } else {
            m.elapsed = (uint32_t)next;
        }
    }
}

void Ps2aVm::apply_movie_frame(SceneMovie& m, const std::vector<uint8_t>& rgba, int w, int h) {
    auto it = objects.find(m.object_slot);
    if (it == objects.end() || w <= 0 || h <= 0) return;
    SceneObject& o = it->second;
    o.inline_img.width = w;
    o.inline_img.height = h;
    o.inline_img.has_alpha = m.index.alpha;
    size_t n = (size_t)w * (size_t)h;
    if (rgba.size() < n * 4) return;
    o.inline_img.bgra.resize(n * 4);
    for (size_t i = 0; i < n; ++i) {
        o.inline_img.bgra[i * 4 + 0] = rgba[i * 4 + 2];
        o.inline_img.bgra[i * 4 + 1] = rgba[i * 4 + 1];
        o.inline_img.bgra[i * 4 + 2] = rgba[i * 4 + 0];
        o.inline_img.bgra[i * 4 + 3] = m.index.alpha ? rgba[i * 4 + 3] : 255;
    }
    if (o.has_draw) {
        o.draw.words[4] = (uint32_t)w;
        o.draw.words[5] = (uint32_t)h;
    }
}

void Ps2aVm::advance_movies(uint32_t ms) {
    movie_clock_ms += ms;
    for (int s = 0; s < 3; ++s) {
        SceneMovie& m = scene_movies[s];
        if (!m.exists || !m.active || m.paused) continue;
        uint32_t rate = m.index.rate, rt = m.index.rate_time;
        if (!rate || !rt) continue;
        m.elapsed += std::min<uint32_t>(ms, 1000u);
        uint64_t steps = (uint64_t)m.elapsed * rate / 1000 / rt;
        if (steps > 65536) steps = 65536;
        m.elapsed -= (uint32_t)((uint64_t)1000 * steps * rt / rate);
        uint32_t target = m.frame;
        for (uint64_t i = 0; i < steps; ++i) {
            SceneMovieSegment& seg = m.segments[m.current & 15];
            if (target < seg.end) {
                target++;
            } else if (m.pending >= 0 && m.pending < 16) {
                m.current = m.pending;
                m.pending = -1;
                uint32_t st = m.segments[m.current].start;
                target = (st == 0xffffffffu || st == target) ? target + 1 : st;
            } else if (seg.looping) {
                target = seg.start;
            } else {
                m.active = false;
                m.paused = true;
                break;
            }
        }
        if (target != m.frame) {
            m.frame = target;
            std::vector<uint8_t> rgba;
            std::string err;
            if (m.index.decode_frame(m.data.data(), m.data.size(), target, rgba, &err))
                apply_movie_frame(m, rgba, (int)m.index.width, (int)m.index.height);
        }
    }
    if (full_movie.active && full_movie.index.rate && full_movie.index.rate_time) {
        full_movie.elapsed += ms;
        uint32_t rate = full_movie.index.rate, rt = full_movie.index.rate_time;
        uint64_t t64 = (uint64_t)full_movie.elapsed * rate / 1000 / rt;
        uint32_t target = t64 > 0xffffffffull ? 0xffffffffu : (uint32_t)t64;
        if (target >= full_movie.index.max_sequence) {
            full_movie.active = false;
        } else if (target > full_movie.frame) {
            std::vector<uint8_t> rgba;
            std::string err;
            if (full_movie.index.decode_frame(full_movie.data.data(), full_movie.data.size(), target, rgba, &err)) {
                full_movie.frame = target;
                full_movie.rgba = std::move(rgba);
                full_movie.w = (int)full_movie.index.width;
                full_movie.h = (int)full_movie.index.height;
            } else {
                full_movie.frame = target;
            }
        }
    }
}

namespace {
int pos_sine(int32_t angle, int32_t amplitude) {
    double radians = angle == 0 ? 0.0 : (double)angle / 18000.0 * 3.14159265358979323846;
    return (int)(std::sin(radians) * (double)amplitude);
}
}  // namespace

void PositionMotion::start_at(const ObjDrawState& d, uint32_t key) {
    base[0] = (int16_t)(d.words[8] & 0xffff);
    base[1] = (int16_t)(d.words[9] & 0xffff);
    start = key;
    current = key;
    elapsed = 0;
    playing = true;
}

void PositionMotion::advance(uint32_t delta, ObjDrawState& d) {
    if (!playing) return;
    elapsed += std::min<uint32_t>(delta, 200);
    if (current >= 16) { playing = false; return; }
    PositionKey k = keys[current];
    if (k.duration > elapsed) {
        int32_t base_i[2] = {base[0], base[1]};
        int32_t target[2] = {k.xy[0], k.xy[1]};
        int32_t duration = (int32_t)k.duration;
        int32_t res[2];
        uint32_t mode = k.mode & 0xffu;
        if (mode == 0) {
            for (int i = 0; i < 2; ++i) {
                int32_t dist = (k.mode & 0x8000u) ? target[i] : (target[i] - base_i[i]);
                res[i] = base_i[i] + (int32_t)((uint32_t)elapsed * (uint32_t)dist) / duration;
            }
        } else if (mode == 1) {
            int32_t angle = (int32_t)((uint32_t)elapsed * 9000u) / duration;
            for (int i = 0; i < 2; ++i) res[i] = base_i[i] + pos_sine(angle, target[i] - base_i[i]);
        } else {
            int32_t angle = (int32_t)((uint32_t)elapsed * 18000u) / duration;
            int32_t y = pos_sine(angle, (int32_t)((k.mode >> 16) & 255u));
            int32_t x = mode == 0x21 ? pos_sine(angle, (int32_t)((k.mode >> 24) & 255u)) : 0;
            res[0] = base_i[0] + x;
            res[1] = base_i[1] + y;
        }
        d.words[8] = (uint32_t)res[0];
        d.words[9] = (uint32_t)res[1];
        return;
    }
    for (int guard = 0; guard < 32; ++guard) {
        k = keys[current];
        base[0] = k.xy[0];
        base[1] = k.xy[1];
        d.words[8] = (uint32_t)(int32_t)k.xy[0];
        d.words[9] = (uint32_t)(int32_t)k.xy[1];
        if (k.next < 0) { playing = false; return; }
        elapsed -= k.duration;
        current = (uint32_t)k.next;
        if (current >= 16) { playing = false; return; }
        if (keys[current].duration > elapsed) return;
    }
}

namespace {
void gesture_measure(int from_x, int from_y, int to_x, int to_y, int& angle_out, int& dist_out) {
    int64_t dx = (int64_t)to_x * 100 - (int64_t)from_x * 100;
    int64_t dy = (int64_t)to_y * 100 - (int64_t)from_y * 100;
    double theta = std::atan2((double)dy, (double)dx);
    int angle = (int)(theta / 3.14159265358979323846 * -180.0);
    if (angle < 0) angle += 360;
    angle = 360 - angle;
    if (angle == 360) angle = 0;
    int distance;
    if (dx != 0) distance = (int)((double)dx / std::cos(theta));
    else distance = (int)std::llabs(dy);
    angle_out = (std::abs(angle) + 135) % 360;
    dist_out = distance / 100;
}
}  // namespace

void Ps2aVm::gesture_reset() {
    for (auto& v : gesture_f) v = 0;
    gesture_f[32] = 64;
    gesture_f[36] = 90;
    gesture_f[40] = 4;
    gesture_f[96] = 700;
    gesture_f[112] = 1500;
    gesture_f[116] = 1;
    gesture_f[44] = (uint32_t)-1;
    gesture_f[88] = (uint32_t)-1;
    gesture_f[172] = (uint32_t)-1;
    for (int i = 0; i < 4; ++i) mouse_pressed[i] = mouse_held[i] = mouse_released[i] = false;
}

void Ps2aVm::gesture_reset_tracking() {
    gesture_f[44] = (uint32_t)-1;
    gesture_f[88] = (uint32_t)-1;
    gesture_f[172] = (uint32_t)-1;
    for (int off : {48, 52, 72, 76, 80, 84, 92, 108, 120, 180, 184}) gesture_f[off] = 0;
}

void Ps2aVm::gesture_idle() {
    gesture_f[44] = (uint32_t)-1;
    for (int off : {48, 52, 72, 76, 84, 92, 120}) gesture_f[off] = 0;
    gesture_f[88] = (uint32_t)-1;
}

void Ps2aVm::gesture_clear_edges(bool all) {
    if (all) for (int i = 0; i < 4; ++i) mouse_released[i] = false;
    for (int i = 0; i < 4; ++i) mouse_pressed[i] = false;
    input_released_set.clear();
    input_pressed_set.clear();
}

void Ps2aVm::gesture_track(int side, int wheel, int previous, uint32_t now) {
    int active = side == 0 ? 48 : 52;
    int wheel_hold = side == 0 ? 72 : 76;
    int anchor = side == 0 ? 56 : 64;
    int base = side == 0 ? 0 : 4;
    bool pressed = mouse_pressed[side], held = mouse_held[side], released = mouse_released[side];
    int px = pointer[0], py = pointer[1];
    auto gf = [&](int i) -> int32_t { return (int32_t)gesture_f[i]; };
    auto gs = [&](int i, int32_t v) { gesture_f[i] = (uint32_t)v; };
    if (gf(active) == 0) {
        if (pressed) {
            gs(anchor, px); gs(anchor + 4, py);
            gs(44, -1); gs(active, 1); gs(92, (int32_t)now);
            gs(100, px); gs(104, py); gs(108, (int32_t)now);
        }
        return;
    }
    if (gf(wheel_hold) == 0 && wheel != 0) gs(wheel_hold, 1);
    if (gf(wheel_hold) != 0) {
        if (released) {
            gesture_clear_edges(true);
            gs(44, -1); gs(active, 0); gs(wheel_hold, 0);
        } else if (held) {
            gs(80, wheel);
            gesture_clear_edges(false);
        } else {
            gs(44, -1); gs(active, 0); gs(wheel_hold, 0); gs(80, 0);
        }
    } else if (released) {
        int angle = 0, distance = 0;
        gesture_measure(gf(anchor), gf(anchor + 4), px, py, angle, distance);
        if (distance < gf(32)) {
            if (previous >= 0) gesture_clear_edges(true);
        } else {
            int dir = angle / 90;
            if (dir < 0) dir = 0;
            if (dir > 3) dir = 3;
            gs(44, dir + base);
            gesture_clear_edges(true);
        }
        gs(active, 0);
    } else if (!held) {
        gs(44, -1); gs(active, 0);
    }
}

void Ps2aVm::gesture_frame(uint32_t now) {
    auto gf = [&](int i) -> int32_t { return (int32_t)gesture_f[i]; };
    auto gs = [&](int i, int32_t v) { gesture_f[i] = (uint32_t)v; };
    gs(44, -1);
    if (gf(4) != 0) return;  // mode 1/2（区域拖拽/未建模）暂不处理
    int previous = gf(88);
    gs(80, 0);
    gs(88, -1);
    if (gf(0) == 0) { gesture_idle(); return; }
    int wheel = mouse_released[2] ? 1 : (mouse_released[3] ? -1 : 0);
    if (gf(84) == 0 && ((mouse_held[0] ? 1 : 0) + (mouse_held[1] ? 1 : 0)) >= 2) gs(84, 1);
    if (gf(84) != 0) {
        int held = mouse_held[0] ? 1 : 0;
        if (mouse_released[0]) gesture_clear_edges(true);
        held += mouse_held[1] ? 1 : 0;
        if (mouse_released[1]) gesture_clear_edges(true);
        if (wheel != 0) gesture_clear_edges(true);
        if (held == 0) gs(84, 0);
    }
    if (gf(8) == 0 || gf(12) == 0 || gf(16) == 0 || gf(20) == 0) { gesture_idle(); return; }
    if (gf(24) != 0) gesture_track(0, wheel, previous, now);
    if (gf(28) != 0) gesture_track(1, wheel, previous, now);
    bool tracking = gf(48) != 0 || gf(52) != 0;
    if (tracking) {
        int x = pointer[0], y = pointer[1];
        if (std::abs(x - gf(100)) >= 3 || std::abs(y - gf(104)) >= 3) {
            gs(100, x); gs(104, y); gs(108, (int32_t)now);
        }
        if ((uint32_t)(now - (uint32_t)gf(108)) >= (uint32_t)gf(112)) {
            for (int pair = 0; pair < 2; ++pair) {
                int active = pair == 0 ? 48 : 52, anchor = pair == 0 ? 56 : 64;
                if (gf(active) != 0) { gs(anchor, x); gs(anchor + 4, y); gs(44, -1); }
            }
            gs(100, y); gs(104, y); gs(108, (int32_t)now);
        }
    }
    if (gf(84) == 0 && tracking && (uint32_t)(now - (uint32_t)gf(92)) >= (uint32_t)gf(96)) {
        struct Side { int active, wheel_hold, anchor, plain, wheeled, base; };
        const Side sides[2] = {{48, 72, 56, 98, 20, 0}, {52, 76, 64, 99, 21, 4}};
        for (const Side& sd : sides) {
            if (gf(sd.active) == 0) continue;
            gs(88, sd.plain);
            if (gf(sd.wheel_hold) != 0) {
                gs(88, sd.wheeled);
            } else {
                int angle = 0, distance = 0;
                gesture_measure(gf(sd.anchor), gf(sd.anchor + 4), pointer[0], pointer[1], angle, distance);
                if (distance >= gf(32)) {
                    int dir = angle / 90 + sd.base;
                    if (dir < sd.base) dir = sd.base;
                    if (dir > sd.base + 3) dir = sd.base + 3;
                    gs(88, dir);
                }
            }
        }
    } else {
        gs(88, -1);
    }
}

bool Ps2aVm::handle_gesture_cmd(uint16_t cmd, int nargs) {
    (void)nargs;
    auto gf = [&](int i) -> int32_t { return (int32_t)gesture_f[i]; };
    auto gs = [&](int i, int32_t v) { gesture_f[i] = (uint32_t)v; };
    if (cmd == 0x367) { gs(172, -1); return true; }
    if (cmd == 0x368) {
        sys_int[0] = (uint32_t)gf(172);
        sys_int[4] = (uint32_t)gf(168);
        sys_int[5] = (uint32_t)gf(164);
        sys_int[6] = (uint32_t)gf(176);
        return true;
    }
    if (cmd == 0x360) {
        sys_int[0] = (uint32_t)gf(88);
        return true;
    }
    if (cmd == 0x353) {
        sys_int[0] = (uint32_t)gf(44);
        return true;
    }
    if (cmd == 0x359) {
        int first = gf(72), second = gf(76);
        if ((first != 0) == (second != 0)) gs(80, 0);
        sys_int[0] = (uint32_t)gf(80);
        sys_int[4] = second != 0 ? 1u : 0u;
        return true;
    }
    if (cmd == 0x365) {
        bool active = gf(120) != 0;
        sys_int[0] = active ? 1u : 0u;
        if (active) {
            sys_int[1] = (uint32_t)gf(124);
            sys_int[2] = (uint32_t)gf(128);
            sys_int[4] = (uint32_t)gf(100);
            sys_int[5] = (uint32_t)gf(104);
        }
        sys_int[6] = (uint32_t)gf(176);
        return true;
    }
    if (cmd == 0x366) {
        uint32_t slot = peek_u32(4);
        uint32_t enabled = peek_u32(8);
        if (slot < 6) {
            int base = 188 + (int)slot * 20;
            gs(base, enabled != 0 ? 1 : 0);
            gs(base + 4, (int32_t)peek_u32(12));
            gs(base + 8, (int32_t)peek_u32(16));
            gs(base + 12, (int32_t)peek_u32(20));
            gs(base + 16, (int32_t)peek_u32(24));
        }
        return true;
    }
    uint32_t a = peek_u32(4);
    uint32_t b = (cmd == 0x351) ? peek_u32(8) : 0;
    switch (cmd) {
        case 0x350: gs(0, a != 0 ? 1 : 0); gesture_reset_tracking(); break;
        case 0x351: gs(24, a != 0 ? 1 : 0); gs(28, b != 0 ? 1 : 0); gesture_reset_tracking(); break;
        case 0x352: gs(8, a != 0 ? 1 : 0); gesture_reset_tracking(); break;
        case 0x356: gs(12, a != 0 ? 1 : 0); gesture_reset_tracking(); break;
        case 0x357: gs(16, a != 0 ? 1 : 0); gesture_reset_tracking(); break;
        case 0x358: gs(20, a != 0 ? 1 : 0); gesture_reset_tracking(); break;
        case 0x35a: if (a >= 1 && a <= 90) gs(36, (int32_t)a); break;
        case 0x35b: if ((int32_t)a >= 0) gs(32, (int32_t)a); break;
        case 0x362: sys_int[0] = (a == 1 && gf(88) >= 0) ? 1u : 0u; break;
        case 0x364: gs(4, (int32_t)a); gesture_reset_tracking(); break;
        default: return false;
    }
    return true;
}

void Ps2aVm::advance_animations(uint32_t delta) {
    for (auto& kv : objects) {
        SceneObject& o = kv.second;
        if (o.has_draw) {
            if (o.anim.playing) o.anim.advance(delta, o.draw);
            if (o.opacity.exists) o.opacity.advance(delta, o.draw);
            if (o.pos_motion.playing) o.pos_motion.advance(delta, o.draw);
        }
        for (auto& ck : o.children) {
            SceneObject& c = ck.second;
            if (c.has_draw) {
                if (c.anim.playing) c.anim.advance(delta, c.draw);
                if (c.opacity.exists) c.opacity.advance(delta, c.draw);
                if (c.pos_motion.playing) c.pos_motion.advance(delta, c.draw);
            }
        }
    }
    for (auto& win : windows) {
        if (!win.exists) continue;
        auto adv = [delta](SceneObject& o) {
            if (o.has_draw) {
                if (o.anim.playing) o.anim.advance(delta, o.draw);
                if (o.opacity.exists) o.opacity.advance(delta, o.draw);
            }
        };
        adv(win.object);
        for (auto& ck : win.object.children) adv(ck.second);
    }
}

int Ps2aVm::handle_input_query(uint16_t cmd) {
    int action = action_of(cmd);
    if (action < 0) action = 0;
    ++input_polls;
    if (auto_click && input_polls % 40 == 0) {
        input_released_set.insert(0);
        input_released_set.insert(20);
    }
    sys_int[0] = input_released_set.count(action) ? 1 : 0;
    sys_int[4] = input_held_set.count(action) ? 1 : 0;
    return 0;
}

void Ps2aVm::handle_input_consume(uint16_t cmd) {
    int action = action_of((uint16_t)(cmd - 1));
    if (action >= 0) {
        if (std::getenv("VG_TRACE_FLAGS"))
            std::fprintf(stderr, "[consume] action=%d slot=%d pc=%#x\n", action, slot, pc);
        input_released_set.erase(action);
        input_pressed_set.erase(action);
    }
}

bool Ps2aVm::has_enabled_button() const {
    for (const auto& g : button_groups) {
        if (!g.exists) continue;
        for (const auto& b : g.buttons)
            if (b.enabled) return true;
    }
    return false;
}

// ---- 选择支按钮组（cmvs-rs runtime/buttons.rs） ----
void Ps2aVm::apply_button_image(const ButtonGroup& g, int button_index, int state, bool show) {
    if (button_index < 0 || button_index >= (int)g.buttons.size()) return;
    if (state < 0 || state > 3) return;
    const ButtonImage& im = g.buttons[button_index].images[state];
    auto oit = objects.find(g.object);
    if (oit == objects.end()) return;
    auto cit = oit->second.children.find(im.child);
    if (cit == oit->second.children.end()) return;
    SceneObject& ch = cit->second;
    if (!ch.has_draw) return;
    for (int i = 0; i < 4; ++i) ch.draw.words[2 + i] = (uint32_t)(int32_t)im.crop[i];
    for (int i = 0; i < 2; ++i) ch.draw.words[6 + i] = (uint32_t)(int32_t)im.origin[i];
    if (show) ch.shown = true;
}

bool Ps2aVm::handle_buttons(uint16_t cmd, int nargs) {
    (void)nargs;
    if (cmd == 0x87) {
        button_merged_states = peek_u32(4) != 0;
        return true;
    }
    auto slot_of = [](uint32_t raw) -> int {
        int s = (int)s32(raw);
        return (s >= 0 && s < 6) ? s : -1;
    };
    int slot = slot_of(peek_u32(4));
    if (slot < 0) fail("button group slot outside 0..5");
    if (cmd == 0x210 || cmd == 0x21b) {
        int obj = (int)s32(peek_u32(8));
        if (!objects.count(obj)) fail("button group needs an existing scene object");
        button_groups[slot] = ButtonGroup{};
        button_groups[slot].exists = true;
        button_groups[slot].object = obj;
        return true;
    }
    if (cmd == 0x211) {
        if (std::getenv("VG_TRACE_CHOICE") && button_groups[slot].exists && !button_groups[slot].buttons.empty())
            std::fprintf(stderr, "[choice] release sys=%llu slot=%d n=%zu current=%d\n", (unsigned long long)sys_calls, slot,
                         button_groups[slot].buttons.size(), button_groups[slot].current);
        button_groups[slot] = ButtonGroup{};
        return true;
    }
    ButtonGroup& g = button_groups[slot];
    if (!g.exists) fail("button group slot is empty");
    if (cmd == 0x215) {
        // 显示按钮：启用按钮用状态 0，禁用按钮用状态 3
        g.current = -1;
        for (int i = 0; i < (int)g.buttons.size(); ++i)
            apply_button_image(g, i, g.buttons[i].enabled ? 0 : 3, true);
        return true;
    }
    uint32_t id = peek_u32(8);
    if (cmd == 0x212) {
        if (g.buttons.size() >= 1024) fail("button count exceeds research limit");
        ChoiceButton b;
        b.id = id;
        if (!g.buttons.empty()) {
            g.buttons.back().links[1] = (int32_t)id;
            b.links[0] = (int32_t)g.buttons.back().id;
        }
        g.buttons.push_back(b);
        sys_int[0] = 1;
        return true;
    }
    ChoiceButton* btn = nullptr;
    for (auto& b : g.buttons)
        if (b.id == id) { btn = &b; break; }
    if (!btn) return true;  // 未知 id 静默忽略
    if (cmd == 0x213) {
        for (int i = 0; i < 4; ++i) btn->rect[i] = s32(peek_u32(12 + i * 4));
        if (std::getenv("VG_TRACE_CHOICE"))
            std::fprintf(stderr, "[choice] rect sys=%llu slot=%d id=%u rect=(%d,%d,%d,%d)\n", (unsigned long long)sys_calls, slot,
                         btn->id, btn->rect[0], btn->rect[1], btn->rect[2], btn->rect[3]);
        return true;
    }
    if (cmd == 0x214) {
        // (slot, id, state, child, crop x,y,w,h, origin x,y)
        int state = (int)s32(peek_u32(12));
        ButtonImage im;
        im.child = (int)s32(peek_u32(16));
        for (int i = 0; i < 4; ++i) im.crop[i] = (int16_t)s32(peek_u32(20 + i * 4));
        for (int i = 0; i < 2; ++i) im.origin[i] = (int16_t)s32(peek_u32(36 + i * 4));
        std::vector<int> records;
        if (state == 0) records = {0};
        else if (state == 1) records = button_merged_states ? std::vector<int>{1, 2} : std::vector<int>{1};
        else if (state == 2) records = button_merged_states ? std::vector<int>{3} : std::vector<int>{2};
        else if (state == 3) records = button_merged_states ? std::vector<int>{} : std::vector<int>{3};
        for (int r : records) btn->images[r] = im;
        return true;
    }
    return false;
}

bool Ps2aVm::handle_button_input(uint16_t cmd, int nargs) {
    (void)nargs;
    auto slot_of = [](uint32_t raw) -> int {
        int s = (int)s32(raw);
        return (s >= 0 && s < 6) ? s : -1;
    };
    int slot = slot_of(peek_u32(4));
    if (slot < 0 || !button_groups[slot].exists) fail("button group slot is empty or outside 0..5");
    ButtonGroup& g = button_groups[slot];
    if (cmd == 0x21a) {
        // 按 id 选中按钮（可选把指针吸到按钮中心）
        uint32_t id = peek_u32(8);
        bool warp = peek_u32(12) != 0;
        int target = -1;
        for (int i = 0; i < (int)g.buttons.size(); ++i)
            if (g.buttons[i].id == id && g.buttons[i].enabled) { target = i; break; }
        if (target >= 0) {
            const auto& b = g.buttons[target];
            int x = b.rect[0], y = b.rect[1], w = b.rect[2], h = b.rect[3];
            bool inside = pointer[0] >= x && pointer[1] >= y && pointer[0] < x + w && pointer[1] < y + h;
            if (warp && !inside) {
                pointer[0] = x + w / 2;
                pointer[1] = y + h / 2;
            }
            if (g.current != target) {
                if (g.current >= 0) apply_button_image(g, g.current, 0, false);
                apply_button_image(g, target, 1, false);
            }
            g.current = target;
        }
        sys_int[0] = target >= 0 ? 1 : 0;
        return true;
    }
    if (cmd == 0x216) {
        // 当前悬停按钮 id；没有则 -1
        sys_int[0] = (g.current >= 0 && g.current < (int)g.buttons.size()) ? g.buttons[g.current].id : 0xffffffffu;
        return true;
    }
    // 0x217：每帧更新（方向键 2/3 切换、悬停图、按下图、点击选中）
    auto find_id = [&](int32_t id) -> int {
        for (int i = 0; i < (int)g.buttons.size(); ++i)
            if ((int32_t)g.buttons[i].id == id) return i;
        return -1;
    };
    auto released = [&](int a) { return input_released_set.count(a) != 0; };
    auto pressed = [&](int a) { return input_pressed_set.count(a) != 0; };
    auto held = [&](int a) { return input_held_set.count(a) != 0; };
    std::vector<int> consumed;
    int target = -1;
    if (released(2)) {
        consumed.push_back(2);
        int32_t link = g.current >= 0 ? g.buttons[g.current].links[0] : -1;
        target = link >= 0 ? find_id(link) : (int)g.buttons.size() - 1;
        if (target < 0) target = -1;
    }
    if (released(3)) {
        consumed.push_back(3);
        int32_t link = g.current >= 0 ? g.buttons[g.current].links[1] : -1;
        target = link >= 0 ? find_id(link) : (g.buttons.empty() ? -1 : 0);
    }
    if (target >= 0) {
        const auto& b = g.buttons[target];
        pointer[0] = b.rect[0] + b.rect[2] / 2;
        pointer[1] = b.rect[1] + b.rect[3] / 2;
    }
    for (int i = 0; i < (int)g.buttons.size(); ++i) {
        const auto& b = g.buttons[i];
        if (b.enabled && pointer[0] >= b.rect[0] && pointer[1] >= b.rect[1] &&
            pointer[0] < b.rect[0] + b.rect[2] && pointer[1] < b.rect[1] + b.rect[3]) {
            target = i;  // 最后一个命中的生效
        }
    }
    if (target != g.current) {
        if (g.current >= 0) apply_button_image(g, g.current, 0, false);
        if (target >= 0) apply_button_image(g, target, 1, false);
        g.pressed_visual = false;
    }
    if (pressed(0)) g.press_target = target;
    uint32_t result;
    if (released(0)) {
        consumed.push_back(0);
        if (target >= 0 && g.press_target == target) result = g.buttons[target].id;
        else result = (uint32_t)-10;  // 在别处按下/抬起
    } else {
        if (held(0)) {
            if (!g.pressed_visual && target >= 0) {
                apply_button_image(g, target, 2, false);
                g.pressed_visual = true;
            }
        } else {
            g.press_target = -1;
            if (g.pressed_visual) {
                if (target >= 0) apply_button_image(g, target, 1, false);
                g.pressed_visual = false;
            }
        }
        if (released(1)) {
            consumed.push_back(1);
            result = (uint32_t)-2;  // 取消
        } else {
            result = 0xffffffffu;   // 还没选
        }
    }
    g.current = target;
    for (int a : consumed) {
        input_released_set.erase(a);
        input_pressed_set.erase(a);
    }
    // 测试模式（auto_click）：没人点就自动选按钮，方便剧情自动回归。
    // 指针正悬停在某个按钮上时优先点它（这样用 VG_POINTER 就能走到指定菜单项），否则选第一个可用按钮。
    if (auto_click && result == 0xffffffffu) {
        if (target >= 0 && g.buttons[target].enabled) {
            g.current = target;
            result = g.buttons[target].id;
        } else {
            for (int i = 0; i < (int)g.buttons.size(); ++i) {
                if (g.buttons[i].enabled) {
                    g.current = i;
                    result = g.buttons[i].id;
                    break;
                }
            }
        }
    }
    if (std::getenv("VG_TRACE_CHOICE") && result != 0xffffffffu)
        std::fprintf(stderr, "[choice] select sys=%llu frame=%d slot=%d id=%u n=%zu current=%d pc=%#x\n",
                     (unsigned long long)sys_calls, g_vg_frame, slot, result, g.buttons.size(), g.current, pc);
    sys_int[0] = result;
    return true;
}

void Ps2aVm::create_fragment_effect(int slot, int source, uint32_t edge, uint32_t param) {
            if (slot < 0 || slot >= 4) return;
            auto it = (source >= 0 && source <= 255) ? objects.find(source) : objects.end();
            if (it == objects.end()) return;
            const Image* img = vm_obj_image(it->second);
            uint32_t size0 = (img && img->width > 0) ? (uint32_t)img->width : 0u;
            uint32_t size1 = (img && img->height > 0) ? (uint32_t)img->height : 0u;
            uint32_t cols = (size0 + 19) / 20, rows = (size1 + 19) / 20;
            if (std::getenv("VG_TRACE_FLAGS"))
                std::fprintf(stderr, "[0x2a8] frame=%d sys=%llu slot=%d source=%d edge=%u param=%u img=%dx%d\n",
                             g_vg_frame, (unsigned long long)sys_calls, slot, source, edge, param, (int)size0, (int)size1);
            if ((uint64_t)cols * (uint64_t)rows > 16384 || edge == 0 || edge > 32767 || size0 > 32767 ||
                size1 > 32767) {
                return;
            }
            Ps2aVm::FragmentEffect eff;
            eff.exists = true;
            eff.parameters[0] = edge;
            eff.parameters[1] = param;
            eff.fragments.reserve((size_t)cols * (size_t)rows);
            int32_t center = (int32_t)(edge >> 1);
            for (uint32_t row = 0; row < rows; ++row) {
                for (uint32_t col = 0; col < cols; ++col) {
                    uint32_t x = col * edge, y = row * edge;
                    float direction = (float)(next_random() % 100) / 10.0f - 5.0f + 180.0f + 270.0f;
                    if (direction >= 360.0f) direction -= 360.0f;
                    uint32_t delay = 70u * (rows - row) + next_random() % 60u;
                    float speed = (float)(next_random() % 100) / 100.0f - 0.5f + 4.0f;
                    float drift_step = (float)(next_random() % 100) / 50.0f - 1.0f;
                    Ps2aVm::Fragment f;
                    f.words[0] = 1;
                    f.words[1] = (uint32_t)eff.fragments.size();
                    f.words[2] = delay;
                    f.words[3] = (uint32_t)((int32_t)x + center);
                    f.words[4] = (uint32_t)((int32_t)y + center);
                    f.words[5] = f32_bits(direction);
                    f.words[6] = f32_bits(speed);
                    f.words[7] = 0;
                    f.words[8] = f32_bits(drift_step);
                    f.object = SceneObject{};
                    f.object.shown = true;
                    f.object.flags = 0;
                    f.object.has_draw = true;
                    ObjDrawState d;
                    d.words[2] = x;
                    d.words[3] = y;
                    d.words[4] = edge;
                    d.words[5] = edge;
                    d.words[6] = (uint32_t)center;
                    d.words[7] = (uint32_t)center;
                    d.words[8] = (uint32_t)((int32_t)x + center);
                    d.words[9] = (uint32_t)((int32_t)y + center);
                    d.words[10] = 16;
                    f.object.draw = d;
                    f.object.logical_size[0] = (int32_t)size0;
                    f.object.logical_size[1] = (int32_t)size1;
                    eff.fragments.push_back(std::move(f));
                }
            }
            release_effect_slot(slot);
            SceneObject pool = std::move(it->second);
            objects.erase(it);
            pool.logical_size[0] = (int32_t)size0;
            pool.logical_size[1] = (int32_t)size1;
            eff.pool = std::move(pool);
            fragment_effects[slot] = std::move(eff);
            if (std::getenv("VG_TRACE_FLAGS"))
                std::fprintf(stderr, "[0x2a8 created] frame=%d sys=%llu slot=%d frags=%zu pool.shown=%d pool.draw=%d inline=%dx%d\n",
                             g_vg_frame, (unsigned long long)sys_calls, slot, fragment_effects[slot].fragments.size(),
                             (int)fragment_effects[slot].pool.shown, (int)fragment_effects[slot].pool.has_draw,
                             fragment_effects[slot].pool.inline_img.width, fragment_effects[slot].pool.inline_img.height);
            return;
}

int Ps2aVm::handle_system(uint32_t sys_pc, uint16_t cmd, int nargs) {
    if (std::getenv("VG_TRACE_ALL")) {
        std::fprintf(stderr, "[ALL %llu pc=%#x] cmd=%#x n=%d", (unsigned long long)sys_calls, sys_pc, cmd, nargs);
        for (int k = 0; k < nargs && k < 8; ++k) std::fprintf(stderr, " %d", (int)s32(peek_u32(4 + k * 4)));
        std::fprintf(stderr, "\n");
    }
    if ((cmd == 0x308 || cmd == 0x309 || cmd == 0x30a) && std::getenv("VG_TRACE_VM")) {
        std::string nm;
        if (cmd == 0x308 || cmd == 0x30e) { try { nm = resolve_strref(peek_u32(12)); } catch (...) {} }
        std::fprintf(stderr, "[VM movie %#x] slot=%d obj=%d name='%s' sys=%llu\n", cmd, (int)s32(peek_u32(4)),
                     (int)s32(peek_u32(8)), nm.c_str(), (unsigned long long)sys_calls);
    }
    if (std::getenv("VG_TRACE_AUDIO") &&
        (cmd == 0xa0 || cmd == 0xa1 || cmd == 0xa2 || cmd == 0xa4 || cmd == 0xa6 || cmd == 0xa8 || cmd == 0xa9 ||
         cmd == 0xaf || cmd == 0xb0 || cmd == 0xb1 || cmd == 0xb3 || cmd == 0xb4 || cmd == 0xb5 || cmd == 0xb6 ||
         cmd == 0xba)) {
        auto sref = [&](uint32_t off) {
            try {
                return resolve_strref(peek_u32(off));
            } catch (const std::exception&) {
                return std::string("?");
            }
        };
        std::string info;
        if (cmd == 0xa0) {
            info = "name='" + sref(4) + "' fade=" + std::to_string((int)s32(peek_u32(8))) +
                   " loop=" + std::to_string(peek_u32(12) != 0);
        } else if (cmd == 0xa4) {
            info = "name='" + sref(4) + "' sec='" + sref(8) + "' fade=" + std::to_string((int)s32(peek_u32(12))) +
                   " loop=" + std::to_string(peek_u32(16) != 0);
        } else if (cmd == 0xa2 || cmd == 0xa9 || cmd == 0xb6) {
            info = "ch=" + std::to_string((int)s32(peek_u32(4))) + " fade=" + std::to_string((int)s32(peek_u32(8)));
        } else if (cmd == 0xa6 || cmd == 0xaf || cmd == 0xb0 || cmd == 0xba) {
            info = "ch=" + std::to_string((int)s32(peek_u32(4))) + " name='" + sref(8) +
                   "' vol=" + std::to_string((int)s32(peek_u32(12))) + " loop=" + std::to_string(peek_u32(16) != 0);
        } else if (cmd == 0xb1 || cmd == 0xb4) {
            info = "ch=" + std::to_string((int)s32(peek_u32(4))) + " loop=" + std::to_string(peek_u32(8) != 0);
        } else if (cmd == 0xa8 || cmd == 0xb3) {
            info = "ch=" + std::to_string((int)s32(peek_u32(4)));
        }
        std::fprintf(stderr, "[AUDIO %llu pc=%#x] cmd=%#x %s\n", (unsigned long long)sys_calls, sys_pc, cmd,
                     info.c_str());
    }
    if ((cmd == 0x10b || cmd == 0x10c) && std::getenv("VG_TRACE_VM")) {
        std::fprintf(stderr, "[VM cmd %#x] a1=%#x a2=%#x a3=%#x a4=%#x\n", cmd, peek_u32(4), peek_u32(8),
                     peek_u32(12), nargs >= 4 ? peek_u32(16) : 0u);
    }
    if ((cmd == 0x195 || cmd == 0x196 || cmd == 0x192 || cmd == 0x194) && std::getenv("VG_TRACE_VM")) {
        std::fprintf(stderr, "[VM cmd %#x] a1=%d a2=%d a3=%d\n", cmd, (int)s32(peek_u32(4)), (int)s32(peek_u32(8)),
                     nargs >= 3 ? (int)s32(peek_u32(12)) : 0);
    }
    if ((cmd == 0x8a || cmd == 0x8b || cmd == 0x84 || cmd == 0x85 || cmd == 0x88 || cmd == 0x2c5) &&
        std::getenv("VG_TRACE_VM")) {
        std::fprintf(stderr, "[VM call %#x] sys=%llu slot=%d pc=%#x a1=%#x a2=%#x\n", cmd,
                     (unsigned long long)sys_calls, slot, sys_pc, peek_u32(4), nargs >= 2 ? peek_u32(8) : 0u);
    }
    if (cmd == 0x15f && std::getenv("VG_TRACE_VM")) {
        std::fprintf(stderr, "[VM 0x15f] slot=%d rect=(%d,%d,%d,%d) ptr=(%d,%d)\n", (int)s32(peek_u32(4)),
                     (int)s32(peek_u32(8)), (int)s32(peek_u32(12)), (int)s32(peek_u32(16)), (int)s32(peek_u32(20)),
                     pointer[0], pointer[1]);
    }
    if (cmd == 0x7fe) return 0;  // CVNS reviewed no-op stub
    if (cmd == 0x7ff) {          // CVNS unreviewed command: gate blocks it (no effect)
        if (std::getenv("VG_TRACE_VM"))
            std::fprintf(stderr, "[CVNS unreviewed] sys=%llu pc=%#x src=%#x nargs=%d\\n",
                         (unsigned long long)sys_calls, sys_pc, (unsigned)pending_source_cmd, nargs);
        return 0;
    }
    {
        int cr = handle_cvns(sys_pc, cmd, nargs);
        if (cr >= 0) return cr;
    }
    switch (cmd) {
        // ---------------- 消息历史 / 对话记录（cmvs-rs runtime/history.rs） ----------------
        case 0x12f: {  // 清空
            history.clear();
            return 0;
        }
        case 0x130: {  // 条数
            sys_int[0] = (uint32_t)history.size();
            if (std::getenv("VG_TRACE_HISTORY"))
                std::fprintf(stderr, "[history] count=%zu pc=%#x\n", history.size(), sys_pc);
            return 0;
        }
        case 0x131: case 0x132: case 0x133: case 0x134: {  // 取字符串：arg0=条目(0=最新)，arg1=字符串槽引用
            int32_t index = (int32_t)s32(peek_u32(4));
            uint32_t dest = peek_u32(8);
            int field = (cmd == 0x131) ? 1 : (cmd == 0x132) ? 2 : (cmd == 0x133) ? 0 : 3;
            const std::string* text = nullptr;
            if (index >= 0 && (size_t)index < history.size()) text = &history[(size_t)index].strings[field];
            if ((dest >> 30) == 2) {
                uint32_t off = dest & 0x3fffffffu;
                if (off < strings.size()) strings[off] = text ? *text : std::string();
            }
            return 0;
        }
        case 0x135: case 0x52d: case 0x536: {  // 取元数据字：arg0=条目，arg1=word 下标（取模）
            int32_t index = (int32_t)s32(peek_u32(4));
            uint32_t wi = peek_u32(8);
            uint32_t mod = (cmd == 0x135) ? 6 : (cmd == 0x52d) ? 2 : 4;
            uint32_t value = 0xffffffffu;
            if (index >= 0 && (size_t)index < history.size()) value = history[(size_t)index].words[wi % mod];
            sys_int[0] = value;
            return 0;
        }
        case 0x136: case 0x537: case 0x52c: {  // 追加：最新在前，超过 128 条丢最旧
            bool cvns = (cmd == 0x537 || cmd == 0x52c);
            int str_count = cvns ? 3 : 4;
            int word_count = (cmd == 0x52c) ? 2 : (cmd == 0x537) ? 4 : 6;
            HistoryEntry e;
            for (int i = 0; i < str_count; ++i) {
                int dest = cvns ? ((i == 0) ? 0 : (i == 1) ? 2 : 1) : i;
                std::string v;
                try { v = resolve_strref(peek_u32(4 + 4 * i)); } catch (const std::exception&) { v.clear(); }
                size_t z = v.find('\0');
                if (z != std::string::npos) v.resize(z);
                if (dest != 2 && v.size() >= 32) v.resize(31);
                if (dest == 2 && v.size() > 64 * 1024) v.resize(64 * 1024);
                e.strings[dest] = std::move(v);
            }
            for (int i = 0; i < word_count; ++i) e.words[i] = peek_u32(4 + 4 * str_count + 4 * i);
            while (history.size() >= 128) history.pop_back();
            if (std::getenv("VG_TRACE_HISTORY"))
                std::fprintf(stderr, "[history] append cmd=%#x s0='%s' s1='%s' s2='%s' s3='%s' w=%u,%u,%u\n", cmd,
                             e.strings[0].c_str(), e.strings[1].c_str(), e.strings[2].c_str(), e.strings[3].c_str(),
                             e.words[0], e.words[1], e.words[2]);
            history.push_front(std::move(e));
            return 0;
        }
        case 0x80: {
            if (nargs != 1) fail("0x2080 expects 1 arg");
            std::string name = resolve_strref(peek_u32(4));
            if (std::getenv("VG_TRACE_VM")) std::fprintf(stderr, "[VM 0x80] arg=%#x name=%s\n", peek_u32(4), name.c_str());
            replace_main(name);
            return 0;
        }
        case 0x81: {
            if (nargs != 2) fail("0x2081 expects 2 args");
            uint32_t slot_arg = peek_u32(4);
            std::string name = resolve_strref(peek_u32(8));
            if (std::getenv("VG_TRACE_VM")) std::fprintf(stderr, "[VM 0x81] slot=%u name=%s\n", slot_arg, name.c_str());
            enter_common(slot_arg, name);
            return 0;
        }
        case 0x412: {
            if (nargs != 1) fail("CVNS 0x2412 expects 1 arg");
            std::string name = resolve_strref(peek_u32(4));
            if (std::getenv("VG_TRACE_VM")) std::fprintf(stderr, "[VM CVNS 0x2412] slot=0 name=%s\n", name.c_str());
            enter_common(0, name, 4);
            return 0;
        }
        case 0x0b: {
            uint32_t s = peek_u32(4);
            if (s < 10) timers[s] = 0;
            return 0;
        }
        case 0x0c: case 0x0d: {
            uint32_t s = peek_u32(4);
            sys_int[0] = s < 10 ? timers[s] : 0;
            return 0;
        }
        case 0x0e: marked_at = now_ms; return 0;
        case 0x0f: sys_int[0] = now_ms - marked_at; return 0;
        case 0x07: sys_int[0] = now_ms / 1000; return 0;
        case 0x08: sys_int[0] = now_ms; return 0;
        case 0x09: sys_int[0] = 16; return 0;
        case 0xd4: {
            int32_t div = s32(peek_u32(4));
            rng_state = rng_state * 214013u + 2531011u;
            uint32_t r = (rng_state >> 16) & 0x7fff;
            sys_int[0] = div > 0 ? (uint32_t)((int32_t)r % div) : 0;
            return 0;
        }
        case 0x88: {
            uint32_t cs = peek_u32(4) & 63;
            Callback cb;
            cb.slot = slot;
            cb.target = peek_u32(8);
            cb.params[0] = peek_u32(12);
            cb.params[1] = peek_u32(16);
            cb.params[2] = peek_u32(20);
            cb.enabled = cb.target != 0xffffffffu;
            callbacks[cs] = cb;
            return 0;
        }
        case 0x8a: {
            uint32_t cs = peek_u32(4) & 63;
            auto it = callbacks.find(cs);
            if (it == callbacks.end() || !it->second.enabled) fail("callback absent or disabled");
            Callback cb = it->second;
            discard(4);
            push_u32(repeat_count);
            push_u32(sys_pc + 2);
            push_u32((uint32_t)slot);
            cross_calls.push_back(slot);
            slot = cb.slot;
            pc = cb.target;
            repeat_count = 0;
            return 0;
        }
        case 0x8b: {
            uint32_t cs = peek_u32(4);
            auto it = callbacks.find(cs);
            if (it != callbacks.end()) { it->second.enabled = false; it->second.target = 0xffffffffu; }
            return 0;
        }
        case 0x89: callbacks_enabled = peek_u32(4) != 0; return 0;
        case 0x8c: callbacks_suspended = peek_u32(4) != 0; return 0;
        case 0x83: return 0;  // script control words（仅存设置，CMVS 流程用不到）
        case 0x42a: return 0;
        case 0x2cd:
            if (std::getenv("VG_TRACE_FLAGS")) std::fprintf(stderr, "[popup] %u slot=%d pc=%#x\n", peek_u32(4), slot, pc);
            popup_enabled = peek_u32(4) != 0;
            return 0;
        case 0x2ce: sys_int[0] = popup_enabled ? 1 : 0; return 0;
        // 功能键上报（对应 cmvs-rs host/input.rs 0x34d..0x34f）：
        // 0x34d 开启；0x34e 读本帧功能键（1..12 = F1..F12，无则 0）；0x34f 清除。
        // 不实现会导致 sys_int[0] 残留上一个命令的值，工具栏把残留值当 F1 误触发（打开 System Configuration）。
        case 0x34d: function_keys_enabled = true; return 0;
        case 0x34e: sys_int[0] = function_key; return 0;
        case 0x34f: function_key = 0; return 0;
        // 平台/显示设置查询（对应 cmvs-rs host/platform.rs）：必须写 sys_int[0]，
        // 否则残留值会让配置页误判「全屏状态变化」而每帧重建整页（0x163 等）。
        case 0x163: sys_int[0] = fullscreen ? 1 : 0; return 0;  // fullscreen query
        case 0x164: fullscreen = peek_u32(4) != 0; system_save_dirty = true; return 0;     // fullscreen set
        case 0x16b: sys_int[0] = 15; return 0;                   // shader capability（高画质缩放可用）
        case 0x16c: sys_int[0] = render_mode; return 0;          // render mode query
        case 0x16d: {                                            // render mode set
            int32_t m = (int32_t)peek_u32(4);
            render_mode = (m >= 0 && m < 4) ? (uint32_t)m : 0;
            return 0;
        }
        case 0x16e: return 0;                                    // reset window size（无操作）
        case 0x16f: sys_int[0] = 1; return 0;                    // resizable
        case 0x2c8: sys_int[0] = 1; return 0;                    // stretch filter supported
        case 0x2c9: aspect_scaling = peek_u32(4) != 0; system_save_dirty = true; return 0; // aspect scaling set
        case 0x2ca: sys_int[0] = aspect_scaling ? 1 : 0; return 0;  // aspect scaling query
        case 0x2ff: sys_int[0] = others_display_use; return 0;    // others display use
        // 存读档（对应 cmvs-rs runtime/save*.rs + format/save.rs）
        case 0x128: read_system_save(); return 0;                // read system save
        case 0x129: write_system_save(); return 0;               // write system save
        case 0x2b0: {                                            // thumbnail config：宽(4) 高(8)
            int tw = (int)s32(peek_u32(4)), th = (int)s32(peek_u32(8));
            if (tw >= 0 && th >= 0 && tw <= 1024 && th <= 1024) {
                thumb_width = tw;
                thumb_height = th;
                thumb_enabled = tw > 0 && th > 0;
            }
            return 0;
        }
        case 0x308: case 0x30e: {  // create scene movie：slot(4), object(8), name(12), unused(16), frame(20)
            int slot = (int)s32(peek_u32(4));
            int obj = (int)s32(peek_u32(8));
            int init_frame = (int)s32(peek_u32(20));
            std::string name;
            try { name = resolve_strref(peek_u32(12)); } catch (const std::exception&) { name.clear(); }
            if (slot < 0 || slot >= 3 || !movie_load_cb || name.empty()) return 0;
            std::vector<uint8_t> data;
            if (!movie_load_cb(name, data)) return 0;
            CmvIndex index;
            std::string err;
            if (!index.parse(data.data(), data.size(), true, &err)) return 0;
            if (index.max_sequence == 0) return 0;
            uint32_t fr = (init_frame < 0 || (uint32_t)init_frame >= index.max_sequence) ? 0 : (uint32_t)init_frame;
            std::vector<uint8_t> rgba;
            if (!index.decode_frame(data.data(), data.size(), fr, rgba, &err)) {
                if (fr == 0 || !index.decode_frame(data.data(), data.size(), 0, rgba, &err)) return 0;
                fr = 0;
            }
            if (std::getenv("VG_DBG_MOVIE")) std::fprintf(stderr, "[movie] create slot=%d obj=%d name='%s' frame=%u max=%u %ux%u\n", slot, obj, name.c_str(), (unsigned)fr, index.max_sequence, index.width, index.height);
            SceneMovie& m = scene_movies[slot];
            m = SceneMovie{};
            m.exists = true;
            m.object_slot = obj;
            m.name = name;
            m.data = std::move(data);
            m.index = index;
            m.frame = fr;
            m.segments[0] = {false, fr, index.max_sequence - 1};
            m.current = 0;
            m.pending = -1;
            m.active = false;
            m.paused = false;
            m.elapsed = 0;
            m.last_tick = movie_clock_ms;
            // 绑定场景对象：替换对象为仅含视频帧图像与宽高绘制状态的新对象
            SceneObject o;
            o.shown = true;
            o.flags = 0x7fffffffu;
            o.has_draw = true;
            o.has_image = true;
            o.image = name;
            o.draw = ObjDrawState();
            o.draw.words[4] = index.width;
            o.draw.words[5] = index.height;
            objects[obj] = o;
            apply_movie_frame(m, rgba, (int)index.width, (int)index.height);
            return 0;
        }
        case 0x309: {  // start scene movie：slot(4), key(8), start(12), end(16), loop(20)
            int slot = (int)s32(peek_u32(4));
            int key = (int)s32(peek_u32(8));
            if (slot < 0 || slot >= 3 || key < 0 || key >= 16) return 0;
            SceneMovie& m = scene_movies[slot];
            if (!m.exists) return 0;
            uint32_t start = peek_u32(12);
            uint32_t end = peek_u32(16);
            if (end == 0xffffffffu) end = m.index.max_sequence - 1;
            m.segments[key] = {peek_u32(20) != 0, start, end};
            if (m.active) {
                m.pending = key;
            } else {
                m.current = key;
                m.pending = -1;
                m.active = true;
                m.elapsed = 0;
                m.last_tick = movie_clock_ms;
            }
            return 0;
        }
        case 0x30a: {  // destroy scene movie
            int slot = (int)s32(peek_u32(4));
            if (slot >= 0 && slot < 3) scene_movies[slot] = SceneMovie{};
            return 0;
        }
        case 0x30b: {  // resume
            int slot = (int)s32(peek_u32(4));
            if (slot >= 0 && slot < 3 && scene_movies[slot].exists) {
                SceneMovie& m = scene_movies[slot];
                if (m.active) { m.last_tick = movie_clock_ms; m.elapsed = 0; }
                m.paused = false;
            }
            return 0;
        }
        case 0x30c: {  // pause
            int slot = (int)s32(peek_u32(4));
            if (slot >= 0 && slot < 3 && scene_movies[slot].exists) scene_movies[slot].paused = true;
            return 0;
        }
        case 0x31a: {  // scene movie active
            int slot = (int)s32(peek_u32(4));
            bool active = slot >= 0 && slot < 3 && scene_movies[slot].exists && scene_movies[slot].active;
            sys_int[0] = active ? 1 : 0;
            return 0;
        }
        case 0x31e: {  // scene movie frame
            int slot = (int)s32(peek_u32(4));
            sys_int[0] = (slot >= 0 && slot < 3 && scene_movies[slot].exists) ? scene_movies[slot].frame : 0;
            return 0;
        }
        case 0x30d: {  // legacy playback mode
            int slot = (int)s32(peek_u32(4));
            if (slot >= 0 && slot < 3 && scene_movies[slot].exists) scene_movies[slot].mode = peek_u32(8);
            return 0;
        }
        case 0x31d: {  // legacy stop frame
            int slot = (int)s32(peek_u32(4));
            if (slot >= 0 && slot < 3 && scene_movies[slot].exists) scene_movies[slot].stop_frame = peek_u32(8);
            return 0;
        }
        case 0xc0: {  // open fullscreen movie
            std::string name;
            try { name = resolve_strref(peek_u32(4)); } catch (const std::exception&) { name.clear(); }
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
        case 0xc1:  // stop fullscreen movie
            full_movie.active = false;
            return 0;
        case 0xc2:  // movie frame query
            sys_int[0] = full_movie.active ? full_movie.frame : 0xffffffffu;
            return 0;
        case 0x22f: {  // 创建条带擦除：mode(4), color(8), size(12), duration(16), layer(20)
            uint32_t mode = peek_u32(4), color = peek_u32(8) & 0xffffffu, size = peek_u32(12);
            uint32_t duration = peek_u32(16), layer = peek_u32(20);
            if (size == 0 || !(mode == 0 || mode == 2 || mode == 10 || mode == 12)) {
                sys_int[0] = 0;
                return 0;
            }
            StripWipe w;
            w.exists = true;
            w.mode = mode;
            w.color = color;
            w.size = size;
            w.duration = duration;
            w.layer = layer;
            uint32_t sw = 1280, sh = 720;
            bool columns = (mode == 0 || mode == 10);
            uint32_t span = columns ? sw : sh;
            uint32_t count = span / size + (span % size != 0 ? 1 : 0);
            uint32_t offset = 0;
            for (uint32_t i = 0; i < count; ++i) {
                StripWipe::Strip st;
                if (columns) {
                    st.base[0] = offset; st.base[1] = 0;
                    st.full[0] = size; st.full[1] = sh;
                } else {
                    st.base[0] = 0; st.base[1] = offset;
                    st.full[0] = sw; st.full[1] = size;
                }
                if (mode == 0) { st.pos[0] = st.base[0]; st.pos[1] = 0; st.sz[0] = 0; st.sz[1] = sh; }
                else if (mode == 2) { st.pos[0] = 0; st.pos[1] = st.base[1]; st.sz[0] = sw; st.sz[1] = 0; }
                else { st.pos[0] = st.base[0]; st.pos[1] = st.base[1]; st.sz[0] = st.full[0]; st.sz[1] = st.full[1]; }
                offset += size;
                w.strips.push_back(st);
            }
            strip = std::move(w);
            sys_int[0] = 1;
            return 0;
        }
        case 0x230: finish_strip(); return 0;
        case 0x231: strip = StripWipe{}; strip_wait = false; return 0;
        case 0x232: {
            if (!strip.exists || strip.finished) sys_int[0] = 0xffffffffu;
            else sys_int[0] = strip.duration > strip.elapsed ? strip.duration - strip.elapsed : 0;
            return 0;
        }
        case 0x233: {  // 等待条带擦除：skippable(4)
            bool skippable = peek_u32(4) != 0;
            if (!strip.exists || strip.finished) {
                sys_int[0] = strip_skip_result ? 1 : 0;
                strip_skip_result = false;
                return 0;
            }
            bool immediate = !effects_enabled;
            bool released = input_released_set.count(0) != 0 || input_released_set.count(20) != 0;
            if (skippable && (immediate || released)) {
                if (released) { input_released_set.erase(0); input_released_set.erase(20); }
                finish_strip();
                strip_wait = false;
                sys_int[0] = 1;
                return 0;
            }
            sys_int[0] = 0;
            strip_wait = true;
            strip_wait_skip = skippable;
            strip_slot = slot;
            strip_pc = sys_pc;
            return 1;
        }
        case 0x22a: case 0x22b: case 0x22c: case 0x22d:
        case 0x234: case 0x235: case 0x236: case 0x237: {
            int channel = cmd >= 0x234 ? 1 : 0;
            int offset = cmd - (channel ? 0x234 : 0x22a);
            if (offset == 0) {  // 创建遮罩转场：name(4), slot(8), duration(12), width(16), put(20)
                std::string name;
                try { name = resolve_strref(peek_u32(4)); } catch (const std::exception&) { name.clear(); }
                int slot = (int)s32(peek_u32(8));
                uint32_t duration = peek_u32(12);
                bool put = peek_u32(20) != 0;
                const Image* img = image_fetch_cb ? image_fetch_cb(name) : nullptr;
                if (std::getenv("VG_TRACE_MASK"))
                    std::fprintf(stderr, "[mask 0x22a] frame=%d ch=%d name='%s' slot=%d dur=%u put=%d img=%p %dx%d\n", (int)g_vg_frame, channel,
                                 name.c_str(), slot, duration, (int)put, (const void*)img, img ? img->width : 0,
                                 img ? img->height : 0);
                if (!img || img->width <= 0 || img->height <= 0) {
                    sys_int[0] = 0;
                    return 0;
                }
                MaskTransition& m = masks[channel];
                m.exists = true;
                m.put = put;
                m.slot = slot;
                m.duration = duration;
                m.elapsed = 0;
                m.mask = *img;
                sys_int[0] = 1;
                return 0;
            }
            if (offset == 1) {  // 等待：skippable(4)
                bool skippable = peek_u32(4) != 0;
                MaskTransition& m = masks[channel];
                if (std::getenv("VG_TRACE_MASK"))
                    std::fprintf(stderr, "[mask 0x22b] frame=%d ch=%d exists=%d skippable=%d elapsed=%u dur=%u released=%d\n", (int)g_vg_frame, channel,
                                 (int)m.exists, (int)skippable, m.elapsed, m.duration,
                                 (int)(input_released_set.count(0) || input_released_set.count(20)));
                if (!m.exists) {
                    sys_int[0] = mask_skip_result ? 1 : 0;
                    mask_skip_result = false;
                    return 0;
                }
                bool immediate = !effects_enabled;
                bool released = input_released_set.count(0) != 0 || input_released_set.count(20) != 0;
                if (released && message_skip) { message_skip = false; if (std::getenv("VG_TRACE_FLAGS")) std::fprintf(stderr, "[skip off] mask-wait click\n"); }
                if (skippable && (immediate || released)) {
                    if (released) {
                        input_released_set.erase(0);
                        input_released_set.erase(20);
                    }
                    finish_mask(channel);
                    mask_wait = -1;
                    sys_int[0] = 1;
                    return 0;
                }
                sys_int[0] = 0;
                mask_wait = channel;
                mask_wait_skip = skippable;
                mask_slot = slot;
                mask_pc = sys_pc;
                return 1;
            }
            if (offset == 3) {  // 立即结束
                finish_mask(channel);
                if (mask_wait == channel) mask_wait = -1;
                return 0;
            }
            return 0;
        }
        // ---- 屏幕捕获（0x304 请求 / 0x305 释放 / 0x306 查询 / 0x3c 交给对象 / 0x3d,0x3e 立即读当前帧）----
        case 0x304:
            if (std::getenv("VG_TRACE_FLAGS")) std::fprintf(stderr, "[cap 0x304] sys=%llu pc=%#x request\n", (unsigned long long)sys_calls, sys_pc);
            capture_requested = true;
            return 0;
        case 0x305:
            capture_requested = false;
            capture_valid = false;
            capture_image = Image{};
            return 0;
        case 0x306:
            sys_int[0] = capture_valid ? 1u : 0u;
            if (std::getenv("VG_TRACE_FLAGS")) std::fprintf(stderr, "[cap 0x306] sys=%llu pc=%#x valid=%d\n", (unsigned long long)sys_calls, sys_pc, (int)capture_valid);
            return 0;
        case 0x3c: {
            int sl = (int)s32(peek_u32(4));
            int child = (int)s32(peek_u32(8));
            auto it = objects.find(sl);
            if (std::getenv("VG_TRACE_FLAGS")) std::fprintf(stderr, "[cap 0x3c] sys=%llu pc=%#x slot=%d child=%d obj=%d cap=%d\n", (unsigned long long)sys_calls, sys_pc, sl, child, (int)(it != objects.end()), (int)capture_valid);
            if (child < 0 && it != objects.end() && capture_valid && capture_image.width > 0) {
                it->second.inline_img = capture_image;
                it->second.has_image = false;
                it->second.image.clear();
                capture_valid = false;
                capture_image = Image{};
                sys_int[0] = 1;
            } else {
                sys_int[0] = 0;
            }
            return 0;
        }
        case 0x3d:
        case 0x3e: {
            int sl = (int)s32(peek_u32(4));
            int child = (int)s32(peek_u32(8));
            auto it = objects.find(sl);
            if (child < 0 && it != objects.end() && frame_capture_cb) {
                std::vector<uint8_t> rgba;
                int fw = 0, fh = 0;
                if (frame_capture_cb(rgba, fw, fh) && fw > 0 && fh > 0 && rgba.size() >= (size_t)fw * (size_t)fh * 4) {
                    Image im;
                    im.width = fw;
                    im.height = fh;
                    im.has_alpha = false;
                    size_t n = (size_t)fw * (size_t)fh;
                    im.bgra.resize(n * 4);
                    for (size_t i = 0; i < n; ++i) {
                        im.bgra[i * 4 + 0] = rgba[i * 4 + 2];
                        im.bgra[i * 4 + 1] = rgba[i * 4 + 1];
                        im.bgra[i * 4 + 2] = rgba[i * 4 + 0];
                        im.bgra[i * 4 + 3] = 255;
                    }
                    it->second.inline_img = std::move(im);
                    it->second.has_image = false;
                    it->second.image.clear();
                    sys_int[0] = 1;
                    return 0;
                }
            }
            sys_int[0] = 0;
            return 0;
        }
        case 0x2b2: captured_snapshot = serialize_vm_state(); return 0;  // 捕获剧情快照（供 0x2b6 写档）
        case 0x2b3: return 0;                                    // scan save menu（按需直接读文件）
        case 0x2b4: second_group_enabled = peek_u32(4) != 0; return 0;
        case 0x2b5: {                                            // load save slot
            int sl = (int)s32(peek_u32(4));
            if (sl >= 0 && sl <= 999) load_save_slot(sl);
            return 0;
        }
        case 0x2b6: {                                            // save slot
            int sl = (int)s32(peek_u32(4));
            if (sl >= 0 && sl <= 999) write_save_slot(sl);
            return 0;
        }
        case 0x2b7: {                                            // latest save slot
            int start = (int)s32(peek_u32(4)), count = (int)s32(peek_u32(8));
            int latest = latest_save_slot(start, count);
            sys_int[0] = latest < 0 ? 0xffffffffu : (uint32_t)latest;
            return 0;
        }
        case 0x2b8: {                                            // build thumbnail
            thumbnail_rgba.clear();
            if (!thumb_enabled || thumb_width <= 0 || thumb_height <= 0) return 0;
            std::vector<uint8_t> rgba;
            int fw = 0, fh = 0;
            if (frame_capture_cb && frame_capture_cb(rgba, fw, fh) && fw > 0 && fh > 0 &&
                rgba.size() >= (size_t)fw * (size_t)fh * 4) {
                int tw = thumb_width, th = thumb_height;
                thumbnail_rgba.resize((size_t)tw * (size_t)th * 4);
                for (int y = 0; y < th; ++y) {
                    int sy = (int)((int64_t)y * fh / th);
                    if (sy >= fh) sy = fh - 1;
                    for (int x = 0; x < tw; ++x) {
                        int sx = (int)((int64_t)x * fw / tw);
                        if (sx >= fw) sx = fw - 1;
                        const uint8_t* s = &rgba[((size_t)sy * fw + sx) * 4];
                        uint8_t* d = &thumbnail_rgba[((size_t)y * tw + x) * 4];
                        d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = 255;
                    }
                }
            }
            return 0;
        }
        case 0x2b9: save_header_words[0] = peek_u32(4); return 0;
        case 0x2ba: save_header_words[1] = peek_u32(4); save_header_words[2] = peek_u32(8); return 0;
        case 0x2bb: {                                            // save signature
            int sl = (int)s32(peek_u32(4));
            std::vector<uint8_t> header;
            sys_int[0] = read_save_header(sl, header) ? 1 : 0;
            return 0;
        }
        case 0x2bc: {                                            // set slot comment
            int sl = (int)s32(peek_u32(4));
            std::string comment;
            try { comment = resolve_strref(peek_u32(8)); } catch (const std::exception&) { comment.clear(); }
            bool changed = false;
            if (comment.size() < 256) {
                std::vector<uint8_t> buf(256, 0);
                std::memcpy(buf.data(), comment.data(), comment.size());
                changed = patch_save_header(sl, buf.data(), buf.size(), 272);
            }
            sys_int[0] = changed ? 1 : 0;
            return 0;
        }
        case 0x2bd: {                                            // slot info
            int sl = (int)s32(peek_u32(4));
            int obj = (int)s32(peek_u32(8));
            int child = (int)s32(peek_u32(12));
            apply_slot_info(sl, obj, child, peek_u32(16), peek_u32(20));
            return 0;
        }
        case 0x2be: {                                            // set slot metadata words 532/536
            int sl = (int)s32(peek_u32(4));
            uint32_t w0 = peek_u32(8), w1 = peek_u32(12);
            uint8_t buf[8];
            std::memcpy(buf, &w0, 4);
            std::memcpy(buf + 4, &w1, 4);
            sys_int[0] = patch_save_header(sl, buf, 8, 532) ? 1 : 0;
            return 0;
        }
        case 0x28c: case 0x28e: {                                // swap / move save slots
            int a = (int)s32(peek_u32(4)), b = (int)s32(peek_u32(8));
            if (!save_dir.empty() && a >= 0 && a <= 999 && b >= 0 && b <= 999) {
                char na[32], nb[32];
                std::snprintf(na, sizeof(na), "/save%03d.dat", a);
                std::snprintf(nb, sizeof(nb), "/save%03d.dat", b);
                std::string pa = save_dir + na, pb = save_dir + nb;
                std::vector<uint8_t> da, db;
                bool ea = read_file_utf8(pa, da), eb = read_file_utf8(pb, db);
                if (cmd == 0x28c) {
                    if (a != b) {
                        if (ea && eb) {
                            write_file_utf8(pa, db.data(), db.size());
                            write_file_utf8(pb, da.data(), da.size());
                        } else if (ea) {
                            write_file_utf8(pb, da.data(), da.size());
                            remove_file_utf8(pa);
                        } else if (eb) {
                            write_file_utf8(pa, db.data(), db.size());
                            remove_file_utf8(pb);
                        }
                    }
                } else {
                    if (eb) {
                        if (ea) remove_file_utf8(pa);
                        if (a != b) write_file_utf8(pa, db.data(), db.size());
                    }
                }
            }
            return 0;
        }
        case 0x220: {  // create fade：direction(0/1), color(0xRRGGBB), duration(ms), order
            if (std::getenv("VG_TRACE_FLAGS"))
                std::fprintf(stderr, "[fade 0x220] frame=%d sys=%llu dir=%u color=%#x dur=%u order=%d\n", g_vg_frame,
                             (unsigned long long)sys_calls, peek_u32(4) & 1, peek_u32(8) & 0xffffffu, peek_u32(12),
                             (int)s32(peek_u32(16)));
            fade.exists = true;
            fade.direction = peek_u32(4) & 1;
            fade.color = peek_u32(8) & 0xffffffu;
            fade.duration = peek_u32(12);
            fade.order = (int)s32(peek_u32(16));
            fade.elapsed = 0;
            fade.finished = false;
            fade.opacity = fade.direction == 0 ? 0 : 255;
            sys_int[0] = 1;
            return 0;
        }
        case 0x221:  // release fade
            if (std::getenv("VG_TRACE_FLAGS"))
                std::fprintf(stderr, "[fade 0x221] frame=%d sys=%llu release (ex=%d op=%d)\n", g_vg_frame,
                             (unsigned long long)sys_calls, (int)fade.exists, fade.opacity);
            fade = FadeState{};
            fade_wait = false;
            return 0;
        case 0x222: {  // finish fade
            if (fade.exists) {
                fade.finished = true;
                fade.opacity = fade.direction == 0 ? 255 : 0;
                if (fade.direction == 1) fade.exists = false;
            }
            return 0;
        }
        case 0x223:  // fade remaining (ms)
            if (!fade.exists || fade.finished) sys_int[0] = 0xffffffffu;
            else sys_int[0] = fade.duration > fade.elapsed ? fade.duration - fade.elapsed : 0;
            return 0;
        case 0x224: {  // wait fade：arg4 = skippable
            bool skippable = peek_u32(4) != 0;
            bool active = fade.exists && !fade.finished;
            if (!active) {
                sys_int[0] = fade_skip_result ? 1 : 0;
                fade_skip_result = false;
                return 0;
            }
            bool immediate = !effects_enabled;
            bool decided = skippable && !immediate &&
                           (input_released_set.count(0) != 0 || input_released_set.count(20) != 0);
            if (skippable && (immediate || decided)) {
                if (decided) {
                    input_released_set.erase(0);
                    input_released_set.erase(20);
                }
                fade.finished = true;
                fade.opacity = fade.direction == 0 ? 255 : 0;
                if (fade.direction == 1) fade.exists = false;
                sys_int[0] = 1;
                return 0;
            }
            sys_int[0] = 0;
            fade_wait = true;
            fade_slot = slot;
            fade_pc = sys_pc;
            return 1;
        }
        case 0x2d0: {  // voice cut mode：mode(4)!=0 写 value(8)（abs%3），否则查询
            if (peek_u32(4) != 0) {
                int32_t raw = s32(peek_u32(8));
                uint32_t a = (uint32_t)(raw < 0 ? -(int64_t)raw : raw) % 3u;
                voice_cut_mode = a;
                system_save_dirty = true;
            } else {
                sys_int[0] = voice_cut_mode;
            }
            return 0;
        }
        case 0x2fc: sys_int[0] = aspect_mode; return 0;
        case 0x2fd: {
            uint32_t raw = peek_u32(4);
            aspect_mode = raw > 3 ? 1u : raw;
            system_save_dirty = true;
            return 0;
        }
        case 0x13d: {  // font dialog：平台回调选择字体，取消则保持原字体
            if (font_dialog_cb) {
                std::string chosen = font_dialog_cb(font_face);
                if (!chosen.empty() && chosen.size() < 32) { font_face = chosen; system_save_dirty = true; }
            }
            return 0;
        }
        case 0x99: cursor_id = (int)s32(peek_u32(4)); system_save_dirty = true; return 0;
        case 0x2d1: {  // effects setting：mode(4) != 0 写 value(8)，否则查询
            if (peek_u32(4) != 0) { effects_enabled = peek_u32(8) != 0; system_save_dirty = true; }
            else sys_int[0] = effects_enabled ? 1 : 0;
            return 0;
        }
        case 0xc8:  // pointer position → sys_int[1]=x, sys_int[2]=y
            sys_int[1] = (uint32_t)pointer[0];
            sys_int[2] = (uint32_t)pointer[1];
            return 0;
        case 0xc9:  // pointer moved
            sys_int[0] = pointer_moved ? 1 : 0;
            return 0;
        case 0xca: {  // pointer rectangle（闭区间命中测试）：left(4), top(8), width(12), height(16)
            int left = (int)s32(peek_u32(4)), top = (int)s32(peek_u32(8));
            int w = (int)s32(peek_u32(12)), h = (int)s32(peek_u32(16));
            bool hit = w > 0 && h > 0 && pointer[0] >= left && pointer[0] <= left + w &&
                       pointer[1] >= top && pointer[1] <= top + h;
            sys_int[0] = hit ? 1 : 0;
            return 0;
        }
        case 0x19a:  // clear input edges（pressed/released 边沿）
            clear_input_edges();
            return 0;
        case 0x35c:  // action 0 pressed（本帧按下）
            sys_int[0] = input_pressed_set.count(0) ? 1 : 0;
            return 0;
        case 0x35d:  // action 1 pressed
            sys_int[0] = input_pressed_set.count(1) ? 1 : 0;
            return 0;
        case 0xf3: {  // substring(dest_strref, src_strref, byte_off, byte_count) → sys_int[0]=字符数
            uint32_t dest = peek_u32(4), src = peek_u32(8);
            int start = (int)s32(peek_u32(12)), count = (int)s32(peek_u32(16));
            std::string bytes;
            try { bytes = resolve_strref(src); } catch (const std::exception&) { bytes.clear(); }
            std::string out;
            int copied = 0;
            if (start >= 0 && count > 0) {
                int pos = start, end = start + count;
                int smode = current_text_mode();
                while (pos < end && pos < (int)bytes.size()) {
                    uint8_t b = (uint8_t)bytes[(size_t)pos];
                    int w = text_lead(b, smode) ? 2 : 1;
                    if (pos + w > (int)bytes.size()) break;
                    out.append(bytes, (size_t)pos, (size_t)w);
                    pos += w;
                    ++copied;
                    if (out.size() >= 1024) break;
                }
            }
            if (copied > 0 && (dest >> 30) == 2) {
                uint32_t off = dest & 0x3fffffffu;
                if (off < strings.size()) strings[off] = out;
            }
            sys_int[0] = (uint32_t)copied;
            return 0;
        }
        case 0xfc: {  // format string：dest_strref(4), pattern(8), value(12)（cmvs-rs vm/text.rs sprintf）
            uint32_t dest = peek_u32(4), pat = peek_u32(8), val = peek_u32(12);
            std::string p;
            try { p = resolve_strref(pat); } catch (const std::exception&) { p.clear(); }
            std::string out;
            for (size_t i = 0; i < p.size(); ++i) {
                char c = p[i];
                if (c != '%') { out.push_back(c); continue; }
                if (i + 1 >= p.size()) break;
                char spec = p[++i];
                if (spec == '%') { out.push_back('%'); continue; }
                if (spec == 'z') {
                    if (i + 1 < p.size() && (p[i + 1] == '+' || p[i + 1] == '-')) ++i;
                    int width = 0;
                    for (int k = 0; k < 2 && i + 1 < p.size() && p[i + 1] >= '0' && p[i + 1] <= '9'; ++k)
                        width = width * 10 + (p[++i] - '0');
                    if (width > 0) {
                        std::string digits((size_t)width, '0');
                        uint32_t power = 1;
                        for (int d = width - 1; d >= 0; --d) {
                            digits[(size_t)d] = (val < power) ? '0' : (char)('0' + (val / power) % 10);
                            power *= 10;
                        }
                        out += digits;
                    }
                    continue;
                }
                if (spec == 'd' || spec == 'u' || spec == 'x' || spec == 'X') {
                    char buf[32];
                    if (spec == 'x') std::snprintf(buf, sizeof(buf), "%x", val);
                    else if (spec == 'X') std::snprintf(buf, sizeof(buf), "%X", val);
                    else if (spec == 'd') std::snprintf(buf, sizeof(buf), "%d", (int32_t)val);
                    else std::snprintf(buf, sizeof(buf), "%u", val);
                    out += buf;
                    continue;
                }
                out.push_back(spec);
            }
            if ((dest >> 30) == 2) {
                uint32_t off = dest & 0x3fffffffu;
                if (off < strings.size()) strings[off] = out;
            }
            if (std::getenv("VG_TRACE_FLAGS"))
                std::fprintf(stderr, "[fmt 0xfc] pc=%#x pattern='%s' val=%u -> '%s'\n", sys_pc, p.c_str(), val, out.c_str());
            sys_int[0] = 0;
            return 0;
        }
        case 0x159: {  // 预览窗口文字轮询（font-cell poll）：arg16==0 时追加文本，直接视为完成
            int slot = (int)s32(peek_u32(4));
            MessageWindow* win = (slot >= 0 && slot < 8) ? &windows[slot] : nullptr;
            int init_flag = (int)s32(peek_u32(16));
            if (win && init_flag == 0) {
                TextObject& t = texts[win->text];
                if (t.raw.empty() && t.runs.empty()) {
                    std::string bytes;
                    try { bytes = resolve_strref(peek_u32(12)); } catch (const std::exception&) { bytes.clear(); }
                    int cmode = current_text_mode();
                    t.cn = (uint8_t)cmode;
                    t.content += decode_text_bytes(bytes, cmode);
                    t.raw += bytes;
                    compute_text_pen(t, t.raw, t.pen);
                }
            }
            sys_int[0] = 1;
            return 0;
        }
        case 0x2de: {  // font face：mode(4)!=0 写 value(8)；mode==0 把当前字体名写入字符串变量 value(8)
            uint32_t mode = peek_u32(4);
            uint32_t ref = peek_u32(8);
            if (mode != 0) {
                std::string face;
                try { face = resolve_strref(ref); } catch (const std::exception&) { face.clear(); }
                if (!face.empty() && face.size() < 32) { font_face = face; system_save_dirty = true; }
            } else {
                if ((ref >> 30) == 2) {
                    uint32_t off = ref & 0x3fffffffu;
                    if (off < strings.size()) strings[off] = font_face;
                }
                sys_int[0] = 1;
            }
            return 0;
        }
        case 0x2df: {  // text outline：mode(4)!=0 写 value(8)，否则查询
            if (peek_u32(4) != 0) {
                int32_t raw = s32(peek_u32(8));
                uint32_t a = (uint32_t)(raw < 0 ? -(int64_t)raw : raw) % 3u;
                text_outline = a;
                system_save_dirty = true;
            } else {
                sys_int[0] = text_outline;
            }
            return 0;
        }
        case 0x2d5: case 0x2e0: case 0x2e4: case 0x2e5: case 0x2e6: case 0x2e9: case 0x2eb: {
            bool write = peek_u32(4) != 0;
            if (std::getenv("VG_TRACE_FLAGS"))
                std::fprintf(stderr, "[flag %#x] sys=%llu slot=%d pc=%#x nargs=%d mode=%u val=%d a3=%#x a4=%#x\n", cmd,
                             (unsigned long long)sys_calls, slot, sys_pc, nargs, peek_u32(4), (int)s32(peek_u32(8)),
                             nargs >= 3 ? peek_u32(12) : 0u, nargs >= 4 ? peek_u32(16) : 0u);
            bool* field = nullptr;
            uint32_t* num = nullptr;
            if (cmd == 0x2d5) field = &active_draw;
            else if (cmd == 0x2e0) { num = &text_bold; }
            else if (cmd == 0x2e4) field = &read_skip;
            else if (cmd == 0x2e5) field = &auto_advance;
            else if (cmd == 0x2e6) field = &auto_voice_sync;
            else if (cmd == 0x2eb) field = &message_skip;
            else if (cmd == 0x2e9) { num = &cursor_auto_clear; }
            if (field) {
                if (write) { *field = peek_u32(8) != 0; system_save_dirty = true; }
                else sys_int[0] = *field ? 1 : 0;
            } else if (num) {
                if (write) {
                    if (cmd == 0x2e9) {
                        uint32_t raw = peek_u32(8);
                        *num = raw <= 4 ? raw : 0;
                    } else {
                        *num = peek_u32(8) != 0 ? 1u : 0u;
                    }
                    system_save_dirty = true;
                } else {
                    sys_int[0] = *num;
                }
            }
            return 0;
        }
        case 0x2e1: case 0x2e2: case 0x2e3: {  // text speed / reveal mode / reveal duration
            uint32_t* field = cmd == 0x2e1 ? &text_speed : (cmd == 0x2e2 ? &reveal_mode : &reveal_duration);
            if (peek_u32(4) != 0) {
                int32_t raw = s32(peek_u32(8));
                if (cmd == 0x2e1) *field = (uint32_t)std::max(0, std::min(10, raw));
                else if (cmd == 0x2e2) *field = (uint32_t)std::max(0, std::min(2, raw));
                else *field = (uint32_t)std::max(0, std::min(4, raw));
                system_save_dirty = true;
            } else {
                sys_int[0] = *field;
            }
            return 0;
        }
        case 0x2e7: case 0x2e8: case 0x2f8: {  // auto delays：mode(4)!=0 写 value(8)，否则查询
            uint32_t* field = cmd == 0x2e7 ? &auto_base : (cmd == 0x2e8 ? &auto_glyph : &auto_voice_wait);
            if (peek_u32(4) != 0) { *field = peek_u32(8); system_save_dirty = true; }
            else sys_int[0] = *field;
            return 0;
        }
        case 0x2d6: case 0x2d7: case 0x2d8: case 0x2d9: case 0x2da: case 0x2db: case 0x2dc: case 0x2dd: {
            // 音频设置：mode(4)!=0 写 value(8)（音量 clamp 0..256；开关转 bool），否则查询
            uint32_t mode = peek_u32(4);
            if (cmd <= 0x2d8) {
                bool* f = cmd == 0x2d6 ? &audio_bgm_enabled : (cmd == 0x2d7 ? &audio_se_enabled : &audio_voice_enabled);
                if (mode != 0) { *f = peek_u32(8) != 0; system_save_dirty = true; }
                else sys_int[0] = *f ? 1 : 0;
            } else {
                uint32_t* f = cmd == 0x2d9 ? &audio_master : (cmd == 0x2da ? &audio_bgm : (cmd == 0x2db ? &audio_se : (cmd == 0x2dc ? &audio_voice : &audio_movie)));
                if (mode != 0) {
                    int32_t raw = s32(peek_u32(8));
                    *f = (uint32_t)std::max(0, std::min(256, raw));
                    system_save_dirty = true;
                } else {
                    sys_int[0] = *f;
                }
            }
            return 0;
        }
        case 0x238: case 0x239: case 0x23a: case 0x23b: case 0x23c: case 0x23d: case 0x23e: case 0x23f: {
            // 语音播放时 BGM 压低设置（ducking）
            switch (cmd) {
                case 0x239: sys_int[0] = duck_percent; break;
                case 0x23b: sys_int[0] = duck_fade_ms; break;
                case 0x23d: sys_int[0] = duck_wait_ms; break;
                case 0x23f: sys_int[0] = duck_include_fading ? 1 : 0; break;
                case 0x238: { int32_t raw = s32(peek_u32(4)); duck_percent = (uint32_t)std::max(0, std::min(100, raw)); break; }
                case 0x23a: { int32_t raw = s32(peek_u32(4)); duck_fade_ms = (uint32_t)std::max(0, std::min(2000, raw)); break; }
                case 0x23c: { int32_t raw = s32(peek_u32(4)); duck_wait_ms = (uint32_t)std::max(0, std::min(3000, raw)); break; }
                case 0x23e: duck_include_fading = peek_u32(4) != 0; break;
            }
            if (cmd == 0x238 || cmd == 0x23a || cmd == 0x23c || cmd == 0x23e) system_save_dirty = true;
            return 0;
        }
        case 0x2d3: case 0x2d4: {                                // 确认对话框设置：mode!=0 写，mode==0 读
            int idx = (cmd == 0x2d4) ? 1 : 0;
            if (peek_u32(4) != 0) confirm_dialog[idx] = peek_u32(8) != 0;
            else sys_int[0] = confirm_dialog[idx] ? 1 : 0;
            return 0;
        }
        case 0x01: quit_requested = true; return 0;              // quit runtime（ゲーム終了 按钮）
        case 0x03: reset_runtime(); return 0;                    // reset runtime（タイトルへ戻る / ゲーム終了 确认后）
        case 0x2ee: sys_int[0] = second_group_enabled ? 1 : 0; return 0;
        case 0x226: sys_int[0] = 0xffffffffu; return 0;  // 震屏剩余帧：无震屏 = -1（工具栏依赖此值判断可用）
        case 0x227: return 0;
        case 0x228: sys_int[0] = 1; return 0;             // 等待震屏：无震屏立即完成（结果 1）
        case 0xf8: {
            // 字符串字节长度：sys_int[0] = len(bytes)
            std::string s;
            try { s = resolve_strref(peek_u32(4)); } catch (const std::exception&) { s.clear(); }
            sys_int[0] = (uint32_t)s.size();
            return 0;
        }
        // ---- 鼠标手势识别（host/gesture.rs：0x350..0x368）----
        case 0x350: case 0x351: case 0x352: case 0x353: case 0x356: case 0x357: case 0x358:
        case 0x359: case 0x35a: case 0x35b: case 0x360: case 0x362: case 0x364: case 0x365:
        case 0x366: case 0x367: case 0x368:
            if (handle_gesture_cmd(cmd, nargs)) return 0;
            return 0;
        case 0x2ef:  // query skipping（cmvs-rs host::input::handle_skipping）：skip 标志或按住 action 7/8
            sys_int[0] = (message_skip || input_held(7) || input_held(8)) ? 1u : 0u;
            return 0;
        case 0x11d: {  // pixel text measurement：text(4), strref(8) → sys_int[0]=1, [1]=max 行宽(px), [2]=行数, [4]=末行宽(px)
            int ti = (int)s32(peek_u32(4));
            std::string bytes;
            try { bytes = resolve_strref(peek_u32(8)); } catch (const std::exception&) { bytes.clear(); }
            uint32_t maxw = 0, lines = 1, lastw = 0;
            if (ti >= 0 && ti < 12 && texts[ti].exists) {
                const TextObject& t = texts[ti];
                int cmode = (int)t.cn;
                int size = t.glyph_size > 0 ? t.glyph_size : 30;
                int sp = t.spacing[0];
                int limit = t.area[0] + t.area[2] - sp - size;
                int x = t.area[0];
                uint32_t cur = 0;
                auto nl = [&]() { ++lines; x = t.area[0]; cur = 0; };
                size_t i = 0;
                while (i < bytes.size()) {
                    uint8_t b = (uint8_t)bytes[i];
                    if (b == 0) break;
                    if (b == '\\' && i + 1 < bytes.size()) {
                        char c = bytes[i + 1];
                        if (c == 'n') { nl(); i += 2; continue; }
                        if (c == 'c' || c == 't') { i += 2; continue; }
                        if (c == 'w') { i += 3; continue; }
                    }
                    if (text_lead(b, cmode)) {
                        if (x >= limit) nl();
                        cur += (uint32_t)(size + sp);
                        x += size + sp;
                        if (cur > maxw) maxw = cur;
                        i += 2;
                    } else {
                        if (x >= limit) nl();
                        cur += (uint32_t)((size >> 1) + sp);
                        x += (size >> 1) + sp;
                        if (cur > maxw) maxw = cur;
                        i += 1;
                    }
                }
                lastw = cur;
            }
            sys_int[0] = 1;
            sys_int[1] = maxw;
            sys_int[2] = lines;
            sys_int[4] = lastw;
            return 0;
        }
        case 0x268: case 0x269: case 0x26a: case 0x26b: case 0x26c: case 0x26d: case 0x26e: {
            // 归档注册（cmvs-rs bootstrap 0x268..0x26e → 资源族 0x2010..0x2014/0x2019/0x201a）：
            // SP-4 slot、SP-8 path(strref)、SP-12/16/20/24 = CPZ7 每包参数（REALIVE/SEISHUNF/KUNADO 非 0）
            int rslot = (int)s32(peek_u32(4));
            std::string path;
            try { path = resolve_strref(peek_u32(8)); } catch (const std::exception&) { path.clear(); }
            uint32_t p7[4] = {0, 0, 0, 0};
            if (nargs >= 6) {
                for (int k = 0; k < 4; ++k) p7[k] = peek_u32(12 + k * 4);
            }
            if (std::getenv("VG_TRACE_ALL"))
                std::fprintf(stderr, "[archive reg cmd=%#x] slot=%d path='%s' p7=%08x,%08x,%08x,%08x\n", cmd, rslot,
                             path.c_str(), p7[0], p7[1], p7[2], p7[3]);
            if (archive_register_cb) archive_register_cb(cmd, rslot, path, p7);
            return 0;
        }
        case 0x11f: {  // text measurement：text(4), strref(8) → sys_int[0]=1, [1]=max, [2]=lines, [4]=last count
            int ti = (int)s32(peek_u32(4));
            std::string bytes;
            try { bytes = resolve_strref(peek_u32(8)); } catch (const std::exception&) { bytes.clear(); }
            uint32_t maxc = 0, lines = 1, lastc = 0;
            if (ti >= 0 && ti < 12 && texts[ti].exists) {
                const TextObject& t = texts[ti];
                int cmode = (int)t.cn;
                int size = t.glyph_size > 0 ? t.glyph_size : 30;
                int sp = t.spacing[0];
                int limit = t.area[0] + t.area[2] - sp - size;
                int x = t.area[0];
                uint32_t count = 0;
                auto nl = [&]() { ++lines; x = t.area[0]; count = 0; };
                size_t i = 0;
                while (i < bytes.size()) {
                    uint8_t b = (uint8_t)bytes[i];
                    if (b == 0) break;
                    if (b == '\\' && i + 1 < bytes.size()) {
                        char c = bytes[i + 1];
                        if (c == 'n') { nl(); i += 2; continue; }
                        if (c == 'c' || c == 't') { i += 2; continue; }
                        if (c == 'w') { i += 3; continue; }
                    }
                    bool lead = text_lead(b, cmode);
                    if (lead) {
                        if (x >= limit) nl();
                        count += 2;
                        x += size + sp;
                        if (count > maxc) maxc = count;
                        i += 2;
                    } else {
                        if (x >= limit) nl();
                        count += 1;
                        x += (size >> 1) + sp;
                        if (count > maxc) maxc = count;
                        i += 1;
                    }
                }
                lastc = count;
            }
            sys_int[0] = 1;
            sys_int[1] = maxc;
            sys_int[2] = lines;
            sys_int[4] = lastc;
            return 0;
        }
        case 0x152: {
            uint32_t wslot = peek_u32(4);
            uint32_t raw = peek_u32(12);
            MessageWindow* win = (wslot < 8 && windows[wslot].exists) ? &windows[wslot] : nullptr;
            int ti = win ? win->text : -1;
            // repeat：字形还在逐字显示时本命令保持 pc 不动，下一帧重入（不重复追加文本）
            bool resume = text_out_wait && text_out_pc == sys_pc && text_out_slot == slot;
            if (!resume) {
                std::string bytes;
                try { bytes = resolve_strref(raw); } catch (const std::exception&) { bytes.clear(); }
                int cmode = current_text_mode();
                std::string txt = decode_text_bytes(bytes, cmode);
                if (std::getenv("VG_TRACE_ALL")) std::fprintf(stderr, "[text 0x152] frame=%d cur_slot=%d mode=%d text=%s\n", (int)g_vg_frame, slot, cmode, txt.c_str());
                text_log.emplace_back((int)wslot, txt);
                if (ti >= 0 && ti < 12) {
                    TextObject& t = texts[ti];
                    t.cn = (uint8_t)cmode;
                    t.content += txt;
                    t.raw += bytes;
                    append_text_glyphs(t, bytes, message_skip || input_held(7) || input_held(8));
                    compute_text_pen(t, t.raw, t.pen);
                }
                if (on_text_cb) on_text_cb((int)wslot, txt);
                text_out_wait = true;
                text_out_win = (int)wslot;
                text_out_slot = slot;
                text_out_pc = sys_pc;
            }
            TextObject* tp = (ti >= 0 && ti < 12) ? &texts[ti] : nullptr;
            bool active = false;
            if (tp)
                for (const auto& g : tp->glyphs)
                    if (g.active) { active = true; break; }
            bool skip = message_skip || input_held(7) || input_held(8);
            bool release = input_released_set.count(0) != 0 || input_released_set.count(20) != 0;
            bool hidden = win && win->hidden;
            bool done = !active || skip || release || hidden;
            if (!done) return 1;  // 保持 pc：step() 顶部在帧边界让出并推进时钟
            if (tp && active)
                for (auto& g : tp->glyphs) g.finish();
            if (active && !skip && release) {
                input_released_set.erase(0);
                input_released_set.erase(20);
            }
            text_out_wait = false;
            text_out_win = -1;
            text_out_slot = -1;
            text_out_pc = 0;
            return 0;
        }
        case 0xa0: case 0xa4: {
            AudioEvent e;
            e.cmd = cmd;
            e.name = resolve_strref(peek_u32(4));
            if (cmd == 0xa4) {
                e.secondary = resolve_strref(peek_u32(8));
                e.fade_ms = (int)s32(peek_u32(12));
                e.loop = peek_u32(16) != 0;
            } else {
                e.fade_ms = (int)s32(peek_u32(8));
                e.loop = peek_u32(12) != 0;
            }
            audio_events.push_back(e);
            return 0;
        }
        case 0xa1: case 0xb5: {
            AudioEvent e;
            e.cmd = cmd;
            audio_events.push_back(e);
            return 0;
        }
        case 0xa2: case 0xa9: case 0xb6: {
            AudioEvent e;
            e.cmd = cmd;
            if (cmd == 0xa2) {
                e.fade_ms = (int)s32(peek_u32(4));
            } else {
                e.channel = (int)s32(peek_u32(4));
                e.fade_ms = (int)s32(peek_u32(8));
            }
            audio_events.push_back(e);
            return 0;
        }
        case 0xa6: case 0xaf: {
            AudioEvent e;
            e.cmd = cmd;
            e.channel = (int)s32(peek_u32(4));
            e.name = resolve_strref(peek_u32(8));
            e.volume = (int)s32(peek_u32(12));
            e.loop = peek_u32(16) != 0;
            audio_events.push_back(e);
            return 0;
        }
        case 0xa8: case 0xb3: {
            AudioEvent e;
            e.cmd = cmd;
            e.channel = (int)s32(peek_u32(4));
            audio_events.push_back(e);
            return 0;
        }
        case 0xb0: case 0xba: {
            AudioEvent e;
            e.cmd = cmd;
            e.channel = (int)s32(peek_u32(4));
            e.name = resolve_strref(peek_u32(8));
            e.volume = (int)s32(peek_u32(12));
            e.loop = peek_u32(16) != 0;
            audio_events.push_back(e);
            return 0;
        }
        case 0xb1: case 0xb4: {
            AudioEvent e;
            e.cmd = cmd;
            e.channel = (int)s32(peek_u32(4));
            e.loop = peek_u32(8) != 0;
            audio_events.push_back(e);
            return 0;
        }
        case 0x153: {
            int wslot = (int)s32(peek_u32(4));
            int voice = (int)s32(peek_u32(12));
            MessageWindow* win = (wslot >= 0 && wslot < 8) ? &windows[wslot] : nullptr;
            bool click = input_released_set.count(0) != 0 || input_released_set.count(20) != 0;
            if (click && message_skip) { message_skip = false; if (std::getenv("VG_TRACE_FLAGS")) std::fprintf(stderr, "[skip off] 0x153 click\n"); }
            // 快进：按住 action 7/8（skip_held），或 0x2eb 快进且允许已读跳过（read_skip）
            bool skip = input_held(7) || ((message_skip || input_held(8)) && read_skip);
            bool done = wait_auto_done || click || skip;
            if (!done) {
                waiting = true;
                wait_slot = slot;
                wait_win = wslot;
                wait_pc = sys_pc;
                wait_elapsed = 0;
                wait_voice = voice;
                wait_auto_done = false;
                if (!(win && win->hidden)) set_window_wait_cursor(win, true);
                return 1;
            }
            if (click) {
                input_released_set.erase(0);
                input_released_set.erase(20);
            }
            waiting = false;
            wait_auto_done = false;
            wait_elapsed = 0;
            wait_voice = -1;
            set_window_wait_cursor(win, false);
            return 0;
        }
        case 0x158: {
            // 0x2158 / 0x140076a40 -> 0x14005d4e0：无条件的定时等待（不依赖点击与 auto_advance 开关），
            // 计时与自动送り相同（语音同步或 text_delay_ms）
            int wslot = (int)s32(peek_u32(4));
            int voice = (int)s32(peek_u32(12));
            MessageWindow* win = (wslot >= 0 && wslot < 8 && windows[wslot].exists) ? &windows[wslot] : nullptr;
            if (!win) return 0;
            bool resume = timed_wait && timed_pc == sys_pc && timed_slot == slot;
            if (!resume) {
                if (win->hidden) return 0;
                timed_wait = true;
                timed_done = false;
                timed_slot = slot;
                timed_pc = sys_pc;
                timed_win = wslot;
                timed_elapsed = 0;
                timed_voice = voice;
                set_window_wait_cursor(win, true);
                return 1;
            }
            timed_wait = false;
            timed_done = false;
            timed_elapsed = 0;
            timed_voice = -1;
            set_window_wait_cursor(win, false);
            return 0;
        }
        case 0x280: seq_active = seq_count = seq_index = seq_start = seq_waited = 0; return 0;
        case 0x281: sys_int[0] = seq_active ? seq_index : 0xffffffffu; return 0;
        case 0x282:
            if (seq_active == 0 && seq_count != 0) {
                seq_start = seq_clock;
                seq_waited = 0;
                seq_index = 0;
                seq_active = 1;
            }
            return 0;
        case 0x283:
            if (seq_active != 0 && seq_count != 0) seq_active = 0;
            return 0;
        case 0x284:
            run_sequence(true);
            seq_active = seq_count = seq_index = seq_start = seq_waited = 0;
            return 0;
        case 0x285: sys_int[0] = seq_count; return 0;
        case 0x286: {  // append wait
            uint32_t dur = peek_u32(4);
            if (seq_count < 16) {
                SeqEntry& e = seq_entries[seq_count++];
                e = SeqEntry{};
                e.type = 0;
                e.duration = dur;
            }
            return 0;
        }
        case 0x287: {  // append camera motion：mode(4), x(8), y(12), z(16), duration(20)
            if (seq_count < 16) {
                SeqEntry& e = seq_entries[seq_count++];
                e = SeqEntry{};
                e.type = 1;
                e.args[0] = peek_u32(4);
                e.args[1] = peek_u32(8);
                e.args[2] = peek_u32(12);
                e.args[3] = peek_u32(16);
                e.duration = peek_u32(20);
            }
            return 0;
        }
        case 0x288: case 0x28b: {  // append image replacement / window child replacement
            uint32_t slot = peek_u32(4);
            uint32_t ref = peek_u32(8);
            uint32_t dur = peek_u32(12);
            if (seq_count < 16) {
                SeqEntry& e = seq_entries[seq_count++];
                e = SeqEntry{};
                e.type = (cmd == 0x28b) ? 5 : 4;
                e.args[0] = slot;
                e.duration = dur;
                try { e.name = resolve_strref(ref); } catch (const std::exception&) { e.name.clear(); }
            }
            return 0;
        }
        case 0x289: case 0x28a: {  // append world motion：slot(4), x(8), y(12), z(16), mode(20), duration(24)
            if (seq_count < 16) {
                SeqEntry& e = seq_entries[seq_count++];
                e = SeqEntry{};
                e.type = (cmd == 0x289) ? 2 : 3;
                e.args[0] = peek_u32(4);
                e.args[1] = peek_u32(8);
                e.args[2] = peek_u32(12);
                e.args[3] = peek_u32(16);
                e.mode = peek_u32(20);
                e.duration = peek_u32(24);
            }
            return 0;
        }
        case 0x1fd: case 0x1e2: case 0x1e7:
            sys_int[0] = 0xffffffffu; return 0;
        case 0x1fc:
            return 0;
        case 0x2a0: {  // 释放效果槽：slot(4)
            int slot = (int)s32(peek_u32(4));
            if (std::getenv("VG_TRACE_FLAGS"))
                std::fprintf(stderr, "[0x2a0] frame=%d sys=%llu pc=%#x slot=%d\n", g_vg_frame,
                             (unsigned long long)sys_calls, sys_pc, slot);
            release_effect_slot(slot);
            return 0;
        }
        case 0x2a2: {  // 落粒子广告牌：slot(4), name(8), width(12), height(16), duration(20), distance(24), count(28), follow(32)
            auto arg = [&](int k) { return nargs > k ? peek_u32(4 + k * 4) : 0u; };
            int slot = (int)s32(arg(0));
            std::string name;
            try { name = resolve_strref(arg(1)); } catch (const std::exception&) { name.clear(); }
            uint32_t width_bits = arg(2), height_bits = arg(3), duration_bits = arg(4), distance_bits = arg(5);
            uint32_t count = arg(6);
            bool follow = arg(7) != 0;
            float width = bits_f32(width_bits), height = bits_f32(height_bits);
            float duration = bits_f32(duration_bits), distance = bits_f32(distance_bits);
            if (std::getenv("VG_TRACE_FLAGS"))
                std::fprintf(stderr, "[0x2a2] sys=%llu slot=%d name=%s w=%g h=%g dur=%g dist=%g count=%u follow=%d\n",
                             (unsigned long long)sys_calls, slot, name.c_str(), width, height, duration, distance,
                             count, (int)follow);
            if (slot < 0 || slot >= 4 || count > 16384 || !std::isfinite(width) || !std::isfinite(height) ||
                !std::isfinite(duration) || !std::isfinite(distance) || width <= 0.0f || height <= 0.0f ||
                duration <= 0.0f) {
                return 0;
            }
            Ps2aVm::FallingEffect eff;
            eff.exists = true;
            eff.parameters[0] = width_bits; eff.parameters[1] = height_bits;
            eff.parameters[2] = duration_bits; eff.parameters[3] = distance_bits;
            eff.follow = follow;
            eff.image = name;
            eff.particles.resize(count);
            float spread = duration / 5.0f;
            auto unit = [this]() { return (float)next_random() / 32767.0f; };
            for (uint32_t id = 0; id < count; ++id) {
                float x = unit() * width - width * 0.5f;
                float z = unit() * width - width * 0.5f;
                float y = unit() * height;
                float speed = (unit() * spread - spread * 0.5f) + duration;
                Ps2aVm::FallingParticle& p = eff.particles[id];
                p.words[0] = id;
                p.words[1] = f32_bits(x);
                p.words[2] = f32_bits(y);
                p.words[3] = f32_bits(z);
                p.words[4] = f32_bits(speed);
                p.opacity = 255;
            }
            release_effect_slot(slot);
            falling_effects[slot] = std::move(eff);
            return 0;
        }
        case 0x2a8: {  // 图像碎片：slot(4), source(8), edge(12), param(16)
            auto arg = [&](int k) { return nargs > k ? peek_u32(4 + k * 4) : 0u; };
            create_fragment_effect((int)s32(arg(0)), (int)s32(arg(1)), arg(2), arg(3));
            return 0;
        }
        case 0x2ae: {  // 查询碎片效果是否完成：slot(4)；结果 0=未完成 / 0xffffffff=完成
            int slot = (int)s32(peek_u32(4));
            if (slot >= 0 && slot < 4) {
                if (fragment_effects[slot].exists)
                    sys_int[0] = fragment_effects[slot].complete ? 0xffffffffu : 0u;
                else if (effect_slot_used(slot))
                    sys_int[0] = 0xffffffffu;
                // 空槽：不写结果（reference 报错）
            }
            return 0;
        }
        case 0x2c4: {  // 定时图像替换：slot(4), name(8), duration(12), manager(16)
            int slot = (int)s32(peek_u32(4));
            std::string name;
            try { name = resolve_strref(peek_u32(8)); } catch (const std::exception&) { name.clear(); }
            uint32_t duration = peek_u32(12);
            if (std::getenv("VG_TRACE_FLAGS"))
                std::fprintf(stderr, "[0x2c4] sys=%llu slot=%d name=%s dur=%u\n", (unsigned long long)sys_calls, slot,
                             name.c_str(), duration);
            auto it = objects.find(slot);
            if (it == objects.end() || !it->second.has_draw) { sys_int[0] = 0; return 0; }
            SceneObject& old = it->second;
            const Image* old_img = vm_obj_image(old);
            // 旧图带滤镜时新图继承同一滤镜（cmvs-rs change.rs: if let Some(filter) = old_image.filter）
            std::string new_key = name;
            {
                std::string base;
                uint32_t fm = 0, fc = 0, fe = 0;
                if (decode_filtered_image_key(old.image, base, fm, fc, fe))
                    new_key = encode_filtered_image_key(name, fm, fc, fe);
            }
            const Image* new_img = (!name.empty() && image_fetch_cb) ? image_fetch_cb(new_key) : nullptr;
            if (!old_img || old_img->width <= 0 || old_img->height <= 0 || !new_img || new_img->width <= 0 ||
                new_img->height <= 0) {
                sys_int[0] = 0;
                return 0;
            }
            auto fit_draw = [](uint32_t* w, const Image* o, const Image* n) {
                if (o->width != n->width || o->height != n->height) {
                    w[2] = 0; w[3] = 0; w[4] = (uint32_t)n->width; w[5] = (uint32_t)n->height;
                    w[6] = w[6] == 0 ? 0u : ((uint32_t)n->width >> 1);
                }
            };
            // 旧对象整体保留为 previous（含子对象），效果轨道移交给新对象
            SceneObject previous = old;
            SceneObject replacement;
            replacement.shown = old.shown;
            replacement.image = new_key;
            replacement.has_image = true;
            replacement.has_draw = true;
            replacement.depth_bias = old.depth_bias;
            replacement.logical_size[0] = old.logical_size[0];
            replacement.logical_size[1] = old.logical_size[1];
            replacement.draw = old.draw;
            replacement.anim = old.anim;
            replacement.opacity = old.opacity;
            replacement.pos_motion = old.pos_motion;
            replacement.world_motion = old.world_motion;
            replacement.draw.words[21] = 256;
            fit_draw(replacement.draw.words, old_img, new_img);
            previous.anim = DrawAnimation{};
            previous.opacity = OpacityTrack{};
            previous.pos_motion = PositionMotion{};
            previous.world_motion = WorldMotion{};
            ImageChangeState ch;
            ch.duration = duration;
            ch.elapsed = 0;
            ch.previous = std::move(previous);
            if (ch.previous.has_draw) ch.previous.draw.words[21] = 256;  // 旧对象原有过渡取消（cancel_change）
            if (duration != 0) {
                // 公共区图像：min(宽,高)、顶部对齐、水平居中；仅两图 alpha 均为 255 的像素取新图（否则透明）
                int cw = std::min(old_img->width, new_img->width);
                int chh = std::min(old_img->height, new_img->height);
                Image common;
                common.width = cw;
                common.height = chh;
                common.has_alpha = true;
                common.bgra.assign((size_t)cw * (size_t)chh * 4, 0);
                int old_x = (old_img->width - cw) >> 1;
                int new_x = (new_img->width - cw) >> 1;
                for (int y = 0; y < chh; ++y) {
                    const uint8_t* orow = &old_img->bgra[((size_t)y * old_img->width + old_x) * 4];
                    const uint8_t* nrow = &new_img->bgra[((size_t)y * new_img->width + new_x) * 4];
                    uint8_t* drow = &common.bgra[(size_t)y * cw * 4];
                    for (int x = 0; x < cw; ++x) {
                        if (orow[x * 4 + 3] == 255 && nrow[x * 4 + 3] == 255) {
                            drow[x * 4 + 0] = nrow[x * 4 + 0];
                            drow[x * 4 + 1] = nrow[x * 4 + 1];
                            drow[x * 4 + 2] = nrow[x * 4 + 2];
                            drow[x * 4 + 3] = 255;
                        }
                    }
                }
                SceneObject common_obj;
                common_obj.inline_img = std::move(common);
                common_obj.has_draw = true;
                common_obj.draw = replacement.draw;
                common_obj.draw.words[21] = 256;
                fit_draw(common_obj.draw.words, old_img, new_img);
                common_obj.logical_size[0] = old.logical_size[0];
                common_obj.logical_size[1] = old.logical_size[1];
                ch.common = std::move(common_obj);
                ch.has_common = true;
                replacement.draw.words[21] = 0;
            }
            cancel_image_change(slot);  // 丢弃同一槽位旧过渡（若有）
            objects[slot] = std::move(replacement);
            if (duration != 0) {
                ch.active = true;
                image_changes[slot] = std::move(ch);
            } else {
                image_changes.erase(slot);
                objects[slot].draw.words[21] = 256;
            }
            sys_int[0] = 1;
            return 0;
        }
        case 0x2c5: {  // 取消图像替换，恢复 alpha 因子 256
            int slot = (int)s32(peek_u32(4));
            if (objects.count(slot)) cancel_image_change(slot);
            return 0;
        }
        case 0x2c6: {  // 查询图像替换是否进行中
            int slot = (int)s32(peek_u32(4));
            sys_int[0] = image_change_active(slot) ? 1u : 0u;
            return 0;
        }
        case 0x2c7: {  // 等待图像替换完成：slot(4), skippable(8)；结果 0=正常完成 / 1=跳过
            int obj_slot = (int)s32(peek_u32(4));
            bool skippable = peek_u32(8) != 0;
            change_wait = -1;
            if (!image_change_active(obj_slot)) {
                sys_int[0] = change_skip_result ? 1u : 0u;
                change_skip_result = false;
                return 0;
            }
            bool click = input_released_set.count(0) || input_released_set.count(20);
            if (click && message_skip) { message_skip = false; if (std::getenv("VG_TRACE_FLAGS")) std::fprintf(stderr, "[skip off] 0x2c7 click\n"); }
            bool skip = !effects_enabled || message_skip || input_held(7) || input_held(8);
            if (skippable && (skip || click)) {
                cancel_image_change(obj_slot);
                if (click) {
                    input_released_set.erase(0);
                    input_released_set.erase(20);
                }
                sys_int[0] = 1;
                return 0;
            }
            change_wait = obj_slot;
            change_wait_slot = slot;
            change_wait_pc = sys_pc;
            change_wait_skip = skippable;
            sys_int[0] = 0;
            return 1;
        }
        case 0x91: case 0x92: case 0x93: case 0x94:
            handle_bootstrap(cmd, nargs);
            return 0;
        default:
            break;
    }
    if (cmd == 0x87 || (cmd >= 0x210 && cmd <= 0x215) || cmd == 0x21b) {
        if (handle_buttons(cmd, nargs)) return 0;
    }
    if (cmd == 0x216 || cmd == 0x217 || cmd == 0x21a) {
        if (handle_button_input(cmd, nargs)) return 0;
    }
    if (is_input_query(cmd)) return handle_input_query(cmd);
    if (is_input_consume(cmd)) { handle_input_consume(cmd); return 0; }
    if (cmd == 0x56 || (cmd >= 0x58 && cmd <= 0x6e) || cmd == 0x7d || cmd == 0x9c || cmd == 0x126 ||
        (cmd >= 0x260 && cmd <= 0x264)) {
        if (handle_camera(cmd, nargs)) return 0;
    }
    if (handle_window(cmd, nargs)) return 0;
    if (handle_text_object(cmd, nargs)) return 0;
    switch (cmd) {
        case 0x20: case 0x21: case 0x22: case 0x23: case 0x25: case 0x26: case 0x27: case 0x28:
        case 0x2a: case 0x2d: case 0x2e: case 0x2f: case 0x30: case 0x32: case 0x33: case 0x34:
        case 0x35: case 0x38: case 0x3b: case 0x3f: case 0x40: case 0x42: case 0x43: case 0x44:
        case 0x45: case 0x46: case 0x47: case 0x48: case 0x49: case 0x4a: case 0x4b: case 0x4c:
        case 0x50: case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75:
        case 0x250: case 0x2cb: case 0x321: case 0x322:
        case 0x1ea: case 0x1eb: case 0x1ec: case 0x1ed: case 0x1ee:
        case 0x1ef: case 0x1f0: case 0x1f1: case 0x1f2: case 0x1f3:
        case 0x1f4: case 0x1f5: case 0x1f6: case 0x1f7: case 0x1f8:
            handle_scene(cmd, nargs);
            return 0;
        default:
            break;
    }
    return 0;
}

struct SysRingEntry { uint32_t pc; uint32_t cmd; int slot; };
static SysRingEntry g_sys_ring[256];
static int g_sys_ring_n = 0;

void ps2a_dump_ring(FILE* f) {
    int n = g_sys_ring_n < 256 ? g_sys_ring_n : 256;
    for (int i = 0; i < n; ++i) {
        const SysRingEntry& e = g_sys_ring[(g_sys_ring_n - n + i) & 255];
        std::fprintf(f, "  slot=%d pc=%#x cmd=%#x\n", e.slot, e.pc, e.cmd);
    }
}

void Ps2aVm::run_system(uint32_t sys_pc, uint16_t cmd, uint32_t end, int nargs) {
    ++sys_calls;
    g_sys_ring[g_sys_ring_n & 255] = SysRingEntry{sys_pc, cmd, slot};
    ++g_sys_ring_n;
    int before_slot = slot;
    uint32_t before_pc = pc;
    int r = handle_system(sys_pc, cmd, nargs);
    if (snapshot_loaded) { snapshot_loaded = false; return; }  // 0x2b5 读档已替换 VM 状态
    if (r == 1) return;
    if (slot != before_slot || pc != before_pc) return;
    discard(nargs * 4);
    pc = end;
}

bool Ps2aVm::pump_one(std::string* err) {
    int r = step();
    if (r < 0) {
        if (err) *err = error;
        return false;
    }
    if (r == 2) {
        try {
            run_system(pending_pc, pending_cmd, pending_end, pending_nargs);
        } catch (const std::exception& e) {
            error = e.what();
            if (err) *err = error;
            return false;
        }
    }
    return true;
}

}  // namespace vgemu
