// VGEmu core — 通用引擎（Generic）：未识别出专用引擎时的兜底播放模式
//   - 递归扫描目录里的图片（png/jpg/jpeg/bmp/webp）、视频（mp4/m4v/ogv）、文本（txt/md）、音频（ogg）
//   - 图片按路径顺序做成幻灯片（点击/确认键或自动推进，带淡入效果）
//   - 视频场景按 fps 播放，播完自动进入下一场景（点击可跳过）
//   - 文本文件按页显示（自动换行分页）；首个 ogg（优先 bgm/title 等）循环播放
//   - 顶部信息条 + 底部进度条；probe 只在有可播放内容时给低分（<=20），永远让位于专用引擎
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "vgemu/audio.h"
#include "vgemu/engine.h"
#include "vgemu/game_config.h"
#include "vgemu/pb3.h"
#include "vgemu/soft_surface.h"

namespace vgemu {

struct GenericStats {
    int images_found = 0;    // 扫描到的图片数
    int images_loaded = 0;   // 成功解码的图片数（去重）
    int images_failed = 0;   // 解码失败数（去重）
    int videos_found = 0;    // 扫描到的视频数（mp4/m4v/ogv）
    int videos_played = 0;   // 成功打开的视频数
    int text_files = 0;      // 扫描到的文本文件数
    int text_pages = 0;      // 文本分页数
    int audio_files = 0;     // 扫描到的 ogg 数
    int scenes = 0;          // 总场景数（图片 + 视频 + 文本页）
    int width = 0, height = 0;
    // 文本编码自动判定统计（decode_text 结果）
    int enc_utf8 = 0;        // UTF-8 / ASCII（含带 BOM）
    int enc_utf16 = 0;       // UTF-16 LE/BE（含带 BOM 与无 BOM 探测）
    int enc_gbk = 0;         // GBK / GB18030 超集（CP936）
    int enc_sjis = 0;        // Shift-JIS（CP932）
    int enc_fallback = 0;    // 均失败，回退非法字节清洗
    std::string last_encoding;  // 最近一次文本编码判定（utf8/gbk/sjis/utf16le/...）
    std::string title;
    std::string first_scene;
};

class GenericEngine : public IEngine {
public:
    GenericEngine();
    ~GenericEngine() override;

    const char* id() const override { return "generic"; }
    const char* display_name() const override { return "通用引擎 (Generic)"; }
    int probe(const GameSource& src) const override;
    bool start(const GameSource& src, std::string* err) override;
    bool step(Frame& frame, AudioChunk& audio) override;
    void input(int action, bool down) override;
    void set_pointer(int x, int y) override;
    std::string last_error() const override { return err_; }

    void set_glyph_raster(SoftGlyphRaster r);
    void set_auto_click(bool v) { auto_click_ = v; }
    bool exited() const { return finished_; }
    const GenericStats& stats() const { return stats_; }
    const std::string& status_text() const { return status_; }
    const std::string& log_text() const { return log_; }
    void log_line(const std::string& s);

private:
    struct Scene {
        bool is_text = false;
        bool is_video = false;
        std::string rel;    // 图片/视频/文本文件的相对路径
        std::string label;  // 显示用短名
        int page = 0;       // 文本页号
        std::string text;   // 文本页内容（已换行）
    };
    struct Scan {
        std::vector<std::string> images, videos, texts, audios;
        bool truncated = false;
    };
    struct VideoState;
    struct Bgm {
        OggPcm pcm;
        size_t pos = 0;
        bool playing = false;
        std::string rel;
    };

    static void scan_dir(const std::string& root, const std::string& rel, int depth, Scan& out, bool probe_mode);
    static std::string to_lower_ascii(std::string s);
    static std::string base_name(const std::string& path);
    bool decode_text(const std::vector<uint8_t>& raw, std::string& out, std::string* enc = nullptr,
                     bool* tie = nullptr) const;
    static std::vector<std::string> wrap_lines(const std::string& text, int size, int max_width);
    void build_text_scenes(const std::string& rel);
    void advance_scene(int delta);
    bool ensure_image(const std::string& rel);
    bool ensure_video(const std::string& rel);
    void pump_video();
    void pump_audio(AudioChunk& audio);
    void render(Frame& frame);
    const SoftGlyph* get_glyph(uint32_t cp, int size);

    GameSource src_;
    bool running_ = false;
    bool finished_ = false;
    std::string err_, status_, log_;
    GenericStats stats_;

    int width_ = 1280, height_ = 720;
    std::string title_;
    std::vector<Scene> scenes_;
    int scene_ = 0;
    int fade_ = 0;
    int auto_timer_ = 0;
    int auto_interval_ = 150;  // 自动推进间隔（帧，60fps 下 2.5s）
    bool auto_click_ = false;
    int pointer_x_ = 0, pointer_y_ = 0;
    bool pointer_valid_ = false;

    std::map<std::string, Image> img_cache_;
    std::vector<std::string> img_cache_order_;
    std::map<std::string, bool> img_tried_;
    std::string cur_img_rel_;
    std::unique_ptr<VideoState> video_;

    SoftGlyphRaster glyph_;
    std::map<uint64_t, SoftGlyph> glyph_cache_;
    SoftSurface surface_;
    int font_size_ = 28;
    Bgm bgm_;
    VgemuConfig game_cfg_;   // per-game 外置编码/字体（json > env > auto；只读，不写游戏目录）
    int cfg_text_strict_fail_ = 0;  // 显式编码严格解码失败的文件数（不回退到其他编码）
};

}  // namespace vgemu
