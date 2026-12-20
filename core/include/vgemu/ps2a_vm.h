// VGEmu core — PS2A (CMVS) 脚本虚拟机
// 语义与 G:/VGEmu/tools/ps2a_vm.py 原型一致（参考 cmvs-rs 的 vm/{bytecode,evaluate,machine}.rs）
#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "vgemu/pb3.h"
#include "vgemu/cmv.h"
#include "vgemu/cvns_scene.h"

namespace vgemu {

// ---------------- 脚本容器 ----------------
struct Ps2aScript {
    // PSS0 is the early CVNS container; its system command numbers need the
    // selected CVNS profile translation before dispatch.
    bool is_pss0 = false;
    uint32_t version_raw = 0;
    uint32_t key = 0;
    uint32_t label_count = 0;
    uint32_t code_size = 0;
    uint32_t data_size = 0;
    uint32_t text_size = 0;
    uint32_t entry_pc = 0;
    uint32_t compressed_size = 0;
    uint32_t decoded_size = 0;
    uint32_t reserved = 0;
    std::vector<uint32_t> labels;
    std::vector<uint8_t> code;
    std::vector<uint8_t> data;
    std::vector<uint8_t> text;

    bool parse(const uint8_t* raw, size_t len, std::string* err = nullptr);
    // 原始字节（Shift-JIS），越界/未终止返回 false
    bool text_cstring(uint32_t off, std::string& out) const;
    bool data_cstring(uint32_t off, std::string& out) const;
};

// ---------------- 解码后的表达式/指令 ----------------
struct Ps2aExpr;
struct Ps2aTerm {
    // kind: 0 scalar, 1 nested, 2 indexed, 3 op
    int kind = 0;
    uint16_t tag = 0;    // scalar tag / nested tag / indexed tag / opcode
    uint32_t raw = 0;    // scalar payload / indexed base
    uint16_t stride = 0; // indexed stride
    std::shared_ptr<Ps2aExpr> sub;
    std::vector<std::shared_ptr<Ps2aExpr>> idx;
};

struct Ps2aExpr {
    uint32_t pc = 0;
    uint16_t kind = 0;  // 0x200 int / 0x201 string / 0x202 float
    uint32_t end = 0;
    std::vector<Ps2aTerm> terms;
};

struct Ps2aInsn {
    enum Kind {
        Expr, Jump, CJump, CmpJump, LongJump, Label, StackAdj, SRet, Simple, StackImm, System
    };
    Kind kind = Simple;
    uint32_t pc = 0;
    uint32_t end = 0;
    uint16_t op = 0;
    uint32_t a = 0;
    uint32_t b = 0;
    std::shared_ptr<Ps2aExpr> expr;
};

struct Ps2aImage {
    std::string name;
    std::shared_ptr<Ps2aScript> script;
    std::vector<uint8_t> data;
    std::vector<Ps2aInsn> insns;
    std::vector<uint32_t> pcs;
    std::map<uint32_t, uint32_t> index;
    std::set<uint32_t> targets;
    uint8_t text_mode = 0;  // 文本解码模式：0=日文 CP932 / 1=汉化补丁 SJIS 映射表（ハピメア mai/sc）/ 2=GBK（天津罪 Pk/Scripts.pk）

    bool build(const std::string& n, std::shared_ptr<Ps2aScript> sc, std::string* err = nullptr);
};

// Shift-JIS -> UTF-8（Windows 用代码页 932；其他平台暂原样返回）
std::string cp932_to_utf8(const std::string& in);
std::string gbk_to_utf8(const std::string& in);
void set_vg_debug_frame(int f);
extern int g_vg_frame;  // 测试用：vgtest 帧号（仅调试日志）

// 汉化补丁映射：Shift-JIS 码 -> Unicode（从 PC 汉化版内存导出的 65536 项表）
std::string cn_code_to_utf8(uint32_t code);
// 可选：用外部借字映射表覆盖默认的 ハピメア 表（不同汉化补丁的借字码位分配不同）。
// 文件格式：65536 个 uint16 小端（131072 字节），下标 = SJIS 码，值 = Unicode 码位（0x003f=未映射）。
// 加载成功返回 true；失败返回 false 并保持原表。ps2a_reset_cn_map() 恢复默认表。
bool ps2a_load_cn_map_file(const std::string& path, std::string* err = nullptr);
void ps2a_reset_cn_map();
bool ps2a_cn_map_is_custom();
// 字形光栅器当前是否处于汉化文本模式（渲染器在绘制汉化 TextObject 前设置）
void set_glyph_mode(int mode);
int glyph_mode();
// 字形码 -> UTF-8（汉化模式下查表，否则按 CP932）
std::string glyph_code_to_utf8(uint32_t code);

// ---------------- 场景/窗口绘制状态（对应 cmvs-rs render/scene.rs ObjDrawState） ----------------
struct ObjDrawState {
    uint32_t words[22];

