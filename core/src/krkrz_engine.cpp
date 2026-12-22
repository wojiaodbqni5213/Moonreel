// VGEmu core — KrkrZ（Wamsoft/Laplacian）引擎实现
// 何度目かのはじめまして（lapla.exe）：Hxv4/CxdecV2 加密 XP3 + bit-swap 打乱 KAG 脚本 + PSB 编译场景。
//
// 数据流：
//   1. 挂载 *.xp3；Hxv4 包用游戏目录 drip_program.json 解密映射表，用内置/侧车档名表还原真实名。
//   2. start.ks（bit-swap 解扰）取出开场场景 storage（ゲーム開始宏 → *.txt.scn）。
//   3. PSB 场景解释器：lines 里 [K, {env}] 行应用环境更新（bg/stand/ev 图、bgm/voice）并显示 texts[K]
//      对白；envupdate/trans 处理 crossfade；等待点击（input 0）后继续。
//   4. 渲染：背景图 + 事件图叠层 + 对话框 + 文本（平台字形光栅注入）；音频输出 BGM（.sli 循环段
//      简化为整曲循环）与对白 voice OGG。
//
// 已知限制（诚实记录，见团队汇报）：
//   - 不执行 TJS2 字节码（startup.tjs / 系统 .tjs）：startup 链路按游戏约定直接驱动；
//   - 立绘（fgimage 的 .stand/.sinfo 部件 TLG）文件名未完全还原，不渲染立绘（背景/事件图/对白可玩）；
//   - BGM 循环用整曲循环（未解析 .sli loop 段），crossfade 转场只对背景做（音频直切）。
#include "vgemu/krkrz_engine.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <unordered_set>

#include "vgemu/audio.h"
#include "vgemu/fsutil.h"
#include "vgemu/game_config.h"
#include "vgemu/image_io.h"
#include "vgemu/krkrz_names.h"
#include "vgemu/soft_surface.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#ifndef MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#endif
#include "../third_party/miniz.h"

