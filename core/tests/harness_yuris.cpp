// Standalone Yu-Ris harness (R7-10). Read-only on the game directory; saves only under VGEMU_SAVEDIR.
// Usage:
//   harness_yuris --self-test
//   harness_yuris --root DIR [--frames N] [--auto] [--story] [--shot FRAME:PATH] [--texts N]
//                 [--texts-file PATH] [--log] [--save-test] [--ymv-scan] [--ymv-dump NAME:INDEX:OUT]
//                 [--ymv-info NAME] [--probe-only]
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#endif

#include "vgemu/engine.h"
#include "vgemu/fsutil.h"
#include "vgemu/soft_surface.h"
#include "vgemu/yuris_engine.h"

using namespace vgemu;

namespace {

// ---------------------------------------------------------------- tiny PNG writer (uncompressed deflate)
void put_be32(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back((uint8_t)(v >> 24)); b.push_back((uint8_t)(v >> 16));
    b.push_back((uint8_t)(v >> 8)); b.push_back((uint8_t)v);
}
uint32_t crc_step(uint32_t crc, const uint8_t* p, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        crc ^= p[i];
        for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(0 - (crc & 1)));
    }
    return crc;
}
void chunk(std::vector<uint8_t>& out, const char type[4], const uint8_t* data, size_t n) {
    put_be32(out, (uint32_t)n); size_t start = out.size();
    out.insert(out.end(), type, type + 4); if (n) out.insert(out.end(), data, data + n);
    put_be32(out, crc_step(0xffffffffu, out.data() + start, out.size() - start) ^ 0xffffffffu);
}
bool write_png(const std::string& path, const Frame& f) {
    if (f.width <= 0 || f.height <= 0 || f.rgba.size() < (size_t)f.width * f.height * 4) return false;
    std::vector<uint8_t> raw; raw.reserve((size_t)f.height * ((size_t)f.width * 3 + 1));
    for (int y = 0; y < f.height; ++y) {
        raw.push_back(0);
        for (int x = 0; x < f.width; ++x) {
            const uint8_t* p = f.rgba.data() + ((size_t)y * f.width + x) * 4;
            raw.push_back(p[0]); raw.push_back(p[1]); raw.push_back(p[2]);
        }
    }
    std::vector<uint8_t> z = {0x78, 0x01};
    for (size_t pos = 0; pos < raw.size();) {
        const size_t n = std::min<size_t>(65535, raw.size() - pos);
        const bool last = pos + n == raw.size();
        z.push_back(last ? 1 : 0); z.push_back((uint8_t)n); z.push_back((uint8_t)(n >> 8));
        z.push_back((uint8_t)~n); z.push_back((uint8_t)(~n >> 8));
        z.insert(z.end(), raw.begin() + pos, raw.begin() + pos + n); pos += n;
    }
    uint32_t a = 1, b = 0; for (uint8_t c : raw) { a = (a + c) % 65521; b = (b + a) % 65521; }
    put_be32(z, (b << 16) | a);
    std::vector<uint8_t> out = {0x89, 'P', 'N', 'G', 13, 10, 26, 10}, ihdr;
    put_be32(ihdr, (uint32_t)f.width); put_be32(ihdr, (uint32_t)f.height);
    ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0});
    chunk(out, "IHDR", ihdr.data(), ihdr.size()); chunk(out, "IDAT", z.data(), z.size()); chunk(out, "IEND", nullptr, 0);
    return write_file_utf8(path, out.data(), out.size());
}
bool parse_shot(const std::string& s, int& frame, std::string& path) {
    const size_t colon = s.find(':'); if (colon == std::string::npos) return false;
    char* end = nullptr; long n = std::strtol(s.substr(0, colon).c_str(), &end, 10);
    if (!end || *end || n < 0 || n > 1000000) return false;
    frame = (int)n; path = s.substr(colon + 1); return !path.empty();
}

// ---------------------------------------------------------------- glyph raster (GDI, with optional game_config font file)
#ifdef _WIN32
std::wstring g_font_family = L"Microsoft YaHei";
std::string g_font_loaded;