    ObjDrawState() {
        for (int i = 0; i < 22; ++i) words[i] = 0;
        words[1] = 1;            // blend mode: 1 alpha
        words[17] = 255;         // opacity
        words[18] = 0x3f800000u; // scale x = 1.0f
        words[19] = 0x3f800000u; // scale y = 1.0f
        words[21] = 256;         // fade factor
    }
    void set_source(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
        words[2] = x; words[3] = y; words[4] = w; words[5] = h;
    }
    void set_origin(uint32_t x, uint32_t y) { words[6] = x; words[7] = y; }
    void set_position(uint32_t x, uint32_t y) { words[8] = x; words[9] = y; }
    void set_layer(uint32_t v) { words[10] = v; }
    void set_opacity(uint32_t v) {
        int32_t s = (int32_t)v;
        words[17] = (uint32_t)(s < 255 ? s : 255);
    }
};

struct AnimFrame {
    int32_t next = 0;
    int16_t words[6] = {0, 0, 0, 0, 0, 0};
    uint32_t duration = 0;
};

struct DrawAnimation {
    bool playing = false;
    uint32_t start = 0, current = 0, elapsed = 0;
    AnimFrame frames[64];

    void apply(uint32_t frame, ObjDrawState& d) const {
        if (frame >= 64) return;
        const AnimFrame& f = frames[frame];
        for (int i = 0; i < 4; ++i) d.words[2 + i] = (uint32_t)(int32_t)f.words[i];
        for (int i = 0; i < 2; ++i)
            if (f.words[4 + i] >= 0) d.words[6 + i] = (uint32_t)(int32_t)f.words[4 + i];
    }
    void start_at(uint32_t frame, ObjDrawState& d) {
        playing = true; start = frame; current = frame; elapsed = 0;
        apply(frame, d);
    }
    int32_t advance(uint32_t delta, ObjDrawState& d) {
        if (!playing) return 0;
        elapsed += delta < 200 ? delta : 200;
        for (int n = 0; n < 64; ++n) {
            const AnimFrame& f = frames[current];
            if (f.duration > elapsed) return 0;
            if (f.next < 0) return f.next;
            elapsed -= f.duration;
            current = (uint32_t)f.next;
            apply(current, d);
        }
        return 0;
    }
};

struct OpacityKey {
    int32_t next = 0;
    int32_t value = 0;
    uint32_t hold = 0;
    uint32_t duration = 0;
};

struct OpacityTrack {
    bool exists = false;
    bool playing = false;
    int32_t base = 0;
    uint32_t start = 0, current = 0, elapsed = 0;
    OpacityKey keys[8];

    void advance(uint32_t delta, ObjDrawState& d) {
        if (!exists || !playing) return;
        elapsed += delta < 200 ? delta : 200;
        OpacityKey key = keys[current];
        if (key.duration > elapsed) {
            if ((key.hold & 0xff) == 0) {
                uint32_t span = (uint32_t)(key.value - base) * elapsed;
                int32_t step = (int32_t)span / (int32_t)key.duration;
                d.words[17] = (uint32_t)(base + step);
            }
            return;
        }
        for (int n = 0; n < 8; ++n) {
            key = keys[current];
            base = key.value;
            d.words[17] = (uint32_t)key.value;
            if (key.next < 0) { playing = false; return; }
            elapsed -= key.duration;
            current = (uint32_t)key.next;
            if (keys[current].duration > elapsed) return;
        }
    }
};

struct Camera {
    uint32_t words[40];

    Camera();
    float f(int i) const;
    void setf(int i, float v);
    void stop_move(bool finish);
    void advance_move(uint32_t delta);
    void project(uint32_t mode, float x, float y, float z, float offset, float reference,
                 float out[3]) const;
};

struct PositionKey {
    int32_t next = -1;
    int16_t xy[2] = {0, 0};
    uint32_t mode = 0;
    uint32_t duration = 0;
};
struct PositionMotion {
    bool exists = false;
    bool playing = false;
    int16_t base[2] = {0, 0};
    uint32_t start = 0, current = 0, elapsed = 0;
    PositionKey keys[16];
    void start_at(const struct ObjDrawState& d, uint32_t key);
    void advance(uint32_t delta, struct ObjDrawState& d);
};

// 3D 世界坐标运动（0x289/0x28a，对应 cmvs-rs render/scene/world_motion.rs）：
// 对 draw.words[11..13]（f32 位模式 XYZ）按 mode/duration 插值，结束时吸附到目标。
struct WorldMotion {
    bool active = false;
    uint32_t base[3] = {0, 0, 0};
    uint32_t xyz[3] = {0, 0, 0};
    uint32_t mode = 0, duration = 0, elapsed = 0;
    void advance(uint32_t delta, uint32_t* words);
};

struct SceneObject {
    bool shown = true;
    uint32_t flags = 0x7fffffffu;
    std::map<int, SceneObject> children;
    std::string image;
    bool has_image = false;
    Image inline_img;   // 内联图像（存档缩略图/场景视频帧等，width>0 时优先于 image 文件名）
    bool has_draw = false;
    float depth_bias = 0;
    ObjDrawState draw;
    DrawAnimation anim;
    OpacityTrack opacity;
    PositionMotion pos_motion;
    WorldMotion world_motion;
    uint32_t logical_size[2] = {0, 0};

