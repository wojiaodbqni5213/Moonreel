// VGEmu core — Artemis Engine 骨架实现（PFS/PF8 + .ast Lua 表脚本）
#include "vgemu/artemis_engine.h"
#include "vgemu/wmv_mf.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <chrono>

#include "vgemu/fsutil.h"
#include "vgemu/image_io.h"

#ifndef MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#endif
#include "../third_party/miniz.h"

namespace vgemu {

struct ArtemisEngine::Impl {};  // 预留（保持 ABI 稳定）

// ============================================================================
// 极简 Lua 值解析器（表构造式 / 字符串 / 数字 / 布尔 / nil / 标识符）
// ============================================================================
namespace {

std::string art_sval(const LuaVal* v);
int art_ival(const LuaVal* v, int def);
uint32_t art_hex(const std::string& s, uint32_t def);
bool art_png_pos(const uint8_t* d, size_t n, int& x, int& y);

struct LuaParser {
    const std::string& s;
    size_t p = 0;
    std::string err;

    explicit LuaParser(const std::string& text) : s(text) {}

    void skip() {
        for (;;) {
            while (p < s.size() && std::isspace((unsigned char)s[p])) ++p;
            if (p + 1 < s.size() && s[p] == '-' && s[p + 1] == '-') {
                if (p + 3 < s.size() && s[p + 2] == '[' && s[p + 3] == '[') {
                    size_t e = s.find("]]", p + 4);
                    p = e == std::string::npos ? s.size() : e + 2;
                } else {
                    size_t e = s.find('\n', p + 2);
                    p = e == std::string::npos ? s.size() : e + 1;
                }
                continue;
            }
            break;
        }
    }
    bool lit(char c) { skip(); if (p < s.size() && s[p] == c) { ++p; return true; } return false; }
    static bool idchar(char c) { return std::isalnum((unsigned char)c) || c == '_'; }

