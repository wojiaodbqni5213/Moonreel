// Standalone Ren'Py harness (R7-11). Read-only: never writes into the game root.
// Usage:
//   harness_renpy --root <game_root> [--frames N] [--shot FRAME:PATH]... [--lang english|chinese]
//                 [--skip-splash] [--start] [--auto] [--advance N] [--choice K] [--hold N]
//                 [--says N | --all-says] [--probe-only] [--no-glyph] [--quiet]
//   harness_renpy --self-test
// Default root: D:/樱花电玩咖/Sakura Gamer
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "vgemu/engine.h"
#include "vgemu/fsutil.h"
#include "vgemu/renpy_engine.h"

#ifndef MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#endif
#include "../third_party/miniz.h"

using namespace vgemu;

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
std::wstring widen_utf8(const std::string& s) {
#ifdef _WIN32
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
#else
    (void)s;
    return {};
#endif
}
std::string utf8_truncate(const std::string& s, size_t max_bytes) {
    if (s.size() <= max_bytes) return s;
    size_t n = max_bytes;
    while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) --n;
    return s.substr(0, n) + "…";
}

// ---------------------------------------------------------------------------
// PNG writer (stored deflate blocks + adler32)
// ---------------------------------------------------------------------------
void put_be32(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back((uint8_t)(v >> 24));
    b.push_back((uint8_t)(v >> 16));
    b.push_back((uint8_t)(v >> 8));
    b.push_back((uint8_t)v);
}
uint32_t crc_step(uint32_t crc, const uint8_t* p, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        crc ^= p[i];
        for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(0 - (crc & 1)));
    }
    return crc;
}
void png_chunk(std::vector<uint8_t>& out, const char type[4], const uint8_t* data, size_t n) {
    put_be32(out, (uint32_t)n);
    size_t start = out.size();
    out.insert(out.end(), type, type + 4);
    if (n) out.insert(out.end(), data, data + n);
    put_be32(out, crc_step(0xffffffffu, out.data() + start, out.size() - start) ^ 0xffffffffu);
}
bool write_png(const std::string& path, const Frame& f) {
    if (f.width <= 0 || f.height <= 0 || f.rgba.size() < (size_t)f.width * (size_t)f.height * 4) return false;
    std::vector<uint8_t> raw;
    raw.reserve((size_t)f.height * ((size_t)f.width * 3 + 1));
    for (int y = 0; y < f.height; ++y) {
        raw.push_back(0);
        for (int x = 0; x < f.width; ++x) {
            const uint8_t* p = f.rgba.data() + ((size_t)y * f.width + x) * 4;
            raw.push_back(p[0]);
            raw.push_back(p[1]);
            raw.push_back(p[2]);
        }
    }
    std::vector<uint8_t> z = {0x78, 0x01};
    for (size_t pos = 0; pos < raw.size();) {
        const size_t n = std::min<size_t>(65535, raw.size() - pos);
        const bool last = pos + n == raw.size();
        z.push_back(last ? 1 : 0);
        z.push_back((uint8_t)n);
        z.push_back((uint8_t)(n >> 8));
        z.push_back((uint8_t)~n);
        z.push_back((uint8_t)(~n >> 8));
        z.insert(z.end(), raw.begin() + pos, raw.begin() + pos + n);
        pos += n;
    }
    uint32_t a = 1, b = 0;
    for (uint8_t c : raw) {
        a = (a + c) % 65521;
        b = (b + a) % 65521;
    }
    put_be32(z, (b << 16) | a);
    std::vector<uint8_t> out = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
    std::vector<uint8_t> ihdr;
    put_be32(ihdr, (uint32_t)f.width);
    put_be32(ihdr, (uint32_t)f.height);
    ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0});
    png_chunk(out, "IHDR", ihdr.data(), ihdr.size());
    png_chunk(out, "IDAT", z.data(), z.size());
    png_chunk(out, "IEND", nullptr, 0);
    return write_file_utf8(path, out.data(), out.size());
}

// ---------------------------------------------------------------------------
// GDI glyph raster (coverage alpha) with optional game_config font override.
// ---------------------------------------------------------------------------
#ifdef _WIN32
uint16_t rd16be(const uint8_t* p) { return (uint16_t)((p[0] << 8) | p[1]); }
uint32_t rd32be(const uint8_t* p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }

