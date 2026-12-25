// VGEmu core — KiriKiri (krkr) 运行时宿主：TJS2 VM + 虚拟文件系统 + Kirikiri2 原生类
// 负责：XP3/松散文件存储、System/Storages/Scripts/Debug/Plugins 原生对象、
// Window/Layer/Bitmap/KAGParser/Timer/AsyncTrigger/Sound 等原生类，以及图层合成渲染。
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "vgemu/audio.h"
#include "vgemu/engine.h"
#include "vgemu/evb.h"
#include "vgemu/pb3.h"
#include "vgemu/tjs2_vm.h"
#include "vgemu/xp3.h"

namespace vgemu {

// KiriKiri 字形光栅回调（core 不依赖平台字体；桌面用 GDI、iOS 用 CoreText 实现）。
// codepoint: Unicode 码点；face: Font.face（UTF-8）；height: 字号像素（em 高度，>0）；
// bold/italic: 字体样式；antialias: 是否抗锯齿。
// 输出 alpha 为顶向下的 8bit 覆盖度位图；origin_x/origin_y 为位图左上角相对 drawText(x, y)（行顶）的偏移；
// advance 为水平前进像素；ascent 为基线相对行顶的距离（y + ascent = 基线）。
struct KrkrGlyph {
    int width = 0, height = 0;
    int origin_x = 0, origin_y = 0;
    int advance = 0;
    int ascent = 0;
    std::vector<uint8_t> alpha;
};
using KrkrGlyphRaster = std::function<bool(uint32_t codepoint, const std::string& face, int height, bool bold,
                                           bool italic, bool antialias, KrkrGlyph& out)>;

struct KrkrBitmap {
    int w = 0, h = 0;
    std::vector<uint8_t> bgra;  // w*h*4
    void resize(int nw, int nh);
    void fill(uint32_t color);
};

struct KrkrLayer {
    int id = 0;
    double x = 0, y = 0, w = 0, h = 0;
    int opacity = 255;
    bool visible = true;
    std::string type = "ltOpaque";
    std::shared_ptr<KrkrBitmap> bmp;
    std::shared_ptr<KrkrLayer> parent;
    std::vector<std::shared_ptr<KrkrLayer>> children;
    std::shared_ptr<tjs2::Object> tjs;  // 对应 TJS 对象（用于事件回调）
    bool is_primary = false;
    bool explicit_visible = false;  // 脚本是否显式给 visible 赋过值（krkr2 默认 Visible=false；投命中判定用）
    bool call_on_paint = false;     // krkr2 CallOnPaint：脚本 Layer.update() 置位，下次绘制前触发一次 onPaint 后清除
    int z = 0;
};

class KagParser;

// 旧式 XP3 归档内容加密（在 zlib 解压之后按 entry.Hash 处理）：
// None 不处理；Xor 全包单字节异或；Hash 逐条以 adlr 低字节异或（GARbro HashCrypt）；
// Cx 为带控制块/Tpm 的虚拟字节码过滤（GARbro CxEncryption 兼容）。
struct KrkrPackCipher {
    enum class Kind { None, Xor, Hash, Cx } kind = Kind::None;
    uint8_t key = 0;
    uint32_t mask = 0, offset = 0;
    int prolog[3] = {0, 1, 2};
    int odd[6] = {0, 1, 2, 3, 4, 5};
    int even[8] = {0, 1, 2, 3, 4, 5, 6, 7};
    std::vector<uint32_t> control_block;
    // seed (hash & 0x7f) -> 生成的 Cx 字节码
    std::unordered_map<uint32_t, std::vector<uint32_t>> program_cache;
};

class KrkrHost {
public:
    KrkrHost();
    ~KrkrHost();

    bool init(const std::string& root, const std::vector<std::pair<std::string, Xp3Archive*>>& packs,
              std::string* err);
    bool run_startup(std::string* err);
    void tick(uint64_t now_ms);
    void render(Frame& frame);
    void mix_audio(unsigned elapsed_ms, AudioChunk& audio);
    void shutdown();

    void mouse_move(int x, int y);
    void mouse_down(int x, int y, int button);
    void mouse_up(int x, int y, int button);
    void key_down(int vk);
    void key_up(int vk);

    int width() const { return win_w_; }
    int height() const { return win_h_; }
    bool exited() const { return exited_; }
    bool started() const { return started_; }
    const std::string& root() const { return root_; }
    std::string log_text() const;
    std::vector<std::string>& logs() { return logs_; }
    tjs2::Vm& vm() { return vm_; }

