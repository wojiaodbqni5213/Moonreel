// VGEmu core — AdvHD Lua host (real Lua 5.3.6, MIT, third_party/lua53).
//
// The AdvHD engine of modern builds ("Nightmare x Sisters" 1.9) loads its
// native menus from Script.arc as precompiled Lua 5.3 bytecode chunks
// (\x1bLua\x53\x00\x19\x93\r\n\x1a\n) that call back into engine bindings
// (openTitle / openGallery / ... ws2 opcodes 0x1A / 0x1C). This module embeds
// the upstream Lua 5.3.6 interpreter so those chunks can be validated, hosted
// and executed without any third-party bindings.
//
// Two layers:
//   * advhd_lua53_probe_*  — load-only probe (R9 behaviour, kept unchanged).
//   * AdvhdLuaHost         — real host: runs GameInfo.lua + every include with
//                            engine API bindings (C closures + cclass/cfunc
//                            runtime), records API calls/actions, and lets the
//                            engine invoke Lua callbacks (initLegacyGame,
//                            executeProcess, openGallery, onLButtonDown, ...).
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace vgemu {

struct AdvhdLuaChunkInfo {
    bool loaded = false;      // luaL_loadbufferx returned LUA_OK
    bool bytecode = false;    // starts with the Lua 5.3 binary signature
    std::string error;        // Lua error message when loaded == false
};

struct AdvhdLuaProbeResult {
    int total = 0;
    int loaded = 0;
    int bytecode_loaded = 0;
    std::vector<AdvhdLuaChunkInfo> chunks;
};

// Loads one chunk into a fresh Lua 5.3.6 state (binary or source auto-detected).
bool advhd_lua53_probe_chunk(const uint8_t* data, size_t size, AdvhdLuaChunkInfo& out);

// Probes every member (name, bytes) of e.g. Script.arc.
AdvhdLuaProbeResult advhd_lua53_probe_list(
    const std::vector<std::pair<std::string, std::vector<uint8_t>>>& members);

const char* advhd_lua53_version();

// ---------------------------------------------------------------------------
// AdvHD Lua host (execution layer)
// ---------------------------------------------------------------------------

struct AdvhdLuaValue {
    enum Kind { Nil, Number, String, Boolean };
    Kind kind = Nil;
    double number = 0.0;
    bool boolean = false;
    std::string str;

    static AdvhdLuaValue num(double v) { AdvhdLuaValue x; x.kind = Number; x.number = v; return x; }
    static AdvhdLuaValue strv(const std::string& s) { AdvhdLuaValue x; x.kind = String; x.str = s; return x; }
    static AdvhdLuaValue boolean_v(bool b) { AdvhdLuaValue x; x.kind = Boolean; x.boolean = b; return x; }
};

struct AdvhdLuaCall {
    std::string name;        // "setButtonState", "cclass.lua_Registry:GetDWORD", "cfunc.LegacyGame__lua_SetVariable"
    std::string args;        // compact rendering of the arguments
    bool bound = false;      // true = dedicated engine binding, false = auto-stubbed
};

// High-level engine action requested by the scripts (openTitle/openGallery/...).
struct AdvhdLuaAction {
    std::string name;
    std::string detail;
};

struct AdvhdLuaChunkRun {
    std::string name;
    bool bytecode = false;
    bool ran = false;
    bool ok = false;
    std::string error;
};

struct AdvhdLuaHostStats {
    int chunks = 0;
    int chunks_ok = 0;
    int chunk_errors = 0;
    int globals_functions = 0;   // function-valued globals after load
    int globals_tables = 0;      // table-valued globals after load
    int calls = 0;               // engine API / cclass / cfunc calls made by scripts
    int unbound_calls = 0;       // calls that hit an auto-stub instead of a binding
    int cclass_calls = 0;
    int cfunc_calls = 0;
    int callbacks_ok = 0;        // engine -> Lua invocations that returned without error
    int callbacks_error = 0;
    int actions = 0;
};

struct AdvhdLuaHostImpl;

// ---------------------------------------------------------------------------
// R12: Lua-driven layer graph (lua_Layers) + resource binding + pixel render
// ---------------------------------------------------------------------------
// The Script.arc menu framework builds its screens through `lua_Layers`
// (add / insertLayer / initSubLayer / setSubLayerParam / getSubLayerParam /
// setSubLayerVisible / setSubLayerHitTest / getParam / setParam / setSnap /
// copySnap / startTransition / removeLayer). The host keeps that scene graph
// and can rasterise it with real assets read through a resource callback.
// `arc` is the archive name the scripts computed (getGraphicsArcFileName),
// `file` is the member (PNA/PNG) name.
using AdvhdLuaResourceReader =
    std::function<bool(const std::string& arc, const std::string& file, std::vector<uint8_t>& out)>;

struct AdvhdLuaLayerStats {
    int groups = 0;
    int layers = 0;
    int sublayers = 0;
    int sublayers_visible = 0;
    int drawn = 0;            // PNA/PNG parts blitted
    int missing_assets = 0;   // layers whose asset could not be read/decoded
    int drawn_pixels = 0;     // non-transparent pixels written
};

class AdvhdLuaHost {
public:
    AdvhdLuaHost();
    ~AdvhdLuaHost();
    AdvhdLuaHost(const AdvhdLuaHost&) = delete;
    AdvhdLuaHost& operator=(const AdvhdLuaHost&) = delete;

    // Feed the members of Script.arc (e.g. from advhd_arc_parse). GameInfo.lua's
    // include list decides the load order; any remaining chunks are appended.
    bool set_members(const std::vector<std::pair<std::string, std::vector<uint8_t>>>& members,
                     std::string* err = nullptr);

    // R12: graphics/arc resource binding. reader is used when a PNA layer is
    // initialised / rendered; aliases map logical PNA names ("Sys_Title.pna")
    // to the member that actually holds them ("sys_nms.pna"). Set before start().
    void set_resource_reader(AdvhdLuaResourceReader reader);
    void add_asset_alias(const std::string& from, const std::string& to);

    // R12: rasterise the lua_Layers scene graph into RGBA8 (transparent bg).
    // Requires a resource reader for PNA/PNG layers; stateless w.r.t. host state.
    bool render_layers(int width, int height, std::vector<uint8_t>& rgba, AdvhdLuaLayerStats* stats = nullptr,
                       std::string* info = nullptr);
    std::string layer_report() const;  // text dump of groups/layers/sublayers
    const std::string& load_proc() const;  // LegacyGame__lua_SetLoadProc() argument
    const std::vector<std::string>& sound_events() const;  // lua_Sounds BgmPlay/PlaySe log
    const std::vector<std::string>& interrupt_requests() const;  // LegacyGame__lua_NeedInterrupt log

    // Create the Lua state, register the engine API bindings and run every chunk.
    bool start(std::string* err = nullptr);
    void stop();
    bool started() const;

    // Engine -> Lua.
    bool has_global(const std::string& name) const;
    bool call(const std::string& name, const std::vector<AdvhdLuaValue>& args,
              AdvhdLuaValue* ret = nullptr, std::string* err = nullptr);

    // Read back host state.
    bool get_number_global(const std::string& name, double* out) const;
    bool get_bool_global(const std::string& name, bool* out) const;
    bool get_string_global(const std::string& name, std::string* out) const;
    // Evaluate a source snippet inside the host state (protected). Used by the
    // harness to drive scenarios; result rendered via tostring().
    bool eval(const std::string& code, std::string* result = nullptr, std::string* err = nullptr);

    const std::vector<AdvhdLuaChunkRun>& chunk_runs() const;
    const std::vector<AdvhdLuaCall>& calls() const;
    const std::vector<AdvhdLuaAction>& actions() const;
    const AdvhdLuaHostStats& stats() const;
    const std::string& last_error() const;
    int callbacks_ok() const { return stats().callbacks_ok; }
    void clear_log();

private:
    AdvhdLuaHostImpl* impl_ = nullptr;
};

}  // namespace vgemu
