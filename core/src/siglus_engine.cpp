// VGEmu — SiglusEngine (Rewrite+ 汉化版) 运行时原型
//
// 真实数据来源：Scene.chs（加密压缩字节码与 UTF-16LE 中文文本）、Gameexe.chs、g00/*.g00、bgm/*.ogg。
// 本文件有意保持自包含、只依赖公共头与 vgemu::siglus_format；不触碰平台播放器。
// 覆盖范围与限制见 core/tests/harness_siglus.cpp 末尾注释及交付汇报。
#include "vgemu/siglus_engine.h"
#include "vgemu/audio.h"
#include "vgemu/siglus_format.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace vgemu {
namespace {

using siglus::Bytes;
using siglus::Scene;
using siglus::G00Cut;
constexpr int W = 1280, H = 720;

std::wstring widen(const std::string& s) {
#ifdef _WIN32
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring r(size_t(std::max(0, n)), L'\0');
    if (n) MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), r.data(), n);
    return r;
#else
    (void)s;
    return {};
#endif
}

std::string upper_ascii(std::string s) {
    for (char& c : s)
        if (c >= 'a' && c <= 'z') c = char(c - 'a' + 'A');
    return s;
}

// Gameexe 配置按行解析为 "小写键=值"（跳过凭证类条目，绝不记录或使用）。
std::vector<std::string> parse_config(const std::string& text) {
    std::vector<std::string> out;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(pos, end - pos);
        pos = end + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
        if (line.empty() || line[0] != '#') continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = siglus::lower_ascii(line.substr(1, eq - 1));
        while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) key.pop_back();
        if (key.rfind("twitter.", 0) == 0 || key.find("api_key") != std::string::npos ||
            key.find("api_secret") != std::string::npos)
            continue;
        std::string val = line.substr(eq + 1);
        size_t a = val.find_first_not_of(" \t");
        if (a == std::string::npos) continue;
        val.erase(0, a);
        while (!val.empty() && (val.back() == ' ' || val.back() == '\t')) val.pop_back();
        size_t q = val.find_first_of("\"'");
        if (q != std::string::npos) {
            size_t e = val.find(val[q], q + 1);
            if (e != std::string::npos) val = val.substr(q + 1, e - q - 1);
        }
        out.push_back(key + "=" + val);
    }
    return out;
}
std::string cfg_get(const std::vector<std::string>& c, const std::string& key, const std::string& def = {}) {
    std::string p = siglus::lower_ascii(key) + "=";
    for (const auto& s : c)
        if (s.compare(0, p.size(), p) == 0) return s.substr(p.size());
    return def;
}
int parse_int(const std::string& s, int def) {
    if (s.empty()) return def;
    char* end = nullptr;
    long v = std::strtol(s.c_str(), &end, 10);
    if (end == s.c_str() || v < -1000000 || v > 1000000) return def;
    return int(v);
}
std::pair<int, int> parse_pair(const std::string& s, int da, int db) {
    size_t comma = s.find(',');
    if (comma == std::string::npos) return {parse_int(s, da), db};
    return {parse_int(s.substr(0, comma), da), parse_int(s.substr(comma + 1), db)};
}

// 资源读取：GameSource 抽象（桌面=本地目录，iOS=沙盒/解包回调）。
// 尝试原样、全小写、全大写三种大小写，兼容脚本里小写引用与 Windows 混排文件名（iOS 大小写敏感卷）。
bool read_resource(const GameSource& src, const std::string& raw, Bytes& out) {
    if (!src.read_file || raw.empty() || raw.size() > 512) return false;
    std::string name = raw;
    std::replace(name.begin(), name.end(), '\\', '/');
    if (name.find("..") != std::string::npos) return false;
    size_t slash = name.rfind('/');
    std::string dir = slash == std::string::npos ? "" : name.substr(0, slash + 1);
    std::string file = slash == std::string::npos ? name : name.substr(slash + 1);
    std::vector<std::string> bases;
    auto add = [&](const std::string& b) {
        if (b.empty()) return;
        for (const auto& x : bases)
            if (x == b) return;
        bases.push_back(b);
    };
    if (!dir.empty()) {
        add(name);
        add(siglus::lower_ascii(name));
        add(upper_ascii(name));
    } else {
        for (const char* d : {"g00/", "bg/", "bgm/", "wav/"}) {
            (void)d;
        }
        add(name);
        add(siglus::lower_ascii(name));
        add(upper_ascii(name));
        if (file.find('.') == std::string::npos) {
            add("g00/" + name + ".g00");
            add("g00/" + siglus::lower_ascii(name) + ".g00");
            add("g00/" + upper_ascii(name) + ".g00");
        } else {
            add("g00/" + name);
            add("g00/" + siglus::lower_ascii(name));
            add("g00/" + upper_ascii(name));
        }
    }
    for (const auto& p : bases)
        if (src.read_file(p, out)) return true;
    return false;
}
}  // namespace

struct SiglusEngine::Impl {
    GameSource source;
    siglus::Key key = siglus::rewrite_key;
    siglus::Archive archive;
    std::vector<std::string> cfg;
    Scene current;

    SoftSurface canvas;
    SiglusFontRaster face_raster;       // face-aware 平台回调（CoreText 等；真实字体切换依赖它）
    SoftGlyphRaster fallback_raster;    // face-blind 回退（不参与字体区分）
    SoftGlyphRaster glyph_raster;       // 当前生效的光栅缓存

    struct Layer {
        std::shared_ptr<const G00Cut> cut;
        int x = 0, y = 0;
    };
    std::map<int, Layer> title_layers;
    std::map<int, Layer> story_layers;
    std::map<std::string, std::weak_ptr<const G00Cut>> image_cache;