    SceneObject* target(int child) {
        if (child < 0) return this;
        if (child >= 768) return nullptr;
        auto it = children.find(child);
        return it == children.end() ? nullptr : &it->second;
    }
    const SceneObject* target(int child) const {
        if (child < 0) return this;
        if (child >= 768) return nullptr;
        auto it = children.find(child);
        return it == children.end() ? nullptr : &it->second;
    }
};

struct AudioEvent {
    uint16_t cmd = 0;
    int channel = 0;
    std::string name;
    std::string secondary;
    int volume = 0;
    int fade_ms = 0;
    bool loop = false;
};

// 单个已排版的字形及其逐字显示（reveal）计时状态（对应 cmvs-rs RecordedGlyph）
struct TextGlyph {
    uint32_t code = 0;
    int x = 0, y = 0;  // 相对 text.position 的字形坐标（与 layout_text 的 PlacedGlyph 一致）
    int size = 0;
    uint32_t color = 0xffffff;
    uint32_t decoration_color = 0xffffff;
    uint32_t gradient = 0;      // 0 纯色 / 1..3 渐变（当前渲染器都按竖向渐变处理）
    uint32_t outline_mode = 0;  // 0 无描边
    uint32_t delay_ms = 0, elapsed_ms = 0, duration_ms = 350;
    bool active = false, shown = true;
    uint32_t opacity = 255;
    uint32_t reveal_mode = 0;   // 0 延迟后直接出现 / 1 淡入 / 2 擦除（从左到右）
    uint32_t reveal_width = 0;
    void finish() {
        active = false; delay_ms = 0; shown = true; opacity = 255; reveal_width = (uint32_t)size + 4;
    }
    void advance(uint32_t delta) {
        if (!active) return;
        uint32_t available = delta > delay_ms ? delta - delay_ms : 0;
        delay_ms = delay_ms > delta ? delay_ms - delta : 0;
        if (available == 0 && (delay_ms != 0 || reveal_mode != 0)) return;
        shown = true;
        elapsed_ms += available;
        if (reveal_mode == 0 || elapsed_ms >= duration_ms) {
            finish();
        } else if (reveal_mode == 1) {
            opacity = duration_ms ? (uint32_t)((255ull * elapsed_ms) / duration_ms) : 255;
        } else if (reveal_mode == 2) {
            reveal_width = duration_ms ? (uint32_t)(((uint64_t)elapsed_ms * (uint64_t)(size + 4)) / duration_ms) : (uint32_t)(size + 4);
        } else {
            finish();
        }
    }
};

struct TextObject {
    bool exists = false;
    int glyph_size = 27;
    int spacing[2] = {0, 0};
    uint32_t color = 0xffffff;
    uint32_t decoration_color = 0xffffff;
    int decoration = 0;
    int reveal[2] = {0, 0};
    int char_delay = 100;
    int layer = 1;
    bool visible = true;
    int area[4] = {0, 0, 0, 0};
    int cursor[2] = {0, 0};
    int pen[2] = {0, 0};  // 追加文本后的笔位终点（等待光标用）
    int position[2] = {0, 0};
    int logical_size[2] = {1280, 720};
    uint32_t outline_mode = 2;
    uint32_t glyph_parameter = 0;
    bool ruby = false, ruby_every_line = false;
    int ruby_size = 12, ruby_spacing = 0;
    uint32_t glyph_capacity = 196;
    uint32_t scale_bits = 0x3f800000u;
    uint8_t cn = 0;       // 文本解码/光栅模式：0=日文 CP932 / 1=汉化映射表 / 2=GBK
    std::string content;  // 通过 0x152 追加的文本（UTF-8）
    std::string raw;      // 通过 0x152 追加的原始 CP932 字节（供排版）
    // 0x152 追加时记录的字形表（含逐字显示计时）；为空时渲染器回退到 layout_text（如读档恢复的文本）
    std::vector<TextGlyph> glyphs;
    // 直接文本（0x10b）按笔位（0x10c）放置的多段文本：每段自带起点（选择支按钮标签等）
    struct TextRun {
        int x = 0, y = 0;
        std::string raw;  // 原始 CP932 字节
    };
    std::vector<TextRun> runs;
};

struct WindowButton {
    bool enabled = false;
    uint16_t states[5][6] = {};  // 每状态 6 个 u16：源 x,y,w,h + 原点 x,y
    uint16_t hit[4] = {0, 0, 0, 0};  // 命中矩形（相对窗口位置）
    uint32_t state_word = 0;     // 低 16 位为当前显示状态
};

struct MessageWindow {
    bool exists = false;
    int text = 0;
    bool visible = false;
    bool hidden = false;
    int position[2] = {0, 0};
    int size[2] = {0, 0};
    int switch_positions[2][2] = {{0, 0}, {0, 0}};
    uint32_t cursor_mode = 0;
    int cursor_offset[2] = {0, 0};
    bool position_switch = false;
    SceneObject object;
    WindowButton buttons[32];  // 窗口按钮 i 使用场景子对象 i+16
    int pressed_button = -1;
};

// ---------------- VM ----------------
class Ps2aVm {
public:
    using Object = SceneObject;

    struct Callback {
        int slot = 0;
        uint32_t target = 0;
        uint32_t params[3] = {0, 0, 0};
        bool enabled = false;
    };

