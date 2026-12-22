// Moonreel core — Moonstone DATA$TOP adapter (probe-only skeleton).
// See header: no Moonstone retail sample was available for verification, so
// nothing here is claimed as working beyond read-only signature detection.
#include "vgemu/moonstone_engine.h"

#include <cstring>

#include "vgemu/fsutil.h"

namespace vgemu {

struct MoonstoneEngine::Impl {
    MoonstoneStats stats;
    std::string err;
};

MoonstoneEngine::MoonstoneEngine() : p_(new Impl()) {}
MoonstoneEngine::~MoonstoneEngine() = default;
const MoonstoneStats& MoonstoneEngine::stats() const { return p_->stats; }
std::string MoonstoneEngine::last_error() const { return p_->err; }

int MoonstoneEngine::probe(const GameSource& src) const {
    std::vector<DirEntry> list;
    if (!list_dir_utf8(src.root, list)) return 0;
    for (const auto& d : list) {
        if (d.is_dir) continue;
        std::string l = d.name;
        for (char& c : l) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (l.find("data$top") == std::string::npos && !(l.size() > 4 && l.substr(l.size() - 4) == ".mts")) continue;
        FILE* f = open_file_utf8(src.root + "/" + d.name, "rb");
        if (!f) continue;
        char hdr[16] = {0};
        size_t n = fread(hdr, 1, sizeof(hdr), f);
        fclose(f);
        if (n >= 8 && memcmp(hdr, "DATA$TOP", 8) == 0) return 90;
    }
    return 0;
}

bool MoonstoneEngine::start(const GameSource& src, std::string* err) {
    (void)src;
    p_->err = "Moonstone DATA$TOP decoder not implemented: no retail sample on D:/E: to verify format (blocked sample)";
    if (err) *err = p_->err;
    return false;
}

bool MoonstoneEngine::step(Frame& frame, AudioChunk& audio) {
    (void)frame; (void)audio;
    return false;
}

}  // namespace vgemu

#include "vgemu/engine.h"
namespace vgemu {
REGISTER_ENGINE(MoonstoneEngine, "moonstone", "Moonstone DATA$TOP (skeleton)");
}  // namespace vgemu