// Minimal TTF/OTF 'name' table reader to learn the family name of a resolved font file.
std::wstring font_family_from_file(const std::string& path) {
    std::vector<uint8_t> d;
    if (!read_file_utf8(path, d) || d.size() < 12) return std::wstring();
    auto be16 = [&](size_t o) -> uint16_t { return o + 2 <= d.size() ? (uint16_t)((d[o] << 8) | d[o + 1]) : 0; };
    auto be32 = [&](size_t o) -> uint32_t { return o + 4 <= d.size() ? ((uint32_t)d[o] << 24) | ((uint32_t)d[o + 1] << 16) | ((uint32_t)d[o + 2] << 8) | d[o + 3] : 0; };
    size_t base = 0;
    if (d.size() >= 16 && std::memcmp(d.data(), "ttcf", 4) == 0) base = be32(12);
    if (base + 12 > d.size()) return std::wstring();
    uint16_t num_tables = be16(base + 4);
    size_t rec = base + 12, name_off = 0;
    for (uint16_t i = 0; i < num_tables && rec + 16 <= d.size(); ++i, rec += 16) {
        if (std::memcmp(d.data() + rec, "name", 4) == 0) { name_off = be32(rec + 8); break; }
    }
    if (!name_off || name_off + 6 > d.size()) return std::wstring();
    uint16_t count = be16(name_off + 2), str_off = be16(name_off + 4);
    std::wstring best;
    for (uint16_t i = 0; i < count; ++i) {
        size_t r = name_off + 6 + (size_t)i * 12;
        if (r + 12 > d.size()) break;
        uint16_t plat = be16(r), nid = be16(r + 6), len = be16(r + 8), off = be16(r + 10);
        if (nid != 1 && nid != 4) continue;
        size_t s = name_off + str_off + off;
        if (s + len > d.size()) continue;
        std::wstring w;
        if (plat == 3 || plat == 0) {
            for (size_t k = 0; k + 1 < len; k += 2) w.push_back((wchar_t)((d[s + k] << 8) | d[s + k + 1]));
        } else if (plat == 1) {
            for (size_t k = 0; k < len; ++k) w.push_back((wchar_t)d[s + k]);
        }
        if (w.empty()) continue;
        if (nid == 1) return w;
        if (best.empty()) best = w;
    }
    return best;
}

void prepare_font(const std::string& path) {
    if (path.empty() || path == g_font_loaded) return;
    g_font_loaded = path;
    std::wstring wp(path.begin(), path.end());
    // Convert UTF-8 path to wide properly.
    int n = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (n > 1) {
        wp.assign((size_t)n - 1, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, &wp[0], n);
    }
    AddFontResourceExW(wp.c_str(), FR_PRIVATE, nullptr);
    std::wstring fam = font_family_from_file(path);
    if (!fam.empty()) g_font_family = fam;
}

