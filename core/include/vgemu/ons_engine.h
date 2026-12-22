// VGEmu core — ONS（ONScripter / NScripter）引擎骨架
// 目前实现：
//   - 指纹识别（0.txt/0.utf/nscript.dat + arc.nsa + default.ttf 等）
//   - NSA 归档读取（arc.nsa / arc1..9.nsa，LZSS / SPB 解压；NBZ 与加密 arc.___ 明确报错）
//   - 脚本读取：0.txt/00.txt(+1..99.txt 拼接)、0.utf(+1..99.utf)、nscript.dat/pscript.dat(xor 0x84)、nscr_sec.dat
//   - 编码检测：UTF-8 / CP932(Shift-JIS) / GBK
//   - 最小 NScripter 解释器：文本、背景、立绘、精灵、图片按钮、点击/等待、goto/gosub/return、变量与简单 if、
//     bgm(OGG)；其余命令按“未实现”计数跳过（骨架，不做完整兼容）
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "vgemu/audio.h"
#include "vgemu/engine.h"
#include "vgemu/mp4_video.h"
#include "vgemu/nsa.h"
#include "vgemu/pb3.h"
#include "vgemu/soft_surface.h"
#include "vgemu/game_config.h"
#include "vgemu/game_store.h"

namespace vgemu {

struct OnsStats {
    int archive_files = 0;       // 所有 NSA 归档条目总数
    int lines = 0;               // 有效行数（指令/文本/标签）
    int script_lines = 0;        // 同上（保留别名）
    int labels = 0;              // 标签数
    int commands = 0;            // 已解析指令数（不含文本/标签）
    int images_loaded = 0;       // 成功解码的图片数
    int images_failed = 0;       // 解码失败/缺失的图片数
    int unsupported = 0;         // 未实现命令（去重计数）
    int videos = 0;              // mpegplay 视频命令数（校验资源后跳过播放）
    int musics_played = 0;       // musicplayed 记录的已播放 BGM 编号数
    int texts = 0;               // 已输出的文本行数（对白推进计数）
    int width = 0, height = 0;   // 画面分辨率
    std::string script_name;     // 实际读取的脚本文件
    std::string encoding;        // utf-8 / cp932 / gbk
    std::string title;
};

class OnsEngine : public IEngine {
public:
    OnsEngine();
    ~OnsEngine() override;

    const char* id() const override { return "ons"; }
    const char* display_name() const override { return "ONScripter (NScripter)"; }
    int probe(const GameSource& src) const override;
    bool start(const GameSource& src, std::string* err) override;
    bool step(Frame& frame, AudioChunk& audio) override;
    void input(int action, bool down) override;
    std::string last_error() const override { return err_; }

    void set_pointer(int x, int y) override;
    void set_glyph_raster(SoftGlyphRaster r) { glyph_ = std::move(r); }
    void set_auto_click(bool v) { auto_click_ = v; }
    bool exited() const { return finished_; }
    const OnsStats& stats() const { return stats_; }
    const std::string& status_text() const { return status_; }
    const std::string& log_text() const { return log_; }
    const std::string& page_text() const { return page_text_; }  // 当前文本窗内容（验收/调试）

    // R9: 通用存档槽/设置（显式保存目录；空 = 仅内存模式，不写游戏目录）
    void set_save_dir(const std::string& dir);
    const std::string& save_dir() const { return save_dir_; }
    bool save_slot(int slot);
    bool load_slot(int slot);
    int slot_count() const { return 3; }
    int ui_mode() const { return ui_mode_; }          // 0 关闭 1 系统菜单 2 保存 3 读取 4 设置
    const std::string& ui_message() const { return ui_msg_; }
    void set_setting(const std::string& k, const std::string& v);  // 运行时/外置改设置（会持久化）