std::string font_family_from_file(const std::string& path) {
    std::vector<uint8_t> d;
    if (!read_file_utf8(path, d) || d.size() < 12) return {};
    uint16_t num_tables = rd16be(d.data() + 4);
    size_t name_off = 0, name_len = 0;
    for (uint16_t i = 0; i < num_tables; ++i) {
        size_t off = 12 + (size_t)i * 16;
        if (off + 16 > d.size()) break;
        if (std::memcmp(d.data() + off, "name", 4) == 0) {
            name_off = rd32be(d.data() + off + 8);
            name_len = rd32be(d.data() + off + 12);
            break;
        }
    }
    if (name_off == 0 || name_off + 6 > d.size()) return {};
    if (name_len > d.size() - name_off) name_len = d.size() - name_off;
    const uint8_t* nt = d.data() + name_off;
    uint16_t count = rd16be(nt + 2);
    uint16_t str_off = rd16be(nt + 4);
    std::string best_family, best_typo;
    for (uint16_t i = 0; i < count; ++i) {
        size_t rec = 6 + (size_t)i * 12;
        if (rec + 12 > name_len) break;
        uint16_t platform = rd16be(nt + rec);
        uint16_t name_id = rd16be(nt + rec + 6);
        uint16_t len = rd16be(nt + rec + 8);
        uint16_t off = rd16be(nt + rec + 10);
        if (name_id != 1 && name_id != 16) continue;
        if ((size_t)str_off + off + len > name_len && (size_t)str_off + off + len > d.size() - name_off) continue;
        std::string decoded;
        if (platform == 3 || platform == 0) {
            for (size_t k = 0; k + 1 < len; k += 2) {
                uint32_t cp = rd16be(nt + str_off + off + k);
                if (cp >= 0xD800 && cp <= 0xDBFF && k + 3 < len) {
                    uint32_t lo = rd16be(nt + str_off + off + k + 2);
                    if (lo >= 0xDC00 && lo <= 0xDFFF) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        k += 2;
                    }
                }
                if (cp < 0x80) decoded.push_back((char)cp);
                else if (cp < 0x800) {
                    decoded.push_back((char)(0xC0 | (cp >> 6)));
                    decoded.push_back((char)(0x80 | (cp & 0x3F)));
                } else if (cp < 0x10000) {
                    decoded.push_back((char)(0xE0 | (cp >> 12)));
                    decoded.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                    decoded.push_back((char)(0x80 | (cp & 0x3F)));
                } else {
                    decoded.push_back((char)(0xF0 | (cp >> 18)));
                    decoded.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
                    decoded.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                    decoded.push_back((char)(0x80 | (cp & 0x3F)));
                }
            }
        } else {
            for (size_t k = 0; k < len; ++k) decoded.push_back((char)nt[str_off + off + k]);
        }
        if (decoded.empty()) continue;
        if (name_id == 1 && best_family.empty()) best_family = decoded;
        if (name_id == 16 && best_typo.empty()) best_typo = decoded;
    }
    return !best_family.empty() ? best_family : best_typo;
}

bool gdi_face_glyph(HDC hdc, const wchar_t* face, uint32_t cp, int size, SoftGlyph& out) {
    if (cp == 0) return false;
    LOGFONTW lf{};
    lf.lfHeight = -size;
    lf.lfWeight = FW_NORMAL;
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = ANTIALIASED_QUALITY;
    wcsncpy(lf.lfFaceName, face, LF_FACESIZE - 1);
    HFONT font = CreateFontIndirectW(&lf);
    if (!font) return false;
    HFONT old = (HFONT)SelectObject(hdc, font);
    wchar_t wc[2] = {0, 0};
    uint32_t c = cp;
    if (c < 0x10000) {
        wc[0] = (wchar_t)c;
    } else {
        c -= 0x10000;
        wc[0] = (wchar_t)(0xD800 + (c >> 10));
        wc[1] = (wchar_t)(0xDC00 + (c & 0x3FF));
    }
    GLYPHMETRICS gm{};
    MAT2 mat = {{0, 1}, {0, 0}, {0, 0}, {0, 1}};
    DWORD need = GetGlyphOutlineW(hdc, wc[0], GGO_GRAY8_BITMAP, &gm, 0, nullptr, &mat);
    bool ok = false;
    if (need > 0 && need < (1u << 24) && gm.gmBlackBoxX > 0 && gm.gmBlackBoxY > 0) {
        std::vector<uint8_t> buf(need);
        if (GetGlyphOutlineW(hdc, wc[0], GGO_GRAY8_BITMAP, &gm, need, buf.data(), &mat) != GDI_ERROR) {
            const int bw = (int)((gm.gmBlackBoxX + 3) & ~3);
            out.width = (int)gm.gmBlackBoxX;
            out.height = (int)gm.gmBlackBoxY;
            out.alpha.assign((size_t)out.width * (size_t)out.height, 0);
            for (int y = 0; y < out.height; ++y)
                for (int x = 0; x < out.width; ++x) {
                    const uint8_t v = buf[(size_t)y * (size_t)bw + (size_t)x];
                    out.alpha[(size_t)y * (size_t)out.width + (size_t)x] = (uint8_t)(v >= 64 ? 255 : v * 255 / 64);
                }
            ok = true;
        }
    }
    SelectObject(hdc, old);
    DeleteObject(font);
    return ok;
}