SoftGlyphRaster make_glyph_raster() {
    return [](uint32_t codepoint, int size, SoftGlyph& out) -> bool {
        struct GdiState {
            HDC dc = nullptr;
            HFONT font = nullptr;
            HBITMAP bmp = nullptr;
            void* bits = nullptr;
            int size = -1, w = 0, h = 0;
            std::wstring face;
            bool ascii = false;
        };
        static GdiState st;
        if (codepoint == 0 || codepoint > 0xFFFF) return false;
        if (!st.dc) st.dc = CreateCompatibleDC(nullptr);
        bool want_ascii = codepoint < 0x80;
        if (st.size != size || !st.bmp || st.face != g_font_family || st.ascii != want_ascii) {
            if (st.bmp) { DeleteObject(st.bmp); st.bmp = nullptr; }
            if (st.font) { DeleteObject(st.font); st.font = nullptr; }
            // ASCII: SimHei half-width glyphs sit cleanly on the size/2 cell advance used by soft_draw_text.
            st.font = CreateFontW(-size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                  OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                  DEFAULT_PITCH, want_ascii ? L"SimHei" : g_font_family.c_str());
            if (!st.font)
                st.font = CreateFontW(-size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                      OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                      DEFAULT_PITCH, L"Microsoft YaHei");
            int tm_h = size;
            if (st.font) {
                TEXTMETRICW tm{};
                HGDIOBJ of = SelectObject(st.dc, st.font);
                GetTextMetricsW(st.dc, &tm);
                SelectObject(st.dc, of);
                if (tm.tmHeight > tm_h) tm_h = tm.tmHeight;
            }
            st.w = size + 4;
            st.h = tm_h + 4;
            BITMAPINFO bi;
            std::memset(&bi, 0, sizeof(bi));
            bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bi.bmiHeader.biWidth = st.w;
            bi.bmiHeader.biHeight = -st.h;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            st.bmp = CreateDIBSection(st.dc, &bi, DIB_RGB_COLORS, &st.bits, nullptr, 0);
            st.size = size;
            st.face = g_font_family;
            st.ascii = want_ascii;
        }
        if (!st.bmp || !st.font) return false;
        wchar_t wc[2] = {(wchar_t)codepoint, 0};
        HGDIOBJ oldbmp = SelectObject(st.dc, st.bmp);
        HGDIOBJ oldfont = SelectObject(st.dc, st.font);
        RECT rc = {0, 0, st.w, st.h};
        FillRect(st.dc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
        SetBkMode(st.dc, TRANSPARENT);
        SetTextColor(st.dc, RGB(255, 255, 255));
        TextOutW(st.dc, 2, 2, wc, 1);
        GdiFlush();
        out.width = st.w;
        out.height = st.h;
        out.alpha.assign((size_t)st.w * (size_t)st.h, 0);
        const uint8_t* px = (const uint8_t*)st.bits;
        for (int i = 0; i < st.w * st.h; ++i) out.alpha[(size_t)i] = px[i * 4 + 1];
        SelectObject(st.dc, oldfont);
        SelectObject(st.dc, oldbmp);
        return true;
    };
}
#else
void prepare_font(const std::string&) {}
SoftGlyphRaster make_glyph_raster() { return SoftGlyphRaster(); }
#endif

int self_test() {
    int checks = 0, failed = 0;
    auto check = [&](bool ok, const char* name) {
        ++checks;
        if (!ok) { ++failed; std::printf("FAIL %s\n", name); } else std::printf("PASS %s\n", name);
    };
    // R9: synthetic YSTB profiles (247/290 interleaved, 474/481/500/555 split) + expression tokens.
    {
        auto put16 = [](std::vector<uint8_t>& v, uint16_t x) { v.push_back((uint8_t)x); v.push_back((uint8_t)(x >> 8)); };
        auto put32 = [](std::vector<uint8_t>& v, uint32_t x) { for (int i = 0; i < 4; ++i) v.push_back((uint8_t)(x >> (8 * i))); };
        // YSCM: WORD(0), LET(1), IF(2), GOSUB(3), RETURNCODE(4), END(5)
        std::vector<uint8_t> yscm = {'Y', 'S', 'C', 'M'};
        put32(yscm, 555); put32(yscm, 6); put32(yscm, 0);
        struct Cmd { const char* name; std::vector<const char*> args; };
        std::vector<Cmd> cmds = {{"WORD", {"#"}}, {"LET", {"#"}}, {"IF", {"cond", "#"}},
                                 {"GOSUB", {"#", "PSTR", "PINT", "PSTR2"}}, {"RETURNCODE", {"#"}}, {"END", {}}};
        for (const auto& c : cmds) {
            yscm.insert(yscm.end(), c.name, c.name + std::strlen(c.name));
            yscm.push_back(0);
            yscm.push_back((uint8_t)c.args.size());
            for (const char* a : c.args) {
                yscm.insert(yscm.end(), a, a + std::strlen(a));
                yscm.push_back(0); yscm.push_back(0); yscm.push_back(0);
            }
        }
        const std::vector<uint8_t> expr = {0x42, 0x01, 0x00, 0x05};  // B token: int 5
        const std::string text = "hello";
        auto xor4 = [](std::vector<uint8_t>& s, uint32_t key) {
            for (size_t i = 0; i < s.size(); ++i) s[i] ^= (uint8_t)((key >> (8 * (i & 3))) & 0xff);
        };
        auto build_split = [&](uint32_t ver, uint32_t key) {
            std::vector<uint8_t> res(text.begin(), text.end());
            uint32_t expr_off = (uint32_t)res.size();
            res.insert(res.end(), expr.begin(), expr.end());
            std::vector<uint8_t> cmd, arg, lno;
            auto instr = [&](uint8_t op, uint8_t argc, uint32_t line) {
                cmd.push_back(op); cmd.push_back(argc); cmd.push_back(0); cmd.push_back(0); put32(lno, line);
            };
            auto desc = [&](uint16_t id, uint8_t type, uint32_t size, uint32_t off) {
                put16(arg, id); arg.push_back(type); arg.push_back(0); put32(arg, size); put32(arg, off);
            };
            instr(0, 1, 10); desc(0, 0, (uint32_t)text.size(), 0);          // WORD type0 text
            instr(1, 1, 11); desc(0, 3, (uint32_t)expr.size(), expr_off);   // LET expression
            instr(4, 1, 12); desc(0, 0, 0, 0);                              // RETURNCODE
            instr(5, 0, 13);                                                // END
            xor4(cmd, key); xor4(arg, key); xor4(res, key); xor4(lno, key);
            std::vector<uint8_t> d = {'Y', 'S', 'T', 'B'};
            put32(d, ver); put32(d, 4); put32(d, (uint32_t)cmd.size()); put32(d, (uint32_t)arg.size());
            put32(d, (uint32_t)res.size()); put32(d, (uint32_t)lno.size()); put32(d, 0);
            d.insert(d.end(), cmd.begin(), cmd.end()); d.insert(d.end(), arg.begin(), arg.end());
            d.insert(d.end(), res.begin(), res.end()); d.insert(d.end(), lno.begin(), lno.end());
            return d;
        };
        auto build_inter = [&](uint32_t ver, uint32_t key) {
            std::vector<uint8_t> res(text.begin(), text.end());
            uint32_t expr_off = (uint32_t)res.size();
            res.insert(res.end(), expr.begin(), expr.end());
            std::vector<uint8_t> cmd;
            // WORD
            cmd.push_back(0); cmd.push_back(1); put32(cmd, 10);
            put16(cmd, 0); cmd.push_back(0); cmd.push_back(0); put32(cmd, (uint32_t)text.size()); put32(cmd, 0);
            // LET
            cmd.push_back(1); cmd.push_back(1); put32(cmd, 11);
            put16(cmd, 0); cmd.push_back(3); cmd.push_back(0); put32(cmd, (uint32_t)expr.size()); put32(cmd, expr_off);
            // RETURNCODE (special descriptor: id/type/assign [+ u32 word from 290])
            cmd.push_back(4); cmd.push_back(1); put32(cmd, 12);
            put16(cmd, 0); cmd.push_back(0); cmd.push_back(0);
            if (ver >= 290) put32(cmd, 0);
            // END
            cmd.push_back(5); cmd.push_back(0); put32(cmd, 13);
            xor4(cmd, key); xor4(res, key);
            std::vector<uint8_t> d = {'Y', 'S', 'T', 'B'};
            put32(d, ver); put32(d, (uint32_t)cmd.size()); put32(d, (uint32_t)res.size());
            put32(d, 32 + (uint32_t)cmd.size()); put32(d, 0); put32(d, 0); put32(d, 0);
            d.insert(d.end(), cmd.begin(), cmd.end()); d.insert(d.end(), res.begin(), res.end());
            return d;
        };
        struct Case { uint32_t ver; uint32_t key; int layout; };
        const Case cases[] = {{247, 0xa1b2c3d4u, 2}, {290, 0x0badf00du, 2}, {474, 0x30731b78u, 1},
                              {481, 0xdde82464u, 1}, {500, 0x5a5a1234u, 1}, {555, 0xb1008f0bu, 1}};
        for (const auto& c : cases) {
            std::vector<uint8_t> y = c.layout == 2 ? build_inter(c.ver, c.key) : build_split(c.ver, c.key);
            YurisYstbInfo yi;
            std::string tag = "ystb_" + std::to_string(c.ver) + "_";
            bool ok = yuris_ystb_inspect(y.data(), y.size(), yscm.data(), yscm.size(), yi);
            check(ok && yi.parsed, (tag + "parsed").c_str());
            check(yi.layout == c.layout, (tag + "layout").c_str());
            check(yi.version == c.ver && yi.key == c.key && yi.key_ok, (tag + "key").c_str());
            check(yi.instructions == 4 && yi.words == 1 && yi.first_word == "hello", (tag + "instrs_word").c_str());
            check(yi.expr_ok == 1 && yi.expr_bad == 0, (tag + "expr_tokens").c_str());
            check(yuris_ystb_layout(y.data(), y.size()) == c.layout, (tag + "layout_probe").c_str());
        }
        // Corrupt key on split 555 must fail validation.
        {
            std::vector<uint8_t> y = build_split(555, 0x11111111u);
            std::vector<uint8_t> z = y; z[32 + 4 + 1] ^= 0xFF;  // corrupt an argument count byte
            YurisYstbInfo yi;
            check(!yuris_ystb_inspect(z.data(), z.size(), yscm.data(), yscm.size(), yi), "ystb_555_bad_key_rejected");
        }
    }
    // Synthetic YSMV: 2 frames, 64x32, fps 30, no alpha plane.
    {
        std::vector<uint8_t> b(32, 0);
        std::memcpy(b.data(), "YSMV", 4);
        auto w32 = [&](size_t o, uint32_t v) { for (int i = 0; i < 4; ++i) b[o + i] = (uint8_t)(v >> (8 * i)); };
        w32(4, 1); w32(8, 2); w32(12, 0); w32(16, 64); w32(20, 32); w32(24, 30);
        const uint32_t table_end = 32 + 2 * 12;
        const uint32_t c0 = 12, c1 = 10;
        b.resize(table_end + c0 + c1, 0);
        w32(32 + 0, table_end); w32(32 + 4, table_end + c0);          // offsets
        w32(32 + 8 + 0, c0); w32(32 + 8 + 4, c1);                     // color lengths
        w32(32 + 16 + 0, 0); w32(32 + 16 + 4, 0);                     // alpha lengths
        const uint8_t so[12] = {0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 'J', 'F', 'I', 'F', 0x00, 0x01};
        const uint8_t so1[10] = {0xFF, 0xD8, 0xFF, 0xDB, 0x00, 0x43, 0, 0, 0, 0};
        for (uint32_t i = 0; i < c0; ++i) b[table_end + i] = so[i] ^ (uint8_t)(0x10 + (i & 15));
        for (uint32_t i = 0; i < c1; ++i) b[table_end + c0 + i] = so1[i] ^ (uint8_t)(0x10 + (i & 15));
        YurisYmvInfo info;
        check(yuris_ymv_parse(b.data(), b.size(), info), "ymv_parse");
        check(info.valid && info.frames == 2 && info.width == 64 && info.height == 32 && info.fps == 30, "ymv_info_fields");
        std::vector<uint8_t> color, alpha;
        check(yuris_ymv_frame_planes(b.data(), b.size(), 1, color, alpha) && color == std::vector<uint8_t>(so1, so1 + 10), "ymv_frame_unxor");
        b[table_end + 5] ^= 0xFF;  // corrupt stored plane byte -> still parse ok (header-only validation)
        check(yuris_ymv_parse(b.data(), b.size(), info), "ymv_header_only_validation");
        b[12] = 1;  // alpha_mode=1 with zero alpha lengths must be rejected
        check(!yuris_ymv_parse(b.data(), b.size(), info), "ymv_reject_alpha_mode");
    }
    std::printf("SELFTEST checks=%d failed=%d %s\n", checks, failed, failed == 0 ? "SELF_TEST=PASS" : "SELF_TEST=FAIL");
    return failed == 0 ? 0 : 1;
}

void print_stats(const YurisStats& s) {
    std::printf("STAT caption=%s size=%dx%d yscfg=%s eng=%s\n", s.caption.c_str(), s.width, s.height, s.yscfg_version.c_str(), s.width_height.c_str());
    std::printf("STAT archives opened=%d skipped=%d entries=%d patch=%s patch_entries=%d ymv=%d\n", s.archives_opened, s.archives_skipped,
                s.archive_entries, s.patch_layer.empty() ? "-" : s.patch_layer.c_str(), s.patch_entries, s.ymv_files);
    std::printf("STAT ybn files=%d ver=%d instrs=%d words=%d key_ok=%d key_none=%d failed=%d yscm=%d ystl=%d yslb=%d yser=%d\n",
                s.ybn_files, s.ybn_version, s.ybn_instructions, s.ybn_words, s.ybn_key_ok, s.ybn_key_none,
                s.ybn_parse_failed, s.yscm_commands, s.ystl_scripts, s.yslb_labels, s.yser_messages);
    std::printf("STAT ybn2 split=%d interleaved=%d expr_ok=%d expr_bad=%d macros=%d bg_events=%d ev_events=%d bgm_events=%d se_events=%d voice_events=%d\n",
                s.ybn_split, s.ybn_interleaved, s.ybn_expr_ok, s.ybn_expr_bad, s.ybn_macros, s.ybn_bg_events,
                s.ybn_ev_events, s.ybn_bgm_events, s.ybn_se_events, s.ybn_voice_events);
    std::printf("STAT ymv overlay=%s frames_decoded=%d\n", s.ymv_overlay.empty() ? "-" : s.ymv_overlay.c_str(),
                s.ymv_frames_decoded);
    std::printf("STAT scenario files=%d dialogues=%d track_source=%s track_end=%s\n", s.scenario_files, s.scenario_dialogues,
                s.track_source.c_str(), s.track_end.c_str());
    std::printf("STAT encoding=%s cfg=%d cfg_enc=%d cfg_font=%d enc_cfg=%d enc_cp932=%d enc_gbk=%d enc_utf8=%d enc_utf16=%d enc_other=%d enc_fail=%d cfg_decode_fail=%d\n",
                s.encoding.empty() ? "-" : s.encoding.c_str(), (int)s.cfg_loaded, (int)s.cfg_has_encoding, (int)s.cfg_has_font,
                s.enc_cfg, s.enc_cp932, s.enc_gbk, s.enc_utf8, s.enc_utf16, s.enc_other, s.enc_fail, s.cfg_decode_fail);
    std::printf("STAT render bg_decoded=%d bg_failed=%d bg_missing=%d bg_cache_hits=%d bgm_loads=%d bgm_fail=%d frames=%d advances=%d clicks=%d\n",
                s.bg_images_decoded, s.bg_images_failed, s.bg_missing, s.bg_cache_hits, s.bgm_loads, s.bgm_fail,
                s.frames, s.advances, s.clicks);
    std::printf("STAT save saves=%d loads=%d real_saves=%d real_saves_yssd=%d font_path=%s\n", s.saves, s.loads, s.real_saves,
                s.real_saves_yssd, s.font_path.empty() ? "-" : s.font_path.c_str());
}

void print_dialogue(const YurisDialogue& d, int idx, int total) {
    std::string t = d.text;
    for (char& c : t) if (c == '\n' || c == '\r' || c == '\t') c = ' ';
    std::string a = d.alt;
    for (char& c : a) if (c == '\n' || c == '\r' || c == '\t') c = ' ';
    std::printf("TEXT[%d/%d] %s:%d bg=%s text=%s%s%s\n", idx, total, d.file.c_str(), d.line_no, d.bg.c_str(), t.c_str(),
                a.empty() ? "" : " | alt=", a.empty() ? "" : a.c_str());
}

}  // namespace