    // 测试/调试钩子
    int archive_count() const;
    bool archive_read(const std::string& name, std::vector<uint8_t>& out, std::string* err = nullptr) const;
    size_t pc() const { return pc_; }

private:
    enum class Wait { None, Click, Button, Time, Select, Video };
    struct Line {
        enum Kind { Cmd, Text, Label } kind = Cmd;
        std::string cmd;    // 小写命令名
        std::string args;   // 原始参数串
        std::string text;   // Text：正文；Label：标签名
        char text_mode = '`';  // '`' 普通过；'@' 输出后等待点击；'\\' 新页等待
        int line_no = 0;
    };
    struct Button {
        int id = 0;
        int x = 0, y = 0, w = 0, h = 0;
        int sx = 0, sy = 0;
    };
    struct Choice {
        std::string text;
        int target = -1;  // 跳转目标行号
        int x = 0, y = 0, w = 0, h = 0;
    };
    // exbtn：把精灵编号绑成图片按钮（点击精灵区域返回按钮号）
    struct ExBtn {
        int sprite = 0;
        int button = 0;
        std::string expr;  // exbtn 第三参数：C<n> 隐藏精灵 / P<n> 显示精灵（按钮态切换）
    };
    // for/next 循环栈
    struct ForFrame {
        int var = 0;        // 变量索引（vars_ 的 key）
        int64_t end = 0;    // 上界（含）
        size_t body_pc = 0; // 循环体起始 pc
    };
    // defsub / gosub 传参栈：getparam 依次取当前调用的参数
    struct ParamFrame {
        std::vector<std::string> args;
        size_t pos = 0;
    };
    struct Texture {
        Image img;
        bool valid = false;
        int x = 0, y = 0;
        bool visible = false;
        int order = 0;  // 加载顺序：ONScripter 里后 lsp 的精灵画在上层（编号只是标识，不能按编号叠）
        uint8_t alpha = 255;  // 精灵不透明度（lsp 第 5 参数 / lsp2 第 8 参数）
        int scale_x = 100, scale_y = 100;  // lsp2 缩放百分比（图片已按此预缩放）
    };
    struct Bgm {
        OggPcm pcm;
        size_t pos = 0;  // 帧位置（交错按帧）
        bool playing = false;
    };
    struct Window {
        int x = 28, y = 24, width = 584, lines = 4, font_x = 24, font_y = 24;
        int spacing_x = 0, spacing_y = 4;
        uint8_t color[3] = {255, 255, 255};
        bool shadow = true;
        bool visible = false;
        // 文本框背景（setwindow/setwindow4 里的窗口矩形与颜色；骨架里近似为半透明色块）
        bool has_box = false;
        int box_x = 0, box_y = 0, box_w = 0, box_h = 0;
        uint8_t box[3] = {0, 0, 0};
    };

    void reset_state();
    bool load_script(std::string* err);
    void parse_script(const std::string& text);
    void scan_aliases();
    void parse_window(const std::string& args);
    void run_frame_until_block(int budget);
    void layout_choices();
    void exec_line(size_t idx);
    bool exec_command(const std::string& cmd, const std::string& args_in, size_t idx);
    bool exec_if(const std::string& args, size_t idx);
    bool eval_condition(const std::string& args, size_t& pos, bool& value);
    bool eval_atom(const std::string& args, size_t& pos, bool& value);
    int64_t resolve_num(const std::string& tok);
    std::string resolve_str(const std::string& tok);
    // NScripter 表达式：数值（%变量/$变量/numalias/+-*/% 括号）与字符串（"..."+$var+...）
    int64_t eval_num_expr(const std::string& s);
    std::string eval_str_expr(const std::string& s);
    int64_t get_num_var(const std::string& name);
    std::string get_str_var(const std::string& name, bool create);
    void set_str_var(const std::string& name, const std::string& v);
    int find_label(const std::string& name) const;
    bool has_label(const std::string& name) const;
    void set_var(const std::string& tok, int64_t value);
    int var_index(const std::string& name, bool create);
    void apply_exbtn_expr(const std::string& expr);  // exbtn / exbtn_d：C<n> 隐藏精灵、P<n> 显示精灵
    int auto_sprite_id_ = -2;  // lsp 省略精灵编号时的自动编号（避免与数字编号冲突）
    void advance_clock_ms(int ms);
    void tick_wait();
    void do_click(int action);
    void render(Frame& frame);
    void grab_video_frame();
    void pump_audio(AudioChunk& audio);

    // 资源
    bool read_loose(const std::string& rel, std::vector<uint8_t>& out) const;
    bool read_archive(const std::string& rel, std::vector<uint8_t>& out) const;
    bool read_asset(const std::string& rel, std::vector<uint8_t>& out) const;
    bool load_image(const std::string& name, Image& out, bool is_bg);
    bool load_bgm(const std::string& name);