    // 字体：真实 GDI 字形光栅（Windows 内置）或 iOS 注入的 face-aware CoreText 回调
    std::vector<std::string> faces = {"Microsoft YaHei", "SimHei", "SimSun", "KaiTi"};
    size_t face_index = 0;
    std::string face = faces[0];
    bool used_raster_logged = false;

    // 音频：OGG 整曲解码，按 16ms/步 混音输出
    OggPcm bgm;
    size_t bgm_pos = 0;
    bool bgm_loop = true;
    std::string bgm_name;
    std::string bg_name, sprite_name;

    // VM
    size_t pc = 0;
    int line = 0;
    bool started = false, dead = false, title = true, dirty = true;
    bool auto_click = false, confirm = false;
    int pointer_x = -1, pointer_y = -1;
    int budget = 50000;
    std::string scene_name, error;
    std::string log;
    std::string text, name, pending_text, date_title;
    int page_index = 0;
    std::vector<std::string> pages;

    // 显示参数（来自 Gameexe.chs）
    int msg_x = 240, msg_y = 440, msg_w = 1280, msg_h = 280, msg_size = 30;
    int name_x = 250, name_y = 498, name_size = 32, text_y = 560;
    std::shared_ptr<const G00Cut> frame_cut;

    struct Val {
        int form = 10;  // 10 int, 20 str, 0 placeholder/element
        int64_t i = 0;
        std::string s;
    };
    std::vector<Val> st;
    std::vector<size_t> marks;
    std::vector<std::pair<size_t, std::string>> gosub_stack;  // 返回地址 + 场景名（保留接口）

    bool need(size_t n) const { return pc <= current.code.size() && n <= current.code.size() - pc; }
    int32_t take_u32() {
        if (!need(4)) { fail("truncated bytecode operand"); return 0; }
        int32_t v = int32_t(siglus::le32(current.code.data() + pc));
        pc += 4;
        return v;
    }
    void fail(const std::string& e) { if (error.empty()) error = e; dead = true; }
    void note(const char* fmt, ...) {
        char buf[1024];
        va_list ap; va_start(ap, fmt); std::vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
        log += buf; log += "\n";
        std::fprintf(stderr, "[siglus] %s\n", buf);
    }

    void pushi(int64_t v, int form = 10) { if (st.size() < 8192) st.push_back({form, v, {}}); }
    void pushs(std::string v) { if (st.size() < 8192) st.push_back({20, 0, std::move(v)}); }
    Val pop() {
        if (st.empty()) return {};
        Val v = std::move(st.back()); st.pop_back(); return v;
    }
    int64_t popi() { Val v = pop(); return v.form == 20 ? 0 : v.i; }
    std::string pops() { Val v = pop(); return v.form == 20 ? v.s : (v.s.empty() ? std::string() : v.s); }
    const std::string& str_at(uint32_t i) const {
        static const std::string empty;
        return i < current.strings.size() ? current.strings[i] : empty;
    }

    std::shared_ptr<const G00Cut> image(const std::string& n, uint32_t cut = 0) {
        std::string k = siglus::lower_ascii(n) + "#" + std::to_string(cut);
        auto it = image_cache.find(k);
        if (it != image_cache.end())
            if (auto p = it->second.lock()) return p;
        auto p = std::make_shared<G00Cut>();
        Bytes b;
        if (!read_resource(source, n, b) || !siglus::g00(std::move(b), cut, *p)) {
            std::fprintf(stderr, "[siglus] G00 unavailable: %s cut=%u\n", n.c_str(), unsigned(cut));
            return {};
        }
        if (image_cache.size() > 256) image_cache.clear();
        image_cache[k] = p;
        return p;
    }
    bool set_layer(std::map<int, Layer>& layers, int id, const std::string& n, int x, int y, uint32_t cut = 0) {
        auto p = image(n, cut);
        if (!p) return false;
        layers[id] = {std::move(p), x, y};
        dirty = true;
        return true;
    }
    void erase_layer(std::map<int, Layer>& layers, int id) {
        if (layers.erase(id)) dirty = true;
    }

    // ---------- 字形光栅（Windows GDI，按字体族真实切换） ----------
#ifdef _WIN32
    HDC gdi_dc = nullptr;
    struct GdiCacheEntry { HFONT font = nullptr; int asc = 0; int w = 0; int h = 0; };
    std::map<std::string, GdiCacheEntry> gdi_fonts;
    std::map<std::string, std::string> gdi_real_face;

    const GdiCacheEntry* gdi_font(const std::string& f, int size) {
        std::string k = f + ":" + std::to_string(size);
        auto it = gdi_fonts.find(k);
        if (it != gdi_fonts.end()) return &it->second;
        if (!gdi_dc) gdi_dc = CreateCompatibleDC(nullptr);
        if (!gdi_dc || size <= 0 || size > 200) return nullptr;
        HFONT font = CreateFontW(-size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                 OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH,
                                 widen(f).c_str());
        if (!font) return nullptr;
        HGDIOBJ old = SelectObject(gdi_dc, font);
        wchar_t real[128] = L"";
        GetTextFaceW(gdi_dc, 128, real);
        char utf8[384] = {0};
        WideCharToMultiByte(CP_UTF8, 0, real, -1, utf8, sizeof(utf8) - 1, nullptr, nullptr);
        gdi_real_face[f] = utf8;
        TEXTMETRICW tm{};
        GetTextMetricsW(gdi_dc, &tm);
        SelectObject(gdi_dc, old);
        GdiCacheEntry e;
        e.font = font;
        e.asc = tm.tmAscent > 0 ? int(tm.tmAscent) : size;
        e.w = size + 4;
        e.h = std::max(size, int(tm.tmHeight)) + 6;
        auto ins = gdi_fonts.emplace(k, e);
        return &ins.first->second;
    }
#endif

