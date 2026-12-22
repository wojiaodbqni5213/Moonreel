// VGEmu core — Artemis Engine 骨架（PFS/PF8 + .ast Lua 表脚本）
// 参考：frelixir/pfs_rs（PF8 格式/密钥）、YuriSizuku/GalgameReverse、游戏内 system/*.lua
// 目前实现：
//   - 指纹识别（root.pfs + system.ini）
//   - PF6/PF8 归档读取 + SHA1 派生 20 字节 XOR 密钥
//   - .ast（Lua 表）解析：命令流 ast[]、对话文本 text[].ja、说话人 name.text
//   - 最小执行：text/bg/fg/savetitle/msgoff/ex 等，中文对话渲染（SoftSurface + Unicode 字形）
//   - 其余命令按“未实现”计数跳过（骨架，不做完整兼容）
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "vgemu/engine.h"
#include "vgemu/pb3.h"
#include "vgemu/mp4_video.h"
#include "vgemu/wmv_mf.h"
#include "vgemu/ogv_video.h"
#include "vgemu/pfs.h"
#include "vgemu/soft_surface.h"
#include "vgemu/audio.h"
#include "vgemu/game_config.h"

namespace vgemu {

struct ArtemisStats {
    int commands = 0;         // 命令流总数
    int texts = 0;            // 文本条目数
    int images_loaded = 0;
    int images_failed = 0;
    int unsupported = 0;      // 未实现命令（去重）
    int faces = 0;            // 成功叠加的脸部差分
    int mw_faces = 0;         // 对话框人物头像（mw face）显示次数
    int waits = 0;            // ex wait 等计时命令
    int audios = 0;           // bgm/se/vo 等音频命令
    int scripts = 0;          // excall 切换到的脚本数
    int selects = 0;         // select 选择支组数（每呈现一组选择支计 1，不再按选项条目计）
    int events = 0;           // evset 事件 CG
    int width = 0, height = 0;
    std::string title;
    std::string script;
    std::string encoding;
};

// 极简 Lua 值（解析 .ast / .tbl 的表构造式）
struct LuaVal {
    enum Type { None, Bool, Num, Str, Table } type = None;
    bool b = false;
    double num = 0;
    std::string s;
    std::vector<LuaVal> arr;
    std::map<std::string, LuaVal> kv;

    const LuaVal* get(const std::string& key) const {
        auto it = kv.find(key);
        return it == kv.end() ? nullptr : &it->second;
    }
    std::string str() const { return type == Str ? s : std::string(); }
    int integer() const { return type == Num ? (int)num : 0; }
};

class ArtemisEngine : public IEngine {
public:
    ArtemisEngine();
    ~ArtemisEngine() override;

    const char* id() const override { return "artemis"; }
    const char* display_name() const override { return "Artemis Engine (PFS)"; }
    int probe(const GameSource& src) const override;
    bool start(const GameSource& src, std::string* err) override;
    bool step(Frame& frame, AudioChunk& audio) override;
    void input(int action, bool down) override;
    void set_pointer(int x, int y) override;
    std::string last_error() const override { return err_; }

