// VGEmu core — Artemis Engine 骨架实现（PFS/PF8 + .ast Lua 表脚本）
#include "vgemu/artemis_engine.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "vgemu/fsutil.h"
#include "vgemu/image_io.h"

namespace vgemu {

struct ArtemisEngine::Impl {};  // 预留（保持 ABI 稳定）

// ============================================================================
// 极简 Lua 值解析器（表构造式 / 字符串 / 数字 / 布尔 / nil / 标识符）
// ============================================================================
namespace {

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
            else if (id == "nil") { v.type = LuaVal::Nil; }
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
                if (value(k, depth + 1) && lit(']')) { key = k.str(); kv = !key.empty(); }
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
    msg_visible_ = true; colortone_.clear(); flash_frames_ = quake_frames_ = 0;
    mw_parts_.clear(); adv_parts_.clear(); fonts_.clear(); ui_images_.clear();
    ui_loaded_ = false; select_texts_.clear();
    bg_prev_ = Image{}; trans_active_ = false; trans_ms_ = trans_total_ms_ = 0;
    rule_img_ = Image{}; trans_vague_ = 0.0;
    glyph_frame_ = 0; glyph_ms_ = 0;
    pointer_x_ = pointer_y_ = 0; auto_mode_ = skip_mode_ = false;
    movie_playing_ = false; movie_cancel_ = true; movie_name_.clear();
    movie_frames_.clear(); movie_index_ = 0; movie_ms_ = 0; movie_decoded_ = false;
    movie_dec_.reset(); movie_img_ = Image{}; movie_frame_ms_ = 33;
    anime_dec_.reset(); anime_img_ = Image{}; anime_ms_ = 0; anime_frame_ms_ = 33;
    anime_active_ = false; anime_loop_ = false; anime_ended_ = false; anime_name_.clear();
    ipt_frames_.clear(); ipt_index_ = 0; ipt_ms_ = 0; ipt_frame_ms_ = 100; ipt_loop_ = 0;
    has_bg_ = false;
    waiting_ = false; wait_ms_ = 0; finished_ = false; running_ = false; frame_no_ = 0;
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

void ArtemisEngine::load_config() {
    std::vector<uint8_t> raw;
    if (!pfs_.read("system/table/list_windows.tbl", raw)) return;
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
        auto it = kv.find("clip");
        if (it != kv.end()) {
            int a = 0, b = 0, c = 0, d = 0;
            if (std::sscanf(it->second.c_str(), "%d,%d,%d,%d", &a, &b, &c, &d) == 4) {
                p.cx = a; p.cy = b; p.cw = c; p.ch = d;
                p.has_clip = true;
            }
            return;
        }
        p.cx = geti(kv, "cx", 0);
        p.cy = geti(kv, "cy", 0);
        p.cw = geti(kv, "cw", 0);
        p.ch = geti(kv, "ch", 0);
        if (p.cw > 0 && p.ch > 0) p.has_clip = true;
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

bool ArtemisEngine::draw_ui_part(const UiPart& p) {
    auto it = ui_images_.find(p.file);
    if (it == ui_images_.end()) return false;
    const Image& img = it->second;
    if (img.width <= 0 || img.height <= 0) return false;
    double sx = (double)width_ / 1920.0, sy = (double)height_ / 1080.0;
    int dx = (int)(p.x * sx), dy = (int)(p.y * sy);
    if (!p.has_clip || p.cw <= 0 || p.ch <= 0) {
        surf_.blit_bgra(img, dx, dy);
        return true;
    }
    int cw = std::min(p.cw, img.width - p.cx);
    int ch = std::min(p.ch, img.height - p.cy);
    if (cw <= 0 || ch <= 0) return false;
    int dw = p.w > 0 ? (int)(p.w * sx) : (int)(cw * sx);
    int dh = p.h > 0 ? (int)(p.h * sy) : (int)(ch * sy);
    if (dw == cw && dh == ch) {
        surf_.blit_bgra_rect(img, p.cx, p.cy, cw, ch, dx, dy);
        return true;
    }
    Image tmp;
    tmp.width = cw;
    tmp.height = ch;
    tmp.has_alpha = img.has_alpha;
    tmp.bgra.resize((size_t)cw * (size_t)ch * 4);
    for (int y = 0; y < ch; ++y)
        std::memcpy(&tmp.bgra[(size_t)y * cw * 4],
                    &img.bgra[((size_t)(p.cy + y) * img.width + p.cx) * 4], (size_t)cw * 4);
    surf_.blit_bgra_scaled(tmp, dx, dy, std::max(1, dw), std::max(1, dh));
    return true;
}

void ArtemisEngine::draw_outlined_text(const std::string& text, const UiFont& f, int max_lines) {
    if (!glyph_ || text.empty()) return;
    double sx = (double)width_ / 1920.0, sy = (double)height_ / 1080.0;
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

void ArtemisEngine::draw_select_ui() {
    if (select_texts_.empty()) return;
    const UiPart* bg = ui_part(mw_parts_, "selectbg");
    if (bg) draw_ui_part(*bg);
    const UiPart* sel = ui_part(mw_parts_, "select");
    int base_y = 360;
    if (sel) {
        draw_ui_part(*sel);
        base_y = sel->y;
    }
    UiFont f;
    auto it = fonts_.find("select");
    if (it != fonts_.end()) f = it->second;
    else { f.left = 0; f.top = 28; f.size = 50; f.width = 1920; f.align = "center"; f.outline_on = true; f.outline = 0x373F7B; }
    double sy = (double)height_ / 1080.0;
    int line_h = std::max(20, (int)((f.size + 12) * sy));
    for (size_t i = 0; i < select_texts_.size(); ++i) {
        UiFont lf = f;
        lf.top = base_y + (int)((f.top + (double)i * (f.size + 12)) * sy);
        draw_outlined_text(select_texts_[i], lf, 1);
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
    if (glyph_ms_ >= 250) {  // glyph01 time=250
        glyph_ms_ -= 250;
        glyph_frame_ = (glyph_frame_ + 1) % 10;
    }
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
        if (movie_dec_ && movie_dec_->valid()) {
            movie_ms_ += ms;
            while (movie_playing_ && movie_ms_ >= movie_frame_ms_) {
                movie_ms_ -= movie_frame_ms_;
                if (!movie_dec_->decode_next()) {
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
}

bool ArtemisEngine::hit_ui_button(int x, int y, std::string* exec) const {
    if (!ui_loaded_) return false;
    double sx = (double)width_ / 1920.0, sy = (double)height_ / 1080.0;
    for (const auto& kv : adv_parts_) {
        const UiPart& p = kv.second;
        if (p.exec.empty() || p.w <= 0 || p.h <= 0) continue;
        int px = (int)(p.x * sx), py = (int)(p.y * sy);
        int pw = (int)(p.w * sx), ph = (int)(p.h * sy);
        if (x >= px && x < px + pw && y >= py && y < py + ph) {
            if (exec) *exec = p.exec;
            return true;
        }
    }
    return false;
}

void ArtemisEngine::on_ui_exec(const std::string& exec) {
    log_line("ui exec: " + exec);
    if (exec == "adv_auto") {
        auto_mode_ = !auto_mode_;
        auto_click_ = auto_mode_;
    } else if (exec == "adv_skip") {
        skip_mode_ = !skip_mode_;
    } else if (exec == "adv_msgoff") {
        msg_visible_ = !msg_visible_;
    }
    // adv_selback/adv_selnext/adv_dock/adv_replay/adv_favo/adv_qsave/adv_qload/adv_save/adv_load/
    // adv_config/adv_backlog：选择支历史/面板锁定/语音重播/收藏/存档/设置/履历未实现，仅记录不阻塞
}

void ArtemisEngine::grab_movie_frame() {
    if (!movie_dec_) return;
    const uint8_t* b = movie_dec_->frame_bgra();
    int w = movie_dec_->width(), h = movie_dec_->height();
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
    if (!pfs_.read(stem + ".ipt", raw)) return false;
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
    cmds_.clear(); texts_.clear();
    text_index_ = 0;
    if (!append_script(name, err)) return false;
    stats_.commands = (int)cmds_.size();
    stats_.texts = (int)texts_.size();
    return true;
}

bool ArtemisEngine::append_script(const std::string& name, std::string* err) {
    std::vector<uint8_t> raw;
    if (!pfs_.read(name, raw, err)) return false;
    std::string text((const char*)raw.data(), raw.size());
    LuaVal top;
    std::string perr;
    if (!artemis_parse_lua(text, top, &perr)) {
        if (err) *err = name + ": " + perr;
        return false;
    }
    if (top.type != LuaVal::Table) { if (err) *err = name + ": ast is not a table"; return false; }
    // 命令流：top.arr 中每个 table 是一"页"，页内每个 table 是一条命令
    for (const auto& page : top.arr) {
        if (page.type != LuaVal::Table) continue;
        for (const auto& c : page.arr) {
            if (c.type != LuaVal::Table || c.arr.empty() || c.arr[0].type != LuaVal::Str) continue;
            Cmd cmd;
            cmd.name = c.arr[0].s;
            cmd.params = c;
            cmds_.push_back(std::move(cmd));
        }
    }
    // 对话文本：top.kv["text"] 数组，每项 ja（片段数组）+ name.text（说话人显示名）
    const LuaVal* tv = top.get("text");
    if (tv && tv->type == LuaVal::Table) {
        for (const auto& line : tv->arr) {
            if (line.type != LuaVal::Table) continue;
            TextLine tl;
            const LuaVal* ja = line.get("ja");
            if (ja) tl.text = flatten_text(*ja);
            // Artemis 把说话人挂在 ja 表的键值项里：ja = { { "..." }, name = { "name", text="..." } }
            const LuaVal* nm = ja && ja->type == LuaVal::Table ? ja->get("name") : nullptr;
            if (!nm) nm = line.get("name");
            if (nm && nm->type == LuaVal::Table) {
                const LuaVal* disp = nm->get("text");
                if (disp) tl.name = disp->str();
                const LuaVal* jp = nm->get("name");
                if (jp) tl.name_jp = jp->str();  // 日文原名：对应 fg 命令的 ch，用来查对话框头像
            }
            texts_.push_back(std::move(tl));
        }
    }
    stats_.commands = (int)cmds_.size();
    stats_.texts = (int)texts_.size();
    cur_script_ = name;
    stats_.script = name;
    return true;
}

bool ArtemisEngine::try_image(const std::string& rel, Image& out) {
    std::vector<uint8_t> b;
    if (!pfs_.read(rel, b)) return false;
    std::string e;
    if (!decode_image_auto(b.data(), b.size(), out, &e) || out.width <= 0) return false;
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
            if (pfs_.read(ogv_stem + ".ogv", raw) || pfs_.read(ogv_stem, raw) || pfs_.read(stem + ".ogv", raw)) {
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
        mw_faces_.clear(); mw_face_img_ = Image{}; mw_face_cur_.clear(); mw_face_key_.clear();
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
        if (!ch0.empty()) mw_faces_.erase(ch0);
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

bool ArtemisEngine::start(const GameSource& src, std::string* err) {
    src_ = src;
    reset_state();
    std::string pfs_path = src.root;
    if (!pfs_path.empty() && pfs_path.back() != '/' && pfs_path.back() != '\\') pfs_path.push_back('/');
    pfs_path += "root.pfs";
    std::string perr;
    if (!pfs_.open(pfs_path, &perr)) {
        err_ = "artemis: " + perr;
        if (err) *err = err_;
        return false;
    }
    load_config();
    stats_.width = width_; stats_.height = height_;
    stats_.title = title_;
    stats_.encoding = "utf-8";
    surf_.reset(width_, height_);

    // 启动脚本：优先 0001.ast（first.iet 指定的启动流程最终进入 script/）
    std::vector<std::string> cands = {"script/0001.ast", "script/0001.ast"};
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
    log_line("start artemis " + std::to_string(width_) + "x" + std::to_string(height_) +
             " title=" + title_ + " script=" + cur_script_ + " pfs=" + (pfs_.is_pf8() ? "pf8" : "pf6") +
             " entries=" + std::to_string(pfs_.count()) + " key=" + pfs_.key_hex());
    status_ = "Artemis (PFS): " + std::to_string(pfs_.count()) + " files, " + cur_script_ +
              ", " + std::to_string(cmds_.size()) + " cmds, " + std::to_string(texts_.size()) + " texts" +
              (pfs_.is_pf8() ? ", PF8 decrypted" : "");
    return true;
}

void ArtemisEngine::input(int action, bool down) {
    if (!down) return;
    if (movie_playing_) {
        if (movie_cancel_) {
            movie_playing_ = false;
            waiting_ = false;
            log_line("movie skipped by input");
        }
        return;
    }
    std::string exec;
    if (action == 0 && hit_ui_button(pointer_x_, pointer_y_, &exec)) {
        on_ui_exec(exec);
        return;
    }
    if (waiting_) {
        if (wait_ms_ == 0 || wait_skippable_) { waiting_ = false; wait_ms_ = 0; }
    }
}

bool ArtemisEngine::step(Frame& frame, AudioChunk& audio) {
    (void)audio;
    if (!running_ || finished_) { err_ = "artemis: not running"; return false; }
    ++frame_no_;
    advance_effects(16);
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
    if ((auto_click_ || skip_mode_) && waiting_ && (wait_ms_ == 0 || wait_skippable_)) {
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
                const std::string& jp = texts_[text_index_].name_jp;
                auto fit = jp.empty() ? mw_faces_.end() : mw_faces_.find(jp);
                if (fit == mw_faces_.end() && !cur_name_.empty()) fit = mw_faces_.find(cur_name_);
                if (fit != mw_faces_.end() && (fit->second.mode == 1 || fit->second.mode == 3)) {
                    std::string k = fit->first + "|" + fit->second.file + "|" + fit->second.face;
                    if (k != mw_face_key_ || mw_face_img_.width <= 0) {
                        mw_face_img_ = Image{};
                        mw_face_key_.clear();
                        if (build_mw_face(fit->second)) {
                            mw_face_key_ = k;
                            mw_face_cur_ = fit->first;
                            log_line("mwface: " + fit->first + " " + fit->second.file +
                                     (fit->second.face.empty() ? "" : " +" + fit->second.face) +
                                     " frame " + std::to_string(frame_no_));
                        }
                    }
                    if (mw_face_img_.width > 0) ++stats_.mw_faces;
                } else if (!mw_face_img_.bgra.empty()) {
                    mw_face_img_ = Image{};
                    mw_face_key_.clear();
                }
            }
            ++text_index_;
            msg_visible_ = true;
            select_texts_.clear();  // 进入下一句正文时收起选择支界面
            waiting_ = true;
        } else if (c.name == "name") {
            // { "name", name="篤志", text="笃志" }：中文显示名，供随后无名字的 text 使用
            const LuaVal* v = c.params.get("text");
            if (!v) v = c.params.get("name");
            if (v) pending_name_ = v->str();
        } else if (c.name == "msgoff") {
            msg_visible_ = false;
            cur_text_.clear();
            mw_face_img_ = Image{}; mw_face_cur_.clear(); mw_face_key_.clear();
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
            movie_img_ = Image{};
            movie_frame_ms_ = 33;
            if (!movie_name_.empty()) {
                std::vector<uint8_t> raw;
                bool got = pfs_.read("movie/" + movie_name_ + ".dat", raw) ||
                           pfs_.read("movie/" + movie_name_, raw);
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
            const LuaVal* idv = c.params.get("id");
            if (!idv || idv->integer() < 0) { sprites_.clear(); faces_.clear(); }
            else { sprites_.erase(idv->integer()); faces_.erase(idv->integer()); }
        } else if (c.name == "savetitle") {
            const LuaVal* v = c.params.get("text");
            if (v) chapter_ = v->str();
        } else if (c.name == "ex") {
            // ex func="wait" / time=ms：真实等待（期间动画过场/转场/淡入继续推进；点击可跳过）
            ++stats_.waits;
            const LuaVal* tv = c.params.get("time");
            int ms = tv ? tv->integer() : 0;
            if (ms > 0 && (!(auto_click_ || skip_mode_) || !wait_skippable_)) {
                wait_ms_ = ms;
                waiting_ = true;
            }
        } else if (c.name == "quake" || c.name == "cgact") {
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
        } else if (c.name == "select") {
            // 选择支：{ "select", label="sel_0101", text="坚持说自己没看见" }
            // 骨架用 mw/select 底图 + font.select 居中显示中文选项（--auto 自动过，不做 label 跳转）
            const LuaVal* tv = c.params.get("text");
            if (tv && !tv->str().empty()) {
                ++stats_.selects;
                select_texts_.push_back(tv->str());
                msg_visible_ = true;
                waiting_ = true;
            }
        } else if (c.name == "bgm" || c.name == "se" || c.name == "vo" || c.name == "sysvo") {
            ++stats_.audios;  // 音频解码/播放未实现，命令本身已识别
        } else if (c.name == "msg") {
            msg_visible_ = true;  // no=1/2 窗口样式差异骨架不还原
        } else if (c.name == "rt2" ||
                   c.name == "cacheclear" || c.name == "systemflag" || c.name == "vostop" ||
                   c.name == "ruby" || c.name == "fgf" || c.name == "eval" ||
                   c.name == "sceneend" || c.name == "staffroll" || c.name == "selback" ||
                   c.name == "brandlogo" || c.name == "menuoff" || c.name == "autoplay" ||
                   c.name == "skipstop" || c.name == "keyskip") {
            // 已识别（39 种 ast 命令全覆盖）：过渡/立绘动作/注音/表达式/场景结束/
            // 片尾/选择背景/品牌 LOGO/菜单/自动播放/跳过控制等，骨架按已处理跳过
        } else if (c.name == "excall") {
            // 章末跳转：excall file=N -> script/%04d.ast（少量字符串名走 script/<name>.ast）
            const LuaVal* fv = c.params.get("file");
            std::string target;
            if (fv && fv->type == LuaVal::Str && !fv->s.empty()) {
                target = "script/" + fv->s + ".ast";
            } else {
                int n = fv ? fv->integer() : 0;
                if (n > 0) {
                    char buf[64];
                    std::snprintf(buf, sizeof(buf), "script/%04d.ast", n);
                    target = buf;
                }
            }
            std::string serr;
            if (!target.empty() && append_script(target, &serr)) {
                ++stats_.scripts;
                stats_.commands = (int)cmds_.size();
                stats_.texts = (int)texts_.size();
                log_line("excall -> " + target);
            }
            break;  // append_script 可能重分配 cmds_，不再持有 c 的引用
        } else {
            unsupported_.insert(c.name);
            stats_.unsupported = (int)unsupported_.size();
        }
    }
    if (pc_ >= cmds_.size() && !waiting_) finished_ = true;
    render(frame);
    if (finished_) { err_ = "artemis: script ended"; return false; }
    return true;
}

void ArtemisEngine::render(Frame& frame) {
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
            if (mw_face_img_.width > 0) {  // 对话框左侧人物头像（mw.face = mw.1.fa 层：底图 mw.0 之上、名字板 mw.1.fb 与按钮/文字之下）
                double sx = (double)width_ / 1920.0, sy = (double)height_ / 1080.0;
                int dw = (int)(mw_face_img_.width * sx + 0.5), dh = (int)(mw_face_img_.height * sy + 0.5);
                surf_.blit_bgra_scaled(mw_face_img_, (int)(mw_face_x_ * sx), (int)(mw_face_y_ * sy),
                                       std::max(1, dw), std::max(1, dh));
            }
            if (const UiPart* p = ui_part(mw_parts_, "name01")) draw_ui_part(*p);
            static const char* kAdvOrder[] = {"bt_obj1", "help",  "bt_qsave",   "bt_qload", "bt_save",
                                              "bt_load", "bt_conf", "bt_back",    "bt_auto",  "bt_skip",
                                              "bt_obj2", "bt_lock", "bt_close",   "bt_voice", "bt_favo",
                                              "bt_selback", "bt_selnext"};
            for (const char* k : kAdvOrder)
                if (const UiPart* p = ui_part(adv_parts_, k)) draw_ui_part(*p);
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
    }
    if (!select_texts_.empty()) draw_select_ui();
    if (flash_frames_) {
        surf_.fill_rect(0, 0, width_, height_, 255, 255, 255, 55 * flash_frames_);
        --flash_frames_;
    }
    if (!colortone_.empty())
        surf_.fill_rect(0, 0, width_, height_, 240, 200, 140, 55);  // sepia/monocro 色调近似
    stats_.width = width_; stats_.height = height_;
    surf_.to_frame(frame);
}

REGISTER_ENGINE(ArtemisEngine, "artemis", "Artemis Engine (PFS)")

}  // namespace vgemu