    SoftGlyphRaster gdi_raster() {
#ifdef _WIN32
        struct State { HDC dc = nullptr; HBITMAP bmp = nullptr; void* bits = nullptr; int w = 0, h = 0; };
        auto state = std::make_shared<State>();
        return [this, state](uint32_t cp, int size, SoftGlyph& out) -> bool {
            if (cp == 0 || cp == '\n' || cp == '\r') return false;
            const GdiCacheEntry* fe = gdi_font(face, size);
            if (!fe) return false;
            if (!state->dc) state->dc = CreateCompatibleDC(nullptr);
            if (!state->dc) return false;
            if (state->w != fe->w || state->h != fe->h || !state->bmp) {
                if (state->bmp) { DeleteObject(state->bmp); state->bmp = nullptr; }
                BITMAPINFO bi{};
                bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bi.bmiHeader.biWidth = fe->w;
                bi.bmiHeader.biHeight = -fe->h;
                bi.bmiHeader.biPlanes = 1;
                bi.bmiHeader.biBitCount = 32;
                bi.bmiHeader.biCompression = BI_RGB;
                state->bmp = CreateDIBSection(state->dc, &bi, DIB_RGB_COLORS, &state->bits, nullptr, 0);
                state->w = fe->w; state->h = fe->h;
            }
            if (!state->bmp || !state->bits) return false;
            HGDIOBJ oldbmp = SelectObject(state->dc, state->bmp);
            HGDIOBJ oldfont = SelectObject(state->dc, fe->font);
            RECT rc{0, 0, fe->w, fe->h};
            HBRUSH black = (HBRUSH)GetStockObject(BLACK_BRUSH);
            FillRect(state->dc, &rc, black);
            SetBkMode(state->dc, TRANSPARENT);
            SetTextColor(state->dc, RGB(255, 255, 255));
            wchar_t wc[2] = {(wchar_t)(cp & 0xFFFF), 0};
            TextOutW(state->dc, 2, 1, wc, 1);
            GdiFlush();
            out.width = fe->w; out.height = fe->h;
            out.alpha.assign(size_t(fe->w) * size_t(fe->h), 0);
            const uint8_t* px = (const uint8_t*)state->bits;
            for (int i = 0; i < fe->w * fe->h; ++i) out.alpha[size_t(i)] = px[size_t(i) * 4 + 1];
            SelectObject(state->dc, oldfont);
            SelectObject(state->dc, oldbmp);
            (void)cp;
            return true;
        };
#else
        return {};
#endif
    }

    SoftGlyphRaster active_glyph_raster() {
        if (!glyph_raster) {
            if (face_raster) {
                const std::string f = face;
                glyph_raster = [this, f](uint32_t cp, int size, SoftGlyph& g) {
                    return face_raster(f, cp, size, g);
                };
            } else if (fallback_raster) {
                glyph_raster = fallback_raster;
            } else {
#ifdef _WIN32
                glyph_raster = gdi_raster();
#else
                return {};
#endif
            }
        }
        return glyph_raster;
    }

    void draw_text(const std::string& s, int x, int y, int width, int height, int size, int lines) {
        if (s.empty()) return;
        SoftTextStyle style;
        style.size = size; style.r = 250; style.g = 250; style.b = 250; style.shadow = true;
        style.line_height = size + size / 6 + 2;
        auto raster = active_glyph_raster();
        if (!raster) {
            // 没有平台光栅回调时的可见诊断条（不影响正常桌面/iOS 路径）
            int cx = x, cy = y;
            for (uint32_t cp : utf8_codepoints(s)) {
                if (cp == '\n') { cx = x; cy += style.line_height; continue; }
                int cw = cp < 128 ? std::max(2, size / 2 - 2) : std::max(2, size - 3);
                canvas.fill_rect(cx, cy + size / 2, cw, 2, 235, 235, 235, 255);
                cx += cp < 128 ? std::max(1, size / 2) : size;
                if (cx + size > x + width) { cx = x; cy += style.line_height; }
            }
            (void)height; (void)lines;
            return;
        }
        int fit = std::max(1, height / style.line_height);
        if (lines > 0) fit = std::min(fit, lines);
        soft_draw_text(canvas, raster, s, x, y, width, style, fit);
    }

    // ---------- 音频 ----------
    void start_bgm(const std::string& n) {
        if (n.empty() || bgm_name == n) return;
        if (n.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos) return;
        Bytes b; OggPcm pcm;
        if (!read_resource(source, "bgm/" + n + ".ogg", b) || !decode_ogg(b.data(), b.size(), pcm) || !pcm.frames()) {
            note("BGM unavailable: %s", n.c_str());
            return;
        }
        bgm = std::move(pcm); bgm_pos = 0; bgm_name = n; bgm_loop = true;
        note("BGM play %s rate=%d channels=%d frames=%zu", n.c_str(), bgm.sample_rate, bgm.channels, bgm.frames());
    }
    void stop_bgm() {
        if (!bgm_name.empty()) note("BGM stop %s", bgm_name.c_str());
        bgm = {}; bgm_pos = 0; bgm_name.clear();
    }
    void mix(AudioChunk& audio) {
        audio = {};
        if (!bgm.frames()) return;
        audio.sample_rate = bgm.sample_rate; audio.channels = bgm.channels;
        const size_t want = size_t(std::max(1, (bgm.sample_rate * 16 + 500) / 1000)) * size_t(bgm.channels);
        while (audio.pcm.size() < want && bgm.frames()) {
            size_t n = std::min(want - audio.pcm.size(), bgm.pcm.size() - bgm_pos);
            audio.pcm.insert(audio.pcm.end(), bgm.pcm.begin() + bgm_pos, bgm.pcm.begin() + bgm_pos + n);
            bgm_pos += n;
            if (bgm_pos >= bgm.pcm.size()) {
                if (bgm_loop) bgm_pos = 0;
                else { bgm = {}; bgm_name.clear(); break; }
            }
        }
    }