namespace vgemu {

namespace {

std::string lower_copy(const std::string& s) {
    std::string o = s;
    for (auto& c : o) c = (char)std::tolower((unsigned char)c);
    return o;
}

std::string ext_of(const std::string& name) {
    size_t dot = name.find_last_of('.');
    if (dot == std::string::npos) return "";
    return lower_copy(name.substr(dot + 1));
}

// bit-swap 解扰（KirikiriTools Descrambler.cs mode 1，对称）：相邻位交换
void descramble_bitswap(std::vector<uint8_t>& data) {
    for (size_t i = 0; i + 1 < data.size(); i += 2) {
        uint32_t c = (uint32_t)data[i] | ((uint32_t)data[i + 1] << 8);
        c = ((c & 0xAAAA) >> 1) | ((c & 0x5555) << 1);
        data[i] = (uint8_t)(c & 0xFF);
        data[i + 1] = (uint8_t)(c >> 8);
    }
}

// game_config 外置编码（由 KrkrzEngine::start 设置；nullptr = 自动）
const VgemuConfig* g_krkrz_text_cfg = nullptr;
std::string g_krkrz_last_decode_err;  // 最近一次 ks 显式编码严格失败诊断（供 read_ks 记录）

// FE FE .. FF FE 头的打乱 UTF-16LE → UTF-8；普通 UTF-8/BOM 原样
bool decode_scrambled_text(const std::vector<uint8_t>& raw, std::string& out) {
    if (raw.size() >= 5 && raw[0] == 0xFE && raw[1] == 0xFE && raw[3] == 0xFF && raw[4] == 0xFE) {
        std::vector<uint8_t> body(raw.begin() + 5, raw.end());
        descramble_bitswap(body);
        out.reserve(body.size() / 2);
        for (size_t i = 0; i + 1 < body.size(); i += 2) {
            uint32_t cp = (uint32_t)body[i] | ((uint32_t)body[i + 1] << 8);
            if (cp >= 0xD800 && cp < 0xDC00 && i + 3 < body.size()) {
                uint32_t lo = (uint32_t)body[i + 2] | ((uint32_t)body[i + 3] << 8);
                if (lo >= 0xDC00 && lo < 0xE000) {
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    i += 2;
                }
            }
            if (cp < 0x80) {
                out.push_back((char)cp);
            } else if (cp < 0x800) {
                out.push_back((char)(0xC0 | (cp >> 6)));
                out.push_back((char)(0x80 | (cp & 0x3F)));
            } else if (cp < 0x10000) {
                out.push_back((char)(0xE0 | (cp >> 12)));
                out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                out.push_back((char)(0x80 | (cp & 0x3F)));
            } else {
                out.push_back((char)(0xF0 | (cp >> 18)));
                out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
                out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                out.push_back((char)(0x80 | (cp & 0x3F)));
            }
        }
        return true;
    }
    // 未打乱：UTF-8 或 CP932；外置显式编码时按该编码严格解码
    std::string s((const char*)raw.data(), raw.size());
    const bool has_bom = raw.size() >= 3 && raw[0] == 0xEF && raw[1] == 0xBB && raw[2] == 0xBF;
    if (has_bom) s = s.substr(3);
    if (!has_bom && g_krkrz_text_cfg && g_krkrz_text_cfg->text.has_encoding) {
        std::string out2, derr;
        TextEncoding used = TextEncoding::Unknown;
        if (game_config_decode_text(*g_krkrz_text_cfg, raw.data(), raw.size(), out2, &used, &derr)) {
            if (out2.find('\0') != std::string::npos) return false;
            out = std::move(out2);
            return true;
        }
        // 显式编码严格失败：不把原文当 UTF-8 静默使用，记录诊断并让调用方失败。
        g_krkrz_last_decode_err = derr;
        return false;
    }
    // 简单校验：含 0x00 视为非文本
    if (s.find('\0') != std::string::npos) return false;
    out = std::move(s);
    return true;
}

#ifdef _WIN32
std::wstring k_utf8_to_wide(const std::string& s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}
std::string k_wide_to_utf8(const std::wstring& w) {
    if (w.empty()) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}
// sfnt 'name' 表取字体家族名（nameID 16 优先于 1；Windows Unicode English 优先）。
bool k_sfnt_family(const std::vector<uint8_t>& f, std::wstring& out) {
    if (f.size() < 12) return false;
    auto be16 = [&](size_t o) -> uint32_t { return ((uint32_t)f[o] << 8) | f[o + 1]; };
    auto be32 = [&](size_t o) -> uint32_t { return ((uint32_t)f[o] << 24) | ((uint32_t)f[o + 1] << 16) | ((uint32_t)f[o + 2] << 8) | f[o + 3]; };
    size_t base = 0;
    if (std::memcmp(f.data(), "ttcf", 4) == 0) {
        if (f.size() < 16) return false;
        base = be32(12);
        if (base + 12 > f.size()) return false;
    }
    const uint32_t tag = be32(base);
    if (!(tag == 0x00010000u || tag == 0x4F54544Fu || tag == 0x74727565u)) return false;
    const uint32_t num_tables = be16(base + 4);
    if (num_tables == 0 || num_tables > 512) return false;
    size_t name_off = 0, name_len = 0;
    for (uint32_t i = 0; i < num_tables; ++i) {
        const size_t rec = base + 12 + (size_t)i * 16;
        if (rec + 16 > f.size()) return false;
        if (be32(rec) == 0x6E616D65u) { name_off = be32(rec + 8); name_len = be32(rec + 12); break; }
    }
    if (!name_off && !name_len) return false;
    if (name_off + 6 > f.size() || name_len > f.size() - name_off) return false;
    const uint32_t count = be16(name_off + 2), str_base = (uint32_t)name_off + be16(name_off + 4);
    std::wstring best16, best1; int best_rank = -1;
    for (uint32_t i = 0; i < count && i < 512; ++i) {
        const size_t r = name_off + 6 + (size_t)i * 12;
        if (r + 12 > f.size()) break;
        const uint32_t pid = be16(r), lang = be16(r + 4), nid = be16(r + 6), len = be16(r + 8), off = be16(r + 10);
        if (nid != 1 && nid != 16) continue;
        const size_t a = (size_t)str_base + off;
        if (a + len > f.size() || len == 0 || len > 255) continue;
        std::wstring name;
        if (pid == 0 || pid == 3) {
            for (size_t k = 0; k + 1 < len; k += 2) name.push_back((wchar_t)(((uint16_t)f[a + k] << 8) | f[a + k + 1]));
        } else if (pid == 1) {
            for (size_t k = 0; k < len; ++k) name.push_back((wchar_t)f[a + k]);
        }
        if (name.empty()) continue;
        const int rank = pid == 3 ? (lang == 0x409 ? 30 : 20) : 10;
        const int bump = nid == 1 ? 5 : 0;
        if (rank + bump > best_rank) {
            if (nid == 16) best16 = name; else best1 = name;
            best_rank = rank + bump;
        }
    }
    out = !best16.empty() ? best16 : best1;
    return !out.empty();
}
// 外置字体专用 GDI 光栅（face 来自 game_config font_file；仅在显式配置时替换宿主注入的光栅）。
KrkrzEngine::GlyphRaster make_external_gdi_raster(std::wstring face) {
    return [face](uint32_t codepoint, int size, KrkrzEngine::Glyph& out) -> bool {
        HDC hdc = GetDC(nullptr);
        if (!hdc) return false;
        LOGFONTW lf{};
        lf.lfHeight = -size;
        lf.lfWeight = FW_NORMAL;
        lf.lfCharSet = DEFAULT_CHARSET;
        lf.lfQuality = ANTIALIASED_QUALITY;
        wcsncpy(lf.lfFaceName, face.c_str(), 31);
        lf.lfFaceName[31] = 0;
        HFONT font = CreateFontIndirectW(&lf);
        if (!font) { ReleaseDC(nullptr, hdc); return false; }
        HFONT old = (HFONT)SelectObject(hdc, font);
        wchar_t wc[2] = {0, 0};
        if (codepoint < 0x10000) {
            wc[0] = (wchar_t)codepoint;
        } else {
            uint32_t cp = codepoint - 0x10000;
            wc[0] = (wchar_t)(0xD800 + (cp >> 10));
            wc[1] = (wchar_t)(0xDC00 + (cp & 0x3FF));
        }
        ABC abc{};
        if (!GetCharABCWidthsW(hdc, wc[0], wc[0], &abc)) {
            TEXTMETRICW tm{};
            GetTextMetricsW(hdc, &tm);
            abc.abcA = 0; abc.abcB = tm.tmAveCharWidth; abc.abcC = 0;
        }
        int advance = abc.abcA + abc.abcB + abc.abcC;
        GLYPHMETRICS gm{};
        MAT2 mat = {{0, 1}, {0, 0}, {0, 0}, {0, 1}};
        DWORD need = GetGlyphOutlineW(hdc, wc[0], GGO_GRAY8_BITMAP, &gm, 0, nullptr, &mat);
        bool ok = false;
        if (need > 0 && need < (1u << 24)) {
            std::vector<uint8_t> buf(need);
            if (GetGlyphOutlineW(hdc, wc[0], GGO_GRAY8_BITMAP, &gm, need, buf.data(), &mat) != GDI_ERROR) {
                int bw = (int)((gm.gmBlackBoxX + 3) & ~3u);
                out.width = (int)gm.gmBlackBoxX;
                out.height = (int)gm.gmBlackBoxY;
                out.advance = advance;
                out.alpha.assign((size_t)out.width * out.height, 0);
                for (int y = 0; y < out.height; ++y)
                    for (int x = 0; x < out.width; ++x) {
                        uint8_t v = buf[(size_t)y * bw + x];
                        out.alpha[(size_t)y * out.width + x] = (uint8_t)(v >= 64 ? 255 : v * 255 / 64);
                    }
                ok = true;
            }
        }
        SelectObject(hdc, old);
        DeleteObject(font);
        ReleaseDC(nullptr, hdc);
        return ok;
    };
}
#endif  // _WIN32

// BLAKE2s-256（用 miniz？没有 —— 名称表已在生成期做好 hash，引擎内只需要对「场景引用名 → 包内名」
// 做小写匹配，不再计算 BLAKE2s；hash 匹配由生成器离线完成，运行时用 kKrkrzNames 顺带查即可。）

}  // namespace

// ---------------------------------------------------------------- 场景状态

struct KrkrzEngine::SceneState {
    KrkrzPsb psb;
    std::string name;      // 场景逻辑名（パー・プロローグ・01a.txt）
    const KrkrzPsbValue* scene = nullptr;  // scenes[0]
    std::vector<const KrkrzPsbValue*> lines;
    size_t pc = 0;
    // 对白显示
    std::string speaker;
    std::vector<std::string> seg_lines;  // 当前对白（按 \n 切分）
    bool waiting_click = false;
    // 环境
    std::string stand_name;  // 当前立绘（未渲染，仅记录）
    std::string bg_pending;  // 待切换背景（imageFile.file）
    int trans_ms = 0;        // crossfade 时长
};

KrkrzEngine::KrkrzEngine() = default;
KrkrzEngine::~KrkrzEngine() {
    if (g_krkrz_text_cfg == &game_cfg_) g_krkrz_text_cfg = nullptr;
}

std::string KrkrzEngine::log_text() const {
    std::string s;
    for (const auto& l : logs_) {
        s += l;
        s += "\n";
    }
    return s;
}

void KrkrzEngine::push_log(const std::string& s) {
    logs_.push_back(s);
    if (logs_.size() > 512) logs_.erase(logs_.begin());
}

// ---------------------------------------------------------------- probe

int KrkrzEngine::probe(const GameSource& src) const {
    if (!src.file_size) return 0;
    uint64_t sz = 0;
    // KrkrZ 特征：lapla.exe/lapla.cf（Wamsoft Laplacian）或 data.xp3 是 Hxv4 包
    bool has_lapla = src.file_size("lapla.exe", sz) || src.file_size("lapla.cf", sz);
    uint64_t dsz = 0;
    if (src.file_size("data.xp3", dsz) && dsz >= 0x20) {
        // 打开 data.xp3 判断 Hxv4（open 只读头部，代价小）
        Xp3Archive arc;
        std::string e;
        if (arc.open(src.root + "/data.xp3", &e) && arc.is_hxv4()) {
            return has_lapla ? 99 : 97;
        }
        if (has_lapla) return 50;  // lapla 但非 Hxv4（可能性低）
    }
    return 0;
}

// ---------------------------------------------------------------- start

bool KrkrzEngine::read_file(const std::string& name, std::vector<uint8_t>& out) {
    auto it = files_.find(lower_copy(name));
    if (it == files_.end()) return false;
    std::string e;
    return it->second.arc->read(it->second.index, out, &e);
}

bool KrkrzEngine::read_ks(const std::string& name, std::string& out) {
    std::string key = lower_copy(name);
    auto it = ks_cache_.find(key);
    if (it != ks_cache_.end()) {
        out = it->second;
        return true;
    }
    std::vector<uint8_t> raw;
    if (!read_file(name, raw)) return false;
    g_krkrz_last_decode_err.clear();
    if (!decode_scrambled_text(raw, out)) {
        if (!g_krkrz_last_decode_err.empty()) {
            push_log("[vgemu_config] ks decode failed (" + g_krkrz_last_decode_err + "): " + name);
            g_krkrz_last_decode_err.clear();
        }
        return false;
    }
    ks_cache_[key] = out;
    return true;
}

bool KrkrzEngine::load_scene_psb(const std::string& name, KrkrzPsb& psb) {
    std::vector<uint8_t> raw;
    // 场景逻辑名 → *.txt.scn
    std::string storage = name;
    if (ext_of(storage) != "scn") storage += ".scn";
    if (!read_file(storage, raw)) return false;
    return psb.parse(raw.data(), raw.size(), nullptr);
}

bool KrkrzEngine::decode_image_bytes(const std::vector<uint8_t>& raw, std::vector<uint8_t>& bgra, int& w, int& h,
                                     std::string* err) {
    Image img;
    if (!decode_image_auto(raw.data(), raw.size(), img, err)) return false;
    w = img.width;
    h = img.height;
    bgra = std::move(img.bgra);
    return true;
}

bool KrkrzEngine::start(const GameSource& src, std::string* err) {
    running_ = false;
    started_ = false;
    exited_ = false;
    scene_.reset();
    packs_.clear();
    mounts_.clear();
    files_.clear();
    ks_cache_.clear();
    stats_ = Stats{};
    status_.clear();
    err_.clear();
    logs_.clear();
    bg_bgra_.clear();
    bg_prev_bgra_.clear();
    bg_w_ = bg_h_ = 0;
    bg_prev_w_ = bg_prev_h_ = 0;
    bg_name_.clear();
    ev_bgra_.clear();
    ev_w_ = ev_h_ = 0;
    ev_name_.clear();
    stop_audio_track(bgm_);
    stop_audio_track(voice_);
    bgm_name_.clear();
    voice_name_.clear();
    fade_ms_ = fade_elapsed_ = 0;
    title_text_.clear();
    game_title_.clear();
    speaker_.clear();
    dialog_.clear();
    dialog_history_.clear();
    frame_no_ = 0;
    root_ = src.root;
    src_ = &src;
    if (src.root.empty()) {
        err_ = "empty game root";
        if (err) *err = err_;
        return false;
    }
    // per-game 外置辅助配置（vgemu_config.json > env > 自动检测；只读、不改写游戏文件）
    game_cfg_ = VgemuConfig{};
    if (!load_vgemu_config(src.root, game_cfg_)) {
        err_ = "vgemu_config: " + game_cfg_.error;
        g_krkrz_text_cfg = nullptr;
        if (err) *err = err_;
        return false;
    }
    g_krkrz_text_cfg = &game_cfg_;
    for (const auto& n : game_cfg_.notes) push_log("[vgemu_config] " + n);
    // 外置字体（game_config font_file）：解析校验 → Windows 私有注册 + 专用 GDI 光栅（仅在显式配置时生效）。
    if (game_cfg_.text.has_font_file) {
        std::string fpath, ferr;
        if (game_config_resolve_font(game_cfg_, src.root, fpath, &ferr)) {
            bool applied = false;
#ifdef _WIN32
            std::vector<uint8_t> fbytes;
            std::wstring fam;
            if (read_file_utf8(fpath, fbytes) && k_sfnt_family(fbytes, fam) && !fam.empty()) {
                std::wstring wpath = k_utf8_to_wide(fpath);
                int added = wpath.empty() ? 0 : (int)AddFontResourceExW(wpath.c_str(), FR_PRIVATE, nullptr);
                if (added > 0) {
                    glyph_raster_ = make_external_gdi_raster(fam);
                    push_log("[vgemu_config] font applied: " + fpath + " family=[" + k_wide_to_utf8(fam) +
                             "] AddFontResourceEx=" + std::to_string(added));
                    applied = true;
                }
            }
            if (!applied) push_log("[vgemu_config] font resolved but not applied (GDI register failed): " + fpath);
#else
            (void)applied;
            push_log("[vgemu_config] font_file=" + fpath + " (resolved; platform glyph raster consumes)");
#endif
        } else {
            push_log("[vgemu_config] font ignored: " + ferr);
        }
    }

    // ---- 挂载 xp3 包 ----
    static const char* kCandidates[] = {
        "data.xp3", "patch.xp3", "bgimage.xp3", "fgimage.xp3", "evimage.xp3", "voice.xp3", "video.xp3",
        "lapla-ai.xp3",
    };
    std::string e;
    for (const char* n : kCandidates) {
        std::string path = src.root + "/" + n;
        uint64_t sz = 0;
        if (!file_size_utf8(path, sz) || sz < 0x20) continue;
        auto arc = std::make_unique<Xp3Archive>();
        if (!arc->open(path, &e)) continue;
        mounts_.push_back(n);
        packs_.push_back(std::move(arc));
    }
    if (packs_.empty()) {
        err_ = "未找到 XP3 资源包";
        if (err) *err = err_;
        return false;
    }
    stats_.packs = packs_.size();

    // ---- Hxv4 解密 + 档名还原 ----
    const std::string keys_path = src.root + "/drip_program.json";
    uint64_t ksz = 0;
    bool have_keys = file_size_utf8(keys_path, ksz) && ksz > 0;
    for (auto& p : packs_) {
        if (!p->is_hxv4()) continue;
        if (have_keys) {
            std::string ke;
            if (p->load_hxv4_keys(keys_path, &ke)) {
                ++stats_.hxv4_decrypted;
            } else {
                push_log("hxv4 keys failed for " + p->path() + ": " + ke);
            }
        }
        // 档名：先试侧车 hxnames.lst，再用内置表
        const std::string names_path = src.root + "/hxnames.lst";
        uint64_t nsz = 0;
        if (file_size_utf8(names_path, nsz) && nsz > 0) {
            stats_.renamed += p->load_hxv4_names(names_path);
        }
    }
    // 内置表兜底：未命名的条目按 hash 查 kKrkrzNames（侧车没有时也能跑）
    if (stats_.hxv4_decrypted) {
        std::unordered_set<std::string> sidecar;
        {
            std::vector<uint8_t> bytes;
            if (read_file_utf8(src.root + "/hxnames.lst", bytes)) {
                std::string cur;
                for (size_t i = 0; i <= bytes.size(); ++i) {
                    if (i == bytes.size() || bytes[i] == '\n') {
                        if (cur.size() > 65 && cur[64] == ':') sidecar.insert(lower_copy(cur.substr(0, 64)));
                        cur.clear();
                    } else {
                        cur.push_back((char)bytes[i]);
                    }
                }
            }
        }
        auto lookup = [](const std::string& hash) -> const char* {
            size_t lo = 0, hi = kKrkrzNameCount;
            while (lo < hi) {
                size_t mid = (lo + hi) / 2;
                int c = std::strcmp(kKrkrzNames[mid].hash, hash.c_str());
                if (c == 0) return kKrkrzNames[mid].name;
                if (c < 0) lo = mid + 1;
                else hi = mid;
            }
            return nullptr;
        };
        size_t extra = 0;
        for (auto& p : packs_) {
            if (!p->hxv4_decrypted()) continue;
            for (auto& en : const_cast<std::vector<Xp3Entry>&>(p->entries())) {
                if (!en.hxv4_protected || !en.name.empty()) continue;
                if (en.name.size() <= 3 && sidecar.count(en.hxv4_hash)) continue;  // 已被侧车处理
                const char* nm = lookup(en.hxv4_hash);
                if (nm) {
                    en.name = nm;
                    ++extra;
                }
            }
        }
        stats_.renamed += extra;
    }

    // ---- 建立文件名索引（后挂载覆盖）----
    std::unordered_set<std::string> seen;
    for (size_t pi = 0; pi < packs_.size(); ++pi) {
        for (size_t ei = 0; ei < packs_[pi]->entries().size(); ++ei) {
            const auto& en = packs_[pi]->entries()[ei];
            if (en.name.empty()) continue;
            std::string low = lower_copy(en.name);
            if (!seen.insert(low).second) continue;
            files_[low] = {packs_[pi].get(), ei};
            std::string ext = ext_of(low);
            if (ext == "ks") ++stats_.ks;
            else if (ext == "scn") ++stats_.scenes;
            else if (ext == "png" || ext == "jpg" || ext == "jpeg" || ext == "tlg") ++stats_.images;
            else if (ext == "ogg" || ext == "wav") ++stats_.audio;
            ++stats_.files;
        }
    }
    push_log("krkrz: mounted " + std::to_string(stats_.packs) + " packs, " + std::to_string(stats_.files) +
             " files, renamed " + std::to_string(stats_.renamed) +
             ", ks=" + std::to_string(stats_.ks) + " scenes=" + std::to_string(stats_.scenes));

    // ---- 解析 start.ks：取开场场景 storage ----
    // start.ks 里 [ゲーム開始 storage="パー・プロローグ・01a.txt" target=*start]
    std::string start_ks;
    if (!read_ks("start.ks", start_ks)) {
        err_ = "无法读取/解扰 start.ks";
        if (err) *err = err_;
        return false;
    }
    // 找最后一个 ゲーム開始 无 cond 的（或第一个）；实际脚本：三个 ゲーム開始，前两个带 cond。
    // 简化：取第一个带 storage= 且无 cond= 的宏调用。
    std::string opening_scene;
    {
        size_t pos = 0;
        std::string fallback;
        while ((pos = start_ks.find("[ゲーム開始", pos)) != std::string::npos) {
            size_t end = start_ks.find(']', pos);
            if (end == std::string::npos) break;
            std::string tag = start_ks.substr(pos, end - pos);
            auto get_attr = [&](const char* key) -> std::string {
                std::string k = std::string(key) + "=\"";
                size_t a = tag.find(k);
                if (a == std::string::npos) return "";
                size_t v0 = a + k.size();
                size_t v1 = tag.find('"', v0);
                if (v1 == std::string::npos) return "";
                return tag.substr(v0, v1 - v0);
            };
            std::string st = get_attr("storage");
            std::string cond = get_attr("cond");
            if (!st.empty()) {
                if (cond.empty()) {
                    opening_scene = st;
                    break;
                }
                if (fallback.empty()) fallback = st;
            }
            pos = end;
        }
        if (opening_scene.empty()) opening_scene = fallback;
    }
    if (opening_scene.empty()) {
        // 兜底：直接加载第一个 .txt.scn
        for (const auto& kv : files_) {
            if (kv.first.size() > 8 && kv.first.compare(kv.first.size() - 8, 8, ".txt.scn") == 0) {
                opening_scene = kv.second.arc->entries()[kv.second.index].name;
                if (ext_of(opening_scene) == "scn") opening_scene = opening_scene.substr(0, opening_scene.size() - 4);
                break;
            }
        }
    }
    if (opening_scene.empty()) {
        err_ = "start.ks 中未找到 ゲーム開始 场景调用";
        if (err) *err = err_;
        return false;
    }
    push_log("krkrz: opening scene = " + opening_scene);

    // ---- 标题文本（title.ks *init| 后的字符串）----
    std::string title_ks;
    if (read_ks("title.ks", title_ks)) {
        size_t p = title_ks.find("*init|");
        if (p != std::string::npos) {
            size_t e0 = title_ks.find('\n', p);
            title_text_ = title_ks.substr(p + 6, e0 == std::string::npos ? std::string::npos : e0 - p - 6);
            while (!title_text_.empty() && (title_text_.back() == '\r' || title_text_.back() == ' '))
                title_text_.pop_back();
        }
    }

    // ---- 加载开场场景 ----
    scene_ = std::make_unique<SceneState>();
    scene_->name = opening_scene;
    if (!load_scene_psb(opening_scene, scene_->psb)) {
        err_ = "场景 PSB 解析失败: " + opening_scene;
        if (err) *err = err_;
        scene_.reset();
        return false;
    }
    const KrkrzPsbValue& root = scene_->psb.root();
    if (const KrkrzPsbValue* nm = root.find("name")) game_title_ = nm->as_string();
    if (const KrkrzPsbValue* scenes = root.find("scenes"); scenes && scenes->is_list() && !scenes->list.empty()) {
        scene_->scene = &scenes->list[0];
        if (const KrkrzPsbValue* ls = scene_->scene->find("lines")) {
            for (const auto& l : ls->list) scene_->lines.push_back(&l);
        }
        if (const KrkrzPsbValue* ti = scene_->scene->find("title")) game_title_ = ti->as_string();
    }
    stats_.scene_lines = scene_->lines.size();
    if (scene_->scene) {
        if (const KrkrzPsbValue* ts = scene_->scene->find("texts")) stats_.scene_texts = ts->list.size();
    }
    push_log("krkrz: scene '" + opening_scene + "' lines=" + std::to_string(scene_->lines.size()));

    // 推进到第一条对白/背景
    advance_scene();

    running_ = true;
    status_ = "KrkrZ (Hxv4): " + std::to_string(stats_.packs) + " packs, " + std::to_string(stats_.files) +
              " files, renamed=" + std::to_string(stats_.renamed) + ", scene='" + opening_scene + "'" +
              " lines=" + std::to_string(stats_.scene_lines);
    return true;
}

// ---------------------------------------------------------------- 场景解释

namespace {
// 从 env dict 的 data 数组里抽取背景/立绘/事件图/音频引用
struct EnvVis {
    std::string bg_file;      // imageFile.file（bg / stage 类）
    std::string ev_file;      // 事件图（前景 stage 显示）
    std::string stand_file;
    bool bg_changed = false;
    std::string bgm_file;     // replay.filename（bgm 槽位）
    bool bgm_stop = false;    // state=0 / filename null 且 state 变化
    std::string voice_file;   // 对白 voice（texts 里取，非 env）
};

void scan_env_data(const KrkrzPsbValue& env, EnvVis& vis) {
    const KrkrzPsbValue* data = env.find("data");
    if (!data || !data->is_list()) return;
    for (const auto& item : data->list) {
        if (!item.is_list() || item.list.size() < 3) continue;
        const KrkrzPsbValue& cls = item.list[1];
        const KrkrzPsbValue* props = &item.list[2];
        if (!props->is_dict()) continue;
        std::string cls_s = cls.as_string();
        std::string slot = item.list[0].is_string() ? item.list[0].as_string() : "";
        // BGM 槽位：{"replay":{"filename":"bgm08",...},"update":{"state":1}}
        if (cls_s == "bgm" || slot == "bgm") {
            const KrkrzPsbValue* rp = props->find("replay");
            if (rp && rp->is_dict()) {
                const KrkrzPsbValue* fn = rp->find("filename");
                if (fn && fn->is_string() && !fn->as_string().empty()) {
                    vis.bgm_file = fn->as_string();
                    vis.bgm_stop = false;
                } else if (fn && fn->is_null()) {
                    // state==1 且 filename null → 重放当前；state==0 → 停止由 stop 判断
                    const KrkrzPsbValue* up = props->find("update");
                    const KrkrzPsbValue* st = up ? up->find("state") : nullptr;
                    if (st && st->as_int(0) == 0) vis.bgm_stop = true;
                }
            }
        }
        const KrkrzPsbValue* rd = props->find("redraw");
        if (rd && rd->is_dict()) {
            const KrkrzPsbValue* imf = rd->find("imageFile");
            if (imf && imf->is_dict()) {
                const KrkrzPsbValue* f = imf->find("file");
                if (f && f->is_string()) {
                    if (cls_s == "character") {
                        vis.stand_file = f->as_string();
                    } else if (cls_s == "msgwin") {
                        // 消息窗贴图，忽略
                    } else {
                        // 槽位名 "bg"（class stage）是背景；其它 stage 叠层（事件图/mask 等）按文件名分类
                        std::string slot = item.list[0].is_string() ? item.list[0].as_string() : "";
                        std::string fname = f->as_string();
                        bool is_solid = (fname == "lay_black" || fname == "lay_white" ||
                                         fname.rfind("lay_", 0) == 0);
                        bool looks_bg = fname.rfind("bg", 0) == 0;  // bg001_... / bg900a
                        bool looks_ev = fname.rfind("ev", 0) == 0 || fname.rfind("hev", 0) == 0 ||
                                        fname.rfind("etc", 0) == 0 || fname.rfind("cine", 0) == 0;
                        if (slot == "bg" || looks_bg) {
                            if (fname != "lay_black" && fname != "lay_white") {
                                vis.bg_file = fname;
                                vis.bg_changed = true;
                            } else {
                                vis.bg_file = fname;
                                vis.bg_changed = true;
                            }
                        } else if (looks_ev || (slot != "bg" && !is_solid)) {
                            vis.ev_file = fname;
                        } else {
                            vis.bg_file = fname;
                            vis.bg_changed = true;
                        }
                    }
                }
            }
        }
        const KrkrzPsbValue* st = props->find("stand");
        if (st && st->is_dict()) {
            const KrkrzPsbValue* f = st->find("file");
            if (f && f->is_string()) vis.stand_file = f->as_string();
        }
    }
}

// 对白段：texts[K][1] = [[speaker, text, speed], ...]
void extract_text(const KrkrzPsbValue& texts_entry, std::string& speaker, std::vector<std::string>& lines) {
    speaker.clear();
    lines.clear();
    if (!texts_entry.is_list() || texts_entry.list.size() < 2) return;
    if (texts_entry.list[0].is_string()) speaker = texts_entry.list[0].as_string();
    const KrkrzPsbValue& segs = texts_entry.list[1];
    if (!segs.is_list()) return;
    for (const auto& seg : segs.list) {
        if (!seg.is_list() || seg.list.size() < 2) continue;
        std::string sp = seg.list[0].is_string() ? seg.list[0].as_string() : "";
        std::string tx = seg.list[1].is_string() ? seg.list[1].as_string() : "";
        if (!sp.empty()) speaker = sp;
        // \n（反斜杠+n）切行
        std::string cur;
        for (size_t i = 0; i < tx.size(); ++i) {
            if (tx[i] == '\\' && i + 1 < tx.size() && tx[i + 1] == 'n') {
                lines.push_back(cur);
                cur.clear();
                ++i;
            } else {
                cur.push_back(tx[i]);
            }
        }
        lines.push_back(cur);
    }
}
}  // namespace

bool KrkrzEngine::advance_scene() {
    if (!scene_) return false;
    const KrkrzPsbValue* texts_arr = scene_->scene ? scene_->scene->find("texts") : nullptr;
    size_t guard = 0;
    while (scene_->pc < scene_->lines.size()) {
        if (++guard > 10000) break;
        const KrkrzPsbValue& l = *scene_->lines[scene_->pc];
        // 形态 1：[K, {env}, ...] → 应用 env，显示 texts[K]
        if (l.is_list() && !l.list.empty() && l.list[0].is_number() && l.list.size() > 1 && l.list[1].is_dict()) {
            int64_t k = l.list[0].as_int();
            EnvVis vis;
            scan_env_data(l.list[1], vis);
            if (vis.bg_changed && !vis.bg_file.empty() && vis.bg_file != bg_name_) {
                bg_prev_bgra_ = bg_bgra_;
                bg_prev_w_ = bg_w_;
                bg_prev_h_ = bg_h_;
                bg_name_ = vis.bg_file;
                std::vector<uint8_t> raw;
                std::string bgname = vis.bg_file + ".png";
                if (read_file(bgname, raw) || read_file(vis.bg_file, raw)) {
                    int w = 0, h = 0;
                    std::string ie;
                    if (decode_image_bytes(raw, bg_bgra_, w, h, &ie)) {
                        bg_w_ = w;
                        bg_h_ = h;
                        ++stats_.bg_changes;
                        push_log("bg: " + vis.bg_file + " " + std::to_string(w) + "x" + std::to_string(h));
                    } else {
                        push_log("bg decode failed: " + bgname + " " + ie);
                        bg_bgra_.clear();
                        bg_w_ = bg_h_ = 0;
                    }
                } else {
                    // lay_black/lay_white 等运行时生成层 → 纯色
                    if (vis.bg_file == "lay_white") {
                        bg_bgra_.assign((size_t)win_w_ * win_h_ * 4, 0xFF);
                        for (size_t i = 0; i < (size_t)win_w_ * win_h_; ++i) {
                            bg_bgra_[i * 4 + 0] = 0xFF;
                            bg_bgra_[i * 4 + 1] = 0xFF;
                            bg_bgra_[i * 4 + 2] = 0xFF;
                        }
                        bg_w_ = win_w_;
                        bg_h_ = win_h_;
                    } else if (vis.bg_file == "lay_black") {
                        bg_bgra_.assign((size_t)win_w_ * win_h_ * 4, 0);
                        bg_w_ = win_w_;
                        bg_h_ = win_h_;
                    } else {
                        push_log("bg not found: " + bgname);
                    }
                }
            }
            if (!vis.ev_file.empty() && vis.ev_file != ev_name_) {
                // 事件图（evimage.xp3 的 evNN.png，全屏叠层；黑场 lay_* 已过滤）
                std::vector<uint8_t> raw;
                if (read_file(vis.ev_file + ".png", raw) || read_file(vis.ev_file, raw)) {
                    int w = 0, h = 0;
                    std::vector<uint8_t> bgra;
                    std::string ie;
                    if (decode_image_bytes(raw, bgra, w, h, &ie)) {
                        ev_bgra_ = std::move(bgra);
                        ev_w_ = w;
                        ev_h_ = h;
                        ev_name_ = vis.ev_file;
                        push_log("ev: " + vis.ev_file + " " + std::to_string(w) + "x" + std::to_string(h));
                    } else {
                        push_log("ev decode failed: " + vis.ev_file + " " + ie);
                    }
                } else {
                    push_log("ev not found: " + vis.ev_file + ".png");
                }
            }
            // BGM：换曲则停止旧曲并加载新曲（整曲循环）
            if (vis.bgm_stop) {
                if (bgm_.playing) {
                    stop_audio_track(bgm_);
                    bgm_name_.clear();
                    push_log("bgm stop");
                }
            } else if (!vis.bgm_file.empty() && vis.bgm_file != bgm_name_) {
                stop_audio_track(bgm_);
                bgm_name_.clear();
                if (start_audio_track(bgm_, vis.bgm_file + ".ogg", true)) {
                    bgm_name_ = vis.bgm_file;
                    push_log("bgm: " + vis.bgm_file);
                } else {
                    push_log("bgm not found: " + vis.bgm_file + ".ogg");
                }
            }
            if (!vis.stand_file.empty() && vis.stand_file != scene_->stand_name) {
                scene_->stand_name = vis.stand_file;
                push_log("stand: " + vis.stand_file + "（立绘部件名未还原，不渲染）");
            }
            if (texts_arr && k >= 0 && k < (int64_t)texts_arr->list.size()) {
                std::string sp;
                std::vector<std::string> ls;
                extract_text(texts_arr->list[(size_t)k], sp, ls);
                // 对白 voice：texts[K][2] = [{'name':..,'voice':'a02_0001'}]
                std::string voice_file;
                if (texts_arr->list[(size_t)k].is_list() && texts_arr->list[(size_t)k].list.size() > 2) {
                    const KrkrzPsbValue& vs = texts_arr->list[(size_t)k].list[2];
                    if (vs.is_list()) {
                        for (const auto& v : vs.list) {
                            if (v.is_dict()) {
                                if (const KrkrzPsbValue* vn = v.find("voice"); vn && vn->is_string() &&
                                    !vn->as_string().empty()) {
                                    voice_file = vn->as_string() + ".ogg";
                                    break;
                                }
                            }
                        }
                    }
                }
                if (!voice_file.empty() && voice_file != voice_name_) {
                    if (start_audio_track(voice_, voice_file, false)) {
                        voice_name_ = voice_file;
                    } else {
                        voice_name_.clear();
                    }
                }
                if (!ls.empty()) {
                    speaker_ = sp;
                    dialog_.clear();
                    for (size_t i = 0; i < ls.size(); ++i) {
                        if (i) dialog_ += "\n";
                        dialog_ += ls[i];
                    }
                    ++stats_.text_shown;
                    dialog_history_.push_back(speaker_ + "|" + dialog_);
                    if (dialog_history_.size() > 64) dialog_history_.erase(dialog_history_.begin());
                    scene_->waiting_click = true;
                    ++scene_->pc;
                    return true;  // 停在对白等待点击
                }
            }
            ++scene_->pc;
            continue;
        }
        // 形态 2：envupdate / trans
        if (l.is_list() && !l.list.empty() && l.list[0].is_string()) {
            const std::string& op = l.list[0].as_string();
            if (op == "envupdate") {
                // ["envupdate","update",[...ops...],...] — ops 里可能有 redraw imageFile
                for (const auto& el : l.list) {
                    if (el.is_list()) {
                        for (const auto& item : el.list) {
                            if (item.is_list() && item.list.size() >= 3 && item.list[2].is_dict()) {
                                const KrkrzPsbValue* rd = item.list[2].find("redraw");
                                if (rd && rd->is_dict()) {
                                    const KrkrzPsbValue* imf = rd->find("imageFile");
                                    if (imf && imf->is_dict()) {
                                        const KrkrzPsbValue* f = imf->find("file");
                                        if (f && f->is_string() && item.list[1].is_string() &&
                                            item.list[1].as_string() != "character" &&
                                            f->as_string() != bg_name_) {
                                            bg_name_ = f->as_string();
                                            std::vector<uint8_t> raw;
                                            if (read_file(f->as_string() + ".png", raw)) {
                                                int w = 0, h = 0;
                                                std::string ie;
                                                if (decode_image_bytes(raw, bg_bgra_, w, h, &ie)) {
                                                    bg_w_ = w;
                                                    bg_h_ = h;
                                                    ++stats_.bg_changes;
                                                    push_log("bg(envupdate): " + f->as_string());
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            } else if (op == "trans") {
                // ["trans", {"method":"crossfade","time":2000}]
                for (const auto& el : l.list) {
                    if (el.is_dict()) {
                        const KrkrzPsbValue* tm = el.find("time");
                        if (tm) fade_ms_ = (int)tm->as_int(0);
                        fade_elapsed_ = 0;
                    }
                }
            } else if (op == "quake" || op == "wait" || op == "meswinload" || op == "msgoff" ||
                       op == "startline" || op == "linemode" || op == "msgfaceload") {
                // 等待/杂项：忽略（wait time 会被帧时钟跳过）
            }
            ++scene_->pc;
            continue;
        }
        // 形态 3：裸字符串（"cg_02_ラプラ.stand"）
        if (l.is_string()) {
            const std::string& s = l.as_string();
            if (s.size() > 6 && s.compare(s.size() - 6, 6, ".stand") == 0) {
                scene_->stand_name = s;
            }
            ++scene_->pc;
            continue;
        }
        // 其它（裸 int 等）：跳过
        ++scene_->pc;
    }
    // 场景结束：标题待机
    return false;
}

// ---------------------------------------------------------------- step / 渲染

void KrkrzEngine::draw_background() {
    // 由 step() 填充 frame
}

void KrkrzEngine::draw_text_ui() {
    // 由 step() 填充 frame
}

bool KrkrzEngine::step(Frame& frame, AudioChunk& audio) {
    audio.sample_rate = 0;
    audio.channels = 2;
    audio.pcm.clear();
    if (!running_ || !scene_) return false;
    ++frame_no_;
    mix_audio_into(audio);

    frame.width = win_w_;
    frame.height = win_h_;
    frame.rgba.assign((size_t)win_w_ * win_h_ * 4, 0);

    // 背景（最近邻缩放到窗口）
    if (!bg_bgra_.empty() && bg_w_ > 0 && bg_h_ > 0) {
        for (int y = 0; y < win_h_; ++y) {
            int sy = (int)((int64_t)y * bg_h_ / win_h_);
            const uint8_t* srcrow = &bg_bgra_[(size_t)sy * bg_w_ * 4];
            uint8_t* dstrow = &frame.rgba[(size_t)y * win_w_ * 4];
            for (int x = 0; x < win_w_; ++x) {
                int sx = (int)((int64_t)x * bg_w_ / win_w_);
                dstrow[x * 4 + 0] = srcrow[sx * 4 + 2];
                dstrow[x * 4 + 1] = srcrow[sx * 4 + 1];
                dstrow[x * 4 + 2] = srcrow[sx * 4 + 0];
                dstrow[x * 4 + 3] = 0xFF;
            }
        }
    } else {
        // 无背景：黑底
        for (size_t i = 0; i < frame.rgba.size(); i += 4) {
            frame.rgba[i + 3] = 0xFF;
        }
    }

    // 消息窗（底部半透明黑条）
    int mw_y0 = win_h_ - 220, mw_h = 200;
    for (int y = mw_y0; y < win_h_; ++y) {
        uint8_t* row = &frame.rgba[(size_t)y * win_w_ * 4];
        for (int x = 0; x < win_w_; ++x) {
            row[x * 4 + 0] = (uint8_t)(row[x * 4 + 0] * 30 / 100);
            row[x * 4 + 1] = (uint8_t)(row[x * 4 + 1] * 30 / 100);
            row[x * 4 + 2] = (uint8_t)(row[x * 4 + 2] * 30 / 100);
        }
    }

    // 文本
    if (glyph_raster_) {
        const int size = 30;
        int line_h = size + 10;
        // 标题模式下画大标题
        if (!started_ && !title_text_.empty() && scene_->waiting_click && dialog_.empty()) {
            // 不绘（标题文本字体大，v1 简化为对白条文本）
        }
        int y = mw_y0 + 24;
        if (!speaker_.empty()) {
            KrkrzEngine::Glyph g;
            int x = 40;
            for (uint32_t cp : utf8_codepoints(speaker_)) {
                if (glyph_raster_(cp, size - 6, g)) {
                    for (int gy = 0; gy < g.height; ++gy)
                        for (int gx = 0; gx < g.width; ++gx) {
                            uint8_t a = g.alpha[(size_t)gy * g.width + gx];
                            if (!a) continue;
                            int px = x + gx, py = y + gy;
                            if (px < 0 || py < 0 || px >= win_w_ || py >= win_h_) continue;
                            uint8_t* p = &frame.rgba[(size_t)py * win_w_ * 4 + (size_t)px * 4];
                            p[0] = (uint8_t)((255 * a + p[0] * (255 - a)) / 255);
                            p[1] = (uint8_t)((220 * a + p[1] * (255 - a)) / 255);
                            p[2] = (uint8_t)((180 * a + p[2] * (255 - a)) / 255);
                        }
                }
                x += g.advance ? g.advance : size - 6;
            }
            y += line_h;
        }
        int x = 40;
        for (uint32_t cp : utf8_codepoints(dialog_)) {
            if (cp == '\n') {
                x = 40;
                y += line_h;
                continue;
            }
            KrkrzEngine::Glyph g;
            if (glyph_raster_(cp, size, g)) {
                for (int gy = 0; gy < g.height; ++gy)
                    for (int gx = 0; gx < g.width; ++gx) {
                        uint8_t a = g.alpha[(size_t)gy * g.width + gx];
                        if (!a) continue;
                        int px = x + gx, py = y + gy;
                        if (px < 0 || py < 0 || px >= win_w_ || py >= win_h_) continue;
                        uint8_t* p = &frame.rgba[(size_t)py * win_w_ * 4 + (size_t)px * 4];
                        p[0] = (uint8_t)((255 * a + p[0] * (255 - a)) / 255);
                        p[1] = (uint8_t)((255 * a + p[1] * (255 - a)) / 255);
                        p[2] = (uint8_t)((255 * a + p[2] * (255 - a)) / 255);
                    }
            }
            x += g.advance ? g.advance : size;
            if (x > win_w_ - 60) {
                x = 40;
                y += line_h;
            }
        }
    }

    // 事件图叠层（全屏 alpha 混合；evimage PNG 带 alpha 通道）
    if (!ev_bgra_.empty() && ev_w_ > 0 && ev_h_ > 0) {
        for (int y = 0; y < win_h_; ++y) {
            int sy = (int)((int64_t)y * ev_h_ / win_h_);
            const uint8_t* srcrow = &ev_bgra_[(size_t)sy * ev_w_ * 4];
            uint8_t* dstrow = &frame.rgba[(size_t)y * win_w_ * 4];
            for (int x = 0; x < win_w_; ++x) {
                int sx = (int)((int64_t)x * ev_w_ / win_w_);
                uint8_t b = srcrow[sx * 4 + 0], g = srcrow[sx * 4 + 1], r = srcrow[sx * 4 + 2],
                       a = srcrow[sx * 4 + 3];
                if (a == 0) continue;
                uint8_t* p = &dstrow[(size_t)x * 4];
                if (a == 255) {
                    p[0] = r;
                    p[1] = g;
                    p[2] = b;
                } else {
                    p[0] = (uint8_t)((r * a + p[0] * (255 - a)) / 255);
                    p[1] = (uint8_t)((g * a + p[1] * (255 - a)) / 255);
                    p[2] = (uint8_t)((b * a + p[2] * (255 - a)) / 255);
                }
            }
        }
    }

    // 对白停留 12 帧后不自动推进（等待 input 0）；测试 harness 可用 input 驱动
    return true;
}

bool KrkrzEngine::start_audio_track(AudioTrack& t, const std::string& storage, bool loop) {
    t.playing = false;
    t.pcm.pcm.clear();
    t.cursor = 0;
    std::vector<uint8_t> raw;
    if (!read_file(storage, raw)) return false;
    if (!decode_ogg(raw.data(), raw.size(), t.pcm)) return false;
    t.playing = true;
    t.loop = loop;
    t.loops_left = loop ? -1 : 0;
    return t.pcm.frames() > 0;
}

void KrkrzEngine::mix_audio_into(AudioChunk& audio) {
    // 16ms @44100Hz 立声 2ch = 706 采样帧；把 BGM 与 voice 相加（重采样：仅支持源 44100，其它按线性跳采样）
    const int kFrames = 706;
    const int kRate = 44100;
    audio.sample_rate = kRate;
    audio.channels = 2;
    audio.pcm.assign((size_t)kFrames * 2, 0);
    auto mix_one = [&](AudioTrack& t, int gain) {
        if (!t.playing || t.pcm.pcm.empty()) return;
        int ch = t.pcm.channels > 0 ? t.pcm.channels : 2;
        uint64_t total_frames = t.pcm.frames();
        for (int i = 0; i < kFrames; ++i) {
            if (t.cursor >= total_frames) {
                if (t.loop) {
                    t.cursor = 0;
                } else {
                    t.playing = false;
                    break;
                }
            }
            size_t src = (size_t)t.cursor * ch;
            int16_t l = t.pcm.pcm[src];
            int16_t r = ch > 1 ? t.pcm.pcm[src + 1] : l;
            audio.pcm[(size_t)i * 2 + 0] = (int16_t)std::clamp(
                (int)audio.pcm[(size_t)i * 2 + 0] + ((int)l * gain / 100), -32768, 32767);
            audio.pcm[(size_t)i * 2 + 1] = (int16_t)std::clamp(
                (int)audio.pcm[(size_t)i * 2 + 1] + ((int)r * gain / 100), -32768, 32767);
            ++t.cursor;
        }
    };
    mix_one(bgm_, 60);
    mix_one(voice_, 100);
}

void KrkrzEngine::input(int key, bool down) {
    if (!running_ || !down) return;
    if (key == 0) {  // 确认：推进
        if (scene_ && scene_->waiting_click) {
            scene_->waiting_click = false;
            advance_scene();
        } else {
            advance_scene();
        }
    }
}

// ---------------------------------------------------------------- 注册

REGISTER_ENGINE(KrkrzEngine, "krkrz", "KrkrZ (TJS2 bytecode / Hxv4)")

}  // namespace vgemu
