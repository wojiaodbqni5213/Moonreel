// VGEmu core — Windows GDI 版 KiriKiri 字形光栅器
// 语义与 krkr2 FreeTypeFontRasterizer 对齐：负 height 视为 em 高度；origin 相对行顶（基线在 y+ascent）。
#include "vgemu/krkr_gdi_glyph.h"

#include <algorithm>
#include <cctype>
#include <memory>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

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
            // 回退链：日文/中文字体互相兜底（如 SimHei 缺日文特有汉字时用 MS Gothic）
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

#else  // !_WIN32

KrkrGlyphRaster make_krkr_gdi_glyph_raster() { return KrkrGlyphRaster(); }

#endif

}  // namespace vgemu
