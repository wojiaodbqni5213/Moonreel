// Standalone WillPlus / AdvHD harness (read-only; overlay patch aware).
// Usage: harness_advhd.exe <game_dir> [--frames N] [--auto-click K]
//        [--start SCENE] [--shots f1,f2,...] [--dump-prefix P] [--out-dir DIR]
//        [--selftest] [--patch-report] [--no-glyph] [--quiet-log]
#include "vgemu/advhd_engine.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "vgemu/engine.h"
#include "vgemu/fsutil.h"
#include "vgemu/overlay.h"

// R12: CCST-family native save ring writer (defined in advhd_engine.cpp; not
// added to advhd_engine.h to keep the public engine header untouched).
namespace vgemu {
bool advhd_ccst_write(const AdvhdCcstSave& save, const std::string& magic, const std::string& scene,
                      std::vector<uint8_t>& out, std::string* err = nullptr);
bool advhd_ccst_ring_append(const AdvhdCcstSave& old, const std::string& new_text_utf8, uint32_t new_tick,
                            const std::string& scene, int max_blocks, std::vector<uint8_t>& out,
                            std::string* err = nullptr);
}  // namespace vgemu

namespace {

std::string arg_utf8(const char* s) {
    if (!s) return {};
#ifdef _WIN32
    int n = MultiByteToWideChar(CP_ACP, 0, s, -1, nullptr, 0);
    if (n <= 1) return s;
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_ACP, 0, s, -1, w.data(), n);
    int m = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (m <= 1) return s;
    std::string out((size_t)m, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, out.data(), m, nullptr, nullptr);
    out.resize((size_t)m - 1);
    return out;
#else
    return s;
#endif
}