    void set_glyph_raster(SoftGlyphRaster r) { glyph_ = std::move(r); }
    void set_auto_click(bool v) { auto_click_ = v; }
    void set_wait_skippable(bool v) { wait_skippable_ = v; }
    bool exited() const { return finished_; }
    const ArtemisStats& stats() const { return stats_; }
    const std::string& status_text() const { return status_; }
    const std::string& log_text() const { return log_; }
    size_t pc() const { return pc_; }
    const std::string& current_text() const { return cur_text_; }

private:
    struct Cmd {
        std::string name;
        LuaVal params;
    };
    struct Sprite {
        int id = 0;
        std::string ch;      // 角色槽位（fg 的 ch），mode=1 换 id 时用于替换同角色旧立绘
        Image img;
        int x = 0, y = 0;
        int alpha = 255;     // 淡入（fg time）
        int fade_from = 0, fade_total = 0;  // >0 表示正在淡入
        // fgact 补间动作
        int act_frames = 0, act_total = 0;
        std::string act;
        int act_lv = 3;
    };
    struct FaceOverlay {
        int id = 0;
        Image img;
        int x = 0, y = 0;     // 画面绝对坐标（取自 list_windows.tbl 的 fgpos）
    };
    struct MwFaceParam {      // scr.face[ch]：fg 命令带 mode=1/3 时记录的角色头像参数
        std::string ch, path, file, face, head;
        int mode = 3;
    };
    struct TextLine {
        std::string text;
        std::string name;
        std::string name_jp;  // 说话人日文原名（name.name），查 fg 的 ch 用
        bool txnc = false;              // 新版：选择支前的提问文本（txnc=true）
        std::vector<std::string> sel_texts;  // 新版：select={ja={...}} 选项文案
        std::string vo_file, vo_ch;     // 新版：text 条目内嵌 vo={{"vo",file=...,ch=...}}
    };
    // 选择支选项（一组连续 select 命令里带 label+text 的条目）
    struct SelectOption {
        std::string label;    // 选项 label（label 表键，如 sel_0101；新版=目标脚本名 sab0010）
        std::string text;     // 选项文案
        int x = 0, y = 0, w = 0, h = 0;  // 命中矩形（脚本坐标，layout_select_options 计算）
    };
    // 新版（iMel / list_android.tbl）分层背景/CG：bg 命令带 id/lv/x/y/ax/ay/zoom/speed/y2
    struct BgLayer {
        int id = 0, lv = 0;
        Image img;
        int cx = 0, cy = 0;        // 当前 left/top（x/y 参数）
        int ox = 0, oy = 0;        // 动画起始 left/top
        int tx = 0, ty = 0;        // x2/y2 动画目标 left/top
        bool has_target = false;
        int ax = 0, ay = 0, zoom = 100;
        bool moving = false;
        int move_ms = 0, move_acc = 0;
        int alpha = 255;
        bool fading_out = false;
        int fade_ms = 0, fade_acc = 0;
        std::string stem;          // 源图路径（存档快照重建用）
    };
    // 新版立绘（PNG comment "pos,x,y,w,h" 给出画面绝对坐标；脸部差分独立 PNG 同坐标）
    struct FgSprite {
        std::string ch;
        Image body;
        int bx = 0, by = 0;
        Image face;
        int fx = 0, fy = 0;
        bool has_face = false;
        Image ex01; int ex_x = 0, ex_y = 0; bool has_ex01 = false;  // fg ex01= 附加差分（脸红/泪等，同目录 PNG comment 定位）
        bool has_body = false;
        int alpha = 255;
        int fade_ms = 0, fade_acc = 0;
        Image hide1, hide2; int h1x = 0, h1y = 0, h2x = 0, h2y = 0; bool has_h1 = false, has_h2 = false; int hide_state = 0;
        // 重建用描述（存档/读档 + 设置里切换服装 hadaka 时重新加载）
        std::string dir;                       // 脚本 path 映射后的目录（带 / 结尾）
        std::string file;                      // 原始 base file（未替换）
        std::map<std::string, std::string> parts;  // face/ex01..04/hide01/hide02 的原始文件名
        Image ex[4]; int exx[4] = {}, exy[4] = {}; bool has_ex[4] = {};  // ex02..ex04（ex01 保留兼容字段）
    };
    // ast 顶层 label 表的目标：block = 1-based 页号（top.arr 下标+1），label = 1-based 页内命令序号
    struct LabelTarget {
        int cmd = -1;    // cmds_ 绝对下标
        int text = -1;   // texts_ 绝对下标（跳转后 text_index_ 取值）
        int block = 0;   // 1-based block（日志）
        int label = 0;   // 1-based 块内命令序号（日志）
    };
    // list_windows.tbl 的 UI 部件（mw 表 / ui_advNN 表的按钮与面板）
    struct ClipRect {
        int x = 0, y = 0, w = 0, h = 0;
        bool valid = false;
    };
    struct UiPart {
        std::string name;
        std::string file;   // 相对 pc/ui/ 的路径，如 "mw/mw01"
        std::string id;
        std::string exec;   // 按钮行为（adv_qsave/adv_auto/adv_msgoff...）
        int x = 0, y = 0;
        int w = 0, h = 0;
        int cx = 0, cy = 0, cw = 0, ch = 0;  // 源图裁剪矩形（clip="x,y,w,h"，普通态）
        bool has_clip = false;
        ClipRect state_a;   // clip_a：高亮/悬停态（select 选项高亮、按钮 hover）
        ClipRect state_c;   // clip_c：按下态（按钮 pressed）
        ClipRect state_d;   // clip_d：切换/禁用态
        // 新版 csv 部件的附加属性（toggle / xslider / single / yesno 等）
        std::string com;    // btn/obj/toggle/xslider/yslider/key/single ...
        std::string p1, p2, p3, p4, def, key;
    };
    // font 表的文字样式（name01/adv01/select ...）
    struct UiFont {
        int left = 0, top = 0, size = 46, width = 1000, height = 500;
        std::string align = "left";
        uint32_t color = 0xffffff, outline = 0x000000, shadow = 0x000000;
        bool outline_on = false, shadow_on = false;
        int spacemiddle = 0, spacebottom = 0;
    };
    struct Impl;
    std::unique_ptr<Impl> impl_;