SoftGlyphRaster make_glyph_raster(const std::string& font_override) {
    HDC hdc = CreateCompatibleDC(nullptr);
    if (!hdc) return SoftGlyphRaster();
    std::wstring primary = L"Microsoft YaHei";
    if (!font_override.empty()) {
        AddFontResourceExW(widen_utf8(font_override).c_str(), FR_PRIVATE, nullptr);
        std::string fam = font_family_from_file(font_override);
        if (!fam.empty()) primary = widen_utf8(fam);
        std::fprintf(stderr, "[harness_renpy] font override: %s family=\"%s\"\n", font_override.c_str(), fam.c_str());
    }
    const std::wstring fallback = L"Microsoft YaHei";
    auto *cache = new std::map<std::pair<uint32_t, int>, SoftGlyph>();
    return [hdc, primary, fallback, cache](uint32_t cp, int size, SoftGlyph& out) -> bool {
        std::pair<uint32_t, int> key(cp, size);
        auto it = cache->find(key);
        if (it != cache->end()) {
            if (it->second.width <= 0) return false;
            out = it->second;
            return true;
        }
        SoftGlyph g;
        bool ok = gdi_face_glyph(hdc, primary.c_str(), cp, size, g);
        if ((!ok || g.width <= 0) && primary != fallback) ok = gdi_face_glyph(hdc, fallback.c_str(), cp, size, g);
        if (!ok) g = SoftGlyph();
        (*cache)[key] = g;
        if (!ok || g.width <= 0) return false;
        out = g;
        return true;
    };
}
#else
std::string font_family_from_file(const std::string&) { return {}; }
SoftGlyphRaster make_glyph_raster(const std::string&) { return SoftGlyphRaster(); }
#endif

