// VGEmu core — AdvHD Lua 5.3 host (upstream Lua 5.3.6, MIT). See advhd_lua.h.
//
// Layer 1: load-only probe (R9, unchanged behaviour).
// Layer 2: real host that executes the Script.arc menu framework
//          (GameInfo.lua include list -> ArcFileName / LegacyGame_utf8 /
//           menu_base / menu_config / menu_gallery / ui_* / LegacyGame*.lua)
//          against engine API bindings, and lets the engine invoke the Lua
//          callbacks (initLegacyGame, executeProcess, openGallery, on* input).
#include "vgemu/advhd_lua.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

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

std::string lower_ascii(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

bool starts_with(const std::string& s, const char* p) { return s.rfind(p, 0) == 0; }
bool ends_with(const std::string& s, const std::string& suf) {
    return s.size() >= suf.size() && s.compare(s.size() - suf.size(), suf.size(), suf) == 0;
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

// ---------------------------------------------------------------------------
// Host implementation
// ---------------------------------------------------------------------------

struct AdvhdLuaHostImpl {
    lua_State* L = nullptr;
    std::vector<std::pair<std::string, std::vector<uint8_t>>> members;  // original member names
    std::vector<std::string> order;
    bool order_from_gameinfo = false;
    std::vector<AdvhdLuaChunkRun> runs;
    std::vector<AdvhdLuaCall> calls;
    std::vector<AdvhdLuaAction> actions;
    AdvhdLuaHostStats stats;
    std::string last_error;
    std::map<std::string, double> registry;   // lua_Registry DWORD config
    std::map<std::string, double> variables;  // LegacyGame__lua_* variables
    std::map<std::string, double> flags;      // LegacyGame__lua_* flags
    std::set<std::string> bound_names;
};

namespace {

AdvhdLuaHostImpl* host_from(lua_State* L) {
    lua_getfield(L, LUA_REGISTRYINDEX, "vgemu_advhd_host");
    AdvhdLuaHostImpl* h = (AdvhdLuaHostImpl*)lua_touserdata(L, -1);
    lua_pop(L, 1);
    return h;
}

std::string render_args(lua_State* L, int first) {
    std::string out;
    int n = lua_gettop(L);
    for (int i = first; i <= n; ++i) {
        if (i > first) out += ", ";
        char buf[64];
        int t = lua_type(L, i);
        switch (t) {
            case LUA_TNIL:
                out += "nil";
                break;
            case LUA_TBOOLEAN:
                out += lua_toboolean(L, i) ? "true" : "false";
                break;
            case LUA_TNUMBER:
                if (lua_isinteger(L, i)) {
                    std::snprintf(buf, sizeof(buf), "%lld", (long long)lua_tointeger(L, i));
                } else {
                    std::snprintf(buf, sizeof(buf), "%.6g", (double)lua_tonumber(L, i));
                }
                out += buf;
                break;
            case LUA_TSTRING: {
                size_t len = 0;
                const char* s = lua_tolstring(L, i, &len);
                std::string v(s ? s : "", len > 64 ? 64 : len);
                out += "'" + v + (len > 64 ? "..." : "") + "'";
                break;
            }
            case LUA_TTABLE: {
                std::string tn = "[table";
                if (lua_getmetatable(L, i)) {
                    lua_getfield(L, -1, "__cname");
                    if (lua_isstring(L, -1)) {
                        tn += " ";
                        tn += lua_tostring(L, -1);
                    }
                    lua_pop(L, 2);
                }
                tn += "]";
                out += tn;
                break;
            }
            default:
                out += lua_typename(L, t);
                break;
        }
        if (out.size() > 200) {
            out += "...";
            break;
        }
    }
    return out;
}

void record_call(AdvhdLuaHostImpl* h, const std::string& name, const std::string& args, bool bound) {
    AdvhdLuaCall c;
    c.name = name;
    c.args = args;
    c.bound = bound;
    h->calls.push_back(std::move(c));
    ++h->stats.calls;
    if (!bound) ++h->stats.unbound_calls;
    if (starts_with(name, "cclass.")) ++h->stats.cclass_calls;
    if (starts_with(name, "cfunc.")) ++h->stats.cfunc_calls;
}

void record_action(AdvhdLuaHostImpl* h, const std::string& name, const std::string& detail) {
    h->actions.push_back(AdvhdLuaAction{name, detail});
    ++h->stats.actions;
}

bool is_boolish_name(const std::string& n) {
    return starts_with(n, "is") || starts_with(n, "Is") || starts_with(n, "check") || starts_with(n, "Check") ||
           starts_with(n, "has") || starts_with(n, "Has");
}

double num_arg(lua_State* L, int idx) {
    if (lua_isinteger(L, idx)) return (double)lua_tointeger(L, idx);
    if (lua_isnumber(L, idx)) return lua_tonumber(L, idx);
    return 0.0;
}

std::string key_arg(lua_State* L, int idx, bool* is_str = nullptr) {
    if (lua_type(L, idx) == LUA_TSTRING) {
        if (is_str) *is_str = true;
        size_t len = 0;
        const char* s = lua_tolstring(L, idx, &len);
        return std::string(s ? s : "", len);
    }
    if (is_str) *is_str = false;
    char buf[48];
    if (lua_isinteger(L, idx)) {
        std::snprintf(buf, sizeof(buf), "%lld", (long long)lua_tointeger(L, idx));
    } else if (lua_isnumber(L, idx)) {
        std::snprintf(buf, sizeof(buf), "%.6g", (double)lua_tonumber(L, idx));
    } else if (lua_isboolean(L, idx)) {
        return lua_toboolean(L, idx) ? "true" : "false";
    } else {
        return "nil";
    }
    return buf;
}

double registry_default(const std::string& key) {
    // Defaults mirror LegacyGame.inc's own fallbacks (initLegacyGame).
    if (key == "KeepAspectRatio") return 1;
    if (key == "messageSpeed") return 95;
    if (key == "messageAlpha") return 80;
    if (key == "autoSpeed") return 80;
    if (key == "effectSpeed") return 0;
    if (key == "bgmCutPer") return 80;
    if (key == "bgvVoiceMute") return 1;
    if (key == "enablePan") return 1;
    if (key == "drawSkipIcon") return 1;
    if (key == "MouseRButton") return 1;
    return 0;
}

void init_registry_defaults(AdvhdLuaHostImpl* h) {
    static const char* keys[] = {"KeepAspectRatio", "messageSpeed", "messageAlpha", "autoSpeed", "effectSpeed",
                                 "bgmCutPer", "bgvVoiceMute", "enablePan", "gestureDisable", "allskip",
                                 "selectReleaseSkip", "selectReleaseAuto", "drawSkipIcon", "mouseAutoMove",
                                 "skipConfirm", "hideCursor", "deactiveMode", "MouseRButton", "clickVoice",
                                 "messageWindowType", "ScreenMode", "ReadColorChange", "MswMenuHopup"};
    for (const char* k : keys) h->registry[k] = registry_default(k);
}

// ---- class system (cclass.*) ----------------------------------------------

int l_obj_method(lua_State* L);
int l_class_index(lua_State* L);
int l_cclass_index(lua_State* L);
int l_cfunc_index(lua_State* L);
int l_engine_api(lua_State* L);
int l_unbound_call(lua_State* L);
int l_global_index(lua_State* L);

int l_obj_index(lua_State* L) {
    // obj at 1, key at 2 -> method closure(cname, method)
    std::string cname;
    if (lua_getmetatable(L, 1)) {
        lua_getfield(L, -1, "__cname");
        if (lua_isstring(L, -1)) cname = lua_tostring(L, -1);
        lua_pop(L, 2);
    }
    lua_pushlstring(L, cname.data(), cname.size());
    lua_pushvalue(L, 2);
    lua_pushcclosure(L, l_obj_method, 2);
    return 1;
}

int l_new_object(lua_State* L, const std::string& cname);

int l_class_create(lua_State* L) {
    size_t len = 0;
    const char* s = lua_tolstring(L, lua_upvalueindex(1), &len);
    std::string cn(s ? s : "", len);
    return l_new_object(L, cn);
}

int l_class_index(lua_State* L) {
    // class table at 1, method at 2
    std::string cname;
    lua_getfield(L, 1, "__cname");
    if (lua_isstring(L, -1)) cname = lua_tostring(L, -1);
    lua_pop(L, 1);
    std::string method = lua_isstring(L, 2) ? lua_tostring(L, 2) : "?";
    if (method == "create" || method == "new") {
        lua_pushlstring(L, cname.data(), cname.size());
        lua_pushcclosure(L, l_class_create, 1);
        return 1;
    }
    lua_pushlstring(L, cname.data(), cname.size());
    lua_pushvalue(L, 2);
    lua_pushcclosure(L, l_obj_method, 2);
    return 1;
}

int l_new_object(lua_State* L, const std::string& cname) {
    lua_newtable(L);
    lua_newtable(L);  // metatable
    lua_pushcfunction(L, l_obj_index);
    lua_setfield(L, -2, "__index");
    lua_pushlstring(L, cname.data(), cname.size());
    lua_setfield(L, -2, "__cname");
    lua_setmetatable(L, -2);
    return 1;
}

int l_cclass_index(lua_State* L) {
    // cclass at 1, class name at 2
    std::string cname = lua_isstring(L, 2) ? lua_tostring(L, 2) : "?";
    lua_newtable(L);
    lua_pushlstring(L, cname.data(), cname.size());
    lua_setfield(L, -2, "__cname");
    lua_newtable(L);
    lua_pushcfunction(L, l_class_index);
    lua_setfield(L, -2, "__index");
    lua_setmetatable(L, -2);
    // cache into cclass table
    lua_pushvalue(L, 2);
    lua_pushvalue(L, -2);
    lua_rawset(L, 1);
    return 1;
}

int l_obj_method(lua_State* L) {
    AdvhdLuaHostImpl* h = host_from(L);
    size_t len = 0;
    const char* cs = lua_tolstring(L, lua_upvalueindex(1), &len);
    std::string cname(cs ? cs : "", len);
    const char* ms = lua_tostring(L, lua_upvalueindex(2));
    std::string method = ms ? ms : "?";

    std::string full = "cclass." + cname + ":" + method;
    std::string args = render_args(L, 2);
    bool bound = true;

    // --- lua_Registry: engine config key/value store ----------------------
    if (cname == "lua_Registry") {
        std::string key = key_arg(L, 2);
        if (method == "GetDWORD" || method == "GetInt" || method == "GetNumber") {
            auto it = h->registry.find(key);
            double v = (it != h->registry.end()) ? it->second : 0.0;
            record_call(h, full, args, true);
            lua_pushinteger(L, (lua_Integer)v);
            return 1;
        }
        if (method == "IsKeyDWORD" || method == "IsKeyInt") {
            bool ok = h->registry.count(key) > 0;
            record_call(h, full, args, true);
            lua_pushboolean(L, ok ? 1 : 0);
            return 1;
        }
        if (method == "SetDWORD" || method == "SetInt") {
            h->registry[key] = num_arg(L, 3);
            record_call(h, full, args, true);
            return 0;
        }
        record_call(h, full, args, true);
        if (is_boolish_name(method)) {
            lua_pushboolean(L, 0);
            return 1;
        }
        if (starts_with(method, "Get")) {
            lua_pushinteger(L, 0);
            return 1;
        }
        lua_pushvalue(L, 1);
        return 1;
    }

    // --- lua_Layers: parameter getters return multiple numeric values -----
    if (cname == "lua_Layers") {
        if (method == "getParam" || method == "getSubLayerParam" || method == "getLayerParam" ||
            method == "getSubLayerRect" || method == "getLayerRect" || method == "GetLayerRect") {
            record_call(h, full, args, true);
            for (int k = 0; k < 4; ++k) lua_pushinteger(L, 0);
            return 4;
        }
        if (method == "GetCursorPos" || method == "getCursorPos") {
            record_call(h, full, args, true);
            lua_pushinteger(L, 0);
            lua_pushinteger(L, 0);
            return 2;
        }
    }

    if (cname == "lua_MeasureTime") {
        if (method == "diff" || method == "Diff" || method == "GetTime") {
            record_call(h, full, args, true);
            lua_pushinteger(L, 16);
            return 1;
        }
    }
    if (method == "GetCursorPos" || method == "getCursorPos") {
        record_call(h, full, args, true);
        lua_pushinteger(L, 0);
        lua_pushinteger(L, 0);
        return 2;
    }

    // --- generic object --------------------------------------------------
    bool is_get = starts_with(method, "Get") || starts_with(method, "get") || method.find("Count") != std::string::npos;
    if (is_get) bound = false;
    record_call(h, full, args, bound);
    if (method == "delete" || method == "Delete" || method == "Release" || method == "Dispose" || method == "Close" ||
        method == "Destroy" || method == "Finalize") {
        return 0;
    }
    if (is_boolish_name(method)) {
        lua_pushboolean(L, 0);
        return 1;
    }
    if (is_get) {
        if (ends_with(method, "Name") || ends_with(method, "Text") || ends_with(method, "Path")) {
            lua_pushliteral(L, "");
        } else {
            lua_pushinteger(L, 0);
        }
        return 1;
    }
    lua_pushvalue(L, 1);  // chainable
    return 1;
}

// ---- cfunc.* (engine helpers called from Lua) -----------------------------

int l_cfunc_call(lua_State* L) {
    AdvhdLuaHostImpl* h = host_from(L);
    const char* ns = lua_tostring(L, lua_upvalueindex(1));
    std::string name = ns ? ns : "?";
    std::string args = render_args(L, 1);
    record_call(h, "cfunc." + name, args, true);

    auto arg_key = [&](int idx) { return key_arg(L, idx); };
    if (name == "LegacyGame__lua_SetVariable") {
        h->variables[arg_key(1)] = num_arg(L, 2);
        return 0;
    }
    if (name == "LegacyGame__lua_GetVariable") {
        auto it = h->variables.find(arg_key(1));
        lua_pushinteger(L, (lua_Integer)(it != h->variables.end() ? it->second : 0.0));
        return 1;
    }
    if (name == "LegacyGame__lua_SetFlag") {
        h->flags[arg_key(1)] = num_arg(L, 2);
        return 0;
    }
    if (name == "LegacyGame__lua_GetFlag") {
        auto it = h->flags.find(arg_key(1));
        lua_pushinteger(L, (lua_Integer)(it != h->flags.end() ? it->second : 0.0));
        return 1;
    }
    if (name == "LegacyGame__lua_GetGameState") return 0;  // nil -> numeric 0
    if (name == "LegacyGame__lua_NeedProcess") {
        lua_pushboolean(L, 0);
        return 1;
    }
    if (name == "LegacyGame__lua_NeedVolumeUpdate" || name == "LegacyGame__lua_NeedInterrupt" ||
        name == "LegacyGame__lua_NeedPreview" || name == "LegacyGame__lua_NeedShell") {
        lua_pushboolean(L, 0);
        return 1;
    }
    if (name == "CSaveDataManager__lua_IsData" || name == "CSaveDataManager__lua_IsResume" ||
        name == "CSaveDataManager__lua_GetEnabled") {
        lua_pushboolean(L, 0);
        return 1;
    }
    if (name == "CSaveDataManager__lua_GetSaveDataText" || name == "CSaveDataManager__lua_GetThumbnailPath" ||
        name == "CSaveDataManager__lua_GetSaveDataDate" || name == "CSaveDataManager__lua_GetSavePath") {
        lua_pushliteral(L, "");
        return 1;
    }
    if (name == "MyConv__lua_utf8tosjis") {
        if (lua_isstring(L, 1)) {
            size_t len = 0;
            const char* s = lua_tolstring(L, 1, &len);
            lua_pushlstring(L, s, len);
        } else {
            lua_pushliteral(L, "");
        }
        return 1;
    }
    // default: nil (0 results) -- statement style calls ignore it.
    return 0;
}

int l_cfunc_index(lua_State* L) {
    if (!lua_isstring(L, 2)) {
        lua_pushnil(L);
        return 1;
    }
    lua_pushvalue(L, 2);
    lua_pushcclosure(L, l_cfunc_call, 1);
    // do not cache: names are cheap and this keeps cfunc raw-empty
    return 1;
}

// ---- global fallback: auto-stub unknown lower-case engine API ------------

int l_unbound_call(lua_State* L) {
    AdvhdLuaHostImpl* h = host_from(L);
    const char* ns = lua_tostring(L, lua_upvalueindex(1));
    std::string name = ns ? ns : "?";
    std::string args = render_args(L, 1);
    record_call(h, name, args, false);
    if (is_boolish_name(name)) {
        lua_pushboolean(L, 0);
        return 1;
    }
    if (starts_with(name, "get") || starts_with(name, "Get")) {
        lua_pushinteger(L, 0);
        return 1;
    }
    return 0;
}

int l_global_index(lua_State* L) {
    if (!lua_isstring(L, 2)) {
        lua_pushnil(L);
        return 1;
    }
    size_t len = 0;
    const char* s = lua_tolstring(L, 2, &len);
    std::string name(s ? s : "", len);
    if (name.empty()) {
        lua_pushnil(L);
        return 1;
    }
    if (starts_with(name, "g_")) {  // unset engine state globals stay nil
        lua_pushnil(L);
        return 1;
    }
    if (std::isupper((unsigned char)name[0]) || name[0] == '_') {  // unknown constants stay nil
        lua_pushnil(L);
        return 1;
    }
    lua_pushlstring(L, name.data(), name.size());
    lua_pushcclosure(L, l_unbound_call, 1);
    return 1;
}

// ---- engine API bindings (name in upvalue 1) ------------------------------

int l_engine_api(lua_State* L) {
    AdvhdLuaHostImpl* h = host_from(L);
    const char* ns = lua_tostring(L, lua_upvalueindex(1));
    std::string name = ns ? ns : "?";
    std::string args = render_args(L, 1);
    record_call(h, name, args, true);

    auto Rnum = [&](double v) {
        lua_pushinteger(L, (lua_Integer)v);
        return 1;
    };
    auto Rbool = [&](bool b) {
        lua_pushboolean(L, b ? 1 : 0);
        return 1;
    };

    if (name == "getUItype") return Rnum(0);
    if (name == "getEffectRate") return Rnum(100);
    if (name == "getEffectSpeed") return Rnum(0);
    if (name == "getAutoWaitTime") return Rnum(250);
    if (name == "getLongPressTime") return Rnum(500);
    if (name == "getSoundVolume") return Rnum(100);
    if (name == "getSoundIndex") return Rnum(0);
    if (name == "getSystemSet") return Rnum(0);
    if (name == "getSystemvoiceNo") return Rnum(0);
    if (name == "getBGVAllKey" || name == "getVoiceAllKey") return Rnum(0);
    if (name == "getLangPatchFlag") return Rnum(0);
    if (name == "getAltLanguage") return Rbool(false);
    if (name == "getLocalSelectKey") return Rnum(0);
    if (name == "getLocalSelectText") {
        lua_pushliteral(L, "");
        return 1;
    }
    if (name == "getDefaultFont") {
        lua_pushliteral(L, "MS UI Gothic");
        return 1;
    }
    if (name == "checkBgvKey" || name == "checkOtherVoice" || name == "checkOverlayFunction" ||
        name == "isMessageWindowEffect" || name == "isSelectEffect" || name == "isSystemEffect") {
        return Rbool(false);
    }
    if (name == "playSystemVoice" || name == "playSystemVoiceNo") {
        record_action(h, name, args);
        return 0;
    }
    if (name == "openTitle" || name == "GalleryTitle" || name == "CG" || name == "openCg" ||
        name == "openTitleMenu") {
        record_action(h, name, args);
        return 0;
    }
    if (name == "openCmdLine") {
        record_action(h, "openCmdLine", args);
        return 0;
    }
    // statement-style bindings: keep arguments, return nothing.
    if (is_boolish_name(name)) return Rbool(false);
    if (starts_with(name, "get") || starts_with(name, "Get")) return Rnum(0);
    return 0;
}

// ---- constant tables -------------------------------------------------------

void set_num(lua_State* L, const char* name, double v) {
    lua_pushinteger(L, (lua_Integer)v);
    lua_setglobal(L, name);
}

void register_constants(lua_State* L) {
    static const char* kConfirm[] = {"LUA_CONFIRM_ALBUM", "LUA_CONFIRM_DEFAULT", "LUA_CONFIRM_LOAD",
                                     "LUA_CONFIRM_MEMLOAD", "LUA_CONFIRM_NMSLOAD", "LUA_CONFIRM_OVERWRITE",
                                     "LUA_CONFIRM_QUICKLOAD", "LUA_CONFIRM_QUIT", "LUA_CONFIRM_SELECTLOAD",
                                     "LUA_CONFIRM_TITLE"};
    for (int i = 0; i < (int)(sizeof(kConfirm) / sizeof(kConfirm[0])); ++i) set_num(L, kConfirm[i], i + 1);

    static const char* kProcess[] = {"LUA_PROCESS_ASPECTMODE", "LUA_PROCESS_AUTOLOADGAME", "LUA_PROCESS_BACKGAME",
                                     "LUA_PROCESS_CHANGELANGUAGE", "LUA_PROCESS_GAME_PAUSED", "LUA_PROCESS_GAME_UNPAUSED",
                                     "LUA_PROCESS_LOADGAME", "LUA_PROCESS_LOG_VOICEPLAY", "LUA_PROCESS_MINIMIZED",
                                     "LUA_PROCESS_MOUSEMOVE", "LUA_PROCESS_QUICKLOADGAME", "LUA_PROCESS_QUICKSAVEGAME",
                                     "LUA_PROCESS_QUIT", "LUA_PROCESS_RESUMEGAME", "LUA_PROCESS_RTSNAP",
                                     "LUA_PROCESS_SAVEGAME", "LUA_PROCESS_SCREENMODE", "LUA_PROCESS_SELECTLOADGAME",
                                     "LUA_PROCESS_SELECTSAVEGAME", "LUA_PROCESS_TITLE", "LUA_PROCESS_UPDATEBGMCUT",
                                     "LUA_PROCESS_UPDATEBGV", "LUA_PROCESS_UPDATEDATA", "LUA_PROCESS_UPDATEMSGSPEED",
                                     "LUA_PROCESS_VOICEREPEAT"};
    for (int i = 0; i < (int)(sizeof(kProcess) / sizeof(kProcess[0])); ++i) set_num(L, kProcess[i], 100 + i);

    static const char* kState[] = {"LUA_STATE_DISABLEDATA", "LUA_STATE_ENABLELOAD", "LUA_STATE_ENABLELOG",
                                   "LUA_STATE_ENABLEQLOAD", "LUA_STATE_ENABLESELECTLOAD", "LUA_STATE_ENABLESKIP",
                                   "LUA_STATE_ENABLEVOICEREPEAT", "LUA_STATE_MSGAUTO", "LUA_STATE_MSGCTRLSKIP",
                                   "LUA_STATE_MSGHIDE", "LUA_STATE_MSGOPEN", "LUA_STATE_MSGSKIP", "LUA_STATE_TRANSITION"};
    for (int i = 0; i < (int)(sizeof(kState) / sizeof(kState[0])); ++i) set_num(L, kState[i], 200 + i);

    static const char* kParam[] = {"LUA_PARAM_CENTERZ", "LUA_PARAM_COLOR", "LUA_PARAM_POS", "LUA_PARAM_RECT",
                                   "LUA_PARAM_ROTATE", "LUA_PARAM_SCALE", "LUA_PARAM_SIZE"};
    for (int i = 0; i < (int)(sizeof(kParam) / sizeof(kParam[0])); ++i) set_num(L, kParam[i], 300 + i);

    static const char* kEffect[] = {"LUA_EFFECT_OPACITY", "LUA_EFFECT_POS", "LUA_EFFECT_ROTATE", "LUA_EFFECT_SCALE"};
    for (int i = 0; i < (int)(sizeof(kEffect) / sizeof(kEffect[0])); ++i) set_num(L, kEffect[i], 400 + i);

    static const char* kKey[] = {"LUA_KEYCODE_DOWN", "LUA_KEYCODE_END", "LUA_KEYCODE_ENTER", "LUA_KEYCODE_HOME",
                                 "LUA_KEYCODE_LEFT", "LUA_KEYCODE_PAGEDOWN", "LUA_KEYCODE_PAGEUP", "LUA_KEYCODE_RIGHT",
                                 "LUA_KEYCODE_SPACE", "LUA_KEYCODE_UP"};
    for (int i = 0; i < (int)(sizeof(kKey) / sizeof(kKey[0])); ++i) set_num(L, kKey[i], 500 + i);

    static const char* kTrans[] = {"LUA_TRANSITION_ERASE", "LUA_TRANSITION_NORMAL"};
    for (int i = 0; i < (int)(sizeof(kTrans) / sizeof(kTrans[0])); ++i) set_num(L, kTrans[i], 600 + i);

    static const char* kLayer[] = {"LUA_LAYER_PNA", "LUA_LAYER_STD"};
    for (int i = 0; i < (int)(sizeof(kLayer) / sizeof(kLayer[0])); ++i) set_num(L, kLayer[i], 700 + i);

    set_num(L, "LUA_SKIPSPEED_NONE", 800);
    set_num(L, "LUA_SKIPSPEED_OMIT", 801);

    static const char* kDataMode[] = {"DATA_MODE_AUTO", "DATA_MODE_NORMAL", "DATA_MODE_QUICK"};
    for (int i = 0; i < (int)(sizeof(kDataMode) / sizeof(kDataMode[0])); ++i) set_num(L, kDataMode[i], 900 + i);
    static const char* kDataOrder[] = {"DATA_ORDER_DESC", "DATA_SORT_UPDATEDATE"};
    for (int i = 0; i < (int)(sizeof(kDataOrder) / sizeof(kDataOrder[0])); ++i) set_num(L, kDataOrder[i], 910 + i);
    set_num(L, "DATA_SORT_UPDATEDATE", 910);
    set_num(L, "DATA_ORDER_DESC", 920);

    set_num(L, "GB2312_CHARSET", 134);
    set_num(L, "SHIFTJIS_CHARSET", 128);
    set_num(L, "ArcGraphicOpenTest", 0);
    set_num(L, "AutoModeTimer", 0);
}

void register_engine_bindings(lua_State* L, AdvhdLuaHostImpl* h) {
    static const char* kApi[] = {
        "getUItype", "getEffectRate", "getEffectSpeed", "getAutoWaitTime", "getLongPressTime", "getSoundVolume",
        "getSoundIndex", "getSystemSet", "getSystemvoiceNo", "getBGVAllKey", "getVoiceAllKey", "getLangPatchFlag",
        "getAltLanguage", "getLocalSelectKey", "getLocalSelectText", "getDefaultFont", "checkBgvKey",
        "checkOtherVoice", "checkOverlayFunction", "isMessageWindowEffect", "isSelectEffect", "isSystemEffect",
        "playSystemVoice", "playSystemVoiceNo", "openTitle", "openCmdLine",
        // statement-style engine APIs
        "changeMessageWindow", "delay", "setButtonState", "SetAutoOncursor", "SetAutoOncursorPos",
        "setSelectTextColor", "hideMessageWindow", "openMessageWindowWoEffect", "resetMessageWindow",
        "startClickWaitAnimation", "initFontInformation", "LoadGameFont", "loadGameFont", "getSaveThumbKey",
        "closeMessageLog", "openMessageLog", "getMessageWindowID", "checkInitVersion", "setname", "setSelectText",
        "SetSelectText", "getLocalSelectColor", "getSoundVolumeMax", "playBgm", "playSe", "playVoice", "stopVoice",
        "openGallery", "openCgBrowser", "GalleryTitle", "CG", "openCg", "getCgList", "openTitleMenu",
    };
    for (const char* name : kApi) {
        lua_pushstring(L, name);
        lua_pushcclosure(L, l_engine_api, 1);
        lua_setglobal(L, name);
        h->bound_names.insert(name);
    }
}

void register_runtime_tables(lua_State* L) {
    // cclass
    lua_newtable(L);
    lua_newtable(L);
    lua_pushcfunction(L, l_cclass_index);
    lua_setfield(L, -2, "__index");
    lua_setmetatable(L, -2);
    lua_setglobal(L, "cclass");

    // cfunc
    lua_newtable(L);
    lua_newtable(L);
    lua_pushcfunction(L, l_cfunc_index);
    lua_setfield(L, -2, "__index");
    lua_setmetatable(L, -2);
    lua_setglobal(L, "cfunc");
}

void install_global_fallback(lua_State* L) {
    lua_pushglobaltable(L);
    lua_newtable(L);
    lua_pushcfunction(L, l_global_index);
    lua_setfield(L, -2, "__index");
    lua_setmetatable(L, -2);
    lua_pop(L, 1);
}

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (unsigned char)s[a] <= ' ') ++a;
    while (b > a && (unsigned char)s[b - 1] <= ' ') --b;
    return s.substr(a, b - a);
}

}  // namespace