    // ---------- 启动 ----------
    bool load_game() {
        Bytes pack;
        if (!source.read_file("Scene.chs", pack) && !source.read_file("Scene.pck", pack)) {
            error = "Scene.chs/Scene.pck not found";
            return false;
        }
        if (!archive.open(std::move(pack))) { error = "invalid Scene.chs/Scene.pck archive"; return false; }
        std::string config_text;
        bool have_cfg = siglus::config(source, key, config_text);
        cfg = parse_config(config_text);
        if (!have_cfg && cfg.empty()) note("Gameexe.chs/dat missing; using defaults");
        auto size = parse_pair(cfg_get(cfg, "SCREEN_SIZE", "1280,720"), W, H);
        if (size.first != W || size.second != H) {
            error = "unsupported Siglus canvas size " + std::to_string(size.first) + "x" + std::to_string(size.second);
            return false;
        }
        auto win = parse_pair(cfg_get(cfg, "MWND.000.WINDOW_POS", "0,440"), 0, 440);
        auto dim = parse_pair(cfg_get(cfg, "MWND.000.WINDOW_SIZE", "1280,280"), 1280, 280);
        auto pos = parse_pair(cfg_get(cfg, "MWND.000.MESSAGE_POS", "240,120"), 240, 120);
        msg_x = std::clamp(pos.first, 0, W - 1);
        msg_y = std::clamp(win.second, 0, H - 1);
        msg_w = std::clamp(dim.first, 1, W);
        msg_h = std::clamp(dim.second, 1, H - msg_y);
        msg_size = std::clamp(parse_int(cfg_get(cfg, "MWND.000.MOJI_SIZE", "30"), 30), 12, 60);
        text_y = msg_y + std::clamp(pos.second, 0, msg_h - 40);
        auto npos = parse_pair(cfg_get(cfg, "MWND.000.NAME_WINDOW_POS", "250,58"), 250, 58);
        name_x = std::clamp(npos.first, 0, W - 1);
        name_y = std::clamp(msg_y + npos.second, 0, H - 40);
        name_size = std::clamp(parse_int(cfg_get(cfg, "MWND.000.NAME_MOJI_SIZE", "32"), 32), 12, 60);
        std::string frame = cfg_get(cfg, "WAKU.000.WAKU_FILE", "");
        if (!frame.empty()) frame_cut = image(frame, 0);

        // 标题画面：真实标题素材（g00/mn_tt_*）按 Gameexe / 标题场景资源表组合；
        // 未执行 sys10_tt01 的完整动画脚本（见限制说明）。
        title_layers.clear();
        set_layer(title_layers, 0, "mn_tt_bga_bg00", 0, -480);
        set_layer(title_layers, 1, "mn_tt_klogo00", 581, 307);
        set_layer(title_layers, 2, "mn_tt_rlogo00", 425, 425);
        set_layer(title_layers, 3, "mn_tt_menu00", 405, 619, 0);
        ensure_scene_strings_not_needed();
        started = true; dead = false; title = true; dirty = true; pc = 0; st.clear(); marks.clear();
        return true;
    }
    void ensure_scene_strings_not_needed() {}

    bool begin_scene(const std::string& n) {
        Scene s;
        if (!archive.scene(n, key, s)) {
            fail("scene not found/invalid: " + n);
            return false;
        }
        current = std::move(s);
        scene_name = n; pc = 0; line = 0; st.clear(); marks.clear(); gosub_stack.clear();
        story_layers.clear(); text.clear(); name.clear(); pending_text.clear(); pages.clear();
        date_title.clear(); page_index = 0; dirty = true; bg_name.clear(); sprite_name.clear(); wait_mode = false;
        note("scene -> %s (code=%zu strings=%zu labels=%zu)", n.c_str(), current.code.size(),
             current.strings.size(), current.labels.size());
        return true;
    }

    // ---------- 场景解释器 ----------
    struct Arg {
        int form = 10;
        int64_t i = 0;
        std::string s;
        std::vector<Arg> list;
    };
    struct Desc { int form = 10; std::vector<Desc> list; };
    std::vector<Desc> read_arg_descs(int depth = 0) {
        uint32_t count = uint32_t(take_u32());
        if (dead || count > 256 || depth > 8) { fail("bad arg descriptor list"); return {}; }
        std::vector<Desc> ds(count);
        for (uint32_t k = 0; k < count; ++k) {
            int f = take_u32();
            ds[k].form = f;
            if (f == -1) ds[k].list = read_arg_descs(depth + 1);
        }
        return ds;
    }
    std::vector<Arg> read_arg_list(int depth = 0) {
        auto ds = read_arg_descs(depth);
        if (dead) return {};
        const size_t count = ds.size();
        // 栈顶是最后一个实参；依次弹出后再反转得到源码顺序
        std::vector<Arg> tmp(count);
        for (size_t k = 0; k < count; ++k) {
            int f = ds[k].form;
            tmp[k].form = f;
            if (f == -1) {
                // 嵌套列表（命名参数等）：消耗其描述对应的一个栈槽（占位）
                Val v = pop();
                tmp[k].i = v.i; tmp[k].s = v.s;
            } else if (f == 20 || f == 23) {
                tmp[k].s = pops();
            } else {
                tmp[k].i = int64_t(uint32_t(popi()));
            }
        }
        std::vector<Arg> args(count);
        for (size_t k = 0; k < count; ++k) args[k] = std::move(tmp[count - 1 - k]);
        for (size_t k = 0; k < count; ++k) {
            const size_t src = count - 1 - k;
            if (!ds[src].list.empty()) {
                // 仅保存描述树，供调试/扩展；当前按占位值处理
                for (const auto& nd : ds[src].list) {
                    Arg a; a.form = nd.form; args[k].list.push_back(std::move(a));
                }
            }
        }
        return args;
    }

