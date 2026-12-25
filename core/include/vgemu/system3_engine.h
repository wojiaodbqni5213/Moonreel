// Moonreel core — AliceSoft System 1-3 ("system3-sdl2" family) probe-only adapter.
//
// Status (honest):
//   * The only System 1-3 generation sample on this machine is the System 3.0
//     ".DAT" flavour (D:/ls/兰斯全集/兰斯 4.1, 兰斯 4.2 — ACG/BCG/CCG.DAT +
//     ADISK.DAT + AMUS.DAT + GAIJI.DAT + MSGSKIP.DAT + ASLEEP_*.DAT). That
//     flavour is already detected and played by the existing "sys35" engine
//     (AliceSoft System35/39, sys35_s3 VM); nothing here replaces it.
//   * This adapter is a family-level recogniser only. It covers the documented
//     System 1/2 launcher names (AISYS.EXE / AISYS.COM) and the system3-sdl2
//     port config (system3.ini [config] game=...), which the sys35 probe does
//     not claim. NO System 1/2 sample exists on disk, so no VM is implemented
//     and start() always reports the blocker.
//   * probe() is capped at 75, below sys35's 80..95 score for the System 3.0
//     DAT flavour, so a directory playable by sys35 never selects this engine.
//
// Family facts: Aether README (system3-sdl2 runtime for AliceSoft System 1-3),
// kichikuou/system3-sdl2 documented data layout, ShinkiEMU public detection
// notes, engine_detect.py "system3" rules. No GPL code copied.
#pragma once

#include <memory>
#include <string>

#include "vgemu/engine.h"

namespace vgemu {

struct System3ProbeInfo {
    int score = 0;
    std::string note;
};

class System3Engine : public IEngine {
public:
    System3Engine();
    ~System3Engine() override;
    const char* id() const override { return "system3"; }
    const char* display_name() const override { return "AliceSoft System 1-3 (system3-sdl2, probe-only)"; }
    int probe(const GameSource& src) const override;
    bool start(const GameSource& src, std::string* err) override;
    bool step(Frame& frame, AudioChunk& audio) override;
    std::string last_error() const override;
    const System3ProbeInfo& probe_info() const;

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

}  // namespace vgemu
