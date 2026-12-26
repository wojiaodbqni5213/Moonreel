// VGEmu core — TyranoScript（ティラノスクリプト）引擎骨架
// 语义参考 ShikemokuMK/tyranoscript（Ver 6.00 官方）：
//   data/system/Config.tjs、data/scenario/*.ks、data/{bgimage,fgimage,image,bgm}/
// 目前实现：
//   - 指纹识别（index.html + tyrano/tyrano.js + tyrano/plugins/kag/kag.js + Config.tjs + first.ks）
//   - Config.tjs 解析（scWidth/scHeight/System.title/defaultFontSize/chSpeed）
//   - .ks 词法/语法：; 注释、*label、#name 说话人、[tag ...] / @tag、行内 [p] [l] [r] [font] 等
//   - 最小 KAG 解释器：jump/call/return/if~elsif~else~endif、bg/image/position/layopt、
//     ptext/chara_*（立绘）、font/delay、button/glink、wait/cm/clearfix、macro/endmacro、iscript 跳过、bgm(OGG)
//   - 其余标签按“未实现”计数跳过（骨架，不做完整兼容）
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "vgemu/audio.h"
#include "vgemu/engine.h"
#include "vgemu/pb3.h"
#include "vgemu/soft_surface.h"
#include "vgemu/game_config.h"
#include "vgemu/game_store.h"

namespace vgemu {

struct TyranoStats {
    int lines = 0;           // 有效 token 数（标签+文本+标签）
    int tags = 0;            // 标签数
    int labels = 0;          // 标签定义数
    int images_loaded = 0;
    int images_failed = 0;
    int unsupported = 0;     // 未实现标签（去重计数）
    int width = 0, height = 0;
    std::string title;
    std::string first_script;
};

class TyranoEngine : public IEngine {
public:
    TyranoEngine();
    ~TyranoEngine() override;

    const char* id() const override { return "tyrano"; }
    const char* display_name() const override { return "TyranoScript"; }
    int probe(const GameSource& src) const override;
    bool start(const GameSource& src, std::string* err) override;
    bool step(Frame& frame, AudioChunk& audio) override;
    void input(int action, bool down) override;
    std::string last_error() const override { return err_; }

    void set_pointer(int x, int y) override;
    void set_glyph_raster(SoftGlyphRaster r);
    void set_auto_click(bool v) { auto_click_ = v; }
    bool exited() const { return finished_; }
    const TyranoStats& stats() const { return stats_; }
    const std::string& status_text() const { return status_; }
    const std::string& log_text() const { return log_; }

    size_t pc() const { return (size_t)pc_; }
    const std::string& current_script() const { return cur_script_; }
    std::string page_text() const;  // 当前文本窗内容（验收/调试）