static int run_cli(int argc, char** argv) {
    std::string root, texts_file, ymv_dump, ymv_info_name, ymv_play_name, ymv_compose;
    int frames = 120, texts_n = 8;
    bool auto_click = false, story = false, log_on = false, save_test = false, ymv_scan = false, probe_only = false, frames_explicit = false;
    std::vector<std::pair<int, std::string>> shots;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string(); };
        if (a == "--self-test") return self_test();
        else if (a == "--root") root = next();
        else if (a == "--frames") { frames = std::atoi(next().c_str()); frames_explicit = true; }
        else if (a == "--auto") auto_click = true;
        else if (a == "--story") story = true;
        else if (a == "--log") log_on = true;
        else if (a == "--save-test") save_test = true;
        else if (a == "--ymv-scan") ymv_scan = true;
        else if (a == "--probe-only") probe_only = true;
        else if (a == "--texts") texts_n = std::atoi(next().c_str());
        else if (a == "--texts-file") texts_file = next();
        else if (a == "--shot") { int fr; std::string p; if (parse_shot(next(), fr, p)) shots.emplace_back(fr, p); }
        else if (a == "--ymv-dump") ymv_dump = next();
        else if (a == "--ymv-info") ymv_info_name = next();
        else if (a == "--ymv-play") ymv_play_name = next();
        else if (a == "--ymv-compose") ymv_compose = next();
        else if (!a.empty() && a[0] != '-') root = a;
    }
    if (root.empty()) { std::fprintf(stderr, "usage: harness_yuris --root DIR [--frames N] [--auto] [--story] ...\n"); return 2; }
    GameSource src = make_dir_source(root);
    YurisEngine eng;
    eng.set_source(src);
    int score = eng.probe(src);
    std::printf("PROBE yuris=%d\n", score);
    if (probe_only) return score >= 80 ? 0 : 1;

    if (ymv_scan) {
        std::vector<DirEntry> ents;
        int total = 0, ok = 0;
        if (list_dir_utf8(root + "/pac", ents)) {
            for (const auto& de : ents) {
                if (de.is_dir || de.name.size() < 4) continue;
                std::string ln = de.name;
                for (char& c : ln) c = (char)std::tolower((unsigned char)c);
                if (ln.size() < 4 || ln.substr(ln.size() - 4) != ".ymv") continue;
                ++total;
                YurisYmvInfo yi;
                if (eng.ymv_probe(de.name, yi)) {
                    ++ok;
                    if (ok <= 8) std::printf("YMV %s frames=%d %dx%d fps=%d alpha_mode=%d\n", de.name.c_str(), yi.frames, yi.width, yi.height, yi.fps, yi.alpha_mode);
                } else {
                    std::printf("YMV %s PARSE_FAIL\n", de.name.c_str());
                }
            }
        }
        std::printf("YMV_SCAN total=%d valid=%d\n", total, ok);
        if (!ymv_dump.empty() && total == 0) return 1;
    }
    if (!ymv_dump.empty()) {
        size_t a = ymv_dump.find(':'), b = ymv_dump.find(':', a == std::string::npos ? 0 : a + 1);
        if (a == std::string::npos || b == std::string::npos) { std::fprintf(stderr, "bad --ymv-dump\n"); return 2; }
        std::string name = ymv_dump.substr(0, a), outpath = ymv_dump.substr(b + 1);
        int index = std::atoi(ymv_dump.substr(a + 1, b - a - 1).c_str());
        std::vector<uint8_t> raw;
        if (!read_file_utf8(root + "/pac/" + name, raw)) { std::fprintf(stderr, "cannot read %s\n", name.c_str()); return 1; }
        std::vector<uint8_t> color, alpha;
        if (!yuris_ymv_frame_planes(raw.data(), raw.size(), index, color, alpha) || color.size() < 4) {
            std::fprintf(stderr, "ymv frame extract failed\n"); return 1;
        }
        write_file_utf8(outpath, color.data(), color.size());
        std::printf("YMV_DUMP %s frame=%d color_bytes=%zu alpha_bytes=%zu magic=%02x%02x%02x%02x\n", name.c_str(), index,
                    color.size(), alpha.size(), color[0], color[1], color[2], color[3]);
    }
    if (!ymv_compose.empty()) {
        // --ymv-compose NAME:INDEX:OUT : decode one YSMV frame to BGRA (color + alpha mask) and write PNG.
        size_t a = ymv_compose.find(':'), b = ymv_compose.find(':', a == std::string::npos ? 0 : a + 1);
        if (a == std::string::npos || b == std::string::npos) { std::fprintf(stderr, "bad --ymv-compose\n"); return 2; }
        std::string name = ymv_compose.substr(0, a), outpath = ymv_compose.substr(b + 1);
        int index = std::atoi(ymv_compose.substr(a + 1, b - a - 1).c_str());
        std::vector<uint8_t> raw;
        if (!read_file_utf8(root + "/pac/" + name, raw)) { std::fprintf(stderr, "cannot read %s\n", name.c_str()); return 1; }
        Image im;
        std::string derr;
        if (!yuris_ymv_decode_frame(raw.data(), raw.size(), index, im, &derr)) {
            std::printf("YMV_COMPOSE_FAIL %s frame=%d err=%s\n", name.c_str(), index, derr.c_str());
            return 1;
        }
        Frame fr;
        fr.width = im.width; fr.height = im.height;
        fr.rgba.resize((size_t)im.width * im.height * 4);
        for (size_t i = 0; i < (size_t)im.width * im.height; ++i) {
            fr.rgba[i * 4 + 0] = im.bgra[i * 4 + 2];
            fr.rgba[i * 4 + 1] = im.bgra[i * 4 + 1];
            fr.rgba[i * 4 + 2] = im.bgra[i * 4 + 0];
            fr.rgba[i * 4 + 3] = im.bgra[i * 4 + 3];
        }
        bool wok = write_png(outpath, fr);
        std::printf("YMV_COMPOSE %s frame=%d %dx%d ok=%d path=%s\n", name.c_str(), index, im.width, im.height, (int)wok, outpath.c_str());
    }
    if (!ymv_info_name.empty()) {
        YurisYmvInfo yi;
        if (eng.ymv_probe(ymv_info_name, yi))
            std::printf("YMV %s valid=1 frames=%d %dx%d fps=%d alpha_mode=%d\n", ymv_info_name.c_str(), yi.frames, yi.width, yi.height, yi.fps, yi.alpha_mode);
        else std::printf("YMV %s valid=0\n", ymv_info_name.c_str());
    }

    eng.set_skip_title(story);
    std::string err;
    if (!eng.start(src, &err)) {
        std::printf("START_FAIL %s\n", err.c_str());
        if (log_on) std::fputs(eng.log_text().c_str(), stdout);
        return 1;
    }
    std::printf("START_OK\n");
    if (!ymv_play_name.empty()) {
        std::string yerr;
        bool yok = eng.ymv_play(ymv_play_name, -1, -1, &yerr);
        std::printf("YMV_PLAY %s ok=%d %s\n", ymv_play_name.c_str(), (int)yok, yok ? "" : yerr.c_str());
    }
    prepare_font(eng.resolved_font_path());
    eng.set_glyph_raster(make_glyph_raster());
    eng.set_auto_click(auto_click);
    print_stats(eng.stats());
    if (log_on || texts_n > 0) {
        if (log_on) std::printf("---- LOG ----\n%s---- END LOG ----\n", eng.log_text().c_str());
    }
    size_t total = eng.dialogue_count();
    int show = std::min<int>(texts_n, (int)total);
    for (int i = 0; i < show; ++i) {
        const YurisDialogue* d = eng.dialogue_at((size_t)i);
        if (d) print_dialogue(*d, i, (int)total);
    }
    if (!texts_file.empty()) {
        std::string out;
        out += "# Yu-Ris text track dump (UTF-8). source=" + eng.stats().track_source + " count=" + std::to_string(total) +
               " end=" + eng.stats().track_end + "\n";
        for (size_t i = 0; i < total; ++i) {
            const YurisDialogue* d = eng.dialogue_at(i);
            if (!d) continue;
            std::string t = d->text, a = d->alt;
            for (char& c : t) if (c == '\n' || c == '\r' || c == '\t') c = ' ';
            for (char& c : a) if (c == '\n' || c == '\r' || c == '\t') c = ' ';
            out += std::to_string(i) + "\t" + d->file + ":" + std::to_string(d->line_no) + "\tbg=" + d->bg + "\t" + t;
            if (!a.empty()) out += "\tALT:" + a;
            out += "\n";
        }
        if (!write_file_utf8(texts_file, out.data(), out.size())) {
            std::printf("TEXTS_FILE_FAIL %s\n", texts_file.c_str());
            return 1;
        }
        std::printf("TEXTS_FILE %s count=%zu\n", texts_file.c_str(), total);
    }

    Frame frame;
    AudioChunk audio;
    int max_shot = 0; for (const auto& s : shots) max_shot = std::max(max_shot, s.first);
    int run_frames = auto_click && !frames_explicit ? std::max(frames, std::min(2000, 14 + 20 * (int)total + 10)) : frames;
    if (!shots.empty()) run_frames = std::max(run_frames, max_shot + 1);
    int audio_frames = 0, audio_sr = 0, audio_ch = 0;
    int64_t audio_peak = 0;
    for (int fr = 0; fr < run_frames; ++fr) {
        audio = AudioChunk();
        bool got = eng.step(frame, audio);
        if (!got) break;
        if (!audio.pcm.empty()) {
            ++audio_frames;
            audio_sr = audio.sample_rate;
            audio_ch = audio.channels;
            for (int16_t v : audio.pcm) { int64_t a = v < 0 ? -(int64_t)v : (int64_t)v; if (a > audio_peak) audio_peak = a; }
        }
        for (const auto& s : shots) {
            if (s.first == fr) {
                bool ok = write_png(s.second, frame);
                std::printf("SHOT frame=%d path=%s ok=%d %dx%d\n", fr, s.second.c_str(), (int)ok, frame.width, frame.height);
            }
        }
    }
    const YurisStats& st = eng.stats();
    std::printf("RUN frames=%d advances=%d clicks=%d in_title=%d in_backlog=%d exited=%d idx=%d/%zu audio_frames=%d sr=%d ch=%d peak=%lld\n",
                st.frames, st.advances, st.clicks, (int)eng.in_title(), (int)eng.in_backlog(), (int)eng.exited(),
                eng.current_index(), total, audio_frames, audio_sr, audio_ch, (long long)audio_peak);
    if (const YurisDialogue* d = eng.current_dialogue()) print_dialogue(*d, eng.current_index(), (int)total);
    print_stats(eng.stats());

    if (save_test) {
        int rc = 0;
        if (eng.in_title()) { eng.input(0, true); eng.input(0, false); }
        if (eng.in_title()) { std::printf("SAVE_TEST_FAIL could not enter story\n"); rc = 3; }
        else {
            for (int k = 0; k < 3; ++k) { eng.input(0, true); eng.input(0, false); }
            int before = eng.current_index();
            std::string serr, lerr;
            bool s_ok = eng.save_slot(1, &serr);
            for (int k = 0; k < 2; ++k) { eng.input(0, true); eng.input(0, false); }
            int mid = eng.current_index();
            bool l_ok = eng.load_slot(1, &lerr);
            int after = eng.current_index();
            bool ok = s_ok && l_ok && after == before && (mid != before || before == (int)total - 1);
            const char* dir = std::getenv("VGEMU_SAVEDIR");
            std::printf("SAVE_TEST %s before=%d mid=%d after=%d save_ok=%d load_ok=%d dir=%s serr=%s lerr=%s\n",
                        ok ? "PASS" : "FAIL", before, mid, after, (int)s_ok, (int)l_ok, dir ? dir : "(memory)", serr.c_str(), lerr.c_str());
            if (!ok) rc = 4;
        }
        return rc;
    }
    return 0;
}