// ---------------------------------------------------------------------------
// Synthetic self-test fixtures
// ---------------------------------------------------------------------------
void put32le(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back((uint8_t)v);
    b.push_back((uint8_t)(v >> 8));
    b.push_back((uint8_t)(v >> 16));
    b.push_back((uint8_t)(v >> 24));
}
std::vector<uint8_t> zlib_compress(const std::vector<uint8_t>& in) {
    mz_ulong bound = mz_compressBound((mz_ulong)in.size());
    std::vector<uint8_t> out((size_t)bound + 16);
    mz_ulong n = bound;
    if (mz_compress(out.data(), &n, in.data(), (mz_ulong)in.size()) != MZ_OK) return {};
    out.resize((size_t)n);
    return out;
}
std::vector<uint8_t> build_pickle_3(const uint32_t o1, const uint32_t l1, const std::string& prefix, const uint32_t o2,
                                    const uint32_t l2) {
    std::vector<uint8_t> p;
    p.push_back(0x80);
    p.push_back(2);
    p.push_back('}');
    auto binu = [&](const std::string& s) {
        p.push_back('X');
        put32le(p, (uint32_t)s.size());
        p.insert(p.end(), s.begin(), s.end());
    };
    auto bini = [&](uint32_t v) {
        p.push_back('J');
        put32le(p, v);
    };
    binu("a.txt");
    p.push_back(']');
    p.push_back('(');
    bini(o1);
    bini(l1);
    p.push_back('U');
    p.push_back((uint8_t)prefix.size());
    p.insert(p.end(), prefix.begin(), prefix.end());
    p.push_back('t');
    p.push_back('a');
    p.push_back('s');
    binu("b.bin");
    p.push_back(']');
    p.push_back('(');
    bini(o2);
    bini(l2);
    p.push_back('t');
    p.push_back('a');
    p.push_back('s');
    p.push_back('.');
    return p;
}
std::vector<uint8_t> build_rpa3(uint64_t& index_off_out, uint32_t& key_out) {
    const uint32_t key = 0x42424242u;
    const std::string body = std::string("hello") + "XYZ12";  // a.txt -> prefix "HI" + "hello", b.bin -> "XYZ12"
    const uint64_t hdr_len = 34;  // "RPA-3.0 " + 16 hex + " " + 8 hex + "\n"
    const uint32_t o1 = (uint32_t)(hdr_len + 0);
    const uint32_t o2 = (uint32_t)(hdr_len + 5);
    const uint64_t idx_off = hdr_len + body.size();
    std::vector<uint8_t> p = build_pickle_3(o1 ^ key, 7u ^ key, "HI", o2 ^ key, 5u ^ key);
    std::vector<uint8_t> z = zlib_compress(p);
    char hdr[64];
    std::snprintf(hdr, sizeof(hdr), "RPA-3.0 %016llx %08x\n", (unsigned long long)idx_off, key);
    std::vector<uint8_t> out(hdr, hdr + std::strlen(hdr));
    out.insert(out.end(), body.begin(), body.end());
    out.insert(out.end(), z.begin(), z.end());
    index_off_out = idx_off;
    key_out = key;
    return out;
}
std::vector<uint8_t> build_rpa2(uint64_t& index_off_out) {
    // RPA-2.0: "RPA-2.0 <hex offset>\n"; index {"c.txt": [(offset, 2)]}; body "ok".
    const std::string body = "ok";
    uint64_t hdr_len = 12;  // "RPA-2.0 " (8) + hex + "\n"  => 10 + digits
    uint64_t idx_off = 0;
    std::vector<uint8_t> file;
    for (int iter = 0; iter < 4; ++iter) {
        char hdr[64];
        std::snprintf(hdr, sizeof(hdr), "RPA-2.0 %llx\n", (unsigned long long)idx_off);
        hdr_len = std::strlen(hdr);
        idx_off = hdr_len + body.size();
    }
    char hdr[64];
    std::snprintf(hdr, sizeof(hdr), "RPA-2.0 %llx\n", (unsigned long long)idx_off);
    std::vector<uint8_t> p;
    p.push_back(0x80);
    p.push_back(2);
    p.push_back('}');
    p.push_back('X');
    put32le(p, 5);
    p.insert(p.end(), {'c', '.', 't', 'x', 't'});
    p.push_back(']');
    p.push_back('(');
    p.push_back('J');
    put32le(p, (uint32_t)hdr_len);
    p.push_back('J');
    put32le(p, 2);
    p.push_back('t');
    p.push_back('a');
    p.push_back('s');
    p.push_back('.');
    std::vector<uint8_t> z = zlib_compress(p);
    file.assign(hdr, hdr + std::strlen(hdr));
    file.insert(file.end(), body.begin(), body.end());
    file.insert(file.end(), z.begin(), z.end());
    index_off_out = idx_off;
    return file;
}
std::vector<uint8_t> build_rpyc2_payload(const std::vector<uint8_t>& plain) {
    std::vector<uint8_t> z = zlib_compress(plain);
    std::vector<uint8_t> f = {'R', 'E', 'N', 'P', 'Y', ' ', 'R', 'P', 'C', '2'};
    // slot 1 record
    put32le(f, 1);
    put32le(f, 46);  // 10-byte magic + 3 * 12-byte slot records
    put32le(f, (uint32_t)z.size());
    // slots 2,3 empty
    for (int i = 0; i < 2; ++i) {
        put32le(f, 0);
        put32le(f, 0);
        put32le(f, 0);
    }
    f.insert(f.end(), z.begin(), z.end());
    return f;
}