    void commit_message() {
        // 将 pending_text 分页（每页最多 3 行），按真实中文字体绘制
        pending_text = strip_simple_markup(pending_text);
        if (pending_text.empty()) { dirty = true; return; }
        int lh = msg_size + msg_size / 6 + 2;
        int ty = text_y;
        int maxw = std::min(W - msg_x - 24, 820);
        int lines_per_page = std::max(1, (H - ty - 12) / lh);
        auto lines = soft_wrap_text(pending_text, msg_size, maxw);
        pages.clear();
        for (size_t i = 0; i < lines.size(); i += size_t(lines_per_page)) {
            std::string pg;
            for (size_t j = i; j < lines.size() && j < i + size_t(lines_per_page); ++j) {
                if (!pg.empty()) pg += "\n";
                pg += lines[j];
            }
            pages.push_back(pg);
        }
        page_index = 0;
        text = pages.empty() ? pending_text : pages[0];
        pending_text.clear();
        dirty = true;
    }
    // 原脚本可能内嵌 ruby/换行/等待控制符；当前仅保留可打印文本与中文标点。
    static std::string strip_simple_markup(const std::string& in) {
        std::string out;
        out.reserve(in.size());
        for (size_t i = 0; i < in.size(); ++i) {
            unsigned char c = (unsigned char)in[i];
            if (c == '\r') continue;
            out.push_back(char(c));
        }
        return out;
    }

    // 宿主对 sys20_adv00（剧本高级显示封装场景）的语义转发：
    //   (1, mode, name)                 背景；mode 0=直接，4/6=淡入黑，20=切换
    //   (17, ?, ?, name, max, max)      人物立绘（g00/<name>.g00 cut0）
    // 其他子命令/辅助场景按 no-op 处理并记录覆盖情况。
    void handle_adv(const std::vector<Arg>& a) {
        const int sub = a.size() > 1 ? int(a[1].i) : -1;
        if (sub == 1 && a.size() > 3) {
            const std::string& bg = a[3].s;
            bg_name = bg;
            if (bg.empty()) { erase_layer(story_layers, 0); return; }
            if (!set_layer(story_layers, 0, bg, 0, 0, 0)) note("BG missing: %s", bg.c_str());
            else note("BG -> %s", bg.c_str());
            return;
        }
        if (sub == 17 && a.size() > 4) {
            const std::string& ch = a[4].s;
            sprite_name = ch;
            if (ch.empty()) { erase_layer(story_layers, 1); return; }
            if (!set_layer(story_layers, 1, ch, 0, 0, 0)) note("CHR missing: %s", ch.c_str());
            else note("CHR -> %s", ch.c_str());
            return;
        }
        note("sys20_adv00: unhandled sub=%d argc=%zu (no-op)", sub, a.size());
    }

    void command(const std::vector<int32_t>& elm, const std::vector<Arg>& a) {
        if (elm.empty() || dead) return;
        const int32_t root = elm[0];
        const int32_t op = elm.size() > 1 ? elm[1] : -1;
        auto as_i = [](const Arg& v) -> int64_t { return v.i; };
        auto as_s = [](const Arg& v) -> const std::string& { return v.s; };
        switch (root) {
            case 4: {  // GLOBAL_JUMP(scene_name)
                if (!a.empty() && !a[0].s.empty()) {
                    if (begin_scene(a[0].s)) { title = false; }
                }
                return;
            }
            case 5: {  // GLOBAL_FARCALL
                if (a.empty() || a[0].s.empty()) return;
                const std::string dest = a[0].s;
                if (dest == "sys20_adv00") handle_adv(a);
                else if (dest == "sys10_tt01" || dest == "sys10_tt00" || dest == "sys10_su00") {}
                else {
                    // 其余辅助场景（sys00_sys00/sys10_mm02/sys30_cl00/sys50_ef00_ev10/$ny_set_movie 等）不进入执行
                    ++ignored_farcalls;
                }
                return;
            }
            case 42: {  // BGM
                if (op == 0 && !a.empty()) start_bgm(as_s(a[0]));
                else if (op == 4) stop_bgm();
                return;
            }
            case 38: {  // FRONT / object create（标题/局部场景用）
                if (op == 2 && a.size() >= 5 && !a[0].s.empty()) {
                    int id = int(as_i(a[1]));
                    set_layer(story_layers, id, as_s(a[0]), int(as_i(a[2])), int(as_i(a[3])),
                              uint32_t(std::max<int64_t>(0, as_i(a[4]))));
                } else if (op == 3 && !a.empty()) {
                    erase_layer(story_layers, int(as_i(a[0])));
                }
                return;
            }
            case 39:  // MATH / 表达式
            case 84:  // MSG_BLOCK
            case 18:  // KOE
            case 6:   // DISP
            case 13:  // PP
            case 14:  // R
                if (root == 13 || root == 14) {
                    commit_message();
                    if (!text.empty()) wait_mode = true;
                }
                return;
            case 54:  // TIMEWAIT
            case 55:  // TIMEWAIT_KEY
            case 58:  // OPEN_WAIT
            case 74:  // SET_TITLE
                if (root == 74 && !a.empty()) {
                    date_title = as_s(a[0]);
                    note("title/date: %s", date_title.c_str());
                }
                return;
            case 92:  // global getter/script state
            default: return;
        }
    }
    int ignored_farcalls = 0;

