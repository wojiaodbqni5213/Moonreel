// VGEmu core — Windows GDI 版 KiriKiri 字形光栅器
// 语义与 krkr2 FreeTypeFontRasterizer 对齐：负 height 视为 em 高度；origin 相对行顶（基线在 y+ascent）。
#include "vgemu/krkr_gdi_glyph.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include "vgemu/fsutil.h"

namespace vgemu {

#ifdef _WIN32

namespace {

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return L"";
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

std::string lower_ascii(std::string s) {
    for (auto& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

// 常见日文/中文字体名映射到 Windows 字体名；未知字体原样交给 GDI（找不到时 GDI 会替换）
std::wstring map_face(const std::string& face) {
    std::string f = face;
    if (!f.empty() && f[0] == '@') f.erase(0, 1);
    std::string low = lower_ascii(f);
    if (low == "黑体" || low == "simhei" || low == "heiti" || low == "simhei regular") return L"SimHei";
    if (low == "宋体" || low == "simsun" || low == "songti" || low == "nsimsun") return L"SimSun";
    if (low == "メイリオ" || low == "meiryo" || low == "meiryo ui") return L"Meiryo";
    if (low == "ms gothic" || low == "ｍｓ ゴシック" || low == "msgothic") return L"MS Gothic";
    if (low == "ms mincho" || low == "ｍｓ 明朝" || low == "msmincho") return L"MS Mincho";
    if (low == "游ゴシック" || low == "yu gothic" || low == "yugothic") return L"Yu Gothic";
    if (low == "微软雅黑" || low == "microsoft yahei" || low == "microsoft yahei ui") return L"Microsoft YaHei";
    return utf8_to_wide(f);
}

struct GdiFont {
    HFONT font = nullptr;
    int ascent = 0;
};

struct GdiState {
    HDC dc = nullptr;
    std::string key;
    std::vector<std::unique_ptr<GdiFont>> chain;  // 主字体 + 回退字体
    ~GdiState() {
        chain.clear();
        if (dc) DeleteDC(dc);
    }
};

std::wstring g_external_face;  // game_config font_file 解析出的家族名（回退候选）

std::wstring utf16be_to_wide(const uint8_t* p, size_t n) {
    std::wstring out;
    for (size_t i = 0; i + 1 < n; i += 2) {
        uint32_t cp = ((uint32_t)p[i] << 8) | p[i + 1];
        if (cp >= 0xD800 && cp < 0xDC00 && i + 3 < n) {
            uint32_t lo = ((uint32_t)p[i + 2] << 8) | p[i + 3];
            if (lo >= 0xDC00 && lo < 0xE000) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                i += 2;
            }
        }
        if (cp <= 0xFFFF) out.push_back((wchar_t)cp);
        else out.push_back(L'?');
    }
    return out;
}

// 从 TTF/OTF 的 'name' 表解析字体家族名（nameID 1 优先，其次 16）
std::wstring parse_font_family_name(const std::vector<uint8_t>& d) {
    if (d.size() < 12) return L"";
    auto u16 = [&](size_t o) -> uint32_t { return o + 1 < d.size() ? ((uint32_t)d[o] << 8) | d[o + 1] : 0; };
    auto u32 = [&](size_t o) -> uint32_t { return o + 3 < d.size() ? ((uint32_t)d[o] << 24) | ((uint32_t)d[o + 1] << 16) | ((uint32_t)d[o + 2] << 8) | d[o + 3] : 0; };
    uint32_t nt = u16(4);
    size_t name_off = 0, name_len = 0;
    for (uint32_t i = 0; i < nt && i < 64; ++i) {
        size_t rec = 12 + (size_t)i * 16;
        if (rec + 16 > d.size()) break;
        if (std::memcmp(&d[rec], "name", 4) == 0) {
            name_off = u32(rec + 8);
            name_len = u32(rec + 12);
            break;
        }
    }
    if (!name_off || name_off + 6 > d.size()) return L"";
    size_t end = std::min(d.size(), name_off + (size_t)name_len);
    uint32_t count = u16(name_off + 2);
    size_t str_base = name_off + u16(name_off + 4);
    std::wstring best1, best16;
    for (uint32_t i = 0; i < count && i < 512; ++i) {
        size_t rec = name_off + 6 + (size_t)i * 12;
        if (rec + 12 > end) break;
        uint32_t platform = u16(rec), enc = u16(rec + 2), lang = u16(rec + 4), nid = u16(rec + 6);
        uint32_t len = u16(rec + 8), off = u16(rec + 10);
        if (nid != 1 && nid != 16) continue;
        size_t s = str_base + off;
        if (s + len > d.size()) continue;
        std::wstring nm;
        if (platform == 3 || platform == 0) nm = utf16be_to_wide(d.data() + s, len);
        else if (platform == 1) {
            for (uint32_t k = 0; k < len; ++k) nm.push_back((wchar_t)d[s + k]);
        }
        if (nm.empty()) continue;
        if (nid == 1 && (platform == 3 && lang == 0x0409)) best1 = nm;
        else if (nid == 1 && best1.empty()) best1 = nm;
        else if (nid == 16 && best16.empty()) best16 = nm;
    }
    return !best1.empty() ? best1 : best16;
}

std::string wide_to_utf8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return "";
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

std::unique_ptr<GdiFont> make_font(HDC dc, const std::wstring& face, int height, bool bold, bool italic, bool aa,
                                   const wchar_t* charset_name) {
    (void)charset_name;
    HFONT f = CreateFontW(-height, 0, 0, 0, bold ? FW_BOLD : FW_NORMAL, italic ? TRUE : FALSE, FALSE, FALSE,
                          DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                          aa ? ANTIALIASED_QUALITY : NONANTIALIASED_QUALITY, DEFAULT_PITCH, face.c_str());
    if (!f) return nullptr;
    auto gf = std::make_unique<GdiFont>();
    gf->font = f;
    HGDIOBJ old = SelectObject(dc, f);
    TEXTMETRICW tm{};
    if (GetTextMetricsW(dc, &tm)) {
        gf->ascent = tm.tmAscent > 0 ? (int)tm.tmAscent : (int)(height * 0.88);
    } else {
        gf->ascent = (int)(height * 0.88);
    }
    SelectObject(dc, old);
    return gf;
}

}  // namespace

KrkrGlyphRaster make_krkr_gdi_glyph_raster() {
    auto st = std::make_shared<GdiState>();
    return [st](uint32_t cp, const std::string& face, int height, bool bold, bool italic, bool antialias,
                KrkrGlyph& out) -> bool {
        if (height <= 0 || height > 512) return false;
        if (!st->dc) st->dc = CreateCompatibleDC(nullptr);
        if (!st->dc) return false;
        char kb[64];
        std::snprintf(kb, sizeof kb, "|%d|%d%d%d", height, (int)bold, (int)italic, (int)antialias);
        std::string key = face + kb;
        if (st->key != key) {
            st->chain.clear();
            // KAG 的 font.face 可能是逗号分隔的候选字体列表（"メイリオ ,ＭＳ ゴシック ,..."），按顺序尝试
            std::vector<std::wstring> cands;
            auto add_cand = [&](const std::wstring& w) {
                if (w.empty()) return;
                for (auto& x : cands)
                    if (x == w) return;
                cands.push_back(w);
            };
            size_t start = 0;
            while (start <= face.size()) {
                size_t comma = face.find(',', start);
                std::string part = face.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
                size_t b = part.find_first_not_of(" \t");
                size_t e = part.find_last_not_of(" \t");
                if (b != std::string::npos) add_cand(map_face(part.substr(b, e - b + 1)));
                if (comma == std::string::npos) break;
                start = comma + 1;
            }
            // 回退链：外置配置字体（若有，排在游戏内显式字体之后）→ 日文/中文字体互相兜底
            if (!g_external_face.empty()) add_cand(g_external_face);
            for (const wchar_t* fb : {L"Microsoft YaHei", L"MS Gothic", L"SimSun", L"Meiryo"}) add_cand(fb);
            for (auto& c : cands) {
                if (auto g = make_font(st->dc, c, height, bold, italic, antialias, nullptr))
                    st->chain.push_back(std::move(g));
                if (st->chain.size() >= 4) break;
            }
            st->key = key;
        }
        if (st->chain.empty()) return false;
        out = KrkrGlyph{};
        out.ascent = st->chain[0]->ascent;
        MAT2 mat{};
        mat.eM11.value = 1;
        mat.eM22.value = 1;
        for (auto& gf : st->chain) {
            HGDIOBJ old = SelectObject(st->dc, gf->font);
            GLYPHMETRICS gm{};
            DWORD sz = GetGlyphOutlineW(st->dc, (UINT)cp, GGO_GRAY8_BITMAP, &gm, 0, nullptr, &mat);
            if (sz == GDI_ERROR) {
                // 该字体没有此字形，尝试回退字体
                SelectObject(st->dc, old);
                continue;
            }
            out.ascent = gf->ascent;
            out.advance = gm.gmCellIncX;
            if (gm.gmBlackBoxX > 0 && gm.gmBlackBoxY > 0 && sz > 0) {
                std::vector<uint8_t> buf(sz);
                DWORD got = GetGlyphOutlineW(st->dc, (UINT)cp, GGO_GRAY8_BITMAP, &gm, sz, buf.data(), &mat);
                if (got != GDI_ERROR) {
                    int w = (int)gm.gmBlackBoxX, h = (int)gm.gmBlackBoxY;
                    int pitch = (w + 3) & ~3;  // GGO_GRAY8_BITMAP 每行按 4 字节对齐，值域 0..64
                    if ((size_t)pitch * h <= buf.size()) {
                        out.width = w;
                        out.height = h;
                        out.origin_x = gm.gmptGlyphOrigin.x;
                        out.origin_y = gf->ascent - gm.gmptGlyphOrigin.y;
                        out.alpha.assign((size_t)w * h, 0);
                        for (int y = 0; y < h; ++y) {
                            const uint8_t* row = buf.data() + (size_t)y * pitch;
                            uint8_t* dst = out.alpha.data() + (size_t)y * w;
                            for (int x = 0; x < w; ++x) {
                                int v = row[x];
                                dst[x] = (uint8_t)std::min(255, v * 255 / 64);
                            }
                        }
                    }
                }
            }
            SelectObject(st->dc, old);
            return true;
        }
        return false;
    };
}

bool krkr_gdi_register_private_font(const std::string& utf8_path, std::string* family_out) {
    if (utf8_path.empty()) return false;
    std::vector<uint8_t> data;
    if (!read_file_utf8(utf8_path, data)) return false;
    std::wstring fam = parse_font_family_name(data);
    std::wstring wpath = utf8_to_wide(utf8_path);
    int added = AddFontResourceExW(wpath.c_str(), FR_PRIVATE, nullptr);
    if (added <= 0) return false;
    if (!fam.empty()) g_external_face = fam;
    if (family_out) *family_out = wide_to_utf8(fam);
    return !fam.empty();
}

#else  // !_WIN32

KrkrGlyphRaster make_krkr_gdi_glyph_raster() { return KrkrGlyphRaster(); }
bool krkr_gdi_register_private_font(const std::string&, std::string*) { return false; }

#endif

}  // namespace vgemu
