// VGEmu core — 引擎接口 + 编译期静态注册表（不用 dlopen）
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace vgemu {

// 引擎每帧输出：RGBA8 帧缓冲（不碰任何平台图形 API）
struct Frame {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> rgba;  // width * height * 4, R,G,B,A
};

// 引擎音频输出：交错 PCM
struct AudioChunk {
    int sample_rate = 0;
    int channels = 2;
    std::vector<int16_t> pcm;
};

// 游戏资源来源抽象：桌面用本地目录，iOS 侧可换成沙盒目录/解压缓存
struct GameSource {
    std::string root;
    std::function<bool(const std::string& rel, std::vector<uint8_t>& out)> read_file;
    std::function<bool(const std::string& rel, uint64_t& size)> file_size;
};

GameSource make_dir_source(const std::string& root);

class IEngine {
public:
    virtual ~IEngine() = default;
    virtual const char* id() const = 0;
    virtual const char* display_name() const = 0;
    // 引擎指纹识别：0..100
    virtual int probe(const GameSource& src) const = 0;
    virtual bool start(const GameSource& src, std::string* err) = 0;
    // 推进一帧；返回 false 表示当前没有新帧（等待输入/未实现）
    virtual bool step(Frame& frame, AudioChunk& audio) = 0;
    virtual void input(int key, bool down) { (void)key; (void)down; }
    // 指针/触摸坐标（脚本坐标系）。触屏与鼠标共用：移动/按下前先更新坐标，再调 input()
    virtual void set_pointer(int x, int y) { (void)x; (void)y; }
    virtual std::string last_error() const { return {}; }
};

class EngineRegistry {
public:
    using Factory = std::unique_ptr<IEngine> (*)();
    static EngineRegistry& instance();
    void add(const char* id, const char* name, Factory f);
    std::unique_ptr<IEngine> create(const std::string& id) const;
    std::vector<std::string> ids() const;
    std::string display_name(const std::string& id) const;

private:
    struct Entry {
        std::string id, name;
        Factory factory;
    };
    std::vector<Entry> entries_;
};

struct EngineRegistrar {
    EngineRegistrar(const char* id, const char* name, EngineRegistry::Factory f) {
        EngineRegistry::instance().add(id, name, f);
    }
};

// 多引擎编译期静态注册
#define REGISTER_ENGINE(EngineClass, id_str, name_str)                                             \
    namespace {                                                                                    \
    ::vgemu::EngineRegistrar g_engine_reg_##EngineClass(id_str, name_str,                          \
        []() -> std::unique_ptr<::vgemu::IEngine> { return std::make_unique<EngineClass>(); });    \
    }

}  // namespace vgemu