    bool string(std::string& out) {
        skip();
        if (p >= s.size() || (s[p] != '"' && s[p] != '\'')) return false;
        char q = s[p++];
        out.clear();
        while (p < s.size() && s[p] != q) {
            char c = s[p++];
            if (c == '\\' && p < s.size()) {
                char e = s[p++];
                switch (e) {
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'a': out.push_back('\a'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'v': out.push_back('\v'); break;
                    case '\\': out.push_back('\\'); break;
                    case '"': out.push_back('"'); break;
                    case '\'': out.push_back('\''); break;
                    default: out.push_back(e); break;
                }
            } else {
                out.push_back(c);
            }
        }
        if (p < s.size()) ++p;
        return true;
    }

    bool number(LuaVal& v) {
        skip();
        size_t q = p;
        if (q < s.size() && (s[q] == '-' || s[q] == '+')) ++q;
        bool any = false;
        while (q < s.size() && std::isdigit((unsigned char)s[q])) { ++q; any = true; }
        if (q < s.size() && s[q] == '.') { ++q; while (q < s.size() && std::isdigit((unsigned char)s[q])) { ++q; any = true; } }
        if (!any) return false;
        if (q < s.size() && (s[q] == 'e' || s[q] == 'E')) { /* 指数形式不常见，跳过 */ }
        v.type = LuaVal::Num;
        v.num = std::strtod(s.substr(p, q - p).c_str(), nullptr);
        p = q;
        return true;
    }

    bool value(LuaVal& v, int depth = 0) {
        if (depth > 64) { err = "lua: too deep"; return false; }
        skip();
        if (p >= s.size()) { err = "lua: unexpected eof"; return false; }
        char c = s[p];
        if (c == '"' || c == '\'') {
            v.type = LuaVal::Str;
            return string(v.s);
        }
        if (c == '{') return table(v, depth);
        if (c == '-' || std::isdigit((unsigned char)c)) {
            if (number(v)) return true;
        }
        if (idchar(c)) {
            size_t q = p;
            while (q < s.size() && idchar(s[q])) ++q;
            std::string id = s.substr(p, q - p);
            p = q;
            v = LuaVal{};
            if (id == "true") { v.type = LuaVal::Bool; v.b = true; }
            else if (id == "false") { v.type = LuaVal::Bool; v.b = false; }
            else if (id == "nil") { v.type = LuaVal::None; }
            else { v.type = LuaVal::Str; v.s = id; }
            return true;
        }
        err = "lua: unexpected char '" + std::string(1, c) + "' at " + std::to_string(p);
        return false;
    }

    bool table(LuaVal& v, int depth) {
        if (!lit('{')) { err = "lua: expected '{'"; return false; }
        v = LuaVal{};
        v.type = LuaVal::Table;
        for (;;) {
            skip();
            if (p >= s.size()) { err = "lua: unterminated table"; return false; }
            if (s[p] == '}') { ++p; return true; }
            // 尝试 key = value（也支持 ["key"] = value）
            size_t save = p;
            std::string key;
            bool kv = false;
            if (s[p] == '[') {
                ++p;
                LuaVal k;
                if (value(k, depth + 1) && lit(']')) {
                    // 支持 ["key"]= 与 [数字]=（0022.ast 的 delay/帧表用到）
                    if (k.type == LuaVal::Str) key = k.s;
                    else if (k.type == LuaVal::Num) key = std::to_string(k.integer());
                    else if (k.type == LuaVal::Bool) key = k.b ? "true" : "false";
                    kv = !key.empty() && lit('=');
                }
                p = kv ? p : save;
            } else if (idchar(s[p])) {
                size_t q = p;
                while (q < s.size() && idchar(s[q])) ++q;
                key = s.substr(p, q - p);
                size_t after = q;
                while (after < s.size() && std::isspace((unsigned char)s[after])) ++after;
                if (after < s.size() && s[after] == '=' && !(after + 1 < s.size() && s[after + 1] == '=')) {
                    p = after + 1;
                    kv = true;
                }
            }
            LuaVal item;
            if (!value(item, depth + 1)) return false;
            if (kv) v.kv[key] = std::move(item);
            else v.arr.push_back(std::move(item));
            skip();
            if (p < s.size() && (s[p] == ',' || s[p] == ';')) ++p;
        }
    }
};

std::string trim_str(std::string s);  // 前向声明（定义在下方）

std::string flatten_text(const LuaVal& v) {
    std::string out;
    if (v.type == LuaVal::Str) {
        // ruby 标记片段（{ "rt2" } / { "rt" } / { "ruby" }）是注音控制，不应出现在正文里
        std::string t = trim_str(v.s);
        if (t == "rt" || t == "rt2" || t == "ruby" || t == "/ruby") return out;
        return v.s;
    }
    if (v.type != LuaVal::Table) return out;
    for (const auto& x : v.arr) out += flatten_text(x);
    return out;
}

std::string trim_str(std::string s) {
    while (!s.empty() && std::isspace((unsigned char)s.front())) s.erase(s.begin());
    while (!s.empty() && std::isspace((unsigned char)s.back())) s.pop_back();
    return s;
}

// ============================================================================
// 16-bit PNG 回退解码（artemis 的 image/sd/*.png 是 16bit RGBA；共享 png_decode 只支持 8bit）。
// 仅支持非交错、位深 16、颜色类型 0/2/4/6；16→8 取高字节，输出 BGRA。
// ============================================================================
uint32_t art_be32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
uint8_t art_paeth(int a, int b, int c) {
    int p = a + b - c;
    int pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
    if (pa <= pb && pa <= pc) return (uint8_t)a;
    if (pb <= pc) return (uint8_t)b;
    return (uint8_t)c;
}
bool art_png16_decode(const uint8_t* data, size_t size, Image& out) {
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    if (size < 33 || std::memcmp(data, sig, 8) != 0) return false;
    int width = 0, height = 0, bit_depth = 0, color_type = 0, interlace = 0;
    std::vector<uint8_t> idat;
    bool have_ihdr = false;
    size_t pos = 8;
    while (pos + 12 <= size) {
        uint32_t len = art_be32(data + pos);
        const uint8_t* type = data + pos + 4;
        const uint8_t* body = data + pos + 8;
        if (pos + 12 + (size_t)len > size) break;
        if (std::memcmp(type, "IHDR", 4) == 0 && len >= 13) {
            width = (int)art_be32(body);
            height = (int)art_be32(body + 4);
            bit_depth = body[8];
            color_type = body[9];
            interlace = body[12];
            have_ihdr = true;
        } else if (std::memcmp(type, "IDAT", 4) == 0) {
            idat.insert(idat.end(), body, body + len);
        } else if (std::memcmp(type, "IEND", 4) == 0) {
            break;
        }
        pos += 12 + (size_t)len;
    }
    if (!have_ihdr || bit_depth != 16 || interlace != 0 || width <= 0 || height <= 0 || width > 8192 || height > 8192)
        return false;
    int channels = 0;
    switch (color_type) {
        case 0: channels = 1; break;
        case 2: channels = 3; break;
        case 4: channels = 2; break;
        case 6: channels = 4; break;
        default: return false;
    }
    if (idat.empty()) return false;
    size_t raw_len = 0;
    void* raw = tinfl_decompress_mem_to_heap(idat.data(), idat.size(), &raw_len, TINFL_FLAG_PARSE_ZLIB_HEADER);
    if (!raw) return false;
    const size_t bpp = (size_t)channels * 2;
    const size_t stride = (size_t)width * bpp;
    const size_t need = (stride + 1) * (size_t)height;
    if (raw_len < need) { std::free(raw); return false; }
    const uint8_t* src = (const uint8_t*)raw;
    std::vector<uint8_t> cur(stride, 0), prev(stride, 0);
    std::vector<uint8_t> bgra((size_t)width * (size_t)height * 4, 0);
    for (int y = 0; y < height; ++y) {
        uint8_t ft = src[(size_t)y * (stride + 1)];
        const uint8_t* line = src + (size_t)y * (stride + 1) + 1;
        for (size_t x = 0; x < stride; ++x) {
            int a = x >= bpp ? cur[x - bpp] : 0;
            int b = prev[x];
            int c = x >= bpp ? prev[x - bpp] : 0;
            uint8_t v = line[x];
            switch (ft) {
                case 0: break;
                case 1: v = (uint8_t)(v + a); break;
                case 2: v = (uint8_t)(v + b); break;
                case 3: v = (uint8_t)(v + ((a + b) >> 1)); break;
                case 4: v = (uint8_t)(v + art_paeth(a, b, c)); break;
                default: break;
            }
            cur[x] = v;
        }
        uint8_t* drow = bgra.data() + (size_t)y * (size_t)width * 4;
        for (int x = 0; x < width; ++x) {
            const uint8_t* p = &cur[(size_t)x * bpp];
            uint8_t r = 0, g = 0, b = 0, a = 255;
            if (channels == 4) { r = p[0]; g = p[2]; b = p[4]; a = p[6]; }
            else if (channels == 3) { r = p[0]; g = p[2]; b = p[4]; }
            else if (channels == 2) { r = g = b = p[0]; a = p[2]; }
            else { r = g = b = p[0]; }
            uint8_t* d = drow + (size_t)x * 4;
            d[0] = b; d[1] = g; d[2] = r; d[3] = a;
        }
        prev.swap(cur);
    }
    std::free(raw);
    out.width = width;
    out.height = height;
    out.has_alpha = (channels == 2 || channels == 4);
    out.bgra = std::move(bgra);
    return true;
}

}  // namespace

bool artemis_parse_lua(const std::string& text, LuaVal& out, std::string* err) {
    LuaParser lp(text);
    lp.skip();
    // 允许 `ast = { ... }` / `init={ ... }` 这类顶层赋值
    if (lp.p < lp.s.size() && (std::isalpha((unsigned char)lp.s[lp.p]) || lp.s[lp.p] == '_')) {
        size_t q = lp.p;
        while (q < lp.s.size() && lp.idchar(lp.s[q])) ++q;
        size_t after = q;
        while (after < lp.s.size() && std::isspace((unsigned char)lp.s[after])) ++after;
        if (after < lp.s.size() && lp.s[after] == '=' && !(after + 1 < lp.s.size() && lp.s[after + 1] == '='))
            lp.p = after + 1;
    }
    bool ok = lp.value(out);
    if (!ok && err) *err = lp.err.empty() ? "lua: parse failed" : lp.err;
    return ok;
}

// 解析整个顶层为赋值集合的文件（新版 system/table/list_android.tbl: init={...} csv={...} ...）
bool ArtemisEngine::parse_lua_root(const std::string& text, LuaVal& out, std::string* err) {
    out = LuaVal{};
    out.type = LuaVal::Table;
    LuaParser lp(text);
    for (;;) {
        lp.skip();
        if (lp.p >= lp.s.size()) break;
        if (lp.s[lp.p] == ',' || lp.s[lp.p] == ';') { ++lp.p; continue; }
        if (!std::isalpha((unsigned char)lp.s[lp.p]) && lp.s[lp.p] != '_') {
            if (err) *err = "lua root: unexpected char at " + std::to_string(lp.p);
            return false;
        }
        size_t q = lp.p;
        while (q < lp.s.size() && LuaParser::idchar(lp.s[q])) ++q;
        std::string name = lp.s.substr(lp.p, q - lp.p);
        lp.p = q;
        lp.skip();
        if (lp.p >= lp.s.size() || lp.s[lp.p] != '=') continue;
        ++lp.p;
        LuaVal v;
        if (!lp.value(v)) { if (err) *err = lp.err.empty() ? "lua root: value failed" : lp.err; return false; }
        out.kv[name] = std::move(v);
    }
    return true;
}

// ============================================================================
// 引擎
// ============================================================================
ArtemisEngine::ArtemisEngine() : impl_(std::make_unique<Impl>()) {}
ArtemisEngine::~ArtemisEngine() = default;

void ArtemisEngine::reset_state() {
    cmds_.clear(); texts_.clear(); unsupported_.clear();
    pc_ = 0; text_index_ = 0;
    cur_text_.clear(); cur_name_.clear(); chapter_.clear(); pending_name_.clear();
    bg_img_ = Image{}; bg_scaled_ = Image{}; sprites_.clear(); faces_.clear(); fgpos_.clear();
    mw_faces_.clear(); mw_face_img_ = Image{}; mw_face_mask_ = Image{}; mw_face_cur_.clear(); mw_face_key_.clear();
    mw_face_x_ = 64; mw_face_y_ = 646;
    mw_face_alpha_ = 255; mw_face_fade_dir_ = 0; mw_face_fade_from_ = 0; mw_face_fade_acc_ = 0;
    hover_part_.clear(); press_part_.clear(); press_hold_ = false; press_show_frames_ = 0;
    msg_visible_ = true; colortone_.clear(); flash_frames_ = quake_frames_ = 0;
    mw_parts_.clear(); adv_parts_.clear(); fonts_.clear(); ui_images_.clear();
    ui_loaded_ = false;
    cmd_text_idx_.clear(); labels_.clear(); select_options_.clear();
    select_active_ = false; select_highlight_ = 0; select_auto_frames_ = 0;
    select_group_pc_ = 0; select_group_visits_.clear(); vars_.clear();
    bg_prev_ = Image{}; trans_active_ = false; trans_ms_ = trans_total_ms_ = 0;
    rule_img_ = Image{}; trans_vague_ = 0.0;
    glyph_frame_ = 0; glyph_ms_ = 0;
    pointer_x_ = pointer_y_ = 0; auto_mode_ = skip_mode_ = false;
    movie_playing_ = false; movie_cancel_ = true; movie_name_.clear();
    movie_frames_.clear(); movie_index_ = 0; movie_ms_ = 0; movie_decoded_ = false;
    movie_dec_.reset(); movie_wmv_.reset(); movie_img_ = Image{}; movie_frame_ms_ = 33;
    anime_dec_.reset(); anime_img_ = Image{}; anime_ms_ = 0; anime_frame_ms_ = 33;
    anime_active_ = false; anime_loop_ = false; anime_ended_ = false; anime_name_.clear();
    ipt_frames_.clear(); ipt_index_ = 0; ipt_ms_ = 0; ipt_frame_ms_ = 100; ipt_loop_ = 0;
    has_bg_ = false;
    waiting_ = false; wait_ms_ = 0; finished_ = false; running_ = false; frame_no_ = 0;
    // 新版状态
    new_style_ = false;
    design_w_ = 1920.0; design_h_ = 1080.0;
    logical_w_ = 0; logical_h_ = 0;
    ui_prefix_ = "pc/ui/";
    init_black_ = ":bg/black"; init_white_ = ":bg/white";
    title_bgm_name_.clear(); init_fg_fade_ = 250;
    bg_layers_.clear(); fg_list_.clear(); title_parts_.clear();
    title_active_ = false; title_frames_ = title_auto_frames_ = 0;
    title_hover_.clear(); title_press_.clear();
    pages_.clear(); cfg_.clear(); cfg_reset();
    ui_overlay_ = 0; ui_page_ = 1; save_page_ = 1; save_from_title_ = false;
    overlay_hover_.clear(); overlay_press_.clear(); overlay_drag_ = false;
    yesno_msg_.clear(); yesno_action_ = 0;
    title_extra_ = false; extra_mode_ = 0; extra_sel_ = 0;
    history_.clear(); hist_scroll_ = 0; ctrl_held_ = false;
    script_chain_.clear(); save_seq_ = 0;
    brand_img_ = Image{}; brand_active_ = false;
    bgm_playing_ = false; bgm_loop_ = true; bgm_pcm_ = OggPcm{}; bgm_pos_ = 0; bgm_name_.clear();
    voice_playing_ = false; voice_pcm_ = OggPcm{}; voice_pos_ = 0; voice_name_.clear();
    glyph_frames_ = 10; glyph_frame_ms_ = 250;
    err_.clear(); status_.clear(); log_.clear();
    stats_ = ArtemisStats{};
    title_.clear(); cur_script_.clear();
    width_ = 1280; height_ = 720;
}

int ArtemisEngine::probe(const GameSource& src) const {
    uint64_t sz = 0;
    bool pfs = src.file_size ? src.file_size("root.pfs", sz) : false;
    if (!pfs) {
        std::vector<uint8_t> tmp;
        if (src.read_file) pfs = src.read_file("root.pfs", tmp);
    }
    if (!pfs) return 0;
    uint64_t ini = 0;
    bool has_ini = src.file_size ? src.file_size("system.ini", ini) : false;
    return has_ini ? 95 : 75;
}

size_t ArtemisEngine::pfs_total_entries() const {
    size_t n = pfs_.count();
    for (const auto& v : extra_vols_) n += v->count();
    return n;
}

// 多卷 PFS 读取：PC 版把素材分散在 root.pfs + root.pfs.000..004 + 更新卷 root.pfs.010/.011。
// 每个卷是独立 PF8（自带头部/索引/密钥）；查表顺序为较新的附加卷 → root.pfs。
bool ArtemisEngine::pfs_read(const std::string& name, std::vector<uint8_t>& out, std::string* err) const {
    for (const auto& v : extra_vols_) {
        if (v->find(name) && v->read(name, out, nullptr)) return true;
    }
    return pfs_.read(name, out, err);
}

void ArtemisEngine::load_config() {
    std::vector<uint8_t> raw;
    if (!pfs_read("system/table/list_windows.tbl", raw)) {
        // 新版 iMel Artemis（Android/PC 移植）：system/table/list_android.tbl + list_android_ja.tbl + pa/ja UI
        std::vector<uint8_t> rawt, rawja;
        if (pfs_read("system/table/list_android.tbl", rawt) &&
            pfs_read("system/table/list_android_ja.tbl", rawja)) {
            load_config_new(std::string((const char*)rawt.data(), rawt.size()),
                            std::string((const char*)rawja.data(), rawja.size()));
        }
        return;
    }
    std::string t((const char*)raw.data(), raw.size());
    auto grab = [&](const std::string& key) -> std::string {
        size_t i = t.find(key + "=");
        if (i == std::string::npos) return {};
        i += key.size() + 1;
        size_t e = t.find_first_of("\r\n", i);
        std::string v = trim_str(t.substr(i, (e == std::string::npos ? t.size() : e) - i));
        while (!v.empty() && (v.back() == ',' || v.back() == ';')) v.pop_back();
        if (v.size() >= 2 && ((v.front() == '"' && v.back() == '"') || (v.front() == '\'' && v.back() == '\'')))
            v = v.substr(1, v.size() - 2);
        return v;
    };
    std::string title = grab("game_title");
    if (!title.empty()) title_ = title;
    std::string scale = grab("game_scale");
    if (!scale.empty()) {
        int w = 0, h = 0;
        if (std::sscanf(scale.c_str(), "{%d,%d}", &w, &h) == 2 && w >= 64 && h >= 64 && w <= 8192 && h <= 8192) {
            width_ = w; height_ = h;
        }
    }
    parse_fgpos(t);
    // 对话框头像开关与淡入淡出时长（config_mw_face=1, face_fade=150）
    {
        std::string cv = grab("config_mw_face");
        if (!cv.empty()) config_mw_face_ = std::atoi(cv.c_str()) != 0;
        std::string fv = grab("face_fade");
        if (!fv.empty()) mw_face_fade_ms_ = std::max(0, std::atoi(fv.c_str()));
    }
    load_ui(t);
}

// list_windows.tbl 里的 fgpos 表给出脸部差分（以及基础立绘）的画面绝对坐标：
//   fgpos={ tat_noa={ a0001={x=886,y=48}, ..., tat_noa0000={x=686,y=-126}, }, ... }
// 这里用花括号平衡的手写扫描提取 head -> (face|base) -> {x,y}，避免依赖完整 Lua 表解析。
void ArtemisEngine::parse_fgpos(const std::string& tbl) {
    size_t p = tbl.find("fgpos=");
    if (p == std::string::npos) return;
    p = tbl.find('{', p);
    if (p == std::string::npos) return;
    int depth = 0;
    size_t end = p;
    for (; end < tbl.size(); ++end) {
        if (tbl[end] == '{') ++depth;
        else if (tbl[end] == '}' && --depth == 0) break;
    }
    if (end >= tbl.size()) return;
    std::string block = tbl.substr(p + 1, end - p - 1);
    size_t q = 0;
    while (q < block.size()) {
        size_t a = block.find_first_not_of(" \t\r\n,", q);
        if (a == std::string::npos) break;
        size_t eq = block.find('=', a);
        if (eq == std::string::npos) break;
        std::string head = trim_str(block.substr(a, eq - a));
        size_t ob = block.find('{', eq);
        if (ob == std::string::npos) break;
        int d = 1;
        size_t e = ob + 1;
        for (; e < block.size(); ++e) {
            if (block[e] == '{') ++d;
            else if (block[e] == '}' && --d == 0) break;
        }
        if (e >= block.size() || head.empty()) break;
        std::string inner = block.substr(ob + 1, e - ob - 1);
        size_t r = 0;
        while (r < inner.size()) {
            size_t s0 = inner.find_first_not_of(" \t\r\n,", r);
            if (s0 == std::string::npos) break;
            size_t s1 = inner.find('=', s0);
            if (s1 == std::string::npos) break;
            std::string key = trim_str(inner.substr(s0, s1 - s0));
            size_t bo = inner.find('{', s1);
            if (bo == std::string::npos) break;
            size_t be = inner.find('}', bo);
            if (be == std::string::npos) break;
            int x = 0, y = 0;
            if (!key.empty() &&
                std::sscanf(inner.substr(bo + 1, be - bo - 1).c_str(), "x=%d,y=%d", &x, &y) == 2)
                fgpos_[head][key] = {x, y};
            r = be + 1;
        }
        q = e + 1;
    }
}

// ============================================================================
// UI：list_windows.tbl 的 mw / font / ui_advNN 表 + pc/ui 资源
// ============================================================================
// 通用表解析：table={ key={ k=v, k2="v2", clip="x,y,w,h" }, ... }
bool ArtemisEngine::parse_tbl_table(const std::string& tbl, const std::string& table,
                                    std::map<std::string, std::map<std::string, std::string>>& out) {
    size_t p = tbl.find("\n" + table + "={");
    if (p != std::string::npos) p += 1;
    else if (tbl.compare(0, table.size() + 2, table + "={") == 0) p = 0;
    else return false;
    size_t ob = tbl.find('{', p);
    if (ob == std::string::npos) return false;
    int depth = 0;
    size_t end = ob;
    for (; end < tbl.size(); ++end) {
        if (tbl[end] == '{') ++depth;
        else if (tbl[end] == '}' && --depth == 0) break;
    }
    if (end >= tbl.size()) return false;
    std::string block = tbl.substr(ob + 1, end - ob - 1);
    size_t q = 0;
    while (q < block.size()) {
        size_t a = block.find_first_not_of(" \t\r\n,", q);
        if (a == std::string::npos) break;
        size_t eq = block.find('=', a);
        if (eq == std::string::npos) break;
        std::string key = trim_str(block.substr(a, eq - a));
        size_t ob2 = block.find_first_not_of(" \t", eq + 1);
        if (ob2 == std::string::npos) break;
        if (block[ob2] != '{') {  // 非表值（如 [1]="" 或数字），跳到行尾
            size_t nl = block.find('\n', ob2);
            if (nl == std::string::npos) break;
            q = nl + 1;
            continue;
        }
        int d = 1;
        size_t e = ob2 + 1;
        for (; e < block.size(); ++e) {
            if (block[e] == '{') ++d;
            else if (block[e] == '}' && --d == 0) break;
        }
        if (e >= block.size()) break;
        std::string inner = block.substr(ob2 + 1, e - ob2 - 1);
        std::map<std::string, std::string> kv;
        size_t r = 0;
        while (r < inner.size()) {
            size_t s0 = inner.find_first_not_of(" \t\r\n,", r);
            if (s0 == std::string::npos) break;
            size_t s1 = inner.find('=', s0);
            if (s1 == std::string::npos) break;
            std::string k = trim_str(inner.substr(s0, s1 - s0));
            size_t v0 = inner.find_first_not_of(" \t", s1 + 1);
            if (v0 == std::string::npos) break;
            std::string v;
            if (inner[v0] == '"') {
                size_t ve = inner.find('"', v0 + 1);
                if (ve == std::string::npos) break;
                v = inner.substr(v0 + 1, ve - v0 - 1);
                r = ve + 1;
            } else if (inner[v0] == '{') {
                int dd = 1;
                size_t ve = v0 + 1;
                for (; ve < inner.size(); ++ve) {
                    if (inner[ve] == '{') ++dd;
                    else if (inner[ve] == '}' && --dd == 0) break;
                }
                if (ve >= inner.size()) break;
                v = inner.substr(v0, ve - v0 + 1);
                r = ve + 1;
            } else {
                size_t ve = inner.find_first_of(",\r\n", v0);
                if (ve == std::string::npos) ve = inner.size();
                v = trim_str(inner.substr(v0, ve - v0));
                r = ve;
            }
            if (!k.empty()) kv[k] = v;
        }
        if (!key.empty()) out[key] = std::move(kv);
        q = e + 1;
    }
    return true;
}

void ArtemisEngine::load_ui(const std::string& tbl) {
    std::map<std::string, std::map<std::string, std::string>> mw, fnt, adv;
    if (!parse_tbl_table(tbl, "mw", mw)) return;
    parse_tbl_table(tbl, "font", fnt);
    parse_tbl_table(tbl, "ui_adv" + ui_variant_, adv);
    auto num = [](const std::string& s, int def) {
        return s.empty() ? def : std::atoi(s.c_str());
    };
    auto geti = [&](const std::map<std::string, std::string>& kv, const char* k, int def) {
        auto it = kv.find(k);
        return it == kv.end() ? def : num(it->second, def);
    };
    auto parse_clip = [&](const std::map<std::string, std::string>& kv, UiPart& p) {
        auto rect = [&](const char* key, int& rx, int& ry, int& rw, int& rh) {
            auto it = kv.find(key);
            if (it == kv.end()) return false;
            int a = 0, b = 0, c = 0, d = 0;
            if (std::sscanf(it->second.c_str(), "%d,%d,%d,%d", &a, &b, &c, &d) != 4) return false;
            if (c <= 0 || d <= 0) return false;
            rx = a; ry = b; rw = c; rh = d;
            return true;
        };
        if (rect("clip", p.cx, p.cy, p.cw, p.ch)) {
            p.has_clip = true;
        } else {
            p.cx = geti(kv, "cx", 0);
            p.cy = geti(kv, "cy", 0);
            p.cw = geti(kv, "cw", 0);
            p.ch = geti(kv, "ch", 0);
            if (p.cw > 0 && p.ch > 0) p.has_clip = true;
        }
        // 各状态裁剪（clip_a 悬停/高亮、clip_c 按下、clip_d 切换/禁用）；缺省时回退普通态
        if (rect("clip_a", p.state_a.x, p.state_a.y, p.state_a.w, p.state_a.h)) p.state_a.valid = true;
        if (rect("clip_c", p.state_c.x, p.state_c.y, p.state_c.w, p.state_c.h)) p.state_c.valid = true;
        if (rect("clip_d", p.state_d.x, p.state_d.y, p.state_d.w, p.state_d.h)) p.state_d.valid = true;
    };
    auto build = [&](const std::map<std::string, std::map<std::string, std::string>>& src,
                     std::map<std::string, UiPart>& dst) {
        for (const auto& e : src) {
            UiPart p;
            p.name = e.first;
            auto f = e.second.find("file");
            if (f != e.second.end()) p.file = f->second;
            auto i = e.second.find("id");
            if (i != e.second.end()) p.id = i->second;
            auto ex = e.second.find("exec");
            if (ex != e.second.end()) p.exec = ex->second;
            p.x = geti(e.second, "x", 0);
            p.y = geti(e.second, "y", 0);
            p.w = geti(e.second, "w", 0);
            p.h = geti(e.second, "h", 0);
            parse_clip(e.second, p);
            if (!p.file.empty()) dst[p.name] = p;
        }
    };
    build(mw, mw_parts_);
    build(adv, adv_parts_);
    {  // mw.face = { id="mw.1.fa", x=64, y=646 }：对话框头像位置（无 file，不进 mw_parts_）
        auto fc = mw.find("face");
        if (fc != mw.end()) {
            auto fxi = fc->second.find("x"), fyi = fc->second.find("y");
            if (fxi != fc->second.end()) mw_face_x_ = std::atoi(fxi->second.c_str());
            if (fyi != fc->second.end()) mw_face_y_ = std::atoi(fyi->second.c_str());
        }
    }
    // glyph（等待光标）是横向动画帧图集：tbl 只给 w/h，源裁剪取第一帧
    for (auto& kv : mw_parts_) {
        if (kv.first.compare(0, 5, "glyph") == 0 && !kv.second.has_clip && kv.second.w > 0 && kv.second.h > 0) {
            kv.second.cx = 0;
            kv.second.cy = 0;
            kv.second.cw = kv.second.w;
            kv.second.ch = kv.second.h;
            kv.second.has_clip = true;
        }
    }
    auto hex = [](const std::string& s, uint32_t def) {
        if (s.empty()) return def;
        std::string t = s;
        if (t.compare(0, 2, "0x") == 0 || t.compare(0, 2, "0X") == 0) t = t.substr(2);
        else if (t[0] == 'x' || t[0] == 'X') t = t.substr(1);
        return (uint32_t)std::strtoul(t.c_str(), nullptr, 16);
    };
    for (const auto& e : fnt) {
        UiFont f;
        f.left = geti(e.second, "left", 0);
        f.top = geti(e.second, "top", 0);
        f.size = geti(e.second, "size", 46);
        f.width = geti(e.second, "width", 1000);
        f.height = geti(e.second, "height", 500);
        auto al = e.second.find("align");
        if (al != e.second.end()) f.align = al->second;
        auto col = e.second.find("color");
        if (col != e.second.end()) f.color = hex(col->second, 0xffffff);
        auto st = e.second.find("style");
        if (st != e.second.end()) {
            f.outline_on = st->second.find("outline") != std::string::npos;
            f.shadow_on = st->second.find("shadow") != std::string::npos;
        }
        auto oc = e.second.find("outlinecolor");
        if (oc != e.second.end()) f.outline = hex(oc->second, 0x000000);
        auto sc = e.second.find("shadowcolor");
        if (sc != e.second.end()) f.shadow = hex(sc->second, 0x000000);
        f.spacemiddle = geti(e.second, "spacemiddle", 0);
        f.spacebottom = geti(e.second, "spacebottom", 0);
        fonts_[e.first] = f;
    }
    // 加载用到的 pc/ui 图片（file 形如 "mw/mw01"）
    auto need = [&](const std::string& file) {
        if (file.empty() || ui_images_.count(file)) return;
        Image img;
        if (try_image("pc/ui/" + file + ".png", img) || try_image("pc/ui/" + file, img))
            ui_images_[file] = std::move(img);
    };
    for (const auto& kv : mw_parts_) need(kv.second.file);
    for (const auto& kv : adv_parts_) need(kv.second.file);
    ui_loaded_ = !ui_images_.empty() && !mw_parts_.empty();
    if (ui_loaded_)
        log_line("ui loaded: mw_parts=" + std::to_string(mw_parts_.size()) + " adv_parts=" +
                 std::to_string(adv_parts_.size()) + " fonts=" + std::to_string(fonts_.size()) +
                 " images=" + std::to_string(ui_images_.size()));
}

const ArtemisEngine::UiPart* ArtemisEngine::ui_part(const std::map<std::string, UiPart>& parts,
                                                    const std::string& key) const {
    auto it = parts.find(key);
    return it == parts.end() ? nullptr : &it->second;
}

bool ArtemisEngine::draw_ui_part_clip(const UiPart& p, const ClipRect& clip) {
    auto it = ui_images_.find(p.file);
    if (it == ui_images_.end()) return false;
    const Image& img = it->second;
    if (img.width <= 0 || img.height <= 0) return false;
    double sx = (double)width_ / design_w_, sy = (double)height_ / design_h_;
    int dx = (int)(p.x * sx), dy = (int)(p.y * sy);
    if (!clip.valid || clip.w <= 0 || clip.h <= 0) {
        surf_.blit_bgra(img, dx, dy);
        return true;
    }
    int cw = std::min(clip.w, img.width - clip.x);
    int ch = std::min(clip.h, img.height - clip.y);
    if (cw <= 0 || ch <= 0) return false;
    int dw = p.w > 0 ? (int)(p.w * sx) : (int)(cw * sx);
    int dh = p.h > 0 ? (int)(p.h * sy) : (int)(ch * sy);
    if (dw == cw && dh == ch) {
        surf_.blit_bgra_rect(img, clip.x, clip.y, cw, ch, dx, dy);
        return true;
    }
    Image tmp;
    tmp.width = cw;
    tmp.height = ch;
    tmp.has_alpha = img.has_alpha;
    tmp.bgra.resize((size_t)cw * (size_t)ch * 4);
    for (int y = 0; y < ch; ++y)
        std::memcpy(&tmp.bgra[(size_t)y * cw * 4],
                    &img.bgra[((size_t)(clip.y + y) * img.width + clip.x) * 4], (size_t)cw * 4);
    surf_.blit_bgra_scaled(tmp, dx, dy, std::max(1, dw), std::max(1, dh));
    return true;
}

bool ArtemisEngine::draw_ui_part(const UiPart& p) {
    ClipRect clip;
    if (p.has_clip && p.cw > 0 && p.ch > 0) {
        clip.x = p.cx; clip.y = p.cy; clip.w = p.cw; clip.h = p.ch; clip.valid = true;
    }
    return draw_ui_part_clip(p, clip);
}

void ArtemisEngine::draw_outlined_text(const std::string& text, const UiFont& f, int max_lines) {
    if (!glyph_ || text.empty()) return;
    double sx = (double)width_ / design_w_, sy = (double)height_ / design_h_;
    SoftTextStyle st;
    st.size = std::max(10, (int)(f.size * sy));
    st.r = (uint8_t)((f.color >> 16) & 0xff);
    st.g = (uint8_t)((f.color >> 8) & 0xff);
    st.b = (uint8_t)(f.color & 0xff);
    st.a = 255;
    int lh = st.size + (int)((f.spacemiddle + f.spacebottom) * sy);
    // Artemis 的 spacemiddle/spacebottom 是按其字体度量给的紧凑行距；平台字形位图往往比 size 高，
    // 行高按"实际字形高度 + 15%"取，避免多行文字互相压叠。
    int gh = st.size;
    SoftGlyph probe;
    if (glyph_(0x4E00 /* 一 */, st.size, probe) && probe.height > 0) gh = probe.height;
    // 行高：平台字形位图常比 size 高（GDI 光栅含 ascent/descent），取 1.6×字号避免多行压叠；
    // 同时不小于"实际字形高度+15%"与 Artemis 的紧凑行距
    st.line_height = std::max((int)(st.size * 1.6), std::max(gh + (int)(st.size * 0.15), lh));
    if (new_style_) st.line_height = std::max(st.size + 2, (int)std::lround(st.size * 1.08));
    st.shadow = f.shadow_on;
    int x = (int)(f.left * sx), y = (int)(f.top * sy);
    int maxw = std::max(32, (int)(f.width * sx));
    std::vector<std::string> lines;
    size_t pos = 0;
    while (pos <= text.size()) {  // 保留脚本里的换行
        size_t nl = text.find('\n', pos);
        std::string seg = text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        if (seg.empty()) lines.push_back(seg);
        else {
            auto w = soft_wrap_text(seg, st.size, maxw);
            for (auto& l : w) lines.push_back(std::move(l));
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    int ly = y;
    int drawn = 0;
    for (const auto& line : lines) {
        if (max_lines > 0 && drawn >= max_lines) break;
        int lw = soft_text_width(line, st.size);
        int lx = x;
        if (f.align == "center") lx = x + std::max(0, (maxw - lw) / 2);
        if (f.outline_on && !line.empty()) {
            SoftTextStyle os = st;
            os.r = (uint8_t)((f.outline >> 16) & 0xff);
            os.g = (uint8_t)((f.outline >> 8) & 0xff);
            os.b = (uint8_t)(f.outline & 0xff);
            os.shadow = false;
            // 已由 soft_wrap_text 自行分行，这里传 max_width=0 禁止再次折行（否则会与下一行重叠）
            for (int oy = -2; oy <= 2; ++oy)
                for (int ox = -2; ox <= 2; ++ox)
                    if (ox || oy) soft_draw_text(surf_, glyph_, line, lx + ox, ly + oy, 0, os, 1);
        }
        soft_draw_text(surf_, glyph_, line, lx, ly, 0, st, 1);
        ly += st.line_height;
        ++drawn;
    }
}

// 选择支布局：每个选项占一条 mw.select 条带（h=132@1080p），自 sel.y(=360) 起竖直排列；
// 命中矩形与绘制共用同一套坐标。无 UI 资源时退回单行居中文字布局。
void ArtemisEngine::layout_select_options() {
    if (select_options_.empty()) return;
    const UiPart* sel = ui_part(mw_parts_, "select");
    UiFont f;
    auto it = fonts_.find("select");
    if (it != fonts_.end()) f = it->second;
    else { f.left = 0; f.top = 28; f.size = 50; f.width = 1920; f.align = "center"; f.outline_on = true; f.outline = 0x373F7B; }
    double sx = (double)width_ / design_w_, sy = (double)height_ / design_h_;
    (void)sx;
    if (new_style_ && sel) {
        // 新版：选项条带以 csv.mw.select 为模板：left=sel->x，竖直位置 = sel->y + (i - (n-1)/2)*sel->h
        int row_h = sel->h > 0 ? sel->h : 64;
        int n = (int)select_options_.size();
        int bar_w = sel->cw > 0 ? sel->cw : (sel->w > 0 ? sel->w : 800);
        for (int i = 0; i < n; ++i) {
            SelectOption& o = select_options_[(size_t)i];
            double off = i - (n - 1) / 2.0;
            o.x = (int)(sel->x * sx);
            o.w = (int)(bar_w * sx);
            o.h = std::max(8, (int)(row_h * sy));
            o.y = (int)((sel->y + off * row_h) * sy);
        }
        return;
    }
    int row_h = sel && sel->h > 0 ? sel->h : (f.size + 12);
    int base_y = sel ? sel->y : 360;
    for (size_t i = 0; i < select_options_.size(); ++i) {
        SelectOption& o = select_options_[i];
        o.x = 0;
        o.w = width_;
        o.h = std::max(8, (int)(row_h * sy));
        if (sel) {
            o.y = (int)((base_y + (int)(i * (size_t)row_h)) * sy);
        } else {
            int lf_top = base_y + (int)((f.top + (double)i * row_h) * sy);
            o.y = (int)(lf_top * sy);
        }
    }
}

int ArtemisEngine::select_hit(int x, int y) const {
    for (size_t i = 0; i < select_options_.size(); ++i) {
        const SelectOption& o = select_options_[i];
        if (o.w <= 0 || o.h <= 0) continue;
        if (x >= o.x && x < o.x + o.w && y >= o.y && y < o.y + o.h) return (int)i;
    }
    return -1;
}

void ArtemisEngine::choose_select(int index) {
    if (!select_active_ || select_options_.empty()) return;
    if (index < 0 || index >= (int)select_options_.size()) index = 0;
    SelectOption op = select_options_[(size_t)index];
    size_t gpc = select_group_pc_;
    select_active_ = false;
    select_options_.clear();
    select_highlight_ = 0;
    select_auto_frames_ = 0;
    waiting_ = false;
    wait_ms_ = 0;
    if (new_style_) {
        // 新版 select：选项 label 字段存目标脚本名（file="sab0010"），选中即切换到该脚本
        if (!op.label.empty()) {
            std::string target = "script/" + op.label + ".ast";
            std::string serr;
            if (load_script(target, &serr)) {
                ++stats_.scripts;
                pc_ = 0;
                text_index_ = 0;
                waiting_ = false;
                wait_ms_ = 0;
                msg_visible_ = true;
                log_line("select chosen: group@" + std::to_string(gpc) + " option[" + std::to_string(index) + "] '" +
                         op.text + "' -> script " + target + " cmds=" + std::to_string(cmds_.size()) +
                         " texts=" + std::to_string(texts_.size()) + " pc=0 frame " + std::to_string(frame_no_));
            } else {
                log_line("select chosen: missing script " + target + " (" + serr + ") frame " + std::to_string(frame_no_));
            }
        } else {
            log_line("select chosen: group@" + std::to_string(gpc) + " option[" + std::to_string(index) + "] '" +
                     op.text + "' -> continue after group frame " + std::to_string(frame_no_));
        }
        return;
    }
    auto it = labels_.find(op.label);
    if (it != labels_.end() && it->second.cmd >= 0 && (size_t)it->second.cmd < cmds_.size()) {
        const LabelTarget& t = it->second;
        pc_ = (size_t)t.cmd;
        if (t.text >= 0) text_index_ = (size_t)t.text;
        log_line("select chosen: group@" + std::to_string(gpc) + " option[" + std::to_string(index) + "] '" +
                 op.text + "' label=" + op.label + " -> block=" + std::to_string(t.block) + " label=" +
                 std::to_string(t.label) + " pc=" + std::to_string(t.cmd) + " text=" + std::to_string(t.text) +
                 " frame " + std::to_string(frame_no_));
    } else {
        log_line("select chosen: group@" + std::to_string(gpc) + " option[" + std::to_string(index) + "] '" +
                 op.text + "' label=" + op.label + " (missing) -> continue after group frame " +
                 std::to_string(frame_no_));
    }
}

bool ArtemisEngine::try_jump_label(const std::string& name) {
    auto it = labels_.find(name);
    if (it == labels_.end() || it->second.cmd < 0 || (size_t)it->second.cmd >= cmds_.size()) {
        log_line("label missing: " + name + " script=" + cur_script_ + " frame " + std::to_string(frame_no_));
        return false;
    }
    const LabelTarget& t = it->second;
    log_line("jump label " + name + " -> block=" + std::to_string(t.block) + " label=" + std::to_string(t.label) +
             " pc=" + std::to_string(t.cmd) + " text=" + std::to_string(t.text) + " frame " +
             std::to_string(frame_no_));
    pc_ = (size_t)t.cmd;
    if (t.text >= 0) text_index_ = (size_t)t.text;
    return true;
}

// excall cond="..."：支持 f./g. 变量与数字的 >= <= == != > < 比较，&& 连接（数据里只出现这些形式）
bool ArtemisEngine::eval_cond(const std::string& expr) const {
    auto num = [&](std::string s) -> double {
        size_t a = s.find_first_not_of(" \t");
        if (a == std::string::npos) return 0.0;
        size_t b = s.find_last_not_of(" \t");
        s = s.substr(a, b - a + 1);
        if (s.rfind("f.", 0) == 0 || s.rfind("g.", 0) == 0) {
            auto it = vars_.find(s);
            return it == vars_.end() ? 0.0 : it->second;
        }
        return std::atof(s.c_str());
    };
    size_t pos = 0;
    while (pos <= expr.size()) {
        size_t amp = expr.find("&&", pos);
        std::string term = expr.substr(pos, amp == std::string::npos ? std::string::npos : amp - pos);
        static const char* kOps[] = {">=", "<=", "==", "!=", ">", "<"};
        bool ok = true;
        size_t opos = std::string::npos;
        int oi = -1;
        for (int k = 0; k < 6; ++k) {
            size_t f = term.find(kOps[k]);
            if (f != std::string::npos && (opos == std::string::npos || f < opos)) { opos = f; oi = k; }
        }
        if (oi >= 0) {
            double l = num(term.substr(0, opos));
            double r = num(term.substr(opos + std::strlen(kOps[oi])));
            switch (oi) {
                case 0: ok = l >= r; break;
                case 1: ok = l <= r; break;
                case 2: ok = l == r; break;
                case 3: ok = l != r; break;
                case 4: ok = l > r; break;
                case 5: ok = l < r; break;
            }
        }
        if (!ok) return false;
        if (amp == std::string::npos) break;
        pos = amp + 2;
    }
    return true;
}

void ArtemisEngine::exec_eval(const std::string& exp) {
    size_t eq = exp.find('=');
    if (eq == std::string::npos) return;
    if (eq + 1 < exp.size() && exp[eq + 1] == '=') return;  // 不是赋值
    auto trim = [](std::string s) {
        size_t a = s.find_first_not_of(" \t");
        if (a == std::string::npos) return std::string();
        size_t b = s.find_last_not_of(" \t");
        return s.substr(a, b - a + 1);
    };
    std::string lhs = trim(exp.substr(0, eq));
    std::string rhs = trim(exp.substr(eq + 1));
    if (lhs.empty() || rhs.empty()) return;
    double val = 0.0;
    if (rhs.rfind("f.", 0) == 0 || rhs.rfind("g.", 0) == 0) {
        size_t op = rhs.find_first_of("+-", 2);
        if (op == std::string::npos) {
            auto it = vars_.find(rhs);
            val = it == vars_.end() ? 0.0 : it->second;
        } else {
            std::string base = trim(rhs.substr(0, op));
            double delta = std::atof(rhs.substr(op).c_str());
            auto it = vars_.find(base);
            val = (it == vars_.end() ? 0.0 : it->second) + delta;
        }
    } else {
        val = std::atof(rhs.c_str());
    }
    vars_[lhs] = val;
}

void ArtemisEngine::draw_select_ui() {
    if (select_options_.empty()) return;
    const UiPart* bg = ui_part(mw_parts_, "selectbg");
    if (bg) draw_ui_part(*bg);
    const UiPart* sel = ui_part(mw_parts_, "select");
    UiFont f;
    auto it = fonts_.find("select");
    if (it != fonts_.end()) f = it->second;
    else { f.left = 0; f.top = 28; f.size = 50; f.width = 1920; f.align = "center"; f.outline_on = true; f.outline = 0x373F7B; }
    if (new_style_ && sel) {
        // 新版（iMel）：select.png 为等高三条带图集（第 1 条普通态 / 第 2 条高亮 / 第 3 条禁用）；
        // 条带位置与命中矩形共用 layout_select_options()。表内 clip 高度与图集不符时按图高/3 修正。
        layout_select_options();
        int n = (int)select_options_.size();
        int row_h = sel->h > 0 ? sel->h : 64;
        int img_h = 0;
        auto iit = ui_images_.find(sel->file);
        if (iit != ui_images_.end()) img_h = iit->second.height;
        int strip_h = (img_h > 0 && img_h % 3 == 0) ? img_h / 3 : (sel->ch > 0 ? sel->ch : 64);
        int bar_w = sel->cw > 0 ? sel->cw : 800;
        for (int i = 0; i < n; ++i) {
            const SelectOption& o = select_options_[(size_t)i];
            double off = i - (n - 1) / 2.0;
            UiPart bar = *sel;
            bar.w = bar_w;
            bar.h = strip_h;
            bar.has_clip = false;
            bar.y = sel->y + (int)(off * row_h);
            ClipRect cr;
            cr.x = sel->cx; cr.y = (i == select_highlight_) ? strip_h : 0;
            cr.w = bar_w; cr.h = strip_h; cr.valid = true;
            draw_ui_part_clip(bar, cr);
            UiFont lf = f;
            lf.top = bar.y + f.top;
            if (i == select_highlight_) {
                // 高亮条带（黄绿/亮黄）上改用深色字 + 白描边
                lf.color = 0x373F7B;
                lf.outline = 0xffffff;
                lf.outline_on = true;
                lf.shadow_on = false;
            }
            draw_outlined_text(o.text, lf, 1);
        }
        return;
    }
    double sy = (double)height_ / 1080.0;
    int row_h = sel && sel->h > 0 ? sel->h : (f.size + 12);
    int base_y = sel ? sel->y : 360;
    layout_select_options();
    for (size_t i = 0; i < select_options_.size(); ++i) {
        UiFont lf = f;
        if (sel) {
            int bar_y = base_y + (int)(i * (size_t)row_h);
            UiPart bar = *sel;
            bar.y = bar_y;
            // 高亮项用 mw/select 图集第 2 条带（clip_a，粉色高亮）；其余普通态
            if ((int)i == select_highlight_ && sel->state_a.valid) draw_ui_part_clip(bar, sel->state_a);
            else draw_ui_part(bar);
            lf.top = bar_y + f.top;
        } else {
            lf.top = base_y + (int)((f.top + (double)i * row_h) * sy);
        }
        if ((int)i == select_highlight_) {  // 高亮项文字换深蓝 + 白描边（粉色底条上更清晰）
            lf.color = 0x373F7B;
            lf.outline = 0xffffff;
            lf.outline_on = true;
            lf.shadow_on = false;
        }
        draw_outlined_text(select_options_[i].text, lf, 1);
    }
}

// ============================================================================
// 过场效果 / 动态效果 / 触屏 / 过场动画
// ============================================================================
void ArtemisEngine::start_transition(int ms, const std::string& rule, double vague) {
    if (ms <= 0) {
        trans_active_ = false;
        return;
    }
    if (has_bg_) bg_prev_ = bg_scaled_;  // 旧背景快照，用于交叉淡化 / rule 遮罩
    trans_total_ms_ = ms;
    trans_ms_ = 0;
    trans_active_ = true;
    trans_vague_ = vague;
    rule_img_ = Image{};
    if (!rule.empty()) {
        Image img;
        if (try_image("image/rule/" + rule + ".png", img) || try_image("image/rule/" + rule, img))
            rule_img_ = std::move(img);
    }
}

void ArtemisEngine::start_sprite_anim(Sprite& sp, const std::string& act, int lv) {
    sp.act = act;
    sp.act_lv = lv > 0 ? lv : 3;
    sp.act_total = sp.act_frames = 36;  // 约 0.6 秒
}

void ArtemisEngine::advance_effects(int ms) {
    if (wait_ms_ > 0) {
        wait_ms_ -= ms;
        if (wait_ms_ <= 0) { wait_ms_ = 0; waiting_ = false; }
    }
    // 对话框头像淡入/淡出（face_fade=150ms）：新头像 alpha 0→255；无头像/msgoff 255→0 后清空
    if (mw_face_fade_dir_ != 0) {
        if (mw_face_fade_ms_ <= 0) {
            mw_face_alpha_ = mw_face_fade_dir_ > 0 ? 255 : 0;
            mw_face_fade_dir_ = 0;
            mw_face_fade_acc_ = 0;
            if (mw_face_alpha_ == 0) { mw_face_img_ = Image{}; mw_face_key_.clear(); }
        } else {
            mw_face_fade_acc_ += ms;
            double p = std::clamp((double)mw_face_fade_acc_ / (double)mw_face_fade_ms_, 0.0, 1.0);
            int target = mw_face_fade_dir_ > 0 ? 255 : 0;
            mw_face_alpha_ = (int)(mw_face_fade_from_ + (target - mw_face_fade_from_) * p + 0.5);
            if (mw_face_fade_acc_ >= mw_face_fade_ms_) {
                mw_face_alpha_ = target;
                mw_face_fade_dir_ = 0;
                mw_face_fade_acc_ = 0;
                if (target == 0) {
                    mw_face_img_ = Image{};
                    mw_face_key_.clear();
                    log_line("mwface: fade out done frame " + std::to_string(frame_no_));
                }
            }
        }
    }
    // 按钮按下态残留计时（松开后仍显示 press_show_frames_ 帧）
    if (!press_part_.empty() && !press_hold_) {
        if (press_show_frames_ > 0) --press_show_frames_;
        if (press_show_frames_ == 0) {
            log_line("ui press end: " + press_part_ + " frame " + std::to_string(frame_no_));
            press_part_.clear();
        }
    }
    if (trans_active_) {
        trans_ms_ += ms;
        if (trans_ms_ >= trans_total_ms_) {
            trans_active_ = false;
            trans_ms_ = trans_total_ms_;
        }
    }
    for (auto& kv : sprites_) {
        Sprite& sp = kv.second;
        if (sp.fade_total > 0) {
            sp.fade_from += ms;
            double p = sp.fade_total > 0 ? (double)sp.fade_from / sp.fade_total : 1.0;
            sp.alpha = (int)(std::clamp(p, 0.0, 1.0) * 255.0);
            if (sp.fade_from >= sp.fade_total) {
                sp.alpha = 255;
                sp.fade_total = 0;
            }
        }
        if (sp.act_frames > 0) --sp.act_frames;
    }
    glyph_ms_ += ms;
    if (glyph_ms_ >= glyph_frame_ms_) {  // glyph 循环：旧版 10 帧/250ms；新版 loop=16/12 帧 time=100ms
        glyph_ms_ -= glyph_frame_ms_;
        glyph_frame_ = (glyph_frame_ + 1) % std::max(1, glyph_frames_);
    }
    if (new_style_) update_bg_layers(ms);
    if (!ipt_frames_.empty() && ipt_index_ < ipt_frames_.size()) {  // .ipt 帧序列
        ipt_ms_ += ms;
        while (ipt_ms_ >= ipt_frame_ms_) {
            ipt_ms_ -= ipt_frame_ms_;
            if (ipt_index_ + 1 < ipt_frames_.size()) {
                ++ipt_index_;
            } else if (ipt_loop_ < 0 || ipt_loop_ > 0) {
                ipt_index_ = 0;
                if (ipt_loop_ > 0 && --ipt_loop_ == 0) { /* 有限循环结束：停在末帧 */ }
            } else {
                break;  // 播一次，停在末帧
            }
        }
    }
    if (anime_active_ && anime_dec_ && !anime_ended_) {  // 动画过场（.ogv）按 fps 推进
        anime_ms_ += ms;
        while (anime_ms_ >= anime_frame_ms_) {
            anime_ms_ -= anime_frame_ms_;
            if (!anime_dec_->decode_next()) {
                if (anime_loop_) {
                    anime_dec_->rewind();
                    if (anime_dec_->decode_next()) grab_anime_frame();
                    else { anime_ended_ = true; break; }
                } else {
                    anime_ended_ = true;
                    anime_ms_ = 0;
                    log_line("anime end: " + anime_name_ + " frame " + std::to_string(frame_no_));
                    break;
                }
            } else {
                grab_anime_frame();
            }
        }
    }
    if (movie_playing_) {
        const bool have_mp4 = movie_dec_ && movie_dec_->valid();
        const bool have_wmv = movie_wmv_ && movie_wmv_->valid();
        if (have_mp4 || have_wmv) {
            movie_ms_ += ms;
            while (movie_playing_ && movie_ms_ >= movie_frame_ms_) {
                movie_ms_ -= movie_frame_ms_;
                const bool more = have_mp4 ? movie_dec_->decode_next() : movie_wmv_->decode_next();
                if (!more) {
                    movie_playing_ = false;
                    log_line("movie end: " + movie_name_);
                } else {
                    grab_movie_frame();
                }
            }
        } else {
            movie_ms_ += ms;
            if (!movie_frames_.empty()) {
                if (movie_ms_ >= 33) {  // ~30fps
                    movie_ms_ -= 33;
                    if (movie_index_ + 1 < movie_frames_.size()) ++movie_index_;
                    else movie_playing_ = false;
                }
            } else if (movie_ms_ >= 3000) {
                movie_playing_ = false;  // 占位过场：3 秒后自动结束（可点击提前跳过）
            }
        }
        if (!movie_playing_) waiting_ = false;
    }
}

void ArtemisEngine::set_pointer(int x, int y) {
    pointer_x_ = x;
    pointer_y_ = y;
    if (new_style_ && ui_overlay_ != 0) {
        // 覆盖层悬停 + 滑块拖动
        if (overlay_drag_) {
            if (ui_overlay_ == 3) {
                auto pit = pages_.find("ui_config" + std::to_string(ui_page_));
                if (pit != pages_.end()) {
                    for (const auto& kv : pit->second) {
                        const UiPart& p = kv.second;
                        if (p.com != "xslider" || p.name != overlay_press_) continue;
                        int knob = std::max(1, std::atoi(p.p2.c_str()));
                        double sx = (double)width_ / design_w_;
                        int px = (int)(p.x * sx);
                        int tw = std::max(1, (int)((p.w - knob) * sx));
                        int v = (int)std::lround((double)(x - px) * 100.0 / tw);
                        v = std::clamp(v, 0, 100);
                        cfg_set(p.def, v);
                        log_line("config slider drag: " + p.def + "=" + std::to_string(v) + " frame " + std::to_string(frame_no_));
                    }
                }
            }
            return;
        }
        const UiPart* hp = overlay_hit(x, y);
        std::string hn = hp ? hp->name : std::string();
        if (hn != overlay_hover_) {
            if (!hn.empty()) log_line("overlay hover: " + hn + " frame " + std::to_string(frame_no_));
            overlay_hover_ = hn;
        }
        return;
    }
    if (new_style_ && title_active_) {
        const UiPart* hp = title_hit(x, y);
        std::string hn = hp ? hp->name : std::string();
        if (hn != title_hover_) {
            if (!title_hover_.empty()) log_line("title hover out: " + title_hover_ + " frame " + std::to_string(frame_no_));
            if (!hn.empty()) log_line("title hover: " + hn + " frame " + std::to_string(frame_no_));
            title_hover_ = hn;
        }
        return;
    }
    if (select_active_) {  // 鼠标移到选项上：高亮跟随
        int hit = select_hit(x, y);
        if (hit >= 0 && hit != select_highlight_) {
            select_highlight_ = hit;
            log_line("select highlight: option[" + std::to_string(hit) + "] '" +
                     select_options_[(size_t)hit].text + "' frame " + std::to_string(frame_no_));
        }
        return;
    }
    // 按钮悬停：指针进入/离开 adv 按钮时切换 hover 态（clip_a）并记录日志
    std::string hname;
    if (ui_loaded_ && msg_visible_ && !select_active_) {
        if (const UiPart* hp = hit_ui_part(x, y)) hname = hp->name;
    }
    if (hname != hover_part_) {
        if (!hover_part_.empty()) log_line("ui hover out: " + hover_part_ + " frame " + std::to_string(frame_no_));
        if (!hname.empty()) log_line("ui hover: " + hname + " frame " + std::to_string(frame_no_));
        hover_part_ = hname;
    }
}

bool ArtemisEngine::hit_ui_button(int x, int y, std::string* exec) const {
    const UiPart* p = hit_ui_part(x, y);
    if (!p) return false;
    if (exec) *exec = p->exec;
    return true;
}

const ArtemisEngine::UiPart* ArtemisEngine::hit_ui_part(int x, int y) const {
    if (!ui_loaded_) return nullptr;
    double sx = (double)width_ / design_w_, sy = (double)height_ / design_h_;
    for (const auto& kv : adv_parts_) {
        const UiPart& p = kv.second;
        if (p.exec.empty() || p.w <= 0 || p.h <= 0) continue;
        int px = (int)(p.x * sx), py = (int)(p.y * sy);
        int pw = (int)(p.w * sx), ph = (int)(p.h * sy);
        if (x >= px && x < px + pw && y >= py && y < py + ph) return &p;
    }
    return nullptr;
}

void ArtemisEngine::on_ui_exec(const std::string& exec) {
    log_line("ui exec: " + exec + " frame " + std::to_string(frame_no_));
    if (exec == "adv_auto") {
        auto_mode_ = !auto_mode_;
        auto_click_ = auto_mode_;
        log_line(std::string("auto mode: ") + (auto_mode_ ? "ON" : "OFF"));
    } else if (exec == "adv_skip") {
        skip_mode_ = !skip_mode_;
        log_line(std::string("skip mode: ") + (skip_mode_ ? "ON" : "OFF"));
    } else if (exec == "adv_msgoff") {
        msg_visible_ = !msg_visible_;
    } else if (new_style_ && exec == "adv_save") {
        open_overlay(2);
    } else if (new_style_ && exec == "adv_load") {
        open_overlay(1);
    } else if (new_style_ && exec == "adv_qsave") {
        Frame th;
        capture_thumb(th);
        bool ok = save_slot_write(0, &th);
        log_line(std::string("qsave: ") + (ok ? "ok" : "failed") + " frame " + std::to_string(frame_no_));
    } else if (new_style_ && exec == "adv_qload") {
        bool ok = save_slot_load(0);
        log_line(std::string("qload: ") + (ok ? "ok" : "no data / failed") + " frame " + std::to_string(frame_no_));
    } else if (new_style_ && exec == "adv_menu") {
        open_overlay(5);
    } else if (new_style_ && exec == "adv_config") {
        open_overlay(3);
    } else if (new_style_ && exec == "adv_backlog") {
        open_overlay(4);
    }
    // adv_selback/adv_selnext/adv_dock/adv_replay/adv_favo/adv_title：选择支历史/面板锁定/语音重播/收藏仅记录不阻塞
}

void ArtemisEngine::grab_movie_frame() {
    const uint8_t* b = nullptr;
    int w = 0, h = 0;
    if (movie_dec_ && movie_dec_->valid()) {
        b = movie_dec_->frame_bgra();
        w = movie_dec_->width();
        h = movie_dec_->height();
    } else if (movie_wmv_ && movie_wmv_->valid()) {
        b = movie_wmv_->frame_bgra();
        w = movie_wmv_->frame_w();
        h = movie_wmv_->frame_h();
        if (w <= 0) w = movie_wmv_->width();
        if (h <= 0) h = movie_wmv_->height();
    } else {
        return;
    }
    if (!b || w <= 0 || h <= 0) return;
    movie_img_.width = w;
    movie_img_.height = h;
    movie_img_.has_alpha = false;
    movie_img_.bgra.assign(b, b + (size_t)w * (size_t)h * 4);
}

void ArtemisEngine::grab_anime_frame() {
    if (!anime_dec_) return;
    const uint8_t* b = anime_dec_->frame_bgra();
    int w = anime_dec_->width(), h = anime_dec_->height();
    if (!b || w <= 0 || h <= 0) return;
    anime_img_.width = w;
    anime_img_.height = h;
    anime_img_.has_alpha = false;
    anime_img_.bgra.assign(b, b + (size_t)w * (size_t)h * 4);
}

bool ArtemisEngine::load_ipt(const std::string& stem) {
    // .ipt 帧序列：ipt = { mode="anime_full", base={x,y,w,h,ax,ay,time,max,loop}, {"line11"}, ... }
    std::vector<uint8_t> raw;
    if (!pfs_read(stem + ".ipt", raw)) return false;
    std::string text((const char*)raw.data(), raw.size());
    LuaVal top;
    std::string perr;
    if (!artemis_parse_lua(text, top, &perr) || top.type != LuaVal::Table) {
        log_line("ipt parse fail: " + stem + " (" + perr + ")");
        return false;
    }
    // 顶层是 `ipt = { ... }`：解析器已跳过赋值，top 本身就是表内容；兼容带 key 的写法
    const LuaVal* root = top.get("ipt");
    if (!root || root->type != LuaVal::Table) root = &top;
    if (root->type != LuaVal::Table) {
        log_line("ipt no root: " + stem);
        return false;
    }
    const LuaVal* bv = root->get("base");
    int ms = 100, loop = 0;
    if (bv && bv->type == LuaVal::Table) {
        const LuaVal* tv = bv->get("time");
        if (tv) ms = tv->integer();
        const LuaVal* lv = bv->get("loop");
        if (lv) loop = lv->integer();
    }
    std::vector<Image> frames;
    std::string dir = stem.substr(0, stem.find_last_of('/') + 1);
    for (const auto& item : root->arr) {
        if (item.type != LuaVal::Table || item.arr.empty()) continue;
        std::string name = item.arr[0].str();
        if (name.empty()) continue;
        Image img;
        if (!try_image(dir + name + ".png", img) && !try_image(dir + name, img)) continue;
        frames.push_back(std::move(img));
    }
    if (frames.empty()) return false;
    ipt_frames_ = std::move(frames);
    ipt_index_ = 0;
    ipt_ms_ = 0;
    ipt_frame_ms_ = std::max(16, ms);
    ipt_loop_ = loop;
    anime_active_ = false;  // .ipt 与 .ogv 互斥
    anime_ended_ = false;
    anime_name_ = stem.substr(dir.size());
    log_line("ipt: " + anime_name_ + " (" + std::to_string(ipt_frames_.size()) + " frames, " +
             std::to_string(ipt_frame_ms_) + "ms/frame, loop=" + std::to_string(ipt_loop_) + ", frame " +
             std::to_string(frame_no_) + ")");
    return true;
}

void ArtemisEngine::draw_movie() {
    surf_.clear(0, 0, 0, 255);
    if (movie_img_.width > 0 && movie_img_.height > 0 &&
        movie_img_.bgra.size() >= (size_t)movie_img_.width * movie_img_.height * 4) {
        surf_.blit_bgra_scaled(movie_img_, 0, 0, width_, height_);
        return;
    }
    if (!movie_frames_.empty() && movie_index_ < movie_frames_.size()) {
        surf_.blit_bgra_scaled(movie_frames_[movie_index_], 0, 0, width_, height_);
        return;
    }
    if (glyph_) {
        SoftTextStyle st;
        st.size = std::max(18, height_ / 30);
        st.r = st.g = st.b = 255;
        st.shadow = true;
        std::string t = "过场动画：" + movie_name_ + (movie_cancel_ ? "（点击跳过）" : "");
        soft_draw_text(surf_, glyph_, t, width_ / 10, height_ / 2 - st.size, width_ * 8 / 10, st, 1);
    }
}

bool ArtemisEngine::load_script(const std::string& name, std::string* err) {
    cmds_.clear(); texts_.clear(); cmd_text_idx_.clear(); labels_.clear();
    script_chain_.clear();
    text_index_ = 0;
    if (!append_script(name, err)) return false;
    stats_.commands = (int)cmds_.size();
    stats_.texts = (int)texts_.size();
    return true;
}

// .ast 结构（30 份实机 ast 验证）：
//   ast = { <page>..., label = { <名> = { block=N, label=M }, ... }, text = { <行>... } }
//   - page 是命令表数组（每个 page 内多条命令）；block 为 1-based 页号，label 为页内 1-based 命令序号
//   - text 数组与"消费 text 的命令"一一对应：每条 "text" 命令消耗一项；每组连续 "select" 命令
//     （末项为 { "select", name="script_XXXX" }，仅作组结束标记、非选项）也消耗一项（ja={} , select={...}）
//   - 因此每条命令记录执行前的 text[] 下标 cmd_text_idx_；label 跳转时同时恢复 pc_ 与 text_index_
bool ArtemisEngine::append_script(const std::string& name, std::string* err) {
    std::vector<uint8_t> raw;
    if (!pfs_read(name, raw, err)) return false;
    std::string text((const char*)raw.data(), raw.size());
    if (game_cfg_.text.has_encoding) {
        std::string dec, derr; TextEncoding used = TextEncoding::Unknown;
        if (game_config_decode_text(game_cfg_, raw.data(), raw.size(), dec, &used, &derr)) {
            text.swap(dec); stats_.encoding = text_encoding_name(used);
            log_line(std::string("[vgemu_config] ast decoded as ") + text_encoding_name(used) + ": " + name);
        } else {
            // 显式编码严格失败：不回退到 UTF-8 原文/其他编码，直接报错中止该脚本（及其所在启动链）。
            log_line("[vgemu_config] ast decode failed (" + derr + "): " + name);
            if (err) *err = "vgemu_config: ast decode failed (" + derr + "): " + name;
            return false;
        }
    }
    LuaVal top;
    std::string perr;
    if (!artemis_parse_lua(text, top, &perr)) {
        if (err) *err = name + ": " + perr;
        return false;
    }
    if (top.type != LuaVal::Table) { if (err) *err = name + ": ast is not a table"; return false; }
    const size_t base_cmd = cmds_.size();
    const int base_text = (int)texts_.size();
    // 命令流：top.arr 中每个 table 是一"页"（page/block），页内每个 table 是一条命令
    std::vector<size_t> page_start;  // 每页首条命令在 cmds_ 的绝对下标
    for (const auto& page : top.arr) {
        if (page.type != LuaVal::Table) continue;
        page_start.push_back(cmds_.size());
        for (const auto& c : page.arr) {
            if (c.type != LuaVal::Table || c.arr.empty() || c.arr[0].type != LuaVal::Str) continue;
            Cmd cmd;
            cmd.name = c.arr[0].s;
            cmd.params = c;
            cmds_.push_back(std::move(cmd));
        }
    }
    // 与 cmds_ 平行地计算每条命令执行前的 text[] 下标（select 组消耗一项）
    cmd_text_idx_.resize(cmds_.size(), base_text);
    {
        int tc = base_text;
        for (size_t k = base_cmd; k < cmds_.size(); ++k) {
            cmd_text_idx_[k] = tc;
            if (cmds_[k].name == "text") {
                ++tc;
            } else if (cmds_[k].name == "select") {
                bool first_of_group = (k == base_cmd) || cmds_[k - 1].name != "select";
                if (first_of_group) ++tc;  // 选择支组对应 text[] 里的 select 条目（ja={}，select={...}）
            }
        }
    }
    // 对话文本：top.kv["text"] 表，每项 ja（片段数组）+ name（说话人名）。
    // 两种形态：① 数组 text = { {ja=...}, ... }（汉化版/更新版）；
    //           ② 数字键表 text = { [1]={ja=...}, [2]={ja=...}, ... }（PC 原版 0001.ast 实测）。
    const LuaVal* tv = top.get("text");
    if (tv && tv->type == LuaVal::Table) {
        std::vector<const LuaVal*> items;
        if (!tv->arr.empty()) {
            for (const auto& x : tv->arr) items.push_back(&x);
        } else if (!tv->kv.empty()) {
            std::vector<std::pair<long, const LuaVal*>> keyed;
            for (const auto& e : tv->kv) {
                char* end = nullptr;
                long k = std::strtol(e.first.c_str(), &end, 10);
                if (end && *end == '\0' && k >= 0) keyed.push_back({k, &e.second});
            }
            std::sort(keyed.begin(), keyed.end(), [](const std::pair<long, const LuaVal*>& a, const std::pair<long, const LuaVal*>& b) { return a.first < b.first; });
            for (const auto& kvp : keyed) items.push_back(kvp.second);
        }
        for (const LuaVal* linep : items) {
            const LuaVal& line = *linep;
            if (line.type != LuaVal::Table) continue;
            TextLine tl;
            const LuaVal* ja = line.get("ja");
            if (ja) tl.text = flatten_text(*ja);
            // Artemis 把说话人挂在 ja 表的键值项里：ja = { { "..." }, name = { "name", text="..." } }
            const LuaVal* nm = ja && ja->type == LuaVal::Table ? ja->get("name") : nullptr;
            if (!nm) nm = line.get("name");
            if (nm && nm->type == LuaVal::Table) {
                const LuaVal* disp = nm->get("text");
                const LuaVal* jp = nm->get("name");
                if (disp) tl.name = disp->str();
                else if (jp) tl.name = jp->str();  // 原版只有 name（日文名）：直接作为显示名
                if (jp) tl.name_jp = jp->str();    // 日文原名：对应 fg 命令的 ch，用来查对话框头像
            }
            // 新版：txnc=true 的选择支提问文本；select={ ja={ "选项1", "选项2" } } 选择支选项文案
            const LuaVal* vov = line.get("vo");
            if (vov && vov->type == LuaVal::Table && !vov->arr.empty() && vov->arr[0].type == LuaVal::Table) {
                const LuaVal& vc = vov->arr[0];
                if (const LuaVal* vf = vc.get("file")) tl.vo_file = vf->str();
                if (const LuaVal* vch = vc.get("ch")) tl.vo_ch = vch->str();
            }
            const LuaVal* txv = line.get("txnc");
            if (txv && ((txv->type == LuaVal::Bool && txv->b) || (txv->type == LuaVal::Num && txv->num != 0))) tl.txnc = true;
            const LuaVal* selv = line.get("select");
            if (selv && selv->type == LuaVal::Table) {
                const LuaVal* sja = selv->get("ja");
                if (sja && sja->type == LuaVal::Table) {
                    for (const auto& sx : sja->arr) {
                        if (sx.type == LuaVal::Str) tl.sel_texts.push_back(sx.s);
                        else if (sx.type == LuaVal::Table) tl.sel_texts.push_back(flatten_text(sx));
                    }
                }
            }
            texts_.push_back(std::move(tl));
        }
    }
    // label 表：名字 -> (block 1-based 页号, label 1-based 页内命令序号)
    labels_.clear();
    const LuaVal* lv = top.get("label");
    if (lv && lv->type == LuaVal::Table) {
        for (const auto& e : lv->kv) {
            if (e.second.type != LuaVal::Table) continue;
            const LuaVal* bv = e.second.get("block");
            const LuaVal* iv = e.second.get("label");
            int block = bv ? bv->integer() : 0;
            int idx = iv ? iv->integer() : 0;
            if (block < 1 || (size_t)block > page_start.size() || idx < 1) {
                log_line("label bad: " + name + " " + e.first + " block=" + std::to_string(block) +
                         " label=" + std::to_string(idx));
                continue;
            }
            size_t ps = page_start[(size_t)block - 1];
            size_t pe = (size_t)block < page_start.size() ? page_start[(size_t)block] : cmds_.size();
            if (ps + (size_t)(idx - 1) >= pe) {
                log_line("label out of page: " + name + " " + e.first + " block=" + std::to_string(block) +
                         " label=" + std::to_string(idx) + " ncmds=" + std::to_string(pe - ps));
                continue;
            }
            LabelTarget t;
            t.cmd = (int)(ps + (size_t)(idx - 1));
            t.text = cmd_text_idx_[t.cmd];
            t.block = block;
            t.label = idx;
            labels_[e.first] = t;
        }
        if (!labels_.empty())
            log_line("labels loaded: " + name + " (" + std::to_string(labels_.size()) + ")");
    }
    stats_.commands = (int)cmds_.size();
    stats_.texts = (int)texts_.size();
    cur_script_ = name;
    stats_.script = name;
    script_chain_.push_back(name);
    return true;
}

bool ArtemisEngine::try_image(const std::string& rel, Image& out) {
    std::vector<uint8_t> b;
    if (!pfs_read(rel, b)) return false;
    std::string e;
    if (!decode_image_auto(b.data(), b.size(), out, &e) || out.width <= 0) {
        // 16-bit PNG（PC 原版 image/sd/sd_00x/*.png）共享解码器不支持，走本引擎内置回退
        out = Image{};
        if (!art_png16_decode(b.data(), b.size(), out) || out.width <= 0) return false;
    }
    return true;
}

std::string ArtemisEngine::image_path(const Cmd& c) const {
    const LuaVal* fv = c.params.get("file");
    const LuaVal* pv = c.params.get("path");
    if (!fv || fv->type != LuaVal::Str || fv->s.empty()) return {};
    std::string base = pv ? pv->str() : std::string(":bg/");
    if (!base.empty() && base.front() == ':') base.erase(base.begin());
    if (base.compare(0, 6, "image/") != 0 && base.compare(0, 6, "image\\") != 0) base = "image/" + base;
    if (!base.empty() && base.back() != '/' && base.back() != '\\') base.push_back('/');
    return base + fv->s;
}

bool ArtemisEngine::load_bg(const Cmd& c) {
    if (new_style_) return load_bg_new(c);
    std::string stem = image_path(c);
    if (stem.empty()) return false;
    // bg path=":ani/"：动画资源。可能是 Ogg Theora 视频（ct_00xx.ogv）或 .ipt 帧序列（line1/kira01）。
    // movie=1 表示视频；无 movie 但有 .ipt 时按帧序列播放。
    const LuaVal* mv = c.params.get("movie");
    bool anime_dir = stem.find("image/ani/") != std::string::npos ||
                     stem.find("image/anime/") != std::string::npos;
    if ((mv && mv->integer() != 0) || anime_dir) {
        // 脚本里 path=":ani/"，但归档实际目录是 image/anime/（见 pfs 列表）
        std::string ogv_stem = stem;
        size_t ap = ogv_stem.find("image/ani/");
        if (ap != std::string::npos) ogv_stem.replace(ap, 10, "image/anime/");
        if (mv && mv->integer() != 0) {
            std::vector<uint8_t> raw;
            if (pfs_read(ogv_stem + ".ogv", raw) || pfs_read(ogv_stem, raw) || pfs_read(stem + ".ogv", raw)) {
                std::unique_ptr<OgvVideoFile> dec(new OgvVideoFile());
                std::string verr;
                if (dec->open(raw, &verr) && dec->decode_next()) {
                    anime_dec_ = std::move(dec);
                    anime_ms_ = 0;
                    anime_ended_ = false;
                    anime_active_ = true;
                    ipt_frames_.clear();
                    ipt_index_ = 0;
                    const LuaVal* lv = c.params.get("loop");
                    anime_loop_ = lv && lv->integer() == 1;
                    const LuaVal* fv = c.params.get("file");
                    anime_name_ = fv ? fv->str() : std::string();
                    double fps = anime_dec_->fps();
                    anime_frame_ms_ = std::max(1, (int)(1000.0 / (fps > 1.0 ? fps : 30.0) + 0.5));
                    grab_anime_frame();
                    has_bg_ = true;
                    ++stats_.images_loaded;
                    log_line("anime: " + anime_name_ + ".ogv (" + std::to_string(raw.size()) +
                             " bytes, Ogg/Theora " + std::to_string(anime_dec_->width()) + "x" +
                             std::to_string(anime_dec_->height()) + " @" +
                             std::to_string((int)(fps + 0.5)) + "fps, " +
                             std::to_string(anime_dec_->frame_count()) + " frames, frame " +
                             std::to_string(frame_no_) + ")");
                    return true;
                }
            }
        }
        // 同一目录下还有 .ipt 帧序列（line1/kira01 等），按帧播放
        if (load_ipt(ogv_stem) || load_ipt(stem)) {
            has_bg_ = true;
            ++stats_.images_loaded;
            return true;
        }
    }
    // 静态背景会替换掉正在播的 .ipt 帧序列
    ipt_frames_.clear(); ipt_index_ = 0; ipt_ms_ = 0;
    anime_active_ = false; anime_ended_ = false; anime_dec_.reset(); anime_img_ = Image{};
    static const char* exts[] = {"", ".png", ".jpg", ".jpeg", ".webp"};
    for (const char* ext : exts) {
        Image img;
        if (!try_image(stem + ext, img)) continue;
        bg_img_ = std::move(img);
        // 一次性缩放到画面尺寸（渲染时直接整幅 blit，避免每帧缩放）
        SoftSurface tmp;
        tmp.reset(width_, height_);
        tmp.clear(0, 0, 0, 255);
        tmp.blit_bgra_scaled(bg_img_, 0, 0, width_, height_);
        bg_scaled_.width = width_; bg_scaled_.height = height_;
        bg_scaled_.bgra.assign(width_ * height_ * 4, 0);
        for (size_t i = 0; i + 3 < tmp.rgba.size(); i += 4) {
            bg_scaled_.bgra[i] = tmp.rgba[i + 2];
            bg_scaled_.bgra[i + 1] = tmp.rgba[i + 1];
            bg_scaled_.bgra[i + 2] = tmp.rgba[i];
            bg_scaled_.bgra[i + 3] = tmp.rgba[i + 3];
        }
        has_bg_ = true;
        ++stats_.images_loaded;
        return true;
    }
    ++stats_.images_failed;
    log_line("bg missing: " + stem);
    return false;
}

bool ArtemisEngine::load_fg(const Cmd& c) {
    if (new_style_) return load_fg_new(c);
    // mode 语义（按 .ast 实际数据归纳）：
    //   -2（无 ch/id）  = 清除全部立绘
    //   -1（带 ch/id）  = 删除该立绘（fade out）
    //    1（带 ch）     = 换 id 加载新立绘，需替换同角色的旧 id（否则两套立绘叠在一起）
    //    3（默认）      = 同 id 更新（换表情/差分/位置）
    const LuaVal* mv0 = c.params.get("mode");
    int mode = mv0 ? mv0->integer() : 3;
    const LuaVal* idv0 = c.params.get("id");
    const LuaVal* chv0 = c.params.get("ch");
    std::string ch0 = chv0 ? chv0->str() : std::string();
    // 对话框头像参数（image_fg.lua）：mode=1/3 记录 scr.face[ch]（当前角色的头像/表情），
    // mode=2/-1/-2 清除。头像只在该角色说话（text 的 name.name == ch）时出现在对话框左侧。
    auto remember_face = [&]() {
        const LuaVal* pv = c.params.get("path");
        const LuaVal* fv = c.params.get("file");
        const LuaVal* fav = c.params.get("face");
        const LuaVal* hv = c.params.get("head");
        MwFaceParam fp;
        fp.ch = ch0;
        fp.path = pv ? pv->str() : std::string(":fg/");
        fp.file = fv ? fv->str() : std::string();
        fp.face = fav ? fav->str() : std::string();
        fp.head = hv ? hv->str() : std::string();
        fp.mode = mode;
        if (!fp.file.empty()) mw_faces_[ch0] = fp;
    };
    if (mode == -2) {
        sprites_.clear();
        faces_.clear();
        mw_faces_.clear();
        fade_out_mw_face();  // 旧头像淡出到透明再清空
        return true;
    }
    if (mode == -1) {
        if (idv0) {
            sprites_.erase(idv0->integer());
            faces_.erase(idv0->integer());
        } else if (!ch0.empty()) {
            for (auto it = sprites_.begin(); it != sprites_.end();) {
                if (it->second.ch == ch0) { faces_.erase(it->first); it = sprites_.erase(it); }
                else ++it;
            }
        }
        if (!ch0.empty()) {
            mw_faces_.erase(ch0);
            if (mw_face_cur_ == ch0) fade_out_mw_face();
        }
        return true;
    }
    if (!ch0.empty()) {
        if (mode == 1 || mode == 3) remember_face();
        else mw_faces_.erase(ch0);  // mode=2 等：只显示立绘，不显示头像
    }
    if (mode == 1 && !ch0.empty()) {
        for (auto it = sprites_.begin(); it != sprites_.end();) {
            if (it->second.ch == ch0 && (!idv0 || it->first != idv0->integer())) {
                faces_.erase(it->first);
                it = sprites_.erase(it);
            } else {
                ++it;
            }
        }
    }
    std::string stem = image_path(c);
    if (stem.empty()) return false;
    static const char* exts[] = {"", ".png", ".jpg", ".jpeg", ".webp"};
    for (const char* ext : exts) {
        Image img;
        if (!try_image(stem + ext, img)) continue;
        Sprite sp;
        const LuaVal* idv = c.params.get("id");
        sp.id = idv ? idv->integer() : 0;
        sp.ch = ch0;
        sp.img = std::move(img);
        const LuaVal* xv = c.params.get("x");
        const LuaVal* mx = c.params.get("mx");
        const LuaVal* my = c.params.get("my");
        const LuaVal* hv = c.params.get("head");
        const LuaVal* fav = c.params.get("face");
        const LuaVal* fiv = c.params.get("file");
        std::string head = hv ? hv->str() : std::string();
        std::string face = fav ? fav->str() : std::string();
        std::string base = fiv ? fiv->str() : std::string();
        int mxv = mx ? mx->integer() : 0, myv = my ? my->integer() : 0;
        // fgpos[head][base] 是基础立绘的画面绝对坐标（例 tat_noa0000={x=686,y=-126}）
        auto hit = fgpos_.find(head);
        const std::pair<int, int>* bp = nullptr;
        if (hit != fgpos_.end()) {
            auto bi = hit->second.find(base);
            if (bi != hit->second.end()) bp = &bi->second;
        }
        if (bp) { sp.x = bp->first + mxv; sp.y = bp->second + myv; }
        else {
            sp.x = (xv ? xv->integer() : (width_ - sp.img.width) / 2) + mxv;
            sp.y = height_ - sp.img.height + myv;
            if (sp.y < 0) sp.y = 0;
        }
        // 脸部差分：同目录 <face>.png，按 fgpos[head][face] 的绝对坐标叠加
        if (!face.empty() && hit != fgpos_.end()) {
            auto fi = hit->second.find(face);
            if (fi != hit->second.end()) {
                size_t slash = stem.find_last_of("/\\");
                std::string fstem = (slash == std::string::npos ? std::string() : stem.substr(0, slash + 1)) + face;
                Image fimg;
                if (try_image(fstem + ".png", fimg) || try_image(fstem, fimg)) {
                    FaceOverlay fo;
                    fo.id = sp.id; fo.img = std::move(fimg);
                    fo.x = fi->second.first + mxv; fo.y = fi->second.second + myv;
                    faces_[sp.id] = std::move(fo);
                    ++stats_.faces;
                    ++stats_.images_loaded;
                }
            }
        }
        sprites_[sp.id] = std::move(sp);
        ++stats_.images_loaded;
        return true;
    }
    ++stats_.images_failed;
    log_line("fg missing: " + stem);
    return false;
}


// 合成对话框头像（image_fg.lua 的 mw_face / getMWFaceFile / setMWFaceFile）：
//   目录   = fg 的 path 把 ":fg" 换 ":fa" 并去掉尺寸段（:fg/at/no/ -> image/fa/at/）
//   主图   = <file>.png（如 tat_noa0000），表情差分 = <face>.png（如 a0001）
//   坐标   = fgpos[head_fa][file / face]（head_fa = file 中 "_no" 换 "_fa" 取前 7 字符，如 tat_faa）
//   合成   = 480x420 画布（主图+表情）乘 image/mask/facemask.png（圆角矩形灰度 mask）作 alpha
//   显示   = render() 里贴到 mw.face (64,646)，位于对话框底图之上、按钮/文字之下
bool ArtemisEngine::build_mw_face(const MwFaceParam& p) {
    std::string code;
    {
        size_t s = p.path.find('/');
        if (s != std::string::npos) {
            size_t e = p.path.find('/', s + 1);
            if (e != std::string::npos) code = p.path.substr(s + 1, e - s - 1);
        }
    }
    if (code.empty()) return false;
    const std::string dir = "image/fa/" + code + "/";
    auto load_fa = [&](const std::string& name, Image& out) -> bool {
        if (name.empty()) return false;
        return try_image(dir + name + ".png", out) || try_image(dir + name, out);
    };
    std::string file = p.file;
    for (size_t i = 0; i + 2 < file.size(); ++i) {  // _nc/_b1/_z2 等差分标记归一回 _no
        if (file[i] == '_' && (file[i + 1] == 'b' || file[i + 1] == 'n' || file[i + 1] == 'z') &&
            (file[i + 2] == 'c' || file[i + 2] == '1' || file[i + 2] == '2')) {
            file[i + 1] = 'n';
            file[i + 2] = 'o';
            break;
        }
    }
    Image main_img;
    if (!load_fa(file, main_img)) return false;
    std::string head_fa = file;
    {
        size_t q = head_fa.find("_no");
        if (q != std::string::npos) head_fa.replace(q, 3, "_fa");
        if (head_fa.size() > 7) head_fa.resize(7);
    }
    int fx = 0, fy = 0, ex = 0, ey = 0;
    bool has_face_pos = false;
    auto hi = fgpos_.find(head_fa);
    if (hi != fgpos_.end()) {
        auto mi = hi->second.find(file);
        if (mi != hi->second.end()) { fx = mi->second.first; fy = mi->second.second; }
        if (!p.face.empty()) {
            auto ei = hi->second.find(p.face);
            if (ei != hi->second.end()) { ex = ei->second.first; ey = ei->second.second; has_face_pos = true; }
        }
    }
    if (mw_face_mask_.width <= 0) try_image("image/mask/facemask.png", mw_face_mask_);
    const Image& mask = mw_face_mask_;
    if (mask.width <= 0 || mask.height <= 0) return false;
    const int W = mask.width, H = mask.height;
    Image out;
    out.width = W; out.height = H; out.has_alpha = true;
    out.bgra.assign((size_t)W * H * 4, 0);
    // 逐层 alpha-over 合成（主图与表情差分各自 PNG 的透明通道要保留），
    // 最后再乘以 facemask 的灰度作为整体蒙版，避免把透明区写成不透明黑。
    auto blit = [&](const Image& src, int ox, int oy) {
        if (src.width <= 0 || src.height <= 0) return;
        for (int y = 0; y < src.height; ++y) {
            int dy = y + oy;
            if (dy < 0 || dy >= H) continue;
            for (int x = 0; x < src.width; ++x) {
                int dx = x + ox;
                if (dx < 0 || dx >= W) continue;
                const uint8_t* s = &src.bgra[((size_t)y * src.width + x) * 4];
                const int sa = src.has_alpha ? (int)s[3] : 255;
                if (sa == 0) continue;
                uint8_t* d = &out.bgra[((size_t)dy * W + dx) * 4];
                const int da = (int)d[3];
                if (da == 0) {
                    d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = (uint8_t)sa;
                } else if (sa >= 255) {
                    d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = 255;
                } else {
                    const int inv = 255 - sa;
                    const int oa = sa + (da * inv + 127) / 255;
                    if (oa <= 0) continue;
                    for (int c = 0; c < 3; ++c)
                        d[c] = (uint8_t)((s[c] * sa + d[c] * da * inv / 255 + oa / 2) / oa);
                    d[3] = (uint8_t)oa;
                }
            }
        }
    };
    blit(main_img, fx, fy);
    if (!p.face.empty() && has_face_pos) {
        Image face_img;
        if (load_fa(p.face, face_img)) blit(face_img, ex, ey);
    }
    for (int i = 0; i < W * H; ++i) {  // 灰度 mask 乘到 alpha 上（圆角外/边缘渐隐）
        const int m = mask.bgra[(size_t)i * 4];
        const int a = (int)out.bgra[(size_t)i * 4 + 3];
        out.bgra[(size_t)i * 4 + 3] = (uint8_t)((a * m + 127) / 255);
    }
    mw_face_img_ = std::move(out);
    return true;
}

// 开始头像淡出：保留旧头像图与 key，alpha 从当前值线性降到 0（约 face_fade=150ms），
// 到 0 时由 advance_effects 清空；期间 render 继续按 alpha 绘制旧头像。
void ArtemisEngine::fade_out_mw_face() {
    if (mw_face_img_.width <= 0 || mw_face_img_.bgra.empty() || mw_face_fade_ms_ <= 0 || mw_face_alpha_ <= 0) {
        mw_face_img_ = Image{};
        mw_face_key_.clear();
        mw_face_cur_.clear();
        mw_face_alpha_ = 0;
        mw_face_fade_dir_ = 0;
        mw_face_fade_acc_ = 0;
        return;
    }
    if (mw_face_fade_dir_ != -1) {
        mw_face_fade_from_ = mw_face_alpha_;
        mw_face_fade_dir_ = -1;
        mw_face_fade_acc_ = 0;
        log_line("mwface: fade out start alpha=" + std::to_string(mw_face_alpha_) + " frame " + std::to_string(frame_no_));
    }
    mw_face_cur_.clear();
}

void ArtemisEngine::draw_mw_face() {
    if (mw_face_img_.width <= 0 || mw_face_img_.height <= 0 || mw_face_alpha_ <= 0) return;
    double sx = (double)width_ / 1920.0, sy = (double)height_ / 1080.0;
    int dw = (int)(mw_face_img_.width * sx + 0.5), dh = (int)(mw_face_img_.height * sy + 0.5);
    surf_.blit_bgra_scaled(mw_face_img_, (int)(mw_face_x_ * sx), (int)(mw_face_y_ * sy),
                           std::max(1, dw), std::max(1, dh), (uint8_t)std::clamp(mw_face_alpha_, 0, 255));
}

bool ArtemisEngine::start(const GameSource& src, std::string* err) {
    src_ = src;
    reset_state();
    // R7-09: per-game 外置配置（json > env > auto）。非法配置报诊断并停止原生启动。
    if (!load_vgemu_config(src.root, game_cfg_)) { err_ = "vgemu_config: " + game_cfg_.error; if (err) *err = err_; return false; }
    for (const auto& n : game_cfg_.notes) log_line("[vgemu_config] " + n);
    if (game_cfg_.text.has_font_file) {
        std::string fp, fe;
        if (game_config_resolve_font(game_cfg_, src.root, fp, &fe)) log_line("[vgemu_config] font_file=" + fp + " (由平台字形光栅/宿主消费，字体表 list_*.tbl 仍优先)");
        else log_line("[vgemu_config] font ignored: " + fe);
    }
    std::string pfs_path = src.root;
    if (!pfs_path.empty() && pfs_path.back() != '/' && pfs_path.back() != '\\') pfs_path.push_back('/');
    pfs_path += "root.pfs";
    std::string perr;
    if (!pfs_.open(pfs_path, &perr)) {
        err_ = "artemis: " + perr;
        if (err) *err = err_;
        return false;
    }
    // 多卷：PC 版 root.pfs 只有 885 条基础条目，图像/语音/更新脚本在 root.pfs.000..004 / .010 / .011。
    // 列出根目录下 root.pfs.NNN 卷，按名称倒序（后缀大 = 较新的更新卷优先）打开。
    extra_vols_.clear();
    {
        std::string dir = src.root;
        while (dir.size() > 1 && (dir.back() == '/' || dir.back() == '\\')) dir.pop_back();
        std::vector<DirEntry> ents;
        if (list_dir_utf8(dir, ents)) {
            std::vector<std::string> names;
            for (const auto& e : ents) {
                if (e.is_dir) continue;
                std::string ln = e.name;
                for (auto& c : ln) c = (char)std::tolower((unsigned char)c);
                if (ln.rfind("root.pfs.", 0) == 0 && ln.size() > 9) names.push_back(e.name);
            }
            std::sort(names.begin(), names.end(), [](const std::string& a, const std::string& b) { return a > b; });
            for (const auto& n : names) {
                auto v = std::make_unique<PfsArchive>();
                std::string verr;
                if (v->open(dir + "/" + n, &verr)) {
                    log_line("pfs volume: " + n + " entries=" + std::to_string(v->count()));
                    extra_vols_.push_back(std::move(v));
                } else {
                    log_line("pfs volume open fail: " + n + " (" + verr + ")");
                }
            }
        }
    }
    load_config();
    stats_.width = width_; stats_.height = height_;
    stats_.title = title_;
    stats_.encoding = "utf-8";
    surf_.reset(width_, height_);

    // 启动脚本：新版先 brandlogo.ast（init.brand_script）→ 品牌 LOGO → 标题界面 → gamestart.ast → excall saXXXX；
    // 旧版优先 0001.ast（first.iet 指定的启动流程最终进入 script/）
    std::vector<std::string> cands = new_style_
        ? std::vector<std::string>{"script/brandlogo.ast", "script/gamestart.ast"}
        : std::vector<std::string>{"script/0001.ast", "script/0001.ast"};
    bool loaded = false;
    for (const auto& c : cands) {
        if (load_script(c, &perr)) { loaded = true; break; }
    }
    if (!loaded) {
        // 回退：索引里第一个 script/*.ast
        for (const auto& e : pfs_.entries()) {
            if (e.norm.rfind("script/", 0) == 0 && e.norm.size() > 7 && e.norm.find(".ast") != std::string::npos) {
                if (load_script(e.name, &perr)) { loaded = true; break; }
            }
        }
    }
    if (!loaded) {
        err_ = "artemis: cannot load script/*.ast (" + perr + ")";
        if (err) *err = err_;
        return false;
    }
    stats_.script = cur_script_;
    running_ = true;
    const size_t total_entries = pfs_total_entries();
    log_line("start artemis " + std::to_string(width_) + "x" + std::to_string(height_) +
             " title=" + title_ + " script=" + cur_script_ + " pfs=" + (pfs_.is_pf8() ? "pf8" : "pf6") +
             " entries=" + std::to_string(total_entries) + " volumes=" + std::to_string(1 + extra_vols_.size()) +
             " key=" + pfs_.key_hex());
    status_ = "Artemis (PFS): " + std::to_string(total_entries) + " files, " + cur_script_ +
              ", " + std::to_string(cmds_.size()) + " cmds, " + std::to_string(texts_.size()) + " texts" +
              (pfs_.is_pf8() ? ", PF8 decrypted" : "") +
              (extra_vols_.empty() ? "" : ", +" + std::to_string(extra_vols_.size()) + " volumes");
    return true;
}

void ArtemisEngine::input(int action, bool down) {
    if (new_style_) {
        if (action == 8) {  // 按住 Ctrl 快进（advkey ctrl 17/117/122/123/140/261）
            if (ctrl_held_ != down) log_line(std::string("ctrl skip ") + (down ? "down" : "up") + " frame " + std::to_string(frame_no_));
            ctrl_held_ = down;
            return;
        }
        if (ui_overlay_ != 0) {
            if (down) handle_overlay_input(action, down);
            else if (action == 0) { overlay_drag_ = false; overlay_press_.clear(); }
            return;
        }
        if (title_active_) {
            if (down && action == 0) {
                const UiPart* hp = title_hit(pointer_x_, pointer_y_);
                if (hp) {
                    title_press_ = hp->name;
                    log_line("title press: " + hp->name + " exec=" + hp->exec + " p1=" + hp->p1 + " p2=" + hp->p2 +
                             " frame " + std::to_string(frame_no_));
                    const std::string& nm = hp->name;
                    if (nm == "bt_start") start_game_from_title();
                    else if (nm == "bt_load") open_overlay(1);
                    else if (nm == "bt_config") open_overlay(3);
                    else if (nm == "bt_extra") { title_extra_ = true; title_hover_.clear(); log_line("title: extra page (GALLERY) frame " + std::to_string(frame_no_)); }
                    else if (nm == "bt_exit") {
                        if (title_extra_) { title_extra_ = false; title_hover_.clear(); log_line("title: extra back to main page frame " + std::to_string(frame_no_)); }
                        else { yesno_msg_ = "要结束游戏吗？"; yesno_action_ = 1; ui_overlay_ = 6; log_line("title: exit confirm frame " + std::to_string(frame_no_)); }
                    } else if (nm == "extra01") { open_overlay(7, 1); }
                    else if (nm == "extra02") { open_overlay(7, 2); }
                    else if (nm == "extra03") { open_overlay(7, 3); }
                    else if (nm == "extra04") { title_extra_ = false; title_hover_.clear(); log_line("title: extra back to main page frame " + std::to_string(frame_no_)); }
                }
            }
            return;
        }
        if (!down) {
            if (action == 0 && press_hold_) {
                press_hold_ = false;
                log_line("ui release: " + press_part_ + " frame " + std::to_string(frame_no_));
            }
            return;
        }
        if (movie_playing_) {
            if (movie_cancel_) {
                movie_playing_ = false;
                waiting_ = false;
                log_line("movie skipped by input");
            }
            return;
        }
        if (select_active_) {
            int n = (int)select_options_.size();
            if (action == 2 && n > 0) {
                select_highlight_ = (select_highlight_ - 1 + n) % n;
                log_line("select key up: highlight=" + std::to_string(select_highlight_) + " frame " + std::to_string(frame_no_));
                return;
            }
            if (action == 3 && n > 0) {
                select_highlight_ = (select_highlight_ + 1) % n;
                log_line("select key down: highlight=" + std::to_string(select_highlight_) + " frame " + std::to_string(frame_no_));
                return;
            }
            if (action == 0) {
                int hit = select_hit(pointer_x_, pointer_y_);
                int idx = hit >= 0 ? hit : select_highlight_;
                log_line("select click: pointer=(" + std::to_string(pointer_x_) + "," + std::to_string(pointer_y_) +
                         ") hit=" + std::to_string(hit) + " choose=" + std::to_string(idx) + " frame " +
                         std::to_string(frame_no_));
                choose_select(idx);
                return;
            }
            return;
        }
        // advkey：ESC/右键=MWOFF（隐藏消息窗；再按=打开菜单）；UP/滚轮上=BACKLOG；DW/滚轮下=CLICK 推进
        if (action == 1) {
            if (msg_visible_) {
                msg_visible_ = false;
                log_line("mw off (ESC/right-click) frame " + std::to_string(frame_no_));
            } else {
                open_overlay(5);
            }
            return;
        }
        if (action == 2) { open_overlay(4); return; }
        if (action == 3) {
            if (waiting_) { waiting_ = false; wait_ms_ = 0; }
            return;
        }
        if (action == 0 && !msg_visible_ && waiting_) {
            msg_visible_ = true;
            waiting_ = false;
            wait_ms_ = 0;
            return;
        }
        if (action == 0 && ui_loaded_ && msg_visible_) {
            if (const UiPart* hp = hit_ui_part(pointer_x_, pointer_y_)) {
                press_part_ = hp->name;
                press_hold_ = true;
                press_show_frames_ = 6;
                log_line("ui press: " + hp->name + " exec=" + hp->exec + " p1=" + hp->p1 + " frame " + std::to_string(frame_no_));
                on_ui_exec(hp->exec);
                return;
            }
        }
        if (waiting_) {
            if (wait_ms_ == 0 || wait_skippable_) { waiting_ = false; wait_ms_ = 0; }
        }
        return;
    }
    if (!down) {
        if (action == 0 && press_hold_) {
            press_hold_ = false;
            log_line("ui release: " + press_part_ + " frame " + std::to_string(frame_no_));
        }
        return;
    }
    if (movie_playing_) {
        if (movie_cancel_) {
            movie_playing_ = false;
            waiting_ = false;
            log_line("movie skipped by input");
        }
        return;
    }
    // 选择支进行中：action 0=确认/点击、2=上/滚轮上、3=下/滚轮下（player_win32 的键位映射）
    if (select_active_) {
        int n = (int)select_options_.size();
        if (action == 2 && n > 0) {
            select_highlight_ = (select_highlight_ - 1 + n) % n;
            log_line("select key up: highlight=" + std::to_string(select_highlight_) + " frame " + std::to_string(frame_no_));
            return;
        }
        if (action == 3 && n > 0) {
            select_highlight_ = (select_highlight_ + 1) % n;
            log_line("select key down: highlight=" + std::to_string(select_highlight_) + " frame " + std::to_string(frame_no_));
            return;
        }
        if (action == 0) {
            int hit = select_hit(pointer_x_, pointer_y_);
            int idx = hit >= 0 ? hit : select_highlight_;  // 点中选项选它；空白/确认键选当前高亮项
            log_line("select click: pointer=(" + std::to_string(pointer_x_) + "," + std::to_string(pointer_y_) +
                     ") hit=" + std::to_string(hit) + " choose=" + std::to_string(idx) + " frame " +
                     std::to_string(frame_no_));
            choose_select(idx);
            return;
        }
        return;  // 右键/其它键在选择支期间忽略
    }
    if (action == 0 && ui_loaded_ && msg_visible_) {
        if (const UiPart* hp = hit_ui_part(pointer_x_, pointer_y_)) {
            press_part_ = hp->name;  // 按下态：先显示 clip_c，松开后保留几帧便于观察
            press_hold_ = true;
            press_show_frames_ = 6;
            log_line("ui press: " + hp->name + " exec=" + hp->exec + " frame " + std::to_string(frame_no_));
            on_ui_exec(hp->exec);
            return;
        }
    }
    if (waiting_) {
        if (wait_ms_ == 0 || wait_skippable_) { waiting_ = false; wait_ms_ = 0; }
    }
}

bool ArtemisEngine::step(Frame& frame, AudioChunk& audio) {
    if (!running_ || finished_) { err_ = "artemis: not running"; return false; }
    ++frame_no_;
    advance_effects(16);
    if (new_style_ && title_active_) {
        if ((auto_click_ || skip_mode_) && ui_overlay_ == 0 && !title_extra_) {
            if (++title_auto_frames_ >= 12) {
                log_line("title: auto-start frame " + std::to_string(frame_no_));
                start_game_from_title();
            }
        }
        if (title_active_) {
            if (ui_overlay_ != 0) render(frame);
            else render_title_new(frame);
            pump_audio(audio);
            return true;
        }
        if (ui_overlay_ != 0) {
            render(frame);
            pump_audio(audio);
            return true;
        }
    }
    if (new_style_ && ui_overlay_ != 0) {
        // 覆盖层（存读档/设置/履历/菜单/是/否/Extra 鉴赏）打开期间暂停脚本推进
        render(frame);
        pump_audio(audio);
        return true;
    }
    if (movie_playing_) {
        if (auto_click_) {  // 测试/自动模式下直接跳过过场动画
            movie_playing_ = false;
            waiting_ = false;
            log_line("movie auto-skipped: " + movie_name_);
        } else {
            // 过场动画播放中：不推进脚本（点击可跳过）
            render(frame);
            return true;
        }
    }
    if (select_active_) {
        // --auto / SKIP：呈现选择支后等 12 帧再选默认第 1 项（便于自动测试/观察界面）
        if (auto_click_ || skip_mode_ || ctrl_held_) {
            if (++select_auto_frames_ >= 12) choose_select(0);
        }
    } else if ((auto_click_ || skip_mode_ || ctrl_held_) && waiting_ && (wait_ms_ == 0 || wait_skippable_)) {
        waiting_ = false;
        wait_ms_ = 0;
    }
    int budget = 256;
    while (!waiting_ && pc_ < cmds_.size() && budget-- > 0) {
        const Cmd& c = cmds_[pc_++];
        if (c.name == "text") {
            if (text_index_ < texts_.size()) {
                cur_text_ = texts_[text_index_].text;
                cur_name_ = texts_[text_index_].name;
                if (cur_name_.empty() && !pending_name_.empty()) cur_name_ = pending_name_;
                // 对话框头像（faceview）：按本句说话人查 scr.face[ch]（fg mode=1/3 记录的），无则隐藏
                mw_face_cur_.clear();
                if (new_style_ && !cur_text_.empty()) {
                    // 履历（backlog）：记录每句显示的对白（说话人+文本）
                    history_.push_back({cur_name_, cur_text_});
                    if (history_.size() > 400) history_.erase(history_.begin());
                    hist_scroll_ = history_.size() > 3 ? (int)history_.size() - 3 : 0;
                }
                const std::string& jp = texts_[text_index_].name_jp;
                auto fit = jp.empty() ? mw_faces_.end() : mw_faces_.find(jp);
                if (fit == mw_faces_.end() && !cur_name_.empty()) fit = mw_faces_.find(cur_name_);
                bool want_face = config_mw_face_ && fit != mw_faces_.end() &&
                                 (fit->second.mode == 1 || fit->second.mode == 3);
                if (want_face) {
                    std::string k = fit->first + "|" + fit->second.file + "|" + fit->second.face;
                    if (k != mw_face_key_ || mw_face_img_.width <= 0) {
                        // 新头像：合成后从 alpha 0 淡入（face_fade=150ms）
                        mw_face_img_ = Image{};
                        mw_face_key_.clear();
                        if (build_mw_face(fit->second)) {
                            mw_face_key_ = k;
                            mw_face_cur_ = fit->first;
                            if (mw_face_fade_ms_ > 0) {
                                mw_face_alpha_ = 0;
                                mw_face_fade_from_ = 0;
                                mw_face_fade_dir_ = 1;
                                mw_face_fade_acc_ = 0;
                            } else {
                                mw_face_alpha_ = 255;
                                mw_face_fade_dir_ = 0;
                            }
                            log_line("mwface: " + fit->first + " " + fit->second.file +
                                     (fit->second.face.empty() ? "" : " +" + fit->second.face) +
                                     (mw_face_fade_ms_ > 0 ? " fade-in" : "") +
                                     " frame " + std::to_string(frame_no_));
                        }
                    } else if (mw_face_fade_dir_ < 0 || (mw_face_fade_dir_ == 0 && mw_face_alpha_ < 255)) {
                        // 同一头像再次说话：若正在淡出则转为淡入到 255
                        mw_face_fade_from_ = mw_face_alpha_;
                        mw_face_fade_dir_ = 1;
                        mw_face_fade_acc_ = 0;
                    }
                    if (mw_face_img_.width > 0) ++stats_.mw_faces;
                } else if (mw_face_img_.width > 0 || !mw_face_img_.bgra.empty()) {
                    // 本句无头像：淡出旧头像（期间继续绘制），到透明后再清空
                    fade_out_mw_face();
                }
                if (new_style_ && !texts_[text_index_].vo_file.empty())
                    play_voice_file(texts_[text_index_].vo_file, false, texts_[text_index_].vo_ch, false);
            }
            ++text_index_;
            msg_visible_ = true;
            select_options_.clear();  // 进入下一句正文时收起选择支界面
            select_active_ = false;
            waiting_ = true;
        } else if (c.name == "name") {
            // { "name", name="篤志", text="笃志" }：中文显示名，供随后无名字的 text 使用
            const LuaVal* v = c.params.get("text");
            if (!v) v = c.params.get("name");
            if (v) pending_name_ = v->str();
        } else if (c.name == "msgoff") {
            msg_visible_ = false;
            cur_text_.clear();
            fade_out_mw_face();  // 头像淡出（期间继续绘制旧头像），到透明后再清空
        } else if (c.name == "bg") {
            // bg time=ms / rule="215" / vague=40：交叉淡化或 rule 遮罩转场（先存旧背景快照再加载新背景）
            const LuaVal* tv = c.params.get("time");
            const LuaVal* rv = c.params.get("rule");
            const LuaVal* vv = c.params.get("vague");
            int ms = tv ? tv->integer() : 0;
            if (ms > 0)
                start_transition(ms, rv ? rv->str() : std::string(), vv ? vv->integer() / 100.0 : 0.0);
            load_bg(c);
        } else if (c.name == "fg") {
            const LuaVal* tv = c.params.get("time");
            int ms = tv ? tv->integer() : 0;
            load_fg(c);
            if (ms > 0) {  // 立绘淡入
                const LuaVal* idv = c.params.get("id");
                auto it = sprites_.find(idv ? idv->integer() : 0);
                if (it != sprites_.end()) {
                    it->second.fade_total = ms;
                    it->second.fade_from = 0;
                    it->second.alpha = 0;
                }
            }
        } else if (c.name == "fgact") {
            // 立绘动作：act="うなづく/おじぎ/びっくり/いいえ"、lv=强度 → 补间动画
            const LuaVal* idv = c.params.get("id");
            const LuaVal* av = c.params.get("act");
            const LuaVal* lv = c.params.get("lv");
            if (idv) {
                auto it = sprites_.find(idv->integer());
                if (it != sprites_.end())
                    start_sprite_anim(it->second, av ? av->str() : std::string(), lv ? lv->integer() : 3);
            }
        } else if (c.name == "extrans") {
            const LuaVal* tv = c.params.get("time");
            const LuaVal* rv = c.params.get("rule");
            const LuaVal* vv = c.params.get("vague");
            start_transition(tv ? tv->integer() : 0, rv ? rv->str() : std::string(),
                             vv ? vv->integer() / 100.0 : 0.0);
        } else if (c.name == "movie") {
            // 过场动画：movie/<file>.dat（MP4/H.264，PF8 中 mp4 不加密）
            const LuaVal* fv = c.params.get("file");
            const LuaVal* cv = c.params.get("cancel");
            movie_name_ = fv ? fv->str() : std::string();
            movie_cancel_ = !cv || cv->integer() != 0;
            movie_frames_.clear();
            movie_index_ = 0;
            movie_ms_ = 0;
            movie_decoded_ = false;
            movie_dec_.reset();
            movie_wmv_.reset();
            movie_img_ = Image{};
            movie_frame_ms_ = 33;
            if (!movie_name_.empty()) {
                std::vector<uint8_t> raw;
                bool got = pfs_read("movie/" + movie_name_ + ".dat", raw) ||
                           pfs_read("movie/" + movie_name_, raw);
                if (!got && new_style_)
                    got = pfs_read("movie/" + movie_name_ + ".mp4", raw);
                // PC 版过场视频不在 PFS 里，而是游戏目录下散文件 movie/<name>.dat
                if (!got && src_.read_file) {
                    got = src_.read_file("movie/" + movie_name_ + ".dat", raw) ||
                          src_.read_file("movie/" + movie_name_, raw);
                }
                if (got) {
                    std::unique_ptr<Mp4VideoFile> dec(new Mp4VideoFile());
                    std::string verr;
                    if (dec->open(raw, &verr) && dec->decode_next()) {
                        movie_dec_ = std::move(dec);
                        double fps = movie_dec_->fps();
                        movie_frame_ms_ = std::max(1, (int)(1000.0 / (fps > 1.0 ? fps : 30.0) + 0.5));
                        grab_movie_frame();
                        movie_decoded_ = true;
                        log_line("movie: " + movie_name_ + " (" + std::to_string(raw.size()) +
                                 " bytes, MP4/H.264 " + std::to_string(movie_dec_->width()) + "x" +
                                 std::to_string(movie_dec_->height()) + " @" +
                                 std::to_string((int)(fps + 0.5)) + "fps, " +
                                 std::to_string(movie_dec_->sample_count()) + " samples)");
                    } else {
                        // R9: 旧式 PC 作品 movie/*.dat 实为 ASF/WMV（头 GUID 30 26 b2 75 8e 66 cf 11 a6 d9 00 aa 00 62 ce 6c）。
                        // 尝试 Windows Media Foundation（wmv_mf，动态加载 mfplat/mfreadwrite；iOS/非 Windows 返回不可用）。
                        static const uint8_t kAsfGuid[16] = {0x30, 0x26, 0xb2, 0x75, 0x8e, 0x66, 0xcf, 0x11,
                                                             0xa6, 0xd9, 0x00, 0xaa, 0x00, 0x62, 0xce, 0x6c};
                        bool is_asf = raw.size() >= 16 && std::memcmp(raw.data(), kAsfGuid, 16) == 0;
                        if (!is_asf && raw.size() >= 12 && std::memcmp(raw.data(), "ftyp", 4) == 0) is_asf = false;
                        // MP4 解析失败但头不是 ASF：也尝试 MF（能解 MPEG-2/其它）
                        bool tried_wmv = false;
                        if (is_asf || raw.size() >= 16) {
                            std::string mpath;
                            if (src_.file_size) {
                                const std::string cands[2] = {"movie/" + movie_name_ + ".dat", "movie/" + movie_name_};
                                for (const auto& c : cands) {
                                    uint64_t sz = 0;
                                    if (src_.file_size(c, sz) && sz == raw.size()) { mpath = src_.root + "/" + c; break; }
                                }
                            }
                            if (!mpath.empty()) {
                                auto wm = std::make_unique<WmvMfVideoFile>();
                                std::string werr;
                                if (wm->open_file(mpath, &werr) && wm->decode_next(&werr)) {
                                    movie_wmv_ = std::move(wm);
                                    double fps = movie_wmv_->fps();
                                    movie_frame_ms_ = std::max(1, (int)(1000.0 / (fps > 1.0 ? fps : 30.0) + 0.5));
                                    grab_movie_frame();
                                    movie_decoded_ = true;
                                    tried_wmv = true;
                                    log_line("movie: " + movie_name_ + " (" + std::to_string(raw.size()) +
                                             " bytes, " + (is_asf ? "ASF/WMV" : "MediaFoundation") + " codec=" +
                                             movie_wmv_->codec() + " " + std::to_string(movie_wmv_->width()) + "x" +
                                             std::to_string(movie_wmv_->height()) + " @" +
                                             std::to_string((int)(fps + 0.5)) + "fps)");
                                } else if (is_asf) {
                                    log_line("movie: " + movie_name_ + " (" + std::to_string(raw.size()) +
                                             " bytes, ASF/WMV detected; Media Foundation unavailable/failed: " + werr + ")");
                                }
                            } else if (is_asf) {
                                log_line("movie: " + movie_name_ + " (" + std::to_string(raw.size()) +
                                         " bytes, ASF/WMV in archive; Media Foundation needs a disk path, skipped)");
                            }
                        }
                        if (!tried_wmv)
                            log_line("movie: " + movie_name_ + " (" + std::to_string(raw.size()) +
                                     " bytes, decode failed: " + verr + ")");
                    }
                } else {
                    log_line("movie: " + movie_name_ + " (missing)");
                }
                movie_playing_ = true;
                waiting_ = true;
            }
        } else if (c.name == "cgdel" || c.name == "ntclear") {
            if (new_style_) {
                // 新版分层 CG：按 id 删除（time>0 时淡出）；无 id 则清全部层
                const LuaVal* idv = c.params.get("id");
                int id = idv ? idv->integer() : -1;
                int tm = art_ival(c.params.get("time"), 0);
                if (id < 0) {
                    bg_layers_.clear();
                } else {
                    auto it = bg_layers_.find(id);
                    if (it != bg_layers_.end()) {
                        if (tm > 0) {
                            it->second.fading_out = true;
                            it->second.fade_ms = tm;
                            it->second.fade_acc = 0;
                        } else {
                            bg_layers_.erase(it);
                        }
                    }
                }
            } else {
            const LuaVal* idv = c.params.get("id");
            if (!idv || idv->integer() < 0) { sprites_.clear(); faces_.clear(); }
            else { sprites_.erase(idv->integer()); faces_.erase(idv->integer()); }
            }
        } else if (c.name == "savetitle") {
            const LuaVal* v = c.params.get("text");
            if (v) chapter_ = v->str();
        } else if (c.name == "ex" || (new_style_ && c.name == "wait")) {
            // ex func="wait" / 新版 wait time=ms：真实等待（期间动画过场/转场/淡入继续推进；点击可跳过）
            ++stats_.waits;
            const LuaVal* tv = c.params.get("time");
            int ms = tv ? tv->integer() : 0;
            if (ms > 0 && (!(auto_click_ || skip_mode_ || ctrl_held_) || !wait_skippable_)) {
                wait_ms_ = ms;
                waiting_ = true;
            }
        } else if (c.name == "quake" || c.name == "quake2" || c.name == "cgact") {
            quake_frames_ = 2;
        } else if (c.name == "flash") {
            const LuaVal* lv = c.params.get("loop");
            int n = lv ? lv->integer() : 1;
            flash_frames_ = std::min(3, std::max(1, n));
        } else if (c.name == "colortone") {
            const LuaVal* mv = c.params.get("mode");
            colortone_ = mv ? mv->str() : std::string();
            if (colortone_ == "reset") colortone_.clear();
        } else if (c.name == "evset") {
            // 事件 CG：{ "evset", file=..., path=":ev/..." } 与 bg 同构，直接当背景加载
            if (load_bg(c)) ++stats_.events;
        } else if (c.name == "select" && new_style_) {
            // 新版（iMel）选择支：连续 select 命令里带 file="<目标脚本名>" 的是选项，末尾 {"select"} 为结束标记；
            // 选项文案在 text[] 当前条目的 select={ja={...}} 里（易错：不是命令参数）。
            size_t first = pc_ - 1;
            std::vector<std::string> files;
            {
                const LuaVal* cf = c.params.get("file");
                if (cf && cf->type == LuaVal::Str && !cf->s.empty()) files.push_back(cf->s);
            }
            while (pc_ < cmds_.size() && cmds_[pc_].name == "select") {
                const LuaVal* pf = cmds_[pc_].params.get("file");
                if (pf && pf->type == LuaVal::Str && !pf->s.empty()) files.push_back(pf->s);
                ++pc_;
            }
            int gt = first < cmd_text_idx_.size() ? cmd_text_idx_[first] : (int)texts_.size();
            const std::vector<std::string>* sel_texts = nullptr;
            if (gt >= 0 && (size_t)gt < texts_.size() && !texts_[(size_t)gt].sel_texts.empty()) {
                sel_texts = &texts_[(size_t)gt].sel_texts;
            } else if (gt >= 0 && (size_t)gt + 1 < texts_.size() && !texts_[(size_t)gt + 1].sel_texts.empty()) {
                ++gt;
                sel_texts = &texts_[(size_t)gt].sel_texts;
            }
            text_index_ = (size_t)std::max(0, gt + 1);
            std::vector<SelectOption> opts;
            for (size_t i = 0; i < files.size(); ++i) {
                SelectOption o;
                o.label = files[i];
                o.text = (sel_texts && i < sel_texts->size()) ? (*sel_texts)[i] : files[i];
                opts.push_back(std::move(o));
            }
            if (opts.empty()) {
                log_line("select group@" + std::to_string(first) + " has no options (new-style) frame " + std::to_string(frame_no_));
            } else {
                int visits = ++select_group_visits_[first];
                if (visits > 16) {
                    log_line("select loop guard: group@" + std::to_string(first) + " presented " + std::to_string(visits) + " times; skipped frame " + std::to_string(frame_no_));
                } else {
                    ++stats_.selects;
                    select_group_pc_ = first;
                    select_options_ = std::move(opts);
                    select_active_ = true;
                    select_highlight_ = 0;
                    select_auto_frames_ = 0;
                    msg_visible_ = true;
                    layout_select_options();
                    std::string lg = "select group " + std::to_string(stats_.selects) + " at pc=" + std::to_string(first) +
                                     " script=" + cur_script_ + " name=new options=" + std::to_string(select_options_.size()) +
                                     " frame " + std::to_string(frame_no_);
                    for (size_t oi = 0; oi < select_options_.size(); ++oi) {
                        const SelectOption& o = select_options_[oi];
                        lg += " | [" + std::to_string(oi) + "] '" + o.text + "' ->" + o.label +
                              " rect=(" + std::to_string(o.x) + "," + std::to_string(o.y) + "," +
                              std::to_string(o.w) + "," + std::to_string(o.h) + ") center=(" +
                              std::to_string(o.x + o.w / 2) + "," + std::to_string(o.y + o.h / 2) + ")";
                    }
                    log_line(lg);
                    waiting_ = true;
                }
            }
        } else if (c.name == "select") {
            // 选择支组：连续 select 命令 { "select", label="sel_0101", text="..." } ... 末项
            // { "select", name="script_0004" } 仅标记组结束（脚本/组 id，非选项）。
            // 组消耗 text[] 中一项（ja={} , select={...}）；选定后按 label 表跳转（pc_ + text_index_）。
            size_t first = pc_ - 1;
            while (first > 0 && cmds_[first - 1].name == "select") --first;
            std::vector<SelectOption> opts;
            std::string group_name;
            auto add_select_cmd = [&](const Cmd& sc) {
                const LuaVal* lv = sc.params.get("label");
                const LuaVal* tv = sc.params.get("text");
                if (lv && lv->type == LuaVal::Str && !lv->s.empty() && tv && !tv->str().empty()) {
                    SelectOption o;
                    o.label = lv->s;
                    o.text = tv->str();
                    opts.push_back(std::move(o));
                }
                const LuaVal* nv = sc.params.get("name");
                if (nv && nv->type == LuaVal::Str && !nv->s.empty()) group_name = nv->s;
            };
            add_select_cmd(c);
            while (pc_ < cmds_.size() && cmds_[pc_].name == "select") {
                add_select_cmd(cmds_[pc_]);
                ++pc_;
            }
            // 组在 text[] 中占一项（select 条目）：text_index_ 前移到组后的下一条
            int gt = first < cmd_text_idx_.size() ? cmd_text_idx_[first] : (int)texts_.size();
            if (gt >= 0 && (size_t)gt < texts_.size()) text_index_ = (size_t)gt + 1;
            if (opts.empty()) {
                log_line("select group@" + std::to_string(first) + " has no options (name=" + group_name + ") frame " + std::to_string(frame_no_));
            } else {
                int visits = ++select_group_visits_[first];
                if (visits > 16) {
                    // 循环保护：同一组被反复呈现（异常回跳）时跳过，避免自动模式死循环
                    log_line("select loop guard: group@" + std::to_string(first) + " presented " + std::to_string(visits) + " times; skipped frame " + std::to_string(frame_no_));
                } else {
                    ++stats_.selects;  // 选择支组数（每组呈现计 1）
                    select_group_pc_ = first;
                    select_options_ = std::move(opts);
                    select_active_ = true;
                    select_highlight_ = 0;
                    select_auto_frames_ = 0;
                    msg_visible_ = true;
                    layout_select_options();
                    std::string lg = "select group " + std::to_string(stats_.selects) + " at pc=" + std::to_string(first) +
                                     " script=" + cur_script_ + " name=" + (group_name.empty() ? "-" : group_name) +
                                     " options=" + std::to_string(select_options_.size()) +
                                     " frame " + std::to_string(frame_no_);
                    for (size_t oi = 0; oi < select_options_.size(); ++oi) {
                        const SelectOption& o = select_options_[oi];
                        lg += " | [" + std::to_string(oi) + "] '" + o.text + "' " + o.label +
                              " rect=(" + std::to_string(o.x) + "," + std::to_string(o.y) + "," +
                              std::to_string(o.w) + "," + std::to_string(o.h) + ") center=(" +
                              std::to_string(o.x + o.w / 2) + "," + std::to_string(o.y + o.h / 2) + ")";
                    }
                    log_line(lg);
                    waiting_ = true;
                }
            }
        } else if (c.name == "bgm" || c.name == "se" || c.name == "vo" || c.name == "sysvo" || c.name == "lvo") {
            ++stats_.audios;
            if (new_style_) {
                // 新版音频：BGM 用 stb_vorbis 解码 sound/bgm/<file>.ogg 循环播放；vo/lvo/se 单次混音
                const LuaVal* fv = c.params.get("file");
                const LuaVal* stopv = c.params.get("stop");
                const LuaVal* chv = c.params.get("ch");
                const LuaVal* loopv = c.params.get("loop");
                std::string file = fv ? fv->str() : std::string();
                std::string ch = chv ? chv->str() : std::string();
                bool stop = stopv && (stopv->integer() != 0 || stopv->b);
                bool loop = loopv && (loopv->integer() != 0 || loopv->b);
                if (c.name == "bgm") {
                    if (stop) stop_bgm();
                    else if (!file.empty()) start_bgm(file);
                } else if (c.name == "vo") {
                    if (!file.empty()) play_voice_file(file, false, ch, false);
                } else if (c.name == "lvo") {
                    if (stop) { voice_playing_ = false; voice_pcm_ = OggPcm{}; voice_pos_ = 0; }
                    else if (!file.empty()) play_voice_file(file, true, ch, loop);
                } else if (c.name == "se") {
                    if (!file.empty()) play_voice_file(file, true, ch, loop);
                } else if (c.name == "sysvo") {
                    if (!file.empty()) play_voice_file(file, false, ch, false);
                }
            }
        } else if (c.name == "msg") {
            msg_visible_ = true;  // no=1/2 窗口样式差异骨架不还原
        } else if (c.name == "eval") {
            // eval exp="f.fav_akina=f.fav_akina+1"：选项加/减好感等变量（excall cond 用）
            const LuaVal* ev = c.params.get("exp");
            if (ev && ev->type == LuaVal::Str) exec_eval(ev->s);
        } else if (c.name == "brandlogo") {
            if (new_style_) {
                const LuaVal* fv = c.params.get("file");
                const LuaVal* wv = c.params.get("wait");
                const LuaVal* tv = c.params.get("time");
                bool has_mode = c.params.get("mode") || wv || tv;
                if (fv && !fv->s.empty()) {
                    std::string nm = fv->s;
                    Image img;
                    std::string base = ui_prefix_ + nm;
                    if (!try_image(base + ".jpg", img) && !try_image(base + ".png", img) &&
                        !try_image("image/bg/" + nm + ".png", img))
                        img = Image{};
                    brand_img_ = std::move(img);
                    brand_active_ = brand_img_.width > 0;
                    int wms = wv ? wv->integer() : (tv ? tv->integer() : 1500);
                    if (!(auto_click_ || skip_mode_)) {
                        wait_ms_ = std::max(300, wms);
                        waiting_ = true;
                    }
                    log_line(std::string("brandlogo: ") + nm + (brand_active_ ? " img" : " (no image)") +
                             (waiting_ ? " wait=" + std::to_string(wait_ms_) : std::string(" (skipped)")) +
                             " frame " + std::to_string(frame_no_));
                } else if (has_mode) {
                    brand_active_ = false; brand_img_ = Image{};
                    if (!(auto_click_ || skip_mode_)) {
                        wait_ms_ = tv ? tv->integer() : 1000;
                        waiting_ = true;
                    }
                } else {
                    // 末尾 {"brandlogo"}：品牌 LOGO 序列结束 → 进入标题画面
                    brand_active_ = false; brand_img_ = Image{};
                    log_line("brandlogo: end -> title frame " + std::to_string(frame_no_));
                    enter_title();
                    break;
                }
            }
        } else if (c.name == "scenestart" || c.name == "rt2" ||
                   c.name == "cacheclear" || c.name == "systemflag" || c.name == "vostop" ||
                   c.name == "ruby" || c.name == "fgf" ||
                   c.name == "sceneend" || c.name == "staffroll" || c.name == "selback" ||
                   c.name == "menuoff" || c.name == "autoplay" ||
                   c.name == "skipstop" || c.name == "keyskip") {
            // 已识别（39 种 ast 命令全覆盖）：过渡/立绘动作/注音/表达式/场景结束/
            // 片尾/选择背景/品牌 LOGO/菜单/自动播放/跳过控制等，骨架按已处理跳过
        } else if (c.name == "gotitle") {
            if (new_style_) {
                log_line("gotitle -> title frame " + std::to_string(frame_no_));
                enter_title();
                break;
            }
        } else if (c.name == "excall") {
            // excall 三种形态（实机 ast 归纳）：
            //   file=N       章末跳到 script/%04d.ast（字符串名走 script/<name>.ast），追加命令流并继续
            //   label=名     跳转到当前脚本 label 表目标（选择支分支汇合 sel_01_join/rootjoin 等）
            //   cond=表达式  先求值，false 则跳过本条（如 f.fav_akina>=f.fav_mia&&... 女主线判定）
            const LuaVal* cv = c.params.get("cond");
            bool cond_ok = true;
            if (cv && cv->type == LuaVal::Str && !cv->s.empty()) cond_ok = eval_cond(cv->s);
            const LuaVal* lv = c.params.get("label");
            if (cond_ok && lv && lv->type == LuaVal::Str && !lv->s.empty()) {
                try_jump_label(lv->s);
                continue;  // 目标在当前预算内继续执行（未命中则顺延到后续命令）
            }
            if (cond_ok) {
                const LuaVal* fv = c.params.get("file");
                std::string target;
                if (fv && fv->type == LuaVal::Str && !fv->s.empty()) {
                    target = "script/" + fv->s + ".ast";
                } else if (fv) {
                    int n = fv->integer();
                    if (n > 0) {
                        char buf[64];
                        std::snprintf(buf, sizeof(buf), "script/%04d.ast", n);
                        target = buf;
                    }
                }
                std::string serr;
                bool appended = false;
                if (!target.empty()) {
                    appended = append_script(target, &serr);
                    if (!appended && target.size() > 4 && target.compare(target.size() - 4, 4, ".ast") == 0) {
                        // 实机脚本里 excall file 可能带注释后缀（如 "sab0010自宅ルートへ"）：逐字符回退到存在的脚本名
                        std::string stem = target.substr(0, target.size() - 4);
                        while (!stem.empty() && !(std::isalnum((unsigned char)stem.back()) || stem.back() == '_')) {
                            stem.pop_back();
                            if (stem.size() > 7 && append_script(stem + ".ast", &serr)) {
                                target = stem + ".ast";
                                appended = true;
                                break;
                            }
                        }
                    }
                }
                if (appended) {
                    ++stats_.scripts;
                    stats_.commands = (int)cmds_.size();
                    stats_.texts = (int)texts_.size();
                    log_line("excall -> " + target);
                } else if (!target.empty()) {
                    log_line("excall fail -> " + target + " (" + serr + ")");
                }
                break;  // append_script 可能重分配 cmds_，不再持有 c 的引用
            }
        } else {
            unsupported_.insert(c.name);
            stats_.unsupported = (int)unsupported_.size();
        }
    }
    if (pc_ >= cmds_.size() && !waiting_) {
        if (new_style_ && cur_script_.find("brandlogo") != std::string::npos && !title_active_) {
            enter_title();
        } else if (!title_active_) {
            finished_ = true;
        }
    }
    render(frame);
    if (new_style_) pump_audio(audio);
    if (finished_) { err_ = "artemis: script ended"; return false; }
    return true;
}

void ArtemisEngine::render(Frame& frame) {
    if (new_style_) { render_new(frame); return; }
    if (movie_playing_) {
        draw_movie();
        stats_.width = width_;
        stats_.height = height_;
        surf_.to_frame(frame);
        return;
    }
    surf_.clear(12, 12, 18, 255);
    // quake：整幅场景左右/上下轻微抖动（消息窗不跟着抖）
    int ox = quake_frames_ ? ((quake_frames_ & 1) ? 5 : -5) : 0;
    int oy = quake_frames_ ? ((quake_frames_ & 1) ? 3 : -3) : 0;
    if (quake_frames_) --quake_frames_;
    if (anime_active_ && anime_img_.width > 0 && anime_img_.height > 0) {
        // 动画过场：整屏缩放绘制当前解码帧
        surf_.blit_bgra_scaled(anime_img_, ox, oy, width_, height_);
    } else if (!ipt_frames_.empty() && ipt_index_ < ipt_frames_.size() &&
               ipt_frames_[ipt_index_].width > 0) {
        // .ipt 帧序列：整屏缩放绘制当前帧
        surf_.blit_bgra_scaled(ipt_frames_[ipt_index_], ox, oy, width_, height_);
    } else if (trans_active_ && has_bg_ && bg_prev_.width == width_ && bg_prev_.height == height_ &&
        bg_scaled_.width == width_ && bg_scaled_.height == height_) {
        // 背景转场：交叉淡化，或按 rule 遮罩灰度做阈值显现（vague 提供软边）
        double p = trans_total_ms_ > 0 ? (double)trans_ms_ / trans_total_ms_ : 1.0;
        bool use_rule = rule_img_.width > 0 && rule_img_.height > 0;
        double v = std::max(0.001, trans_vague_);
        Image mixed;
        mixed.width = width_;
        mixed.height = height_;
        mixed.has_alpha = false;
        mixed.bgra.resize((size_t)width_ * (size_t)height_ * 4);
        for (int y = 0; y < height_; ++y) {
            for (int x = 0; x < width_; ++x) {
                size_t o = ((size_t)y * (size_t)width_ + (size_t)x) * 4;
                double w = p;
                if (use_rule) {
                    int rx = (int)((int64_t)x * rule_img_.width / width_);
                    int ry = (int)((int64_t)y * rule_img_.height / height_);
                    size_t ro = ((size_t)ry * (size_t)rule_img_.width + (size_t)rx) * 4;
                    double m = (rule_img_.bgra[ro] + rule_img_.bgra[ro + 1] + rule_img_.bgra[ro + 2]) / (3.0 * 255.0);
                    w = std::clamp((p * (1.0 + v) - m) / v, 0.0, 1.0);
                }
                for (int c = 0; c < 3; ++c)
                    mixed.bgra[o + c] = (uint8_t)(bg_prev_.bgra[o + c] * (1.0 - w) + bg_scaled_.bgra[o + c] * w);
                mixed.bgra[o + 3] = 255;
            }
        }
        surf_.blit_bgra(mixed, ox, oy);
    } else if (has_bg_) {
        surf_.blit_bgra(bg_scaled_, ox, oy);
    }
    for (const auto& kv : sprites_) {
        const Sprite& sp = kv.second;
        if (sp.img.width <= 0) continue;
        int dx = sp.x + ox, dy = sp.y + oy;
        if (sp.act_frames > 0 && sp.act_total > 0) {  // fgact 补间
            double t = 1.0 - (double)sp.act_frames / sp.act_total;
            double s = std::sin(t * 3.14159265);
            double k = (double)sp.act_lv / 3.0;
            if (sp.act == "うなづく") dy += (int)(14 * k * s);                       // 点头
            else if (sp.act == "おじぎ") dy += (int)(46 * k * s);                   // 鞠躬
            else if (sp.act == "びっくり") dy -= (int)(22 * k * s);                 // 惊讶
            else if (sp.act == "いいえ") dx += (int)(18 * k * std::sin(t * 3.14159265 * 4));  // 摇头
            else dy -= (int)(8 * k * s);
        }
        surf_.blit_bgra(sp.img, dx, dy, (uint8_t)std::clamp(sp.alpha, 0, 255));
        auto fit = faces_.find(kv.first);  // 脸部差分跟随立绘的 alpha 与动作偏移
        if (fit != faces_.end() && fit->second.img.width > 0)
            surf_.blit_bgra(fit->second.img, fit->second.x + (dx - sp.x), fit->second.y + (dy - sp.y),
                            (uint8_t)std::clamp(sp.alpha, 0, 255));
    }
    // 消息窗（msgoff 时整窗隐藏）。有 UI 资源时按 list_windows.tbl 的 mw / ui_advNN / font 表绘制，
    // 与真实游戏一致（mw01 底图 + 名字板 + 按钮条 + 右侧系统面板 + 描边文字）；否则退回深色半透明窗口。
    if (msg_visible_) {
        if (ui_loaded_) {
            static const char* kMwOrder[] = {"bg01"};
            for (const char* k : kMwOrder)
                if (const UiPart* p = ui_part(mw_parts_, k)) draw_ui_part(*p);
            if (mw_face_img_.width > 0) draw_mw_face();  // 对话框左侧人物头像（mw.face 层，含淡入淡出 alpha）
            if (const UiPart* p = ui_part(mw_parts_, "name01")) draw_ui_part(*p);
            static const char* kAdvOrder[] = {"bt_obj1", "help",  "bt_qsave",   "bt_qload", "bt_save",
                                              "bt_load", "bt_conf", "bt_back",    "bt_auto",  "bt_skip",
                                              "bt_obj2", "bt_lock", "bt_close",   "bt_voice", "bt_favo",
                                              "bt_selback", "bt_selnext"};
            for (const char* k : kAdvOrder)
                if (const UiPart* p = ui_part(adv_parts_, k)) {
                    // 按钮状态：按下的按钮用 clip_c，悬停的按钮用 clip_a，缺省回退普通 clip
                    std::string nm = k;
                    if (!press_part_.empty() && press_part_ == nm && p->state_c.valid)
                        draw_ui_part_clip(*p, p->state_c);
                    else if (!hover_part_.empty() && hover_part_ == nm && p->state_a.valid)
                        draw_ui_part_clip(*p, p->state_a);
                    else
                        draw_ui_part(*p);
                }
            UiFont nf;
            auto nit = fonts_.find("name01");
            if (nit != fonts_.end()) nf = nit->second;
            else { nf.left = 578; nf.top = 788; nf.size = 48; nf.width = 468; nf.align = "center"; nf.outline_on = true; nf.shadow_on = true; }
            UiFont af;
            auto ait = fonts_.find("adv01");
            if (ait != fonts_.end()) af = ait->second;
            else { af.left = 530; af.top = 860; af.size = 46; af.width = 1000; af.outline_on = true; af.shadow_on = true; }
            if (!cur_name_.empty()) draw_outlined_text(cur_name_, nf, 1);
            draw_outlined_text(cur_text_, af, 2);  // 行高按 1.3×字号，正文区 860..1020 最多 2 行（按钮条在 1035）
            if (waiting_) {  // 等待光标：glyph.png 横向 10 帧循环（time=250ms）
                const UiPart* g = ui_part(mw_parts_, "glyph01");
                if (g && g->w > 0 && g->h > 0) {
                    UiPart gp = *g;
                    gp.cx = g->w * glyph_frame_;
                    gp.cy = 0;
                    gp.cw = g->w;
                    gp.ch = g->h;
                    gp.has_clip = true;
                    draw_ui_part(gp);
                }
            }
        } else {
            int box_h = height_ * 27 / 100;
            int box_y = height_ - box_h - height_ / 30;
            int box_x = width_ / 20;
            int box_w = width_ - box_x * 2;
            surf_.fill_rect(box_x, box_y, box_w, box_h, 8, 10, 20, 210);
            surf_.fill_rect(box_x, box_y, box_w, 3, 180, 160, 100, 220);
            if (glyph_) {
                SoftTextStyle ns;
                ns.size = std::max(18, height_ / 36);
                ns.r = 255; ns.g = 210; ns.b = 120; ns.shadow = true;
                int y = box_y + ns.size / 3;
                if (!cur_name_.empty()) soft_draw_text(surf_, glyph_, cur_name_, box_x + 28, y, box_w - 56, ns, 1);
                SoftTextStyle ts;
                ts.size = std::max(20, height_ / 32);
                ts.r = ts.g = ts.b = 255; ts.shadow = true;
                soft_draw_text(surf_, glyph_, cur_text_, box_x + 28, y + ns.size + ns.size / 2,
                               box_w - 56, ts, 4);
            }
        }
    } else if (ui_loaded_ && (mw_face_img_.width > 0 || !mw_face_key_.empty())) {
        draw_mw_face();  // msgoff 后旧头像继续淡出到透明
    }
    if (!select_options_.empty()) draw_select_ui();
    if (flash_frames_) {
        surf_.fill_rect(0, 0, width_, height_, 255, 255, 255, 55 * flash_frames_);
        --flash_frames_;
    }
    if (!colortone_.empty())
        surf_.fill_rect(0, 0, width_, height_, 240, 200, 140, 55);  // sepia/monocro 色调近似
    stats_.width = width_; stats_.height = height_;
    surf_.to_frame(frame);
}


// ============================================================================
// 新版 iMel Artemis（list_android.tbl + pa/ja UI + PNG comment 定位 + Ogg Vorbis 音频）
// ============================================================================
namespace {
std::string art_sval(const LuaVal* v) {
    if (!v) return std::string();
    if (v->type == LuaVal::Str) return v->s;
    if (v->type == LuaVal::Num) {
        char b[48];
        if (v->num == (double)(long long)v->num) std::snprintf(b, sizeof(b), "%lld", (long long)v->num);
        else std::snprintf(b, sizeof(b), "%g", v->num);
        return b;
    }
    if (v->type == LuaVal::Bool) return v->b ? "1" : "0";
    return std::string();
}
int art_ival(const LuaVal* v, int def) {
    if (!v) return def;
    if (v->type == LuaVal::Num) return (int)v->num;
    if (v->type == LuaVal::Bool) return v->b ? 1 : 0;
    if (v->type == LuaVal::Str) return std::atoi(v->s.c_str());
    return def;
}
uint32_t art_hex(const std::string& s, uint32_t def) {
    if (s.empty()) return def;
    std::string t = s;
    if (t.size() > 2 && t.compare(0, 2, "0x") == 0) t = t.substr(2);
    else if (!t.empty() && (t[0] == 'x' || t[0] == 'X')) t = t.substr(1);
    return (uint32_t)std::strtoul(t.c_str(), nullptr, 16);
}
// PNG tEXt "comment\0pos,x,y,w,h"：新版立绘/差分 PNG 用 comment 记录画面绝对坐标
bool art_png_pos(const uint8_t* d, size_t n, int& x, int& y) {
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    if (n < 33 || std::memcmp(d, sig, 8) != 0) return false;
    size_t p = 8;
    while (p + 12 <= n) {
        uint32_t len = art_be32(d + p);
        if (p + 12 + (size_t)len > n) break;
        const uint8_t* type = d + p + 4;
        if (std::memcmp(type, "tEXt", 4) == 0) {
            std::string body((const char*)d + p + 8, len);
            size_t q = body.find("comment");
            if (q != std::string::npos) {
                q = body.find('\0', q);
                if (q != std::string::npos) {
                    int a = 0, b = 0;
                    if (std::sscanf(body.c_str() + q + 1, "pos,%d,%d", &a, &b) == 2) { x = a; y = b; return true; }
                }
            }
        } else if (std::memcmp(type, "IEND", 4) == 0) {
            break;
        }
        p += 12 + (size_t)len;
    }
    return false;
}
}  // namespace

void ArtemisEngine::build_parts_new(const LuaVal& t, std::map<std::string, UiPart>& dst) {
    if (t.type != LuaVal::Table) return;
    for (const auto& e : t.kv) {
        if (e.second.type != LuaVal::Table) continue;
        const LuaVal& kv = e.second;
        UiPart p;
        p.name = e.first;
        p.file = art_sval(kv.get("file"));
        if (p.file.empty()) continue;
        p.id = art_sval(kv.get("id"));
        p.exec = art_sval(kv.get("exec"));
        p.com = art_sval(kv.get("com"));
        p.p1 = art_sval(kv.get("p1"));
        p.p2 = art_sval(kv.get("p2"));
        p.p3 = art_sval(kv.get("p3"));
        p.p4 = art_sval(kv.get("p4"));
        p.def = art_sval(kv.get("def"));
        p.key = art_sval(kv.get("key"));
        p.x = art_ival(kv.get("x"), 0);
        p.y = art_ival(kv.get("y"), 0);
        p.w = art_ival(kv.get("w"), 0);
        p.h = art_ival(kv.get("h"), 0);
        auto rect = [&](const char* key, ClipRect& c) {
            std::string v = art_sval(kv.get(key));
            int a = 0, b = 0, w = 0, h = 0;
            if (!v.empty() && std::sscanf(v.c_str(), "%d,%d,%d,%d", &a, &b, &w, &h) == 4 && w > 0 && h > 0) {
                c = ClipRect{a, b, w, h, true};
                return true;
            }
            return false;
        };
        ClipRect n;
        if (rect("clip", n)) {
            p.cx = n.x; p.cy = n.y; p.cw = n.w; p.ch = n.h; p.has_clip = true;
        }
        rect("clip_a", p.state_a);
        rect("clip_c", p.state_c);
        rect("clip_d", p.state_d);
        if (p.w <= 0 && p.has_clip) p.w = p.cw;
        if (p.h <= 0 && p.has_clip) p.h = p.ch;
        dst[p.name] = p;
    }
}

void ArtemisEngine::load_ui_new(const LuaVal& init, const LuaVal& csv, const LuaVal& lang) {
    (void)init;
    // 字体：lang.font.name01 / adv01 / select ...（设计坐标 1280x720）
    const LuaVal* fnt = lang.get("font");
    if (fnt && fnt->type == LuaVal::Table) {
        for (const auto& e : fnt->kv) {
            if (e.second.type != LuaVal::Table) continue;
            const LuaVal& kv = e.second;
            UiFont f;
            f.left = art_ival(kv.get("left"), 0);
            f.top = art_ival(kv.get("top"), 0);
            f.size = art_ival(kv.get("size"), 42);
            f.width = art_ival(kv.get("width"), 800);
            f.height = art_ival(kv.get("height"), 500);
            std::string al = art_sval(kv.get("align"));
            if (!al.empty()) f.align = al;
            f.color = art_hex(art_sval(kv.get("color")), 0xffffff);
            std::string st = art_sval(kv.get("style"));
            f.outline_on = st.find("outline") != std::string::npos;
            f.shadow_on = st.find("shadow") != std::string::npos;
            f.outline = art_hex(art_sval(kv.get("outlinecolor")), 0x000000);
            f.shadow = art_hex(art_sval(kv.get("shadowcolor")), 0x000000);
            f.spacemiddle = art_ival(kv.get("spacemiddle"), 0);
            f.spacebottom = art_ival(kv.get("spacebottom"), 0);
            fonts_[e.first] = f;
        }
    }
    // 所有 csv 表：mw + ui_*（ui_adv01.. / ui_title01 / ui_backlog / ui_config1..5 / ui_save / ui_load /
    // ui_menu / ui_yesno / ui_cgmode / ui_scene / ui_bgmmode / ui_movie ...）都建部件表，供各界面绘制/命中
    pages_.clear();
    if (csv.type == LuaVal::Table) {
        for (const auto& e : csv.kv) {
            if (e.second.type != LuaVal::Table) continue;
            const std::string& nm = e.first;
            if (nm != "mw" && nm.rfind("ui_", 0) != 0 && nm.rfind("extra_", 0) != 0) continue;
            std::map<std::string, UiPart> parts;
            build_parts_new(e.second, parts);
            if (!parts.empty()) pages_[nm] = std::move(parts);
        }
    }
    if (const LuaVal* mwf = csv.get("mw")) {
        if (const LuaVal* fc = mwf->get("face")) {
            mw_face_x_ = art_ival(fc->get("x"), 0);
            mw_face_y_ = art_ival(fc->get("y"), 668);
        }
        if (const LuaVal* gp = mwf->get("glyph01")) {
            glyph_frames_ = std::max(1, art_ival(gp->get("loop"), 16));
            glyph_frame_ms_ = std::max(10, art_ival(gp->get("time"), 100));
        }
    }
    // glyph 图集按帧宽高裁剪（每帧 w x h，横向排列）
    if (pages_.count("mw")) {
        for (auto& kv : pages_["mw"]) {
            if (kv.first.compare(0, 5, "glyph") == 0 && kv.second.w > 0 && kv.second.h > 0) {
                kv.second.cx = 0; kv.second.cy = 0;
                kv.second.cw = kv.second.w; kv.second.ch = kv.second.h;
                kv.second.has_clip = true;
            }
        }
    }
    mw_parts_ = pages_.count("mw") ? pages_["mw"] : std::map<std::string, UiPart>{};
    adv_parts_ = pages_.count("ui_adv01") ? pages_["ui_adv01"] : std::map<std::string, UiPart>{};
    title_parts_ = pages_.count("ui_title01") ? pages_["ui_title01"] : std::map<std::string, UiPart>{};
    auto need = [&](const std::string& file) {
        if (file.empty() || ui_images_.count(file)) return;
        Image img;
        if (try_image(ui_prefix_ + file + ".png", img) || try_image(ui_prefix_ + file, img) ||
            try_image(ui_prefix_ + file + ".jpg", img) || try_image(ui_prefix_ + file + ".jpeg", img))
            ui_images_[file] = std::move(img);
        else
            log_line("ui image missing: " + ui_prefix_ + file);
    };
    for (const auto& pg : pages_) {
        for (const auto& kv : pg.second) {
            const UiPart& p = kv.second;
            if (p.com == "key" || p.com == "repeat" || p.com == "objb") continue;
            need(p.file);
            // 滑块：p1 是旋钮图（conf/spin01），p2 是旋钮宽/高
            if (p.com == "xslider" || p.com == "yslider") {
                if (!p.p1.empty()) need(p.p1);
            }
        }
    }
    ui_loaded_ = !ui_images_.empty() && !mw_parts_.empty();
    if (ui_loaded_)
        log_line("ui loaded (new): mw_parts=" + std::to_string(mw_parts_.size()) + " adv_parts=" +
                 std::to_string(adv_parts_.size()) + " title_parts=" + std::to_string(title_parts_.size()) +
                 " pages=" + std::to_string(pages_.size()) +
                 " fonts=" + std::to_string(fonts_.size()) + " images=" + std::to_string(ui_images_.size()) +
                 " prefix=" + ui_prefix_ + " out=" + std::to_string(width_) + "x" + std::to_string(height_) +
                 " logical=" + std::to_string(logical_w_) + "x" + std::to_string(logical_h_));
}

bool ArtemisEngine::load_config_new(const std::string& tbl, const std::string& tbl_ja) {
    LuaVal root, lang_ja;
    std::string perr;
    if (!parse_lua_root(tbl, root, &perr)) {
        log_line("new config parse fail: " + perr);
        return false;
    }
    parse_lua_root(tbl_ja, lang_ja, nullptr);
    const LuaVal* init = root.get("init");
    const LuaVal* csv = root.get("csv");
    const LuaVal* lang = lang_ja.get("lang");
    if (!init || init->type != LuaVal::Table || !csv || !lang) return false;
    new_style_ = true;
    width_ = 1280; height_ = 720; design_w_ = 1280; design_h_ = 720;
    if (const LuaVal* sys = init->get("system")) {
        int w = art_ival(sys->get("game_width"), 0), h = art_ival(sys->get("game_height"), 0);
        if (w >= 320 && h >= 200 && w <= 4096 && h <= 4096) { width_ = w; height_ = h; }
        design_w_ = width_; design_h_ = height_;
        std::string uip = art_sval(sys->get("ui_path"));
        if (uip.empty()) uip = "pa/";
        std::string ln = "ja/";
        if (const LuaVal* lng = init->get("lang")) {
            std::string j = art_sval(lng->get("ja"));
            if (!j.empty()) ln = j;
        }
        ui_prefix_ = uip + ln;
    }
    logical_w_ = width_; logical_h_ = height_;
    if (const LuaVal* gs = init->get("game_scale")) {
        if (gs->type == LuaVal::Table && gs->arr.size() >= 2) {
            int w = (int)gs->arr[0].num, h = (int)gs->arr[1].num;
            if (w >= 320 && h >= 200 && w <= 4096 && h <= 4096) { logical_w_ = w; logical_h_ = h; }
        }
    }
    init_black_ = art_sval(init->get("black")); if (init_black_.empty()) init_black_ = ":bg/black";
    init_white_ = art_sval(init->get("white")); if (init_white_.empty()) init_white_ = ":bg/white";
    mw_face_fade_ms_ = std::max(0, art_ival(init->get("face_fade"), 150));
    {
        std::string cv = art_sval(init->get("config_mw_face"));
        if (!cv.empty()) config_mw_face_ = std::atoi(cv.c_str()) != 0;
    }
    init_fg_fade_ = std::max(0, art_ival(init->get("fg_fade"), 250));
    if (const LuaVal* tb = init->get("titlebgm_title01")) {
        if (tb->type == LuaVal::Table && !tb->arr.empty()) title_bgm_name_ = art_sval(&tb->arr[0]);
    }
    // 标题：lang.uihelp.system.gametitle
    if (const LuaVal* uh = lang->get("uihelp")) {
        if (const LuaVal* sys = uh->get("system")) {
            title_ = art_sval(sys->get("gametitle"));
            if (title_.empty()) title_ = art_sval(sys->get("gametitle_trial"));
        }
    }
    if (title_.empty()) title_ = art_sval(init->get("game_titlebar"));
    {   // 汉化补丁把免责声明塞进了 gametitle（"虜ノ鎖 The Motion【ChatGpt...】..."），标题只取前半
        size_t cut = title_.find("【");
        if (cut != std::string::npos && cut > 0) {
            title_ = title_.substr(0, cut);
            while (!title_.empty() && std::isspace((unsigned char)title_.back())) title_.pop_back();
        }
    }
    load_ui_new(*init, *csv, *lang);
    return true;
}

const ArtemisEngine::UiPart* ArtemisEngine::title_hit(int x, int y) const {
    if (!title_active_) return nullptr;
    double sx = (double)width_ / design_w_, sy = (double)height_ / design_h_;
    for (const auto& kv : title_parts_) {
        const UiPart& p = kv.second;
        bool is_main = p.name == "bt_start" || p.name == "bt_load" || p.name == "bt_config" || p.name == "bt_extra" || p.name == "bt_exit";
        bool is_extra = p.name.compare(0, 5, "extra") == 0;
        if (!is_main && !is_extra) continue;
        if (is_extra != title_extra_) continue;  // 第二页（GALLERY）只命中 extra01..04，主页面只命中 bt_*
        if (p.w <= 0 || p.h <= 0) continue;
        int px = (int)(p.x * sx), py = (int)(p.y * sy), pw = (int)(p.w * sx), ph = (int)(p.h * sy);
        if (x >= px && x < px + pw && y >= py && y < py + ph) return &p;
    }
    return nullptr;
}

void ArtemisEngine::enter_title() {
    title_active_ = true;
    title_frames_ = 0;
    title_auto_frames_ = 0;
    title_hover_.clear();
    title_press_.clear();
    brand_active_ = false;
    brand_img_ = Image{};
    msg_visible_ = false;
    cur_text_.clear();
    cur_name_.clear();
    cur_name_.clear();
    pending_name_.clear();
    bg_layers_.clear();
    fg_list_.clear();
    select_active_ = false;
    select_options_.clear();
    waiting_ = false;
    wait_ms_ = 0;
    finished_ = false;
    has_bg_ = true;
    ui_overlay_ = 0;
    title_extra_ = false;
    extra_mode_ = 0;
    overlay_hover_.clear();
    overlay_press_.clear();
    overlay_drag_ = false;
    yesno_action_ = 0;
    auto_mode_ = false;
    skip_mode_ = false;
    ctrl_held_ = false;
    if (!title_bgm_name_.empty()) start_bgm(title_bgm_name_);
    log_line("title: enter screen '" + title_ + "' frame " + std::to_string(frame_no_));
    if (std::getenv("VG_DBG_ART_UI")) {
        for (const auto& kv : title_parts_) {
            const UiPart& p = kv.second;
            log_line("title part: " + p.name + " file=" + p.file + " com=" + p.com + " exec=" + p.exec + " rect=" +
                     std::to_string(p.x) + "," + std::to_string(p.y) + "," + std::to_string(p.w) + "," +
                     std::to_string(p.h) + " clip=" + (p.has_clip ? "1" : "0"));
        }
        std::string pgs;
        for (const auto& kv : pages_) pgs += kv.first + "(" + std::to_string(kv.second.size()) + ") ";
        log_line("ui pages: " + pgs);
        for (const auto& kv : adv_parts_) {
            const UiPart& p = kv.second;
            log_line("adv part: " + p.name + " file=" + p.file + " com=" + p.com + " exec=" + p.exec + " p1=" + p.p1 +
                     " rect=" + std::to_string(p.x) + "," + std::to_string(p.y) + "," + std::to_string(p.w) + "," +
                     std::to_string(p.h));
        }
    }
}

void ArtemisEngine::start_game_from_title() {
    title_active_ = false;
    title_hover_.clear();
    title_extra_ = false;
    ui_overlay_ = 0;
    stop_bgm();
    bg_layers_.clear();
    fg_list_.clear();
    history_.clear();
    hist_scroll_ = 0;
    msg_visible_ = true;
    std::string serr;
    if (!load_script("script/gamestart.ast", &serr)) {
        log_line("title: start failed -> script/gamestart.ast (" + serr + ")");
        return;
    }
    pc_ = 0;
    waiting_ = false;
    wait_ms_ = 0;
    finished_ = false;
    text_index_ = 0;
    stats_.title = title_;
    stats_.script = cur_script_;
    log_line("title: start -> script/gamestart.ast frame " + std::to_string(frame_no_));
}

void ArtemisEngine::start_bgm(const std::string& name) {
    if (name.empty()) return;
    std::string stem = name;
    for (const char* suf : {".ogg", ".OGG"}) {
        size_t sl = std::strlen(suf);
        if (stem.size() > sl && stem.compare(stem.size() - sl, sl, suf) == 0) stem.resize(stem.size() - sl);
    }
    if (stem == bgm_name_ && bgm_playing_) return;
    std::vector<uint8_t> raw;
    if (!pfs_read("sound/bgm/" + stem + ".ogg", raw) && !pfs_read("sound/bgm/" + stem, raw)) {
        log_line("bgm missing: " + name);
        return;
    }
    OggPcm pcm;
    if (!decode_ogg(raw.data(), raw.size(), pcm) || pcm.frames() == 0) {
        log_line("bgm decode fail: " + name);
        return;
    }
    bgm_pcm_ = std::move(pcm);
    bgm_pos_ = 0;
    bgm_playing_ = true;
    bgm_loop_ = true;
    bgm_name_ = stem;
    log_line("bgm: " + stem + " (" + std::to_string(raw.size()) + " bytes, " + std::to_string(bgm_pcm_.sample_rate) +
             "Hz " + std::to_string(bgm_pcm_.channels) + "ch " + std::to_string(bgm_pcm_.frames()) + " frames)");
}

void ArtemisEngine::stop_bgm() {
    if (bgm_playing_) log_line("bgm stop: " + bgm_name_ + " frame " + std::to_string(frame_no_));
    bgm_playing_ = false;
    bgm_name_.clear();
    bgm_pcm_ = OggPcm{};
    bgm_pos_ = 0;
}

void ArtemisEngine::play_voice_file(const std::string& file, bool is_se, const std::string& ch, bool loop) {
    if (file.empty()) return;
    std::string stem = file;
    for (const char* suf : {".ogg", ".OGG"}) {
        size_t sl = std::strlen(suf);
        if (stem.size() > sl && stem.compare(stem.size() - sl, sl, suf) == 0) stem.resize(stem.size() - sl);
    }
    std::vector<std::string> cands;
    if (is_se) {
        cands.push_back("sound/se/" + stem + ".ogg");
        if (!ch.empty()) cands.push_back("sound/vo/" + ch + "/" + stem + ".ogg");
    } else {
        if (!ch.empty()) cands.push_back("sound/vo/" + ch + "/" + stem + ".ogg");
        cands.push_back("sound/vo/" + stem + ".ogg");
        cands.push_back("sound/se/" + stem + ".ogg");
    }
    for (const auto& path : cands) {
        std::vector<uint8_t> raw;
        if (!pfs_read(path, raw)) continue;
        OggPcm pcm;
        if (!decode_ogg(raw.data(), raw.size(), pcm) || pcm.frames() == 0) {
            log_line("vo decode fail: " + path);
            return;
        }
        voice_pcm_ = std::move(pcm);
        voice_pos_ = 0;
        voice_playing_ = true;
        voice_loop_ = loop;
        voice_name_ = path;
        log_line(std::string(is_se ? "se: " : "vo: ") + path + " (" + std::to_string(raw.size()) + " bytes, " +
                 std::to_string(voice_pcm_.sample_rate) + "Hz, " + std::to_string(voice_pcm_.frames()) + " frames)" +
                 (loop ? " loop" : ""));
        return;
    }
    log_line("vo missing: " + file + " ch=" + ch + " se=" + (is_se ? "1" : "0"));
}

void ArtemisEngine::pump_audio(AudioChunk& audio) {
    audio = AudioChunk{};
    bool use_bgm = bgm_playing_ && bgm_pcm_.frames() > 0;
    bool use_v = voice_playing_ && voice_pcm_.frames() > 0;
    if (!use_bgm && !use_v) return;
    int rate = use_bgm ? (bgm_pcm_.sample_rate > 0 ? bgm_pcm_.sample_rate : 44100)
                       : (voice_pcm_.sample_rate > 0 ? voice_pcm_.sample_rate : 44100);
    size_t nframes = (size_t)rate * 16 / 1000;
    audio.sample_rate = rate;
    audio.channels = 2;
    audio.pcm.assign(nframes * 2, 0);
    const double master = cfg_get("master") / 100.0;
    if (use_bgm) {
        size_t total = bgm_pcm_.frames();
        int ch = bgm_pcm_.channels > 0 ? bgm_pcm_.channels : 1;
        double step = (double)(bgm_pcm_.sample_rate > 0 ? bgm_pcm_.sample_rate : rate) / (double)rate;
        double dp = (double)bgm_pos_;
        const double g = master * cfg_get("bgm") / 100.0;
        for (size_t i = 0; i < nframes; ++i) {
            size_t idx = (size_t)dp;
            if (idx >= total) { idx %= total; dp = (double)idx; }
            const int16_t* s = &bgm_pcm_.pcm[idx * (size_t)ch];
            int l = (int)std::lround(s[0] * g), r = (int)std::lround((ch > 1 ? s[1] : s[0]) * g);
            int a = audio.pcm[i * 2] + l, b = audio.pcm[i * 2 + 1] + r;
            audio.pcm[i * 2] = (int16_t)std::clamp(a, -32768, 32767);
            audio.pcm[i * 2 + 1] = (int16_t)std::clamp(b, -32768, 32767);
            dp += step;
        }
        bgm_pos_ = total ? ((size_t)dp % total) : 0;
    }
    if (use_v) {
        size_t total = voice_pcm_.frames();
        int ch = voice_pcm_.channels > 0 ? voice_pcm_.channels : 1;
        double step = (double)(voice_pcm_.sample_rate > 0 ? voice_pcm_.sample_rate : rate) / (double)rate;
        double dp = (double)voice_pos_;
        const double g = master * cfg_get("voice") / 100.0;
        for (size_t i = 0; i < nframes; ++i) {
            size_t idx = (size_t)dp;
            if (idx >= total) {
                if (voice_loop_) { idx %= total; dp = (double)idx; }
                else { voice_playing_ = false; voice_pos_ = total; break; }
            }
            const int16_t* s = &voice_pcm_.pcm[idx * (size_t)ch];
            int l = (int)std::lround(s[0] * g), r = (int)std::lround((ch > 1 ? s[1] : s[0]) * g);
            int a = audio.pcm[i * 2] + l, b = audio.pcm[i * 2 + 1] + r;
            audio.pcm[i * 2] = (int16_t)std::clamp(a, -32768, 32767);
            audio.pcm[i * 2 + 1] = (int16_t)std::clamp(b, -32768, 32767);
            dp += step;
        }
        if (voice_playing_ && total) voice_pos_ = ((size_t)dp % total);
    }
}

bool ArtemisEngine::image_with_pos(const std::string& stem, Image& img, int& px, int& py) {
    static const char* exts[] = {"", ".png", ".jpg", ".jpeg", ".webp"};
    for (const char* ext : exts) {
        std::vector<uint8_t> b;
        if (!pfs_read(stem + ext, b)) continue;
        Image out;
        std::string e;
        if (!decode_image_auto(b.data(), b.size(), out, &e) || out.width <= 0) {
            out = Image{};
            if (!art_png16_decode(b.data(), b.size(), out) || out.width <= 0) continue;
        }
        px = 0; py = 0;
        art_png_pos(b.data(), b.size(), px, py);
        img = std::move(out);
        return true;
    }
    return false;
}

void ArtemisEngine::update_bg_layers(int ms) {
    for (auto it = bg_layers_.begin(); it != bg_layers_.end();) {
        BgLayer& L = it->second;
        if (L.moving) {
            L.move_acc += ms;
            double p = L.move_ms > 0 ? std::clamp((double)L.move_acc / (double)L.move_ms, 0.0, 1.0) : 1.0;
            L.cx = (int)std::lround(L.ox + (L.tx - L.ox) * p);
            L.cy = (int)std::lround(L.oy + (L.ty - L.oy) * p);
            if (p >= 1.0) L.moving = false;
        }
        if (L.fading_out) {
            L.fade_acc += ms;
            double p = L.fade_ms > 0 ? std::clamp((double)L.fade_acc / (double)L.fade_ms, 0.0, 1.0) : 1.0;
            L.alpha = (int)std::lround(255.0 * (1.0 - p));
            if (p >= 1.0) { it = bg_layers_.erase(it); continue; }
        }
        ++it;
    }
    for (auto& sp : fg_list_) {
        if (sp.fade_ms > 0 && sp.alpha < 255) {
            sp.fade_acc += ms;
            sp.alpha = (int)std::min(255, sp.fade_acc * 255 / sp.fade_ms);
        }
    }
}

bool ArtemisEngine::load_bg_new(const Cmd& c) {
    const LuaVal* fv = c.params.get("file");
    if (!fv || fv->type != LuaVal::Str || fv->s.empty()) return false;
    std::string file = fv->s;
    std::string stem;
    if (file == "black") stem = init_black_;
    else if (file == "white") stem = init_white_;
    else {
        std::string base = ":bg/";
        if (const LuaVal* pv = c.params.get("path")) if (pv->type == LuaVal::Str && !pv->s.empty()) base = pv->s;
        if (!base.empty() && base.front() == ':') base.erase(base.begin());
        if (base.compare(0, 6, "image/") != 0) base = "image/" + base;
        if (!base.empty() && base.back() != '/') base.push_back('/');
        stem = base + file;
    }
    if (!stem.empty() && stem.front() == ':') {
        stem.erase(stem.begin());
        if (stem.compare(0, 3, "bg/") == 0 || stem.compare(0, 3, "ev/") == 0 || stem.compare(0, 3, "cg/") == 0)
            stem = "image/" + stem;
    }
    int idv = art_ival(c.params.get("id"), 0);
    int lv = art_ival(c.params.get("lv"), 0);
    // 动画背景（movie=1 / path :ani/ 或 :anime/）：Ogg Theora
    const LuaVal* mv = c.params.get("movie");
    if (art_ival(mv, 0) != 0) {
        log_line("bg movie: " + file + " (path=" + stem + ") frame " + std::to_string(frame_no_));
        // 尝试用 ogv 解码首帧作为当前层图像
        std::string ogv = stem;
        {
            size_t ap = ogv.find("image/ani/");
            if (ap != std::string::npos) ogv.replace(ap, 10, "image/anime/");
        }
        if (ogv.find(".ogv") == std::string::npos) ogv += ".ogv";
        std::vector<uint8_t> raw;
        if (pfs_read(ogv, raw)) {
            std::unique_ptr<OgvVideoFile> dec(new OgvVideoFile());
            std::string verr;
            if (dec->open(raw, &verr)) {
                anime_dec_ = std::move(dec);
                anime_ms_ = 0; anime_ended_ = false; anime_active_ = true;
                ipt_frames_.clear(); ipt_index_ = 0;
                const LuaVal* lv2 = c.params.get("loop");
                anime_loop_ = !lv2 || lv2->integer() != 0;
                anime_name_ = file;
                double fps = anime_dec_->fps();
                anime_frame_ms_ = std::max(1, (int)(1000.0 / (fps > 1.0 ? fps : 30.0) + 0.5));
                if (anime_dec_->decode_next()) grab_anime_frame();
                log_line("anime: " + file + ".ogv (" + std::to_string(raw.size()) + " bytes, " + std::to_string(anime_dec_->width()) + "x" + std::to_string(anime_dec_->height()) + " " + std::to_string((int)(fps + 0.5)) + "fps, frame " + std::to_string(frame_no_) + ")");
                ++stats_.images_loaded;
                has_bg_ = true;
                return true;
            }
        }
        log_line("anime missing/decode fail: " + ogv);
        return false;
    }
    // 静态背景替换正在播放的动画过场
    if (anime_active_) { anime_active_ = false; anime_ended_ = false; anime_dec_.reset(); anime_img_ = Image{}; }
    Image img;
    int posx = 0, posy = 0;
    if (!image_with_pos(stem, img, posx, posy)) {
        ++stats_.images_failed;
        log_line("bg missing: " + stem);
        return false;
    }
    BgLayer L;
    L.id = idv;
    L.lv = lv;
    L.stem = stem;
    L.img = std::move(img);
    L.ax = art_ival(c.params.get("ax"), logical_w_ / 2);
    L.ay = art_ival(c.params.get("ay"), logical_h_ / 2);
    L.zoom = art_ival(c.params.get("zoom"), 100);
    L.cx = art_ival(c.params.get("x"), 0);
    L.cy = art_ival(c.params.get("y"), 0);
    L.ox = L.cx; L.oy = L.cy;
    L.tx = L.cx; L.ty = L.cy;
    const LuaVal* x2 = c.params.get("x2");
    const LuaVal* y2 = c.params.get("y2");
    if (x2 || y2) {
        L.has_target = true;
        if (x2) L.tx = art_ival(x2, L.cx);
        if (y2) L.ty = art_ival(y2, L.cy);
        int ms = art_ival(c.params.get("speed"), art_ival(c.params.get("time"), 1000));
        L.move_ms = std::max(1, ms);
        L.move_acc = 0;
        L.moving = ms > 0;
    }
    if (const LuaVal* av = c.params.get("alpha")) L.alpha = std::clamp(art_ival(av, 255), 0, 255);
    else if (const LuaVal* av2 = c.params.get("a")) L.alpha = std::clamp(art_ival(av2, 255), 0, 255);
    bg_layers_[idv] = std::move(L);
    has_bg_ = true;
    ++stats_.images_loaded;
    if (c.params.get("set")) ++stats_.events;
    return true;
}

// 新版立绘构建：主体（尊重 conf.hadaka：hide02/hide01 替换常服主体）+ face + ex01..ex04 差分 + hide01/02 缓存；
// PNG comment "pos,x,y" 给出各自画面绝对坐标。parts 保存原始文件名，供存档重建/切换服装重载。
bool ArtemisEngine::make_fg_sprite(const std::string& dir, const std::string& file,
                                   const std::map<std::string, std::string>& parts, int fade_ms, FgSprite& sp) {
    std::string body_file = file;
    int hk = cfg_get("hadaka");
    if (hk > 0) {
        auto hit = parts.find(hk >= 2 ? "hide02" : "hide01");
        if (hit != parts.end() && !hit->second.empty()) body_file = hit->second;
    }
    sp.dir = dir;
    sp.file = file;
    sp.parts = parts;
    sp.body = Image{};
    sp.bx = sp.by = 0;
    sp.has_body = false;
    if (!image_with_pos(dir + body_file, sp.body, sp.bx, sp.by)) {
        ++stats_.images_failed;
        log_line("fg missing: " + dir + body_file);
        return false;
    }
    sp.has_body = true;
    auto pv = [&](const char* k) -> std::string {
        auto it = parts.find(k);
        return it == parts.end() ? std::string() : it->second;
    };
    sp.face = Image{}; sp.fx = sp.fy = 0; sp.has_face = false;
    std::string fv = pv("face");
    if (!fv.empty()) {
        Image fi; int fx = 0, fy = 0;
        if (image_with_pos(dir + fv, fi, fx, fy)) {
            sp.face = std::move(fi); sp.fx = fx; sp.fy = fy; sp.has_face = true;
            ++stats_.faces; ++stats_.images_loaded;
        }
    }
    sp.ex01 = Image{}; sp.ex_x = sp.ex_y = 0; sp.has_ex01 = false;
    for (int i = 0; i < 4; ++i) { sp.ex[i] = Image{}; sp.exx[i] = sp.exy[i] = 0; sp.has_ex[i] = false; }
    std::string e1 = pv("ex01");
    if (!e1.empty()) {
        Image ei; int ex = 0, ey = 0;
        if (image_with_pos(dir + e1, ei, ex, ey)) {
            sp.ex01 = std::move(ei); sp.ex_x = ex; sp.ex_y = ey; sp.has_ex01 = true;
            ++stats_.images_loaded;
        }
    }
    static const char* kExKeys[3] = {"ex02", "ex03", "ex04"};
    for (int i = 0; i < 3; ++i) {
        std::string ek = pv(kExKeys[i]);
        if (ek.empty()) continue;
        Image ei; int ex = 0, ey = 0;
        if (image_with_pos(dir + ek, ei, ex, ey)) {
            sp.ex[i + 1] = std::move(ei); sp.exx[i + 1] = ex; sp.exy[i + 1] = ey; sp.has_ex[i + 1] = true;
            ++stats_.images_loaded;
        }
    }
    sp.fade_ms = fade_ms > 0 ? fade_ms : 0;
    sp.fade_acc = 0;
    if (fade_ms > 0) sp.alpha = 0; else sp.alpha = 255;
    return true;
}

void ArtemisEngine::reload_fg_hadaka() {
    for (auto& sp : fg_list_) {
        if (sp.file.empty() || sp.dir.empty()) continue;
        int old_alpha = sp.alpha;
        bool was_fading = sp.fade_ms > 0 && sp.alpha < 255;
        FgSprite ns;
        ns.ch = sp.ch;
        if (make_fg_sprite(sp.dir, sp.file, sp.parts, 0, ns)) {
            ns.alpha = old_alpha;
            if (was_fading) { ns.fade_ms = sp.fade_ms; ns.fade_acc = sp.fade_acc; }
            sp = std::move(ns);
        }
    }
    log_line("hadaka: reload fg sprites (" + std::to_string(fg_list_.size()) + ") cfg=" + std::to_string(cfg_get("hadaka")) +
             " frame " + std::to_string(frame_no_));
    if (mw_face_img_.width > 0) { mw_face_img_ = Image{}; mw_face_key_.clear(); }
}

bool ArtemisEngine::load_fg_new(const Cmd& c) {
    int mode = art_ival(c.params.get("mode"), 3);
    std::string ch = art_sval(c.params.get("ch"));
    const LuaVal* fv = c.params.get("file");
    auto erase_ch = [&](const std::string& k) {
        for (auto it = fg_list_.begin(); it != fg_list_.end();) {
            if (it->ch == k) it = fg_list_.erase(it);
            else ++it;
        }
    };
    if (mode == -2) { fg_list_.clear(); return true; }
    if (mode == -1) {
        if (!ch.empty()) erase_ch(ch);
        else fg_list_.clear();
        return true;
    }
    if (!fv || fv->type != LuaVal::Str || fv->s.empty()) return false;
    std::string stem = image_path(c);
    if (stem.empty()) return false;
    size_t slash = stem.find_last_of("/\\");
    std::string dir = slash == std::string::npos ? std::string() : stem.substr(0, slash + 1);
    std::map<std::string, std::string> parts;
    static const char* kPartKeys[] = {"face", "ex01", "ex02", "ex03", "ex04", "hide01", "hide02"};
    for (const char* k : kPartKeys) {
        const LuaVal* v = c.params.get(k);
        if (v && v->type == LuaVal::Str && !v->s.empty()) parts[k] = v->s;
    }
    int ms = art_ival(c.params.get("time"), 0);
    FgSprite sp;
    sp.ch = ch;
    if (!make_fg_sprite(dir, fv->s, parts, ms, sp)) {
        log_line("fg missing: " + stem);
        return false;
    }
    if (!ch.empty()) erase_ch(ch);
    fg_list_.push_back(std::move(sp));
    ++stats_.images_loaded;
    return true;
}

void ArtemisEngine::render_title_new(Frame& frame) {
    surf_.clear(0, 0, 0, 255);
    if (const UiPart* bg = ui_part(title_parts_, "bg")) draw_ui_part(*bg);
    // 主页：START(开始游戏) LOAD(读取存档) CONFIG(环境设置) GALLERY(鉴赏=EXTRA) EXIT(结束游戏)
    // 第二页(GALLERY)：extra01 GRAPHIC(CG鉴赏) extra02 SCENE(场景鉴赏) extra03 MUSIC(音乐鉴赏) extra04 BACK(返回)
    static const char* kMain[] = {"bt_start", "bt_load", "bt_config", "bt_extra", "bt_exit"};
    static const char* kExtra[] = {"extra01", "extra02", "extra03", "extra04"};
    const char* const* order = title_extra_ ? kExtra : kMain;
    size_t norder = title_extra_ ? 4 : 5;
    for (size_t i = 0; i < norder; ++i) {
        const UiPart* p = ui_part(title_parts_, order[i]);
        if (!p) continue;
        std::string nm = order[i];
        if (!title_press_.empty() && title_press_ == nm && p->state_c.valid) draw_ui_part_clip(*p, p->state_c);
        else if (!title_hover_.empty() && title_hover_ == nm && p->state_a.valid) draw_ui_part_clip(*p, p->state_a);
        else draw_ui_part(*p);
    }
    stats_.width = width_;
    stats_.height = height_;
    surf_.to_frame(frame);
}

void ArtemisEngine::render_new(Frame& frame) {
    if (title_active_) {
        ++title_frames_;
        render_title_new(frame);
        if (ui_overlay_ != 0) {
            draw_new_overlay(frame);
            surf_.to_frame(frame);
        }
        return;
    }
    surf_.clear(0, 0, 0, 255);
    stats_.width = width_;
    stats_.height = height_;
    if (brand_active_ && brand_img_.width > 0) {
        surf_.blit_bgra_scaled(brand_img_, 0, 0, width_, height_);
        surf_.to_frame(frame);
        return;
    }
    if (movie_playing_) {
        draw_movie();
        surf_.to_frame(frame);
        return;
    }
    double sx = (double)width_ / (logical_w_ > 0 ? logical_w_ : width_);
    double sy = (double)height_ / (logical_h_ > 0 ? logical_h_ : height_);
    if (anime_active_ && anime_img_.width > 0 && anime_img_.height > 0) {
        surf_.blit_bgra_scaled(anime_img_, 0, 0, width_, height_);
    } else {
        // 背景/CG 分层（lv,id 升序）
        std::vector<const BgLayer*> order;
        order.reserve(bg_layers_.size());
        for (const auto& kv : bg_layers_) order.push_back(&kv.second);
        std::sort(order.begin(), order.end(), [](const BgLayer* a, const BgLayer* b) {
            return a->lv != b->lv ? a->lv < b->lv : a->id < b->id;
        });
        for (const BgLayer* L : order) {
            if (L->img.width <= 0 || L->img.height <= 0 || L->alpha <= 0) continue;
            double sc = L->zoom / 100.0;
            double left = L->cx + L->ax * (1.0 - sc);
            double top = L->cy + L->ay * (1.0 - sc);
            int dw = std::max(1, (int)std::lround(L->img.width * sc * sx));
            int dh = std::max(1, (int)std::lround(L->img.height * sc * sy));
            int dx = (int)std::lround(left * sx);
            int dy = (int)std::lround(top * sy);
            surf_.blit_bgra_scaled(L->img, dx, dy, dw, dh, (uint8_t)std::clamp(L->alpha, 0, 255));
        }
    }
    // 立绘（PNG comment 绝对坐标 + 独立脸部差分）
    for (const auto& sp : fg_list_) {
        uint8_t a = (uint8_t)std::clamp(sp.alpha, 0, 255);
        if (sp.has_body) {
            int dx = (int)std::lround(sp.bx * sx), dy = (int)std::lround(sp.by * sy);
            int dw = std::max(1, (int)std::lround(sp.body.width * sx)), dh = std::max(1, (int)std::lround(sp.body.height * sy));
            surf_.blit_bgra_scaled(sp.body, dx, dy, dw, dh, a);
        }
        if (sp.has_face) {
            int dx = (int)std::lround(sp.fx * sx), dy = (int)std::lround(sp.fy * sy);
            int dw = std::max(1, (int)std::lround(sp.face.width * sx)), dh = std::max(1, (int)std::lround(sp.face.height * sy));
            surf_.blit_bgra_scaled(sp.face, dx, dy, dw, dh, a);
        }
        if (sp.has_ex01) {
            int dx = (int)std::lround(sp.ex_x * sx), dy = (int)std::lround(sp.ex_y * sy);
            int dw = std::max(1, (int)std::lround(sp.ex01.width * sx)), dh = std::max(1, (int)std::lround(sp.ex01.height * sy));
            surf_.blit_bgra_scaled(sp.ex01, dx, dy, dw, dh, a);
        }
        for (int ei = 1; ei < 4; ++ei) {
            if (!sp.has_ex[ei]) continue;
            int dx = (int)std::lround(sp.exx[ei] * sx), dy = (int)std::lround(sp.exy[ei] * sy);
            int dw = std::max(1, (int)std::lround(sp.ex[ei].width * sx)), dh = std::max(1, (int)std::lround(sp.ex[ei].height * sy));
            surf_.blit_bgra_scaled(sp.ex[ei], dx, dy, dw, dh, a);
        }
    }
    if (!colortone_.empty()) surf_.fill_rect(0, 0, width_, height_, 240, 200, 140, 55);
    // 消息窗（新版 csv.mw：bg01 底条 + bgbg 主窗 + auto/skip + adv 按钮 + 文字 + glyph）
    if (msg_visible_) {
        if (const UiPart* p = ui_part(mw_parts_, "bg01")) draw_ui_part(*p);
        if (const UiPart* p = ui_part(mw_parts_, "bgbg")) draw_ui_part(*p);
        {
            const UiPart* auto_p = ui_part(mw_parts_, "auto");
            const UiPart* skip_p = ui_part(mw_parts_, "skip");
            if (auto_p && skip_p) {
                if (auto_mode_) {
                    draw_ui_part(*auto_p);
                } else if (skip_mode_) {
                    draw_ui_part(*skip_p);
                } else if (auto_p->y == skip_p->y && auto_p->cx == skip_p->cx) {
                    // 虜ノ鎖：AUTO/SKIP 共用同一按钮位（表内 auto/skip 是 ON 态图集条带），普通态显示 SKIP
                    draw_ui_part(*skip_p);
                } else {
                    // 虜ノ旋律：表 clip 是 ON 态（y=512），普通态在上一行（y=432）且左右互换
                    UiPart a = *auto_p, sk = *skip_p;
                    a.cx = 320; a.cy = 432;
                    sk.cx = 480; sk.cy = 432;
                    draw_ui_part(a);
                    draw_ui_part(sk);
                }
            }
        }
        static const char* kAdvNew[] = {"bt_save", "bt_load", "bt_qsave", "bt_qload", "bt_menu"};
        for (const char* k : kAdvNew) {
            const UiPart* p = ui_part(adv_parts_, k);
            if (!p) continue;
            std::string nm = k;
            if (!press_part_.empty() && press_part_ == nm && p->state_c.valid) draw_ui_part_clip(*p, p->state_c);
            else if (!hover_part_.empty() && hover_part_ == nm && p->state_a.valid) draw_ui_part_clip(*p, p->state_a);
            else draw_ui_part(*p);
        }
        UiFont nf, af;
        if (auto it = fonts_.find("name01"); it != fonts_.end()) nf = it->second;
        if (auto it = fonts_.find("adv01"); it != fonts_.end()) af = it->second;
        if (!cur_name_.empty()) draw_outlined_text(cur_name_, nf, 1);
        draw_outlined_text(cur_text_, af, 3);
        if (waiting_) {
            const UiPart* g = ui_part(mw_parts_, "glyph01");
            if (g && g->w > 0 && g->h > 0) {
                UiPart gp = *g;
                gp.cx = g->w * (glyph_frame_ % std::max(1, glyph_frames_));
                gp.cy = 0;
                gp.cw = g->w;
                gp.ch = g->h;
                gp.has_clip = true;
                draw_ui_part(gp);
            }
        }
    }
    if (!select_options_.empty()) draw_select_ui();
    if (flash_frames_) {
        surf_.fill_rect(0, 0, width_, height_, 255, 255, 255, 55 * flash_frames_);
        --flash_frames_;
    }
    if (ui_overlay_ != 0) draw_new_overlay(frame);
    surf_.to_frame(frame);
}

// ============================================================================
// 新版 UI 覆盖层：设置（config）/ 存读档（save/load）/ 履历（backlog）/ 菜单（menu）/
// 是/否确认（yesno）/ Extra 鉴赏（GALLERY）
// ============================================================================
namespace {
void sv_w32(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back((uint8_t)(v & 0xff)); b.push_back((uint8_t)((v >> 8) & 0xff));
    b.push_back((uint8_t)((v >> 16) & 0xff)); b.push_back((uint8_t)((v >> 24) & 0xff));
}
void sv_wstr(std::vector<uint8_t>& b, const std::string& s) {
    sv_w32(b, (uint32_t)s.size());
    b.insert(b.end(), s.begin(), s.end());
}
bool sv_r32(const std::vector<uint8_t>& b, size_t& p, uint32_t& v) {
    if (p + 4 > b.size()) return false;
    v = (uint32_t)b[p] | ((uint32_t)b[p + 1] << 8) | ((uint32_t)b[p + 2] << 16) | ((uint32_t)b[p + 3] << 24);
    p += 4;
    return true;
}
bool sv_rstr(const std::vector<uint8_t>& b, size_t& p, std::string& s) {
    uint32_t n = 0;
    if (!sv_r32(b, p, n)) return false;
    if ((size_t)n > b.size() - p) return false;
    s.assign((const char*)b.data() + p, n);
    p += n;
    return true;
}
const char kSaveMagic[8] = {'V', 'G', 'A', 'S', '1', 0, 0, 0};
std::string sv_slot_path(const std::string& dir, int slot) {
    char b[64];
    std::snprintf(b, sizeof(b), "/save%04d.dat", slot);
    return dir + b;
}
// 头部：magic(8) + meta(str) + 缩略图 w,h,u32 + w*h*4 RGBA
bool sv_read_header(const std::vector<uint8_t>& buf, std::string& meta, int& tw, int& th, size_t& thumb_off,
                    size_t& state_off) {
    if (buf.size() < 8 || std::memcmp(buf.data(), kSaveMagic, 8) != 0) return false;
    size_t p = 8;
    if (!sv_rstr(buf, p, meta)) return false;
    uint32_t w = 0, h = 0;
    if (!sv_r32(buf, p, w) || !sv_r32(buf, p, h)) return false;
    tw = (int)w; th = (int)h; thumb_off = p;
    if (w > 4096 || h > 4096 || (uint64_t)w * h * 4 > buf.size() - p) return false;
    p += (size_t)w * h * 4;
    state_off = p;
    return true;
}
std::string sv_trunc_utf8(const std::string& s, size_t n) {
    if (s.size() <= n) return s;
    size_t k = n;
    while (k > 0 && ((unsigned char)s[k] & 0xC0) == 0x80) --k;
    return s.substr(0, k);
}
std::vector<std::string> sv_split_lines(const std::string& s) {
    std::vector<std::string> out;
    size_t p = 0;
    while (p <= s.size()) {
        size_t q = s.find('\n', p);
        out.push_back(s.substr(p, q == std::string::npos ? std::string::npos : q - p));
        if (q == std::string::npos) break;
        p = q + 1;
    }
    return out;
}
}  // namespace

int ArtemisEngine::cfg_get(const std::string& k) const {
    auto it = cfg_.find(k);
    return it == cfg_.end() ? 100 : it->second;
}

void ArtemisEngine::cfg_set(const std::string& k, int v) {
    cfg_[k] = v;
    if (k == "hadaka") reload_fg_hadaka();
}

void ArtemisEngine::cfg_reset() {
    cfg_["effect"] = 1;
    cfg_["asicon"] = 0;
    cfg_["dlg_all"] = 1;
    cfg_["hadaka"] = 0;
    cfg_["mspeed"] = 50;
    cfg_["mw_alpha"] = 50;
    cfg_["mw_aread"] = 1;
    cfg_["messkip"] = 0;
    cfg_["autostop"] = 0;
    cfg_["reskip"] = 0;
    cfg_["reauto"] = 0;
    for (const char* k : {"master", "bgm", "se", "sysse", "movie", "voice", "sysvo", "lvo", "bgmvo", "mio", "rin",
                          "yui", "kon", "sio", "mob"})
        cfg_[k] = 100;
}

const ArtemisEngine::UiFont& ArtemisEngine::font_or(const std::string& key, int def_size, uint32_t color) {
    auto it = fonts_.find(key);
    if (it != fonts_.end()) return it->second;
    static UiFont f;
    f = UiFont{};
    f.size = def_size;
    f.color = color;
    f.outline_on = true;
    f.shadow_on = true;
    return f;
}

void ArtemisEngine::draw_text_at(const std::string& text, const UiFont& f, int x, int y, int w, int max_lines,
                                 const char* font_key) {
    if (text.empty()) return;
    UiFont t = f;
    if (font_key) {
        auto it = fonts_.find(font_key);
        if (it != fonts_.end()) t = it->second;
    }
    t.left = x;
    t.top = y;
    t.width = w;
    draw_outlined_text(text, t, max_lines);
}

void ArtemisEngine::draw_part_state(const UiPart& p, const std::string& key, bool selected, bool toggle_sel) {
    (void)toggle_sel;
    if (selected && p.state_c.valid) { draw_ui_part_clip(p, p.state_c); return; }
    if (!overlay_press_.empty() && overlay_press_ == key && p.state_c.valid) { draw_ui_part_clip(p, p.state_c); return; }
    if (!overlay_hover_.empty() && overlay_hover_ == key && p.state_a.valid) { draw_ui_part_clip(p, p.state_a); return; }
    draw_ui_part(p);
}

const ArtemisEngine::UiPart* ArtemisEngine::hit_page_part(const std::map<std::string, UiPart>& parts, int x, int y,
                                                          bool clickable_only) const {
    double sx = (double)width_ / design_w_, sy = (double)height_ / design_h_;
    for (const auto& kv : parts) {
        const UiPart& p = kv.second;
        if (p.w <= 0 || p.h <= 0) continue;
        if (clickable_only) {
            if (p.com == "obj" || p.com == "objb" || p.com == "key" || p.com == "repeat") continue;
            bool clickable = !p.exec.empty() || p.com == "toggle" || p.com == "xslider" || p.com == "yslider" ||
                             p.com == "single" || p.com == "btn";
            if (!clickable) continue;
        }
        int px = (int)(p.x * sx), py = (int)(p.y * sy), pw = (int)(p.w * sx), ph = (int)(p.h * sy);
        if (x >= px && x < px + pw && y >= py && y < py + ph) return &p;
    }
    return nullptr;
}

const ArtemisEngine::UiPart* ArtemisEngine::overlay_hit(int x, int y) const {
    if (ui_overlay_ == 0) return nullptr;
    std::string tn;
    if (ui_overlay_ == 1) tn = "ui_load";
    else if (ui_overlay_ == 2) tn = "ui_save";
    else if (ui_overlay_ == 3) tn = "ui_config" + std::to_string(ui_page_);
    else if (ui_overlay_ == 4) tn = "ui_backlog";
    else if (ui_overlay_ == 5) tn = "ui_menu";
    else if (ui_overlay_ == 6) tn = "ui_yesno";
    else if (ui_overlay_ == 7) {
        if (extra_mode_ == 1) tn = "ui_cgmode";
        else if (extra_mode_ == 2) tn = "ui_scene";
        else tn = "ui_bgmmode";
    }
    auto pit = pages_.find(tn);
    if (pit == pages_.end()) return nullptr;
    return hit_page_part(pit->second, x, y, true);
}

void ArtemisEngine::open_overlay(int which, int param) {
    if (!new_style_) return;
    save_from_title_ = title_active_;
    overlay_hover_.clear();
    overlay_press_.clear();
    overlay_drag_ = false;
    title_press_.clear();
    ui_overlay_ = which;
    if (which == 1 || which == 2) {
        save_page_ = 1;
        save_cache_key_ = -1;
        has_pending_thumb_ = false;
        if (which == 2) { capture_thumb(pending_thumb_); has_pending_thumb_ = pending_thumb_.width > 0; }
        log_line(std::string("ui: open ") + (which == 1 ? "LOAD" : "SAVE") + " screen page=1 frame " +
                 std::to_string(frame_no_));
    } else if (which == 3) {
        ui_page_ = param > 0 ? param : 1;
        log_line("ui: open CONFIG screen page=" + std::to_string(ui_page_) + " frame " + std::to_string(frame_no_));
    } else if (which == 4) {
        int n = (int)history_.size();
        hist_scroll_ = n > 3 ? n - 3 : 0;
        log_line("ui: open BACKLOG entries=" + std::to_string(n) + " frame " + std::to_string(frame_no_));
    } else if (which == 5) {
        log_line("ui: open MENU frame " + std::to_string(frame_no_));
    } else if (which == 6) {
        log_line("ui: open YESNO \"" + yesno_msg_ + "\" frame " + std::to_string(frame_no_));
    } else if (which == 7) {
        extra_mode_ = param;
        extra_sel_ = 0;
        extra_page_ = 1;
        log_line("ui: open EXTRA mode=" + std::to_string(param) + " frame " + std::to_string(frame_no_));
    }
    if (std::getenv("VG_DBG_ART_UI") && ui_overlay_ != 0) {
        std::string tn;
        if (ui_overlay_ == 1) tn = "ui_load";
        else if (ui_overlay_ == 2) tn = "ui_save";
        else if (ui_overlay_ == 3) tn = "ui_config" + std::to_string(ui_page_);
        else if (ui_overlay_ == 4) tn = "ui_backlog";
        else if (ui_overlay_ == 5) tn = "ui_menu";
        else if (ui_overlay_ == 6) tn = "ui_yesno";
        else if (ui_overlay_ == 7) tn = extra_mode_ == 1 ? "ui_cgmode" : (extra_mode_ == 2 ? "ui_scene" : "ui_bgmmode");
        auto pit = pages_.find(tn);
        if (pit != pages_.end()) {
            for (const auto& kv : pit->second) {
                const UiPart& p = kv.second;
                log_line("ov part[" + tn + "]: " + p.name + " file=" + p.file + " com=" + p.com + " exec=" + p.exec +
                         " p1=" + p.p1 + " p2=" + p.p2 + " p3=" + p.p3 + " p4=" + p.p4 + " def=" + p.def +
                         " rect=" + std::to_string(p.x) + "," + std::to_string(p.y) + "," + std::to_string(p.w) + "," +
                         std::to_string(p.h));
            }
        }
    }
}

void ArtemisEngine::close_overlay() {
    if (ui_overlay_ == 0) return;
    log_line("ui: close overlay " + std::to_string(ui_overlay_) + " frame " + std::to_string(frame_no_));
    ui_overlay_ = 0;
    overlay_hover_.clear();
    overlay_press_.clear();
    overlay_drag_ = false;
    extra_mode_ = 0;
    yesno_action_ = 0;
}

void ArtemisEngine::after_overlay_action(int yesno_action) {
    if (yesno_action == 1) {
        log_line("action: exit game frame " + std::to_string(frame_no_));
        finished_ = true;
        ui_overlay_ = 0;
        title_active_ = false;
    } else if (yesno_action == 2) {
        log_line("action: return to title frame " + std::to_string(frame_no_));
        enter_title();
    }
}

void ArtemisEngine::handle_yesno_click(const UiPart* hp) {
    if (!hp) return;
    if (hp->name == "bt_yes") {
        int a = yesno_action_;
        yesno_action_ = 0;
        log_line("yesno: YES action=" + std::to_string(a) + " frame " + std::to_string(frame_no_));
        if (a == 1 || a == 2) after_overlay_action(a);
        else close_overlay();
    } else if (hp->name == "bt_no") {
        log_line("yesno: NO frame " + std::to_string(frame_no_));
        close_overlay();
    }
}

void ArtemisEngine::handle_overlay_input(int action, bool down) {
    if (!down) return;
    // ESC / 右键：关闭覆盖层（advkey: ui="EXIT"）
    if (action == 1) {
        if (ui_overlay_ == 6) { log_line("yesno: cancel (ESC) frame " + std::to_string(frame_no_)); close_overlay(); return; }
        close_overlay();
        return;
    }
    if (action == 2 || action == 3) {  // 滚轮/上下键
        int dir = action == 2 ? -1 : 1;
        if (ui_overlay_ == 4) {
            int n = (int)history_.size();
            int mx = n > 3 ? n - 3 : 0;
            hist_scroll_ = std::clamp(hist_scroll_ + dir, 0, mx);
            log_line("backlog scroll: " + std::to_string(hist_scroll_) + "/" + std::to_string(mx) + " frame " +
                     std::to_string(frame_no_));
            return;
        }
        if (ui_overlay_ == 6) {
            // 是/否：左/右或上/下切换由点击完成；这里将 action 3 视为否
            if (action == 3) { log_line("yesno: NO (key) frame " + std::to_string(frame_no_)); close_overlay(); }
            return;
        }
        log_line("overlay scroll ignored: action=" + std::to_string(action) + " frame " + std::to_string(frame_no_));
        return;
    }
    if (action != 0) return;
    const UiPart* hp = overlay_hit(pointer_x_, pointer_y_);
    if (!hp) {
        log_line("overlay click empty at (" + std::to_string(pointer_x_) + "," + std::to_string(pointer_y_) + ") frame " +
                 std::to_string(frame_no_));
        return;
    }
    overlay_press_ = hp->name;
    log_line("overlay press: " + hp->name + " exec=" + hp->exec + " p1=" + hp->p1 + " p2=" + hp->p2 + " p3=" + hp->p3 +
             " frame " + std::to_string(frame_no_));
    // ---- 是/否确认 ----
    if (ui_overlay_ == 6) {
        handle_yesno_click(hp);
        return;
    }
    // ---- 滑块：点击定位并开始拖动 ----
    if (hp->com == "xslider") {
        overlay_drag_ = true;
        int knob = std::max(1, std::atoi(hp->p2.c_str()));
        double sx = (double)width_ / design_w_;
        int px = (int)(hp->x * sx);
        int tw = std::max(1, (int)((hp->w - knob) * sx));
        int v = (int)std::lround((double)(pointer_x_ - px) * 100.0 / tw);
        v = std::clamp(v, 0, 100);
        cfg_set(hp->def, v);
        log_line("config slider: " + hp->def + "=" + std::to_string(v) + " frame " + std::to_string(frame_no_));
        return;
    }
    if (hp->exec == "close_ui") {
        close_overlay();
        return;
    }
    // ---- 设置界面 ----
    if (ui_overlay_ == 3) {
        if (hp->exec == "config_click") {
            if (hp->p1 == "page") {
                ui_page_ = std::clamp(std::atoi(hp->p2.c_str()), 1, 5);
                overlay_hover_.clear();
                log_line("config page -> " + std::to_string(ui_page_) + " frame " + std::to_string(frame_no_));
            } else if (hp->p1 == "reset") {
                cfg_reset();
                reload_fg_hadaka();
                log_line("config reset to defaults frame " + std::to_string(frame_no_));
            } else if (hp->p1 == "title") {
                yesno_msg_ = "要回到标题画面吗？";
                yesno_action_ = 2;
                ui_overlay_ = 6;
                log_line("config: confirm return to title frame " + std::to_string(frame_no_));
            } else if (hp->p1 == "exit") {
                yesno_msg_ = "要结束游戏吗？";
                yesno_action_ = 1;
                ui_overlay_ = 6;
                log_line("config: confirm exit frame " + std::to_string(frame_no_));
            }
        } else if (hp->exec == "config_toggle") {
            int v = std::atoi(hp->p1.c_str());
            bool hadaka_changed = hp->def == "hadaka" && cfg_get("hadaka") != v;
            cfg_set(hp->def, v);
            log_line("config toggle: " + hp->def + "=" + std::to_string(v) +
                     (hadaka_changed ? " (服装切换，已重载立绘)" : "") + " frame " + std::to_string(frame_no_));
        } else if (hp->com == "single") {
            int nv = cfg_get(hp->def) == 1 ? 0 : 1;
            cfg_set(hp->def, nv);
            log_line("config single: " + hp->def + "=" + std::to_string(nv) + " frame " + std::to_string(frame_no_));
        } else if (hp->exec == "conf_user_test") {
            log_line("config sample voice test: " + hp->p2 + " frame " + std::to_string(frame_no_));
        }
        return;
    }
    // ---- 存读档界面 ----
    if (ui_overlay_ == 1 || ui_overlay_ == 2) {
        bool load_mode = ui_overlay_ == 1;
        if (hp->exec == "save_click") {
            if (hp->p1 == "page") {
                save_page_ = std::clamp(std::atoi(hp->p2.c_str()), 1, 11);
                save_cache_key_ = -1;
                log_line("save/load page -> " + std::to_string(save_page_) + " frame " + std::to_string(frame_no_));
            } else if (hp->p1 == "change") {
                ui_overlay_ = hp->p2 == "load" ? 1 : 2;
                save_cache_key_ = -1;
                overlay_hover_.clear();
                log_line(std::string("save/load change mode -> ") + (ui_overlay_ == 1 ? "LOAD" : "SAVE") + " frame " +
                         std::to_string(frame_no_));
            } else if (hp->p1 == "title") {
                yesno_msg_ = "要回到标题画面吗？";
                yesno_action_ = 2;
                ui_overlay_ = 6;
                log_line("save/load: confirm return to title frame " + std::to_string(frame_no_));
            } else if (hp->p1 == "exit") {
                yesno_msg_ = "要结束游戏吗？";
                yesno_action_ = 1;
                ui_overlay_ = 6;
                log_line("save/load: confirm exit frame " + std::to_string(frame_no_));
            } else if (hp->name.compare(0, 7, "bt_save") == 0) {
                int n = std::atoi(hp->name.c_str() + 7);
                int slot = (save_page_ - 1) * 6 + n;
                if (load_mode) {
                    if (save_slot_load(slot)) {
                        log_line("load: slot " + std::to_string(slot) + " ok (from title=" + (save_from_title_ ? "1" : "0") + ")");
                        save_cache_key_ = -1;
                        ui_overlay_ = 0;
                        overlay_hover_.clear();
                        overlay_press_.clear();
                    } else {
                        log_line("load: slot " + std::to_string(slot) + " no data / failed");
                    }
                } else {
                    Frame th;
                    if (has_pending_thumb_) th = pending_thumb_; else capture_thumb(th);
                    bool ok = save_slot_write(slot, &th);
                    save_cache_key_ = -1;
                    log_line("save: slot " + std::to_string(slot) + (ok ? " ok" : " FAILED"));
                    if (ok) {
                        ui_overlay_ = 0;
                        overlay_hover_.clear();
                        overlay_press_.clear();
                    }
                }
            }
        }
        return;
    }
    // ---- 菜单 ----
    if (ui_overlay_ == 5) {
        if (hp->exec == "menu_click") {
            if (hp->p1 == "auto") {
                auto_mode_ = !auto_mode_;
                auto_click_ = auto_mode_;
                log_line(std::string("menu auto: ") + (auto_mode_ ? "ON" : "OFF"));
            } else if (hp->p1 == "skip") {
                skip_mode_ = !skip_mode_;
                log_line(std::string("menu skip: ") + (skip_mode_ ? "ON" : "OFF"));
            } else if (hp->p1 == "voice") {
                if (voice_pcm_.frames() > 0) {
                    voice_pos_ = 0;
                    voice_playing_ = true;
                    log_line("menu voice: replay " + voice_name_);
                } else {
                    log_line("menu voice: no voice data");
                }
            } else if (hp->p1 == "blog") {
                open_overlay(4);
            } else if (hp->p1 == "conf") {
                open_overlay(3);
            } else if (hp->p1 == "title") {
                yesno_msg_ = "要回到标题画面吗？";
                yesno_action_ = 2;
                ui_overlay_ = 6;
                log_line("menu: confirm return to title frame " + std::to_string(frame_no_));
            }
        }
        return;
    }
    // ---- 履历 ----
    if (ui_overlay_ == 4) {
        int n = (int)history_.size();
        int mx = n > 3 ? n - 3 : 0;
        if (hp->name == "bt_up") {
            hist_scroll_ = std::clamp(hist_scroll_ - 1, 0, mx);
            log_line("backlog up: " + std::to_string(hist_scroll_) + "/" + std::to_string(mx));
        } else if (hp->name == "bt_dw") {
            hist_scroll_ = std::clamp(hist_scroll_ + 1, 0, mx);
            log_line("backlog down: " + std::to_string(hist_scroll_) + "/" + std::to_string(mx));
        } else if (hp->exec == "log_click" && hp->p1 == "scroll") {
            int step = std::max(1, std::atoi(hp->p2.c_str()));
            int dir = std::atoi(hp->p3.c_str());
            hist_scroll_ = std::clamp(hist_scroll_ + dir * step, 0, mx);
        } else if (hp->name == "slider" || hp->exec == "slider_clickY") {
            // 点击滑轨跳转到对应位置
            int knob = std::max(1, std::atoi(hp->p2.c_str()));
            double sy = (double)height_ / design_h_;
            int py = (int)(hp->y * sy);
            int th = std::max(1, (int)((hp->h - knob) * sy));
            int v = (int)std::lround((double)(pointer_y_ - py) * 100.0 / th);
            v = std::clamp(v, 0, 100);
            hist_scroll_ = mx > 0 ? (mx * v + 50) / 100 : 0;
            log_line("backlog slider: " + std::to_string(hist_scroll_) + "/" + std::to_string(mx));
        }
        return;
    }
    // ---- EXTRA 鉴赏 ----
    if (ui_overlay_ == 7) {
        if (hp->name == "bt_ret" || hp->name == "bt_back" || hp->exec == "extra_exit" ||
            (hp->exec == "close_ui")) {
            close_overlay();
            return;
        }
        if (hp->exec == "extra_click") {
            if (hp->p1 == "extra") {
                int nm = hp->p2 == "cgmd" ? 1 : (hp->p2 == "scen" ? 2 : (hp->p2 == "bgmd" ? 3 : extra_mode_));
                extra_mode_ = nm;
                extra_page_ = 1;
                extra_sel_ = 0;
                overlay_hover_.clear();
                log_line("extra: switch to mode=" + std::to_string(nm) + " (" + hp->p2 + ") frame " + std::to_string(frame_no_));
            } else if (hp->p1 == "page") {
                extra_page_ = std::clamp(std::atoi(hp->p2.c_str()), 1, 11);
                log_line("extra: page -> " + std::to_string(extra_page_) + " frame " + std::to_string(frame_no_));
            } else if (hp->p1 == "click") {
                extra_sel_ = std::atoi(hp->p2.c_str());
                log_line("extra: view item #" + std::to_string(extra_sel_) + " (" + hp->p3 + ") locked=1 (no clear data) frame " +
                         std::to_string(frame_no_));
            } else if (hp->p1 == "bgm") {
                int n = std::atoi(hp->p2.c_str());
                std::string fn = "kusari" + (n < 10 ? std::string("0") + std::to_string(n) : std::to_string(n));
                // 曲名映射：kusari01..kusari17（最后一首为 kusari_pv）
                std::vector<std::string> names = {"kusari01","kusari02","kusari03","kusari04","kusari05","kusari06","kusari07","kusari08",
                                                  "kusari09","kusari10","kusari11","kusari12","kusari13","kusari14","kusari15","kusari16","kusari_pv"};
                if (n >= 1 && n <= (int)names.size()) fn = names[(size_t)n - 1];
                start_bgm(fn);
                log_line("extra: bgm #" + std::to_string(n) + " -> " + fn + " frame " + std::to_string(frame_no_));
            } else if (hp->p1 == "play") {
                if (hp->p2 == "stop") stop_bgm();
                log_line("extra: play " + hp->p2 + " frame " + std::to_string(frame_no_));
            } else if (hp->p1 == "reset" || hp->p1 == "title" || hp->p1 == "exit") {
                log_line("extra: sys " + hp->p1 + " frame " + std::to_string(frame_no_));
            }
            return;
        }
        log_line("extra item: " + hp->name + " p1=" + hp->p1 + " p2=" + hp->p2);
        return;
    }
}

void ArtemisEngine::capture_thumb(Frame& out) {
    Frame full;
    if (surf_.width > 0 && surf_.height > 0 && !surf_.rgba.empty()) surf_.to_frame(full);
    out = Frame{};
    if (full.width <= 0 || full.height <= 0 || full.rgba.empty()) return;
    const int tw = 240, th = 134;
    out.width = tw;
    out.height = th;
    out.rgba.resize((size_t)tw * th * 4);
    for (int y = 0; y < th; ++y) {
        int sy = y * full.height / th;
        for (int x = 0; x < tw; ++x) {
            int sx = x * full.width / tw;
            const uint8_t* sp = &full.rgba[((size_t)sy * full.width + sx) * 4];
            uint8_t* dp = &out.rgba[((size_t)y * tw + x) * 4];
            dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2]; dp[3] = sp[3];
        }
    }
}

std::string ArtemisEngine::save_dir_path() const {
    const char* env = std::getenv("VGEMU_SAVEDIR");
    if (env && *env) return std::string(env);
    std::string root = src_.root;
    while (root.size() > 1 && (root.back() == '/' || root.back() == '\\')) root.pop_back();
    return root + "/savedata/vgemu";
}

void ArtemisEngine::load_save_page_cache() {
    int key = ui_overlay_ * 1000 + save_page_;
    if (key == save_cache_key_) return;
    save_cache_key_ = key;
    save_thumbs_.clear();
    save_metas_.clear();
    std::string dir = save_dir_path();
    for (int i = 1; i <= 6; ++i) {
        int slot = (save_page_ - 1) * 6 + i;
        std::vector<uint8_t> buf;
        if (!read_file_utf8(sv_slot_path(dir, slot), buf)) continue;
        std::string meta;
        int tw = 0, th = 0;
        size_t toff = 0, soff = 0;
        if (!sv_read_header(buf, meta, tw, th, toff, soff)) continue;
        save_metas_[slot] = meta;
        if (tw > 0 && th > 0 && tw <= 480 && th <= 270 && (size_t)tw * th * 4 <= buf.size() - toff) {
            Image im;
            im.width = tw;
            im.height = th;
            im.has_alpha = false;
            im.bgra.resize((size_t)tw * th * 4);
            for (size_t k = 0; k < (size_t)tw * th; ++k) {
                const uint8_t* sp = &buf[toff + k * 4];
                uint8_t* dp = &im.bgra[k * 4];
                dp[0] = sp[2]; dp[1] = sp[1]; dp[2] = sp[0]; dp[3] = 255;
            }
            save_thumbs_[slot] = std::move(im);
        }
    }
    log_line("save page " + std::to_string(save_page_) + " slots=" + std::to_string(save_metas_.size()) +
             (ui_overlay_ == 1 ? " (LOAD)" : " (SAVE)"));
}

bool ArtemisEngine::save_slot_meta(int slot, std::string& meta) {
    std::vector<uint8_t> buf;
    if (!read_file_utf8(sv_slot_path(save_dir_path(), slot), buf)) return false;
    int tw = 0, th = 0;
    size_t toff = 0, soff = 0;
    return sv_read_header(buf, meta, tw, th, toff, soff);
}

bool ArtemisEngine::save_slot_write(int slot, const Frame* thumb) {
    std::string dir = save_dir_path();
    ensure_dir_utf8(dir);
    std::vector<uint8_t> out;
    out.insert(out.end(), kSaveMagic, kSaveMagic + 8);
    std::time_t now = std::time(nullptr);
    std::tm tmv{};
    {
        const std::tm* p = std::localtime(&now);
        if (p) tmv = *p;
    }
    char ts[64] = {};
    std::strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M", &tmv);
    std::string preview = cur_name_.empty() ? cur_text_ : (cur_name_ + "：" + cur_text_);
    preview = sv_trunc_utf8(preview, 72);
    std::string meta = title_ + "\n" + ts + "\n" + preview;
    sv_wstr(out, meta);
    uint32_t tw = (thumb && thumb->width > 0 && thumb->height > 0) ? (uint32_t)thumb->width : 0;
    uint32_t th = (thumb && thumb->width > 0 && thumb->height > 0) ? (uint32_t)thumb->height : 0;
    sv_w32(out, tw);
    sv_w32(out, th);
    if (tw && th) out.insert(out.end(), thumb->rgba.begin(), thumb->rgba.begin() + (size_t)tw * th * 4);
    // ---- 状态快照 ----
    sv_w32(out, (uint32_t)script_chain_.size());
    for (const auto& s : script_chain_) sv_wstr(out, s);
    sv_w32(out, (uint32_t)pc_);
    sv_w32(out, (uint32_t)text_index_);
    sv_wstr(out, cur_script_);
    sv_wstr(out, cur_text_);
    sv_wstr(out, cur_name_);
    sv_wstr(out, pending_name_);
    sv_wstr(out, chapter_);
    sv_w32(out, (uint32_t)vars_.size());
    for (const auto& kv : vars_) {
        sv_wstr(out, kv.first);
        char vb[64];
        std::snprintf(vb, sizeof(vb), "%.17g", kv.second);
        sv_wstr(out, vb);
    }
    sv_w32(out, (uint32_t)history_.size());
    for (const auto& h : history_) {
        sv_wstr(out, h.name);
        sv_wstr(out, h.text);
    }
    sv_w32(out, msg_visible_ ? 1u : 0u);
    sv_w32(out, auto_mode_ ? 1u : 0u);
    sv_w32(out, skip_mode_ ? 1u : 0u);
    sv_w32(out, (uint32_t)cfg_.size());
    for (const auto& kv : cfg_) {
        sv_wstr(out, kv.first);
        sv_w32(out, (uint32_t)kv.second);
    }
    sv_wstr(out, bgm_playing_ ? bgm_name_ : std::string());
    sv_w32(out, (uint32_t)bg_layers_.size());
    for (const auto& kv : bg_layers_) {
        const BgLayer& L = kv.second;
        sv_w32(out, (uint32_t)L.id);
        sv_w32(out, (uint32_t)L.lv);
        sv_wstr(out, L.stem);
        sv_w32(out, (uint32_t)L.cx);
        sv_w32(out, (uint32_t)L.cy);
        sv_w32(out, (uint32_t)L.ax);
        sv_w32(out, (uint32_t)L.ay);
        sv_w32(out, (uint32_t)L.zoom);
        sv_w32(out, (uint32_t)L.alpha);
    }
    sv_w32(out, (uint32_t)fg_list_.size());
    for (const auto& sp : fg_list_) {
        sv_wstr(out, sp.ch);
        sv_wstr(out, sp.dir);
        sv_wstr(out, sp.file);
        sv_w32(out, (uint32_t)sp.parts.size());
        for (const auto& kv : sp.parts) {
            sv_wstr(out, kv.first);
            sv_wstr(out, kv.second);
        }
        sv_w32(out, (uint32_t)sp.alpha);
        sv_w32(out, (uint32_t)sp.fade_ms);
    }
    std::string path = sv_slot_path(dir, slot);
    bool ok = write_file_utf8(path, out.data(), out.size());
    save_cache_key_ = -1;
    save_seq_ = slot;
    log_line(std::string("save write: ") + (slot == 0 ? "quick" : "slot " + std::to_string(slot)) + " -> " + path +
             " bytes=" + std::to_string(out.size()) + " script=" + cur_script_ + " pc=" + std::to_string(pc_) +
             " text_index=" + std::to_string(text_index_) + " history=" + std::to_string(history_.size()) +
             (ok ? " OK" : " FAIL"));
    return ok;
}

bool ArtemisEngine::save_slot_load(int slot) {
    std::string path = sv_slot_path(save_dir_path(), slot);
    std::vector<uint8_t> buf;
    if (!read_file_utf8(path, buf)) {
        log_line("load: missing " + path);
        return false;
    }
    std::string meta;
    int tw = 0, th = 0;
    size_t thumb_off = 0, p = 0;
    if (!sv_read_header(buf, meta, tw, th, thumb_off, p)) {
        log_line("load: bad header " + path);
        return false;
    }
    auto fail = [&](const char* why) {
        log_line(std::string("load: corrupt save (") + why + ") " + path);
        return false;
    };
    uint32_t nchain = 0;
    if (!sv_r32(buf, p, nchain) || nchain == 0 || nchain > 4096) return fail("chain");
    std::vector<std::string> chain;
    for (uint32_t i = 0; i < nchain; ++i) {
        std::string s;
        if (!sv_rstr(buf, p, s)) return fail("chain name");
        chain.push_back(s);
    }
    uint32_t spc = 0, sti = 0;
    if (!sv_r32(buf, p, spc) || !sv_r32(buf, p, sti)) return fail("pc");
    std::string s_script, s_text, s_name, s_pending, s_chapter;
    if (!sv_rstr(buf, p, s_script) || !sv_rstr(buf, p, s_text) || !sv_rstr(buf, p, s_name) ||
        !sv_rstr(buf, p, s_pending) || !sv_rstr(buf, p, s_chapter))
        return fail("strings");
    std::map<std::string, double> vars;
    uint32_t nvars = 0;
    if (!sv_r32(buf, p, nvars) || nvars > 100000) return fail("vars");
    for (uint32_t i = 0; i < nvars; ++i) {
        std::string k, v;
        if (!sv_rstr(buf, p, k) || !sv_rstr(buf, p, v)) return fail("var");
        vars[k] = std::strtod(v.c_str(), nullptr);
    }
    std::vector<HistoryLine> hist;
    uint32_t nhist = 0;
    if (!sv_r32(buf, p, nhist) || nhist > 100000) return fail("history");
    for (uint32_t i = 0; i < nhist; ++i) {
        HistoryLine h;
        if (!sv_rstr(buf, p, h.name) || !sv_rstr(buf, p, h.text)) return fail("history line");
        hist.push_back(std::move(h));
    }
    uint32_t f_msg = 0, f_auto = 0, f_skip = 0;
    if (!sv_r32(buf, p, f_msg) || !sv_r32(buf, p, f_auto) || !sv_r32(buf, p, f_skip)) return fail("flags");
    std::map<std::string, int> cfg;
    uint32_t ncfg = 0;
    if (!sv_r32(buf, p, ncfg) || ncfg > 4096) return fail("cfg");
    for (uint32_t i = 0; i < ncfg; ++i) {
        std::string k;
        uint32_t v = 0;
        if (!sv_rstr(buf, p, k) || !sv_r32(buf, p, v)) return fail("cfg kv");
        cfg[k] = (int)v;
    }
    std::string s_bgm;
    if (!sv_rstr(buf, p, s_bgm)) return fail("bgm");
    struct BgSnap { int id, lv, cx, cy, ax, ay, zoom, alpha; std::string stem; };
    std::vector<BgSnap> bgs;
    uint32_t nbg = 0;
    if (!sv_r32(buf, p, nbg) || nbg > 4096) return fail("bg");
    for (uint32_t i = 0; i < nbg; ++i) {
        BgSnap b{};
        uint32_t v = 0;
        if (!sv_r32(buf, p, v)) return fail("bg id");
        b.id = (int)v;
        if (!sv_r32(buf, p, v)) return fail("bg lv");
        b.lv = (int)v;
        if (!sv_rstr(buf, p, b.stem)) return fail("bg stem");
        if (!sv_r32(buf, p, v)) return fail("bg cx");
        b.cx = (int)v;
        if (!sv_r32(buf, p, v)) return fail("bg cy");
        b.cy = (int)v;
        if (!sv_r32(buf, p, v)) return fail("bg ax");
        b.ax = (int)v;
        if (!sv_r32(buf, p, v)) return fail("bg ay");
        b.ay = (int)v;
        if (!sv_r32(buf, p, v)) return fail("bg zoom");
        b.zoom = (int)v;
        if (!sv_r32(buf, p, v)) return fail("bg alpha");
        b.alpha = (int)v;
        bgs.push_back(std::move(b));
    }
    struct FgSnap { std::string ch, dir, file; std::map<std::string, std::string> parts; int alpha = 255; };
    std::vector<FgSnap> fgs;
    uint32_t nfg = 0;
    if (!sv_r32(buf, p, nfg) || nfg > 256) return fail("fg");
    for (uint32_t i = 0; i < nfg; ++i) {
        FgSnap f;
        uint32_t nparts = 0;
        if (!sv_rstr(buf, p, f.ch) || !sv_rstr(buf, p, f.dir) || !sv_rstr(buf, p, f.file)) return fail("fg str");
        if (!sv_r32(buf, p, nparts) || nparts > 64) return fail("fg parts");
        for (uint32_t k = 0; k < nparts; ++k) {
            std::string a, b;
            if (!sv_rstr(buf, p, a) || !sv_rstr(buf, p, b)) return fail("fg part");
            f.parts[a] = b;
        }
        uint32_t av = 255, fv = 0;
        if (!sv_r32(buf, p, av) || !sv_r32(buf, p, fv)) return fail("fg alpha");
        f.alpha = (int)av;
        fgs.push_back(std::move(f));
    }
    // ---- 应用快照 ----
    auto t0 = std::chrono::steady_clock::now();
    std::string serr;
    if (!load_script(chain[0], &serr)) return fail("reload base script");
    for (size_t i = 1; i < chain.size(); ++i) {
        if (!append_script(chain[i], &serr)) log_line("load: append " + chain[i] + " failed (" + serr + ")");
    }
    pc_ = std::min<size_t>(spc, cmds_.size());
    text_index_ = std::min<size_t>(sti, texts_.size() + 1);
    cur_script_ = s_script.empty() ? chain.back() : s_script;
    cur_text_ = s_text;
    cur_name_ = s_name;
    pending_name_ = s_pending;
    chapter_ = s_chapter;
    vars_ = std::move(vars);
    history_ = std::move(hist);
    hist_scroll_ = history_.size() > 3 ? (int)history_.size() - 3 : 0;
    msg_visible_ = f_msg != 0;
    auto_mode_ = f_auto != 0;
    skip_mode_ = f_skip != 0;
    auto_click_ = false;
    ctrl_held_ = false;
    cfg_ = std::move(cfg);
    // 背景层
    bg_layers_.clear();
    for (const auto& b : bgs) {
        if (b.stem.empty()) continue;
        Image img;
        int px = 0, py = 0;
        if (!image_with_pos(b.stem, img, px, py)) continue;
        BgLayer L;
        L.id = b.id; L.lv = b.lv; L.stem = b.stem; L.img = std::move(img);
        L.cx = L.ox = L.tx = b.cx; L.cy = L.oy = L.ty = b.cy;
        L.ax = b.ax; L.ay = b.ay; L.zoom = b.zoom; L.alpha = b.alpha;
        bg_layers_[b.id] = std::move(L);
    }
    has_bg_ = !bg_layers_.empty();
    anime_active_ = false;
    movie_playing_ = false;
    // 立绘（尊重已恢复的 cfg.hadaka）
    fg_list_.clear();
    for (const auto& f : fgs) {
        FgSprite sp;
        sp.ch = f.ch;
        if (make_fg_sprite(f.dir, f.file, f.parts, 0, sp)) {
            sp.alpha = 255;  // 读档后立绘直接完整显示（存档时可能处于淡入中）
            fg_list_.push_back(std::move(sp));
        }
    }
    // BGM
    stop_bgm();
    if (!s_bgm.empty()) start_bgm(s_bgm);
    waiting_ = true;
    wait_ms_ = 0;
    finished_ = false;
    running_ = true;
    title_active_ = false;
    select_active_ = false;
    select_options_.clear();
    trans_active_ = false;
    ui_overlay_ = 0;
    title_extra_ = false;
    overlay_hover_.clear();
    overlay_press_.clear();
    auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    log_line("load: slot " + std::to_string(slot) + " ok script=" + cur_script_ + " chain=" + std::to_string(chain.size()) +
             " pc=" + std::to_string(pc_) + "/" + std::to_string(cmds_.size()) + " text_index=" +
             std::to_string(text_index_) + "/" + std::to_string(texts_.size()) + " bg=" + std::to_string(bg_layers_.size()) +
             " fg=" + std::to_string(fg_list_.size()) + " bgm=" + s_bgm + " history=" + std::to_string(history_.size()) +
             " text=\"" + sv_trunc_utf8(cur_name_ + " " + cur_text_, 60) + "\" ms=" + std::to_string((int)ms));
    return true;
}

// ---------------------------------------------------------------------------
// 覆盖层绘制
// ---------------------------------------------------------------------------
void ArtemisEngine::draw_new_overlay(Frame& frame) {
    (void)frame;
    if (ui_overlay_ == 1 || ui_overlay_ == 2) draw_save_page(ui_overlay_ == 1);
    else if (ui_overlay_ == 3) draw_config_page();
    else if (ui_overlay_ == 4) draw_backlog_page();
    else if (ui_overlay_ == 5) draw_menu_overlay();
    else if (ui_overlay_ == 6) draw_yesno_overlay();
    else if (ui_overlay_ == 7) draw_extra_page();
}

void ArtemisEngine::draw_config_page() {
    surf_.clear(0, 0, 0, 255);
    std::string tn = "ui_config" + std::to_string(ui_page_);
    auto pit = pages_.find(tn);
    if (pit == pages_.end()) {
        log_line("ui: config page table missing: " + tn);
        return;
    }
    const auto& parts = pit->second;
    auto bg = parts.find("bg");
    if (bg != parts.end()) draw_ui_part(bg->second);
    double sx = (double)width_ / design_w_, sy = (double)height_ / design_h_;
    for (const auto& kv : parts) {
        const UiPart& p = kv.second;
        if (p.name == "bg") continue;
        if (p.com == "key" || p.com == "repeat" || p.com == "objb") continue;
        if (p.com == "toggle") {
            int pv = std::atoi(p.p1.c_str());
            bool sel = cfg_get(p.def) == pv;
            draw_part_state(p, p.name, sel);
        } else if (p.com == "xslider") {
            draw_part_state(p, p.name, false);
            auto kit = ui_images_.find(p.p1);
            if (kit != ui_images_.end() && kit->second.width > 0) {
                const Image& knob = kit->second;
                int kw = std::max(1, std::atoi(p.p2.c_str()));
                int span = std::max(1, p.w - kw);
                int val = std::clamp(cfg_get(p.def), 0, 100);
                int dx = p.x + span * val / 100;
                int dy = p.y + (p.h - knob.height) / 2;
                surf_.blit_bgra_scaled(knob, (int)std::lround(dx * sx), (int)std::lround(dy * sy),
                                       std::max(1, (int)std::lround(knob.width * sx)),
                                       std::max(1, (int)std::lround(knob.height * sy)));
            }
        } else if (p.com == "single") {
            bool sel = cfg_get(p.def) == 1;
            if (sel && p.state_d.valid) draw_ui_part_clip(p, p.state_d);
            else draw_part_state(p, p.name, false);
        } else if (p.com == "btn" || p.com == "obj") {
            draw_part_state(p, p.name, false);
        }
    }
    // 页面标题附加信息（angle）：左下角显示当前页数值汇总（便于验收：纯文本）
    if (ui_page_ >= 3) {
        UiFont f;
        f.size = 20;
        f.color = 0xffffff;
        f.outline_on = true;
        f.outline = 0x000000;
        std::string info;
        if (ui_page_ == 3)
            info = "MASTER " + std::to_string(cfg_get("master")) + "  BGM " + std::to_string(cfg_get("bgm")) + "  SE " +
                   std::to_string(cfg_get("se")) + "  SYSSE " + std::to_string(cfg_get("sysse")) + "  MOVIE " +
                   std::to_string(cfg_get("movie"));
        else if (ui_page_ == 4)
            info = "VOICE " + std::to_string(cfg_get("voice")) + "  SYSVO " + std::to_string(cfg_get("sysvo")) +
                   "  LVO " + std::to_string(cfg_get("lvo")) + "  BGMVO " + std::to_string(cfg_get("bgmvo"));
        else
            info = "MIO " + std::to_string(cfg_get("mio")) + "  RIN " + std::to_string(cfg_get("rin")) + "  YUI " +
                   std::to_string(cfg_get("yui")) + "  KON " + std::to_string(cfg_get("kon")) + "  SIO " +
                   std::to_string(cfg_get("sio")) + "  MOB " + std::to_string(cfg_get("mob"));
        draw_text_at(info, f, 40, 680, 960, 1);
    } else if (ui_page_ == 1) {
        UiFont f;
        f.size = 20; f.color = 0xffffff; f.outline_on = true; f.outline = 0x000000;
        std::string info = "SPEED " + std::to_string(cfg_get("mspeed")) + "  ALPHA " + std::to_string(cfg_get("mw_alpha")) +
                           "  EFFECT " + std::to_string(cfg_get("effect")) + "  ICON " + std::to_string(cfg_get("asicon")) +
                           "  DLG " + std::to_string(cfg_get("dlg_all")) + "  HADAKA " + std::to_string(cfg_get("hadaka"));
        draw_text_at(info, f, 40, 680, 960, 1);
    }
}

void ArtemisEngine::draw_save_page(bool load_mode) {
    surf_.clear(0, 0, 0, 255);
    const std::string tn = load_mode ? "ui_load" : "ui_save";
    auto pit = pages_.find(tn);
    if (pit == pages_.end()) {
        log_line("ui: table missing: " + tn);
        return;
    }
    const auto& parts = pit->second;
    load_save_page_cache();
    double sx = (double)width_ / design_w_, sy = (double)height_ / design_h_;
    auto bg = parts.find("bg");
    if (bg != parts.end()) draw_ui_part(bg->second);
    // 1) 存档格底框（普通态）
    for (int i = 1; i <= 6; ++i) {
        char k[32];
        std::snprintf(k, sizeof(k), "bt_save%02d", i);
        auto it = parts.find(k);
        if (it != parts.end()) draw_ui_part(it->second);
    }
    // 2) 格子内容：缩略图 + 元信息 或 nodata 占位
    for (int i = 1; i <= 6; ++i) {
        char k[32];
        std::snprintf(k, sizeof(k), "bt_save%02d", i);
        auto it = parts.find(k);
        if (it == parts.end()) continue;
        const UiPart& p = it->second;
        int slot = (save_page_ - 1) * 6 + i;
        auto mit = save_metas_.find(slot);
        if (mit != save_metas_.end()) {
            int dx = p.x + 32, dy = p.y + 28, dw = 240, dh = 134;
            auto tit = save_thumbs_.find(slot);
            if (tit != save_thumbs_.end() && tit->second.width > 0) {
                surf_.blit_bgra_scaled(tit->second, (int)std::lround(dx * sx), (int)std::lround(dy * sy),
                                       (int)std::lround(dw * sx), (int)std::lround(dh * sy));
            } else {
                surf_.fill_rect((int)std::lround(dx * sx), (int)std::lround(dy * sy), (int)std::lround(dw * sx),
                                (int)std::lround(dh * sy), 30, 40, 44, 255);
            }
            std::vector<std::string> ml = sv_split_lines(mit->second);
            std::string date = ml.size() >= 2 ? ml[1] : std::string();
            std::string preview = ml.size() >= 3 ? ml[2] : std::string();
            UiFont f;
            f.size = 18;
            f.color = 0xffffff;
            f.outline_on = true;
            f.outline = 0x000000;
            f.shadow_on = true;
            // 槽位号 + 日期（缩略图下方白条处）
            draw_text_at("No." + std::to_string(slot) + " " + date, f, dx - 20, dy + dh + 2, 280, 1);
            // 预览文本叠在缩略图左上（带描边，易读）
            draw_text_at(preview, f, dx + 4, dy + 4, dw - 8, 2);
        } else {
            char nk[32];
            std::snprintf(nk, sizeof(nk), "nodata%02d", i);
            auto nit = parts.find(nk);
            if (nit != parts.end()) draw_ui_part(nit->second);
        }
    }
    // 3) 其余按钮（页面切换、当前页高亮、sys 按钮、悬停/按下态）
    for (const auto& kv : parts) {
        const UiPart& p = kv.second;
        if (p.name == "bg" || p.name.compare(0, 7, "bt_save") == 0 || p.name.compare(0, 6, "nodata") == 0) continue;
        if (p.com == "obj" || p.com == "objb" || p.com == "key" || p.com == "repeat") continue;
        if (p.name == "new") continue;
        bool sel = false;
        if (p.name.compare(0, 7, "bt_page") == 0) sel = std::atoi(p.name.c_str() + 7) == save_page_;
        draw_part_state(p, p.name, sel);
    }
    // 4) 悬停/按下的存档格高亮态
    for (int i = 1; i <= 6; ++i) {
        char k[32];
        std::snprintf(k, sizeof(k), "bt_save%02d", i);
        auto it = parts.find(k);
        if (it == parts.end()) continue;
        const UiPart& p = it->second;
        if (!overlay_press_.empty() && overlay_press_ == p.name) {
            if (p.state_c.valid) draw_ui_part_clip(p, p.state_c);
        } else if (!overlay_hover_.empty() && overlay_hover_ == p.name) {
            if (p.state_a.valid) draw_ui_part_clip(p, p.state_a);
        }
    }
}

void ArtemisEngine::draw_backlog_page() {
    surf_.clear(0, 0, 0, 255);
    auto pit = pages_.find("ui_backlog");
    if (pit == pages_.end()) return;
    const auto& parts = pit->second;
    auto bg = parts.find("bg");
    if (bg != parts.end()) draw_ui_part(bg->second);
    if (parts.count("slbg")) draw_ui_part(parts.at("slbg"));
    double sx = (double)width_ / design_w_, sy = (double)height_ / design_h_;
    // 3 条记录板 + 文本
    int n = (int)history_.size();
    for (int i = 0; i < 3; ++i) {
        char ok[16];
        std::snprintf(ok, sizeof(ok), "obj%02d", i + 1);
        auto oit = parts.find(ok);
        int plate_y = oit != parts.end() ? oit->second.y : (68 + i * 200);
        if (oit != parts.end()) draw_ui_part(oit->second);
        int idx = hist_scroll_ + i;
        if (idx < 0 || idx >= n) continue;
        const HistoryLine& h = history_[(size_t)idx];
        if (!h.name.empty()) {
            UiFont nf = font_or("logname", 40, 0x4897AB);
            nf.left = 215; nf.top = plate_y + 2; nf.width = 760; nf.align = "left";
            draw_outlined_text(h.name, nf, 1);
        }
        UiFont bf = font_or("backlog", 40, 0xffffff);
        bf.left = 235; bf.top = plate_y + 46; bf.width = 760; bf.align = "left";
        draw_outlined_text(h.text, bf, 3);
    }
    // 滚动条旋钮（blog/spin）
    {
        auto sit = parts.find("slider");
        auto kit = ui_images_.find("blog/spin");
        if (sit != parts.end() && kit != ui_images_.end() && kit->second.width > 0) {
            const UiPart& sp = sit->second;
            int knobH = std::max(1, std::atoi(sp.p2.c_str()));
            int span = std::max(1, sp.h - knobH);
            int mx = n > 3 ? n - 3 : 0;
            int frac = mx > 0 ? (hist_scroll_ * 100 / mx) : 100;
            int dy = sp.y + span * frac / 100;
            const Image& knob = kit->second;
            surf_.blit_bgra_scaled(knob, (int)std::lround(sp.x * sx), (int)std::lround(dy * sy),
                                   std::max(1, (int)std::lround(knob.width * sx)),
                                   std::max(1, (int)std::lround(knob.height * sy)));
        }
    }
    // 按钮：返回 / 上 / 下
    for (const char* k : {"bt_ret", "bt_up", "bt_dw"}) {
        auto it = parts.find(k);
        if (it != parts.end()) draw_part_state(it->second, it->second.name, false);
    }
    // 提示行（条目位置 / 总数）
    {
        UiFont f;
        f.size = 20; f.color = 0xffffff; f.outline_on = true; f.outline = 0x000000;
        std::string info = "BACKLOG " + std::to_string(n > 0 ? hist_scroll_ + 1 : 0) + "-" +
                           std::to_string(std::min(n, hist_scroll_ + 3)) + " / " + std::to_string(n);
        draw_text_at(info, f, 130, 668, 600, 1);
    }
}

void ArtemisEngine::draw_menu_overlay() {
    auto pit = pages_.find("ui_menu");
    if (pit == pages_.end()) return;
    const auto& parts = pit->second;
    auto bg = parts.find("bg");
    if (bg != parts.end()) draw_ui_part(bg->second);
    for (const char* k : {"menu01", "menu02", "menu03", "menu04", "menu05", "menu06"}) {
        auto it = parts.find(k);
        if (it == parts.end()) continue;
        bool sel = false;
        if (std::string(k) == "menu01") sel = auto_mode_;
        else if (std::string(k) == "menu02") sel = skip_mode_;
        draw_part_state(it->second, it->second.name, sel);
    }
    auto ex = parts.find("bt_exit");
    if (ex != parts.end()) draw_part_state(ex->second, ex->second.name, false);
}

void ArtemisEngine::draw_yesno_overlay() {
    auto pit = pages_.find("ui_yesno");
    if (pit == pages_.end()) return;
    const auto& parts = pit->second;
    for (const char* k : {"back", "base"}) {
        auto it = parts.find(k);
        if (it != parts.end()) draw_ui_part(it->second);
    }
    auto m = parts.find("message");
    if (m != parts.end()) draw_ui_part(m->second);
    {
        UiFont f;
        f.size = 32; f.color = 0xffffff; f.outline_on = true; f.outline = 0x000000; f.shadow_on = true;
        f.align = "center";
        draw_text_at(yesno_msg_, f, 319, 305, 640, 1);
    }
    for (const char* k : {"bt_yes", "bt_no"}) {
        auto it = parts.find(k);
        if (it != parts.end()) draw_part_state(it->second, it->second.name, false);
    }
}

void ArtemisEngine::draw_extra_page() {
    // EXTRA 鉴赏：CG / 场景 / BGM。表驱动（extra_cgmode / extra_scene / extra_bgm + ui_cgmode / ui_scene / ui_bgmmode）
    surf_.clear(0, 0, 0, 255);
    std::string tn = extra_mode_ == 1 ? "ui_cgmode" : (extra_mode_ == 2 ? "ui_scene" : "ui_bgmmode");
    auto pit = pages_.find(tn);
    if (pit == pages_.end()) {
        // 退化：无对应 UI 表时至少给出提示背景
        UiFont f;
        f.size = 36; f.color = 0xffffff; f.outline_on = true; f.outline = 0x000000;
        draw_text_at(extra_mode_ == 1 ? "GRAPHIC (CG 鉴赏)" : (extra_mode_ == 2 ? "SCENE (场景鉴赏)" : "MUSIC (音乐鉴赏)"),
                     f, 80, 80, 1000, 1);
        return;
    }
    const auto& parts = pit->second;
    // 背景（可能是 extra/bg01..03）先画，再按表内顺序画各部件（跳过纯 obj 但保留可见底图）
    for (const auto& kv : parts) {
        const UiPart& p = kv.second;
        if (p.name == "bg" || p.com == "obj") {
            draw_ui_part(p);
        }
    }
    for (const auto& kv : parts) {
        const UiPart& p = kv.second;
        if (p.name == "bg" || p.com == "obj" || p.com == "objb" || p.com == "key" || p.com == "repeat") continue;
        if (p.com == "toggle") continue;
        draw_part_state(p, p.name, false);
    }
}

REGISTER_ENGINE(ArtemisEngine, "artemis", "Artemis Engine (PFS)")

}  // namespace vgemu