    // ---- 宿主回调 ----
    std::function<bool(const std::string& name, std::vector<uint8_t>& out)> load_script_cb;
    // 归档注册（0x2268..0x226e）：slot、路径、4 个 CPZ7 每包参数（directory_step_xor/file_step_xor/seed_add/resource_seed_xor）
    std::function<void(uint16_t cmd, int slot, const std::string& path, const uint32_t params[4])> archive_register_cb;
    // 宿主 load_script_cb 最近一次加载的是否为汉化补丁脚本（mai/sc）
    uint8_t load_text_mode = 0;  // load_script_cb 最近一次加载的脚本文本模式（0/1/2）
    // 屏幕捕获（0x304 请求 / 0x305 释放 / 0x306 查询 / 0x3c 交给对象 / 0x3d/0x3e 立即读帧）
    bool capture_requested = false;
    bool capture_valid = false;
    Image capture_image;
    void offer_frame_for_capture(const uint8_t* rgba, int w, int h);
    std::function<bool(const std::string& name)> image_exists_cb;
    std::function<bool(const std::string& name, int& w, int& h, bool& alpha)> image_meta_cb;
    std::function<void(int slot, const std::string& text)> on_text_cb;
    // replace main script 时把名字重定向（测试用：把 main.ps3 换成指定剧情脚本）
    std::function<std::string(const std::string& name)> script_redirect_cb;

    explicit Ps2aVm(std::shared_ptr<Ps2aScript> entry_script);
    int current_text_mode() const;

    // ---- 执行接口 ----
    // step() 返回值：0 = 正常；1 = yield(SYSTEM 0000)；2 = 待处理系统命令；-1 = 错误
    int step();
    void run_system(uint32_t pc, uint16_t cmd, uint32_t end, int nargs);

    // 便捷：跑到下一条系统命令/错误/yield 并处理之；返回 false 表示错误
    bool pump_one(std::string* err = nullptr);

    // ---- 输入 ----
    void press(int action, bool down);
    bool input_released(int action) const;
    bool input_pressed(int action) const;
    bool input_held(int action) const;
    void set_pointer(int x, int y) {
        pointer_moved = (x != pointer[0] || y != pointer[1]);
        pointer[0] = x;
        pointer[1] = y;
    }
    // F1..F12 功能键（0x34d 开启后由 0x34e 读取；每帧一次性脉冲，对应 cmvs-rs ActionInput::press_function_keys）
    void press_function_key(int key);
    // 每帧结束时清理边沿（pressed/released + 功能键脉冲），对应 cmvs-rs 的 clear_edges；held 保留
    void clear_input_edges() {
        input_released_set.clear(); input_pressed_set.clear(); function_key = 0;
        for (int i = 0; i < 4; ++i) { mouse_pressed[i] = false; mouse_released[i] = false; }
    }

    // ---- 选择支按钮组（0x210..0x21b，对应 cmvs-rs runtime/buttons.rs）----
    struct ButtonImage {
        int child = 0;
        int16_t crop[4] = {0, 0, 0, 0};   // 源裁剪矩形 x,y,w,h（写到 draw.words[2..6]）
        int16_t origin[2] = {0, 0};       // 绘制原点 x,y（写到 draw.words[6..8]）
    };
    struct ChoiceButton {
        uint32_t id = 0;
        bool enabled = true;
        int32_t rect[4] = {0, 0, 0, 0};   // 命中矩形 x,y,w,h（脚本坐标）
        int32_t links[4] = {-1, -1, -1, -1};
        ButtonImage images[4];            // 0 普通 / 1 悬停 / 2 按下 / 3 禁用
    };
    struct ButtonGroup {
        bool exists = false;
        int object = -1;                  // 所属场景对象槽位
        std::vector<ChoiceButton> buttons;
        int current = -1;                 // 当前悬停按钮索引
        bool pressed_visual = false;
        int press_target = -1;
    };
    ButtonGroup button_groups[6];
    bool button_merged_states = false;    // 0x87：合并悬停/按下状态图
    int pointer[2] = {0, 0};              // 指针位置（脚本坐标）
    bool has_enabled_button() const;