    void advance() {
        if (dead || wait_mode) return;
        int guard = budget;
        while (guard-- > 0 && !dead && !wait_mode) {
            if (!need(1)) { fail("pc past end of bytecode"); break; }
            const uint8_t op = current.code[pc++];
            switch (op) {
                case 0x00: continue;  // NOP
                case 0x01: line = take_u32(); continue;  // NL
                case 0x02: {  // PUSH form, value
                    int form = take_u32();
                    int32_t val = take_u32();
                    if (form == 20 || form == 23) pushs(str_at(uint32_t(val)));
                    else pushi(int64_t(uint32_t(val)), form);
                    continue;
                }
                case 0x03: {  // POP form
                    int form = take_u32();
                    if (form == 20 || form == 23) (void)pop(); else if (form != 0) (void)pop();
                    continue;
                }
                case 0x04: {  // COPY form (peek)
                    int form = take_u32();
                    if (!st.empty()) {
                        if (form == 20 || form == 23) pushs(st.back().s);
                        else pushi(st.back().i, form);
                    }
                    continue;
                }
                case 0x05:  // PROPERTY
                case 0x06:  // COPY_ELM
                case 0x07: {  // DEC_PROP
                    if (op == 0x05 || op == 0x06) {
                        if (op == 0x05) {
                            // 元素链求值：本原型不解析对象属性，按占位值处理
                            size_t m = marks.empty() ? 0 : std::min(marks.back(), st.size());
                            if (!marks.empty()) marks.pop_back();
                            st.resize(m);
                            pushi(0, 0);
                        } else if (!marks.empty()) {
                            size_t m = marks.back();
                            for (size_t i = m; i < st.size(); ++i) pushi(st[i].i, st[i].form);
                        }
                    } else {
                        take_u32(); const int32_t id = take_u32();
                        pushi(vars_int.count(uint32_t(id)) ? vars_int[uint32_t(id)] : 0, 13);
                    }
                    continue;
                }
                case 0x08: {  // ELM_POINT
                    if (marks.size() < 512) marks.push_back(st.size());
                    continue;
                }
                case 0x09: continue;  // ARG (compiler metadata)
                case 0x10: {  // GOTO immediate label
                    int32_t lab = take_u32();
                    jump_label(lab);
                    if (dead || wait_mode) break;
                    continue;
                }
                case 0x11:
                case 0x12: {  // GOTO_TRUE / GOTO_FALSE
                    int32_t lab = take_u32();
                    bool cond = popi() != 0;
                    if ((op == 0x11 && cond) || (op == 0x12 && !cond)) jump_label(lab);
                    if (dead || wait_mode) break;
                    continue;
                }
                case 0x13:
                case 0x14: {  // GOSUB / GOSUBSTR (local)
                    int32_t lab = take_u32();
                    read_arg_list();
                    gosub_stack.emplace_back(pc, scene_name);
                    jump_label(lab);
                    if (dead || wait_mode) break;
                    continue;
                }
                case 0x15: {  // RETURN
                    read_arg_list();
                    if (gosub_stack.empty()) { fail("return without gosub"); break; }
                    auto r = gosub_stack.back(); gosub_stack.pop_back();
                    if (r.second != scene_name) { fail("cross-scene gosub return not supported"); break; }
                    pc = r.first;
                    continue;
                }
                case 0x16:  // EOF
                    dead = true;
                    if (error.empty()) error = "scene EOF: " + scene_name;
                    break;
                case 0x20: {  // ASSIGN left_form right_form arg_list_id
                    int lform = take_u32(), rform = take_u32(); (void)take_u32();
                    Val rhs = pop();
                    if (!marks.empty()) {
                        size_t m = std::min(marks.back(), st.size());
                        marks.pop_back();
                        // left element chain (int codes) sits at [m, st.size())
                        int32_t prop = st.size() - m >= 1 ? int32_t(st.back().i) : -1;
                        st.resize(m);
                        if (lform == 13 || lform == 23) {
                            if (rform == 20 || rform == 23) { vars_str[uint32_t(prop)] = rhs.s; }
                            else { vars_int[uint32_t(prop)] = rhs.i; }
                        }
                    }
                    continue;
                }
                case 0x21: {  // OPERATE_1
                    int form = take_u32();
                    if (!need(1)) { fail("truncated unary op"); break; }
                    uint8_t opr = current.code[pc++];
                    Val v = pop();
                    if (form == 10) pushi(opr == 2 ? -v.i : (opr == 0x30 ? ~v.i : v.i), form);
                    else pushi(v.i, form);
                    continue;
                }
                case 0x22: {  // OPERATE_2
                    int lf = take_u32(), rf = take_u32();
                    if (!need(1)) { fail("truncated binary op"); break; }
                    uint8_t opr = current.code[pc++];
                    Val r = pop(), l = pop();
                    int64_t v = 0;
                    if (lf == 20 && rf == 20) {
                        if (opr == 0x01) pushs(l.s + r.s); else v = (l.s == r.s);
                    } else {
                        switch (opr) {
                            case 0x01: v = l.i + r.i; break;
                            case 0x02: v = l.i - r.i; break;
                            case 0x03: v = l.i * r.i; break;
                            case 0x04: v = r.i ? l.i / r.i : 0; break;
                            case 0x05: v = r.i ? l.i % r.i : 0; break;
                            case 0x10: v = l.i == r.i; break;
                            case 0x11: v = l.i != r.i; break;
                            case 0x12: v = l.i > r.i; break;
                            case 0x13: v = l.i >= r.i; break;
                            case 0x14: v = l.i < r.i; break;
                            case 0x15: v = l.i <= r.i; break;
                            case 0x20: v = l.i && r.i; break;
                            case 0x21: v = l.i || r.i; break;
                            case 0x31: v = l.i & r.i; break;
                            case 0x32: v = l.i | r.i; break;
                            case 0x33: v = l.i ^ r.i; break;
                            case 0x34: v = int64_t(uint32_t(l.i) << (uint32_t(r.i) & 31)); break;
                            case 0x35: v = int64_t(int32_t(l.i) >> (uint32_t(r.i) & 31)); break;
                            default: v = 0; break;
                        }
                        pushi(v, lf == 10 ? 10 : 0);
                    }
                    continue;
                }
                case 0x30: {  // COMMAND
                    const int32_t al_id = take_u32();
                    auto args = read_arg_list();
                    const int32_t named = take_u32();
                    if (dead || named < 0 || named > 256) { fail("bad named args count"); break; }
                    for (int32_t i = 0; i < named; ++i) (void)take_u32();
                    const int32_t ret_form = take_u32();
                    std::vector<int32_t> elm;
                    if (!marks.empty()) {
                        size_t m = std::min(marks.back(), st.size());
                        marks.pop_back();
                        for (size_t i = m; i < st.size(); ++i) elm.push_back(int32_t(st[i].i));
                        st.resize(m);
                    }
                    // 读标志（Rewrite+ 旧 ABI）：仅特定全局等待命令后紧跟 i32，且与 read_flag 行号表匹配
                    if (!dead && elm.size() == 1 &&
                        (elm[0] == 12 || elm[0] == 18 || elm[0] == 19 || elm[0] == 76 || elm[0] == 77 ||
                         elm[0] == 90 || elm[0] == 91 || elm[0] == 100 || elm[0] == 101 || elm[0] == 102 ||
                         elm[0] == 127) && need(4)) {
                        int32_t rfno = int32_t(siglus::le32(current.code.data() + pc));
                        if (rfno >= 0 && size_t(rfno) < current.flag_lines.size() &&
                            current.flag_lines[size_t(rfno)] == uint32_t(line))
                            pc += 4;
                    }
                    command(elm, args);
                    if (ret_form != 0) {
                        if (ret_form == 20 || ret_form == 23) pushs("");
                        else pushi(0, 10);
                    }
                    (void)al_id;
                    continue;
                }
                case 0x31: {  // TEXT read_flag
                    (void)take_u32();
                    pending_text += pops();
                    dirty = true;
                    continue;
                }
                case 0x32: {  // NAME
                    name = pops();
                    dirty = true;
                    continue;
                }
                case 0x33:  // SEL_BLOCK_START
                case 0x34:  // SEL_BLOCK_END
                    continue;
                default:
                    fail("unsupported Siglus opcode 0x" + std::to_string(op) + " at pc " + std::to_string(pc - 1));
                    break;
            }
            break;
        }
        if (guard <= 0 && !dead && !wait_mode) fail("instruction budget exceeded");
    }
    std::map<uint32_t, int64_t> vars_int;
    std::map<uint32_t, std::string> vars_str;
    bool wait_mode = false;

