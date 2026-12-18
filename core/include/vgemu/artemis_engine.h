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
#include "vgemu/ogv_video.h"
#include "vgemu/pfs.h"
#include "vgemu/soft_surface.h"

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
    int selects = 0;         // select 选择支条目
    int events = 0;           // evset 事件 CG
    int width = 0, height = 0;
    std::string title;
    std::string script;
    std::string encoding;
};

// 极简 Lua 值（解析 .ast / .tbl 的表构造式）
struct LuaVal {
    enum Type { Nil, Bool, Num, Str, Table } type = Nil;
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
    };
    // list_windows.tbl 的 UI 部件（mw 表 / ui_advNN 表的按钮与面板）
    struct UiPart {
        std::string name;
        std::string file;   // 相对 pc/ui/ 的路径，如 "mw/mw01"
        std::string id;
        std::string exec;   // 按钮行为（adv_qsave/adv_auto/adv_msgoff...）
        int x = 0, y = 0;
        int w = 0, h = 0;
        int cx = 0, cy = 0, cw = 0, ch = 0;  // 源图裁剪矩形（clip="x,y,w,h"）
        bool has_clip = false;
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
    void draw_outlined_text(const std::string& text, const UiFont& f, int max_lines);
    void draw_select_ui();
    // 过场效果 / 动态效果 / 触屏 / 过场动画
    void start_transition(int ms, const std::string& rule, double vague);
    void start_sprite_anim(Sprite& sp, const std::string& act, int lv);
    void advance_effects(int ms);
    void draw_movie();
    void grab_movie_frame();
    void grab_anime_frame();
    bool load_ipt(const std::string& stem);
    bool hit_ui_button(int x, int y, std::string* exec) const;
    void on_ui_exec(const std::string& exec);
    void set_pointer(int x, int y) override;
    bool load_bg(const Cmd& c);
    bool load_fg(const Cmd& c);
    bool build_mw_face(const MwFaceParam& p);  // 合成对话框头像（fa 主图+表情+facemask）
    std::string image_path(const Cmd& c) const;
    bool try_image(const std::string& rel, Image& out);
    void render(Frame& frame);
    void log_line(const std::string& s) { log_ += s + "\n"; }

    GameSource src_;
    PfsArchive pfs_;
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
    std::map<std::string, std::map<std::string, std::pair<int, int>>> fgpos_;
    // UI（消息窗/名字板/按钮条/系统面板/选择支）——数据来自 list_windows.tbl
    std::map<std::string, UiPart> mw_parts_;     // mw 表：bg01/name01/glyph01/select...
    std::map<std::string, UiPart> adv_parts_;    // ui_adv01 表：bt_qsave..bt_skip、右侧面板等
    std::map<std::string, UiFont> fonts_;         // font 表：name01/adv01/select
    std::map<std::string, Image> ui_images_;      // 已加载的 pc/ui 图片（file -> Image）
    std::string ui_variant_ = "01";
    bool ui_loaded_ = false;
    std::vector<std::string> select_texts_;       // 当前选择支选项（select 命令累积）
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
    // 过场动画（movie/*.dat，MP4/H.264）
    bool movie_playing_ = false;
    bool movie_cancel_ = true;
    std::string movie_name_;
    std::vector<Image> movie_frames_;
    size_t movie_index_ = 0;
    int movie_ms_ = 0;
    bool movie_decoded_ = false;
    std::unique_ptr<Mp4VideoFile> movie_dec_;  // 真实解码器（movie/*.dat = MP4/H.264）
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
    bool has_bg_ = false, waiting_ = false, finished_ = false, auto_click_ = false, running_ = false;
    int wait_ms_ = 0;  // ex wait 计时（真实等待，期间动画/转场继续推进）
    bool wait_skippable_ = true;  // 点击可跳过计时等待（测试可用 --no-wait-skip 关闭）
    long long frame_no_ = 0;      // 已推进帧数（日志定位用）
    int width_ = 1280, height_ = 720;
    std::string title_, cur_script_, err_, status_, log_;
    ArtemisStats stats_;
    std::set<std::string> unsupported_;
};

// 暴露给测试器的 .ast 解析入口（返回顶层 LuaVal）
bool artemis_parse_lua(const std::string& text, LuaVal& out, std::string* err);

}  // namespace vgemu