#ifdef _WIN32
int wmain(int argc, wchar_t** wargv) {
    std::vector<std::string> args;
    for (int i = 0; i < argc; ++i) {
        int n = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0, nullptr, nullptr);
        std::string s8((size_t)(n > 0 ? n - 1 : 0), (char)0);
        if (n > 1) WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, &s8[0], n, nullptr, nullptr);
        args.push_back(std::move(s8));
    }
    std::vector<char*> cargs;
    for (auto& s : args) cargs.push_back(&s[0]);
    return run_cli((int)cargs.size(), cargs.data());
}
int main(int argc, char** argv) {
    // Console entry without -municode: recover UTF-8/UTF-16 arguments from the wide command line.
    int wargc = 0;
    LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (wargv) {
        std::vector<std::string> args;
        for (int i = 0; i < wargc; ++i) {
            int n = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0, nullptr, nullptr);
            std::string s8((size_t)(n > 0 ? n - 1 : 0), (char)0);
            if (n > 1) WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, &s8[0], n, nullptr, nullptr);
            args.push_back(std::move(s8));
        }
        LocalFree(wargv);
        std::vector<char*> cargs;
        for (auto& s : args) cargs.push_back(&s[0]);
        return run_cli((int)cargs.size(), cargs.data());
    }
    return run_cli(argc, argv);
}
#else
int main(int argc, char** argv) { return run_cli(argc, argv); }
#endif