    // 存储
    bool read_storage(const std::string& name, std::vector<uint8_t>& out);
    bool storage_exists(const std::string& name);
    std::string resolve_loose(const std::string& rel) const;
    // 为第 idx 个挂载包设置内容解密器（与 init 的 packs 顺序一致）；索引越界忽略。
    void set_pack_cipher(size_t idx, KrkrPackCipher cipher);
    // Audit-only callback; called only after a successful archive-entry read.
    void set_pack_read_observer(std::function<void(size_t, size_t)> observer) {
        pack_read_observer_ = std::move(observer);
    }
    // 追加 KiriKiri 自动搜索路径（如 "chs.xp3>amakoi_cn/"）。
    void add_auto_path(const std::string& path) { auto_paths_.push_back(path); }
    // 挂载 EVB（Enigma Virtual Box）只读补丁容器为最高优先级存储层：
    // 条目 "data/xxx" 映射为虚拟路径 "xxx"（与 data.xp3 内条目同名），其它条目保持原名。
    // 返回 false 时 err 给出原因（未找到 EVB 魔数/解析失败/空容器）。
    bool add_evb_patch(const std::string& path, const std::string& rel, std::string* err = nullptr);
    size_t evb_entry_count() const;
    std::string evb_audit_text() const;
    // 统计/审计：EVB 层命中并成功读取的条目数、条目总数
    size_t evb_entry_count_public() const { return evb_entry_count(); }
    // 对已解压的归档条目应用内容解密（供存储读取内部使用）
    bool decrypt_pack_entry(KrkrPackCipher& cipher, const Xp3Entry& entry, std::vector<uint8_t>& data);

    // 图像解码（PNG/JPEG/WebP 自动识别）
    static bool decode_image(const uint8_t* data, size_t size, Image& out, std::string* err = nullptr);

    // 字形光栅器（平台提供；未设置时 drawText 不绘制像素、度量退回近似宽度）
    void set_glyph_raster(KrkrGlyphRaster r) {
        glyph_raster_ = std::move(r);
        glyph_cache_.clear();
    }
    // 取字形（带缓存；光栅器缺失/失败时返回按字号估算的度量，alpha 为空）
    const KrkrGlyph* fetch_glyph(uint32_t codepoint, const std::string& face, int height, bool bold, bool italic,
                                 bool antialias);
    // 文本水平度量（按字形 advance 求和）
    int measure_text_width(const std::string& utf8, const std::string& face, int height, bool bold, bool italic,
                           bool antialias);

private:
    struct Mount {
        std::string rel;
        Xp3Archive* arc;
        KrkrPackCipher cipher;
        size_t index = 0;
    };
    bool read_pack_entry(Mount& m, size_t idx, std::vector<uint8_t>& out);
    std::string root_;
    std::vector<Mount> mounts_;       // 挂载顺序（后者优先）
    struct EvbMount {
        std::string rel;
        std::shared_ptr<EvbArchive> arc;
        std::vector<uint32_t> entry_reads;
        uint32_t hits = 0;
        uint32_t hit_entries = 0;
    };
    std::vector<EvbMount> evb_mounts_;
    // lower(normalized path) -> (evb mount index, entry index)
    std::unordered_map<std::string, std::pair<size_t, size_t>> evb_index_;
    bool evb_lookup(const std::string& name, size_t* mi, size_t* ei) const;
    bool read_evb_entry(size_t mi, size_t ei, std::vector<uint8_t>& out);
    std::vector<std::string> auto_paths_;
    std::function<void(size_t, size_t)> pack_read_observer_;

    tjs2::Vm vm_;
    bool started_ = false;
    bool exited_ = false;
    // perf.frame（round9 性能埋点）：tick（脚本/事件）/ mix_audio / render 内 onPaint / render 内图层合成，
    // 单位 ns，每 120 帧汇总一行写入引擎日志（Diagnostics 可见）。
    uint64_t perf_tick_ns_ = 0, perf_mix_ns_ = 0, perf_clear_ns_ = 0, perf_paint_ns_ = 0, perf_blit_ns_ = 0;
    uint64_t perf_max_tick_ns_ = 0, perf_max_paint_ns_ = 0, perf_max_blit_ns_ = 0;
    unsigned perf_frames_ = 0;
    std::string err_;
    std::vector<std::string> logs_;
    uint64_t now_ms_ = 0;
    uint64_t frame_no_ = 0;  // tick 计数（调试用）