    // 状态
    GameSource src_;
    std::vector<std::unique_ptr<NsaArchive>> archives_;
    std::vector<std::string> archive_names_;
    std::vector<Line> lines_;
    std::unordered_map<std::string, size_t> labels_exact_;
    std::unordered_map<std::string, size_t> labels_lower_;
    std::unordered_map<std::string, std::string> stralias_;
    std::unordered_map<std::string, int> numalias_;
    std::unordered_map<std::string, int64_t> named_vars_;  // 未声明 numalias 的 %命名变量 → 负数索引
    std::vector<std::string> defsubs_;
    std::unordered_map<int, int64_t> vars_;
    std::unordered_map<int, std::string> str_vars_;  // $N / $命名 字符串变量
    std::vector<ForFrame> for_stack_;
    std::vector<ParamFrame> param_stack_;
    std::vector<ExBtn> exbtns_;
    uint64_t timer_start_ms_ = 0;  // resettimer / gettimer
    std::vector<size_t> call_stack_;
    size_t pc_ = 0;
    bool running_ = false;
    bool finished_ = false;
    std::string err_, status_, log_;

    // 画面/窗口
    int width_ = 640, height_ = 480;
    OnsStats stats_;
    SoftSurface surface_;
    SoftGlyphRaster glyph_;
    Image bg_;
    bool bg_valid_ = false;
    Texture standing_[3];
    std::map<int, Texture> sprites_;
    int sprite_order_ = 0;  // 递增的精灵加载序号（渲染按此排序）
    Window win_;
    std::string page_text_;
    bool text_mode_ = false;
    bool clear_on_next_text_ = false;
    std::string last_if_rest_;

    // 按钮
    Image btndef_img_;
    bool btndef_valid_ = false;
    std::vector<Button> buttons_;
    std::vector<Choice> choices_;
    bool select_active_ = false;

    // 等待/输入/时钟
    Wait wait_ = Wait::None;
    static constexpr int kNoWaitVar = -2147483647 - 1;
    int wait_var_ = kNoWaitVar;
    uint64_t clock_ms_ = 0;
    uint64_t wait_until_ms_ = 0;
    int pointer_x_ = 0, pointer_y_ = 0;
    bool click_left_ = false, click_right_ = false;
    bool auto_click_ = false;
    int auto_click_timer_ = 0;
    int auto_click_phase_ = 0;

    // 音频
    Bgm bgm_;

    // 统计去重
    std::unordered_map<std::string, int> unsupported_seen_;
    std::set<std::string> video_seen_;
    // 过场视频（mpegplay → MP4/H.264 解码播放，见 core/src/mp4_video.cpp）
    std::unique_ptr<Mp4VideoFile> video_dec_;
    Image video_img_;
    int video_ms_ = 0;
    int video_frame_ms_ = 33;
    bool video_playing_ = false;
    bool video_cancel_ = true;
    std::set<int> music_played_;
    // 画面刷新：视觉命令置 dirty，print 时若 dirty 则让出一帧（否则动画/菜单会被压进同一帧而"不显示"）
    bool visual_dirty_ = false;
    // textgosub / spbtn / textbtnwait（汉化移植版每句文本前重画窗口按钮并等待点击）
    int textgosub_label_ = -1;
    bool textgosub_pending_ = false;
    bool textbtn_wait_ = false;
    int dbg_msp_log_ = 0;  // 临时调试计数
    bool yield_frame_ = false;
    VgemuConfig game_cfg_;  // R7-09: vgemu_config.json + 外置 env（编码/字体辅助）

    // R9: 通用 store + 系统菜单/存档/设置界面
    GameStore store_;
    std::string save_dir_;
    int ui_mode_ = 0;                 // 0 关闭 / 1 系统菜单 / 2 保存 / 3 读取 / 4 设置
    std::string ui_msg_;
    uint64_t ui_msg_until_ms_ = 0;
    std::map<std::string, std::string> settings_;
    std::string bg_name_;             // 当前背景名（bg 命令；存档恢复用）
    int auto_delay_frames_ = 12;      // 设置：自动点击间隔帧
    float bgm_gain_ = 1.0f;           // 设置：BGM 音量（0..1）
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