void put_be32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back((uint8_t)(v >> 24)); out.push_back((uint8_t)(v >> 16));
    out.push_back((uint8_t)(v >> 8)); out.push_back((uint8_t)v);
}
uint32_t crc32_bytes(const uint8_t* p, size_t n) {
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < n; ++i) {
        crc ^= p[i];
        for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ (0xedb88320u & (uint32_t)(0u - (crc & 1u)));
    }
    return crc ^ 0xffffffffu;
}
void png_chunk(std::vector<uint8_t>& out, const char type[4], const std::vector<uint8_t>& data) {
    put_be32(out, (uint32_t)data.size());
    const size_t begin = out.size();
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), data.begin(), data.end());
    put_be32(out, crc32_bytes(out.data() + begin, out.size() - begin));
}
bool save_rgba_png(const std::string& path, int width, int height, const uint8_t* rgba) {
    if (width <= 0 || height <= 0 || !rgba) return false;
    std::vector<uint8_t> raw;
    raw.reserve((size_t)height * ((size_t)width * 3 + 1));
    for (int y = 0; y < height; ++y) {
        raw.push_back(0);
        for (int x = 0; x < width; ++x) {
            const uint8_t* px = rgba + ((size_t)y * width + x) * 4;
            raw.push_back(px[0]); raw.push_back(px[1]); raw.push_back(px[2]);
        }
    }
    std::vector<uint8_t> z = {0x78, 0x01};
    size_t pos = 0;
    while (pos < raw.size()) {
        const size_t n = std::min<size_t>(65535, raw.size() - pos);
        z.push_back(pos + n == raw.size() ? 1 : 0);
        z.push_back((uint8_t)n); z.push_back((uint8_t)(n >> 8));
        z.push_back((uint8_t)~n); z.push_back((uint8_t)(~n >> 8));
        z.insert(z.end(), raw.begin() + pos, raw.begin() + pos + n);
        pos += n;
    }
    uint32_t a = 1, b = 0;
    for (uint8_t c : raw) { a = (a + c) % 65521; b = (b + a) % 65521; }
    put_be32(z, (b << 16) | a);
    std::vector<uint8_t> out = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
    std::vector<uint8_t> ihdr;
    put_be32(ihdr, (uint32_t)width); put_be32(ihdr, (uint32_t)height);
    ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0});
    png_chunk(out, "IHDR", ihdr);
    png_chunk(out, "IDAT", z);
    png_chunk(out, "IEND", {});
    return vgemu::write_file_utf8(path, out.data(), out.size());
}
uint32_t frame_hash(const vgemu::Frame& f) {
    uint32_t h = 2166136261u;
    for (uint8_t c : f.rgba) { h ^= c; h *= 16777619u; }
    return h;
}
uint32_t rd32le(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

// Read one archive member directly from disk (for format self-tests only).
bool read_arc_member(const std::string& arc_path, const std::string& want_name, std::vector<uint8_t>& out) {
    std::vector<uint8_t> all;
    if (!vgemu::read_file_utf8(arc_path, all)) return false;
    if (all.size() < 16) return false;
    uint32_t idx = rd32le(all.data() + 4);
    if ((uint64_t)16 + idx > all.size()) return false;
    vgemu::AdvhdArcInfo info;
    if (!vgemu::advhd_arc_parse(all.data(), all.size(), all.size(), info)) return false;
    for (const auto& e : info.entries) {
        if (e.name == want_name) {
            out.assign(all.begin() + e.offset, all.begin() + e.offset + e.size);
            return true;
        }
    }
    return false;
}

std::wstring widen_utf8(const std::string& s) {
#ifdef _WIN32
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    if (n <= 1) return {};
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
    w.resize((size_t)n - 1);
    return w;
#else
    return std::wstring(s.begin(), s.end());
#endif
}

vgemu::SoftGlyphRaster make_unicode_glyph_raster(const std::wstring& preferred_face = L"") {
#ifdef _WIN32
    struct GdiState {
        HDC dc = nullptr;
        HFONT font = nullptr;
        HBITMAP bmp = nullptr;
        void* bits = nullptr;
        int size = -1, w = 0, h = 0;
    };
    static GdiState st;
    return [preferred_face](uint32_t cp, int size, vgemu::SoftGlyph& out) -> bool {
        if (cp == 0 || cp > 0xFFFF) return false;
        if (!st.dc) st.dc = CreateCompatibleDC(nullptr);
        if (st.size != size || !st.bmp) {
            if (st.bmp) { DeleteObject(st.bmp); st.bmp = nullptr; }
            if (st.font) { DeleteObject(st.font); st.font = nullptr; }
            std::vector<std::wstring> faces;
            if (!preferred_face.empty()) faces.push_back(preferred_face);
            for (const wchar_t* f : {(const wchar_t*)L"Microsoft YaHei", (const wchar_t*)L"SimHei",
                                     (const wchar_t*)L"MS Gothic", (const wchar_t*)L"SimSun"})
                faces.push_back(f);
            for (const auto& face : faces) {
                st.font = CreateFontW(-size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                      OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                      DEFAULT_PITCH, face.c_str());
                if (st.font) break;
            }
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
        }
        if (!st.bmp) return false;
        wchar_t wc[2] = {(wchar_t)cp, 0};
        HGDIOBJ oldbmp = SelectObject(st.dc, st.bmp);
        HGDIOBJ oldfont = SelectObject(st.dc, st.font);
        RECT rc = {0, 0, st.w, st.h};
        HBRUSH black = (HBRUSH)GetStockObject(BLACK_BRUSH);
        FillRect(st.dc, &rc, black);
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
#else
    return vgemu::SoftGlyphRaster();
#endif
}

std::string hex8(uint8_t v) {
    char b[8];
    std::snprintf(b, sizeof(b), "%02x", (unsigned)v);
    return b;
}

int run_selftest(const std::string& root) {
    int pass = 0, fail = 0;
    auto report = [&](const char* name, bool ok, const std::string& detail) {
        std::printf("ADVHD_SELFTEST %-22s %s %s\n", name, ok ? "PASS" : "FAIL", detail.c_str());
        if (ok) ++pass; else ++fail;
    };
    // 1) ROR2 involution on synthetic bytes
    {
        std::vector<uint8_t> in = {0x01, 0x80, 0xff, 0x7e, 0x00, 0x39};
        std::vector<uint8_t> a, b;
        vgemu::advhd_ror2(in.data(), in.size(), a);
        b = a;
        for (int k = 0; k < 3; ++k) { std::vector<uint8_t> t; vgemu::advhd_ror2(b.data(), b.size(), t); b.swap(t); }
        report("ror2_roundtrip", a != in && b == in, "len=6");
    }
    // 2) ARC parse on Script.arc + zh-CN patch arcs
    vgemu::AdvhdArcInfo script_info;
    {
        std::vector<uint8_t> bytes;
        bool ok = vgemu::read_file_utf8(root + "/Script.arc", bytes);
        std::string err;
        bool parsed = ok && vgemu::advhd_arc_parse(bytes.data(), bytes.size(), bytes.size(), script_info, &err);
        report("arc_script", parsed && script_info.entries.size() == 14,
               "entries=" + std::to_string(script_info.entries.size()) + (parsed ? "" : " err=" + err));
    }
    {
        std::vector<uint8_t> bytes;
        bool ok = vgemu::read_file_utf8(root + "/zh-CN/RIO1.arc", bytes);
        vgemu::AdvhdArcInfo info;
        std::string err;
        bool parsed = ok && vgemu::advhd_arc_parse(bytes.data(), bytes.size(), bytes.size(), info, &err);
        report("arc_patch_rio1", parsed && info.entries.size() == 45, "entries=" + std::to_string(info.entries.size()));
    }
    // 3) WS2 decode of key scripts
    {
        struct Case { const char* arc; const char* name; int expect_ins; uint32_t expect_trailer; };
        Case cases[] = {
            {"Rio.arc", "start.ws2", 12, 0}, {"Rio.arc", "mainmenu.ws2", 33, 0}, {"Rio.arc", "FlagInit.ws2", 3, 0},
            {"Rio.arc", "title.ws2", 6, 0}, {"Rio1.arc", "s0_01.ws2", 469, 0xd1}, {"Rio1.arc", "s0_02.ws2", 451, 9},
        };
        for (const auto& c : cases) {
            std::vector<uint8_t> raw;
            bool got = read_arc_member(root + "/" + c.arc, c.name, raw);
            vgemu::AdvhdProgram prog;
            std::string err;
            bool ok = got && vgemu::advhd_ws2_decode(raw.data(), raw.size(), prog, &err);
            bool match = ok && (int)prog.ins.size() == c.expect_ins && prog.trailer == c.expect_trailer;
            char tbuf[64];
            std::snprintf(tbuf, sizeof(tbuf), " trailer=0x%x", (unsigned)prog.trailer);
            report((std::string("ws2_") + c.name).substr(0, 22).c_str(), match,
                   "ins=" + std::to_string(prog.ins.size()) + tbuf + (ok ? "" : " err=" + prog.error));
        }
    }
    // 4) PNA parse (Sys_Dialog.pna canvas 1280x190)
    {
        std::vector<uint8_t> raw;
        bool got = read_arc_member(root + "/SysGraphic.arc", "Sys_Dialog.pna", raw);
        vgemu::AdvhdPna pna;
        std::string err;
        bool ok = got && vgemu::advhd_pna_parse(raw.data(), raw.size(), pna, &err);
        report("pna_sys_dialog", ok && pna.canvas_w == 1280 && pna.canvas_h == 190 && pna.parts.size() == 75,
               "canvas=" + std::to_string(pna.canvas_w) + "x" + std::to_string(pna.canvas_h) + " parts=" +
                   std::to_string(pna.parts.size()));
    }
    // 5) zh-CN .lng parse (UTF-16LE XOR container) + strict slot equation
    {
        std::vector<uint8_t> raw;
        bool got = read_arc_member(root + "/zh-CN/RIO1.arc", "s0_01.lng", raw);
        vgemu::AdvhdLng lng;
        std::string err;
        bool ok = got && vgemu::advhd_lng_parse(raw.data(), raw.size(), lng, &err);
        bool zh = !lng.texts.empty() && lng.texts[0].find("\xE9\x99\xA4\xE7\x81\xB5") != std::string::npos;  // "除灵"
        report("lng_s0_01", ok && lng.count == 71 && lng.xor_key == 0xE4 && lng.texts.size() == 71 && zh,
               "count=" + std::to_string(lng.count) + " key=0x" + hex8(lng.xor_key) + " texts=" +
                   std::to_string(lng.texts.size()) + " zh_first=" + (zh ? "yes" : "no"));
    }
    {
        // Strict equation for all 45 scripts: lng.count == 0x14 count + sum(0x0F entries).
        std::vector<uint8_t> lng_arc, ws2_arc;
        bool ok1 = vgemu::read_file_utf8(root + "/zh-CN/RIO1.arc", lng_arc);
        bool ok2 = vgemu::read_file_utf8(root + "/Rio1.arc", ws2_arc);
        vgemu::AdvhdArcInfo li, wi;
        bool ok = ok1 && ok2 && vgemu::advhd_arc_parse(lng_arc.data(), lng_arc.size(), lng_arc.size(), li) &&
                  vgemu::advhd_arc_parse(ws2_arc.data(), ws2_arc.size(), ws2_arc.size(), wi);
        int match = 0, total = 0, key_ok = 0;
        if (ok) {
            for (const auto& le : li.entries) {
                if (le.name.size() < 5 || le.name.substr(le.name.size() - 4) != ".lng") continue;
                std::string want = le.name.substr(0, le.name.size() - 4) + ".ws2";
                const vgemu::AdvhdArcEntry* we = nullptr;
                for (const auto& e : wi.entries) if (e.name == want) { we = &e; break; }
                if (!we) continue;
                ++total;
                vgemu::AdvhdLng lng;
                vgemu::AdvhdProgram prog;
                bool a = vgemu::advhd_lng_parse(lng_arc.data() + le.offset, le.size, lng);
                bool b = vgemu::advhd_ws2_decode(ws2_arc.data() + we->offset, we->size, prog);
                if (a && b && (int)lng.count == prog.slot_count) ++match;
                if (a && (int)lng.xor_key == 0xE4) ++key_ok;
            }
        }
        report("lng_slot_equation", ok && total == 45 && match == 45 && key_ok == 45,
               "match=" + std::to_string(match) + "/" + std::to_string(total) + " key_e4=" + std::to_string(key_ok));
    }
    // 5b) zh-CN PTF font decode (LZSS + XOR key) -> OpenType OTTO
    {
        std::vector<uint8_t> raw;
        bool got = read_arc_member(root + "/zh-CN/Fonts.arc", "NotoSansCJKsc-Regular.PTF", raw);
        std::vector<uint8_t> font;
        uint32_t decl = 0;
        std::string perr;
        bool ok = got && vgemu::advhd_ptf_decode(raw.data(), raw.size(), 0xE4, font, &decl, &perr);
        std::string magic = ok && font.size() >= 4 ? std::string((const char*)font.data(), 4) : std::string();
        std::string family = ok ? vgemu::advhd_sfnt_family_name(font.data(), font.size()) : std::string();
        report("ptf_font_decode", ok && magic == "OTTO" && font.size() == decl && !family.empty(),
               "raw=" + std::to_string(raw.size()) + " decoded=" + std::to_string(font.size()) + " magic=" + magic +
                   " family=[" + family + "]");
    }
    // 6) NameTable.txt UTF-16LE decode
    {
        std::vector<uint8_t> raw;
        bool got = read_arc_member(root + "/zh-CN/Rio.arc", "NameTable.txt", raw);
        std::string text = vgemu::advhd_utf16le_to_utf8(raw.data(), raw.size());
        bool has = text.find("%LF") != std::string::npos && text.find("\t") != std::string::npos;
        report("name_table", got && has, "bytes=" + std::to_string(raw.size()) + " chars=" + std::to_string(text.size()));
    }
    // 7) CP932 decode
    {
        std::string utf8 = vgemu::advhd_cp932_to_utf8(std::string("\x8F\x9C\x97\xEC", 4));
        report("cp932_decode", utf8 == "\xE9\x99\xA4\xE9\x9C\x8A", "bytes=4");
    }
    // 8) CCST-family native save ring parser (synthetic chain, per-game magic)
    {
        auto put_u32 = [](std::vector<uint8_t>& v, uint32_t x) {
            v.push_back((uint8_t)x); v.push_back((uint8_t)(x >> 8)); v.push_back((uint8_t)(x >> 16));
            v.push_back((uint8_t)(x >> 24));
        };
        auto put_u16 = [](std::vector<uint8_t>& v, uint16_t x) {
            v.push_back((uint8_t)x); v.push_back((uint8_t)(x >> 8));
        };
        auto add_block = [&](std::vector<uint8_t>& v, const char* magic, uint32_t tick, const std::u16string& text) {
            v.insert(v.end(), magic, magic + 4);
            put_u32(v, tick);
            for (int k = 0; k < 12; ++k) v.push_back(0);
            put_u32(v, (uint32_t)text.size());
            for (char16_t c : text) put_u16(v, (uint16_t)c);
            // tiny object graph: UTF-16LE "S0_23A" behind a non-aligned length byte
            const char16_t* scene = u"S0_23A";
            for (int k = 0; k < 3; ++k) v.push_back(k == 0 ? 0 : 0x40);
            for (const char16_t* p = scene; *p; ++p) put_u16(v, (uint16_t)*p);
            v.push_back(0); v.push_back(0);
        };
        std::vector<uint8_t> blob;
        // physical order: block0 newest(tick 30), block1 oldest(10), block2(20) -> ring 1,2,0 monotonic
        add_block(blob, "CCST", 30, u"三");
        add_block(blob, "CCST", 10, u"一");
        add_block(blob, "CCST", 20, u"二");
        vgemu::AdvhdCcstSave sv;
        std::string cerr;
        bool ok = vgemu::advhd_ccst_parse(blob.data(), blob.size(), sv, &cerr);
        bool pass_ok = ok && sv.magic == "CCST" && sv.blocks.size() == 3 && sv.ring_monotonic && sv.ring_breaks == 0 &&
                       sv.header_zero_blocks == 3 && sv.distinct_texts == 3 && sv.latest_tick == 30 &&
                       sv.latest_text == "\xE4\xB8\x89" && sv.latest_scene == "S0_23A";
        report("ccst_chain_read", pass_ok,
               "blocks=" + std::to_string(sv.blocks.size()) + " monotonic=" + (sv.ring_monotonic ? "1" : "0") +
                   " distinct=" + std::to_string(sv.distinct_texts) + " latest_tick=" + std::to_string(sv.latest_tick) +
                   " scene=[" + sv.latest_scene + "]" + (ok ? "" : " err=" + cerr));
    }
    // 9) R12: CCST write-back: build ring -> write -> parse -> compare.
    {
        vgemu::AdvhdCcstSave src;
        src.ok = true;
        src.magic = "CCST";
        // physical order: block0 newest (tick 30, "三"), block1 oldest (tick 10, "一"), block2 (tick 20, "二")
        vgemu::AdvhdCcstBlock b0, b1, b2;
        b0.tick = 30; b0.text = "\xE4\xB8\x89"; b0.header_zero = true;
        b1.tick = 10; b1.text = "\xE4\xB8\x80"; b1.header_zero = true;
        b2.tick = 20; b2.text = "\xE4\xBA\x8C"; b2.header_zero = true;
        src.blocks = {b0, b1, b2};
        std::vector<uint8_t> wblob;
        std::string werr;
        bool wok = vgemu::advhd_ccst_write(src, "CCST", "S0_23A", wblob, &werr);
        vgemu::AdvhdCcstSave wsv;
        std::string perr;
        bool pok = wok && vgemu::advhd_ccst_parse(wblob.data(), wblob.size(), wsv, &perr);
        bool match = pok && wsv.magic == "CCST" && wsv.blocks.size() == 3 && wsv.ring_monotonic && wsv.ring_breaks == 0 &&
                     wsv.header_zero_blocks == 3 && wsv.distinct_texts == 3 && wsv.latest_tick == 30 &&
                     wsv.latest_text == "\xE4\xB8\x89" && wsv.latest_scene == "S0_23A";
        report("ccst_chain_write", match,
               "bytes=" + std::to_string(wblob.size()) + " blocks=" + std::to_string(wsv.blocks.size()) +
                   " monotonic=" + (wsv.ring_monotonic ? "1" : "0") + " distinct=" + std::to_string(wsv.distinct_texts) +
                   " latest_tick=" + std::to_string(wsv.latest_tick) + " scene=[" + wsv.latest_scene + "]" +
                   (wok ? "" : " werr=" + werr) + (pok ? "" : " perr=" + perr));
        // 10) R12: ring append (write-back of a loaded ring): new newest state prepended to history.
        std::vector<uint8_t> ring2;
        std::string e2;
        vgemu::AdvhdCcstSave r2;
        bool a1 = pok && vgemu::advhd_ccst_ring_append(wsv, "\xE5\x9B\x9B", 40, "S0_24B", 0, ring2, &e2);
        std::string pe2;
        bool p2ok = a1 && vgemu::advhd_ccst_parse(ring2.data(), ring2.size(), r2, &pe2);
        bool ok2 = p2ok && r2.magic == "CCST" && r2.blocks.size() == 4 && r2.ring_monotonic && r2.ring_breaks == 0 &&
                   r2.header_zero_blocks == 4 && r2.distinct_texts == 4 && r2.latest_tick == 40 &&
                   r2.latest_text == "\xE5\x9B\x9B" && r2.latest_scene == "S0_24B" &&
                   r2.blocks[1].tick == 10 && r2.blocks[2].tick == 20 && r2.blocks[3].tick == 30 &&
                   r2.blocks[3].text == "\xE4\xB8\x89";
        report("ccst_ring_append", ok2,
               "blocks=" + std::to_string(r2.blocks.size()) + " monotonic=" + (r2.ring_monotonic ? "1" : "0") +
                   " latest_tick=" + std::to_string(r2.latest_tick) + " latest=[" + r2.latest_text + "] scene=[" +
                   r2.latest_scene + "] hist_tick=" + std::to_string(r2.blocks.size() > 1 ? r2.blocks[1].tick : 0) +
                   (a1 ? "" : " err=" + e2) + (p2ok ? "" : " perr=" + pe2));
        // 11) R12: ring history is trimmed to max_blocks (newest always kept).
        std::vector<uint8_t> ring3;
        std::string e3;
        vgemu::AdvhdCcstSave r3;
        bool t1 = p2ok && vgemu::advhd_ccst_ring_append(r2, "\xE4\xBA\x94", 50, "S0_25C", 3, ring3, &e3);
        std::string pe3;
        bool t3ok = t1 && vgemu::advhd_ccst_parse(ring3.data(), ring3.size(), r3, &pe3);
        bool ok3 = t3ok && r3.blocks.size() == 3 && r3.ring_monotonic && r3.latest_tick == 50 &&
                   r3.latest_text == "\xE4\xBA\x94" && r3.latest_scene == "S0_25C" && r3.blocks[1].tick == 30 &&
                   r3.blocks[2].tick == 40;
        report("ccst_ring_trim", ok3,
               "blocks=" + std::to_string(r3.blocks.size()) + " monotonic=" + (r3.ring_monotonic ? "1" : "0") +
                   " latest_tick=" + std::to_string(r3.latest_tick) + " scene=[" + r3.latest_scene + "]" +
                   (t1 ? "" : " err=" + e3) + (t3ok ? "" : " perr=" + pe3));
    }
    std::printf("ADVHD_SELFTEST_SUMMARY pass=%d fail=%d\n", pass, fail);
    return fail ? 1 : 0;
}

}  // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** wargv) {
    std::vector<std::string> args;
    for (int i = 0; i < argc; ++i) {
        int n = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0, nullptr, nullptr);
        std::string s((size_t)n, '\0');
        WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, s.data(), n, nullptr, nullptr);
        s.resize((size_t)n - 1);
        args.push_back(std::move(s));
    }
    std::vector<char*> argv;
    for (auto& s : args) argv.push_back(s.data());
    argc = (int)argv.size();