namespace {
int l_msgh(lua_State* L) {
    const char* msg = lua_tostring(L, 1);
    if (msg) {
        luaL_traceback(L, L, msg, 1);
    } else {
        lua_pushliteral(L, "(error object is not a string)");
    }
    return 1;
}
}  // namespace

// ---------------------------------------------------------------------------
// AdvhdLuaHost
// ---------------------------------------------------------------------------

AdvhdLuaHost::AdvhdLuaHost() : impl_(new AdvhdLuaHostImpl()) {}
AdvhdLuaHost::~AdvhdLuaHost() {
    stop();
    delete impl_;
    impl_ = nullptr;
}

bool AdvhdLuaHost::set_members(const std::vector<std::pair<std::string, std::vector<uint8_t>>>& members,
                               std::string* err) {
    AdvhdLuaHostImpl* h = impl_;
    h->members.clear();
    h->order.clear();
    h->order_from_gameinfo = false;
    for (const auto& m : members) h->members.push_back(m);

    auto find_member = [&](const std::string& want) -> int {
        std::string lw = lower_ascii(want);
        for (size_t i = 0; i < h->members.size(); ++i) {
            if (lower_ascii(h->members[i].first) == lw) return (int)i;
        }
        return -1;
    };
    auto resolve_include = [&](const std::string& inc) -> int {
        int idx = find_member(inc);
        if (idx >= 0) return idx;
        for (const char* ext : {".lua", ".inc"}) {
            idx = find_member(inc + ext);
            if (idx >= 0) return idx;
        }
        return -1;
    };

    std::vector<bool> used(h->members.size(), false);
    auto push_idx = [&](int idx) {
        if (idx >= 0 && !used[(size_t)idx]) {
            used[(size_t)idx] = true;
            h->order.push_back(h->members[(size_t)idx].first);
        }
    };

    // GameInfo.lua include list (menu libs), recorded verbatim.
    std::vector<int> include_order;
    int gi = find_member("GameInfo.lua");
    bool has_gameinfo = false;
    if (gi >= 0) {
        used[(size_t)gi] = true;
        const auto& b = h->members[(size_t)gi].second;
        std::string txt((const char*)b.data(), b.size());
        size_t pos = 0;
        while (pos < txt.size()) {
            size_t eol = txt.find('\n', pos);
            if (eol == std::string::npos) eol = txt.size();
            std::string line = trim(txt.substr(pos, eol - pos));
            pos = eol + 1;
            if (starts_with(line, "include")) {
                size_t q1 = line.find('"');
                size_t q2 = (q1 == std::string::npos) ? std::string::npos : line.find('"', q1 + 1);
                if (q1 != std::string::npos && q2 != std::string::npos) {
                    std::string inc = line.substr(q1 + 1, q2 - q1 - 1);
                    int idx = resolve_include(inc);
                    if (idx >= 0 && std::find(include_order.begin(), include_order.end(), idx) == include_order.end())
                        include_order.push_back(idx);
                }
            }
        }
        has_gameinfo = !include_order.empty();
    }
    h->order_from_gameinfo = has_gameinfo;

    // Engine-loaded scripts that are not listed in GameInfo.lua. They must be
    // in place before menu_config.lua runs its load-time initialisation
    // (g_EnableNMS / g_UseTips / g_CASTOFF / font tables come from them).
    static const char* kEngineFirst[] = {"ArcFileName.lua", "LegacyGame_utf8.lua", "LegacyGame.lua",
                                         "VariableSize.lua", "VersionInfo.lua", "LegacyGame.inc"};
    for (const char* p : kEngineFirst) push_idx(find_member(p));

    // GameInfo includes in declared order (ArcFileName / LegacyGame_utf8 were
    // already pushed above; push_idx skips duplicates), then anything left.
    for (int idx : include_order) push_idx(idx);
    for (size_t i = 0; i < h->members.size(); ++i) {
        if (!used[i] && lower_ascii(h->members[i].first) != "gameinfo.lua") push_idx((int)i);
    }
    (void)err;
    return true;
}