    void jump_label(int32_t lab) {
        if (lab < 0 || size_t(lab) >= current.labels.size()) { fail("label out of range"); return; }
        uint32_t off = current.labels[size_t(lab)];
        if (off > current.code.size()) { fail("label offset out of range"); return; }
        pc = off;
    }

    // ---------- 画面 ----------
    void draw() {
        if (!dirty) return;
        canvas.reset(W, H);
        canvas.clear(0, 0, 0, 255);
        if (title) {
            canvas.clear(12, 26, 44, 255);
            for (const auto& kv : title_layers) {
                const Layer& l = kv.second;
                canvas.blit_bgra(l.cut->image, l.x, l.y);
            }
            // 标题提示文字（用当前字体绘制，便于验证字体切换真实改变输出）
            draw_text("按 Enter / 点击开始故事　·　action 9 切换字体", 360, 688, 760, 36, 22, 1);
            dirty = false;
            return;
        }
        for (const auto& kv : story_layers) {
            const Layer& l = kv.second;
            if (l.cut && l.cut->image.width > 0) canvas.blit_bgra(l.cut->image, l.x, l.y);
        }
        if (!text.empty() || !name.empty()) {
            if (frame_cut && frame_cut->image.height > 0) {
                canvas.blit_bgra(frame_cut->image, 0, msg_y, 255);
            } else {
                canvas.fill_rect(0, msg_y, msg_w, msg_h, 8, 12, 24, 210);
                canvas.fill_rect(0, msg_y, msg_w, 2, 120, 140, 190, 255);
            }
            if (!name.empty()) draw_text(name, name_x, name_y, 560, name_size + 8, name_size, 1);
            if (!text.empty())
                draw_text(text, msg_x, text_y, std::min(W - msg_x - 16, 820), std::max(1, H - text_y - 10), msg_size, 0);
        }
        dirty = false;
    }

