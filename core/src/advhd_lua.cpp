// VGEmu core — AdvHD Lua 5.3 host (upstream Lua 5.3.6, MIT). See advhd_lua.h.
#include "vgemu/advhd_lua.h"

extern "C" {
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
}

namespace vgemu {

namespace {
const unsigned char kLua53Signature[4] = {0x1b, 'L', 'u', 'a'};

bool is_lua53_bytecode(const uint8_t* data, size_t size) {
    // \x1bLua + version(0x53) + format(0) + LUAC_DATA "\x19\x93\r\n\x1a\n"
    if (!data || size < 12) return false;
    if (!(data[0] == 0x1b && data[1] == 'L' && data[2] == 'u' && data[3] == 'a')) return false;
    return data[4] == 0x53;
}
}  // namespace

const char* advhd_lua53_version() { return LUA_RELEASE; }

bool advhd_lua53_probe_chunk(const uint8_t* data, size_t size, AdvhdLuaChunkInfo& out) {
    out = AdvhdLuaChunkInfo{};
    out.bytecode = is_lua53_bytecode(data, size);
    lua_State* L = luaL_newstate();
    if (!L) {
        out.error = "luaL_newstate failed";
        return false;
    }
    // mode = NULL: accept both precompiled chunks and Lua source.
    int status = luaL_loadbufferx(L, (const char*)data, size, "=advhd", nullptr);
    if (status == LUA_OK) {
        out.loaded = true;
        lua_pop(L, 1);
    } else {
        const char* msg = lua_tostring(L, -1);
        out.error = msg ? msg : "luaL_loadbufferx failed";
    }
    lua_close(L);
    return out.loaded;
}

AdvhdLuaProbeResult advhd_lua53_probe_list(
    const std::vector<std::pair<std::string, std::vector<uint8_t>>>& members) {
    AdvhdLuaProbeResult res;
    res.chunks.reserve(members.size());
    for (const auto& m : members) {
        AdvhdLuaChunkInfo ci;
        advhd_lua53_probe_chunk(m.second.empty() ? nullptr : m.second.data(), m.second.size(), ci);
        ++res.total;
        if (ci.loaded) {
            ++res.loaded;
            if (ci.bytecode) ++res.bytecode_loaded;
        }
        res.chunks.push_back(std::move(ci));
    }
    return res;
}

}  // namespace vgemu