void AdvhdLuaHost::stop() {
    AdvhdLuaHostImpl* h = impl_;
    if (h && h->L) {
        lua_close(h->L);
        h->L = nullptr;
    }
}

bool AdvhdLuaHost::started() const { return impl_ && impl_->L != nullptr; }

bool AdvhdLuaHost::start(std::string* err) {
    AdvhdLuaHostImpl* h = impl_;
    stop();
    h->runs.clear();
    h->calls.clear();
    h->actions.clear();
    h->stats = AdvhdLuaHostStats{};
    h->last_error.clear();
    h->registry.clear();
    h->variables.clear();
    h->flags.clear();
    h->bound_names.clear();
    init_registry_defaults(h);

    lua_State* L = luaL_newstate();
    if (!L) {
        if (err) *err = "luaL_newstate failed";
        return false;
    }
    h->L = L;
    luaL_openlibs(L);
    lua_pushlightuserdata(L, h);
    lua_setfield(L, LUA_REGISTRYINDEX, "vgemu_advhd_host");

    register_constants(L);
    register_engine_bindings(L, h);
    register_runtime_tables(L);
    install_global_fallback(L);

    auto member_bytes = [&](const std::string& name) -> const std::vector<uint8_t>* {
        for (const auto& m : h->members)
            if (m.first == name) return &m.second;
        return nullptr;
    };

    for (const std::string& name : h->order) {
        const std::vector<uint8_t>* b = member_bytes(name);
        if (!b) continue;
        AdvhdLuaChunkRun run;
        run.name = name;
        run.bytecode = is_lua53_bytecode(b->empty() ? nullptr : b->data(), b->size());
        run.ran = true;
        int status = luaL_loadbufferx(L, (const char*)b->data(), b->size(), ("@" + name).c_str(), nullptr);
        if (status != LUA_OK) {
            const char* msg = lua_tostring(L, -1);
            run.error = msg ? msg : "load failed";
            lua_pop(L, 1);
            h->last_error = name + ": " + run.error;
        } else {
            status = lua_pcall(L, 0, 0, 0);
            if (status != LUA_OK) {
                const char* msg = lua_tostring(L, -1);
                run.error = msg ? msg : "runtime error";
                lua_pop(L, 1);
                h->last_error = name + ": " + run.error;
            } else {
                run.ok = true;
            }
        }
        ++h->stats.chunks;
        if (run.ok)
            ++h->stats.chunks_ok;
        else
            ++h->stats.chunk_errors;
        h->runs.push_back(std::move(run));
    }

    // Count globals defined by the scripts.
    lua_pushglobaltable(L);
    lua_pushnil(L);
    while (lua_next(L, -2)) {
        int t = lua_type(L, -1);
        if (t == LUA_TFUNCTION) ++h->stats.globals_functions;
        else if (t == LUA_TTABLE) ++h->stats.globals_tables;
        lua_pop(L, 1);
    }
    lua_pop(L, 1);

    if (err) *err = h->last_error;
    return h->stats.chunk_errors == 0;
}

