// VGEmu core — 引擎注册表 + 本地目录 GameSource
#include "vgemu/engine.h"

#include "vgemu/fsutil.h"

namespace vgemu {

EngineRegistry& EngineRegistry::instance() {
    static EngineRegistry reg;
    return reg;
}

void EngineRegistry::add(const char* id, const char* name, Factory f) {
    for (auto& e : entries_) {
        if (e.id == id) { e.name = name; e.factory = f; return; }
    }
    entries_.push_back({id, name, f});
}

std::unique_ptr<IEngine> EngineRegistry::create(const std::string& id) const {
    for (auto& e : entries_)
        if (e.id == id) return e.factory();
    return nullptr;
}

std::vector<std::string> EngineRegistry::ids() const {
    std::vector<std::string> r;
    for (auto& e : entries_) r.push_back(e.id);
    return r;
}

std::string EngineRegistry::display_name(const std::string& id) const {
    for (auto& e : entries_)
        if (e.id == id) return e.name;
    return {};
}

GameSource make_dir_source(const std::string& root) {
    GameSource src;
    src.root = root;
    src.read_file = [root](const std::string& rel, std::vector<uint8_t>& out) -> bool {
        return read_file_utf8(root + "/" + rel, out);
    };
    src.file_size = [root](const std::string& rel, uint64_t& size) -> bool {
        return file_size_utf8(root + "/" + rel, size);
    };
    return src;
}

}  // namespace vgemu