    // ---- 状态（公开给引擎/测试） ----
    std::shared_ptr<Ps2aImage> images[4];
    int slot = 0;
    uint32_t pc = 0;
    std::vector<int32_t> integers;
    std::vector<uint8_t> bits;
    std::vector<float> floats;
    std::vector<std::string> strings;
    // 消息历史（对话记录/backlog）：0x12f 清空、0x130 计数、0x131..0x135 查询、0x136 追加
    // （CVNS 变体 0x52c/0x52d/0x536/0x537）；strings[0..3]=说话人/名字/正文/语音等，words[0..5]=元数据
    struct HistoryEntry {
        std::array<std::string, 4> strings;
        std::array<uint32_t, 6> words{};
    };
    std::deque<HistoryEntry> history;
    uint32_t sys_int[7] = {0};
    uint32_t sys_float[4] = {0};
    uint32_t result = 0;
    bool condition = false;
    std::string string_buffer;
    std::vector<uint8_t> stack;
    std::vector<int64_t> frames;
    std::vector<int> cross_calls;
    uint32_t repeat_count = 0;
    uint32_t now_ms = 0;
    uint32_t marked_at = 0;
    uint32_t timers[10] = {0};
    uint32_t rng_state = 12345;
    std::map<uint32_t, Callback> callbacks;
    bool callbacks_enabled = false;     // 0x89 自动回调开关（settings 0x2089）
    bool callbacks_suspended = false;   // 0x8c 暂停自动回调（settings 0x208c）
    bool resume_run = true;             // 运行入口（首次运行或 yield 后）：派发到期的自动回调
    std::map<int, Object> objects;
    TextObject texts[12];
    MessageWindow windows[8];
    Camera cameras[2];
    uint32_t clear_color = 0;  // 0x202cb 场景清屏色（0xRRGGBB）
    // 全屏渐变遮罩（0x220 创建 / 0x221 释放 / 0x222 完成 / 0x223 剩余 / 0x224 等待）
    struct FadeState {
        bool exists = false;
        uint32_t direction = 0;  // 0 淡入遮罩（渐黑/渐显色）, 1 淡出遮罩
        uint32_t color = 0;      // 0xRRGGBB
        uint32_t duration = 0;   // ms
        int order = 0;
        uint32_t elapsed = 0;
        bool finished = false;
        int opacity = 0;
    };
    FadeState fade;
    bool fade_wait = false;           // 0x224 等待渐变完成（每帧让出）
    bool effects_enabled = true;      // 0x2d1 画面效果开关
    // ---- 设置（对应 cmvs-rs SettingsHost / AudioHost，默认值来自 cmvs.cfg）----
    std::string font_face = "\x82\x6c\x82\x72 \x83\x53\x83\x56\x83\x62\x83\x4e";  // ＭＳ ゴシック (SJIS)
    uint32_t text_outline = 1;        // 0x2df TEXT_GANG=1
    uint32_t text_bold = 0;           // 0x2e0 TEXT_BOLD=0
    uint32_t text_speed = 2;          // 0x2e1 TEXT_WAIT=2
    uint32_t reveal_mode = 1;         // 0x2e2 EFFECT_TYPE=1
    uint32_t reveal_duration = 1;     // 0x2e3 EFFECT_TIMER=1
    bool read_skip = true;            // 0x2e4 READ_SKIP=1
    bool auto_advance = false;        // 0x2e5 自动推进（运行期开关）
    bool active_draw = true;          // 0x2d5 ACTIVE_DRAW=1
    bool message_skip = false;        // 0x2eb 快进
    uint32_t auto_base = 6;           // 0x2e7 AUTO_MODE_1=6
    uint32_t auto_glyph = 10;         // 0x2e8 AUTO_MODE_2=10
    uint32_t auto_accel = 0;          // AUTO_MODE_3=0
    uint32_t auto_voice_wait = 5;     // 0x2f8 AUTO_MODE_4=5
    bool auto_voice_sync = true;      // 0x2e6 AUTO_VOICE_SYNC=1
    uint32_t cursor_auto_clear = 2;   // 0x2e9 MOUSE_INFO AUTO_CLEAR=2
    uint32_t voice_cut_mode = 2;      // 0x2d0 VOICE_CUT_MODE=2
    uint32_t aspect_mode = 0;         // 0x2fc/0x2fd 画面比例模式
    bool aspect_scaling = true;       // 0x2c9/0x2ca 画面比例缩放
    uint32_t others_display_use = 0;  // 0x2ff 其他显示器显示
    int cursor_id = 0;                // 0x99 鼠标指针样式（1..5）
    // 0x2d6..0x2dd 音频设置（256 制）
    bool audio_bgm_enabled = true, audio_se_enabled = true, audio_voice_enabled = true;
    uint32_t audio_master = 32, audio_bgm = 160, audio_se = 192, audio_voice = 224, audio_movie = 224;
    // 0x238..0x23f 语音播放时 BGM 压低（VOICE_FADE_*）
    uint32_t duck_percent = 20, duck_fade_ms = 600, duck_wait_ms = 1200;
    bool duck_include_fading = true;
    bool pointer_moved = false;
    bool popup_enabled = false;         // 0x2cd 设置 / 0x2ce 查询（弹窗开启时工具栏禁用）
    bool second_group_enabled = false;  // 0x2ee 查询第二菜单组
    bool function_keys_enabled = false; // 0x34d 开启功能键上报（cmvs-rs ActionInput::function_keys）
    uint32_t function_key = 0;          // 0x34e 读取 / 0x34f 清除（1..12 = F1..F12 本帧刚按下，0 = 无）
    bool fullscreen = false;            // 0x163 查询 / 0x164 设置（桌面播放器为窗口模式）
    uint32_t render_mode = 0;           // 0x16c 查询 / 0x16d 设置
    bool confirm_dialog[2] = {false, false};  // 0x2d3 / 0x2d4 确认对话框设置（DLG_LOAD / DLG_SAVE）
    bool quit_requested = false;        // SYSTEM 0001：脚本请求退出游戏（对应 cmvs-rs Runtime.quit）
    // 0x13d 字体选择对话框回调（平台层注入：输入当前字体名 Shift-JIS，返回新字体名；空 = 取消）
    std::function<std::string(const std::string&)> font_dialog_cb;
    // 0x2b8 缩略图：抓取当前帧 RGBA（width*height*4，1280x720），由引擎注入
    std::function<bool(std::vector<uint8_t>& rgba, int& w, int& h)> frame_capture_cb;
    // 0x308/0xc0 视频读取回调（由引擎注入：从 video 包读取 .cmv 文件）
    std::function<bool(const std::string& name, std::vector<uint8_t>& out)> movie_load_cb;
    // 遮罩转场图像读取回调（由引擎注入：fetch_image）
    std::function<const Image*(const std::string& name)> image_fetch_cb;

