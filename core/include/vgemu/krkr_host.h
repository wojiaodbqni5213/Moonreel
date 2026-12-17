// VGEmu core — KiriKiri (krkr) 运行时宿主：TJS2 VM + 虚拟文件系统 + Kirikiri2 原生类
// 负责：XP3/松散文件存储、System/Storages/Scripts/Debug/Plugins 原生对象、
// Window/Layer/Bitmap/KAGParser/Timer/AsyncTrigger/Sound 等原生类，以及图层合成渲染。
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "vgemu/engine.h"
#include "vgemu/pb3.h"
#include "vgemu/tjs2_vm.h"
#include "vgemu/xp3.h"

namespace vgemu {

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
    int z = 0;
};

class KagParser;

class KrkrHost {
public:
    KrkrHost();
    ~KrkrHost();

    bool init(const std::string& root, const std::vector<std::pair<std::string, Xp3Archive*>>& packs,
              std::string* err);
    bool run_startup(std::string* err);
    void tick(uint64_t now_ms);
    void render(Frame& frame);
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

    // 图像解码（PNG/JPEG/WebP 自动识别）
    static bool decode_image(const uint8_t* data, size_t size, Image& out, std::string* err = nullptr);

private:
    struct Mount {
        std::string rel;
        Xp3Archive* arc;
    };
    std::string root_;
    std::vector<Mount> mounts_;       // 挂载顺序（后者优先）
    std::vector<std::string> auto_paths_;

    tjs2::Vm vm_;
    bool started_ = false;
    bool exited_ = false;
    std::string err_;
    std::vector<std::string> logs_;
    uint64_t now_ms_ = 0;

    // 宿主对象表
    int next_id_ = 1;
    std::map<intptr_t, std::shared_ptr<KrkrLayer>> layers_;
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
    std::map<int, uint64_t> timer_next_;       // timer id → 下次触发时间
    std::map<int, bool> timer_prev_enabled_;   // timer id → 上一帧 enabled（检测上升沿）
    int next_timer_id_ = 1;
    bool debug_window_ = false;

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