    // R10-13: 通用存档槽/设置（显式保存目录；空 = 仅内存模式，不写游戏目录）
    // 槽文件 <savedir>/tyrano_slot{0,1,2}.vgsv = "VGSLOT1 <metaLen>\n<meta><fnv64hex><blob>"。
    // blob（serialize_state / restore_state）：
    //   TYR10（R11-15 起默认）：magic "TYR10"(5B) + TYR9 主体 + 尾部 [macro] 定义表（macros_ 按 key 排序，
    //         含 Script::tokens 全量）。宏帧（__macro_*）内跨进程读档 PASS。
    //   TYR9 旧档（R10 及更早，magic "TYR9"(4B)，无宏表）：仍可读；普通场景/call 帧跨进程 OK。
    //         若读档点在宏帧内：同进程可读（宏已在 macros_）；跨进程 macros_ 为空 → 预期
    //         `[load] slot N FAIL: state script missing`（不改状态）。新档请写 TYR10。
    void set_save_dir(const std::string& dir);
    const std::string& save_dir() const { return save_dir_; }
    bool save_slot(int slot);
    bool load_slot(int slot);
    int slot_count() const { return 3; }
    int ui_mode() const { return ui_mode_; }  // 0 关闭 1 系统菜单 2 保存 3 读取 4 设置
    const std::string& ui_message() const { return ui_msg_; }
    void set_setting(const std::string& k, const std::string& v);  // 运行时/外置改设置（会持久化）

private:
    struct Token {
        enum Kind { Text, Tag, Label } kind = Text;
        std::string text;   // Text 正文 / Label 名
        std::string tag;    // Tag：小写标签名
        std::map<std::string, std::string> params;
        int line = 0;
    };
    struct Script {
        std::string name;
        std::vector<Token> tokens;
        std::unordered_map<std::string, int> labels;
    };
    struct CallFrame {
        const Script* script = nullptr;
        std::string script_name;
        int pc = 0;
        bool is_macro = false;
        std::map<std::string, std::string> args;
    };
    struct Run {
        std::string text;
        int size = 28;
        uint8_t r = 255, g = 255, b = 255;
        bool bold = false;
    };
    struct Layer {
        bool has_pos = false;
        int left = 0, top = 0, width = 0, height = 0;
        int margint = 0, marginl = 0, marginr = 0, marginb = 0;
        bool visible = true;
        bool vertical = false;
        int opacity = 255;
        std::string frame;
        Image frame_img;
        bool has_frame = false;
        Image img;
        bool has_img = false;
        int draw_x = 0, draw_y = 0;
        int img_w = 0, img_h = 0;
        std::string storage;
        std::string img_dir;  // 图像所在目录：bgimage / image / fgimage（存档恢复用）
    };
    struct Button {
        int x = 0, y = 0, w = 0, h = 0;
        std::string graphic, enterimg, storage, target, role;
        Image img;
        bool has_img = false;
        bool is_link = false;
        std::string text;
        uint8_t r = 0, g = 0, b = 255;
        int size = 24;
    };
    struct Chara {
        std::string name, jname, storage;
        std::map<std::string, std::string> faces;
    };
    struct PText {
        std::string name, layer;
        int x = 0, y = 0, size = 28;
        uint8_t r = 255, g = 255, b = 255;
        bool bold = false;
        bool has_pos = false;
    };
    struct Bgm {
        OggPcm pcm;
        size_t pos = 0;
        bool playing = false;
        std::string storage;  // 最近一次 bgm 的 storage（存档恢复用）
    };
    struct Macro {
        std::shared_ptr<Script> script;
        std::vector<std::string> params;
    };

    enum class Flow { Next, PcSet, Halt };
    enum class Wait { None, Click, Time };

    void reset_state();
    bool load_config();
    bool load_script(const std::string& name, Script*& out, std::string* err);
    void parse_ks(const std::string& src, Script& sc);
    static void parse_tag_body(const std::string& body, Token& out, int line);
    bool read_text_file(const std::string& rel, std::string& out) const;
    bool has_file(const std::string& rel) const;

    void run_until_block(int budget);
    Flow exec_tag(const Token& t);
    bool exec_simple(const Token& t);
    void exec_jump(const std::string& storage, const std::string& target, bool is_call);
    void exec_if(const Token& t, size_t owner_index);
    bool eval_exp(const std::string& exp) const;
    std::string subst_params(const std::string& v) const;
    void skip_to_if_end(int start_idx);
    void invoke_macro(const std::string& name, const std::map<std::string, std::string>& args);

    // 页面文本
    void page_append(const std::string& text);
    void page_clear();
    void flush_text_log();

    // 图层/资源
    Layer& get_layer(const std::string& name);
    bool load_image_asset(const std::string& rel, Image& out, std::string* err = nullptr);
    bool load_bg(const std::string& storage);
    bool load_layer_image(Layer& layer, const std::string& storage, const std::string& dir);
    bool load_button_image(Button& b, const std::string& storage);
    bool load_bgm(const std::string& storage);
    void add_button(const Token& t);
    void add_glink(const Token& t);
    bool click_buttons();
    void clear_fix();