    // ---- CMV 场景视频对象（0x308/0x309/0x30a..0x30c/0x31a/0x31e）----
    struct SceneMovieSegment { bool looping = false; uint32_t start = 0, end = 0; };
    struct SceneMovie {
        bool exists = false;
        int object_slot = -1;
        std::string name;
        std::vector<uint8_t> data;
        CmvIndex index;
        uint32_t frame = 0;
        SceneMovieSegment segments[16];
        int current = 0;
        int pending = -1;
        bool active = false, paused = false;
        uint32_t elapsed = 0, last_tick = 0;
        uint32_t mode = 0, stop_frame = 0;
    };
    SceneMovie scene_movies[3];
    // ---- CMV 全屏视频（0xc0/0xc1/0xc2）----
    struct FullMovie {
        bool active = false;
        std::string name;
        std::vector<uint8_t> data;
        CmvIndex index;
        uint32_t frame = 0;
        uint32_t elapsed = 0;
        std::vector<uint8_t> rgba;  // RGBA 当前帧
        int w = 0, h = 0;
    };
    FullMovie full_movie;
    uint32_t movie_clock_ms = 0;
    void advance_movies(uint32_t ms);
    void apply_movie_frame(SceneMovie& m, const std::vector<uint8_t>& rgba, int w, int h);
    // ---- 遮罩转场（0x22a..0x22d 通道0 / 0x234..0x237 通道1）----
    struct MaskTransition {
        bool exists = false;
        bool put = true;          // true=显示对象，false=隐藏并销毁对象
        int slot = -1;            // 目标场景对象槽位
        uint32_t duration = 0;    // ramp + width
        uint32_t elapsed = 0;
        Image mask;               // 遮罩图像（BGRA，取绿色通道）
    };
    MaskTransition masks[2];
    int mask_wait = -1;           // 正在等待的遮罩通道
    bool mask_wait_skip = false;  // 等待是否可点击跳过
    bool mask_skip_result = false;
    bool fade_skip_result = false;
    int wait_slot = -1; uint32_t wait_pc = 0;  // 0x153 等待：发起脚本槽位 / 指令 pc
    int wait_win = -1;                          // 0x153 等待：对白窗口槽位
    int fade_slot = -1; uint32_t fade_pc = 0;
    // CVNS 场景等待（0x58c/0x58e/0x592）
    int cvns_wait_slot = -1; uint32_t cvns_wait_pc = 0; uint16_t cvns_wait_cmd = 0;
    int cvns_wait_win = -1;            // 0x512/0x610 等待对应的文本窗口
    int cvns_wait_msg = -1;            // 0x520/0x611 等待对应的消息框（等待光标）
    uint16_t cvns_wait_resume_cmd = 0; uint32_t cvns_wait_resume_pc = 0;  // 等待结束后重新执行时跳过一次副作用
    // CVNS 场景状态（图像缓冲 / 精灵 / 渐变）
    CvnsScene cvns;
    int mask_slot = -1; uint32_t mask_pc = 0;
    int strip_slot = -1; uint32_t strip_pc = 0;
    void advance_masks(uint32_t ms);
    void finish_mask(int channel);
    // ---- 条带擦除转场（0x22f/0x230/0x231/0x232/0x233）----
    struct StripWipe {
        bool exists = false;
        bool finished = false;
        bool cover = false;       // mode<10 完成后留下的全屏纯色遮挡
        uint32_t mode = 0, color = 0, size = 0, duration = 0, layer = 0;
        uint32_t elapsed = 0;
        struct Strip { uint32_t base[2] = {0, 0}, full[2] = {0, 0}; uint32_t pos[2] = {0, 0}, sz[2] = {0, 0}; };
        std::vector<Strip> strips;
    };
    StripWipe strip;
    bool strip_wait = false;
    bool strip_wait_skip = false;
    bool strip_skip_result = false;
    void advance_strip(uint32_t ms);
    void finish_strip();
    // ---- 定时图像替换（0x2c4 执行 / 0x2c5 取消 / 0x2c6 查询 / 0x2c7 等待，cmvs-rs render/scene/change.rs）----
    // 过渡期间保留旧对象（previous，alpha 因子 256→0）与不透明公共区（common，按新图像素），新对象 alpha 因子 0→256。
    struct ImageChangeState {
        bool active = false;
        SceneObject previous;
        SceneObject common;
        bool has_common = false;
        uint32_t duration = 0, elapsed = 0;
    };
    std::map<int, ImageChangeState> image_changes;  // key = 场景对象槽位
    int change_wait = -1;      // 0x2c7 正在等待的对象槽位
    int change_wait_slot = -1; // 发起等待的脚本槽位
    uint32_t change_wait_pc = 0;
    bool change_wait_skip = false;  // 0x2c7 skippable
    bool change_skip_result = false; // 0x2c7 跳过时结果 0 = 1
    void advance_image_changes(uint32_t ms);
    void cancel_image_change(int slot);
    bool image_change_active(int slot) const;
    const Image* vm_obj_image(const SceneObject& o);
    // ---- 3D 设备视图（0x260..0x264）与效果槽（0x2a0 释放 / 0x2a2 落粒子 / 0x2a8 碎片 / 0x2ae 查询）----
    // 对应 cmvs-rs render/camera/view.rs（DeviceView）与 render/scene/effects/{falling,fragments}.rs。
    // view_words: [0..2]=位置 xyz，[3..5]=俯仰/偏航/翻滚角度，[6]=垂直视场角（均为 f32 位模式）。
    uint32_t view_words[7] = {0, 0x3f800000u, 0, 0, 0, 0, 0x42340000u};
    struct FallingParticle {
        uint32_t words[5] = {0, 0, 0, 0, 0};  // 池序号, x, y, z, 速度除数（f32 位模式）
        uint32_t opacity = 255;
    };
    struct FallingEffect {
        bool exists = false;
        uint32_t parameters[4] = {0, 0, 0, 0};  // 宽/高/下落时长/完全不透明距离（f32 位模式）
        bool follow = false;
        std::string image;
        std::vector<FallingParticle> particles;
        void advance(uint32_t delta, const float view[3]);
    };
    struct Fragment {
        // 9 字记录：1, 序号, 行延迟, 中心 XY, 方向(f32), 速度(f32), 累计漂移(f32), 每帧漂移步长(f32)
        uint32_t words[9] = {0, 0, 0, 0, 0, 0, 0, 0, 0};
        SceneObject object;
    };
    struct FragmentEffect {
        bool exists = false;
        uint32_t parameters[2] = {0, 0};
        uint32_t elapsed = 0;
        bool complete = false;
        SceneObject pool;
        std::vector<Fragment> fragments;
        void advance(uint32_t delta);
    };
    FallingEffect falling_effects[4];
    FragmentEffect fragment_effects[4];
    void advance_effects(uint32_t ms);
    // 0x2a8 图像碎片效果创建（从 source 对象取图切碎；供 handle_system 与测试调用）
    void create_fragment_effect(int slot, int source, uint32_t edge, uint32_t param);
    void release_effect_slot(int slot);
    bool effect_slot_used(int slot) const;
    uint32_t next_random() {
        rng_state = rng_state * 214013u + 2531011u;
        return (rng_state >> 16) & 0x7fff;
    }
    // ---- 定时动作序列（0x280..0x28b：文字逐字 reveal 计时/等待/图像替换/镜头运动）----
    struct SeqEntry {
        uint32_t type = 0;  // 0=wait 1=camera 2=world(snap) 3=world 4=replace image 5=replace window child
        uint32_t duration = 0;
        uint32_t mode = 0;  // 世界运动插值模式（0x289/0x28a）
        uint32_t args[4] = {0, 0, 0, 0};
        std::string name;
    };
    uint32_t seq_clock = 0;
    uint32_t seq_active = 0, seq_count = 0, seq_index = 0, seq_start = 0, seq_waited = 0;
    SeqEntry seq_entries[16];
    void run_sequence(bool finish);
    void advance_sequence(uint32_t ms);
    void advance_world_motions(uint32_t ms);
    void start_world_motion(SceneObject& obj, const uint32_t xyz[3], uint32_t mode, uint32_t duration);
    void camera_sequence_move(const uint32_t xyz[3], uint32_t mode, uint32_t duration, bool finish);
    // ---- 鼠标手势识别（host/gesture.rs：0x350..0x368）----
    bool mouse_pressed[4] = {false, false, false, false};   // 左/右/滚轮上/滚轮下
    bool mouse_held[4] = {false, false, false, false};
    bool mouse_released[4] = {false, false, false, false};
    uint32_t gesture_f[320] = {};
    void gesture_reset();
    void gesture_reset_tracking();
    void gesture_idle();
    void gesture_clear_edges(bool all);
    void gesture_track(int side, int wheel, int previous, uint32_t now);
    void gesture_frame(uint32_t now);
    bool handle_gesture_cmd(uint16_t cmd, int nargs);