int run_selftest() {
    int checks = 0, fails = 0;
    auto check = [&](bool ok, const char* name) {
        ++checks;
        if (!ok) {
            ++fails;
            std::printf("SELFTEST_FAIL %s\n", name);
        }
    };
    // --- RPA-3.0 synthetic ---
    uint64_t idx_off = 0;
    uint32_t key = 0;
    std::vector<uint8_t> rpa = build_rpa3(idx_off, key);
    RenpyRpaInfo info;
    std::string err;
    bool ok = renpy_rpa_parse(rpa.data(), rpa.size(), info, &err);
    check(ok, "rpa3_parse");
    check(ok && info.version == "RPA-3.0", "rpa3_version");
    check(ok && info.key == key && info.index_offset == idx_off, "rpa3_header");
    check(ok && info.entries.size() == 2, "rpa3_entry_count");
    if (ok && info.entries.size() == 2) {
        std::vector<uint8_t> out;
        bool ok1 = renpy_rpa_read_member(rpa.data(), rpa.size(), info.entries[0], out, &err);
        check(ok1 && std::string(out.begin(), out.end()) == "HIhello", "rpa3_prefix_member");
        bool ok2 = renpy_rpa_read_member(rpa.data(), rpa.size(), info.entries[1], out, &err);
        check(ok2 && std::string(out.begin(), out.end()) == "XYZ12", "rpa3_plain_member");
    }
    // --- RPA-2.0 synthetic ---
    uint64_t idx2 = 0;
    std::vector<uint8_t> rpa2 = build_rpa2(idx2);
    RenpyRpaInfo info2;
    bool okr2 = renpy_rpa_parse(rpa2.data(), rpa2.size(), info2, &err);
    check(okr2 && info2.version == "RPA-2.0" && info2.entries.size() == 1, "rpa2_parse");
    if (okr2 && info2.entries.size() == 1) {
        std::vector<uint8_t> out;
        bool o = renpy_rpa_read_member(rpa2.data(), rpa2.size(), info2.entries[0], out, &err);
        check(o && std::string(out.begin(), out.end()) == "ok", "rpa2_member");
    }
    // --- RPYC2 slot decompression ---
    std::vector<uint8_t> plain = {0x80, 0x02, 'N', '.'};
    std::vector<uint8_t> rpyc = build_rpyc2_payload(plain);
    std::vector<uint8_t> payload;
    int slot = 0;
    bool okp = renpy_rpyc_payload(rpyc.data(), rpyc.size(), payload, &slot, &err);
    check(okp && slot == 1 && payload == plain, "rpyc2_slot1");
    // --- markup strip ---
    check(renpy_strip_markup("a{i}b{/i}{w}{font=gui/font/gothic.otf}c{/font}{{d}}") == "abc{d}", "strip_markup");
    check(renpy_strip_markup("x{size=+10}Y{/size}") == "xY", "strip_markup2");
    // --- R9: PCM WAV decode (RIFF/WAVE fmt=1 16-bit mono) ---
    {
        std::vector<uint8_t> w;
        auto p16 = [&](uint16_t v) { w.push_back((uint8_t)(v & 0xff)); w.push_back((uint8_t)(v >> 8)); };
        auto p32 = [&](uint32_t v) { for (int i = 0; i < 4; ++i) w.push_back((uint8_t)((v >> (8 * i)) & 0xff)); };
        w.insert(w.end(), {'R', 'I', 'F', 'F'}); p32(36 + 16); w.insert(w.end(), {'W', 'A', 'V', 'E'});
        w.insert(w.end(), {'f', 'm', 't', ' '}); p32(16); p16(1); p16(1); p32(8000); p32(16000); p16(2); p16(16);
        w.insert(w.end(), {'d', 'a', 't', 'a'}); p32(16);
        for (int i = 0; i < 8; ++i) p16((uint16_t)(int16_t)((i - 4) * 1000));
        OggPcm pcm;
        bool ok = renpy_decode_audio(w.data(), w.size(), pcm);
        check(ok && pcm.sample_rate == 8000 && pcm.channels == 1 && pcm.frames() == 8, "audio_wav_header");
        check(ok && pcm.pcm.size() == 8 && pcm.pcm[0] == -4000 && pcm.pcm[7] == 3000, "audio_wav_samples");
        check(!renpy_decode_audio(w.data(), 20, pcm), "audio_reject_truncated");
    }
    std::printf("RENPY_SELF_TEST checks=%d failures=%d\n", checks, fails);
    std::printf("RENPY_SELF_TEST=%s\n", fails == 0 ? "PASS" : "FAIL");
    return fails == 0 ? 0 : 1;
}

struct Shot {
    int frame = 0;
    std::string path;
};
bool parse_shot(const std::string& s, Shot& out) {
    size_t c = s.find(':');
    if (c == std::string::npos) return false;
    char* end = nullptr;
    long n = std::strtol(s.substr(0, c).c_str(), &end, 10);
    if (!end || *end || n < 0 || n > 10000000) return false;
    out.frame = (int)n;
    out.path = s.substr(c + 1);
    return !out.path.empty();
}

}  // namespace

