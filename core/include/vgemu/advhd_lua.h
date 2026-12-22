// VGEmu core — AdvHD Lua host (real Lua 5.3.6, MIT, third_party/lua53).
//
// The AdvHD engine of modern builds ("Nightmare x Sisters" 1.9) loads its
// native menus from Script.arc as precompiled Lua 5.3 bytecode chunks
// (\x1bLua\x53\x00\x19\x93\r\n\x1a\n) that call back into engine bindings
// (openTitle / openGallery / ... ws2 opcodes 0x1A / 0x1C). This module embeds
// the upstream Lua 5.3.6 interpreter so those chunks can be validated and
// hosted without any third-party bindings. Loading is real; engine API
// bindings (and therefore menu execution) are tracked separately.
#pragma once

#include <cstddef>
#include <cstdint>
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

}  // namespace vgemu