    // ---- 存档/读档（save/system.dat 与 save/saveNNN.dat）----
    std::string save_dir;                 // 由引擎设置为 <game>/save
    uint32_t save_header_words[3] = {0, 0, 0};  // 0x2b9/0x2ba 设置，写入存档头 528/532/536
    int thumb_width = 196, thumb_height = 108;
    bool thumb_enabled = false;           // 0x2b0 设置
    std::vector<uint8_t> thumbnail_rgba;  // 0x2b8 生成
    bool snapshot_loaded = false;         // 0x2b5 读档后让 run_system 不推进 pc
    bool system_save_dirty = false;       // 设置被修改，帧边界写回 save/system.dat
    std::string captured_snapshot;        // 0x2b2 捕获的剧情快照（0x2b6 写档时使用）
    bool write_system_save();             // 0x129
    bool read_system_save();              // 0x128
    bool write_save_slot(int slot);       // 0x2b6
    bool load_save_slot(int slot);        // 0x2b5
    bool read_save_header(int slot, std::vector<uint8_t>& header);
    bool patch_save_header(int slot, const uint8_t* data, size_t len, size_t offset);
    int latest_save_slot(int start, int count);
    void apply_slot_info(int slot, int object, int child, uint32_t label_ref, uint32_t text_ref);
    std::string serialize_vm_state();
    bool deserialize_vm_state(const std::string& data);
    std::set<int> input_released_set;
    std::set<int> input_pressed_set;
    std::set<int> input_held_set;
    int input_polls = 0;
    bool waiting = false;    // 0x153 对白等待：等 action 0/20 点击
    // 0x153 自动送り（0x2e5 auto advance）计时：按 0x2e7/0x2e8/0x2f8/0x2e6 与语音播放状态
    uint32_t wait_elapsed = 0;
    int wait_voice = -1;
    bool wait_auto_done = false;
    // 0x158 无点击定时等待（同 auto 计时，但不受 auto_advance 开关影响）
    bool timed_wait = false;
    bool timed_done = false;
    int timed_slot = -1;
    int timed_win = -1;
    uint32_t timed_pc = 0;
    uint32_t timed_elapsed = 0;
    int timed_voice = -1;
    // 语音通道是否正在播放（引擎注入；ch 为 0..3）
    std::function<bool(int)> voice_playing_cb;
    // 0x152 逐字显示（reveal）等待：字形未显示完时保持 pc 并在帧边界让出
    bool text_out_wait = false;
    int text_out_win = -1;       // 目标窗口槽位（0x152 的 slot 参数）
    int text_out_slot = -1;      // 发起命令的脚本槽位
    uint32_t text_out_pc = 0;    // 0x152 指令的 pc
    bool auto_click = true;  // 测试模式：每 40 次输入轮询模拟一次点击
    std::vector<std::pair<int, std::string>> text_log;
    std::vector<AudioEvent> audio_events;  // 由引擎消费的音频命令队列
    std::string error;