#else
int main(int argc, char** argv) {
#endif
    std::string root, dump_prefix, out_dir, start_scene, dump_ptf, dump_lng, save_file, load_file;
    std::string savedir, native_savedir, ccst_file, keys_spec, clicks_spec, dump_history;
    std::string ccst_write, ccst_magic, ccst_text, ccst_scene, save_ccst;
    int ccst_tick = 30;
    int frames = 1200, auto_click = 0, save_at = 0, load_at = 0, auto_choice = -1;
    std::vector<int> shots, click_frames;
    struct KeyEv { int frame; int key; };
    struct ClickEv { int frame; int x; int y; };
    std::vector<KeyEv> key_events;
    std::vector<ClickEv> click_events;
    bool selftest = false, patch_report = false, quiet_log = false, no_glyph = false;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string(); };
        if (a == "--frames") frames = std::atoi(next().c_str());
        else if (a == "--auto-click") auto_click = std::atoi(next().c_str());
        else if (a == "--auto-choice") auto_choice = std::atoi(next().c_str());
        else if (a == "--start") start_scene = next();
        else if (a == "--dump-prefix") dump_prefix = next();
        else if (a == "--out-dir") out_dir = next();
        else if (a == "--dump-ptf") dump_ptf = next();
        else if (a == "--dump-lng-texts") dump_lng = next();
        else if (a == "--save-file") save_file = next();
        else if (a == "--save-at") save_at = std::atoi(next().c_str());
        else if (a == "--load-file") load_file = next();
        else if (a == "--load-at") load_at = std::atoi(next().c_str());
        else if (a == "--savedir") savedir = next();
        else if (a == "--native-savedir") native_savedir = next();
        else if (a == "--ccst") ccst_file = next();
        else if (a == "--ccst-write") ccst_write = next();
        else if (a == "--ccst-magic") ccst_magic = next();
        else if (a == "--ccst-text") ccst_text = next();
        else if (a == "--ccst-scene") ccst_scene = next();
        else if (a == "--ccst-tick") ccst_tick = std::atoi(next().c_str());
        else if (a == "--save-ccst") save_ccst = next();
        else if (a == "--dump-history") dump_history = next();
        else if (a == "--keys") keys_spec = next();
        else if (a == "--clicks") clicks_spec = next();
        else if (a == "--selftest") selftest = true;
        else if (a == "--patch-report") patch_report = true;
        else if (a == "--quiet-log") quiet_log = true;
        else if (a == "--no-glyph") no_glyph = true;
        else if (a == "--shots" || a == "--click-frames") {
            bool clicks = a == "--click-frames";
            std::string s = next();
            size_t p = 0;
            while (p < s.size()) {
                size_t c = s.find(',', p);
                std::string item = s.substr(p, c == std::string::npos ? std::string::npos : c - p);
                if (!item.empty()) (clicks ? click_frames : shots).push_back(std::atoi(item.c_str()));
                if (c == std::string::npos) break;
                p = c + 1;
            }
        } else if (a == "--click-range") {
            // --click-range first,last,step  (deterministic confirm clicks)
            std::string s = next();
            int first = 0, last = 0, stepn = 1;
            if (std::sscanf(s.c_str(), "%d,%d,%d", &first, &last, &stepn) == 3 && stepn > 0) {
                for (int k = first; k <= last; k += stepn) click_frames.push_back(k);
            }
        } else if (a == "--help" || a == "-h") {
            std::printf("usage: harness_advhd <game_dir> [--frames N] [--auto-click K] [--auto-choice N] [--click-frames f1,f2] [--click-range a,b,s] [--start SCENE] [--shots f1,f2]\n"
                        "       [--dump-prefix P] [--out-dir DIR] [--selftest] [--patch-report] [--dump-ptf FILE] [--dump-lng-texts FILE] [--no-glyph] [--quiet-log]\n"
                        "       [--savedir DIR] [--native-savedir DIR] [--ccst FILE] [--keys f:key,...] [--clicks f:x:y,...]\n");
            return 0;
        } else if (root.empty()) root = a;
    }
    if (ccst_file.empty() && ccst_write.empty()) {
        // (--ccst / --ccst-write modes do not need a game dir)
    } else if (root.empty()) {
        root = ".";
    }
    if (root.empty()) {
        std::fprintf(stderr, "usage: harness_advhd <game_dir> [options]\n");
        return 2;
    }
    if (!keys_spec.empty()) {
        size_t p = 0;
        while (p < keys_spec.size()) {
            size_t c = keys_spec.find(',', p);
            std::string item = keys_spec.substr(p, c == std::string::npos ? std::string::npos : c - p);
            int f = 0, k = 0;
            if (std::sscanf(item.c_str(), "%d:%d", &f, &k) == 2) key_events.push_back({f, k});
            if (c == std::string::npos) break;
            p = c + 1;
        }
    }
    if (!clicks_spec.empty()) {
        size_t p = 0;
        while (p < clicks_spec.size()) {
            size_t c = clicks_spec.find(',', p);
            std::string item = clicks_spec.substr(p, c == std::string::npos ? std::string::npos : c - p);
            int f = 0, x = 0, y = 0;
            if (std::sscanf(item.c_str(), "%d:%d:%d", &f, &x, &y) == 3) click_events.push_back({f, x, y});
            if (c == std::string::npos) break;
            p = c + 1;
        }
    }
    if (!ccst_file.empty()) {
        std::vector<uint8_t> bytes;
        vgemu::AdvhdCcstSave sv;
        std::string cerr;
        bool got = vgemu::read_file_utf8(ccst_file, bytes);
        bool ok = got && vgemu::advhd_ccst_parse(bytes.data(), bytes.size(), sv, &cerr);
        std::string tokens;
        for (const auto& t : sv.latest_scene_tokens) tokens += (tokens.empty() ? "" : ",") + t;
        std::string err_suffix = got ? (ok ? std::string() : (" err=" + cerr)) : std::string(" READ_FAIL");
        std::printf("CCST_PARSE ok=%d magic=%s blocks=%zu ring_monotonic=%d ring_breaks=%d header_zero=%d/%zu distinct_texts=%d "
                    "latest_tick=%u latest_scene=[%s] scene_tokens=[%s] latest_text=[%s]%s\n",
                    ok ? 1 : 0, sv.magic.c_str(), sv.blocks.size(), sv.ring_monotonic ? 1 : 0, sv.ring_breaks,
                    sv.header_zero_blocks, sv.blocks.size(), sv.distinct_texts, sv.latest_tick, sv.latest_scene.c_str(),
                    tokens.c_str(), sv.latest_text.c_str(), err_suffix.c_str());
        return ok ? 0 : 1;
    }
    if (!ccst_write.empty()) {
        // R12: CCST-family write-back (standalone): build a 3-state ring
        // (newest tick, oldest tick-20, mid tick-10), write it to disk and
        // verify by re-parsing the bytes exactly like --ccst does.
        std::string magic = ccst_magic.empty() ? std::string("CCST") : ccst_magic;
        std::string text = ccst_text.empty() ? std::string("CCST写回测试") : ccst_text;
        std::string scene = ccst_scene.empty() ? std::string("S0_23A") : ccst_scene;
        uint32_t tick = ccst_tick > 0 ? (uint32_t)ccst_tick : 30u;
        vgemu::AdvhdCcstSave sv;
        sv.ok = true;
        sv.magic = magic;
        vgemu::AdvhdCcstBlock newest, oldest, mid;
        newest.tick = tick; newest.text = text; newest.header_zero = true;
        oldest.tick = tick >= 20 ? tick - 20 : 0; oldest.text = "old\xE4\xB8\x80"; oldest.header_zero = true;
        mid.tick = tick >= 10 ? tick - 10 : 0; mid.text = "mid\xE4\xBA\x8C"; mid.header_zero = true;
        sv.blocks = {newest, oldest, mid};
        std::vector<uint8_t> wb;
        std::string werr;
        bool wok = vgemu::advhd_ccst_write(sv, magic, scene, wb, &werr);
        bool fok = wok && vgemu::write_file_utf8(ccst_write, wb.data(), wb.size());
        std::vector<uint8_t> rd;
        vgemu::AdvhdCcstSave back;
        std::string perr;
        bool rok = vgemu::read_file_utf8(ccst_write, rd) && vgemu::advhd_ccst_parse(rd.data(), rd.size(), back, &perr);
        bool match = rok && back.magic == magic && back.blocks.size() == 3 && back.ring_monotonic && back.ring_breaks == 0 &&
                     back.header_zero_blocks == 3 && back.distinct_texts == 3 && back.latest_tick == tick &&
                     back.latest_text == text && back.latest_scene == scene;
        std::printf("CCST_WRITE ok=%d wrote=%d bytes=%zu magic=%s blocks=%zu monotonic=%d ring_breaks=%d latest_tick=%u "
                    "latest_scene=[%s] latest_text=[%s] path=%s%s%s\n",
                    match ? 1 : 0, fok ? 1 : 0, wb.size(), magic.c_str(), back.blocks.size(), back.ring_monotonic ? 1 : 0,
                    back.ring_breaks, back.latest_tick, back.latest_scene.c_str(), back.latest_text.c_str(),
                    ccst_write.c_str(), wok ? "" : (" werr=" + werr).c_str(), rok ? "" : (" perr=" + perr).c_str());
        return match ? 0 : 1;
    }
    std::string out_dir_local = out_dir;
    if (out_dir_local.empty()) out_dir_local = dump_prefix.empty() ? std::string(".") : dump_prefix;
    if (selftest) return run_selftest(root);

    vgemu::GameSource src = vgemu::make_dir_source(root);
    vgemu::AdvhdEngine eng;
    if (!savedir.empty()) eng.set_save_dir(savedir);
    if (!native_savedir.empty()) eng.set_native_save_dir(native_savedir);
    if (!no_glyph) eng.set_glyph_raster(make_unicode_glyph_raster());
    int probe = eng.probe(src);
    std::printf("PROBE=%d\n", probe);
    std::string err;
    if (!eng.start(src, &err)) {
        std::printf("START_FAIL %s\n", err.c_str());
        return 1;
    }
    std::printf("START_OK\n");
    // Consume the engine's resolved external font config (game_config FONT_FILE
    // when no game PTF exists) through the Windows GDI glyph raster.
    if (!no_glyph && !eng.external_font_path().empty()) {
#ifdef _WIN32
        std::wstring wpath = widen_utf8(eng.external_font_path());
        int added = AddFontResourceExW(wpath.c_str(), FR_PRIVATE, nullptr);
        std::vector<uint8_t> fbytes;
        std::string family = vgemu::read_file_utf8(eng.external_font_path(), fbytes)
                                 ? vgemu::advhd_sfnt_family_name(fbytes.data(), fbytes.size())
                                 : std::string();
        std::wstring wface = widen_utf8(family);
        eng.set_glyph_raster(make_unicode_glyph_raster(wface));
        std::printf("EXTERNAL_FONT_APPLIED added=%d family=[%s] path=%s\n", added, family.c_str(),
                    eng.external_font_path().c_str());
#endif
    }
    if (!dump_ptf.empty()) {
        std::vector<uint8_t> font;
        std::string info;
        bool ok = eng.debug_decode_ptf(font, &info);
        bool wr = ok && vgemu::write_file_utf8(dump_ptf, font.data(), font.size());
        std::printf("PTF_DUMP ok=%d wrote=%d %s path=%s\n", ok ? 1 : 0, wr ? 1 : 0, info.c_str(), dump_ptf.c_str());
    }
    if (!dump_lng.empty()) {
        std::vector<uint8_t> raw;
        vgemu::AdvhdLng lng;
        bool got = read_arc_member(root + "/zh-CN/RIO1.arc", "s0_01.lng", raw);
        bool ok = got && vgemu::advhd_lng_parse(raw.data(), raw.size(), lng);
        std::string text;
        for (size_t i = 0; i < lng.texts.size(); ++i) {
            text += "[" + std::to_string(i) + "] " + lng.texts[i] + "\n";
        }
        bool wr = ok && vgemu::write_file_utf8(dump_lng, text.data(), text.size());
        std::printf("LNG_DUMP ok=%d wrote=%d count=%u key=0x%02x path=%s\n", ok ? 1 : 0, wr ? 1 : 0, lng.count,
                    (unsigned)lng.xor_key, dump_lng.c_str());
    }
    if (!start_scene.empty()) {
        eng.debug_start_story(start_scene);
        std::printf("DEBUG_START=%s\n", start_scene.c_str());
    }
    if (auto_click > 0) eng.debug_set_auto_click(auto_click);
    if (auto_choice >= 0) eng.debug_set_auto_choice(auto_choice);

    std::vector<int> shot_hashes;
    int steps_with_audio = 0, audio_peak = 0;
    uint32_t prev_hash = 0;
    int distinct_frames = 0;
    bool exited = false;
    for (int f = 1; f <= frames; ++f) {
        vgemu::Frame frame;
        vgemu::AudioChunk audio;
        if (load_at > 0 && f == load_at && !load_file.empty()) {
            bool lok = eng.debug_load_state(load_file);
            std::printf("LOAD frame=%d ok=%d scene=%s pc=%u messages_shown=%d speaker=[%s] text=[%s]\n", f, lok ? 1 : 0,
                        eng.scene().c_str(), (unsigned)eng.pc(), eng.messages_shown(), eng.speaker().c_str(),
                        eng.message_text().c_str());
        }
        if (std::find(click_frames.begin(), click_frames.end(), f) != click_frames.end()) eng.debug_click();
        for (const auto& ev : key_events) {
            if (ev.frame == f) {
                eng.input(ev.key, true);
                eng.input(ev.key, false);
            }
        }
        for (const auto& ev : click_events) {
            if (ev.frame == f) {
                eng.set_pointer(ev.x, ev.y);
                eng.input(0, true);
                eng.input(0, false);
            }
        }
        bool rc = eng.step(frame, audio);
        if (save_at > 0 && f == save_at && !save_file.empty()) {
            bool sok = eng.debug_save_state(save_file);
            std::printf("SAVE frame=%d ok=%d file=%s scene=%s pc=%u messages_shown=%d speaker=[%s] text=[%s]\n", f, sok ? 1 : 0,
                        save_file.c_str(), eng.scene().c_str(), (unsigned)eng.pc(), eng.messages_shown(), eng.speaker().c_str(),
                        eng.message_text().c_str());
        }
        uint32_t h = frame.rgba.empty() ? 0 : frame_hash(frame);
        if (h != prev_hash) { ++distinct_frames; prev_hash = h; }
        if (!audio.pcm.empty()) {
            int pk = 0;
            for (int16_t s : audio.pcm) { int v = s < 0 ? -s : s; if (v > pk) pk = v; }
            if (pk > 0) { ++steps_with_audio; if (pk > audio_peak) audio_peak = pk; }
        }
        for (int s : shots) {
            if (s == f) {
                std::string path = (dump_prefix.empty() ? ("shot_" + std::to_string(f)) : dump_prefix + "_" + std::to_string(f)) + ".png";
                bool ok = save_rgba_png(path, frame.width, frame.height, frame.rgba.data());
                std::printf("SHOT frame=%d path=%s %s hash=%08x\n", f, path.c_str(), ok ? "SAVED" : "FAIL", h);
            }
        }
        if (!rc) { exited = true; std::printf("EXITED frame=%d\n", f); break; }
    }
    if (!save_ccst.empty()) {
        // R12: engine-driven CCST write-back: persist the current state as a
        // native-format block (newest) and, when the file already holds a
        // valid ring, keep its history (ring append + trim to 8 blocks).
        std::string magic = ccst_magic.empty() ? std::string("CCST") : ccst_magic;
        std::string text = !eng.message_text().empty() ? eng.message_text()
                          : !eng.last_text_log().empty() ? eng.last_text_log()
                                                          : std::string("VGEmu save");
        std::string scene = eng.scene().empty() ? std::string("S0_01") : eng.scene();
        uint32_t tick = (uint32_t)(eng.frame_no() > 0 ? eng.frame_no() : 1);
        std::vector<uint8_t> old_bytes, wb;
        vgemu::AdvhdCcstSave old_sv;
        bool have_old = false;
        if (vgemu::read_file_utf8(save_ccst, old_bytes) && old_bytes.size() >= 0x1A) {
            vgemu::advhd_ccst_parse(old_bytes.data(), old_bytes.size(), old_sv);
            have_old = old_sv.ok;
        }
        if (have_old && old_sv.magic == magic) {
            if (old_sv.latest_tick >= tick) tick = old_sv.latest_tick + 1;
            if (old_sv.latest_text == text && old_sv.latest_scene == scene) {
                std::string t2 = text + " ";
                std::vector<uint8_t> probe;
                if (vgemu::advhd_ccst_ring_append(old_sv, t2, tick, scene, 8, probe)) text = t2;
            }
        }
        std::string werr;
        bool wok = false;
        if (have_old && old_sv.magic == magic) {
            wok = vgemu::advhd_ccst_ring_append(old_sv, text, tick, scene, 8, wb, &werr);
        } else {
            vgemu::AdvhdCcstSave sv;
            sv.ok = true;
            sv.magic = magic;
            vgemu::AdvhdCcstBlock b;
            b.tick = tick; b.text = text; b.header_zero = true;
            sv.blocks.push_back(b);
            wok = vgemu::advhd_ccst_write(sv, magic, scene, wb, &werr);
        }
        bool fok = wok && vgemu::write_file_utf8(save_ccst, wb.data(), wb.size());
        std::vector<uint8_t> rd;
        vgemu::AdvhdCcstSave back;
        std::string perr;
        bool rok = vgemu::read_file_utf8(save_ccst, rd) && vgemu::advhd_ccst_parse(rd.data(), rd.size(), back, &perr);
        bool match = fok && rok && back.magic == magic && back.ring_monotonic && back.ring_breaks == 0 &&
                     back.latest_tick == tick && back.latest_text == text && back.latest_scene == scene;
        std::printf("SAVE_CCST ok=%d appended=%d wrote=%d bytes=%zu magic=%s blocks=%zu monotonic=%d ring_breaks=%d "
                    "latest_tick=%u latest_scene=[%s] latest_text=[%s] path=%s%s%s\n",
                    match ? 1 : 0, have_old && old_sv.magic == magic ? 1 : 0, fok ? 1 : 0, wb.size(), magic.c_str(),
                    back.blocks.size(), back.ring_monotonic ? 1 : 0, back.ring_breaks, back.latest_tick,
                    back.latest_scene.c_str(), back.latest_text.c_str(), save_ccst.c_str(),
                    wok ? "" : (" werr=" + werr).c_str(), rok ? "" : (" perr=" + perr).c_str());
    }
    const auto& st = eng.stats();
    std::printf("FRAMES=%d DISTINCT_FRAMES=%d EXITED=%d\n", frames, distinct_frames, exited ? 1 : 0);
    std::printf("FINAL phase=%d scene=%s pc=%u messages_shown=%d speaker=[%s] text=[%s]\n", (int)eng.phase(), eng.scene().c_str(),
                (unsigned)eng.pc(), eng.messages_shown(), eng.speaker().c_str(), eng.message_text().c_str());
    std::printf("STATS arcs=%d patch_arcs=%d arc_entries=%d patch_entries=%d ws2_decoded=%d ws2_failed=%d ws2_ins=%d\n",
                st.arcs, st.patch_arcs, st.arc_entries, st.patch_entries, st.ws2_decoded, st.ws2_failed, st.ws2_instructions);
    std::printf("STATS images_req=%d decoded=%d failed=%d pna_decoded=%d pna_failed=%d cg_changes=%d messages=%d transitions=%d\n",
                st.images_requested, st.images_decoded, st.images_failed, st.pna_decoded, st.pna_failed, st.cg_changes,
                st.messages, st.transitions);
    std::printf("STATS bgm_plays=%d se_plays=%d voice_plays=%d audio_decode_fail=%d\n", st.bgm_plays, st.se_plays,
                st.voice_plays, st.audio_decode_fail);
    std::printf("STATS_LNG key=0x%02x loaded_scenes=%d applied_0x14=%d applied_0x0f=%d ptf_decoded=%d ptf_font_bytes=%d\n",
                (unsigned)st.lng_xor_key, st.lng_loaded_scenes, st.lng_applied, st.lng_applied_choices, st.ptf_decoded,
                st.ptf_font_bytes);
    std::printf("AUDIO_HARNESS steps_with_audio=%d peak=%d\n", steps_with_audio, audio_peak);
    std::printf("PATCH lang_patch=%d name_table=%d name_table_applied=%d lng_files=%d lng_parsed=%d lng_entries=%d lng_key=0x%02x ptf_bytes=%d ptf_decoded=%d\n",
                eng.language_patch_active() ? 1 : 0, st.name_table_entries, st.name_table_applied, st.lng_files, st.lng_parsed,
                st.lng_messages_total, (unsigned)st.lng_xor_key, st.ptf_bytes, st.ptf_decoded);
    std::printf("TITLE_SELECTION=%d\n", eng.title_selection());
    std::printf("UI_STATE %s\n", eng.ui_state().c_str());
    std::printf("STATS_LEGACY active=%d txt=%d idx=%d pairs=%d matched=%d lines=%d msgs=%d names=%d choices=%d report=[%s]\n",
                eng.legacy_patch_active() ? 1 : 0, st.legacy_txt_files, st.legacy_idx_files, st.legacy_pairs,
                st.legacy_matched, st.legacy_lines, st.legacy_applied_messages, st.legacy_applied_names,
                st.legacy_applied_choices, eng.legacy_report().c_str());
    if (!dump_history.empty()) {
        const std::string& hist = eng.text_history();
        bool hw = vgemu::write_file_utf8(dump_history, hist.data(), hist.size());
        std::printf("HISTORY_DUMP wrote=%d bytes=%zu path=%s\n", hw ? 1 : 0, hist.size(), dump_history.c_str());
    }
    std::printf("STATS_NEW castoff_calls=%d castoff_resolved=%d castoff_unresolved=%d cfg_encoding=%s cfg_encoding_used=%d "
                "cfg_decode_failed=%d cfg_font_state=%d cfg_font_path=[%s] native_saves=%d native_blocks=%d gallery_cgs=%d "
                "save_dir=[%s] native_save_dir=[%s]\n",
                st.castoff_calls, st.castoff_resolved, st.castoff_unresolved,
                eng.game_config().text.has_encoding ? eng.game_config().text.encoding_name.c_str() : "auto",
                st.cfg_encoding_used, st.cfg_decode_failed, st.cfg_font_external, eng.external_font_path().c_str(),
                st.native_saves_parsed, st.native_blocks, st.gallery_cgs, eng.save_dir().c_str(), eng.native_save_dir().c_str());

    if (!out_dir.empty()) {
        vgemu::ensure_dir_utf8(out_dir);
        std::string log = eng.log_text();
        vgemu::write_file_utf8(out_dir + "/run.log", log.data(), log.size());
        eng.debug_dump_overlay_audit(out_dir);
    }
    if (patch_report) {
        std::string rep;
        eng.debug_patch_report(rep);
        std::printf("---- PATCH REPORT ----\n%s", rep.c_str());
        if (!out_dir.empty()) vgemu::write_file_utf8(out_dir + "/patch_report.txt", rep.data(), rep.size());
    }
    if (!quiet_log) {
        std::printf("---- LOG (tail) ----\n");
        const std::string& log = eng.log_text();
        size_t start = log.size() > 6000 ? log.size() - 6000 : 0;
        std::printf("%s", log.substr(start).c_str());
    }
    return 0;
}