    void reset_state();
    bool parse_lua(const std::string& text, LuaVal& out, std::string* err);
    bool load_script(const std::string& name, std::string* err);
    bool append_script(const std::string& name, std::string* err);  // excall：追加命令流/文本
    void load_config();
    void parse_fgpos(const std::string& tbl);  // fgpos[head][face] = {x,y}
    // UI：解析 tbl 的 mw / font / ui_advNN 表并加载 pc/ui 资源
    bool parse_tbl_table(const std::string& tbl, const std::string& table,
                         std::map<std::string, std::map<std::string, std::string>>& out);
    void load_ui(const std::string& tbl);
    const UiPart* ui_part(const std::map<std::string, UiPart>& parts, const std::string& key) const;
    bool draw_ui_part(const UiPart& p);
    bool draw_ui_part_clip(const UiPart& p, const ClipRect& clip);  // 用指定裁剪态绘制
    void draw_outlined_text(const std::string& text, const UiFont& f, int max_lines);
    void draw_select_ui();
    void layout_select_options();          // 计算选项命中矩形
    int select_hit(int x, int y) const;    // 指针命中的选项下标（-1 = 无）
    void choose_select(int index);         // 选定选项 → 跳转 label
    bool try_jump_label(const std::string& name);  // 跳转到当前脚本 label
    bool eval_cond(const std::string& expr) const; // excall cond= 表达式求值
    void exec_eval(const std::string& exp);        // eval exp= 赋值（f.fav_xxx 等变量）
    // 过场效果 / 动态效果 / 触屏 / 过场动画
    void start_transition(int ms, const std::string& rule, double vague);
    void start_sprite_anim(Sprite& sp, const std::string& act, int lv);
    void advance_effects(int ms);
    void draw_movie();
    void grab_movie_frame();
    void grab_anime_frame();
    bool load_ipt(const std::string& stem);
    bool hit_ui_button(int x, int y, std::string* exec) const;
    const UiPart* hit_ui_part(int x, int y) const;  // 指针下的 adv 按钮（exec 非空）
    void on_ui_exec(const std::string& exec);
    void fade_out_mw_face();                       // 开始头像淡出（仍绘制旧头像直到透明）
    void draw_mw_face();                           // 按当前 alpha 绘制对话框头像
    bool load_bg(const Cmd& c);
    bool load_fg(const Cmd& c);
    // 新版（iMel / list_android.tbl + pa/ja UI + PNG comment 定位）
    bool parse_lua_root(const std::string& text, LuaVal& out, std::string* err);
    bool load_config_new(const std::string& tbl, const std::string& tbl_ja);
    void build_parts_new(const LuaVal& t, std::map<std::string, UiPart>& dst);
    void load_ui_new(const LuaVal& init, const LuaVal& csv, const LuaVal& lang);
    bool load_bg_new(const Cmd& c);
    bool load_fg_new(const Cmd& c);
    void update_bg_layers(int ms);
    void render_new(Frame& frame);
    void render_title_new(Frame& frame);
    const UiPart* title_hit(int x, int y) const;
    void enter_title();
    void start_game_from_title();
    void start_bgm(const std::string& name);
    void stop_bgm();
    void play_voice_file(const std::string& file, bool is_se, const std::string& ch, bool loop);
    void pump_audio(AudioChunk& audio);
    bool image_with_pos(const std::string& stem, Image& img, int& px, int& py);
    bool build_mw_face(const MwFaceParam& p);  // 合成对话框头像（fa 主图+表情+facemask）
    std::string image_path(const Cmd& c) const;
    bool try_image(const std::string& rel, Image& out);
    // ---- 新版 UI 覆盖层（标题其余按钮 / 存读档 / 履历 backlog / 菜单 / 设置 config / 是/否 对话框 / Extra） ----
    bool make_fg_sprite(const std::string& dir, const std::string& file,
                        const std::map<std::string, std::string>& parts, int fade_ms, FgSprite& out);
    void reload_fg_hadaka();                       // 设置里切换服装后重载当前立绘主体（hide01/hide02）
    int cfg_get(const std::string& k) const;       // 设置值（0..100 / 枚举）
    void cfg_set(const std::string& k, int v);
    void cfg_reset();
    void apply_cfg_reset_to_fg() { reload_fg_hadaka(); }
    const UiPart* overlay_hit(int x, int y) const;
    const UiPart* hit_page_part(const std::map<std::string, UiPart>& parts, int x, int y, bool clickable_only) const;
    void on_overlay_click();
    void open_overlay(int which, int param = 0);
    void close_overlay();
    void after_overlay_action(int yesno_action);
    void handle_overlay_input(int action, bool down);
    void handle_yesno_click(const UiPart* hp);
    void draw_new_overlay(Frame& frame);
    void draw_config_page();
    void draw_save_page(bool load_mode);
    void draw_backlog_page();
    void draw_menu_overlay();
    void draw_extra_page();
    void draw_yesno_overlay();
    void draw_text_at(const std::string& text, const UiFont& f, int x, int y, int w, int max_lines, const char* font_key = nullptr);
    const UiFont& font_or(const std::string& key, int def_size, uint32_t color = 0xffffff);
    void draw_part_state(const UiPart& p, const std::string& key, bool selected, bool toggle_sel = false);
    // 存档/读档
    bool save_slot_write(int slot, const Frame* thumb);
    bool save_slot_load(int slot);
    bool save_slot_meta(int slot, std::string& meta);
    void capture_thumb(Frame& out);
    std::string save_dir_path() const;
    void record_history();
    void draw_history_entry(int idx, const UiPart& plate, int y);
    // 多卷 PFS（PC 版 root.pfs + root.pfs.000..004 / .010 / .011）：先查较新的附加卷，再查 root.pfs
    bool pfs_read(const std::string& name, std::vector<uint8_t>& out, std::string* err = nullptr) const;
    size_t pfs_total_entries() const;
    void render(Frame& frame);
    void log_line(const std::string& s) { log_ += s + "\n"; }