    // 宿主对象表
    int next_id_ = 1;
    std::map<intptr_t, std::shared_ptr<KrkrLayer>> layers_;
    std::unordered_map<const tjs2::Object*, std::weak_ptr<KrkrLayer>> layer_by_obj_;  // tjs 对象 → 图层（visible 赋值跟踪）
    std::map<intptr_t, std::shared_ptr<KrkrBitmap>> bitmaps_;
    std::shared_ptr<KrkrLayer> primary_layer_;
    std::vector<std::shared_ptr<KrkrLayer>> root_layers_;  // 各 LayerManager 的主图层（Window 根层 + null-parent 层）   // 主窗口主图层
    int win_w_ = 1280, win_h_ = 720;
    int mouse_x_ = 0, mouse_y_ = 0;
    std::map<int, bool> key_state_;
    std::map<int, std::shared_ptr<KagParser>> kag_parsers_;  // KAGParser 原生实例（host_id → 状态）
    // 命令行参数（System.getArgument / setArgument / shellExecute 模拟自重启）
    std::vector<std::string> cmdline_args_;
    bool relaunch_pending_ = false;  // shellExecute 之后紧跟的 System.exit 视为“带新参数重启自身”，不真正退出
    std::vector<tjs2::Value> continuous_handlers_;
    int next_handler_id_ = 1;
    // 计时器/事件回调队列
    struct PendingCall {
        uint64_t at_ms = 0;
        tjs2::Value fn;
        bool periodic = false;
        int id = 0;
    };
    std::vector<PendingCall> pending_calls_;
    std::vector<tjs2::Value> timers_;          // Timer 实例
    std::vector<tjs2::Value> async_triggers_;  // AsyncTrigger 实例
    std::vector<tjs2::Value> pending_async_;   // 已 trigger 待下一帧派发的 AsyncTrigger
    // VideoOverlay（krmovie 插件）简化播放状态：open/play 后到 stop_at 触发 onStatusChanged("stop")
    struct VideoState {
        tjs2::Value obj;
        uint64_t stop_at = 0;
        bool playing = false;
        bool stop_notified = false;
    };
    std::vector<VideoState> video_states_;
    std::map<int, uint64_t> timer_next_;       // timer id → 下次触发时间
    std::map<int, bool> timer_prev_enabled_;   // timer id → 上一帧 enabled（检测上升沿）
    int next_timer_id_ = 1;
    struct WaveBuffer { public:
        std::weak_ptr<tjs2::Object> owner;
        OggPcm pcm;
        uint64_t cursor = 0;  // 源采样帧位置，单位为 1 / 44100 帧
        uint64_t fade_start = 0, fade_end = 0;
        int fade_from = 0, fade_to = 0;
        bool playing = false, fading = false;
        enum class FadeAction { None, Stop, Pause } fade_action = FadeAction::None;
    };
    std::map<const tjs2::Object*, WaveBuffer> wave_buffers_;
    unsigned audio_remainder_ = 0;
    void wave_status(const std::shared_ptr<tjs2::Object>& owner, const char* status);

public:
    // Layer.beginTransition 异步转场（krkr2 tTJSNI_BaseLayer::StartTransition 语义）：
    // 立即返回，经过 options.time（毫秒）后在 tick 中执行 Exchange + onTransitionCompleted(dest, src)。
    struct PendingTransition {
        uint64_t end_ms = 0;
        bool with_children = true;
        std::string method;
        std::weak_ptr<KrkrLayer> self_layer, src_layer;
        tjs2::Value self_obj, src_obj;
    };
    std::vector<PendingTransition> pending_transitions_;
    void process_transitions();
    void complete_transition(PendingTransition pt);

private:

public:
    // TJS2 预处理器（@set/@if/@endif）宏变量，跨脚本保持（Status.tjs 的 @set 供后续脚本使用）。
    std::map<std::string, double> tjs_preproc_vars_;
    // Native sound-buffer class registration and audio mixing share this state.
    bool debug_window_ = false;
    KrkrGlyphRaster glyph_raster_;
    std::unordered_map<std::string, KrkrGlyph> glyph_cache_;
    // 输入：主窗口对象（KAGWindow 实例）、鼠标捕获层、悬停层
    std::shared_ptr<tjs2::Object> main_window_;
    std::shared_ptr<KrkrLayer> capture_owner_;
    std::shared_ptr<KrkrLayer> hover_layer_;
    bool hit_test_layer(const std::shared_ptr<KrkrLayer>& l, int lx, int ly);
    bool find_front_layer(const std::shared_ptr<KrkrLayer>& l, int px, int py, std::shared_ptr<KrkrLayer>& out,
                          int& ox, int& oy, bool test_self);
    std::shared_ptr<KrkrLayer> layer_at(int x, int y, int* ox = nullptr, int* oy = nullptr);
    void fire_layer_event(const std::shared_ptr<KrkrLayer>& l, const char* name, std::vector<tjs2::Value> args);
    // 原生转场完成时的图层交换（对应 krkr2 tTJSNI_BaseLayer::Exchange + visible/位置交换）
    void exchange_layers(const std::shared_ptr<KrkrLayer>& a, const std::shared_ptr<KrkrLayer>& b, bool with_children);

    // 原生对象构建
    void register_natives();
    void register_graphics_natives();
    void register_constants();
    tjs2::Value make_layer_value(const std::shared_ptr<KrkrLayer>& layer);
    tjs2::Value make_window_value();
    tjs2::Value make_bitmap_value(const std::shared_ptr<KrkrBitmap>& bmp);
    void log_line(const std::string& s);
    void fire_event(const std::shared_ptr<tjs2::Object>& obj, const std::string& name, std::vector<tjs2::Value> args);
    void render_layer(const std::shared_ptr<KrkrLayer>& layer, Frame& frame, int off_x, int off_y, int parent_opacity);

    friend struct KrkrNatives;
};

}  // namespace vgemu