bool AdvhdLuaHost::has_global(const std::string& name) const {
    AdvhdLuaHostImpl* h = impl_;
    if (!h || !h->L) return false;
    lua_State* L = h->L;
    lua_pushglobaltable(L);
    lua_pushlstring(L, name.data(), name.size());
    lua_rawget(L, -2);
    bool ok = !lua_isnil(L, -1);
    lua_pop(L, 2);
    return ok;
}

bool AdvhdLuaHost::call(const std::string& name, const std::vector<AdvhdLuaValue>& args, AdvhdLuaValue* ret,
                        std::string* err) {
    AdvhdLuaHostImpl* h = impl_;
    if (!h || !h->L) {
        if (err) *err = "host not started";
        return false;
    }
    lua_State* L = h->L;
    size_t act_before = h->actions.size();
    lua_pushcfunction(L, l_msgh);
    int mh = lua_gettop(L);
    lua_pushglobaltable(L);
    lua_pushlstring(L, name.data(), name.size());
    lua_rawget(L, -2);
    if (!lua_isfunction(L, -1)) {
        lua_pop(L, 3);  // value, global table, message handler
        ++h->stats.callbacks_error;
        if (err) *err = "global not a function: " + name;
        h->last_error = err ? *err : name;
        return false;
    }
    lua_remove(L, -2);  // drop global table
    for (const auto& a : args) {
        switch (a.kind) {
            case AdvhdLuaValue::Nil: lua_pushnil(L); break;
            case AdvhdLuaValue::Number: lua_pushnumber(L, a.number); break;
            case AdvhdLuaValue::String: lua_pushlstring(L, a.str.data(), a.str.size()); break;
            case AdvhdLuaValue::Boolean: lua_pushboolean(L, a.boolean ? 1 : 0); break;
        }
    }
    int status = lua_pcall(L, (int)args.size(), ret ? 1 : 0, mh);
    if (status != LUA_OK) {
        const char* msg = lua_tostring(L, -1);
        std::string m = msg ? msg : "callback error";
        lua_pop(L, 1);
        lua_remove(L, mh);
        ++h->stats.callbacks_error;
        h->last_error = name + ": " + m;
        if (err) *err = m;
        return false;
    }
    lua_remove(L, mh);
    if (err) err->clear();
    ++h->stats.callbacks_ok;
    // High-level action log for Lua-implemented menu entry points.
    static const char* kMenuActions[] = {"openGallery", "openCgBrowser", "GalleryTitle", "GalleryCgMenu",
                                         "GallerySceneMenu", "GalleryBgmMenu", "GalleryTipsMenu",
                                         "GalleryNmsMenu", "openConfig", "openMessageLog", "openConfirm",
                                         "makeMenuList", "openNmsSaveLoad", "openTitle", "CG", "openTitleMenu"};
    for (const char* ma : kMenuActions) {
        if (name == ma && h->actions.size() == act_before) {
            std::string detail;
            for (size_t i = 0; i < args.size(); ++i) {
                if (i) detail += ", ";
                switch (args[i].kind) {
                    case AdvhdLuaValue::Nil: detail += "nil"; break;
                    case AdvhdLuaValue::Number: {
                        char buf[40];
                        std::snprintf(buf, sizeof(buf), "%.6g", args[i].number);
                        detail += buf;
                        break;
                    }
                    case AdvhdLuaValue::String: detail += "'" + args[i].str + "'"; break;
                    case AdvhdLuaValue::Boolean: detail += args[i].boolean ? "true" : "false"; break;
                }
            }
            record_action(h, name, detail);
        }
    }
    if (ret) {
        int t = lua_type(L, -1);
        *ret = AdvhdLuaValue{};
        if (t == LUA_TNUMBER) {
            ret->kind = AdvhdLuaValue::Number;
            ret->number = lua_tonumber(L, -1);
        } else if (t == LUA_TBOOLEAN) {
            ret->kind = AdvhdLuaValue::Boolean;
            ret->boolean = lua_toboolean(L, -1) != 0;
        } else if (t == LUA_TSTRING) {
            size_t len = 0;
            const char* s = lua_tolstring(L, -1, &len);
            ret->kind = AdvhdLuaValue::String;
            ret->str.assign(s ? s : "", len);
        }
        lua_pop(L, 1);
    }
    return true;
}

