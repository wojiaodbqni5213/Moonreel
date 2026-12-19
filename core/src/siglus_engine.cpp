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
#include <set>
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
bool cfg_has(const std::vector<std::string>& c, const std::string& key) {
    std::string p = siglus::lower_ascii(key) + "=";
    for (const auto& s : c)
        if (s.compare(0, p.size(), p) == 0) return true;
    return false;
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
bool utf8_cont(unsigned char c) { return (c & 0xC0) == 0x80; }
size_t utf8_count(const std::string& s) {
    size_t n = 0;
    for (unsigned char c : s) if (!utf8_cont(c)) ++n;
    return n;
}
// 取前 n 个码点的字节前缀；若 n 超过总码点数，返回整串并把 *complete 置 true。
std::string utf8_prefix(const std::string& s, size_t n, bool* complete = nullptr) {
    size_t seen = 0, i = 0;
    while (i < s.size() && seen < n) {
        ++i;
        while (i < s.size() && utf8_cont((unsigned char)s[i])) ++i;
        ++seen;
    }
    if (complete) *complete = (i >= s.size());
    return s.substr(0, i);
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

    // 画布尺寸：按 Gameexe SCREEN_SIZE 动态决定（Rewrite+ 1280x720；終のステラ/在月/SSR 1920x1080）
    int W = 1280, H = 720;
    int text_cols = 0, text_rows = 0;  // NOVEL_MODE 下的每页列/行数（MOJI_CNT）
    int profile = 0;  // 0 = Rewrite+ 旧 ABI（sys20_adv00 转发 + 合成标题）, 1 = 新 ABI（直接 stage 解释）
    int title_variant = 0;  // 0 rewrite, 1 stella, 2 tsuki/ssr

    SoftSurface canvas;
    SiglusFontRaster face_raster;       // face-aware 平台回调（CoreText 等；真实字体切换依赖它）
    SoftGlyphRaster fallback_raster;    // face-blind 回退（不参与字体区分）
    SoftGlyphRaster glyph_raster;       // 当前生效的光栅缓存

    struct Layer {
        std::shared_ptr<const G00Cut> cut;
        int x = 0, y = 0;
        int dw = 0, dh = 0;  // 非 0 时最近邻缩放贴图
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

    // ---------- 逐字显示 / 自动模式 ----------
    bool tw_enabled = false;      // 新 ABI 游戏默认开启；Rewrite+ 旧路径保持瞬时显示
    size_t shown_cps = 0;         // 当前页已显示的码点数
    int type_speed = 2;           // 每帧推进码点数
    int auto_delay_frames = 42;   // 自动模式下每句停留帧数
    int auto_hold = 0;
    int frame_counter = 0;

    // ---------- 新 ABI（終のステラ/在月/SSR）stage 对象模型 ----------
    struct StageObj {
        std::string name;      // 资源名（g00）
        int patno = 0;
        bool created = false;
        bool visible = false;  // 是否参与绘制（DISP）
        int x = 0, y = 0;
        int order = 0, layer = 0;
        int alpha = 255;
        int scale_x = 1000, scale_y = 1000;
        int color_rate = 255;
        uint32_t cut = 0;
        std::string tag;       // "bg" / "chr" / "cg" / ""
    };
    std::map<int, StageObj> stages[3];  // 0=BACK, 1=FRONT, 2=NEXT
    std::string cg_name;
    std::vector<std::string> choices;
    int sel_result = -1;
    bool waiting_sel = false;
    bool new_abi = false;
    int new_warned = 0;
    // 新 ABI 下 argv/局部变量：当前只保留全局简单 int/str 变量（vars_int/vars_str 已有）
    // 新 ABI 选择支：等待选项按钮值
    int ignore_until_return = 0;

    struct Val {
        int form = 10;  // 10 int, 20 str, 0 placeholder/element, 99 元素链引用(FM_OBJECT 等)
        int64_t i = 0;
        std::string s;
        std::vector<int64_t> ref;  // form==99: 嵌套元素链（对应 ELM_POINT 区段）
    };
    std::vector<Val> st;
    std::vector<size_t> marks;
    std::map<uint64_t, int64_t> chain_vars_i;  // 新 ABI：按元素链哈希的标量变量（如 GLOBAL.CUR_CALL[..]）
    std::map<uint64_t, std::string> chain_vars_s;
    template <typename T>
    static uint64_t chain_key_of(const std::vector<T>& c) {
        uint64_t h = 1469598103934665603ULL;
        for (T vv : c) {
            int64_t v = int64_t(vv);
            h ^= uint64_t(uint32_t(int32_t(v))) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
            h *= 1099511628211ULL;
        }
        return h;
    }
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

    std::shared_ptr<const G00Cut> image(const std::string& n, uint32_t cut = 0, bool quiet = false) {
        std::string k = siglus::lower_ascii(n) + "#" + std::to_string(cut);
        auto it = image_cache.find(k);
        if (it != image_cache.end())
            if (auto p = it->second.lock()) return p;
        auto p = std::make_shared<G00Cut>();
        Bytes b;
        if (!read_resource(source, n, b) || !siglus::g00(std::move(b), cut, *p)) {
            if (!quiet) std::fprintf(stderr, "[siglus] G00 unavailable: %s cut=%u\n", n.c_str(), unsigned(cut));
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
        bool ok = false;
        if (read_resource(source, "bgm/" + n + ".ogg", b) && decode_ogg(b.data(), b.size(), pcm) && pcm.frames()) ok = true;
        if (!ok) {
            // .owp = XOR(0x39) 混淆的 Ogg/Vorbis（在月之彼岸邂逅 / 月彼 SSR 使用）
            Bytes w;
            if (read_resource(source, "bgm/" + n + ".owp", w)) {
                for (auto& c : w) c ^= 0x39;
                pcm = {};
                if (decode_ogg(w.data(), w.size(), pcm) && pcm.frames()) ok = true;
            }
        }
        if (!ok) {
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
    bool resource_exists(const std::string& n) {
        Bytes b;
        return read_resource(source, n, b);
    }

    bool load_game() {
        Bytes pack;
        if (!source.read_file("Scene.chs", pack) && !source.read_file("Scene.pck", pack)) {
            error = "Scene.chs/Scene.pck not found";
            return false;
        }
        if (!archive.open(std::move(pack))) { error = "invalid Scene.chs/Scene.pck archive"; return false; }
        // 密钥选择：优先游戏目录 key.toml（如罚抄汉化）；否则用内置密钥表逐一校验归档/配置。
        bool have_key = siglus::read_key(source, key);
        if (!have_key) {
            for (const auto& cand : siglus::builtin_keys()) {
                if (archive.keyed() && !archive.probe_key(cand)) continue;
                std::string probe_cfg;
                if (!siglus::config(source, cand, probe_cfg)) continue;
                key = cand;
                have_key = true;
                break;
            }
        }
        if (!have_key) {
            error = archive.keyed() ? "no matching Siglus key (key.toml absent; builtin keys failed)"
                                    : "Gameexe.chs/Gameexe.dat missing or invalid";
            return false;
        }
        std::string config_text;
        bool have_cfg = siglus::config(source, key, config_text);
        cfg = parse_config(config_text);
        if (!have_cfg && cfg.empty()) note("Gameexe.chs/dat missing; using defaults");
        auto size = parse_pair(cfg_get(cfg, "SCREEN_SIZE", "1280,720"), 1280, 720);
        if (size.first < 320 || size.first > 3840 || size.second < 240 || size.second > 2160 ||
            (size.first & 1) || (size.second & 1)) {
            error = "unsupported Siglus canvas size " + std::to_string(size.first) + "x" + std::to_string(size.second);
            return false;
        }
        W = size.first; H = size.second;
        note("canvas %dx%d (SCREEN_SIZE)", W, H);
        auto win = parse_pair(cfg_get(cfg, "MWND.000.WINDOW_POS", "0,440"), 0, H * 440 / 720);
        auto dim = parse_pair(cfg_get(cfg, "MWND.000.WINDOW_SIZE", "1280,280"), W, H * 280 / 720);
        auto pos = parse_pair(cfg_get(cfg, "MWND.000.MESSAGE_POS", "240,120"), W * 240 / 1280, H * 120 / 720);
        msg_x = std::clamp(pos.first, 0, W - 1);
        msg_y = std::clamp(win.second, 0, H - 1);
        msg_w = std::clamp(dim.first, 1, W);
        msg_h = std::clamp(dim.second, 1, H - msg_y);
        msg_size = std::clamp(parse_int(cfg_get(cfg, "MWND.000.MOJI_SIZE", "30"), 30), 12, 120);
        text_y = msg_y + std::clamp(pos.second, 0, msg_h - 40);
        text_cols = text_rows = 0;
        bool novel = parse_int(cfg_get(cfg, "MWND.000.NOVEL_MODE", "0"), 0) != 0;
        if (novel && cfg_has(cfg, "MWND.000.MOJI_CNT")) {
            auto mc = parse_pair(cfg_get(cfg, "MWND.000.MOJI_CNT", "0,0"), 0, 0);
            text_cols = std::clamp(mc.first, 0, 200);
            text_rows = std::clamp(mc.second, 0, 100);
        }
        auto npos = parse_pair(cfg_get(cfg, "MWND.000.NAME_WINDOW_POS", ""), msg_x, 58);
        name_size = std::clamp(parse_int(cfg_get(cfg, "MWND.000.NAME_MOJI_SIZE", "32"), 32), 12, 120);
        if (cfg_has(cfg, "MWND.000.NAME_WINDOW_POS")) {
            name_x = std::clamp(npos.first, 0, W - 1);
            name_y = std::clamp(msg_y + npos.second, 0, H - 40);
        } else {
            // 無 NAME_WINDOW_POS（終のステラ NAME_DISP_MODE=2）：姓名贴近正文左上
            name_x = std::clamp(msg_x, 0, W - 1);
            name_y = std::clamp(text_y - name_size - 14, 0, H - 40);
        }
        std::string frame = cfg_get(cfg, "WAKU.000.WAKU_FILE", "");
        frame_cut.reset();
        if (!frame.empty()) frame_cut = image(frame, 0);

        // 标题画面：真实标题素材按各作品组合；不执行标题场景字节码的动画/菜单逻辑。
        title_layers.clear();
        if (resource_exists("mn_tt_bga_bg00")) {
            title_variant = 0;
            set_layer(title_layers, 0, "mn_tt_bga_bg00", 0, -480);
            set_layer(title_layers, 1, "mn_tt_klogo00", 581, 307);
            set_layer(title_layers, 2, "mn_tt_rlogo00", 425, 425);
            set_layer(title_layers, 3, "mn_tt_menu00", 405, 619, 0);
        } else if (resource_exists("ef_title_logo") && resource_exists("_tm_01start")) {
            title_variant = 1;  // 終のステラ：真实标题文字 logo + START 按钮（背景为纯色天空渐变替代）
            set_layer(title_layers, 1, "ef_title_logo", 0, 0);
            if (auto b = image("_tm_01start", 0)) {
                title_layers[2] = {b, (W - b->image.width) / 2, H - b->image.height - H / 7, 0, 0};
            }
        } else if (resource_exists("_mm_bg00") && resource_exists("_mm00_base")) {
            title_variant = 2;  // 在月之彼岸邂逅 / 月彼 SSR
            set_layer(title_layers, 0, "_mm_bg00", 0, 0);
            set_layer(title_layers, 1, "_mm00_base", 0, 0);
            if (auto b = image("_mm00_start", 0)) {
                title_layers[2] = {b, W / 2 - b->image.width / 2, H - b->image.height - H / 5, 0, 0};
            }
        } else {
            // 未知新作：仅保留标题提示文字
            title_variant = 1;
        }
        new_abi = title_variant != 0;
        profile = new_abi ? 1 : 0;
        tw_enabled = new_abi;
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
        shown_cps = 0; auto_hold = 0; waiting_sel = false; choices.clear(); sel_result = -1;
        for (auto& stg : stages) stg.clear();
        cg_name.clear();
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
        std::vector<int64_t> ref;  // form==99: 嵌套元素链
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
            } else if (f == 10 || f == 13 || f == 30) {
                tmp[k].i = int64_t(uint32_t(popi()));
            } else {
                // 非标量实参（OBJECT/MWND/STAGE 等元素引用）：从最近的 ELM_POINT 起取一段元素链。
                tmp[k].form = 99;
                if (!marks.empty()) {
                    size_t m = std::min(marks.back(), st.size());
                    marks.pop_back();
                    for (size_t q = m; q < st.size(); ++q) tmp[k].ref.push_back(st[q].form == 20 ? 0 : st[q].i);
                    st.resize(m);
                }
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
        // 1280 宽保持旧排版（min(W-msg_x-24, 820)）；更宽画布按比例扩展；NOVEL_MODE 用 MOJI_CNT。
        int maxw = std::min(W - msg_x - 24, W * 820 / 1280);
        if (text_cols > 0) maxw = std::min(W - msg_x - 8, text_cols * msg_size + 4);
        int lines_per_page = text_rows > 0 ? text_rows : std::max(1, (H - ty - 12) / lh);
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
        shown_cps = tw_enabled ? 0 : utf8_count(text);
        auto_hold = 0;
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

    // ---------- 新 ABI（終のステラ/在月/SSR）显示模型 ----------
    static std::string classify_asset(const std::string& n) {
        std::string lo = siglus::lower_ascii(n);
        if (lo.empty()) return "";
        if (lo.rfind("bg", 0) == 0) return "bg";
        if (lo.rfind("cg", 0) == 0 || lo.rfind("ev", 0) == 0) return "cg";
        if (lo.rfind("bu_", 0) == 0 || lo.rfind("chr", 0) == 0 || lo.rfind("ch_", 0) == 0 || lo.rfind("tati", 0) == 0)
            return "chr";
        return "";
    }
    void show_bg(const std::string& n) {
        if (n.empty()) { if (!bg_name.empty()) { bg_name.clear(); erase_layer(story_layers, 0); } return; }
        if (bg_name == n && story_layers.count(0)) return;
        bg_name = n;
        // 背景切回通常表示前一段 CG/演出结束：清掉上一张 CG 覆盖层，避免遮挡背景与立绘
        if (!cg_name.empty()) { cg_name.clear(); erase_layer(story_layers, 2); }
        if (!set_layer(story_layers, 0, n, 0, 0, 0)) { note("BG missing: %s", n.c_str()); erase_layer(story_layers, 0); }
        else note("BG -> %s", n.c_str());
    }
    // 立绘逻辑名 → 实际 g00 资源名。
    //  終のステラ: bu_<ch><set>0_<nn> → BS<set>_<CH>01_BASE01（立绘复合底图；F01_nn 为表情部件）
    //  在月/SSR  : bu_<ch><mm>_<nn> → BU_<CH><grp>_<NN>B 等
    std::string resolve_sprite_asset(const std::string& n) {
        std::string lo = siglus::lower_ascii(n);
        if (lo.rfind("bu_", 0) != 0 || lo.size() < 6) {
            if (auto p = image(n, 0, true)) return n;
            return "";
        }
        std::string rest = lo.substr(3);
        std::string ch = rest.substr(0, 2);
        std::string CH = upper_ascii(ch);
        size_t us = rest.find('_');
        std::string nn = us == std::string::npos ? rest.substr(2) : rest.substr(us + 1);
        std::string NN = upper_ascii(nn);
        std::vector<std::string> cands;
        std::vector<std::string> nns{NN};
        if (NN.size() > 2) nns.push_back(NN.substr(0, 2));
        if (NN.size() > 2 && NN[0] == '1') nns.push_back(NN.substr(1));
        if (rest.size() >= 3 && rest[2] >= '1' && rest[2] <= '3') {
            std::string st(1, rest[2]);
            for (const char* outfit : {"01", "02", "03"})
                cands.push_back("BS" + st + "_" + CH + outfit + "_BASE01");
            for (const auto& nnv : nns)
                cands.push_back("BS" + st + "_" + CH + "_F01_" + nnv);
        }
        auto add_bu = [&](const std::string& NNx) {
            for (const char* grp : {"10", "11", "20", "21", "30", "31", "40", "41", "50", "51", "52",
                                    "60", "61", "62", "70", "71", "12", "13", "22", "23"}) {
                cands.push_back("BU_" + CH + grp + "_" + NNx + "B");
                cands.push_back("BU_" + CH + grp + "_" + NNx);
            }
        };
        for (const auto& nnv : nns) add_bu(nnv);
        cands.push_back(upper_ascii(lo));
        for (const auto& c : cands) {
            if (auto p = image(c, 0, true)) return c;
        }
        return "";
    }
    void show_sprite(const std::string& n, int x = 0, int y = 0) {
        if (n.empty()) { sprite_name.clear(); erase_layer(story_layers, 1); return; }
        std::string old_sprite = sprite_name;
        sprite_name = n;
        // 显示立绘时若上一张 CG 仍覆盖，先撤掉 CG 层（演出回到人物对话）
        if (!cg_name.empty() && story_layers.count(2)) { cg_name.clear(); erase_layer(story_layers, 2); }
        std::string asset = new_abi ? resolve_sprite_asset(n) : std::string();
        if (new_abi) {
            if (asset.empty()) {
                // 表情差分资源缺失时，若仍是同一角色则保留当前立绘，避免画面闪烁消失
                bool same_char = old_sprite.size() >= 5 && n.size() >= 5 && siglus::lower_ascii(old_sprite.substr(0, 5)) == siglus::lower_ascii(n.substr(0, 5));
                if (!same_char || !story_layers.count(1)) { note("CHR missing: %s", n.c_str()); erase_layer(story_layers, 1); }
                return;
            }
            auto p = image(asset, 0, true);
            if (!p) { erase_layer(story_layers, 1); return; }
            int dw = p->image.width, dh = p->image.height, px = x, py = y;
            // 放大立绘（1709x2920 / 1500x1500 等）等比缩至画布约 92% 高度，底部居中
            if (dh > H || dw > W) {
                double sc = std::min(double(H) * 0.92 / dh, double(W) * 0.96 / dw);
                dw = int(dw * sc); dh = int(dh * sc);
            }
            if (x == 0 && y == 0) { px = (W - dw) / 2; py = H - dh - H / 40; }
            story_layers[1] = {p, px, py, dw, dh};
            dirty = true;
            note("CHR -> %s (asset=%s %dx%d @%d,%d)", n.c_str(), asset.c_str(), dw, dh, px, py);
            return;
        }
        if (!set_layer(story_layers, 1, n, x, y, 0)) { note("CHR missing: %s", n.c_str()); erase_layer(story_layers, 1); }
        else { story_layers[1].x = x; story_layers[1].y = y; note("CHR -> %s @%d,%d", n.c_str(), x, y); }
    }
    void show_cg(const std::string& n) {
        if (n.empty()) { cg_name.clear(); erase_layer(story_layers, 2); return; }
        cg_name = n;
        auto p = image(n, 0, new_abi);
        std::string used = n;
        if (!p && new_abi) {
            // SSR/在月：CG 由 BASE + FACE 等部件合成；原始 cg_<ch>_<nn> 缺失时退回同前缀 BASE 图
            std::string lo = siglus::lower_ascii(n);
            std::vector<std::string> cands;
            size_t pos = lo.rfind('_');
            while (pos != std::string::npos && pos > 2) {
                std::string pre = upper_ascii(lo.substr(0, pos));
                cands.push_back(pre + "_BASE___000");
                cands.push_back(pre + "_BASE");
                cands.push_back(lo.substr(0, pos) + "_base___000");
                if (pos == 0) break;
                pos = lo.rfind('_', pos - 1);
            }
            for (const auto& c : cands) {
                if (auto q = image(c, 0, true)) { p = q; used = c; break; }
            }
        }
        if (!p) { note("CG missing: %s", n.c_str()); erase_layer(story_layers, 2); return; }
        story_layers[2] = {p, 0, 0, 0, 0};
        dirty = true;
        note("CG -> %s (asset=%s)", n.c_str(), used.c_str());
    }
    void refresh_stage_obj(const StageObj& o) {
        if (o.name.empty()) return;
        if (o.tag == "bg") show_bg(o.name);
        else if (o.tag == "chr") { if (sprite_name != o.name) show_sprite(o.name, o.x, o.y); else { story_layers[1].x = o.x; story_layers[1].y = o.y; dirty = true; } }
        else if (o.tag == "cg") show_cg(o.name);
    }
    void unbind_stage_obj(const StageObj& o) {
        if (o.name.empty()) return;
        if (o.tag == "bg" && bg_name == o.name) show_bg("");
        else if (o.tag == "chr" && sprite_name == o.name) show_sprite("");
        else if (o.tag == "cg" && cg_name == o.name) show_cg("");
    }
    void handle_stage(const std::vector<int32_t>& elm, const std::vector<Arg>& a) {
        if (elm.empty()) return;
        int stage = -1, idx = -1, op = -100;
        if (elm[0] == 49) {  // GLOBAL.STAGE[-1][stage][OBJECT][-1][idx][op]
            if (elm.size() >= 6 && elm[1] == -1 && elm[3] == 2 && elm[4] == -1) {
                stage = elm[2]; idx = elm[5]; op = elm.size() > 6 ? elm[6] : -100;
            } else return;
        } else {
            stage = elm[0] == 37 ? 0 : elm[0] == 38 ? 1 : 2;  // BACK/FRONT/NEXT
            if (elm.size() == 3 && elm[1] == 2 && elm[2] == -1) return;  // 列表级操作（未用）
            if (elm.size() >= 4 && elm[1] == 2 && elm[2] == -1) {
                idx = elm[3]; op = elm.size() >= 5 ? elm[4] : -100;
            } else if (elm.size() >= 5 && elm[1] == -1 && elm[2] == stage && elm[3] == 2 && elm[4] == -1) {
                stage = elm[2]; idx = elm.size() > 5 ? elm[5] : -1; op = elm.size() > 6 ? elm[6] : -100;
            } else return;
        }
        if (stage < 0 || stage > 2 || idx < 0 || idx > 8192) return;
        auto& stg = stages[stage];
        if (op == 38 || op == 39 || op == 40 || op == 120 || op == 130 || op == 132 || op == 165 || op == 174) {
            StageObj o; o.created = true;
            const size_t argc = a.size();
            for (size_t k = 0; k < std::min<size_t>(argc, 2); ++k)
                if (a[k].form == 20 && !a[k].s.empty()) { o.name = a[k].s; break; }
            bool disp = false;
            if (argc >= 2) disp = a[1].form == 10 ? a[1].i != 0 : true;
            if (argc >= 4) { o.x = int(a[2].i); o.y = int(a[3].i); }
            if (argc >= 5) o.patno = int(a[4].i);
            o.visible = disp;
            o.tag = classify_asset(o.name);
            auto prev = stg.find(idx);
            if (prev != stg.end() && (prev->second.name != o.name || prev->second.tag != o.tag)) unbind_stage_obj(prev->second);
            stg[idx] = o;
            if (o.visible && !o.name.empty()) refresh_stage_obj(o);
            return;
        }
        auto it = stg.find(idx);
        if (op == 36) {  // FREE
            if (it != stg.end()) { unbind_stage_obj(it->second); stg.erase(it); }
            return;
        }
        if (op == 35 || op == 37) {  // INIT / INIT_PARAM
            if (it != stg.end()) { it->second.x = it->second.y = 0; it->second.scale_x = it->second.scale_y = 1000; it->second.alpha = 255; }
            return;
        }
        if (it == stg.end()) { StageObj o; o.created = true; stg[idx] = o; it = stg.find(idx); }
        StageObj& o = it->second;
        int val_i = 0; std::string val_s; bool has_s = false;
        if (!a.empty()) {
            if (a[0].form == 20) { val_s = a[0].s; has_s = true; } else val_i = int(a[0].i);
        }
        bool eve = (op == 51 || op == 64 || op == 67 || op == 68 || op == 72 || op == 77 || op == 69);
        if (eve && a.size() >= 2) {
            if (op == 72 && a[0].form != 20) val_i = int(a[0].i);  // TR_EVE: [tr, time, ...]
            else {
                for (size_t k = 1; k < a.size(); ++k) if (a[k].form == 10) { val_i = int(a[k].i); break; }
            }
        }
        switch (op) {
            case 0: {  // DISP
                bool nv = has_s ? !val_s.empty() : (val_i != 0);
                if (nv != o.visible) { o.visible = nv; if (nv) refresh_stage_obj(o); else unbind_stage_obj(o); }
                break;
            }
            case 1: o.patno = val_i; refresh_stage_obj(o); break;
            case 2: o.layer = val_i; break;
            case 3: case 51: o.x = val_i; refresh_stage_obj(o); break;
            case 4: case 64: o.y = val_i; refresh_stage_obj(o); break;
            case 12: case 67: o.scale_x = val_i; break;
            case 13: case 68: o.scale_y = val_i; break;
            case 23: case 72: o.alpha = std::clamp(val_i, 0, 255); refresh_stage_obj(o); break;
            case 55: o.order = val_i; break;
            default: break;
        }
        if (op == 1 && has_s) { std::string t = classify_asset(val_s); if (!t.empty()) { o.name = val_s; o.tag = t; refresh_stage_obj(o); } }
    }
    void assign_stage_chain(const std::vector<int32_t>& chain, const Val& rhs) {
        Arg ar;
        if (rhs.form == 20) { ar.form = 20; ar.s = rhs.s; } else { ar.form = 10; ar.i = rhs.i; }
        std::vector<Arg> aa{ar};
        handle_stage(chain, aa);
    }
    std::set<std::string> user_logged;
    void user_command(uint32_t idx, const std::vector<Arg>& a) {
        const std::string& name = archive.cmd_name(idx);
        if (name.empty()) {
            if (user_logged.insert("#" + std::to_string(idx)).second) note("user cmd #%u (unnamed) -> no-op", idx);
            return;
        }
        // 背景 / CG / 立绘显示封装：按名参与实参中的资源名更新显示
        const bool is_bg_cmd = name.find("bg_object") != std::string::npos || name == "$$bg_disp" || name.find("_bg_") != std::string::npos;
        const bool is_cg_cmd = name.find("cg_object") != std::string::npos || name == "$$cg_disp" || name.find("_cg_") != std::string::npos;
        const bool is_chr_cmd = name.find("chr_object") != std::string::npos || name == "$$chr_disp";
        std::string asset;
        for (const auto& v : a) if (v.form == 20 && !v.s.empty() && !classify_asset(v.s).empty()) { asset = v.s; break; }
        if (!asset.empty() && (is_bg_cmd || is_cg_cmd || is_chr_cmd)) {
            std::string tag = classify_asset(asset);
            if (is_bg_cmd || tag == "bg") show_bg(asset);
            else if (is_cg_cmd || tag == "cg") show_cg(asset);
            else if (is_chr_cmd || tag == "chr") show_sprite(asset);
            return;
        }
        if (name == "$$exist_div_cgfile" || name == "$$check_div_cgfile") {
            // 返回值：假定 CG 分文件存在（走常规 CG 显示分支）
            return;
        }
        if (user_logged.insert(name).second) note("user cmd %s (%zu args) -> no-op", name.c_str(), a.size());
    }

    void command(const std::vector<int32_t>& elm, const std::vector<Arg>& a) {
        if (elm.empty() || dead) return;
        const int32_t root = elm[0];
        const int32_t op = elm.size() > 1 ? elm[1] : -1;
        auto as_i = [](const Arg& v) -> int64_t { return v.i; };
        auto as_s = [](const Arg& v) -> const std::string& { return v.s; };
        // 包级用户命令（0x7e000000 + inc_cmd 索引）：按名拦截显示封装，其余 no-op
        if (uint32_t(root) >= 0x7e000000u) {
            // 新 ABI 用户命令编码：0x7e000000 / 0x7f000000 保留高字节，低 24 位为 inc_cmd 索引
            user_command((uint32_t(root) - 0x7e000000u) & 0x00FFFFFFu, a);
            return;
        }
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
                if (new_abi) {
                    if (dest == "_00bup" || dest == "_00bupSub") {
                        for (size_t i = 1; i < a.size(); ++i) {
                            if (a[i].form == 20 && !a[i].s.empty() && a[i].s.rfind("$", 0) != 0 && a[i].s[0] != '_') {
                                std::string low = siglus::lower_ascii(a[i].s);
                                if (low.find(".g00") != std::string::npos || low.find('.') != std::string::npos) continue;
                                if (low.rfind("bu_", 0) == 0 || low.rfind("chr", 0) == 0 || low.rfind("ch_", 0) == 0 || low.rfind("tati", 0) == 0) {
                                    show_sprite(a[i].s);
                                    break;
                                }
                            }
                        }
                        return;
                    }
                    if (dest == "_00grp" || dest == "_00bupSub") return;
                    if (ignored_farcalls++ < 30) note("FARCALL %s ignored (new ABI)", dest.c_str());
                    return;
                }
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
                else if (new_abi && a.size() >= 1 && a[0].form == 20 && op != 0 && op != 4) {
                    // 新 ABI 的其他子操作（淡出/音量等）：0=播放,4=停止之外保守忽略
                }
                return;
            }
            case 37: case 38: case 49: case 73: {  // BACK / FRONT / STAGE / NEXT
                if (new_abi) { handle_stage(elm, a); return; }
                if (root == 38) {  // FRONT / object create（Rewrite 旧 ABI：标题/局部场景用）
                    if (op == 2 && a.size() >= 5 && !a[0].s.empty()) {
                        int id = int(as_i(a[1]));
                        set_layer(story_layers, id, as_s(a[0]), int(as_i(a[2])), int(as_i(a[3])),
                                  uint32_t(std::max<int64_t>(0, as_i(a[4]))));
                    } else if (op == 3 && !a.empty()) {
                        erase_layer(story_layers, int(as_i(a[0])));
                    }
                }
                return;
            }
            case 39:  // MATH / 表达式
            case 84:  // MSG_BLOCK
            case 18:  // KOE
            case 6:   // DISP
            case 13:  // PP
            case 14:  // R
            case 115: // PAGE
                if (root == 13 || root == 14 || (new_abi && root == 115)) {
                    commit_message();
                    if (!text.empty()) { wait_mode = true; auto_hold = 0; }
                }
                return;
            case 10:  // CLOSE
            case 11:  // CLEAR
                if (new_abi) {
                    if (root == 11) { text.clear(); name.clear(); pending_text.clear(); pages.clear(); }
                    dirty = true;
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
            case 44:  // PCMCH / SE（音频：当前仅忽略；BGM 走 root 42）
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
                            // 元素链求值：新 ABI 下读取按链哈希保存的局部/全局标量（如 CUR_CALL[..]），
                            // 旧 ABI（Rewrite+）保持占位 0 行为。
                            size_t m = marks.empty() ? 0 : std::min(marks.back(), st.size());
                            if (!marks.empty()) marks.pop_back();
                            if (new_abi) {
                                std::vector<int64_t> chain;
                                for (size_t q = m; q < st.size(); ++q) chain.push_back(int64_t(int32_t(st[q].i)));
                                uint64_t k = chain_key_of(chain);
                                int64_t val = 0;
                                auto it = chain_vars_i.find(k);
                                if (it != chain_vars_i.end()) val = it->second;
                                st.resize(m);
                                pushi(val, 10);
                            } else {
                                st.resize(m);
                                pushi(0, 0);
                            }
                        } else if (!marks.empty()) {
                            size_t m = marks.back();
                            if (new_abi) {
                                // 新 ABI COPY_ELM：复制链并为后续操作压入新的 ELM_POINT 标记（原链标记留给外层）。
                                size_t n0 = st.size();
                                marks.push_back(n0);
                                for (size_t i = m; i < n0; ++i) pushi(st[i].i, st[i].form);
                            } else {
                                for (size_t i = m; i < st.size(); ++i) pushi(st[i].i, st[i].form);
                            }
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
                    if (gosub_stack.empty()) {
                        if (new_abi) {
                            // 新 ABI：顶层剧情场景自然结束（调用方由标题/菜单包装场景负责），不视为错误
                            note("scene end: %s (RETURN without gosub, pc=%zu/%zu)", scene_name.c_str(), pc, current.code.size());
                            dead = true;
                            break;
                        }
                        fail("return without gosub");
                        break;
                    }
                    auto r = gosub_stack.back(); gosub_stack.pop_back();
                    if (r.second != scene_name) { fail("cross-scene gosub return not supported"); break; }
                    pc = r.first;
                    continue;
                }
                case 0x16:  // EOF
                    dead = true;
                    if (error.empty() && !new_abi) error = "scene EOF: " + scene_name;
                    break;
                case 0x20: {  // ASSIGN left_form right_form arg_list_id
                    int lform = take_u32(), rform = take_u32(); (void)take_u32();
                    Val rhs = pop();
                    if (!marks.empty()) {
                        size_t m = std::min(marks.back(), st.size());
                        marks.pop_back();
                        // left element chain (int codes) sits at [m, st.size())
                        std::vector<int32_t> chain;
                        if (new_abi)
                            for (size_t q = m; q < st.size(); ++q) chain.push_back(int32_t(st[q].i));
                        int32_t prop = st.size() - m >= 1 ? int32_t(st.back().i) : -1;
                        st.resize(m);
                        bool stage_target = new_abi && chain.size() >= 4 &&
                                            (chain[0] == 37 || chain[0] == 38 || chain[0] == 49 || chain[0] == 73);
                        if (stage_target) {
                            assign_stage_chain(chain, rhs);
                        } else if (new_abi) {
                            uint64_t k = chain_key_of(chain);
                            if (rform == 20 || rform == 23) chain_vars_s[k] = rhs.s;
                            else chain_vars_i[k] = rhs.i;
                            if (lform == 13 || lform == 23) {
                                if (rform == 20 || rform == 23) vars_str[uint32_t(prop)] = rhs.s;
                                else vars_int[uint32_t(prop)] = rhs.i;
                            }
                        } else if (lform == 13 || lform == 23) {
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
            if (title_variant == 1) canvas.clear(170, 190, 212, 255);
            else canvas.clear(12, 26, 44, 255);
            for (const auto& kv : title_layers) {
                const Layer& l = kv.second;
                canvas.blit_bgra(l.cut->image, l.x, l.y);
            }
            // 标题提示文字（用当前字体绘制，便于验证字体切换真实改变输出）
            if (title_variant == 0) {
                draw_text("按 Enter / 点击开始故事　·　action 9 切换字体", 360, 688, 760, 36, 22, 1);
            } else {
                int tw = std::min(W - 40, 800);
                draw_text("按 Enter / 点击开始故事　·　action 9 切换字体", (W - tw) / 2, H - 54, tw, 36, 22, 1);
            }
            dirty = false;
            return;
        }
        for (const auto& kv : story_layers) {
            const Layer& l = kv.second;
            if (!l.cut || l.cut->image.width <= 0) continue;
            if (l.dw > 0 && l.dh > 0) canvas.blit_bgra_scaled(l.cut->image, l.x, l.y, l.dw, l.dh);
            else canvas.blit_bgra(l.cut->image, l.x, l.y);
        }
        if (!text.empty() || !name.empty()) {
            if (frame_cut && frame_cut->image.height > 0) {
                canvas.blit_bgra(frame_cut->image, 0, msg_y, 255);
            } else {
                canvas.fill_rect(0, msg_y, msg_w, msg_h, 8, 12, 24, 210);
                canvas.fill_rect(0, msg_y, msg_w, 2, 120, 140, 190, 255);
            }
            if (!name.empty())
                draw_text(name, name_x, name_y, std::min(560, std::max(64, W - name_x - 16)), name_size + 8, name_size, 1);
            std::string display = text;
            if (tw_enabled && !text.empty()) display = utf8_prefix(text, shown_cps);
            if (!display.empty()) {
                int tw = text_cols > 0 ? std::min(W - msg_x - 8, text_cols * msg_size + 4)
                                       : std::min(W - msg_x - 16, W * 820 / 1280);
                draw_text(display, msg_x, text_y, tw, std::max(1, H - text_y - 10), msg_size, 0);
            }
        }
        dirty = false;
    }

    void advance_or_page() {
        confirm = false;
        auto_hold = 0;
        if (page_index + 1 < int(pages.size())) {
            ++page_index;
            text = pages[size_t(page_index)];
            shown_cps = tw_enabled ? 0 : utf8_count(text);
            dirty = true;
            return;
        }
        pages.clear(); page_index = 0; text.clear(); name.clear(); pending_text.clear(); dirty = true;
        shown_cps = 0;
        wait_mode = false;
    }

    void begin_story_from_title() {
        title = false; confirm = false; wait_mode = false;
        if (new_abi) {
            std::string target;
            if (archive.has("01_stella_01_1")) target = "01_stella_01_1";       // 終のステラ
            else if (archive.has("seen01001")) target = "seen01001";
            else {
                for (size_t i = 0; i < archive.scene_count(); ++i) {
                    const std::string& n = archive.name_at(i);
                    if (n.empty() || n[0] == '_' || n[0] == '$') continue;
                    target = n;
                    break;
                }
            }
            if (!target.empty()) begin_scene(target);
        } else {
            // 标题菜单 “Start” 经 seen01000 进入开场正文；本原型直接进入第一段剧情场景 seen01001。
            begin_scene("seen01001");
        }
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
    // Scene.chs（汉化改包）或 Scene.pck（原版）>= 1MB；Gameexe.chs / Gameexe.dat >= 1KB。
    bool has_scene = (src.file_size("Scene.chs", scene) && scene >= 1024 * 1024) ||
                     (src.file_size("Scene.pck", scene) && scene >= 1024 * 1024);
    if (!has_scene) return 0;
    bool has_cfg = (src.file_size("Gameexe.chs", gameexe) && gameexe >= 1024) ||
                   (src.file_size("Gameexe.dat", gameexe) && gameexe >= 1024);
    if (!has_cfg) return 0;
    if (!src.file_size("g00/BG001.g00", head) && !src.file_size("g00/bg001.g00", head)) {
        // 不强依赖某一个 G00；有 Scene + Gameexe 即可识别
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
    // 逐字显示：每帧推进 type_speed 个码点（仅新 ABI 游戏默认开启）
    if (p_->tw_enabled && !p_->text.empty()) {
        size_t total = utf8_count(p_->text);
        if (p_->shown_cps < total) {
            size_t ns = std::min(total, p_->shown_cps + size_t(std::max(1, p_->type_speed)));
            if (ns != p_->shown_cps) { p_->shown_cps = ns; p_->dirty = true; }
        }
    }
    for (int spin = 0; spin < 8; ++spin) {
        if (p_->wait_mode) {
            bool typing = p_->tw_enabled && !p_->text.empty() && p_->shown_cps < utf8_count(p_->text);
            if (typing) {
                if (p_->confirm) {  // 第一次确认：立即显示整句
                    p_->shown_cps = utf8_count(p_->text);
                    p_->confirm = false;
                    p_->auto_hold = 0;
                    p_->dirty = true;
                }
                break;
            }
            if (p_->tw_enabled) {
                if (p_->auto_click) {
                    if (p_->auto_hold <= 0) p_->auto_hold = p_->auto_delay_frames;
                    --p_->auto_hold;
                    if (p_->auto_hold > 0) break;
                    p_->advance_or_page();
                    if (p_->wait_mode) break;
                    continue;
                }
                if (p_->confirm) {
                    p_->advance_or_page();
                    if (p_->wait_mode) break;
                    continue;
                }
                break;
            }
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
    if (!p_->error.empty() && p_->dead && p_->text.empty()) {
        // 记录新 ABI 未覆盖问题（不重复刷屏）
        if (p_->new_warned == 0) { p_->new_warned = 1; p_->note("stopped: %s (scene=%s pc=%zu)", p_->error.c_str(), p_->scene_name.c_str(), p_->pc); }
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
std::string SiglusEngine::current_text() const {
    if (p_->tw_enabled && !p_->text.empty()) return utf8_prefix(p_->text, p_->shown_cps);
    return p_->text;
}
std::string SiglusEngine::current_full_text() const { return p_->text; }
std::string SiglusEngine::current_speaker() const { return p_->name; }
std::string SiglusEngine::current_font_face() const { return p_->face; }
std::string SiglusEngine::current_bgm() const { return p_->bgm_name; }
std::string SiglusEngine::current_background() const { return p_->bg_name; }
std::string SiglusEngine::current_sprite() const { return p_->sprite_name; }
std::string SiglusEngine::current_cg() const { return p_->cg_name; }
int SiglusEngine::canvas_width() const { return p_->W; }
int SiglusEngine::canvas_height() const { return p_->H; }
bool SiglusEngine::text_waiting() const { return p_->wait_mode; }
bool SiglusEngine::text_typing() const {
    return p_->tw_enabled && !p_->text.empty() && p_->shown_cps < utf8_count(p_->text);
}
bool SiglusEngine::in_choices() const { return p_->waiting_sel; }
int SiglusEngine::choice_count() const { return int(p_->choices.size()); }
std::vector<std::string> SiglusEngine::choices() const { return p_->choices; }
void SiglusEngine::set_typewriter(bool enabled) { p_->tw_enabled = enabled; p_->dirty = true; }
bool SiglusEngine::typewriter_enabled() const { return p_->tw_enabled; }
REGISTER_ENGINE(SiglusEngine, "siglus", "SiglusEngine")

}  // namespace vgemu