    // 待处理系统命令（step 返回 2 时有效）
    uint32_t pending_pc = 0, pending_end = 0;
    uint16_t pending_cmd = 0;        // runtime command after profile translation
    uint16_t pending_source_cmd = 0; // source command encoded in the script
    int pending_nargs = 0;

    // 调试计数
    uint64_t steps = 0, sys_calls = 0;

    // ---- 状态访问 ----
    int32_t get_int(uint32_t i) const;
    void set_int(uint32_t i, int32_t v);
    bool get_bit(uint32_t i) const;
    void set_bit(uint32_t i, bool v);
    float get_float(uint32_t i) const;
    void set_float(uint32_t i, float v);

    uint32_t push_u32(uint32_t v);
    void reset_runtime();  // SYSTEM 0003：重置运行时并重新加载 start.ps3（返回标题）
    void reserve(uint32_t raw, int count);
    uint32_t peek_u32(int dist);
    uint32_t read_at(int64_t off);
    void write_at(int64_t off, uint32_t v);
    void discard(int n);
    int64_t frame_base() const;
    int64_t frame_off(uint16_t tag, uint32_t raw) const;
    int64_t frame_word(uint32_t distance);
    std::string resolve_strref(uint32_t raw);
    // CVNS 场景命令：返回 -1 = 非 CVNS 命令；0 = 已处理；1 = 等待中（不推进 pc）
    int handle_cvns(uint32_t sys_pc, uint16_t cmd, int nargs);

    Ps2aImage* img() { return images[slot].get(); }
    Ps2aImage* img() const { return images[slot].get(); }

private:
    // 表达式求值
    struct Cell {
        enum Kind { Val, Lit, Frame, Data, IntVar, BitVar } kind = Val;
        int32_t val = 0;
        int64_t off = 0;
        uint32_t idx = 0;
    };
    struct FCell {
        enum Kind { Val, IntVar, BitVar, FloatVar, FInt, FFloat, Sys } kind = Val;
        float val = 0;
        int64_t off = 0;
        uint32_t idx = 0;
    };
    struct StrEntry {
        uint16_t tag = 0;
        uint32_t val = 0;
        uint32_t pc = 0;
    };

    int32_t data_word(int64_t off);
    void set_data_word(int64_t off, int32_t v);
    int32_t read_cell(const Cell& c);
    void write_cell(const Cell& c, int32_t v);
    int32_t finish_int(int32_t value);
    int32_t eval_int(const Ps2aExpr& e, int depth = 0);
    void append_operand(std::string& buf, const StrEntry& e);
    std::string eval_string(const Ps2aExpr& e);
    float read_fcell(const FCell& c);
    void write_fcell(const FCell& c, float v);
    float eval_float(const Ps2aExpr& e);

    int count_args(uint32_t idx) const;
    void advance_clock(uint32_t ms);
    void enter_common(uint32_t slot_arg, const std::string& name, int argument_bytes = 8);
    void replace_main(const std::string& name);
    uint16_t runtime_command(uint16_t source) const;
    void script_return();
    // 自动回调（对应 cmvs-rs ScriptControl::due_callbacks + Machine::dispatch_callbacks）
    bool dispatch_due_callbacks(bool* dispatched = nullptr);

    // 系统命令处理：返回 0 正常（默认清理参数并前进），1 keep（保持 pc 不动）
    int handle_system(uint32_t pc, uint16_t cmd, int nargs);
    void handle_scene(uint16_t cmd, int nargs);
    bool handle_window(uint16_t cmd, int nargs);
    bool handle_camera(uint16_t cmd, int nargs);
    bool handle_text_object(uint16_t cmd, int nargs);
    // 选择支按钮组：组/按钮定义（0x87,0x210..0x215,0x21b）与输入（0x216,0x217,0x21a）
    bool handle_buttons(uint16_t cmd, int nargs);
    bool handle_button_input(uint16_t cmd, int nargs);
    void apply_button_image(const ButtonGroup& g, int button_index, int state, bool show);
    void window_create(int slot, int text, int x, int y, int w, int h, int lw, int lh);
    void window_load_image(int slot, int child, const std::string& name);
    void advance_animations(uint32_t delta);
    void append_text_glyphs(TextObject& t, const std::string& raw, bool skip);
    uint32_t text_delay_ms(size_t glyphs) const;       // 自动送り等待时长（0x14005e220）
    size_t message_glyph_count(const MessageWindow* win) const;
    void set_window_wait_cursor(MessageWindow* win, bool shown);
    int handle_input_query(uint16_t cmd);
    void handle_input_consume(uint16_t cmd);
    void handle_bootstrap(uint16_t cmd, int nargs);
};

}  // namespace vgemu