    // 输入/渲染/音频
    void advance_clock_ms(int ms);
    void tick_wait();
    void do_click();
    void render(Frame& frame);
    void draw_page(SoftSurface& s);
    void draw_text_run(SoftSurface& s, const Run& run, int x, int y, int max_w, int& out_w);
    const SoftGlyph* get_glyph(uint32_t cp, int size);
    void pump_audio(AudioChunk& audio);
    void unsupported(const std::string& tag);
    void log_line(const std::string& s);

    // 状态
    GameSource src_;
    bool running_ = false;
    bool finished_ = false;
    std::string err_, status_, log_;
    TyranoStats stats_;

    int width_ = 1280, height_ = 720;
    int default_font_size_ = 28;
    int ch_speed_ = 30;
    std::string title_;

    std::map<std::string, std::unique_ptr<Script>> scripts_;
    std::map<std::string, Macro> macros_;
    const Script* script_ = nullptr;
    std::string cur_script_;
    int pc_ = 0;
    std::vector<CallFrame> call_stack_;
    int macro_depth_ = 0;

    // 文本/字体
    std::vector<Run> page_;
    size_t logged_page_size_ = 0;
    std::string cur_speaker_;
    std::string page_speaker_;
    bool page_has_speaker_ = false;
    int font_size_ = 28;
    uint8_t font_r_ = 255, font_g_ = 255, font_b_ = 255;
    bool font_bold_ = false;
    int def_size_ = 28;
    uint8_t def_r_ = 255, def_g_ = 255, def_b_ = 255;
    bool def_bold_ = false;
    bool message_visible_default_ = true;

    // 图层/角色/按钮
    std::map<std::string, Layer> layers_;
    std::vector<std::string> layer_order_;
    std::map<std::string, Chara> charas_;
    std::map<std::string, PText> ptexts_;
    std::string name_ptext_;
    std::vector<Button> buttons_;
    bool menu_visible_ = true;
    Image menu_img_;
    bool menu_img_tried_ = false;

    // 等待/输入/时钟
    Wait wait_ = Wait::None;
    bool page_clear_on_wake_ = false;
    uint64_t clock_ms_ = 0;
    uint64_t wait_until_ms_ = 0;
    int pointer_x_ = 0, pointer_y_ = 0;
    bool pointer_valid_ = false;
    bool auto_click_ = false;
    int auto_click_timer_ = 0;
    int auto_click_phase_ = 0;

    // 字形/画布/音频
    SoftGlyphRaster glyph_;
    std::map<uint64_t, SoftGlyph> glyph_cache_;
    SoftSurface surface_;
    Bgm bgm_;

    std::unordered_map<std::string, int> vars_;
    std::unordered_map<std::string, int> unsupported_seen_;
    VgemuConfig game_cfg_;  // R7-09: vgemu_config.json + 外置 env（编码/字体辅助）

    // R10-13: 通用 store + 系统菜单/存档/设置界面
    GameStore store_;
    std::string save_dir_;
    int ui_mode_ = 0;                 // 0 关闭 / 1 系统菜单 / 2 保存 / 3 读取 / 4 设置
    std::string ui_msg_;
    uint64_t ui_msg_until_ms_ = 0;
    bool ui_swallow_up_ = false;      // UI 点击后吞掉同一次左键 up，避免穿透到 do_click
    std::map<std::string, std::string> settings_;
    float bgm_gain_ = 1.0f;           // 设置：BGM 音量（0..1）
    int text_speed_ms_ = 0;           // 设置：自动点击间隔 ms（0 = 按 ch_speed_ 推导）
    void ui_open(int mode);
    void ui_close();
    void ui_click(int x, int y);
    void ui_cycle(const std::string& key);
    void ui_persist();
    void ui_reload_settings();
    std::string serialize_state() const;
    bool restore_state(const std::string& blob, std::string* err);
    void render_ui();
};

}  // namespace vgemu