bool AdvhdLuaHost::eval(const std::string& code, std::string* result, std::string* err) {
    AdvhdLuaHostImpl* h = impl_;
    if (!h || !h->L) {
        if (err) *err = "host not started";
        return false;
    }
    lua_State* L = h->L;
    lua_pushcfunction(L, l_msgh);
    int mh = lua_gettop(L);
    int status = luaL_loadbufferx(L, code.data(), code.size(), "=eval", nullptr);
    if (status == LUA_OK) status = lua_pcall(L, 0, 1, mh);
    lua_remove(L, mh);
    if (status != LUA_OK) {
        const char* msg = lua_tostring(L, -1);
        std::string m = msg ? msg : "eval error";
        lua_pop(L, 1);
        if (err) *err = m;
        h->last_error = "eval: " + m;
        return false;
    }
    if (result) {
        if (lua_isnil(L, -1)) {
            *result = "nil";
        } else {
            lua_getglobal(L, "tostring");
            lua_pushvalue(L, -2);
            if (lua_pcall(L, 1, 1, 0) == LUA_OK) {
                const char* s = lua_tostring(L, -1);
                *result = s ? s : "";
            } else {
                *result = "?";
            }
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 1);
    return true;
}

bool AdvhdLuaHost::get_number_global(const std::string& name, double* out) const {
    AdvhdLuaHostImpl* h = impl_;
    if (!h || !h->L) return false;
    lua_State* L = h->L;
    lua_pushglobaltable(L);
    lua_pushlstring(L, name.data(), name.size());
    lua_rawget(L, -2);
    bool ok = lua_isnumber(L, -1);
    if (ok && out) *out = lua_tonumber(L, -1);
    lua_pop(L, 2);
    return ok;
}

bool AdvhdLuaHost::get_bool_global(const std::string& name, bool* out) const {
    AdvhdLuaHostImpl* h = impl_;
    if (!h || !h->L) return false;
    lua_State* L = h->L;
    lua_pushglobaltable(L);
    lua_pushlstring(L, name.data(), name.size());
    lua_rawget(L, -2);
    bool ok = lua_isboolean(L, -1);
    if (ok && out) *out = lua_toboolean(L, -1) != 0;
    lua_pop(L, 2);
    return ok;
}

bool AdvhdLuaHost::get_string_global(const std::string& name, std::string* out) const {
    AdvhdLuaHostImpl* h = impl_;
    if (!h || !h->L) return false;
    lua_State* L = h->L;
    lua_pushglobaltable(L);
    lua_pushlstring(L, name.data(), name.size());
    lua_rawget(L, -2);
    bool ok = lua_isstring(L, -1) && lua_type(L, -1) == LUA_TSTRING;
    if (ok && out) {
        size_t len = 0;
        const char* s = lua_tolstring(L, -1, &len);
        out->assign(s ? s : "", len);
    }
    lua_pop(L, 2);
    return ok;
}

const std::vector<AdvhdLuaChunkRun>& AdvhdLuaHost::chunk_runs() const { return impl_->runs; }
const std::vector<AdvhdLuaCall>& AdvhdLuaHost::calls() const { return impl_->calls; }
const std::vector<AdvhdLuaAction>& AdvhdLuaHost::actions() const { return impl_->actions; }
const AdvhdLuaHostStats& AdvhdLuaHost::stats() const { return impl_->stats; }
const std::string& AdvhdLuaHost::last_error() const { return impl_->last_error; }

void AdvhdLuaHost::clear_log() {
    impl_->calls.clear();
    impl_->actions.clear();
    impl_->stats.calls = 0;
    impl_->stats.unbound_calls = 0;
    impl_->stats.cclass_calls = 0;
    impl_->stats.cfunc_calls = 0;
    impl_->stats.actions = 0;
}

}  // namespace vgemu