    void advance_or_page() {
        confirm = false;
        if (page_index + 1 < int(pages.size())) {
            ++page_index;
            text = pages[size_t(page_index)];
            dirty = true;
            return;
        }
        pages.clear(); page_index = 0; text.clear(); name.clear(); pending_text.clear(); dirty = true;
        wait_mode = false;
    }

    void begin_story_from_title() {
        title = false; confirm = false; wait_mode = false;
        // 标题菜单 “Start” 经 seen01000 进入开场正文；本原型直接进入第一段剧情场景 seen01001。
        begin_scene("seen01001");
        dirty = true;
    }

    void cycle_font_impl() {
        std::string old = face;
        face_index = (face_index + 1) % faces.size();
        face = faces[face_index];
        glyph_raster = nullptr;  // face-aware 回调闭包捕获新 face；GDI 路径按新 face 选字体
        dirty = true;
#ifdef _WIN32
        gdi_font(face, 20);
        note("font switch %s -> %s (GDI face=%s)", old.c_str(), face.c_str(), gdi_real_face[face].c_str());
#else
        note("font switch %s -> %s (CoreText face-aware)", old.c_str(), face.c_str());
#endif
    }
};

SiglusEngine::SiglusEngine() : p_(std::make_unique<Impl>()) {}
SiglusEngine::~SiglusEngine() = default;

int SiglusEngine::probe(const GameSource& src) const {
    if (!src.file_size) return 0;
    uint64_t scene = 0, gameexe = 0, head = 0;
    if (!src.file_size("Scene.chs", scene) || scene < 1024 * 1024) return 0;
    if (!src.file_size("Gameexe.chs", gameexe) || gameexe < 1024) return 0;
    if (!src.file_size("g00/BG001.g00", head) && !src.file_size("g00/bg001.g00", head)) {
        // 不强依赖某一个 G00；有 Scene.chs+Gameexe.chs 即可识别
    }
    return (scene > 10 * 1024 * 1024 ? 96 : 88) + (head ? 2 : 0);
}

bool SiglusEngine::start(const GameSource& src, std::string* err) {
    p_->source = src;
    p_->error.clear();
    p_->dead = false;
    p_->started = false;
    p_->wait_mode = false;
    p_->confirm = false;
    if (!p_->load_game()) {
        if (err) *err = p_->error.empty() ? "failed to start Siglus engine" : p_->error;
        return false;
    }
    return true;
}

bool SiglusEngine::step(Frame& frame, AudioChunk& audio) {
    if (!p_->started) return false;
    if (p_->title) {
        if (p_->confirm) p_->begin_story_from_title();
        if (p_->title) {
            p_->draw();
            p_->canvas.to_frame(frame);
            p_->mix(audio);
            return true;
        }
    }
    if (p_->dead && p_->wait_mode == false && p_->text.empty()) {
        // 场景结束（EOF）：仍可返回最后一帧，不再推进
    }
    for (int spin = 0; spin < 8; ++spin) {
        if (p_->wait_mode) {
            if (p_->confirm || p_->auto_click) {
                p_->advance_or_page();
                if (p_->wait_mode) break;  // 停留在下一页
                continue;
            }
            break;
        }
        if (p_->dead) break;
        p_->advance();
        if (p_->wait_mode || p_->dead) break;
    }
    p_->draw();
    p_->canvas.to_frame(frame);
    p_->mix(audio);
    return true;
}

void SiglusEngine::input(int key, bool down) {
    if (!down) return;
    if (key == 9) { p_->cycle_font_impl(); return; }
    if (key == 8) { p_->auto_click = true; return; }
    if (key == 0 || key == 13 || key == 32 || key == 1) { p_->confirm = true; return; }
}

void SiglusEngine::set_pointer(int x, int y) {
    p_->pointer_x = x;
    p_->pointer_y = y;
}

std::string SiglusEngine::last_error() const { return p_->error; }
void SiglusEngine::set_font_raster(SiglusFontRaster r) {
    p_->face_raster = std::move(r);
    p_->glyph_raster = nullptr;
    p_->dirty = true;
}
void SiglusEngine::set_glyph_raster(SoftGlyphRaster r) {
    p_->fallback_raster = std::move(r);
    p_->glyph_raster = p_->fallback_raster;
    p_->dirty = true;
}
void SiglusEngine::set_font_face(const std::string& f) {
    if (f.empty() || p_->face == f) return;
    std::string old = p_->face;
    p_->face = f;
    p_->glyph_raster = nullptr;
    p_->dirty = true;
    p_->note("font switch %s -> %s (set_font_face)", old.c_str(), f.c_str());
}
void SiglusEngine::cycle_font() { p_->cycle_font_impl(); }
void SiglusEngine::set_auto_click(bool enabled) {
    p_->auto_click = enabled;
    if (!enabled) p_->confirm = false;
}
bool SiglusEngine::exited() const { return p_->dead; }
bool SiglusEngine::showing_title() const { return p_->title; }
std::string SiglusEngine::current_scene_name() const { return p_->scene_name; }
std::string SiglusEngine::current_text() const { return p_->text; }
std::string SiglusEngine::current_speaker() const { return p_->name; }
std::string SiglusEngine::current_font_face() const { return p_->face; }
std::string SiglusEngine::current_bgm() const { return p_->bgm_name; }
std::string SiglusEngine::current_background() const { return p_->bg_name; }
std::string SiglusEngine::current_sprite() const { return p_->sprite_name; }
REGISTER_ENGINE(SiglusEngine, "siglus", "SiglusEngine")

}  // namespace vgemu