int main(int argc, char** argv) {
    std::string root = "D:/樱花电玩咖/Sakura Gamer";
    int frames_limit = 0;
    std::vector<Shot> shots;
    std::string lang = "english";
    std::string screen_name;
    bool save_test = false;
    bool skip_splash = false, auto_flag = false, start_flag = false, probe_only = false, quiet = false,
         no_glyph = false;
    int advance = -1, choice = 0, hold = 2, says_n = 0;
    bool all_says = false;
    for (int i = 1; i < argc; ++i) {
        std::string a = arg_utf8(argv[i]);
        auto next = [&]() -> std::string {
            if (i + 1 < argc) return arg_utf8(argv[++i]);
            return {};
        };
        if (a == "--self-test" || a == "--selftest") {
            return run_selftest();
        } else if (a == "--root" || a == "--game" || a == "--dir") {
            root = next();
        } else if (a == "--frames") {
            frames_limit = std::atoi(next().c_str());
        } else if (a == "--shot") {
            Shot s;
            if (parse_shot(next(), s)) shots.push_back(s);
        } else if (a == "--lang" || a == "--language") {
            lang = next();
        } else if (a == "--skip-splash") {
            skip_splash = true;
        } else if (a == "--auto") {
            auto_flag = true;
        } else if (a == "--start") {
            start_flag = true;
        } else if (a == "--advance") {
            advance = std::atoi(next().c_str());
        } else if (a == "--choice") {
            choice = std::atoi(next().c_str());
        } else if (a == "--hold") {
            hold = std::atoi(next().c_str());
        } else if (a == "--says" || a == "--texts") {
            says_n = std::atoi(next().c_str());
        } else if (a == "--all-says") {
            all_says = true;
        } else if (a == "--probe-only") {
            probe_only = true;
        } else if (a == "--quiet") {
            quiet = true;
        } else if (a == "--no-glyph") {
            no_glyph = true;
        } else if (a == "--screen") {
            screen_name = next();
        } else if (a == "--save-test") {
            save_test = true;
        } else if (!a.empty() && a[0] != '-' && root.empty()) {
            root = a;
        } else if (!a.empty() && a[0] != '-' && i == 1) {
            root = a;
        }
    }
    GameSource src = make_dir_source(root);
    RenpyEngine eng;
    int probe = eng.probe(src);
    std::printf("RENPY_HARNESS root=%s\n", root.c_str());
    std::printf("PROBE=%d\n", probe);
    if (probe_only) return probe > 0 ? 0 : 2;
    if (!no_glyph) eng.set_glyph_raster(make_glyph_raster(""));
    eng.set_language(lang);
    eng.set_skip_splash(skip_splash);
    std::string err;
    if (!eng.start(src, &err)) {
        std::printf("START_FAIL %s\n", err.c_str());
        return 1;
    }
    if (!no_glyph && !eng.font_override_path().empty()) eng.set_glyph_raster(make_glyph_raster(eng.font_override_path()));
    {
        const auto& s = eng.stats();
        std::printf(
            "START_OK archives=%d archive_entries=%d archive_bytes=%llu rpyc=%d rpyc_failed=%d ast_nodes=%d "
            "init_blocks=%d init_py=%d init_py_applied=%d init_py_skipped=%d defines=%d images=%d labels=%d "
            "instructions=%d say_total=%d translated_total=%d zh_strings=%d chantrans_main=%d lang=%s title=\"%s\" "
            "size=%dx%d state=%s\n",
            s.archives, s.archive_entries, (unsigned long long)s.archive_bytes, s.rpyc_files, s.rpyc_failed,
            s.ast_nodes, s.init_blocks, s.init_python, s.init_python_lines_applied, s.init_python_lines_skipped,
            s.defines_parsed, s.image_defs, s.labels, s.instructions, s.say_total, s.translated_total,
            s.string_translations, s.chantrans_total_main, s.language.c_str(), s.title_text.c_str(), 1280, 720,
            eng.state().c_str());
        std::printf("CONFIG consumed=%d present=%d encoding=\"%s\" font=\"%s\" notes=%d\n", (int)s.config_consumed,
                    (int)s.config_present, s.config_encoding.c_str(), s.config_font.c_str(), (int)s.config_notes.size());
        for (const auto& note : s.config_notes) std::printf("CONFIG_NOTE %s\n", note.c_str());
        if (!quiet) {
            // Print archive + init diagnostic lines from the engine log (bounded).
            const std::string& lg = eng.log_text();
            size_t pos = 0;
            int printed = 0;
            while (pos < lg.size() && printed < 200) {
                size_t nl = lg.find('\n', pos);
                if (nl == std::string::npos) nl = lg.size();
                std::string line = lg.substr(pos, nl - pos);
                if (!line.empty() && (line[0] != '[' || line.compare(0, 5, "[img]") == 0)) {
                    std::printf("LOG %s\n", line.c_str());
                    ++printed;
                }
                pos = nl + 1;
            }
        }
    }

    if (!screen_name.empty()) {
        bool sok = eng.open_screen(screen_name);
        std::printf("SCREEN_OPEN %s ok=%d\n", screen_name.c_str(), (int)sok);
    }
    if (save_test) {
        int rc = 0;
        if (!eng.click_button("start")) { std::printf("SAVE_TEST_FAIL cannot click start\n"); return 3; }
        for (int k = 0; k < 4; ++k) eng.confirm();
        const RenpyStats s0 = eng.stats();
        int before_pc = s0.pc, before_seen = s0.say_seen;
        std::string before_text = eng.current_text();
        std::string serr, lerr;
        bool ok_save = eng.save_slot(1, &serr);
        eng.confirm();
        eng.confirm();
        const RenpyStats s1 = eng.stats();
        int mid_pc = s1.pc, mid_seen = s1.say_seen;
        bool ok_load = eng.load_slot(1, &lerr);
        const RenpyStats s2 = eng.stats();
        bool ok = ok_save && ok_load && s2.pc == before_pc && s2.say_seen == before_seen && eng.current_text() == before_text &&
                  (mid_pc != before_pc || mid_seen != before_seen) && eng.waiting_say();
        const char* dir = std::getenv("VGEMU_SAVEDIR");
        std::printf("SAVE_TEST %s before_pc=%d mid_pc=%d after_pc=%d before_say=%d mid_say=%d after_say=%d save_ok=%d load_ok=%d waiting=%d saves=%d loads=%d dir=%s serr=%s lerr=%s\n",
                    ok ? "PASS" : "FAIL", before_pc, mid_pc, s2.pc, before_seen, mid_seen, s2.say_seen, (int)ok_save, (int)ok_load,
                    (int)eng.waiting_say(), s2.saves, s2.loads, dir ? dir : "(memory)", serr.c_str(), lerr.c_str());
        if (!ok) rc = 4;
        return rc;
    }

    const bool auto_actions = start_flag || auto_flag || advance >= 0;
    const int advance_target = advance >= 0 ? advance : (auto_flag ? -1 : 0);
    const bool explicit_frames = frames_limit > 0;
    if (!explicit_frames) {
        if (auto_actions) frames_limit = -1;  // run until auto_done (+ hold frames)
        else frames_limit = 1;
    }
    bool clicked_start = false, auto_done = false;
    int hold_count = 0;
    std::string last_state;
    int last_say_seen = -1;
    int rendered_frames = 0;
    for (int frame = 0;; ++frame) {
        if (explicit_frames && frame >= frames_limit) break;
        if (!explicit_frames && auto_done && hold_count >= hold) break;
        if (!explicit_frames && frame >= 30000) break;
        Frame f;
        AudioChunk audio;
        if (!eng.step(f, audio)) {
            std::printf("STEP_FAIL frame=%d\n", frame);
            break;
        }
        ++rendered_frames;
        for (const auto& sh : shots) {
            if (sh.frame != frame) continue;
            bool okp = write_png(sh.path, f);
            std::printf("SHOT frame=%d path=%s ok=%d size=%dx%d\n", frame, sh.path.c_str(), (int)okp, f.width, f.height);
        }
        const RenpyStats& s = eng.stats();
        bool changed = (eng.state() != last_state) || (s.say_seen != last_say_seen) || frame < 2;
        if (!quiet && (changed || (explicit_frames && frames_limit <= 80))) {
            std::printf("FRAME %d state=%s pc=%d say_seen=%d waiting=%d choice=%d speaker=\"%s\" text=\"%s\"\n", frame,
                        eng.state().c_str(), s.pc, s.say_seen, (int)eng.waiting_say(), (int)eng.choice_active(),
                        eng.current_speaker().c_str(), utf8_truncate(eng.current_text(), 96).c_str());
        }
        last_state = eng.state();
        last_say_seen = s.say_seen;
        if (auto_actions && !auto_done) {
            if (eng.state() == "title") {
                if (!clicked_start) {
                    bool c = eng.click_button("start");
                    clicked_start = c;
                    if (!quiet) std::printf("AUTO frame=%d click Start -> %s\n", frame, c ? "ok" : "button-missing");
                }
            } else if (eng.state() == "game") {
                if (eng.choice_active()) {
                    bool c = eng.choose(choice);
                    std::printf("AUTO frame=%d choice %d -> %s\n", frame, choice, c ? "ok" : "failed");
                } else if (eng.waiting_say()) {
                    if (advance_target < 0 || s.say_seen <= advance_target) {
                        eng.confirm();
                    } else {
                        auto_done = true;
                    }
                } else {
                    auto_done = true;
                }
                if (eng.state() == "ended" || eng.exited()) auto_done = true;
            } else if (eng.state() == "ended") {
                auto_done = true;
            }
        }
        if (auto_done) ++hold_count;
    }

    const RenpyStats& s = eng.stats();
    std::printf(
        "FINAL state=%s frames=%d rendered=%d pc=%d say_seen=%d/%d choices_made=%d last_label=%s exited=%d\n",
        eng.state().c_str(), s.frames, rendered_frames, s.pc, s.say_seen, s.say_total, s.choices_made,
        s.last_label.c_str(), (int)eng.exited());
    std::printf(
        "EXEC scene=%d show=%d hide=%d with=%d python=%d user=%d call=%d return=%d jump=%d if=%d menu=%d "
        "unknown=%d\n",
        s.scene_cmds, s.show_cmds, s.hide_cmds, s.with_cmds, s.python_cmds, s.user_cmds, s.call_cmds, s.return_cmds,
        s.jump_cmds, s.if_cmds, s.menu_cmds, s.skipped_unknown);
    std::printf(
        "RENDER bg=%d sprite=%d cg=%d textbox=%d title=%d choice=%d text_lines=%d buttons=%d images_decoded=%d "
        "images_failed=%d images_missing=%d\n",
        s.bg_draws, s.sprite_draws, s.cg_draws, s.textbox_draws, s.title_draws, s.choice_draws, s.text_lines_drawn,
        s.buttons_drawn, s.images_decoded, s.images_failed, s.images_missing);
    std::printf("AUDIO bgm=\"%s\" playing=%d bgm_plays=%d sfx_plays=%d\n", s.bgm.c_str(), (int)s.bgm_playing, s.bgm_plays, s.sfx_plays);
    std::printf("AUDIO_PCM decodes=%d fail=%d bgm_pcm_frames=%d samples_out=%lld peak=%d clipped=%d sfx_decodes=%d sfx_peak=%d bgm_volume=%.2f sfx_volume=%.2f\n",
                s.audio_decodes, s.audio_fail, s.bgm_pcm_frames, s.audio_samples_out, s.audio_peak, s.audio_clipped,
                s.sfx_decodes, s.sfx_peak, s.bgm_volume, s.sfx_volume);
    std::printf("SAVE saves=%d loads=%d fail=%d\n", s.saves, s.loads, s.save_fail);
    std::printf("SCREEN screen=\"%s\" gallery_items=%d gallery_pages=%d gallery_draws=%d prefs_draws=%d transitions=%d transition_frames=%d\n",
                s.screen.c_str(), s.gallery_items, s.gallery_pages, s.gallery_draws, s.prefs_draws, s.transitions, s.transition_frames);
    std::printf("CURRENT speaker=\"%s\" text=\"%s\"\n", eng.current_speaker().c_str(), eng.current_text().c_str());
    if (!eng.buttons().empty()) {
        std::printf("BUTTONS");
        for (const auto& b : eng.buttons()) std::printf(" %s@%d,%d,%d,%d:\"%s\"", b.action.c_str(), b.x, b.y, b.w, b.h, b.label.c_str());
        std::printf("\n");
    }
    if (eng.choice_active() && !eng.choices().empty()) {
        for (const auto& c : eng.choices()) std::printf("CHOICE %d x=%d y=%d w=%d h=%d text=\"%s\"\n", c.index, c.x, c.y, c.w, c.h, c.text.c_str());
    }
    const auto& log = eng.dialogue_log();
    size_t n_show = 0;
    if (all_says) n_show = log.size();
    else if (says_n > 0) n_show = std::min(log.size(), (size_t)says_n);
    for (size_t i = 0; i < n_show; ++i) {
        const auto& d = log[i];
        std::printf("SAY[%zu] id=%s tr=%d who=%s speaker=\"%s\" text=\"%s\"\n", i, d.id.c_str(), (int)d.translated,
                    d.who_var.c_str(), d.speaker.c_str(), d.text.c_str());
    }
    {
        const std::string& lg = eng.log_text();
        size_t pos = 0;
        int shown = 0;
        while (pos < lg.size() && shown < 60) {
            size_t nl = lg.find('\n', pos);
            if (nl == std::string::npos) nl = lg.size();
            std::string line = lg.substr(pos, nl - pos);
            if (line.find("asset missing") != std::string::npos || line.find("image definition missing") != std::string::npos ||
                line.find("decode failed") != std::string::npos) {
                std::printf("MISS %s\n", line.c_str());
                ++shown;
            }
            pos = nl + 1;
        }
    }
    if (eng.exited()) return 0;
    return 0;
}