    GameSource src_;
    PfsArchive pfs_;
    std::vector<std::unique_ptr<PfsArchive>> extra_vols_;  // root.pfs.NNN 附加卷（按优先级从高到低）
    SoftGlyphRaster glyph_;
    SoftSurface surf_;
    std::vector<Cmd> cmds_;
    std::vector<TextLine> texts_;
    size_t pc_ = 0;
    size_t text_index_ = 0;
    std::string cur_text_, cur_name_, chapter_;
    Image bg_img_, bg_scaled_;
    std::map<int, Sprite> sprites_;
    std::map<int, FaceOverlay> faces_;
    std::map<std::string, MwFaceParam> mw_faces_;  // ch -> 头像参数（scr.face）
    Image mw_face_img_;                            // 当前对话框头像（480x420，mask 作 alpha）
    Image mw_face_mask_;                           // image/mask/facemask.png（圆角矩形灰度 mask）
    std::string mw_face_cur_, mw_face_key_;
    int mw_face_x_ = 64, mw_face_y_ = 646;         // mw.face 位置（1920x1080 设计坐标）
    // 头像淡入淡出（list_windows.tbl: config_mw_face=1, face_fade=150ms）
    bool config_mw_face_ = true;
    int mw_face_fade_ms_ = 150;
    int mw_face_alpha_ = 255;      // 当前绘制 alpha（0..255）
    int mw_face_fade_dir_ = 0;     // 0=静止, +1=淡入, -1=淡出
    int mw_face_fade_from_ = 0;    // 本次淡变起始 alpha
    int mw_face_fade_acc_ = 0;     // 已累计毫秒
    std::map<std::string, std::map<std::string, std::pair<int, int>>> fgpos_;
    // UI（消息窗/名字板/按钮条/系统面板/选择支）——数据来自 list_windows.tbl
    std::map<std::string, UiPart> mw_parts_;     // mw 表：bg01/name01/glyph01/select...
    std::map<std::string, UiPart> adv_parts_;    // ui_adv01 表：bt_qsave..bt_skip、右侧面板等
    std::map<std::string, UiFont> fonts_;         // font 表：name01/adv01/select
    std::map<std::string, Image> ui_images_;      // 已加载的 pc/ui 图片（file -> Image）
    std::string ui_variant_ = "01";
    bool ui_loaded_ = false;
    // 选择支 / label 跳转
    std::vector<int> cmd_text_idx_;      // 与 cmds_ 平行：执行该命令时的 text[] 下标
    std::map<std::string, LabelTarget> labels_;  // 当前脚本的 label 表
    std::vector<SelectOption> select_options_;   // 当前选择支组的选项
    bool select_active_ = false;
    int select_highlight_ = 0;           // 当前高亮项（方向键/悬停移动）
    int select_auto_frames_ = 0;         // --auto 下呈现后的等待帧数（到 12 帧选默认项）
    size_t select_group_pc_ = 0;         // 当前选择支组首条命令的绝对下标
    std::map<size_t, int> select_group_visits_;  // 循环保护：同一组被呈现的次数
    std::map<std::string, double> vars_; // eval 变量（键为 "f.fav_akina" 这类完整名）
    // 转场（bg/extrans 的 time + rule 遮罩）
    Image bg_prev_;
    bool trans_active_ = false;
    int trans_ms_ = 0, trans_total_ms_ = 0;
    Image rule_img_;
    double trans_vague_ = 0.0;
    // 等待光标动画（glyph loop=10, time=250ms）
    int glyph_frame_ = 0;
    int glyph_ms_ = 0;
    // 触屏 / 指针
    int pointer_x_ = 0, pointer_y_ = 0;
    bool auto_mode_ = false;   // UI 的 AUTO 按钮切换
    bool skip_mode_ = false;   // UI 的 SKIP 按钮切换
    // 按钮 hover / 按下态
    std::string hover_part_;   // 指针当前悬停的 adv 按钮名（bt_auto 等）
    std::string press_part_;   // 最近按下的 adv 按钮名（按下态 clip_c）
    bool press_hold_ = false;  // 鼠标仍按住
    int press_show_frames_ = 0;// 松开后按下态残留帧数（测试里 down/up 同帧也能看到按下态）
    // 过场动画（movie/*.dat，MP4/H.264）
    bool movie_playing_ = false;
    bool movie_cancel_ = true;
    std::string movie_name_;
    std::vector<Image> movie_frames_;
    size_t movie_index_ = 0;
    int movie_ms_ = 0;
    bool movie_decoded_ = false;
    std::unique_ptr<Mp4VideoFile> movie_dec_;  // 真实解码器（movie/*.dat = MP4/H.264）
    std::unique_ptr<WmvMfVideoFile> movie_wmv_;  // R9: ASF/WMV（PC movie/*.dat，Windows Media Foundation；非 Windows 不可用）
    Image movie_img_;                          // 当前解码帧（BGRA）
    int movie_frame_ms_ = 33;                  // 帧间隔（按视频 fps）
    // 动画过场（image/anime/*.ogv，bg 命令 movie=1, path=":ani/"，Ogg Theora）
    std::unique_ptr<OgvVideoFile> anime_dec_;
    Image anime_img_;
    int anime_ms_ = 0, anime_frame_ms_ = 33;
    bool anime_active_ = false, anime_loop_ = false, anime_ended_ = false;
    std::string anime_name_;
    // .ipt 帧序列动画（image/anime/*.ipt：mode="anime_full"，base{time,max,loop} + 帧名列表）
    std::vector<Image> ipt_frames_;
    size_t ipt_index_ = 0;
    int ipt_ms_ = 0, ipt_frame_ms_ = 100;
    int ipt_loop_ = 0;  // -1 = 无限循环，0 = 播一次
    bool msg_visible_ = true;
    std::string colortone_;
    int flash_frames_ = 0, quake_frames_ = 0;
    std::string pending_name_;
    // ---- 新版（iMel）状态 ----
    bool new_style_ = false;
    double design_w_ = 1920.0, design_h_ = 1080.0;  // 旧版 UI 设计坐标 1920x1080；新版=输出尺寸（1280x720）
    int logical_w_ = 0, logical_h_ = 0;             // 新版 bg/fg 逻辑画布（init.game_scale）
    std::string ui_prefix_ = "pc/ui/";
    std::string init_black_ = ":bg/black", init_white_ = ":bg/white";
    std::string title_bgm_name_;
    int init_fg_fade_ = 250;
    std::map<int, BgLayer> bg_layers_;
    std::vector<FgSprite> fg_list_;
    std::map<std::string, UiPart> title_parts_;
    // ---- 新版 UI 覆盖层 / 存档 / 设置 / 履历 ----
    struct HistoryLine { std::string name, text; };
    std::map<std::string, std::map<std::string, UiPart>> pages_;  // csv 表名 → 部件表（ui_save/ui_load/ui_config1..5/ui_backlog/ui_menu/ui_yesno/...）
    std::map<std::string, int> cfg_;        // 设置项（effect/asicon/dlg_all/hadaka/mspeed/mw_alpha/master/bgm/voice...）
    int ui_overlay_ = 0;                    // 0=无 1=LOAD 2=SAVE 3=CONFIG 4=BACKLOG 5=MENU 6=YESNO 7=EXTRA
    int ui_page_ = 1;                       // 设置页 1..5
    int save_page_ = 1;                     // 存读档页 1..11
    bool save_from_title_ = false;          // 存读档界面从标题进入（关闭后回标题）
    std::string overlay_hover_, overlay_press_;
    bool overlay_drag_ = false;             // 正在拖动 xslider
    std::string yesno_msg_;
    int yesno_action_ = 0;                  // 1=退出游戏 2=回到标题
    bool title_extra_ = false;              // 标题第二页（GALLERY：GRAPHIC/SCENE/MUSIC/BACK）
    int extra_mode_ = 0;                    // EXTRA 覆盖层：1=CG 鉴赏 2=SCENE 3=MUSIC
    int extra_sel_ = 0;
    int extra_page_ = 1;                    // 鉴赏页（CG 1..7 / SCENE 1..5 / MUSIC）
    std::vector<HistoryLine> history_;      // 对白履历（backlog）
    int hist_scroll_ = 0;
    bool ctrl_held_ = false;                // 按住 Ctrl 快进
    std::vector<std::string> script_chain_; // 已加载脚本链（初始 + excall 追加），存档重建用
    int save_seq_ = 0;                      // 最近一次存/读档编号（日志）
    std::map<int, Image> save_thumbs_;      // 当前页存档缩略图缓存（slot → Image）
    std::map<int, std::string> save_metas_; // 当前页存档元信息缓存
    int save_cache_key_ = -1;               // 缓存键（overlay*1000+page）
    void load_save_page_cache();
    Frame pending_thumb_;                 // 打开 SAVE 界面时的游戏画面快照（缩略图用）
    bool has_pending_thumb_ = false;
    bool title_active_ = false;
    int title_frames_ = 0, title_auto_frames_ = 0;
    std::string title_hover_, title_press_;
    Image brand_img_;
    bool brand_active_ = false;
    bool bgm_playing_ = false, bgm_loop_ = true;
    OggPcm bgm_pcm_;
    size_t bgm_pos_ = 0;
    std::string bgm_name_;
    bool voice_playing_ = false, voice_loop_ = false;
    OggPcm voice_pcm_;
    size_t voice_pos_ = 0;
    std::string voice_name_;
    int glyph_frames_ = 10, glyph_frame_ms_ = 250;
    bool has_bg_ = false, waiting_ = false, finished_ = false, auto_click_ = false, running_ = false;
    int wait_ms_ = 0;  // ex wait 计时（真实等待，期间动画/转场继续推进）
    bool wait_skippable_ = true;  // 点击可跳过计时等待（测试可用 --no-wait-skip 关闭）
    long long frame_no_ = 0;      // 已推进帧数（日志定位用）
    int width_ = 1280, height_ = 720;
    std::string title_, cur_script_, err_, status_, log_;
    ArtemisStats stats_;
    std::set<std::string> unsupported_;
    VgemuConfig game_cfg_;  // R7-09: vgemu_config.json + 外置 env（编码/字体辅助）
};

// 暴露给测试器的 .ast 解析入口（返回顶层 LuaVal）
bool artemis_parse_lua(const std::string& text, LuaVal& out, std::string* err);

}  // namespace vgemu
