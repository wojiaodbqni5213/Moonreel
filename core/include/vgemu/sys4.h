// VGEmu core — System4 (AliceSoft AI2) engine public interface
#pragma once

#include <memory>
#include <string>

#include "vgemu/engine.h"
#include "vgemu/soft_surface.h"

namespace vgemu {

namespace sys4 {
class Vm;
}

class Sys4Engine : public IEngine {
public:
    Sys4Engine();
    ~Sys4Engine() override;

    const char* id() const override { return "sys4"; }
    const char* display_name() const override { return "System4 (AI2)"; }
    int probe(const GameSource& src) const override;
    bool start(const GameSource& src, std::string* err) override;
    bool step(Frame& frame, AudioChunk& audio) override;
    void input(int key, bool down) override;
    void set_pointer(int x, int y) override;
    std::string last_error() const override;

    // Optional platform hooks (used by player / iOS bridge / harness)
    void set_glyph_raster(SoftGlyphRaster raster);
    void set_auto_click(bool on);
    bool exited() const;

    // Diagnostics for harness/tests
    sys4::Vm* vm();
    int frames() const;
    std::string stats() const;
    std::string trace_summary(int max_lines = 40) const;
    std::string get_trace(int max_lines = 400) const;
    std::string missing_summary(int max_lines = 80) const;
    void set_trace_hll(bool on);
    void set_insn_limit(int64_t n);
    // Wait until the VM thread has consumed the latest tick and is blocked
    // waiting for the next one. Makes harness frame/input timing deterministic.
    bool wait_vm_idle(int timeout_ms = 2000);

private:
    bool start_impl(const GameSource& src, std::string* err);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace vgemu
