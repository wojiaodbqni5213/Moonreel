// VGEmu core — TyranoScript 引擎骨架实现
// 语义参考 ShikemokuMK/tyranoscript（官方 Ver 6.00）：
//   tyrano/plugins/kag/kag.tag.js（标签参数）、data/system/Config.tjs（配置）、data/scenario/*.ks（脚本）
// 只实现可跑通官方示例 data/ 的标签子集；未实现标签记录到 log_ 与 stats_.unsupported。
#include "vgemu/tyrano_engine.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "vgemu/audio.h"
#include "vgemu/fsutil.h"
#include "vgemu/image_io.h"

namespace vgemu {
namespace {

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

std::string lower(std::string s) {
    for (auto& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

bool starts_with(const std::string& s, const char* p) {
    size_t n = std::strlen(p);
    return s.size() >= n && s.compare(0, n, p) == 0;
}

struct Rgb {
    uint8_t r = 255, g = 255, b = 255;
};

Rgb parse_color(const std::string& raw, Rgb def = {255, 255, 255}) {
    std::string s = lower(trim(raw));
    if (s.empty()) return def;
    if (s[0] == '#' || starts_with(s, "0x")) {
        std::string h = s[0] == '#' ? s.substr(1) : s.substr(2);
        if (h.size() == 3) h = std::string{h[0], h[0], h[1], h[1], h[2], h[2]};
        if (h.size() >= 6) {
            auto hexv = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                return 0;
            };
            Rgb c;
            c.r = (uint8_t)(hexv(h[0]) * 16 + hexv(h[1]));
            c.g = (uint8_t)(hexv(h[2]) * 16 + hexv(h[3]));
            c.b = (uint8_t)(hexv(h[4]) * 16 + hexv(h[5]));
            return c;
        }
        return def;
    }
    if (starts_with(s, "rgb(")) {
        int r = 0, g = 0, b = 0;
        if (std::sscanf(s.c_str() + 4, "%d,%d,%d", &r, &g, &b) == 3)
            return {(uint8_t)std::clamp(r, 0, 255), (uint8_t)std::clamp(g, 0, 255), (uint8_t)std::clamp(b, 0, 255)};
        return def;
    }
    if (s == "white") return {255, 255, 255};
    if (s == "black") return {0, 0, 0};
    if (s == "red") return {255, 0, 0};
    if (s == "green") return {0, 128, 0};
    if (s == "blue") return {0, 0, 255};
    if (s == "yellow") return {255, 255, 0};
    if (s == "cyan" || s == "aqua") return {0, 255, 255};
    if (s == "magenta" || s == "fuchsia") return {255, 0, 255};
    if (s == "pink") return {255, 192, 203};
    if (s == "orange") return {255, 165, 0};
    if (s == "purple") return {128, 0, 128};
    if (s == "gray" || s == "grey") return {128, 128, 128};
    if (s == "silver") return {192, 192, 192};
    if (s == "lime") return {0, 255, 0};
    if (s == "navy") return {0, 0, 128};
    if (s == "teal") return {0, 128, 128};
    if (s == "maroon") return {128, 0, 0};
    if (s == "olive") return {128, 128, 0};
    if (s == "transparent") return {0, 0, 0};
    return def;
}

bool read_rel(const GameSource& src, const std::string& rel, std::vector<uint8_t>& out) {
    if (src.read_file) return src.read_file(rel, out);
    std::string path = src.root;
    if (!path.empty() && path.back() != '/' && path.back() != '\\') path.push_back('/');
    path += rel;
    return read_file_utf8(path, out);
}

bool has_rel(const GameSource& src, const std::string& rel) {
    if (src.file_size) {
        uint64_t sz = 0;
        if (src.file_size(rel, sz)) return true;
    }
    std::vector<uint8_t> tmp;
    return read_rel(src, rel, tmp);
}

bool parse_number(const std::string& s, double& out) {
    std::string t = trim(s);
    if (t.empty()) return false;
    char* end = nullptr;
    double v = std::strtod(t.c_str(), &end);
    if (end == t.c_str() || *end != '\0') return false;
    out = v;
    return true;
}

int parseInt(const std::string& s, int def = 0) {
    std::string t = trim(s);
    if (t.empty()) return def;
    return std::atoi(t.c_str());
}

}  // namespace

// ============================================================================
// 生命周期
// ============================================================================

TyranoEngine::TyranoEngine() = default;
TyranoEngine::~TyranoEngine() = default;

void TyranoEngine::reset_state() {
    finished_ = false;
    err_.clear();
    status_.clear();
    log_.clear();
    stats_ = TyranoStats{};
    width_ = 1280;
    height_ = 720;
    default_font_size_ = 28;
    ch_speed_ = 30;
    title_.clear();
    scripts_.clear();
    macros_.clear();
    script_ = nullptr;
    cur_script_.clear();
    pc_ = 0;
    call_stack_.clear();
    macro_depth_ = 0;
    page_.clear();
    logged_page_size_ = 0;
    cur_speaker_.clear();
    page_speaker_.clear();
    page_has_speaker_ = false;
    font_size_ = def_size_ = 28;
    font_r_ = font_g_ = font_b_ = 255;
    font_bold_ = def_bold_ = false;
    def_r_ = def_g_ = def_b_ = 255;
    message_visible_default_ = true;
    layers_.clear();
    layer_order_.clear();
    charas_.clear();
    ptexts_.clear();
    name_ptext_.clear();
    buttons_.clear();
    menu_visible_ = true;
    menu_img_ = Image{};
    menu_img_tried_ = false;
    wait_ = Wait::None;
    page_clear_on_wake_ = false;
    clock_ms_ = 0;
    wait_until_ms_ = 0;
    pointer_x_ = pointer_y_ = 0;
    pointer_valid_ = false;
    auto_click_timer_ = 0;
    auto_click_phase_ = 0;
    glyph_cache_.clear();
    bgm_ = Bgm{};
    vars_.clear();
    unsupported_seen_.clear();
    ui_mode_ = 0;
    ui_msg_.clear();
    ui_msg_until_ms_ = 0;
    ui_swallow_up_ = false;
    settings_.clear();
    bgm_gain_ = 1.0f;
    text_speed_ms_ = 0;
}

void TyranoEngine::set_glyph_raster(SoftGlyphRaster r) {
    glyph_ = std::move(r);
    glyph_cache_.clear();
}

void TyranoEngine::set_pointer(int x, int y) {
    pointer_x_ = x;
    pointer_y_ = y;
    pointer_valid_ = true;
}

// ============================================================================
// 指纹识别
// ============================================================================

int TyranoEngine::probe(const GameSource& src) const {
    int score = 0;
    bool any = false;
    if (has_rel(src, "index.html")) { score += 15; any = true; }
    if (has_rel(src, "tyrano/tyrano.js")) { score += 15; any = true; }
    if (has_rel(src, "tyrano/plugins/kag/kag.js")) { score += 15; any = true; }
    if (has_rel(src, "data/system/Config.tjs")) { score += 25; any = true; }
    if (has_rel(src, "data/scenario/first.ks")) { score += 25; any = true; }
    if (!any) return 0;
    if (score < 50) score = 0;  // 只有零星文件不认
    return score;
}

// ============================================================================
// 配置 / 脚本读取
// ============================================================================

bool TyranoEngine::read_text_file(const std::string& rel, std::string& out) const {
    std::vector<uint8_t> bytes;
    if (!read_rel(src_, rel, bytes)) return false;
    if (game_cfg_.text.has_encoding) {
        std::string dec, derr; TextEncoding used = TextEncoding::Unknown;
        if (game_config_decode_text(game_cfg_, bytes.data(), bytes.size(), dec, &used, &derr)) {
            std::fprintf(stderr, "[vgemu_config] text decoded as %s: %s\n", text_encoding_name(used), rel.c_str());
            out.swap(dec); return true;
        }
        // 显式编码严格失败：不换别的编码悄悄解，记录诊断后返回空（由调用方报脚本不可读）
        // 说明：game_config_decode_text 已写 stderr "[vgemu_config] ..."
        return false;
    }
    out.assign(bytes.begin(), bytes.end());
    if (out.size() >= 3 && (uint8_t)out[0] == 0xEF && (uint8_t)out[1] == 0xBB && (uint8_t)out[2] == 0xBF)
        out.erase(0, 3);
    return true;
}

bool TyranoEngine::has_file(const std::string& rel) const {
    return has_rel(src_, rel);
}

bool TyranoEngine::load_config() {
    std::string text;
    if (!read_text_file("data/system/Config.tjs", text)) return false;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t eol = text.find('\n', pos);
        if (eol == std::string::npos) eol = text.size();
        std::string line = trim(text.substr(pos, eol - pos));
        pos = eol + 1;
        if (line.empty() || line[0] != ';') continue;
        std::string body = trim(line.substr(1));
        size_t eq = body.find('=');
        if (eq == std::string::npos) continue;
        std::string key = trim(body.substr(0, eq));
        std::string val = trim(body.substr(eq + 1));
        // 去行尾注释
        size_t sc = val.find(';');
        if (sc != std::string::npos) val = trim(val.substr(0, sc));
        size_t sl = val.find("//");
        if (sl != std::string::npos) val = trim(val.substr(0, sl));
        if (val.size() >= 2 && ((val.front() == '"' && val.back() == '"') || (val.front() == '\'' && val.back() == '\'')))
            val = val.substr(1, val.size() - 2);
        if (key == "System.title") {
            title_ = val;
        } else if (key == "scWidth") {
            width_ = std::clamp(std::atoi(val.c_str()), 64, 8192);
        } else if (key == "scHeight") {
            height_ = std::clamp(std::atoi(val.c_str()), 64, 8192);
        } else if (key == "defaultFontSize") {
            default_font_size_ = std::clamp(std::atoi(val.c_str()), 8, 200);
        } else if (key == "chSpeed") {
            ch_speed_ = std::max(0, std::atoi(val.c_str()));
        }
    }
    // 画面尺寸兜底（旧版 Config.tjs 或缺失字段）
    return true;
}

bool TyranoEngine::start(const GameSource& src, std::string* err) {
    src_ = src;
    reset_state();
    // R7-09: per-game 外置配置（json > env > auto）。
    if (!load_vgemu_config(src.root, game_cfg_)) { err_ = "vgemu_config: " + game_cfg_.error; if (err) *err = err_; return false; }
    for (const auto& n : game_cfg_.notes) log_line("[vgemu_config] " + n);
    if (game_cfg_.text.has_font_file) {
        std::string fp, fe;
        if (game_config_resolve_font(game_cfg_, src.root, fp, &fe)) log_line("[vgemu_config] font_file=" + fp + " (字体族覆盖由平台字形光栅/宿主消费；[font] 标签仍优先)");
        else log_line("[vgemu_config] font ignored: " + fe);
    }
    load_config();
    ui_reload_settings();
    stats_.width = width_;
    stats_.height = height_;
    stats_.title = title_;
    font_size_ = def_size_ = default_font_size_;
    // 默认图层：base / message0
    {
        Layer& base = get_layer("base");
        base.visible = true;
        Layer& m = get_layer("message0");
        m.has_pos = true;
        m.left = 40;
        m.top = std::max(0, height_ - 210);
        m.width = std::max(80, width_ - 80);
        m.height = 200;
        m.margint = 20;
        m.marginl = 40;
        m.marginr = 40;
        m.marginb = 20;
        m.visible = message_visible_default_;
    }
    Script* sc = nullptr;
    std::string lerr;
    if (!load_script("first.ks", sc, &lerr)) {
        err_ = "tyrano: cannot load data/scenario/first.ks (" + lerr + ")";
        if (err) *err = err_;
        return false;
    }
    script_ = sc;
    cur_script_ = sc->name;
    stats_.first_script = sc->name;
    pc_ = 0;
    // 定位首个标签或起始（first.ks 通常从 0 开始执行）
    running_ = true;
    log_line("start tyrano " + std::to_string(width_) + "x" + std::to_string(height_) + " title=" + title_ +
             " script=" + cur_script_);
    status_ = "script=" + cur_script_ + " pc=0";
    return true;
}

// ============================================================================
// .ks 词法/语法
// ============================================================================

void TyranoEngine::parse_tag_body(const std::string& body_in, Token& out, int line) {
    out.kind = Token::Tag;
    out.line = line;
    std::string body = trim(body_in);
    size_t i = 0, n = body.size();
    while (i < n && !std::isspace((unsigned char)body[i])) ++i;
    out.tag = lower(body.substr(0, i));
    auto skip_ws = [&]() {
        while (i < n && std::isspace((unsigned char)body[i])) ++i;
    };
    while (true) {
        skip_ws();
        if (i >= n) break;
        size_t ks = i;
        while (i < n && body[i] != '=' && !std::isspace((unsigned char)body[i])) ++i;
        std::string key = lower(body.substr(ks, i - ks));
        skip_ws();
        std::string val;
        if (i < n && body[i] == '=') {
            ++i;
            skip_ws();
            if (i < n && (body[i] == '"' || body[i] == '\'')) {
                char q = body[i++];
                std::string v;
                while (i < n && body[i] != q) {
                    if (body[i] == '\\' && i + 1 < n && (body[i + 1] == q || body[i + 1] == '\\')) {
                        v.push_back(body[i + 1]);
                        i += 2;
                    } else {
                        v.push_back(body[i++]);
                    }
                }
                if (i < n) ++i;
                val = v;
            } else {
                size_t vs = i;
                while (i < n && !std::isspace((unsigned char)body[i])) ++i;
                val = body.substr(vs, i - vs);
            }
        } else if (key.empty()) {
            ++i;  // 跳过异常字符，防止死循环
            continue;
        }
        if (!key.empty()) out.params[key] = val;
    }
}

void TyranoEngine::parse_ks(const std::string& src, Script& sc) {
    size_t i = 0, n = src.size();
    int line = 1;
    bool line_start = true;
    std::string text;

    auto flush_text = [&]() {
        std::string t = trim(text);
        text.clear();
        if (t.empty()) return;
        Token tok;
        tok.kind = Token::Text;
        tok.text = t;
        tok.line = line;
        sc.tokens.push_back(std::move(tok));
    };

    while (i < n) {
        char c = src[i];
        if (line_start) {
            if (c == ' ' || c == '\t' || c == '\r') { ++i; continue; }
            if (c == '\n') { ++i; ++line; continue; }
            if (c == ';') {
                while (i < n && src[i] != '\n') ++i;
                continue;
            }
            line_start = false;
            if (c == '*') {
                flush_text();
                size_t a = i + 1;
                while (i < n && src[i] != '\n' && src[i] != '\r') ++i;
                std::string name = trim(src.substr(a, i - a));
                if (!name.empty()) {
                    Token tok;
                    tok.kind = Token::Label;
                    tok.text = name;
                    tok.line = line;
                    sc.labels[name] = (int)sc.tokens.size();
                    sc.tokens.push_back(std::move(tok));
                }
                line_start = true;  // 下一字符是换行（或 EOF）
                continue;
            }
            if (c == '#') {
                flush_text();
                size_t a = i + 1;
                while (i < n && src[i] != '\n' && src[i] != '\r') ++i;
                std::string name = trim(src.substr(a, i - a));
                Token tok;
                tok.kind = Token::Tag;
                tok.tag = "speaker";
                tok.params["name"] = name;
                tok.line = line;
                sc.tokens.push_back(std::move(tok));
                line_start = true;
                continue;
            }
            if (c == '@') {
                flush_text();
                size_t a = i + 1;
                while (i < n && src[i] != '\n' && src[i] != '\r') ++i;
                std::string body = trim(src.substr(a, i - a));
                if (!body.empty()) {
                    Token tok;
                    parse_tag_body(body, tok, line);
                    if (tok.tag == "iscript") {
                        // 跳过脚本体
                    } else {
                        sc.tokens.push_back(std::move(tok));
                    }
                }
                line_start = true;
                continue;
            }
        }
        if (c == '\n') { ++i; ++line; line_start = true; continue; }
        if (c == '\r') { ++i; continue; }
        if (c == '[') {
            size_t j = i + 1;
            char q = 0;
            while (j < n) {
                char ch = src[j];
                if (q) {
                    if (ch == q) q = 0;
                } else if (ch == '"' || ch == '\'') {
                    q = ch;
                } else if (ch == ']') {
                    break;
                }
                ++j;
            }
            std::string body = src.substr(i + 1, j > i + 1 ? j - i - 1 : 0);
            flush_text();
            Token tok;
            parse_tag_body(body, tok, line);
            i = (j < n) ? j + 1 : n;
            if (tok.tag == "iscript") {
                // 原始 JS 直到 [endscript]：忽略内容（含其中的 [ ] 数组下标）
                std::string rest = lower(src.substr(i));
                size_t pos = rest.find("[endscript]");
                if (pos == std::string::npos) {
                    i = n;
                } else {
                    // 统计行号
                    for (size_t k = i; k < i + pos + 11 && k < n; ++k)
                        if (src[k] == '\n') ++line;
                    i = i + pos + 11;
                }
                continue;
            }
            if (tok.tag == "endscript") continue;
            sc.tokens.push_back(std::move(tok));
            continue;
        }
        text.push_back(c);
        ++i;
    }
    flush_text();
    // 统计
    for (const auto& t : sc.tokens) {
        if (t.kind == Token::Tag) stats_.tags++;
    }
    stats_.lines += (int)sc.tokens.size();
    for (const auto& kv : sc.labels) (void)kv;
}

bool TyranoEngine::load_script(const std::string& name_in, Script*& out, std::string* err) {
    std::string name = trim(name_in);
    if (name.empty()) name = "first.ks";
    std::string key = lower(name);
    auto it = scripts_.find(key);
    if (it != scripts_.end()) {
        out = it->second.get();
        return true;
    }
    std::vector<std::string> cands;
    cands.push_back("data/scenario/" + name);
    if (lower(name).size() < 3 || lower(name).substr(lower(name).size() - 3) != ".ks")
        cands.push_back("data/scenario/" + name + ".ks");
    std::string text;
    bool ok = false;
    for (const auto& rel : cands) {
        if (read_text_file(rel, text)) { ok = true; break; }
    }
    if (!ok) {
        // 允许带目录前缀（例如 "scenario/xxx.ks"）
        if (read_text_file("data/" + name, text)) ok = true;
    }
    if (!ok) {
        if (err) *err = "script not found: " + name;
        return false;
    }
    auto sc = std::make_unique<Script>();
    sc->name = name;
    Script* raw = sc.get();
    parse_ks(text, *sc);
    stats_.labels += (int)sc->labels.size();
    scripts_[key] = std::move(sc);
    out = raw;
    return true;
}

// ============================================================================
// 图层/资源
// ============================================================================

TyranoEngine::Layer& TyranoEngine::get_layer(const std::string& name) {
    auto it = layers_.find(name);
    if (it != layers_.end()) return it->second;
    Layer L;
    if (name == "message0" || starts_with(name, "message")) {
        L.visible = message_visible_default_;
    } else {
        L.visible = true;
    }
    layer_order_.push_back(name);
    auto res = layers_.emplace(name, std::move(L));
    return res.first->second;
}

bool TyranoEngine::load_image_asset(const std::string& rel, Image& out, std::string* err) {
    std::vector<uint8_t> bytes;
    if (!read_rel(src_, rel, bytes)) {
        if (err) *err = "not found: " + rel;
        return false;
    }
    std::string derr;
    if (!decode_image_auto(bytes.data(), bytes.size(), out, &derr)) {
        if (err) *err = "decode failed: " + rel + " (" + derr + ")";
        return false;
    }
    return true;
}

bool TyranoEngine::load_bg(const std::string& storage) {
    if (storage.empty()) return false;
    Layer& base = get_layer("base");
    Image img;
    std::string e;
    bool ok = load_image_asset("data/bgimage/" + storage, img, &e);
    if (!ok) {
        // 容错：storage 可能带 bgimage/ 前缀
        if (starts_with(lower(storage), "bgimage/"))
            ok = load_image_asset("data/" + storage, img, &e);
    }
    if (!ok) {
        stats_.images_failed++;
        log_line("bg FAIL: " + storage + " (" + e + ")");
        base.has_img = false;  // 不让上一幕背景残留（真实图像解码失败时清空为黑底）
        base.storage.clear();
        return false;
    }
    base.img = std::move(img);
    base.has_img = true;
    base.img_w = base.img.width;
    base.img_h = base.img.height;
    base.storage = storage;
    base.img_dir = "bgimage";
    base.visible = true;
    stats_.images_loaded++;
    log_line("bg " + storage + " " + std::to_string(base.img_w) + "x" + std::to_string(base.img_h));
    return true;
}

bool TyranoEngine::load_layer_image(Layer& layer, const std::string& storage, const std::string& dir) {
    if (storage.empty()) return false;
    Image img;
    std::string e;
    bool ok = load_image_asset("data/" + dir + "/" + storage, img, &e);
    if (!ok && dir == "image") {
        // image 标签容错：尝试 fgimage/ 与 bgimage/
        if (load_image_asset("data/fgimage/" + storage, img, &e)) ok = true;
    }
    if (!ok) {
        stats_.images_failed++;
        log_line("image FAIL: " + dir + "/" + storage);
        return false;
    }
    layer.img = std::move(img);
    layer.has_img = true;
    layer.img_w = layer.img.width;
    layer.img_h = layer.img.height;
    layer.storage = storage;
    layer.img_dir = dir;
    layer.visible = true;
    stats_.images_loaded++;
    log_line("image " + dir + "/" + storage + " " + std::to_string(layer.img_w) + "x" + std::to_string(layer.img_h));
    return true;
}

bool TyranoEngine::load_button_image(Button& b, const std::string& storage) {
    if (storage.empty()) return false;
    Image img;
    std::string e;
    if (!load_image_asset("data/image/" + storage, img, &e)) {
        stats_.images_failed++;
        log_line("button image FAIL: " + storage);
        return false;
    }
    b.img = std::move(img);
    b.has_img = true;
    b.w = b.img.width;
    b.h = b.img.height;
    b.graphic = storage;
    stats_.images_loaded++;
    return true;
}

bool TyranoEngine::load_bgm(const std::string& storage) {
    if (storage.empty()) return false;
    std::vector<uint8_t> bytes;
    if (!read_rel(src_, "data/bgm/" + storage, bytes)) {
        log_line("bgm FAIL (missing): " + storage);
        return false;
    }
    OggPcm pcm;
    if (!decode_ogg(bytes.data(), bytes.size(), pcm) || pcm.frames() == 0) {
        log_line("bgm FAIL (unsupported format, only OGG): " + storage);
        return false;
    }
    bgm_.pcm = std::move(pcm);
    bgm_.pos = 0;
    bgm_.playing = true;
    bgm_.storage = storage;
    log_line("bgm " + storage + " sr=" + std::to_string(bgm_.pcm.sample_rate));
    return true;
}

// ============================================================================
// 按钮
// ============================================================================

void TyranoEngine::add_button(const Token& t) {
    auto getp = [&](const char* k, const char* def = "") {
        auto it = t.params.find(k);
        return it == t.params.end() ? std::string(def) : subst_params(it->second);
    };
    Button b;
    b.x = parseInt(getp("x"));
    b.y = parseInt(getp("y"));
    b.storage = getp("storage");
    b.target = getp("target");
    b.role = getp("role");
    b.enterimg = getp("enterimg");
    std::string g = getp("graphic");
    if (!g.empty()) load_button_image(b, g);
    if (b.w <= 0) b.w = 120;
    if (b.h <= 0) b.h = 40;
    buttons_.push_back(std::move(b));
}

void TyranoEngine::add_glink(const Token& t) {
    auto getp = [&](const char* k, const char* def = "") {
        auto it = t.params.find(k);
        return it == t.params.end() ? std::string(def) : subst_params(it->second);
    };
    Button b;
    b.is_link = true;
    b.x = parseInt(getp("x"));
    b.y = parseInt(getp("y"));
    b.size = parseInt(getp("size", "24"), 24);
    if (b.size < 8) b.size = 8;
    Rgb c = parse_color(getp("color", "blue"), {0, 0, 255});
    b.r = c.r; b.g = c.g; b.b = c.b;
    b.text = getp("text");
    b.storage = getp("storage");
    b.target = getp("target");
    int w = parseInt(getp("width", "0"));
    b.w = w > 0 ? w : std::max(40, soft_text_width(b.text, b.size) + 8);
    b.h = b.size + 12;
    buttons_.push_back(std::move(b));
}

bool TyranoEngine::click_buttons() {
    if (buttons_.empty()) return false;
    int px = pointer_x_, py = pointer_y_;
    for (int i = (int)buttons_.size() - 1; i >= 0; --i) {
        const Button& b = buttons_[i];
        if (px >= b.x && px < b.x + b.w && py >= b.y && py < b.y + b.h) {
            Button copy = b;
            wait_ = Wait::None;
            page_clear_on_wake_ = false;
            log_line("button click at " + std::to_string(px) + "," + std::to_string(py) + " storage=" + copy.storage +
                     " target=" + copy.target + " role=" + copy.role);
            if (!copy.storage.empty() || !copy.target.empty()) {
                exec_jump(copy.storage, copy.target, false);
            } else if (!copy.role.empty()) {
                // R10-13: 系统按钮 role 接通用菜单（save/load/config 等）
                std::string role = lower(copy.role);
                if (role == "save" || role == "quicksave") ui_open(2);
                else if (role == "load" || role == "quickload") ui_open(3);
                else if (role == "config" || role == "setting" || role == "settings") ui_open(4);
                else if (role == "menu") ui_open(1);
                else log_line("button role unimplemented: " + copy.role);
            }
            return true;
        }
    }
    return false;
}

void TyranoEngine::clear_fix() {
    buttons_.clear();
    for (auto& kv : layers_) {
        const std::string& n = kv.first;
        if (n == "base" || starts_with(n, "message")) continue;
        kv.second.has_img = false;
        kv.second.storage.clear();
    }
    for (auto it = ptexts_.begin(); it != ptexts_.end();) {
        if (it->second.layer != "message0" || it->second.name == name_ptext_) ++it;
        else it = ptexts_.erase(it);
    }
}

// ============================================================================
// 宏参数替换 / 表达式
// ============================================================================

std::string TyranoEngine::subst_params(const std::string& v) const {
    if (call_stack_.empty() || !call_stack_.back().is_macro) return v;
    if (v.find('%') == std::string::npos) return v;
    const auto& args = call_stack_.back().args;
    std::string out;
    size_t i = 0, n = v.size();
    while (i < n) {
        if (v[i] != '%') { out.push_back(v[i++]); continue; }
        ++i;
        size_t a = i;
        while (i < n && (std::isalnum((unsigned char)v[i]) || v[i] == '_')) ++i;
        std::string key = v.substr(a, i - a);
        std::string def;
        if (i < n && v[i] == '|') {
            ++i;
            size_t b = i;
            while (i < n && !std::isspace((unsigned char)v[i])) ++i;
            def = v.substr(b, i - b);
        }
        auto it = args.find(key);
        if (it != args.end() && !it->second.empty()) out += it->second;
        else out += def;
    }
    return out;
}

bool TyranoEngine::eval_exp(const std::string& raw) const {
    std::string e = trim(subst_params(raw));
    if (e.empty()) return false;
    bool neg = false;
    if (e[0] == '!') { neg = true; e = trim(e.substr(1)); }
    auto resolve = [&](const std::string& tok, bool& numeric, double& num, std::string& str) {
        std::string t = trim(tok);
        numeric = false;
        num = 0;
        str.clear();
        if (t.size() >= 2 && ((t.front() == '"' && t.back() == '"') || (t.front() == '\'' && t.back() == '\''))) {
            str = t.substr(1, t.size() - 2);
            return;
        }
        if (parse_number(t, num)) {
            numeric = true;
            return;
        }
        if (starts_with(t, "f.")) {
            auto it = vars_.find(t.substr(2));
            num = it == vars_.end() ? 0 : (double)it->second;
            numeric = true;
            return;
        }
        if (starts_with(t, "sf.") || starts_with(t, "tf.")) {
            str.clear();  // 字符串变量未建模
            return;
        }
        if (lower(t) == "true") { num = 1; numeric = true; return; }
        if (lower(t) == "false") { num = 0; numeric = true; return; }
        str = t;
    };
    auto result = [&](bool v) { return neg ? !v : v; };
    struct Op { const char* s; };
    const char* ops[] = {"==", "!=", ">=", "<=", ">", "<"};
    size_t op_pos = std::string::npos;
    std::string op;
    for (const char* o : ops) {
        // 引号外查找
        bool inq = false;
        char q = 0;
        size_t n = e.size(), ol = std::strlen(o);
        for (size_t i = 0; i + ol <= n; ++i) {
            char c = e[i];
            if (inq) { if (c == q) inq = false; continue; }
            if (c == '"' || c == '\'') { q = c; inq = true; continue; }
            if (e.compare(i, ol, o) == 0) { op_pos = i; op = o; break; }
        }
        if (op_pos != std::string::npos) break;
    }
    if (op_pos == std::string::npos) {
        bool numeric;
        double num;
        std::string str;
        resolve(e, numeric, num, str);
        return result(numeric ? num != 0.0 : !str.empty());
    }
    std::string lhs = trim(e.substr(0, op_pos));
    std::string rhs = trim(e.substr(op_pos + op.size()));
    bool ln, rn;
    double ld, rd;
    std::string ls, rs;
    resolve(lhs, ln, ld, ls);
    resolve(rhs, rn, rd, rs);
    if (ln && rn) {
        if (op == "==") return result(ld == rd);
        if (op == "!=") return result(ld != rd);
        if (op == ">=") return result(ld >= rd);
        if (op == "<=") return result(ld <= rd);
        if (op == ">") return result(ld > rd);
        if (op == "<") return result(ld < rd);
    }
    if (ln != rn) {
        // 数字与字符串混比：字符串侧做数字尝试
        if (ln && !rn) {
            double v;
            if (parse_number(rs, v)) rd = v, rn = true;
        } else if (!ln && rn) {
            double v;
            if (parse_number(ls, v)) ld = v, ln = true;
        }
        if (ln && rn) {
            if (op == "==") return result(ld == rd);
            if (op == "!=") return result(ld != rd);
            return false;
        }
    }
    if (op == "==") return result(ls == rs);
    if (op == "!=") return result(ls != rs);
    return result(false);
}

void TyranoEngine::skip_to_if_end(int start_idx) {
    int depth = 1;
    const auto& toks = script_->tokens;
    size_t i = (size_t)start_idx + 1;
    for (; i < toks.size(); ++i) {
        if (toks[i].kind != Token::Tag) continue;
        const std::string& tg = toks[i].tag;
        if (tg == "if") {
            ++depth;
        } else if (tg == "endif") {
            if (--depth == 0) { pc_ = (int)i + 1; return; }
        } else if (depth == 1 && tg == "elsif") {
            auto it = toks[i].params.find("exp");
            if (it != toks[i].params.end() && eval_exp(it->second)) {
                pc_ = (int)i + 1;
                return;
            }
        } else if (depth == 1 && tg == "else") {
            pc_ = (int)i + 1;
            return;
        }
    }
    pc_ = (int)i;
}

void TyranoEngine::invoke_macro(const std::string& name, const std::map<std::string, std::string>& args) {
    auto it = macros_.find(name);
    if (it == macros_.end() || !it->second.script) return;
    CallFrame f;
    f.script = script_;
    f.script_name = cur_script_;
    f.pc = pc_ + 1;
    f.is_macro = true;
    for (const auto& kv : args)
        if (kv.first != "name") f.args[kv.first] = subst_params(kv.second);
    call_stack_.push_back(std::move(f));
    script_ = it->second.script.get();
    cur_script_ = script_->name;
    pc_ = 0;
    macro_depth_++;
    log_line("macro " + name);
}

void TyranoEngine::exec_if(const Token& t, size_t owner_index) {
    auto it = t.params.find("exp");
    bool v = (it != t.params.end()) && eval_exp(it->second);
    if (v) {
        pc_ = (int)owner_index + 1;
    } else {
        skip_to_if_end((int)owner_index);
    }
}

// ============================================================================
// 页面文本
// ============================================================================

void TyranoEngine::page_append(const std::string& text) {
    if (text.empty()) return;
    if (text == "\n") {
        Run r;
        r.text = "\n";
        r.size = font_size_;
        r.r = font_r_; r.g = font_g_; r.b = font_b_;
        r.bold = font_bold_;
        page_.push_back(std::move(r));
        return;
    }
    if (!page_has_speaker_) {
        page_speaker_ = cur_speaker_;
        page_has_speaker_ = true;
    }
    Run r;
    r.text = text;
    r.size = font_size_;
    r.r = font_r_; r.g = font_g_; r.b = font_b_;
    r.bold = font_bold_;
    page_.push_back(std::move(r));
}

void TyranoEngine::page_clear() {
    page_.clear();
    page_speaker_.clear();
    page_has_speaker_ = false;
    logged_page_size_ = 0;
}

void TyranoEngine::flush_text_log() {
    if (page_.empty() || logged_page_size_ == page_.size()) return;
    std::string s;
    for (const auto& r : page_) s += r.text;
    s = trim(s);
    if (!s.empty()) {
        log_line(std::string("text") + (page_speaker_.empty() ? "" : "[" + page_speaker_ + "]") + ": " + s);
    }
    logged_page_size_ = page_.size();
}

// ============================================================================
// 跳转 / 执行
// ============================================================================

void TyranoEngine::exec_jump(const std::string& storage_in, const std::string& target_in, bool is_call) {
    std::string storage = trim(subst_params(storage_in));
    std::string target = trim(subst_params(target_in));
    if (is_call) {
        CallFrame f;
        f.script = script_;
        f.script_name = cur_script_;
        f.pc = pc_ + 1;
        call_stack_.push_back(std::move(f));
    } else {
        buttons_.clear();
        page_clear();
        cur_speaker_.clear();
        page_clear_on_wake_ = false;
        wait_ = Wait::None;
    }
    if (!storage.empty()) {
        Script* sc = nullptr;
        std::string lerr;
        if (!load_script(storage, sc, &lerr)) {
            log_line("jump FAIL: " + lerr);
            if (is_call && !call_stack_.empty()) call_stack_.pop_back();
            pc_ = script_ ? pc_ + 1 : 0;
            return;
        }
        script_ = sc;
        cur_script_ = sc->name;
        pc_ = 0;
    }
    if (!target.empty()) {
        while (!target.empty() && target.front() == '*') target.erase(target.begin());
        auto it = script_->labels.find(target);
        if (it != script_->labels.end()) {
            pc_ = it->second;
        } else {
            log_line("jump label not found: " + target + " in " + cur_script_);
            pc_ = 0;
        }
    } else if (storage.empty()) {
        pc_ = 0;
    }
    log_line(std::string(is_call ? "call " : "jump ") + cur_script_ + (target.empty() ? "" : " *" + target));
}

void TyranoEngine::advance_clock_ms(int ms) {
    clock_ms_ += (uint64_t)ms;
}

void TyranoEngine::tick_wait() {
    if (wait_ == Wait::Time && clock_ms_ >= wait_until_ms_) {
        wait_ = Wait::None;
        wait_until_ms_ = 0;
    }
    if (wait_ == Wait::Click && auto_click_) {
        auto_click_timer_ += 16;
        int limit = text_speed_ms_ > 0 ? text_speed_ms_ : 200 + ch_speed_ * 4;
        if (auto_click_timer_ >= limit) {
            auto_click_timer_ = 0;
            auto_click_phase_ ^= 1;
            if (auto_click_phase_ == 0) {
                if (!pointer_valid_ && !buttons_.empty()) {
                    pointer_x_ = buttons_[0].x + buttons_[0].w / 2;
                    pointer_y_ = buttons_[0].y + buttons_[0].h / 2;
                }
                do_click();
            }
        }
    }
}

void TyranoEngine::do_click() {
    if (click_buttons()) return;
    if (wait_ == Wait::Click) {
        wait_ = Wait::None;
        if (page_clear_on_wake_) {
            page_clear();
            page_clear_on_wake_ = false;
        }
    }
}

void TyranoEngine::input(int action, bool down) {
    if (!running_) return;
    if (down && action == 1) {  // ESC/右键：系统菜单开关（UI 打开时不传给游戏）
        if (ui_mode_ == 1) ui_close();
        else ui_open(1);
        return;
    }
    if (down && action == 0 && ui_mode_ != 0) {  // UI 打开时左键=点菜单
        ui_swallow_up_ = true;
        ui_click(pointer_x_, pointer_y_);
        return;
    }
    if (action == 0 && !down) {
        if (ui_swallow_up_) { ui_swallow_up_ = false; return; }
        if (ui_mode_ == 0) do_click();
    }
}

TyranoEngine::Flow TyranoEngine::exec_tag(const Token& t) {
    const std::string& tag = t.tag;
    auto next = [&]() { ++pc_; return Flow::PcSet; };
    auto halt = [&]() { ++pc_; return Flow::Halt; };
    auto getp = [&](const char* k, const char* def = "") -> std::string {
        auto it = t.params.find(k);
        return it == t.params.end() ? std::string(def) : subst_params(it->second);
    };
    auto hasp = [&](const char* k) { return t.params.find(k) != t.params.end(); };

    // ---- 文本控制 ----
    if (tag == "p") {
        flush_text_log();
        page_clear_on_wake_ = true;
        wait_ = Wait::Click;
        return halt();
    }
    if (tag == "l" || tag == "s") {
        flush_text_log();
        page_clear_on_wake_ = false;
        wait_ = Wait::Click;
        return halt();
    }
    if (tag == "r" || tag == "br") {
        page_append("\n");
        return next();
    }
    if (tag == "cm" || tag == "ct" || tag == "er") {
        page_clear();
        return next();
    }
    if (tag == "cursor" || tag == "ruby" || tag == "nolog") return next();
    if (tag == "wait") {
        int ms = parseInt(getp("time", "0"));
        if (ms > 0) {
            wait_until_ms_ = clock_ms_ + (uint64_t)ms;
            wait_ = Wait::Time;
            return halt();
        }
        return next();
    }
    if (tag == "speaker") {
        std::string n = getp("name");
        if (n != "?") cur_speaker_ = n;
        return next();
    }
    if (tag == "title") {
        if (hasp("name")) title_ = getp("name");
        return next();
    }
    if (tag == "clearstack" || tag == "stop_keyconfig" || tag == "start_keyconfig" || tag == "backlay" ||
        tag == "trans" || tag == "wt" || tag == "free_layermode" || tag == "reset_camera" || tag == "nolog" ||
        tag == "eval" || tag == "quake" || tag == "resetdelay") {
        return next();
    }
    if (tag == "clearfix") {
        clear_fix();
        return next();
    }
    if (tag == "end") {
        finished_ = true;
        running_ = false;
        return Flow::Halt;
    }

    // ---- 条件 ----
    if (tag == "if") {
        exec_if(t, (size_t)pc_);
        return Flow::PcSet;
    }
    if (tag == "elsif" || tag == "else") {
        // 已执行分支走到这里：跳到匹配 endif 之后
        int depth = 1;
        const auto& toks = script_->tokens;
        size_t i = (size_t)pc_ + 1;
        for (; i < toks.size(); ++i) {
            if (toks[i].kind != Token::Tag) continue;
            if (toks[i].tag == "if") ++depth;
            else if (toks[i].tag == "endif") {
                if (--depth == 0) { ++i; break; }
            }
        }
        pc_ = (int)i;
        return Flow::PcSet;
    }
    if (tag == "endif") return next();

    // ---- 流程 ----
    if (tag == "jump") {
        exec_jump(getp("storage"), getp("target"), false);
        return Flow::PcSet;
    }
    if (tag == "call") {
        exec_jump(getp("storage"), getp("target"), true);
        return Flow::PcSet;
    }
    if (tag == "return") {
        if (!call_stack_.empty()) {
            CallFrame f = call_stack_.back();
            call_stack_.pop_back();
            if (f.is_macro && macro_depth_ > 0) --macro_depth_;
            script_ = f.script;
            cur_script_ = f.script_name;
            pc_ = f.pc;
            return Flow::PcSet;
        }
        finished_ = true;
        running_ = false;
        return Flow::Halt;
    }
    if (tag == "macro") {
        std::string mname = getp("name");
        const auto& toks = script_->tokens;
        int depth = 1;
        size_t i = (size_t)pc_ + 1;
        for (; i < toks.size(); ++i) {
            if (toks[i].kind != Token::Tag) continue;
            if (toks[i].tag == "macro") ++depth;
            else if (toks[i].tag == "endmacro") {
                if (--depth == 0) break;
            }
        }
        if (!mname.empty()) {
            auto ms = std::make_shared<Script>();
            ms->name = "__macro_" + mname;
            for (size_t k = (size_t)pc_ + 1; k < i && k < toks.size(); ++k) ms->tokens.push_back(toks[k]);
            Macro m;
            m.script = ms;
            for (const auto& kv : t.params) {
                if (kv.first == "name") continue;
                m.params.push_back(kv.first);
            }
            macros_[lower(mname)] = std::move(m);
        }
        pc_ = (i < toks.size()) ? (int)i + 1 : (int)toks.size();
        return Flow::PcSet;
    }
    if (tag == "endmacro") return next();
    if (tag == "iscript" || tag == "endscript") return next();

    // ---- 画面/图层 ----
    if (tag == "bg") {
        load_bg(getp("storage"));
        return next();
    }
    if (tag == "image") {
        std::string layer = getp("layer", "base");
        std::string storage = getp("storage");
        if (layer == "base") {
            if (!storage.empty()) load_bg(storage);
        } else {
            Layer& L = get_layer(layer);
            load_layer_image(L, storage, "image");
            if (hasp("left")) { L.left = parseInt(getp("left")); L.has_pos = true; }
            if (hasp("top")) { L.top = parseInt(getp("top")); L.has_pos = true; }
            if (getp("visible", "true") == "false") L.visible = false;
        }
        return next();
    }
    if (tag == "freeimage") {
        std::string layer = getp("layer", "base");
        auto it = layers_.find(layer);
        if (it != layers_.end()) {
            if (layer != "base") it->second.has_img = false;
        }
        return next();
    }
    if (tag == "position") {
        std::string name = getp("layer", "message0");
        Layer& L = get_layer(name);
        if (hasp("left")) { L.left = parseInt(getp("left")); L.has_pos = true; }
        if (hasp("top")) { L.top = parseInt(getp("top")); L.has_pos = true; }
        if (hasp("width")) L.width = parseInt(getp("width"));
        if (hasp("height")) L.height = parseInt(getp("height"));
        if (hasp("margint")) L.margint = parseInt(getp("margint"));
        if (hasp("marginl")) L.marginl = parseInt(getp("marginl"));
        if (hasp("marginr")) L.marginr = parseInt(getp("marginr"));
        if (hasp("marginb")) L.marginb = parseInt(getp("marginb"));
        if (hasp("opacity")) L.opacity = std::clamp(parseInt(getp("opacity"), 255), 0, 255);
        if (hasp("vertical")) L.vertical = (getp("vertical") == "true");
        if (hasp("visible")) {
            L.visible = (getp("visible", "true") != "false");
            if (name.size() >= 7 && name.compare(0, 7, "message") == 0) message_visible_default_ = L.visible;
        }
        if (hasp("frame")) {
            std::string fr = getp("frame");
            if (!fr.empty()) {
                Image img;
                if (load_image_asset("data/image/" + fr, img)) {
                    L.frame_img = std::move(img);
                    L.has_frame = true;
                    L.frame = fr;
                }
            }
        }
        return next();
    }
    if (tag == "layopt") {
        std::string layer = getp("layer", "base");
        bool vis = getp("visible", "true") != "false";
        if (layer == "message") {
            message_visible_default_ = vis;
            for (auto& kv : layers_)
                if (starts_with(kv.first, "message")) kv.second.visible = vis;
        } else {
            Layer& L = get_layer(layer);
            if (hasp("visible")) L.visible = vis;
            if (hasp("opacity")) L.opacity = std::clamp(parseInt(getp("opacity"), 255), 0, 255);
        }
        return next();
    }
    if (tag == "ptext") {
        PText p;
        p.name = getp("name");
        p.layer = getp("layer", "message0");
        p.x = parseInt(getp("x"));
        p.y = parseInt(getp("y"));
        p.size = parseInt(getp("size", "28"), 28);
        Rgb c = parse_color(getp("color", "white"), {255, 255, 255});
        p.r = c.r; p.g = c.g; p.b = c.b;
        p.bold = (getp("bold", "false") == "true");
        if (!p.name.empty()) {
            if (p.layer == "message0" && starts_with(p.name, "chara_name")) (void)0;
            ptexts_[p.name] = p;
        }
        return next();
    }
    if (tag == "free") {
        std::string name = getp("name");
        std::string layer = getp("layer");
        if (!name.empty()) ptexts_.erase(name);
        if (!layer.empty() && name.empty()) {
            Layer& L = get_layer(layer);
            if (layer != "base") L.has_img = false;
        }
        return next();
    }
    if (tag == "chara_config") {
        if (hasp("ptext")) name_ptext_ = getp("ptext");
        return next();
    }
    if (tag == "chara_new") {
        Chara c;
        c.name = getp("name");
        c.storage = getp("storage");
        c.jname = getp("jname");
        if (!c.name.empty()) charas_[c.name] = std::move(c);
        return next();
    }
    if (tag == "chara_face") {
        std::string n = getp("name");
        auto it = charas_.find(n);
        if (it != charas_.end() && hasp("face")) it->second.faces[getp("face")] = getp("storage");
        return next();
    }
    if (tag == "chara_show") {
        std::string n = getp("name");
        std::string layer_name = getp("layer", n.c_str());
        std::string storage = getp("storage");
        auto it = charas_.find(n);
        if (storage.empty() && it != charas_.end()) {
            std::string face = getp("face");
            if (!face.empty() && face != "default" && it->second.faces.count(face)) storage = it->second.faces[face];
            else storage = it->second.storage;
        }
        if (!storage.empty()) {
            Layer& L = get_layer(layer_name);
            load_layer_image(L, storage, "fgimage");
            if (!L.has_pos) { L.has_pos = false; }  // 默认居中底部
        }
        return next();
    }
    if (tag == "chara_mod") {
        std::string n = getp("name");
        std::string layer_name = getp("layer", n.c_str());
        std::string storage = getp("storage");
        std::string face = getp("face");
        auto it = charas_.find(n);
        if (storage.empty() && it != charas_.end()) {
            if (face == "default" || face.empty()) storage = it->second.storage;
            else if (it->second.faces.count(face)) storage = it->second.faces[face];
        }
        if (!storage.empty()) {
            auto lt = layers_.find(layer_name);
            if (lt != layers_.end()) {
                bool had_pos = lt->second.has_pos;
                int l = lt->second.left, t2 = lt->second.top;
                load_layer_image(lt->second, storage, "fgimage");
                lt->second.has_pos = had_pos;
                lt->second.left = l;
                lt->second.top = t2;
            } else {
                Layer& L = get_layer(layer_name);
                load_layer_image(L, storage, "fgimage");
            }
        }
        return next();
    }
    if (tag == "chara_hide") {
        std::string n = getp("name");
        std::string layer_name = getp("layer", n.c_str());
        auto it = layers_.find(layer_name);
        if (it != layers_.end()) {
            it->second.visible = false;
            it->second.has_img = false;
        }
        return next();
    }

    // ---- 字体/显示 ----
    if (tag == "font") {
        if (hasp("size")) font_size_ = std::clamp(parseInt(getp("size"), font_size_), 8, 200);
        if (hasp("color")) {
            Rgb c = parse_color(getp("color"), {font_r_, font_g_, font_b_});
            font_r_ = c.r; font_g_ = c.g; font_b_ = c.b;
        }
        if (hasp("bold")) font_bold_ = (getp("bold") == "true");
        return next();
    }
    if (tag == "resetfont") {
        font_size_ = def_size_;
        font_r_ = def_r_; font_g_ = def_g_; font_b_ = def_b_;
        font_bold_ = def_bold_;
        return next();
    }
    if (tag == "deffont") {
        if (hasp("size")) def_size_ = std::clamp(parseInt(getp("size"), def_size_), 8, 200);
        if (hasp("color")) {
            Rgb c = parse_color(getp("color"), {def_r_, def_g_, def_b_});
            def_r_ = c.r; def_g_ = c.g; def_b_ = c.b;
        }
        if (hasp("bold")) def_bold_ = (getp("bold") == "true");
        font_size_ = def_size_;
        font_r_ = def_r_; font_g_ = def_g_; font_b_ = def_b_;
        font_bold_ = def_bold_;
        return next();
    }
    if (tag == "delay") {
        if (hasp("speed")) ch_speed_ = std::max(0, parseInt(getp("speed"), ch_speed_));
        return next();
    }

    // ---- 按钮/链接/菜单 ----
    if (tag == "button") {
        add_button(t);
        return next();
    }
    if (tag == "glink") {
        add_glink(t);
        return next();
    }
    if (tag == "showmenubutton") { menu_visible_ = true; return next(); }
    if (tag == "hidemenubutton") { menu_visible_ = false; return next(); }

    // ---- 音频 ----
    if (tag == "bgm") {
        std::string st = getp("storage");
        if (st == "0" || st.empty()) {
            bgm_.playing = false;
        } else {
            load_bgm(st);
        }
        return next();
    }
    if (tag == "stopbgm") {
        bgm_.playing = false;
        return next();
    }
    if (tag == "playbgm") {
        bgm_.playing = true;
        return next();
    }

    // ---- 宏调用 ----
    auto mit = macros_.find(tag);
    if (mit != macros_.end()) {
        invoke_macro(tag, t.params);
        return Flow::PcSet;
    }

    unsupported(tag);
    return next();
}

void TyranoEngine::run_until_block(int budget) {
    while (running_ && !finished_ && script_ && wait_ == Wait::None && pc_ >= 0 &&
           pc_ < (int)script_->tokens.size() && budget-- > 0) {
        const Token& t = script_->tokens[pc_];
        if (t.kind == Token::Text) {
            page_append(t.text);
            ++pc_;
            continue;
        }
        if (t.kind == Token::Label) {
            ++pc_;
            continue;
        }
        Flow fl = exec_tag(t);
        if (fl == Flow::Halt) break;
    }
    if (running_ && !finished_ && script_ && pc_ >= (int)script_->tokens.size()) {
        // 执行到脚本末尾
        finished_ = true;
        running_ = false;
    }
}

bool TyranoEngine::step(Frame& frame, AudioChunk& audio) {
    audio = AudioChunk{};
    if (!running_) {
        if (err_.empty() && !finished_) err_ = "tyrano engine not started";
        return false;
    }
    if (finished_) return false;
    advance_clock_ms(16);
    if (ui_mode_ == 0) {
        tick_wait();
        run_until_block(4000);
    }
    if (!running_ && finished_) return false;
    render(frame);
    pump_audio(audio);
    status_ = "script=" + cur_script_ + " pc=" + std::to_string(pc_) + " layers=" + std::to_string(layers_.size()) +
              " buttons=" + std::to_string(buttons_.size()) + " wait=" +
              (wait_ == Wait::Click ? "click" : wait_ == Wait::Time ? "time" : "none");
    if (finished_) {
        running_ = false;
        return true;  // 结束帧仍返回一次
    }
    return true;
}

void TyranoEngine::unsupported(const std::string& tag) {
    if (unsupported_seen_[tag]++ == 0) {
        stats_.unsupported++;
        log_line("unsupported tag: " + tag);
    }
}

void TyranoEngine::log_line(const std::string& s) {
    if (log_.size() > 200000) return;
    log_ += s;
    log_ += '\n';
}

// ============================================================================
// 渲染
// ============================================================================

const SoftGlyph* TyranoEngine::get_glyph(uint32_t cp, int size) {
    uint64_t key = ((uint64_t)cp << 16) | (uint32_t)(size & 0xFFFF);
    auto it = glyph_cache_.find(key);
    if (it != glyph_cache_.end()) return it->second.width > 0 ? &it->second : nullptr;
    SoftGlyph g;
    bool ok = glyph_ && glyph_(cp, size, g) && g.width > 0 && g.height > 0 &&
              g.alpha.size() >= (size_t)g.width * (size_t)g.height;
    if (!ok) {
        SoftGlyph empty;
        glyph_cache_[key] = empty;
        return nullptr;
    }
    auto res = glyph_cache_.emplace(key, std::move(g));
    return &res.first->second;
}

void TyranoEngine::draw_text_run(SoftSurface& s, const Run& run, int x, int y, int max_w, int& out_w) {
    out_w = 0;
    auto cps = utf8_codepoints(run.text);
    int cur_x = x;
    int cur_w = 0;
    for (uint32_t cp : cps) {
        if (cp == '\n') break;
        int cw = (cp < 0x80) ? run.size / 2 : run.size;
        if (max_w > 0 && cur_w + cw > max_w && cur_w > 0) break;
        const SoftGlyph* g = get_glyph(cp, run.size);
        if (g) {
            s.draw_glyph(*g, cur_x - 2, y - 2, run.r, run.g, run.b, 255);
            if (run.bold) s.draw_glyph(*g, cur_x - 1, y - 2, run.r, run.g, run.b, 255);
        }
        cur_x += cw + (run.size >= 20 ? 0 : 0);
        cur_w += cw;
    }
    out_w = cur_w;
}

void TyranoEngine::draw_page(SoftSurface& s) {
    if (page_.empty()) return;
    auto mit = layers_.find("message0");
    if (mit == layers_.end() || !mit->second.visible) return;
    const Layer& msg = mit->second;
    int x0 = msg.left + msg.marginl;
    int y = msg.top + msg.margint;
    int maxw = (msg.width > 0 ? msg.width : width_) - msg.marginl - msg.marginr;
    if (maxw < 40) maxw = width_;

    // 说话人名字
    if (!page_speaker_.empty()) {
        if (!name_ptext_.empty() && ptexts_.count(name_ptext_)) {
            const PText& pt = ptexts_[name_ptext_];
            Run r;
            r.text = page_speaker_;
            r.size = pt.size;
            r.r = pt.r; r.g = pt.g; r.b = pt.b;
            r.bold = pt.bold;
            int ow = 0;
            draw_text_run(s, r, pt.x, pt.y, 0, ow);
        } else {
            Run r;
            r.text = page_speaker_;
            r.size = std::max(12, font_size_ - 2);
            r.r = 255; r.g = 255; r.b = 255;
            r.bold = true;
            int ow = 0;
            int nx = x0;
            int ny = std::max(0, y - font_size_ - 4);
            draw_text_run(s, r, nx, ny, maxw, ow);
        }
    }

    int x = x0;
    int base_line = font_size_ + font_size_ / 4 + 2;
    int line_max = base_line;
    for (const auto& run : page_) {
        auto cps = utf8_codepoints(run.text);
        for (uint32_t cp : cps) {
            if (cp == '\n') {
                x = x0;
                y += line_max;
                line_max = base_line;
                continue;
            }
            int sz = run.size;
            int cw = (cp < 0x80) ? sz / 2 : sz;
            if (x + cw > x0 + maxw && x > x0) {
                x = x0;
                y += line_max;
                line_max = base_line;
            }
            const SoftGlyph* g = get_glyph(cp, sz);
            if (g) {
                s.draw_glyph(*g, x - 2, y - 2, run.r, run.g, run.b, 255);
                if (run.bold) s.draw_glyph(*g, x - 1, y - 2, run.r, run.g, run.b, 255);
            }
            x += cw;
            int lh = sz + sz / 4 + 4;
            if (lh > line_max) line_max = lh;
        }
    }
}

void TyranoEngine::render(Frame& frame) {
    surface_.reset(width_, height_);
    surface_.clear(0, 0, 0, 255);

    // 1. base 层（背景，拉伸到画面）
    auto base_it = layers_.find("base");
    if (base_it != layers_.end() && base_it->second.has_img && base_it->second.visible) {
        const Layer& L = base_it->second;
        if (L.img.width == width_ && L.img.height == height_)
            surface_.blit_bgra(L.img, 0, 0, 255);
        else
            surface_.blit_bgra_scaled(L.img, 0, 0, width_, height_, 255);
    }
    // 2. 其他非消息层（立绘/前景）
    for (const auto& name : layer_order_) {
        if (name == "base" || starts_with(name, "message")) continue;
        auto it = layers_.find(name);
        if (it == layers_.end()) continue;
        const Layer& L = it->second;
        if (!L.visible || !L.has_img) continue;
        int dx = L.has_pos ? L.left : (width_ - L.img_w) / 2;
        int dy = L.has_pos ? L.top : (height_ - L.img_h);
        surface_.blit_bgra(L.img, dx, dy, (uint8_t)std::clamp(L.opacity, 0, 255));
    }
    // 3. 消息层（背景/边框）
    for (const auto& name : layer_order_) {
        if (!starts_with(name, "message")) continue;
        auto it = layers_.find(name);
        if (it == layers_.end()) continue;
        const Layer& L = it->second;
        if (!L.visible) continue;
        int lx = L.has_pos ? L.left : 0;
        int ly = L.has_pos ? L.top : std::max(0, height_ - 200);
        int lw = L.width > 0 ? L.width : width_;
        int lh = L.height > 0 ? L.height : 200;
        if (L.has_frame) {
            surface_.blit_bgra_scaled(L.frame_img, lx, ly, lw, lh, (uint8_t)std::clamp(L.opacity, 0, 255));
        } else {
            surface_.fill_rect(lx, ly, lw, lh, 0, 0, 0, 150);
        }
    }
    // 4. 文本
    draw_page(surface_);
    // 5. 按钮
    for (const auto& b : buttons_) {
        if (b.has_img) {
            surface_.blit_bgra(b.img, b.x, b.y, 255);
        } else if (b.is_link) {
            Run r;
            r.text = b.text;
            r.size = b.size;
            r.r = b.r; r.g = b.g; r.b = b.b;
            r.bold = false;
            int ow = 0;
            draw_text_run(surface_, r, b.x, b.y + 4, 0, ow);
        }
    }
    // 6. 菜单按钮（右下角）
    if (menu_visible_) {
        if (!menu_img_tried_) {
            menu_img_tried_ = true;
            Image mi;
            if (load_image_asset("data/image/button/menu.png", mi)) menu_img_ = std::move(mi);
        }
        if (menu_img_.width > 0) surface_.blit_bgra(menu_img_, width_ - menu_img_.width - 4, height_ - menu_img_.height - 4, 255);
    }
    if (ui_mode_ != 0) render_ui();
    surface_.to_frame(frame);
}

void TyranoEngine::pump_audio(AudioChunk& audio) {
    if (!bgm_.playing || bgm_.pcm.frames() == 0) return;
    const OggPcm& pcm = bgm_.pcm;
    size_t total = pcm.frames();
    if (total == 0) return;
    int sr = pcm.sample_rate > 0 ? pcm.sample_rate : 44100;
    size_t frames = (size_t)sr * 16 / 1000;
    audio.sample_rate = sr;
    audio.channels = 2;
    audio.pcm.reserve(frames * 2);
    for (size_t i = 0; i < frames; ++i) {
        size_t idx = bgm_.pos % total;
        for (int c = 0; c < 2; ++c) {
            int sc = std::min(c, pcm.channels - 1);
            int16_t v = pcm.pcm[idx * (size_t)pcm.channels + (size_t)sc];
            if (bgm_gain_ < 0.999f) v = (int16_t)((float)v * bgm_gain_);
            audio.pcm.push_back(v);
        }
        ++bgm_.pos;
    }
}

// ============================================================================
// R10-13: 系统菜单 / 存档槽 / 设置（复用 GameStore，语义对齐 ONS R9）
// ============================================================================

std::string TyranoEngine::page_text() const {
    std::string s;
    for (const auto& r : page_) s += r.text;
    return s;
}

void TyranoEngine::set_save_dir(const std::string& dir) {
    save_dir_ = dir;
    store_.set_dir(dir);
}

void TyranoEngine::ui_open(int mode) {
    ui_mode_ = mode;
    log_line("[ui] open mode=" + std::to_string(mode));
}

void TyranoEngine::ui_close() {
    ui_mode_ = 0;
    log_line("[ui] close");
}

void TyranoEngine::ui_persist() {
    if (save_dir_.empty()) return;
    std::string err;
    if (!store_.settings_save("tyrano", settings_, &err)) log_line("[ui] settings save failed: " + err);
}

void TyranoEngine::ui_reload_settings() {
    settings_.clear();
    store_.settings_load("tyrano", settings_);
    auto iv = settings_.find("bgm_volume");
    int vol = iv != settings_.end() ? std::atoi(iv->second.c_str()) : 100;
    bgm_gain_ = (float)std::clamp(vol, 0, 100) / 100.0f;
    auto it = settings_.find("text_speed");
    int sp = it != settings_.end() ? std::atoi(it->second.c_str()) : 0;
    text_speed_ms_ = std::clamp(sp, 0, 5000);
}

void TyranoEngine::set_setting(const std::string& k, const std::string& v) {
    settings_[k] = v;
    ui_persist();
    ui_reload_settings();
}

void TyranoEngine::ui_cycle(const std::string& key) {
    if (key == "bgm_volume") {
        int cur = (int)(bgm_gain_ * 100.0f + 0.5f);
        int next = cur > 80 ? 40 : (cur > 55 ? 100 : (cur > 20 ? 80 : 55));
        settings_["bgm_volume"] = std::to_string(next);
    } else if (key == "text_speed") {
        static const int kSpeeds[] = {0, 400, 800, 1600, 3000};
        int next = 400;
        for (size_t i = 0; i < sizeof(kSpeeds) / sizeof(kSpeeds[0]); ++i) {
            if (kSpeeds[i] == text_speed_ms_) { next = kSpeeds[(i + 1) % (sizeof(kSpeeds) / sizeof(kSpeeds[0]))]; break; }
        }
        settings_["text_speed"] = std::to_string(next);
    }
    ui_persist();
    ui_reload_settings();
    log_line("[ui] setting " + key + " -> " + settings_[key]);
}

std::string TyranoEngine::serialize_state() const {
    std::string o;
    auto u8 = [&](uint8_t v) { o.push_back((char)v); };
    auto u32 = [&](uint32_t v) { o.append((const char*)&v, 4); };
    auto i32 = [&](int32_t v) { o.append((const char*)&v, 4); };
    auto u64 = [&](uint64_t v) { o.append((const char*)&v, 8); };
    auto str = [&](const std::string& x) { u32((uint32_t)x.size()); o.append(x); };
    // R11-15: TYR10 = TYR9 + 宏定义表（tokens 序列化），宏帧内跨进程读档可恢复 [macro] 定义。
    //        TYR9 旧档仍可读（不含宏定义，行为与 R10 相同）。
    o += "TYR10";
    str(cur_script_);
    i32(pc_);
    u32((uint32_t)call_stack_.size());
    for (const auto& f : call_stack_) {
        str(f.script_name);
        i32(f.pc);
        u8(f.is_macro ? 1 : 0);
        u32((uint32_t)f.args.size());
        for (const auto& kv : f.args) { str(kv.first); str(kv.second); }
    }
    u32((uint32_t)macro_depth_);
    u32((uint32_t)vars_.size());
    for (const auto& kv : vars_) { str(kv.first); i32(kv.second); }
    u32((uint32_t)page_.size());
    for (const auto& r : page_) { str(r.text); i32(r.size); u8(r.r); u8(r.g); u8(r.b); u8(r.bold ? 1 : 0); }
    str(page_speaker_);
    u8(page_has_speaker_ ? 1 : 0);
    str(cur_speaker_);
    i32(font_size_); u8(font_r_); u8(font_g_); u8(font_b_); u8(font_bold_ ? 1 : 0);
    i32(def_size_); u8(def_r_); u8(def_g_); u8(def_b_); u8(def_bold_ ? 1 : 0);
    u32((uint32_t)wait_);
    u8(page_clear_on_wake_ ? 1 : 0);
    u64(wait_until_ms_ > clock_ms_ ? wait_until_ms_ - clock_ms_ : 0);
    u64(clock_ms_);
    str(title_);
    // 图层（按 layer_order_ 顺序）
    std::vector<std::string> names;
    for (const auto& n : layer_order_) if (layers_.count(n)) names.push_back(n);
    u32((uint32_t)names.size());
    for (const auto& n : names) {
        const Layer& L = layers_.at(n);
        str(n);
        u8(L.has_pos ? 1 : 0); i32(L.left); i32(L.top); i32(L.width); i32(L.height);
        i32(L.margint); i32(L.marginl); i32(L.marginr); i32(L.marginb);
        u8(L.visible ? 1 : 0); u8(L.vertical ? 1 : 0); i32(L.opacity);
        str(L.frame); u8(L.has_frame ? 1 : 0);
        str(L.storage); str(L.img_dir); u8(L.has_img ? 1 : 0);
        i32(L.draw_x); i32(L.draw_y); i32(L.img_w); i32(L.img_h);
    }
    u32((uint32_t)charas_.size());
    for (const auto& kv : charas_) {
        const Chara& c = kv.second;
        str(kv.first); str(c.name); str(c.jname); str(c.storage);
        u32((uint32_t)c.faces.size());
        for (const auto& f : c.faces) { str(f.first); str(f.second); }
    }
    u32((uint32_t)ptexts_.size());
    for (const auto& kv : ptexts_) {
        const PText& p = kv.second;
        str(kv.first); str(p.name); str(p.layer); i32(p.x); i32(p.y); i32(p.size);
        u8(p.r); u8(p.g); u8(p.b); u8(p.bold ? 1 : 0); u8(p.has_pos ? 1 : 0);
    }
    str(name_ptext_);
    u32((uint32_t)buttons_.size());
    for (const auto& b : buttons_) {
        i32(b.x); i32(b.y); i32(b.w); i32(b.h);
        str(b.graphic); str(b.enterimg); str(b.storage); str(b.target); str(b.role); str(b.text);
        u8(b.has_img ? 1 : 0); u8(b.is_link ? 1 : 0);
        u8(b.r); u8(b.g); u8(b.b); i32(b.size);
    }
    u8(menu_visible_ ? 1 : 0);
    u8(message_visible_default_ ? 1 : 0);
    str(bgm_.storage); u64((uint64_t)bgm_.pos); u8(bgm_.playing ? 1 : 0);
    // R11-15: 宏定义表（按 key 排序；key = lower(mname)，script->name = "__macro_" + 原始名）
    // 目前运行期注册过的全部宏都写入，恢复后即使宏调用点位于存档点之前/之后均可继续执行。
    u32((uint32_t)macros_.size());
    for (const auto& kv : macros_) {
        const Macro& m = kv.second;
        str(kv.first);
        const Script* ms = m.script.get();
        str(ms ? ms->name : std::string());
        u32((uint32_t)m.params.size());
        for (const auto& p : m.params) str(p);
        u32(ms ? (uint32_t)ms->tokens.size() : 0u);
        if (!ms) continue;
        for (const auto& t : ms->tokens) {
            u8((uint8_t)t.kind);
            str(t.text);
            str(t.tag);
            u32((uint32_t)t.params.size());
            for (const auto& tp : t.params) { str(tp.first); str(tp.second); }
            i32(t.line);
        }
    }
    return o;
}

bool TyranoEngine::restore_state(const std::string& blob, std::string* err) {
    auto fail = [&](const char* m) { if (err) *err = m; return false; };
    struct Reader {
        const std::string& b;
        size_t pos = 0;
        bool need(size_t n) const { return pos + n <= b.size(); }
        bool u8(uint8_t& v) { if (!need(1)) return false; v = (uint8_t)b[pos]; pos += 1; return true; }
        bool u32(uint32_t& v) { if (!need(4)) return false; std::memcpy(&v, b.data() + pos, 4); pos += 4; return true; }
        bool i32(int32_t& v) { if (!need(4)) return false; std::memcpy(&v, b.data() + pos, 4); pos += 4; return true; }
        bool u64(uint64_t& v) { if (!need(8)) return false; std::memcpy(&v, b.data() + pos, 8); pos += 8; return true; }
        bool str(std::string& x) { uint32_t n; if (!u32(n) || n > 16u * 1024 * 1024 || !need(n)) return false; x.assign(b.data() + pos, n); pos += n; return true; }
    };
    // R11-15: TYR10 = TYR9 + 尾部宏定义表；TYR9 旧档仍按原逻辑读（宏需已在内存注册）。
    // lead 修复：TYR10 魔数是 5 字节（原 compare(0,4,"TYR10") 实比 "TYR1" 恒不等 → 跨进程读档 bad state magic）。
    //
    // TYR9 旧档（无宏表）在宏帧内读档的行为（R12-15 文档化，属预期而非 bug）：
    //   TYR9 blob 只记录 macro_depth_，不包含 [macro] 定义体。若读档点位于宏调用内部
    //   （cur_script_ 或 call_stack_ 中某帧名为 "__macro_*"），resolve_script 只能查内存 macros_：
    //     - 同进程读档：宏已在 macros_ 中注册 → 正常恢复（R10-13 已验证）；
    //     - 跨进程读档：新进程 macros_ 为空 → resolve_script 返回 nullptr →
    //       返回 "state script missing"（日志 `[load] slot N FAIL: state script missing`），不改动任何状态。
    //   普通场景 / 非宏 call 帧的 TYR9 旧档跨进程读档不受影响（仍 PASS）。
    //   新存档一律写 TYR10（带宏定义表），宏帧内跨进程读档 PASS；TYR9 仅保留向后读兼容。
    //   复现证据：r12/R12-15/logs/r12_ty_old_tyr9_load.log（R11 old_m1/tyrano_slot0.vgsv, 470 B）。
    const bool has_macro_tab = blob.size() >= 5 && blob.compare(0, 5, "TYR10") == 0;
    if (!has_macro_tab && !(blob.size() >= 4 && blob.compare(0, 4, "TYR9") == 0)) return fail("bad state magic");
    Reader r{blob, has_macro_tab ? 5u : 4u};
    std::map<std::string, Macro> saved_macros;  // TYR10：blob 内的宏定义（commit 时整体替换 macros_）
    // 脚本指针在宏定义表解析完成后再解析（见下方 resolve_script），此处只校验名字/参数结构。
    auto resolve_script = [&](const std::string& nm) -> const Script* {
        if (starts_with(nm, "__macro_")) {
            const std::string key = lower(nm.substr(8));
            if (has_macro_tab) {
                auto it = saved_macros.find(key);
                if (it != saved_macros.end() && it->second.script) return it->second.script.get();
                return nullptr;
            }
            auto it = macros_.find(key);
            if (it != macros_.end() && it->second.script) return it->second.script.get();
            return nullptr;
        }
        if (nm.empty()) return nullptr;
        auto it = scripts_.find(lower(nm));
        if (it != scripts_.end()) return it->second.get();
        Script* raw = nullptr;
        std::string e;
        if (load_script(nm, raw, &e)) return raw;
        return nullptr;
    };
    std::string cur_script;
    int32_t pc = 0;
    if (!r.str(cur_script) || !r.i32(pc)) return fail("state truncated (head)");
    uint32_t ncs = 0;
    if (!r.u32(ncs) || ncs > 10000) return fail("state call stack bad");
    std::vector<CallFrame> cstack(ncs);
    for (uint32_t i = 0; i < ncs; ++i) {
        CallFrame& f = cstack[i];
        uint8_t is_macro = 0;
        uint32_t na = 0;
        if (!r.str(f.script_name) || !r.i32(f.pc) || !r.u8(is_macro) || !r.u32(na) || na > 10000) return fail("state call frame bad");
        f.is_macro = is_macro != 0;
        for (uint32_t k = 0; k < na; ++k) {
            std::string a, v;
            if (!r.str(a) || !r.str(v)) return fail("state call args bad");
            f.args[a] = v;
        }
    }
    uint32_t macro_depth = 0;
    if (!r.u32(macro_depth)) return fail("state macro depth bad");
    uint32_t nv = 0;
    if (!r.u32(nv) || nv > 200000) return fail("state vars bad");
    std::unordered_map<std::string, int> vars;
    for (uint32_t i = 0; i < nv; ++i) {
        std::string k; int32_t v;
        if (!r.str(k) || !r.i32(v)) return fail("state var bad");
        vars[k] = v;
    }
    uint32_t np = 0;
    if (!r.u32(np) || np > 100000) return fail("state page bad");
    std::vector<Run> page(np);
    for (uint32_t i = 0; i < np; ++i) {
        Run& run = page[i];
        uint8_t bold = 0;
        if (!r.str(run.text) || !r.i32(run.size) || !r.u8(run.r) || !r.u8(run.g) || !r.u8(run.b) || !r.u8(bold)) return fail("state run bad");
        run.bold = bold != 0;
    }
    std::string page_speaker, cur_speaker, title, name_ptext, bgm_storage;
    uint8_t page_has_speaker = 0, fb = 0, dbb = 0, pcw = 0, menu_vis = 0, msg_vis = 0, bgm_playing = 0;
    int32_t font_size = 28, def_size = 28;
    uint8_t fr = 255, fg = 255, fbb = 255, dr = 255, dg = 255, db = 255;
    uint32_t w = 0;
    uint64_t wait_rem = 0, clock = 0, bgm_pos = 0;
    if (!r.str(page_speaker) || !r.u8(page_has_speaker) || !r.str(cur_speaker)) return fail("state speaker bad");
    if (!r.i32(font_size) || !r.u8(fr) || !r.u8(fg) || !r.u8(fbb) || !r.u8(fb)) return fail("state font bad");
    if (!r.i32(def_size) || !r.u8(dr) || !r.u8(dg) || !r.u8(db) || !r.u8(dbb)) return fail("state deffont bad");
    if (!r.u32(w) || !r.u8(pcw) || !r.u64(wait_rem) || !r.u64(clock) || !r.str(title)) return fail("state wait bad");
    uint32_t nl = 0;
    if (!r.u32(nl) || nl > 10000) return fail("state layers bad");
    struct SavedLayer { std::string name; Layer L; };
    std::vector<SavedLayer> sl(nl);
    for (uint32_t i = 0; i < nl; ++i) {
        Layer& L = sl[i].L;
        uint8_t hp = 0, vis = 0, vert = 0, hf = 0, hi = 0;
        if (!r.str(sl[i].name) || !r.u8(hp) || !r.i32(L.left) || !r.i32(L.top) || !r.i32(L.width) || !r.i32(L.height) ||
            !r.i32(L.margint) || !r.i32(L.marginl) || !r.i32(L.marginr) || !r.i32(L.marginb) ||
            !r.u8(vis) || !r.u8(vert) || !r.i32(L.opacity) || !r.str(L.frame) || !r.u8(hf) ||
            !r.str(L.storage) || !r.str(L.img_dir) || !r.u8(hi) || !r.i32(L.draw_x) || !r.i32(L.draw_y) ||
            !r.i32(L.img_w) || !r.i32(L.img_h))
            return fail("state layer bad");
        L.has_pos = hp != 0; L.visible = vis != 0; L.vertical = vert != 0; L.has_frame = hf != 0; L.has_img = hi != 0;
    }
    uint32_t nch = 0;
    if (!r.u32(nch) || nch > 10000) return fail("state charas bad");
    std::map<std::string, Chara> charas;
    for (uint32_t i = 0; i < nch; ++i) {
        std::string key; Chara c;
        uint32_t nf = 0;
        if (!r.str(key) || !r.str(c.name) || !r.str(c.jname) || !r.str(c.storage) || !r.u32(nf) || nf > 10000) return fail("state chara bad");
        for (uint32_t k = 0; k < nf; ++k) {
            std::string a, b2;
            if (!r.str(a) || !r.str(b2)) return fail("state chara face bad");
            c.faces[a] = b2;
        }
        charas[key] = std::move(c);
    }
    uint32_t npt = 0;
    if (!r.u32(npt) || npt > 10000) return fail("state ptexts bad");
    std::map<std::string, PText> ptexts;
    for (uint32_t i = 0; i < npt; ++i) {
        std::string key; PText p;
        uint8_t bd = 0, hp = 0;
        if (!r.str(key) || !r.str(p.name) || !r.str(p.layer) || !r.i32(p.x) || !r.i32(p.y) || !r.i32(p.size) ||
            !r.u8(p.r) || !r.u8(p.g) || !r.u8(p.b) || !r.u8(bd) || !r.u8(hp))
            return fail("state ptext bad");
        p.bold = bd != 0; p.has_pos = hp != 0;
        ptexts[key] = std::move(p);
    }
    if (!r.str(name_ptext)) return fail("state name_ptext bad");
    uint32_t nb = 0;
    if (!r.u32(nb) || nb > 10000) return fail("state buttons bad");
    std::vector<Button> buttons(nb);
    for (uint32_t i = 0; i < nb; ++i) {
        Button& b = buttons[i];
        uint8_t hi = 0, il = 0;
        int32_t sx = 0, sy = 0, sw = 0, sh = 0;
        if (!r.i32(sx) || !r.i32(sy) || !r.i32(sw) || !r.i32(sh) || !r.str(b.graphic) || !r.str(b.enterimg) ||
            !r.str(b.storage) || !r.str(b.target) || !r.str(b.role) || !r.str(b.text) || !r.u8(hi) || !r.u8(il) ||
            !r.u8(b.r) || !r.u8(b.g) || !r.u8(b.b) || !r.i32(b.size))
            return fail("state button bad");
        b.is_link = il != 0;
        b.x = sx; b.y = sy; b.w = sw; b.h = sh;
        if (!b.graphic.empty() && hi) {
            Image img; std::string e;
            if (load_image_asset("data/image/" + b.graphic, img, &e)) { b.img = std::move(img); b.has_img = true; }
        }
        b.x = sx; b.y = sy; b.w = sw; b.h = sh;
    }
    if (!r.u8(menu_vis) || !r.u8(msg_vis) || !r.str(bgm_storage) || !r.u64(bgm_pos) || !r.u8(bgm_playing)) return fail("state tail bad");
    if (!has_macro_tab && r.pos != blob.size()) return fail("state trailing bytes");

    // ---- R11-15: 宏定义表（TYR10）----
    if (has_macro_tab) {
        uint32_t nmac = 0;
        if (!r.u32(nmac) || nmac > 100000) return fail("state macro table bad");
        for (uint32_t i = 0; i < nmac; ++i) {
            std::string key, sname;
            uint32_t npar = 0, ntoks = 0;
            if (!r.str(key) || !r.str(sname) || !r.u32(npar) || npar > 10000) return fail("state macro head bad");
            Macro m;
            m.params.reserve(npar);
            for (uint32_t k = 0; k < npar; ++k) {
                std::string p;
                if (!r.str(p)) return fail("state macro params bad");
                m.params.push_back(std::move(p));
            }
            if (!r.u32(ntoks) || ntoks > 4000000) return fail("state macro tokens bad");
            if (!sname.empty()) {
                auto ms = std::make_shared<Script>();
                ms->name = sname;
                ms->tokens.reserve(ntoks);
                for (uint32_t k = 0; k < ntoks; ++k) {
                    Token t;
                    uint8_t kind = 0;
                    uint32_t ntp = 0;
                    if (!r.u8(kind) || kind > 2 || !r.str(t.text) || !r.str(t.tag) || !r.u32(ntp) || ntp > 10000)
                        return fail("state macro token bad");
                    t.kind = (Token::Kind)kind;
                    for (uint32_t j = 0; j < ntp; ++j) {
                        std::string pk, pv;
                        if (!r.str(pk) || !r.str(pv)) return fail("state macro token param bad");
                        t.params[pk] = pv;
                    }
                    if (!r.i32(t.line)) return fail("state macro token line bad");
                    int idx = (int)ms->tokens.size();
                    if (t.kind == Token::Label && !t.text.empty()) ms->labels[t.text] = idx;
                    ms->tokens.push_back(std::move(t));
                }
                m.script = std::move(ms);
            } else if (ntoks != 0) {
                return fail("state macro tokens bad");
            }
            saved_macros[key] = std::move(m);
        }
        if (r.pos != blob.size()) return fail("state trailing bytes");
    }
    const Script* cur_sc = resolve_script(cur_script);
    if (!cur_sc) return fail("state script missing");
    if (pc < 0 || pc > (int)cur_sc->tokens.size()) return fail("state pc outside script");
    for (auto& f : cstack) {
        f.script = resolve_script(f.script_name);
        if (!f.script) return fail("state call frame script missing");
    }

    // ---- commit ----
    if (has_macro_tab) macros_ = std::move(saved_macros);
    cur_script_ = cur_script;
    script_ = cur_sc;
    pc_ = pc;
    call_stack_ = std::move(cstack);
    macro_depth_ = (int)macro_depth;
    vars_ = std::move(vars);
    page_ = std::move(page);
    logged_page_size_ = page_.size();
    page_speaker_ = page_speaker;
    page_has_speaker_ = page_has_speaker != 0;
    cur_speaker_ = cur_speaker;
    font_size_ = font_size; font_r_ = fr; font_g_ = fg; font_b_ = fbb; font_bold_ = fb != 0;
    def_size_ = def_size; def_r_ = dr; def_g_ = dg; def_b_ = db; def_bold_ = dbb != 0;
    wait_ = (w <= (uint32_t)Wait::Time) ? (Wait)w : Wait::None;
    page_clear_on_wake_ = pcw != 0;
    clock_ms_ = clock;
    wait_until_ms_ = clock + wait_rem;
    title_ = title;
    layers_.clear();
    layer_order_.clear();
    for (auto& e : sl) {
        Layer& L = e.L;
        if (L.has_frame && !L.frame.empty()) {
            Image fi;
            if (load_image_asset("data/image/" + L.frame, fi)) { L.frame_img = std::move(fi); L.has_frame = true; }
            else L.has_frame = false;
        }
        if (L.has_img && !L.storage.empty()) {
            Image img; std::string er; bool ok = false;
            const std::string dir = L.img_dir.empty() ? (e.name == "base" ? std::string("bgimage") : std::string("image")) : L.img_dir;
            if (dir == "bgimage") {
                ok = load_image_asset("data/bgimage/" + L.storage, img, &er);
                if (!ok && starts_with(lower(L.storage), "bgimage/")) ok = load_image_asset("data/" + L.storage, img, &er);
            } else {
                ok = load_image_asset("data/" + dir + "/" + L.storage, img, &er);
                if (!ok && dir == "image" && load_image_asset("data/fgimage/" + L.storage, img, &er)) ok = true;
            }
            if (ok) { L.img = std::move(img); L.has_img = true; L.img_w = L.img.width; L.img_h = L.img.height; }
            else { L.has_img = false; log_line("[load] image reload failed: " + dir + "/" + L.storage); }
        } else {
            L.has_img = false;
        }
        layer_order_.push_back(e.name);
        layers_[e.name] = std::move(L);
    }
    charas_ = std::move(charas);
    ptexts_ = std::move(ptexts);
    name_ptext_ = name_ptext;
    buttons_ = std::move(buttons);
    menu_visible_ = menu_vis != 0;
    message_visible_default_ = msg_vis != 0;
    bgm_ = Bgm{};
    if (bgm_playing && !bgm_storage.empty()) {
        if (load_bgm(bgm_storage)) { bgm_.pos = (size_t)bgm_pos; bgm_.playing = true; }
    }
    ui_mode_ = 0;
    ui_msg_.clear();
    ui_swallow_up_ = false;
    auto_click_timer_ = 0;
    auto_click_phase_ = 0;
    finished_ = false;
    running_ = true;
    return true;
}

bool TyranoEngine::save_slot(int slot) {
    if (slot < 0 || slot >= 3) return false;
    std::string first;
    for (char ch : page_text()) {
        if (ch == '\n' || ch == '\r') { if (!first.empty()) break; continue; }
        first.push_back(ch);
        if (first.size() >= 36) break;
    }
    std::string meta = "script=" + cur_script_ + " pc=" + std::to_string(pc_) + " " + first;
    std::string serr;
    bool ok = store_.save_slot("tyrano", slot, meta, serialize_state(), &serr);
    ui_msg_ = ok ? ("已保存到存档 " + std::to_string(slot + 1)) : ("保存失败: " + serr);
    ui_msg_until_ms_ = clock_ms_ + 2500;
    log_line("[save] slot " + std::to_string(slot) + (ok ? " ok" : " FAIL: " + serr));
    return ok;
}

bool TyranoEngine::load_slot(int slot) {
    if (slot < 0 || slot >= 3) return false;
    std::string meta, blob, serr;
    if (!store_.load_slot("tyrano", slot, meta, blob, &serr)) {
        ui_msg_ = "读取存档 " + std::to_string(slot + 1) + " 失败: " + serr;
        ui_msg_until_ms_ = clock_ms_ + 2500;
        log_line("[load] slot " + std::to_string(slot) + " FAIL: " + serr);
        return false;
    }
    if (!restore_state(blob, &serr)) {
        ui_msg_ = "读档数据损坏: " + serr;
        ui_msg_until_ms_ = clock_ms_ + 2500;
        log_line("[load] slot " + std::to_string(slot) + " FAIL: " + serr);
        return false;
    }
    ui_mode_ = 0;
    log_line("[load] slot " + std::to_string(slot) + " ok script=" + cur_script_ + " pc=" + std::to_string(pc_) + " text=" + page_text());
    return true;
}

void TyranoEngine::ui_click(int x, int y) {
    const int px = width_ / 8, py = height_ / 10, pw = width_ * 3 / 4;
    const int bx = px + 60, bw = pw - 120, bh = std::clamp(height_ / 16, 34, 56), gap = bh / 4;
    int y0 = py + std::clamp(height_ / 14, 44, 84);
    auto hit = [&](int idx) { int ry = y0 + idx * (bh + gap); return x >= bx && x < bx + bw && y >= ry && y < ry + bh; };
    if (ui_mode_ == 1) {
        if (hit(0)) ui_open(2);
        else if (hit(1)) ui_open(3);
        else if (hit(2)) ui_open(4);
        else if (hit(3)) ui_close();
    } else if (ui_mode_ == 2 || ui_mode_ == 3) {
        for (int sl = 0; sl < 3; ++sl) {
            if (hit(sl)) {
                if (ui_mode_ == 2) save_slot(sl);
                else load_slot(sl);
                return;
            }
        }
        if (hit(3)) ui_open(1);
    } else if (ui_mode_ == 4) {
        if (hit(0)) ui_cycle("bgm_volume");
        else if (hit(1)) ui_cycle("text_speed");
        else if (hit(2)) ui_open(1);
    }
}

void TyranoEngine::render_ui() {
    const int px = width_ / 8, py = height_ / 10, pw = width_ * 3 / 4, ph = height_ * 4 / 5;
    surface_.fill_rect(px - 3, py - 3, pw + 6, ph + 6, 255, 200, 140, 220);
    surface_.fill_rect(px, py, pw, ph, 26, 24, 30, 242);
    const int bx = px + 60, bw = pw - 120, bh = std::clamp(height_ / 16, 34, 56), gap = bh / 4;
    int y0 = py + std::clamp(height_ / 14, 44, 84);
    const int fsz = std::clamp(height_ / 26, 16, 30);
    SoftTextStyle st;
    st.size = fsz;
    st.r = 255; st.g = 236; st.b = 210; st.a = 255;
    st.line_height = fsz + 8;
    st.shadow = false;
    const char* title = ui_mode_ == 1 ? "系统菜单" : (ui_mode_ == 2 ? "保存进度" : (ui_mode_ == 3 ? "读取进度" : "设置"));
    if (glyph_) soft_draw_text(surface_, glyph_, title, px + 60, py + 22, bw, st, 1);
    std::vector<std::string> rows;
    if (ui_mode_ == 1) rows = {"保存进度", "读取进度", "设置", "返回游戏"};
    else if (ui_mode_ == 2 || ui_mode_ == 3) {
        for (int sl = 0; sl < 3; ++sl) {
            std::string meta;
            bool have = store_.slot_meta("tyrano", sl, meta);
            rows.push_back("存档 " + std::to_string(sl + 1) + "  " + (have ? meta : std::string("（空）")));
        }
        rows.push_back("返回");
    } else {
        std::string sp = text_speed_ms_ > 0 ? (std::to_string(text_speed_ms_) + " ms") : std::string("跟随脚本");
        rows.push_back("BGM 音量: " + std::to_string((int)(bgm_gain_ * 100.0f + 0.5f)) + "%");
        rows.push_back("自动点击间隔: " + sp);
        rows.push_back("返回");
    }
    for (size_t i = 0; i < rows.size(); ++i) {
        int ry = y0 + (int)i * (bh + gap);
        surface_.fill_rect(bx, ry, bw, bh, 58, 46, 44, 235);
        surface_.fill_rect(bx, ry, 4, bh, 255, 180, 96, 255);
        if (glyph_) soft_draw_text(surface_, glyph_, rows[i], bx + 24, ry + (bh - fsz) / 2, bw - 40, st, 1);
    }
    if (!ui_msg_.empty() && clock_ms_ < ui_msg_until_ms_) {
        SoftTextStyle ms = st;
        ms.r = 255; ms.g = 196; ms.b = 120;
        if (glyph_) soft_draw_text(surface_, glyph_, ui_msg_, px + 60, py + ph - fsz - 24, bw, ms, 1);
    }
}

}  // namespace vgemu

using vgemu::TyranoEngine;
REGISTER_ENGINE(TyranoEngine, "tyrano", "TyranoScript");
