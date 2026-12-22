// Moonreel core — Moonstone DATA$TOP adapter (probe-only skeleton, blocked on sample).
//
// Status (honest): NO Moonstone game directory exists on this machine's D:/ or
// E:/ drives (full filename scan for DATA$TOP / data$* / *.mts found none;
// D:/废村* are ESCUDE Haison, D:/xilie1/*.pfs are Artemis PF8), so the DATA$TOP
// container and .mts script/text payloads could not be reverse-verified against
// retail data. This adapter therefore only recognises the DATA$TOP signature
// and reports the blocker; it does NOT claim any runnable title/story support.
// Once a sample is installed, implement the index parser + text decode here.
#pragma once

#include <memory>
#include <string>

#include "vgemu/engine.h"

namespace vgemu {

struct MoonstoneStats {
    int probe_score = 0;
    std::string found_file;
    std::string note;
};

class MoonstoneEngine : public IEngine {
public:
    MoonstoneEngine();
    ~MoonstoneEngine() override;
    const char* id() const override { return "moonstone"; }
    const char* display_name() const override { return "Moonstone DATA$TOP (skeleton)"; }
    int probe(const GameSource& src) const override;
    bool start(const GameSource& src, std::string* err) override;
    bool step(Frame& frame, AudioChunk& audio) override;
    std::string last_error() const override;
    const MoonstoneStats& stats() const;

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

}  // namespace vgemu
