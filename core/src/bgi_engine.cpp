// VGEmu core — BGI/Ethornell BURiKO ARC20 reader and round-5 runtime (BSI localization, BCS scenario VM, BP core).
#include "vgemu/bgi_engine.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <utility>
#include <unordered_map>
#include <memory>
#include <functional>

#include "vgemu/audio.h"
#include "vgemu/bmv_video.h"
#include "vgemu/fsutil.h"
#include "vgemu/game_config.h"
#include "vgemu/mpeg_video.h"

// Platform raster backend: the GDI/OTF implementation is compiled only on
// Windows. Define VGEMU_BGI_SIMULATE_NOWIN to exercise the non-Windows
// fallback path (stub/external raster) on a Windows host.
#if defined(_WIN32) && !defined(VGEMU_BGI_SIMULATE_NOWIN)
#define VGEMU_BGI_WIN32 1
#endif
#ifdef VGEMU_BGI_WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace vgemu {
namespace {

uint16_t le16(const uint8_t* p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
uint32_t le32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

std::string lower_ascii(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}

std::string normalize_member(std::string s) {
    for (char& c : s) if (c == '\\') c = '/';
    while (!s.empty() && s[0] == '/') s.erase(s.begin());
    return lower_ascii(std::move(s));
}

std::string decode_name(const uint8_t* p, size_t n, TextEncoding preferred = TextEncoding::Cp932) {
    size_t len = 0;
    while (len < n && p[len]) ++len;
    if (!len) return {};
    return decode_text_to_utf8(p, len, nullptr, preferred);
}

// Round 7: per-game external config (vgemu_config.json > VGEMU_TEXT_ENCODING /
// VGEMU_FONT_FILE env > built-in detector). Populated by BgiEngine::start().
vgemu::VgemuConfig g_bgi_cfg;
int g_bgi_decode_override_count = 0;
int g_bgi_decode_fallback_count = 0;
vgemu::BgiStats* g_bgi_stats_for_decode = nullptr;  // live counters for harness statistics

std::string decode_bgi_text_impl(const uint8_t* p, size_t n, const std::string& layer) {
    if (!p || !n) return {};
    // External explicit encoding wins over the built-in per-string detector.
    // Strict (round 9): an explicit encoding that fails to decode does not silently
    // switch to another encoding; the diagnostic is counted and the string is dropped
    // (empty) rather than decoded with a different code page.
    if (g_bgi_cfg.text.has_encoding) {
        std::string out, derr; vgemu::TextEncoding used = vgemu::TextEncoding::Unknown;
        if (vgemu::game_config_decode_text(g_bgi_cfg, p, n, out, &used, &derr)) {
            g_bgi_decode_override_count++;
            if (g_bgi_stats_for_decode) g_bgi_stats_for_decode->cfg_decode_override = g_bgi_decode_override_count;
            return out;
        }
        g_bgi_decode_fallback_count++;
        if (g_bgi_stats_for_decode) g_bgi_stats_for_decode->cfg_decode_fallback = g_bgi_decode_fallback_count;
        // Round 9 strict: an explicit user encoding that fails must NOT silently fall back to the
        // built-in CP932/GBK detector (that hid misconfiguration). Return empty for this string
        // and keep the counter as a loud diagnostic instead.
        return {};
    }
    // Explicit UTF-8, UTF-16LE/BE BOMs and zero-extended UTF-16 are selected
    // by the shared per-string detector. BOM-less plain-CJK UTF-16 is inherently
    // ambiguous with legacy byte encodings and is not guessed here. For
    // ambiguous legacy bytes, translation overlays favour GBK and native BGI
    // archives favour CP932, independently for every string.
    const std::string l = lower_ascii(layer);
    const bool translation_layer = l.find("patch") != std::string::npos || l.find("chs") != std::string::npos ||
                                   l.find("cn") != std::string::npos || l.find("translation") != std::string::npos;
    return decode_text_to_utf8(p, n, nullptr, translation_layer ? TextEncoding::Gbk : TextEncoding::Cp932);
}



// BGI DSC/BSE decoder key stream. This is a format codec; it does not access
// executable code, registration data, or platform protection mechanisms.
struct BgiKeyStream {
    uint32_t key = 0, magic = 0;
    uint8_t next() {
        const uint32_t v0 = 20021u * (key & 0xffffu);
        uint32_t v1 = magic | (key >> 16);
        v1 = v1 * 20021u + key * 346u;
        v1 = (v1 + (v0 >> 16)) & 0xffffu;
        key = (v1 << 16) + (v0 & 0xffffu) + 1u;
        return (uint8_t)v1;
    }
};

class BitReaderMSB {
public:
    BitReaderMSB(const uint8_t* p, size_t n) : p_(p), n_(n) {}
    int get_bit() {
        if (bit_ >= n_ * 8) return -1;
        const int v = (p_[bit_ / 8] >> (7 - (bit_ & 7))) & 1;
        ++bit_; return v;
    }
    int get_bits(int count) {
        int v = 0;
        for (int i = 0; i < count; ++i) { int b = get_bit(); if (b < 0) return -1; v = (v << 1) | b; }
        return v;
    }
private:
    const uint8_t* p_; size_t n_; size_t bit_ = 0;
};

bool dsc_decompress(const uint8_t* data, size_t size, std::vector<uint8_t>& out, std::string* err) {
    auto fail = [&](const char* m) { if (err) *err = m; return false; };
    if (!data || size < 0x220 || std::memcmp(data, "DSC FORMAT 1.00\0", 16) != 0) return fail("invalid DSC header");
    const uint16_t magic16 = le16(data);
    BgiKeyStream ks; ks.magic = (uint32_t)magic16 << 16; ks.key = le32(data + 0x10);
    const uint32_t output_size = le32(data + 0x14), decode_count = le32(data + 0x18);
    if (output_size == 0 || output_size > 128u * 1024u * 1024u || decode_count == 0 || decode_count > output_size * 4ull)
        return fail("DSC output size outside safety bounds");
    if (decode_count > output_size) return fail("DSC token count inconsistent");
    std::array<uint16_t, 512> codes{};
    size_t leaves = 0;
    for (size_t i = 0; i < 512; ++i) {
        const uint8_t depth = (uint8_t)(data[0x20 + i] - ks.next());
        if (depth) codes[leaves++] = (uint16_t)((depth << 9) | i);
    }
    if (leaves < 2) return fail("DSC huffman tree is incomplete");
    std::sort(codes.begin(), codes.begin() + leaves, [](uint16_t a, uint16_t b) {
        const uint16_t da = a >> 9, db = b >> 9;
        return da == db ? (a & 0x1ff) < (b & 0x1ff) : da < db;
    });
    std::vector<int> left(4096, -1), right(4096, -1), value(4096, -1);
    std::vector<int> level = {0};
    size_t code_i = 0;
    int depth = 0, next_node = 1;
    while (code_i < leaves) {
        int existent = 0;
        while (code_i < leaves && (codes[code_i] >> 9) == depth) {
            if ((size_t)existent >= level.size()) return fail("DSC oversubscribed huffman tree");
            value[level[(size_t)existent++]] = codes[code_i++] & 0x1ff;
        }
        if (existent > (int)level.size()) return fail("DSC invalid huffman depth");
        std::vector<int> next_level;
        const int internals = (int)level.size() - existent;
        if (!internals && code_i < leaves) return fail("DSC invalid huffman tree depth sequence");
        if ((uint64_t)next_node + (uint64_t)internals * 2 > left.size()) return fail("DSC huffman tree exceeds bounds");
        for (size_t i = (size_t)existent; i < level.size(); ++i) {
            const int parent = level[i];
            const int child0 = next_node++, child1 = next_node++;
            left[parent] = child0; right[parent] = child1;
            next_level.push_back(child0); next_level.push_back(child1);
        }
        level.swap(next_level);
        ++depth;
        if (depth > 64) return fail("DSC invalid huffman depths");
    }
    BitReaderMSB bits(data + 0x220, size - 0x220);
    out.clear(); out.reserve(output_size);
    for (uint32_t k = 0; k < decode_count; ++k) {
        int node = 0, steps = 0;
        do {
            int bit = bits.get_bit(); if (bit < 0) return fail("DSC truncated Huffman stream");
            node = bit ? right[node] : left[node];
            if (node < 0 || node >= (int)left.size() || ++steps > 64) return fail("DSC invalid Huffman branch");
        } while (left[node] >= 0 || right[node] >= 0);
        const int code = value[node];
        if (code < 0) return fail("DSC missing Huffman leaf");
        if (code >= 256) {
            const int offbits = bits.get_bits(12);
            if (offbits < 0) return fail("DSC truncated back-reference");
            const size_t distance = (size_t)offbits + 2;
            const size_t count = (size_t)(code & 0xff) + 2;
            if (distance > out.size() || count > output_size - out.size()) return fail("DSC invalid back-reference");
            for (size_t j = 0; j < count; ++j) out.push_back(out[out.size() - distance]);
        } else {
            if (out.size() >= output_size) return fail("DSC output overflow");
            out.push_back((uint8_t)code);
        }
    }
    if (out.size() != output_size) return fail("DSC output length mismatch");
    return true;
}

#ifdef VGEMU_BGI_WIN32
static std::wstring utf8_to_wide_bgi(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}
static std::string wide_to_utf8_bgi(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}
// Parse the sfnt 'name' table for a family name (nameID 1 / 16). Used when
// vgemu_config.json / VGEMU_FONT_FILE supplies an external TTF/OTF/TTC.
static bool bgi_sfnt_family_name(const std::vector<uint8_t>& f, std::string& out) {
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
    size_t name_off = 0, name_len = 0, string_off = 0;
    for (uint32_t i = 0; i < num_tables; ++i) {
        const size_t rec = base + 12 + (size_t)i * 16;
        if (rec + 16 > f.size()) return false;
        if (be32(rec) == 0x6E616D65u) {  // 'name'
            name_off = be32(rec + 8); name_len = be32(rec + 12); string_off = be32(rec + 4);
            break;
        }
    }
    if (!name_off && !name_len) return false;
    if (name_off + 6 > f.size() || name_len > f.size() - name_off) return false;
    const uint32_t count = be16(name_off + 2), str_base = (uint32_t)name_off + be16(name_off + 4);
    (void)string_off;
    std::string best16, best1; int best_rank = -1;
    for (uint32_t i = 0; i < count && i < 512; ++i) {
        const size_t r = name_off + 6 + (size_t)i * 12;
        if (r + 12 > f.size()) break;
        const uint32_t pid = be16(r), lang = be16(r + 4), nid = be16(r + 6), len = be16(r + 8), off = be16(r + 10);
        if (nid != 1 && nid != 16) continue;
        const size_t a = (size_t)str_base + off;
        if (a + len > f.size() || len == 0 || len > 255) continue;
        std::string name;
        if (pid == 0 || pid == 3) {   // UTF-16BE
            if (len >= 2) {
                std::vector<uint16_t> w;
                for (size_t k = 0; k + 1 < len; k += 2) w.push_back((uint16_t)(((uint16_t)f[a + k] << 8) | f[a + k + 1]));
                int n = WideCharToMultiByte(CP_UTF8, 0, (const wchar_t*)w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
                if (n > 0) { name.resize((size_t)n); WideCharToMultiByte(CP_UTF8, 0, (const wchar_t*)w.data(), (int)w.size(), name.data(), n, nullptr, nullptr); }
            }
        } else if (pid == 1) {        // Mac Roman: ASCII subset is enough for family names
            name.assign((const char*)f.data() + a, len);
        }
        if (name.empty()) continue;
        // Prefer Windows Unicode English (3, 0x409), then any Unicode, then Mac.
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

static bool bgi_register_font_file_win(const std::string& path_utf8, std::string& face_out) {
    std::vector<uint8_t> bytes;
    if (!read_file_utf8(path_utf8, bytes) || bytes.size() < 12) return false;
    if (!bgi_sfnt_family_name(bytes, face_out) || face_out.empty()) return false;
    const std::wstring w = utf8_to_wide_bgi(path_utf8);
    if (w.empty()) return false;
    AddFontResourceExW(w.c_str(), FR_PRIVATE, nullptr);
    return true;
}

// Private (process-only) font faces registered from system.arc OTF resources.
struct BgiOtfRegistry { std::vector<std::vector<uint8_t>> blobs; std::vector<HANDLE> handles; };
static BgiOtfRegistry& bgi_otf_registry() { static BgiOtfRegistry r; return r; }
static bool bgi_register_otf_face(const std::vector<uint8_t>& data) {
    if (data.size() < 64) return false;
    BgiOtfRegistry& reg = bgi_otf_registry();
    reg.blobs.push_back(data);
    DWORD count = 0;
    HANDLE h = AddFontMemResourceEx((void*)reg.blobs.back().data(), (DWORD)reg.blobs.back().size(), nullptr, &count);
    if (!h || count == 0) { reg.blobs.pop_back(); return false; }
    reg.handles.push_back(h);
    return true;
}
SoftGlyphRaster make_bgi_gdi_glyph_raster(const std::string& face_utf8 = std::string("Microsoft YaHei"), std::string* resolved_face = nullptr) {
    struct GlyphState { HDC dc = nullptr; HFONT font = nullptr; HBITMAP bmp = nullptr; void* bits = nullptr; int size = -1, w = 0, h = 0; bool reported = false; };
    auto st = std::make_shared<GlyphState>();
    const std::wstring want_face = utf8_to_wide_bgi(face_utf8);
    return [st, want_face, resolved_face](uint32_t cp, int size, SoftGlyph& out) -> bool {
        if (!cp || cp > 0xFFFF || size < 6 || size > 128) return false;
        if (!st->dc) st->dc = CreateCompatibleDC(nullptr);
        if (st->size != size || !st->bmp) {
            if (st->bmp) { DeleteObject(st->bmp); st->bmp = nullptr; }
            if (st->font) { DeleteObject(st->font); st->font = nullptr; }
            st->font = CreateFontW(-size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                   OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH,
                                   want_face.empty() ? L"Microsoft YaHei" : want_face.c_str());
            if (!st->font) st->font = CreateFontW(-size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                                  OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                                  DEFAULT_PITCH, L"Microsoft YaHei");
            st->reported = false;
            st->w = size + 6; st->h = size + size / 2 + 6;
            BITMAPINFO bi{}; bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER); bi.bmiHeader.biWidth = st->w;
            bi.bmiHeader.biHeight = -st->h; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            st->bmp = CreateDIBSection(st->dc, &bi, DIB_RGB_COLORS, &st->bits, nullptr, 0); st->size = size;
        }
        if (!st->bmp || !st->font) return false;
        HGDIOBJ oldbmp = SelectObject(st->dc, st->bmp), oldfont = SelectObject(st->dc, st->font);
        if (!st->reported && resolved_face) {
            wchar_t got[LF_FACESIZE] = {0};
            if (GetTextFaceW(st->dc, LF_FACESIZE, got) > 0) *resolved_face = wide_to_utf8_bgi(got);
            st->reported = true;
        }
        RECT rc{0, 0, st->w, st->h}; FillRect(st->dc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
        SetBkMode(st->dc, TRANSPARENT); SetTextColor(st->dc, RGB(255,255,255));
        wchar_t text[2] = {(wchar_t)cp, 0}; TextOutW(st->dc, 2, 2, text, 1); GdiFlush();
        out.width = st->w; out.height = st->h; out.alpha.assign((size_t)st->w * st->h, 0);
        const uint8_t* pixels = (const uint8_t*)st->bits;
        for (int i = 0; i < st->w * st->h; ++i) out.alpha[(size_t)i] = pixels[i * 4 + 1];
        SelectObject(st->dc, oldfont); SelectObject(st->dc, oldbmp); return true;
    };
}
#endif

bool image_bgi_raw(const uint8_t* p, size_t n, BgiImage& out, std::string* err) {
    auto fail = [&](const char* m) { if (err) *err = m; return false; };
    if (!p || n < 16) return fail("BGI image header truncated");
    const int w = (int16_t)le16(p), h = (int16_t)le16(p + 2), bpp = (int16_t)le16(p + 4), flag = (int16_t)le16(p + 6);
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192 || (bpp != 8 && bpp != 24 && bpp != 32) || (flag != 0 && flag != 1)) return fail("unsupported BGI image dimensions/format");
    for (int i = 8; i < 16; ++i) if (p[i]) return fail("invalid BGI image reserved header");
    const size_t pixel_size = (size_t)bpp / 8, stride = (size_t)w * pixel_size;
    if (stride > std::numeric_limits<size_t>::max() / (size_t)h || n < 16 + stride * (size_t)h) return fail("BGI image pixels truncated");
    const size_t count = (size_t)w * (size_t)h;
    out = BgiImage{}; out.width = w; out.height = h; out.bpp = bpp; out.alpha = bpp == 32;
    out.rgba.resize(count * 4);
    if (!flag) {
        for (size_t i = 0; i < count; ++i) {
            const uint8_t* src = p + 16 + i * pixel_size;
            uint8_t* dst = out.rgba.data() + i * 4;
            if (bpp == 8) dst[0] = dst[1] = dst[2] = src[0];
            else { dst[0] = src[2]; dst[1] = src[1]; dst[2] = src[0]; }
            dst[3] = bpp == 32 ? src[3] : 255;
        }
        return true;
    }
    // Scrambled BGI bitmaps use row-wise per-channel cumulative deltas,
    // alternating forward/backward scanlines.
    std::vector<uint8_t> raw(stride * (size_t)h);
    size_t srcpos = 16;
    for (size_t c = 0; c < pixel_size; ++c) {
        size_t dst = c; uint8_t accum = 0;
        for (int y = h; y > 0; --y) {
            for (int x = 0; x < w; ++x) { accum = (uint8_t)(accum + p[srcpos++]); raw[dst] = accum; dst += pixel_size; }
            if (--y == 0) break;
            dst += stride;
            size_t pos = dst;
            for (int x = 0; x < w; ++x) { pos -= pixel_size; accum = (uint8_t)(accum + p[srcpos++]); raw[pos] = accum; }
        }
    }
    for (size_t i = 0; i < count; ++i) {
        const uint8_t* src = raw.data() + i * pixel_size; uint8_t* dst = out.rgba.data() + i * 4;
        if (bpp == 8) dst[0] = dst[1] = dst[2] = src[0];
        else { dst[0] = src[2]; dst[1] = src[1]; dst[2] = src[0]; }
        dst[3] = bpp == 32 ? src[3] : 255;
    }
    return true;
}

}  // namespace

struct BgiEngine::Archive {
    std::string name, path;
    std::FILE* fp = nullptr;
    uint64_t size = 0, data_offset = 0;
    std::vector<BgiArchiveEntry> entries;
    ~Archive() { if (fp) std::fclose(fp); }
    bool read(const BgiArchiveEntry& e, std::vector<uint8_t>& out) const {
        out.clear(); if (!fp || e.offset > size || data_offset > size - e.offset || e.size > size - data_offset - e.offset) return false;
        if (e.size > 512u * 1024u * 1024u) return false;
        out.resize(e.size);
#ifdef VGEMU_BGI_WIN32
        if (_fseeki64(fp, (int64_t)(data_offset + e.offset), SEEK_SET) != 0) { out.clear(); return false; }
#else
        if (fseeko(fp, (off_t)(data_offset + e.offset), SEEK_SET) != 0) { out.clear(); return false; }
#endif
        return e.size == 0 || std::fread(out.data(), 1, e.size, fp) == e.size;
    }
};

struct BgiEngine::Resource { std::string path; bool is_script = false; };

std::string bgi_decode_text(const uint8_t* bytes, size_t size, const std::string& source_layer) {
    return decode_bgi_text_impl(bytes, size, source_layer);
}

bool bgi_arc20_parse(const std::vector<uint8_t>& header, uint64_t file_size,
                     std::vector<BgiArchiveEntry>& entries, uint64_t& data_offset, std::string* err,
                     bool prefer_gbk_names) {
    auto fail = [&](const std::string& m) { if (err) *err = m; return false; };
    if (header.size() < 16 || std::memcmp(header.data(), "BURIKO ARC20", 12) != 0) return fail("not BURiKO ARC20");
    const int32_t count = (int32_t)le32(header.data() + 12);
    if (count < 0 || count > 0xfffff) return fail("ARC20 entry count outside bounds");
    const uint64_t index_size = (uint64_t)count * 0x80;
    if (index_size > file_size || 16 + index_size > file_size) return fail("ARC20 index truncated");
    if (header.size() < 16 + index_size) return fail("ARC20 header buffer does not include complete index");
    data_offset = 16 + index_size;
    entries.clear(); entries.reserve((size_t)count);
    for (int32_t i = 0; i < count; ++i) {
        const uint8_t* p = header.data() + 16 + (size_t)i * 0x80;
        BgiArchiveEntry e; e.path = normalize_member(decode_name(p, 0x60, prefer_gbk_names ? TextEncoding::Gbk : TextEncoding::Cp932));
        e.offset = le32(p + 0x60); e.size = le32(p + 0x64);
        if (e.path.empty()) e.path = "#entry/" + std::to_string(i);
        if ((uint64_t)e.offset > file_size - data_offset || (uint64_t)e.size > file_size - data_offset - e.offset)
            return fail("ARC20 member exceeds archive size: " + e.path);
        entries.push_back(std::move(e));
    }
    return true;
}

bool bgi_dsc_decode(const uint8_t* data, size_t size, std::vector<uint8_t>& out, std::string* err) {
    return dsc_decompress(data, size, out, err);
}

bool bgi_image_decode(const uint8_t* data, size_t size, BgiImage& out, std::string* err) {
    if (data && size >= 16 && std::memcmp(data, "DSC FORMAT 1.00\0", 16) == 0) {
        std::vector<uint8_t> unpacked;
        std::string e;
        if (!dsc_decompress(data, size, unpacked, &e)) { if (err) *err = e; return false; }
        return image_bgi_raw(unpacked.data(), unpacked.size(), out, err);
    }
    if (data && size >= 0x30 && std::memcmp(data, "CompressedBG___", 15) == 0) {
        auto fail = [&](const char* m) { if (err) *err = m; return false; };
        const uint32_t width = le16(data + 0x10), height = le16(data + 0x12);
        const int32_t bpp = (int32_t)le32(data + 0x14);
        const uint32_t intermediate_len = le32(data + 0x20), key = le32(data + 0x24), enc_len = le32(data + 0x28);
        const uint8_t expected_sum = data[0x2c], expected_xor = data[0x2d];
        const uint16_t version = le16(data + 0x2e);
        if (!width || !height || width > 8192 || height > 8192 || (bpp != 8 && bpp != 24 && bpp != 32) ||
            intermediate_len == 0 || intermediate_len > 128u * 1024u * 1024u ||
            (uint64_t)width * height * (uint64_t)(bpp / 8) > 256ull * 1024ull * 1024ull ||
            enc_len == 0 || enc_len > size - 0x30) return fail("CompressedBG header fields outside bounds");
        if (version >= 2) return fail("CompressedBG v2 decoder is not yet implemented");
        std::vector<uint8_t> encoded(data + 0x30, data + 0x30 + enc_len);
        BgiKeyStream key_stream; key_stream.key = key; key_stream.magic = 0;
        uint8_t checksum = 0, checkxor = 0;
        for (auto& value : encoded) { value = (uint8_t)(value - key_stream.next()); checksum = (uint8_t)(checksum + value); checkxor ^= value; }
        if (checksum != expected_sum || checkxor != expected_xor) return fail("CompressedBG checksum mismatch");
        size_t enc_pos = 0;
        auto read_varint = [&](uint32_t& value) -> bool {
            value = 0; unsigned shift = 0;
            for (int i = 0; i < 5 && enc_pos < encoded.size(); ++i) {
                const uint8_t v = encoded[enc_pos++]; value |= (uint32_t)(v & 0x7f) << shift;
                if (!(v & 0x80)) return true;
                shift += 7;
            }
            return false;
        };
        std::array<uint32_t, 256> weights{};
        for (auto& value : weights) if (!read_varint(value)) return fail("CompressedBG Huffman weight table truncated");
        struct HuffNode { int left = -1, right = -1, symbol = -1; uint64_t weight = 0; bool valid = true; };
        std::vector<HuffNode> nodes; nodes.reserve(511);
        uint64_t root_weight = 0;
        for (int symbol = 0; symbol < 256; ++symbol) {
            nodes.push_back(HuffNode{-1, -1, symbol, weights[(size_t)symbol], weights[(size_t)symbol] != 0});
            root_weight += weights[(size_t)symbol];
        }
        if (root_weight == 0) return fail("CompressedBG empty Huffman tree");
        int root = -1;
        for (size_t iter = 0; iter < 256; ++iter) {
            int child[2] = {-1, -1}; uint64_t combined = 0;
            for (int which = 0; which < 2; ++which) {
                uint64_t min_weight = UINT64_MAX;
                for (size_t i = 0; i < nodes.size(); ++i) {
                    if (nodes[i].valid && nodes[i].weight < min_weight) { min_weight = nodes[i].weight; child[which] = (int)i; }
                }
                if (child[which] >= 0) { nodes[(size_t)child[which]].valid = false; combined += nodes[(size_t)child[which]].weight; }
            }
            nodes.push_back(HuffNode{child[0], child[1], -1, combined, true});
            root = (int)nodes.size() - 1;
            if (combined >= root_weight) break;
        }
        if (root < 0 || nodes[(size_t)root].left < 0 || nodes[(size_t)root].right < 0) return fail("CompressedBG Huffman tree invalid");
        const size_t bit_offset = 0x30 + (size_t)enc_len;
        if (bit_offset > size) return fail("CompressedBG bitstream offset outside file");
        BitReaderMSB bits(data + bit_offset, size - bit_offset);
        std::vector<uint8_t> packed; packed.reserve(intermediate_len);
        while (packed.size() < intermediate_len) {
            int node = root, steps = 0;
            while (nodes[(size_t)node].symbol < 0) {
                const int bit = bits.get_bit(); if (bit < 0 || ++steps > 64) return fail("CompressedBG Huffman stream truncated");
                node = bit ? nodes[(size_t)node].right : nodes[(size_t)node].left;
                if (node < 0 || (size_t)node >= nodes.size()) return fail("CompressedBG Huffman child invalid");
            }
            packed.push_back((uint8_t)nodes[(size_t)node].symbol);
        }
        const size_t pixel_size = (size_t)bpp / 8, stride = (size_t)width * pixel_size;
        const size_t image_size = stride * height;
        std::vector<uint8_t> pixels(image_size, 0);
        size_t src = 0, dst = 0; bool zero_run = false;
        while (dst < image_size) {
            uint32_t run = 0; unsigned shift = 0; uint8_t byte = 0;
            do {
                if (src >= packed.size() || shift >= 32) return fail("CompressedBG zero-run token truncated");
                byte = packed[src++]; run |= (uint32_t)(byte & 0x7f) << shift; shift += 7;
            } while (byte & 0x80);
            if (run > image_size - dst) return fail("CompressedBG zero-run exceeds pixels");
            if (!zero_run) {
                if (run > packed.size() - src) return fail("CompressedBG literal run truncated");
                std::copy_n(packed.data() + src, run, pixels.data() + dst); src += run;
            }
            dst += run; zero_run = !zero_run;
        }
        for (uint32_t y = 0; y < height; ++y) for (uint32_t x = 0; x < width; ++x) {
            const size_t offset = (size_t)y * stride + (size_t)x * pixel_size;
            for (size_t channel = 0; channel < pixel_size; ++channel) {
                int average = 0;
                if (x) average += pixels[offset + channel - pixel_size];
                if (y) average += pixels[offset + channel - stride];
                if (x && y) average /= 2;
                pixels[offset + channel] = (uint8_t)(pixels[offset + channel] + average);
            }
        }
        out = BgiImage{}; out.width = (int)width; out.height = (int)height; out.bpp = bpp; out.alpha = bpp == 32;
        out.rgba.resize((size_t)width * height * 4);
        for (size_t p = 0; p < (size_t)width * height; ++p) {
            const uint8_t* srcp = pixels.data() + p * pixel_size; uint8_t* dstp = out.rgba.data() + p * 4;
            if (bpp == 8) dstp[0] = dstp[1] = dstp[2] = srcp[0];
            else { dstp[0] = srcp[2]; dstp[1] = srcp[1]; dstp[2] = srcp[0]; }
            dstp[3] = bpp == 32 ? srcp[3] : 255;
        }
        return true;
    }
    if (data && size >= 8 && std::memcmp(data, "BSE 1.", 6) == 0) {
        if (err) *err = "BSE image recognized but decoder is not implemented";
        return false;
    }
    return image_bgi_raw(data, size, out, err);
}

// ============================================================================
// Round 5 runtime: BSI localization, BCS scenario VM support types, BP core.
// ============================================================================
namespace {

// ---------- BCS (scenario) value ----------
struct BcsVal {
    enum Kind { Int, Str, Addr, BaseOff } kind = Int;
    int32_t i = 0;
    std::string s;
};

// ---------- BSI localization packs (data07000.arc: sc/tc/jp/en/kr._bsi) ----------
// Layout (after DSC decompression), derived from the data files themselves:
//   u32 script_count
//   repeat script_count:
//     name\0
//     u32 entry_count
//     repeat entry_count: key\0 text\0        (UTF-8)
// Story scripts use sequential zero-padded keys ("000000", ...); the special
// tables "[name]", "[selection]", "[scenename]", "[system]" map Japanese
// source text to localized text and are stored as key -> value maps.
struct BsiPack {
    struct Table {
        std::vector<std::pair<std::string, std::string>> items;
        std::map<std::string, std::string> map;
    };
    bool ok = false;
    std::map<std::string, Table> tables;
};

bool bsi_parse(const std::vector<uint8_t>& d, BsiPack& out) {
    out = BsiPack{};
    if (d.size() < 4) return false;
    size_t pos = 0;
    auto rd32 = [&](uint32_t& v) -> bool {
        if (pos + 4 > d.size()) return false;
        v = le32(d.data() + pos); pos += 4; return true;
    };
    auto rdstr = [&](std::string& s) -> bool {
        size_t e = pos;
        while (e < d.size() && d[e]) ++e;
        if (e >= d.size()) return false;
        s.assign((const char*)d.data() + pos, e - pos);
        pos = e + 1;
        return true;
    };
    uint32_t count = 0;
    if (!rd32(count) || count > 4096) return false;
    for (uint32_t i = 0; i < count; ++i) {
        std::string name;
        if (!rdstr(name)) return false;
        uint32_t n = 0;
        if (!rd32(n) || n > 100000) return false;
        BsiPack::Table t;
        t.items.reserve(n);
        for (uint32_t j = 0; j < n; ++j) {
            std::string key, text;
            if (!rdstr(key) || !rdstr(text)) return false;
            t.map[key] = text;
            t.items.emplace_back(std::move(key), std::move(text));
        }
        out.tables[name] = std::move(t);
    }
    out.ok = true;
    return true;
}

// JP tables annotate kanji with ruby markup "<R よみ>漢字</R>" and encode line
// breaks as a literal backslash-n. Localized tables are plain UTF-8. Rendering
// keeps the base text (ruby reading dropped), converts "\n" to a newline.
std::string bsi_normalize_text(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '<') {
            if (i + 3 <= s.size() && s.compare(i, 3, "<R ") == 0) {
                size_t gt = s.find('>', i + 3);
                if (gt != std::string::npos) { i = gt; continue; }
            } else if (i + 3 <= s.size() && s.compare(i, 3, "<R>") == 0) {
                i += 2; continue;
            } else if (i + 4 <= s.size() && s.compare(i, 4, "</R>") == 0) {
                i += 3; continue;
            }
        } else if (s[i] == '\\' && i + 1 < s.size() && s[i + 1] == 'n') {
            out.push_back('\n'); ++i; continue;
        }
        out.push_back(s[i]);
    }
    return out;
}

// ---------- BP (._bp) opcode metadata ----------
// The opcode widths below follow the public BGI/Ethornell script format
// documentation (KlparetlR/Bgi_asdis, MIT licence: src/bp/bpop.py,
// src/bp/bpdis.py; see the licence assessment in the round-5 handoff). Only
// factual instruction-width/name data is reproduced here; the interpreter is
// VGEmu's own C++ implementation.
const uint8_t kBpFixedSize[256] = {
    2,3,5,0,3,3,3,0,2,2,2,2,3,0,0,3,
    1,1,0,3,1,0,1,1,5,3,0,0,4,3,3,0,
    1,1,1,1,1,1,1,1,1,1,1,1,0,0,0,0,
    1,1,1,1,1,1,0,0,1,1,1,0,2,0,2,0,
    1,0,1,1,1,1,1,1,1,1,0,0,0,0,0,0,
    1,1,1,1,1,1,1,1,1,1,1,1,0,1,1,1,
    1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,
    1,1,0,1,1,1,0,1,1,1,1,1,1,1,1,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,3,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,3,5,0,0,0,0,3,5,
    0,0,0,0,11,11,0,7,9,9,9,7,0,0,0,0,
};

inline int32_t bp_s16(const uint8_t* p) { return (int16_t)le16(p); }
inline int32_t bp_s32(const uint8_t* p) { return (int32_t)le32(p); }

bool bp_is_subop_group(int op) {
    switch (op) {
        case 0x7F: case 0x80: case 0x81: case 0x90: case 0x91: case 0x92:
        case 0xA0: case 0xB0: case 0xC0: case 0xD0: case 0xE0: case 0xFF:
            return true;
        default: return false;
    }
}

bool bp_is_var_op(int op) {
    switch (op) {
        case 0x03: case 0x0D: case 0x0E: case 0x12: case 0x15: case 0x1A: case 0x1B:
        case 0x1F: case 0x2C: case 0x2D: case 0x2E: case 0x2F: case 0x36: case 0x37:
        case 0x3B: case 0x3F: case 0xD5: case 0xD6: case 0xD7: case 0xD8: case 0xDA:
        case 0xDB: case 0xDC: case 0xDD: case 0xDE: case 0xDF: case 0xEA: case 0xEC:
        case 0xED: case 0xE2: case 0xE3: case 0xE4: case 0xE5: case 0xE6: case 0xE7:
        case 0xF0: case 0xF1: case 0xF2:
            return true;
        default: return false;
    }
}

// Returns the length of a SLEB128 at p (bounded); *value receives it.
size_t bp_sleb(const uint8_t* c, size_t n, size_t pos, int64_t* value) {
    int64_t result = 0; unsigned shift = 0; size_t i = pos;
    while (i < n && shift < 64) {
        const uint8_t b = c[i++];
        result |= (int64_t)(b & 0x7F) << shift;
        shift += 7;
        if (!(b & 0x80)) {
            if (shift < 64 && (b & 0x40)) result |= -(int64_t(1) << shift);
            if (value) *value = result;
            return i - pos;
        }
    }
    if (value) *value = result;
    return i - pos;
}


// Decode one BP instruction at pc. Returns its size (0 = invalid/truncated).
// kind: 0 = base opcode, 1 = native sub-op group, 2 = variable-length op.
int bp_decode(const uint8_t* c, size_t n, size_t pc, int& kind, int& sub, int64_t& imm) {
    kind = 0; sub = 0; imm = 0;
    if (pc >= n) return 0;
    const int op = c[pc];
    if (bp_is_subop_group(op)) {
        if (pc + 1 >= n) return 0;
        kind = 1; sub = c[pc + 1];
        return 2;
    }
    if (bp_is_var_op(op)) {
        kind = 2;
        const size_t p = pc + 1;
        auto need = [&](size_t k) { return pc + k <= n; };
        switch (op) {
            case 0x03: {  // pushx
                if (!need(2)) return 0;
                const int mode = (int8_t)c[p];
                if (mode >= 0) {
                    const int count = mode + 1; size_t q = p + 1;
                    for (int i = 0; i < count; ++i) {
                        if (q >= n) return 0;
                        int64_t v = 0; q += bp_sleb(c, n, q, &v);
                        if (i == 0) imm = v;
                    }
                    if (q - pc > n) return 0;
                    return (int)(q - pc);
                }
                if (mode & 0x7C) return 2;
                const int width = mode & 3;
                static const int wsize[4] = {1, 2, 4, 8};
                if (!need((size_t)(2 + wsize[width]))) return 0;
                if (width == 0) imm = (int8_t)c[p + 1];
                else if (width == 1) imm = bp_s16(c + p + 1);
                else if (width == 2) imm = bp_s32(c + p + 1);
                else imm = bp_s32(c + p + 1);
                return 2 + wsize[width];
            }
            case 0x0D: if (!need(3)) return 0; { int64_t v = 0; size_t k = bp_sleb(c, n, p, &v); if (p + k > n) return 0; imm = v; return (int)(1 + k); }
            case 0x0E: if (!need(4)) return 0; { int64_t v = 0; size_t k = bp_sleb(c, n, p + 2, &v); if (p + 2 + k > n) return 0; imm = v; return (int)(3 + k); }
            case 0x12: if (!need(3)) return 0; { int64_t v = 0; size_t k = bp_sleb(c, n, p, &v); if (p + k > n) return 0; imm = v; return (int)(1 + k); }
            case 0x15: {
                if (!need(2)) return 0;
                if (c[p] & 0x08) { if (!need(4)) return 0; imm = bp_s16(c + p + 1); return 4; }
                imm = c[p]; return 2;
            }
            case 0x1A: case 0x1B: if (!need(4)) return 0; { int64_t v = 0; size_t k = bp_sleb(c, n, p + 2, &v); if (p + 2 + k > n) return 0; imm = v; return (int)(3 + k); }
            case 0x1F: case 0x2C: case 0x2D: case 0x2E: case 0x2F: if (!need(3)) return 0; { int64_t v = 0; size_t k = bp_sleb(c, n, p, &v); if (p + k > n) return 0; imm = v; return (int)(1 + k); }
            case 0x36: if (!need(4)) return 0; { int64_t v = 0; size_t k = bp_sleb(c, n, p + 1, &v); if (p + 1 + k > n) return 0; imm = v; return (int)(2 + k); }
            case 0x37: if (!need(6)) return 0; { int64_t v = 0; size_t k = bp_sleb(c, n, p + 3, &v); if (p + 3 + k > n) return 0; imm = v; return (int)(4 + k); }
            case 0x3B: if (!need(4)) return 0; imm = bp_s16(c + p + 1); return 4;
            case 0x3F: if (!need(4)) return 0; { int64_t v = 0; size_t k = bp_sleb(c, n, p + 1, &v); if (p + 1 + k > n) return 0; imm = v; return (int)(2 + k); }
            case 0xD5: case 0xD8: if (!need(4)) return 0; { int64_t v = 0; size_t k = bp_sleb(c, n, p + 2, &v); if (p + 2 + k > n) return 0; imm = v; return (int)(3 + k); }
            case 0xD6: if (!need(5)) return 0; { int64_t v = 0; size_t k = bp_sleb(c, n, p + 2, &v); if (p + 2 + k > n) return 0; imm = v; return (int)(3 + k); }
            case 0xD7: if (!need(7)) return 0; { int64_t v = 0; size_t k = bp_sleb(c, n, p + 4, &v); if (p + 4 + k > n) return 0; imm = v; return (int)(5 + k); }
            case 0xDA: if (!need(5)) return 0; { int64_t v = 0; size_t k = bp_sleb(c, n, p + 3, &v); if (p + 3 + k > n) return 0; imm = v; return (int)(4 + k); }
            case 0xDB: if (!need(7)) return 0; { int64_t v = 0; size_t k0 = bp_sleb(c, n, p + 3, &v); size_t k1 = bp_sleb(c, n, p + 3 + k0, &v); if (p + 3 + k0 + k1 > n) return 0; return (int)(4 + k0 + k1); }
            case 0xDC: if (!need(7)) return 0; { int64_t v = 0; size_t k = bp_sleb(c, n, p + 5, &v); if (p + 5 + k > n) return 0; imm = v; return (int)(6 + k); }
            case 0xDD: if (!need(9)) return 0; { int64_t v = 0; size_t k0 = bp_sleb(c, n, p + 5, &v); size_t k1 = bp_sleb(c, n, p + 5 + k0, &v); if (p + 5 + k0 + k1 > n) return 0; return (int)(6 + k0 + k1); }
            case 0xDE: if (!need(5)) return 0; return 5;
            case 0xDF: if (!need(7)) return 0; { int64_t v = 0; size_t k = bp_sleb(c, n, p + 4, &v); if (p + 4 + k > n) return 0; return (int)(5 + k); }
            case 0xE2: case 0xE3: { if (!need(2)) return 0; int count = c[p] + 1; if (!need((size_t)(2 + count * 2))) return 0; return 2 + count * 2; }
            case 0xE4: case 0xE5: case 0xE6: case 0xE7: if (!need(5)) return 0; { int64_t v = 0; size_t k = bp_sleb(c, n, p + 2, &v); if (p + 2 + k > n) return 0; imm = v; return (int)(3 + k); }
            case 0xEA: if (!need(7)) return 0; { int64_t v = 0; size_t k = bp_sleb(c, n, p + 4, &v); if (p + 4 + k > n) return 0; imm = v; return (int)(5 + k); }
            case 0xEC: if (!need(3)) return 0; { int64_t v = 0; size_t k = bp_sleb(c, n, p, &v); if (p + k > n) return 0; imm = v; return (int)(1 + k); }
            case 0xED: if (!need(4)) return 0; { int64_t v = 0; size_t k = bp_sleb(c, n, p + 2, &v); if (p + 2 + k > n) return 0; imm = v; return (int)(3 + k); }
            case 0xF0: if (!need(8)) return 0; { int64_t v = 0; size_t k = bp_sleb(c, n, p + 6, &v); if (p + 6 + k > n) return 0; imm = v; return (int)(7 + k); }
            case 0xF1: if (!need(6)) return 0; { int64_t v = 0; size_t k = bp_sleb(c, n, p + 4, &v); if (p + 4 + k > n) return 0; imm = v; return (int)(5 + k); }
            case 0xF2: if (!need(8)) return 0; { int64_t v = 0; size_t k = bp_sleb(c, n, p + 6, &v); if (p + 6 + k > n) return 0; imm = v; return (int)(7 + k); }
            default: return 0;
        }
    }
    const int sz = kBpFixedSize[op];
    if (!sz || pc + (size_t)sz > n) return 0;
    if (sz >= 3 && op != 0x0C && op != 0x0F && op != 0x19 && op != 0x1C && op != 0x1D && op != 0x1E &&
        op != 0x3C && op != 0x3E && op != 0xD4 && op != 0xE8 && op != 0xE9 && op != 0xEE && op != 0xEF &&
        op != 0xF4 && op != 0xF5 && op != 0xF7 && op != 0xF8 && op != 0xF9 && op != 0xFA && op != 0xFB) {
        if (op == 0x01 || op == 0x04 || op == 0x05 || op == 0x06 || op == 0x13) imm = bp_s16(c + pc + 1);
        else if (op == 0x02 || op == 0x18) imm = bp_s32(c + pc + 1);
    }
    return sz;
}

// BP core VM. This is a compact, self-consistent execution model for the base
// stack/frame instruction subset (arithmetic, comparisons, branches, calls,
// sparse frame memory). Native sub-op selectors (0x7F/0x80/... groups) are
// not the retail native API: they are counted and return 0. Verification is
// done with synthetic bytecode in bp_self_test(); real scripts can be decoded
// and optionally traced with bp_inspect().
// Native selector ABI contracts (argc = operand-ring values popped, outputs =
// values pushed back) for the 375 selectors actually referenced by the 86
// dgg ._bp scripts. Counts were derived by reading the public behaviour
// reference of the native dispatch tables in xmoezzz/ethornell-rs
// (MPL-2.0, read-only reference; see G:/VGEmuTmp/bgi6/SUMMARY.md). Only the
// numeric contract per selector is reproduced here as a factual table.
struct BpAbiEntry { uint16_t key; uint8_t argc; uint8_t outputs; };
static const BpAbiEntry kBpAbiUsed[] = {
    {0x8000, 1, 0},
    {0x8002, 1, 1},
    {0x8004, 0, 1},
    {0x8006, 1, 0},
    {0x8007, 2, 0},
    {0x8008, 0, 2},
    {0x800C, 1, 0},
    {0x800D, 0, 2},
    {0x800F, 0, 1},
    {0x8011, 1, 1},
    {0x8012, 1, 1},
    {0x8014, 1, 0},
    {0x8015, 1, 0},
    {0x8016, 0, 0},
    {0x8017, 0, 1},
    {0x8018, 1, 0},
    {0x8019, 1, 0},
    {0x801A, 1, 1},
    {0x801B, 2, 0},
    {0x801C, 1, 1},
    {0x801F, 6, 0},
    {0x8020, 1, 1},
    {0x8021, 1, 1},
    {0x8025, 5, 1},
    {0x8027, 2, 1},
    {0x8028, 1, 1},
    {0x802A, 1, 1},
    {0x802B, 5, 1},
    {0x8030, 3, 1},
    {0x8031, 5, 1},
    {0x8032, 3, 1},
    {0x8033, 2, 1},
    {0x8034, 2, 1},
    {0x8035, 2, 1},
    {0x8036, 1, 0},
    {0x8037, 1, 0},
    {0x8038, 2, 1},
    {0x8039, 1, 1},
    {0x803B, 6, 1},
    {0x803D, 2, 1},
    {0x8040, 2, 1},
    {0x8041, 0, 1},
    {0x8044, 5, 1},
    {0x8046, 0, 1},
    {0x8047, 1, 1},
    {0x8048, 2, 0},
    {0x8049, 1, 1},
    {0x804A, 3, 0},
    {0x804B, 2, 1},
    {0x804C, 4, 1},
    {0x8050, 1, 0},
    {0x8052, 1, 0},
    {0x8058, 1, 0},
    {0x805A, 0, 1},
    {0x805C, 3, 0},
    {0x805E, 1, 0},
    {0x805F, 0, 0},
    {0x8060, 3, 0},
    {0x8061, 0, 1},
    {0x8062, 2, 0},
    {0x8063, 1, 0},
    {0x8064, 1, 0},
    {0x8065, 0, 0},
    {0x8066, 1, 0},
    {0x8067, 1, 0},
    {0x8068, 1, 0},
    {0x8069, 0, 0},
    {0x806A, 0, 0},
    {0x8070, 1, 1},
    {0x8074, 1, 0},
    {0x8080, 0, 3},
    {0x8081, 0, 1},
    {0x8082, 3, 0},
    {0x8083, 3, 0},
    {0x8084, 1, 1},
    {0x8085, 1, 1},
    {0x8088, 2, 1},
    {0x808A, 4, 1},
    {0x808B, 3, 1},
    {0x8098, 3, 1},
    {0x8099, 1, 1},
    {0x809A, 2, 1},
    {0x809C, 2, 1},
    {0x809D, 3, 1},
    {0x80A0, 1, 1},
    {0x80A1, 2, 0},
    {0x80A8, 2, 1},
    {0x80AC, 3, 1},
    {0x80AF, 1, 1},
    {0x80C0, 3, 0},
    {0x80C1, 2, 1},
    {0x80C4, 4, 0},
    {0x80C5, 2, 1},
    {0x80D0, 2, 1},
    {0x80D1, 1, 1},
    {0x80D2, 3, 1},
    {0x80D3, 2, 1},
    {0x80D4, 4, 1},
    {0x80D9, 1, 1},
    {0x80DA, 3, 1},
    {0x80DB, 2, 1},
    {0x80DC, 2, 1},
    {0x80DD, 3, 1},
    {0x80E3, 1, 1},
    {0x80E8, 1, 0},
    {0x80FD, 0, 1},
    {0x810E, 1, 0},
    {0x8110, 2, 1},
    {0x8128, 3, 1},
    {0x8129, 2, 1},
    {0x812A, 4, 1},
    {0x812B, 3, 1},
    {0x812C, 4, 1},
    {0x812D, 4, 1},
    {0x8130, 5, 0},
    {0x8135, 2, 1},
    {0x8162, 1, 1},
    {0x8164, 2, 0},
    {0x81E9, 3, 0},
    {0x9000, 1, 0},
    {0x9001, 1, 0},
    {0x9002, 1, 0},
    {0x9003, 1, 0},
    {0x9004, 1, 0},
    {0x9005, 2, 0},
    {0x9006, 2, 0},
    {0x9007, 1, 0},
    {0x9008, 1, 0},
    {0x9009, 1, 0},
    {0x900C, 2, 0},
    {0x900D, 1, 0},
    {0x9010, 3, 0},
    {0x9011, 4, 0},
    {0x9012, 1, 1},
    {0x9013, 2, 0},
    {0x9014, 5, 0},
    {0x9015, 4, 0},
    {0x9016, 2, 1},
    {0x9017, 2, 1},
    {0x9018, 6, 0},
    {0x9019, 7, 0},
    {0x901E, 8, 0},
    {0x901F, 6, 0},
    {0x9020, 6, 0},
    {0x9022, 7, 0},
    {0x9023, 10, 0},
    {0x9028, 12, 0},
    {0x9029, 12, 0},
    {0x9030, 2, 0},
    {0x9031, 2, 0},
    {0x9032, 2, 0},
    {0x9033, 3, 0},
    {0x9034, 2, 0},
    {0x9035, 2, 0},
    {0x9036, 3, 0},
    {0x9037, 3, 0},
    {0x9038, 4, 0},
    {0x9039, 2, 0},
    {0x903A, 2, 0},
    {0x903C, 2, 0},
    {0x903D, 1, 1},
    {0x9043, 9, 0},
    {0x9047, 5, 0},
    {0x904A, 5, 0},
    {0x904C, 2, 0},
    {0x904D, 0, 1},
    {0x9050, 0, 1},
    {0x9051, 1, 0},
    {0x9053, 5, 0},
    {0x9054, 2, 0},
    {0x9055, 2, 0},
    {0x9056, 7, 0},
    {0x9057, 2, 0},
    {0x9058, 9, 0},
    {0x905A, 10, 0},
    {0x905C, 17, 0},
    {0x9060, 0, 1},
    {0x9061, 1, 0},
    {0x9064, 2, 0},
    {0x9065, 4, 0},
    {0x9066, 7, 0},
    {0x9080, 2, 1},
    {0x9081, 1, 0},
    {0x9083, 2, 0},
    {0x9084, 2, 0},
    {0x9085, 7, 0},
    {0x9086, 4, 0},
    {0x9087, 2, 0},
    {0x9088, 5, 0},
    {0x9089, 2, 1},
    {0x9090, 6, 0},
    {0x9094, 1, 0},
    {0x9095, 2, 0},
    {0x9096, 2, 0},
    {0x9097, 2, 0},
    {0x9098, 2, 0},
    {0x9099, 1, 0},
    {0x909A, 3, 0},
    {0x909B, 2, 0},
    {0x909C, 1, 0},
    {0x909D, 3, 0},
    {0x909F, 1, 0},
    {0x90AF, 1, 0},
    {0x90B6, 2, 1},
    {0x90B7, 2, 1},
    {0x90B8, 1, 1},
    {0x90B9, 1, 1},
    {0x90BA, 2, 1},
    {0x90BC, 2, 1},
    {0x90BF, 2, 1},
    {0x90D0, 1, 1},
    {0x90D1, 1, 0},
    {0x90D5, 3, 0},
    {0x90D6, 3, 0},
    {0x90D7, 1, 2},
    {0x90D8, 3, 0},
    {0x90D9, 3, 0},
    {0x90DA, 1, 1},
    {0x90DB, 0, 1},
    {0x90DD, 1, 1},
    {0x90DE, 1, 0},
    {0x90DF, 1, 0},
    {0x90E0, 0, 1},
    {0x90E1, 1, 0},
    {0x90E4, 2, 0},
    {0x90E5, 4, 0},
    {0x90E8, 4, 0},
    {0x90E9, 2, 0},
    {0x90F1, 0, 0},
    {0x90F2, 0, 1},
    {0x90F3, 1, 0},
    {0x90F5, 1, 1},
    {0x90F6, 3, 1},
    {0x90F7, 2, 1},
    {0x910D, 1, 0},
    {0x9110, 5, 0},
    {0x9111, 2, 0},
    {0x9112, 6, 0},
    {0x9116, 7, 0},
    {0x911B, 5, 0},
    {0x911C, 5, 0},
    {0x911D, 5, 0},
    {0x911E, 4, 0},
    {0x911F, 2, 0},
    {0x9131, 2, 0},
    {0x9133, 4, 0},
    {0x9136, 4, 0},
    {0x9137, 4, 0},
    {0x9138, 3, 0},
    {0x913E, 4, 0},
    {0x913F, 2, 0},
    {0x9140, 9, 0},
    {0x9148, 3, 0},
    {0x9149, 3, 0},
    {0x914A, 4, 0},
    {0x9155, 2, 1},
    {0x9160, 0, 1},
    {0x9161, 1, 0},
    {0x9164, 2, 0},
    {0x9165, 6, 0},
    {0x9166, 4, 0},
    {0x9169, 3, 0},
    {0x9188, 7, 0},
    {0x9189, 2, 0},
    {0x918B, 2, 0},
    {0x918C, 3, 0},
    {0x918D, 1, 3},
    {0x918E, 1, 1},
    {0x9194, 2, 0},
    {0x9195, 2, 1},
    {0x9196, 1, 1},
    {0x9197, 5, 0},
    {0x9198, 6, 0},
    {0x9199, 1, 1},
    {0x919A, 2, 0},
    {0x919B, 7, 1},
    {0x919D, 15, 1},
    {0x919F, 2, 0},
    {0x91B8, 1, 1},
    {0x91BA, 2, 1},
    {0x91F1, 2, 1},
    {0x91F2, 1, 1},
    {0x91F6, 1, 1},
    {0x9201, 7, 0},
    {0x9210, 5, 0},
    {0x9214, 2, 0},
    {0x9215, 0, 0},
    {0x9217, 4, 1},
    {0x9219, 1, 1},
    {0x921E, 9, 1},
    {0x9288, 2, 0},
    {0x9289, 6, 0},
    {0x928C, 2, 0},
    {0x928E, 1, 0},
    {0x9290, 15, 0},
    {0x9291, 11, 0},
    {0x9298, 6, 0},
    {0x929C, 21, 1},
    {0x92F0, 6, 1},
    {0x92F1, 5, 0},
    {0x92F2, 5, 1},
    {0x92F4, 2, 1},
    {0x92F5, 2, 1},
    {0xA008, 2, 0},
    {0xA009, 2, 0},
    {0xA011, 5, 0},
    {0xA012, 7, 0},
    {0xA014, 2, 0},
    {0xA015, 2, 1},
    {0xA016, 3, 0},
    {0xA019, 2, 0},
    {0xA020, 3, 0},
    {0xA021, 5, 0},
    {0xA022, 1, 0},
    {0xA024, 3, 1},
    {0xA025, 1, 0},
    {0xA026, 2, 0},
    {0xA028, 5, 0},
    {0xB003, 2, 1},
    {0xB005, 1, 0},
    {0xB006, 0, 1},
    {0xB008, 7, 0},
    {0xB010, 5, 1},
    {0xB011, 1, 0},
    {0xB014, 2, 0},
    {0xB017, 1, 2},
    {0xB019, 6, 0},
    {0xB01C, 2, 0},
    {0xB020, 8, 0},
    {0xB021, 0, 1},
    {0xB022, 1, 1},
    {0xB024, 1, 0},
    {0xB025, 1, 0},
    {0xB026, 1, 0},
    {0xB027, 1, 1},
    {0xB080, 1, 0},
    {0xB082, 3, 1},
    {0xB08C, 4, 1},
    {0xB0C1, 2, 1},
    {0xB0C3, 2, 1},
    {0xB0C6, 2, 1},
    {0xC000, 2, 1},
    {0xC001, 1, 0},
    {0xC004, 2, 0},
    {0xC005, 6, 0},
    {0xC009, 2, 0},
    {0xC00A, 2, 0},
    {0xC00B, 10, 0},
    {0xC00C, 2, 0},
    {0xC00D, 2, 0},
    {0xC00F, 1, 0},
    {0xC010, 12, 0},
    {0xC018, 7, 0},
    {0xC01F, 1, 0},
    {0xC020, 4, 0},
    {0xC028, 4, 0},
    {0xC029, 16, 0},
    {0xC02D, 18, 0},
    {0xC040, 2, 1},
    {0xC041, 1, 0},
    {0xC042, 2, 0},
    {0xC043, 2, 0},
    {0xC044, 2, 0},
    {0xC045, 6, 0},
    {0xC046, 7, 0},
    {0xC047, 2, 0},
    {0xC048, 2, 0},
    {0xC049, 2, 0},
    {0xC04A, 2, 0},
    {0xC04B, 2, 0},
    {0xC04C, 4, 0},
    {0xC04D, 4, 0},
    {0xC04E, 2, 0},
    {0xC04F, 2, 0},
    {0xC0F0, 5, 1},
};
static const int kBpAbiUsedCount = (int)(sizeof(kBpAbiUsed) / sizeof(kBpAbiUsed[0]));
static bool bp_abi_lookup(int group, int sub, int& argc, int& outputs) {
    const uint16_t key = (uint16_t)(((group & 0xFF) << 8) | (sub & 0xFF));
    int lo = 0, hi = kBpAbiUsedCount - 1;
    while (lo <= hi) {
        const int mid = (lo + hi) / 2;
        if (kBpAbiUsed[mid].key == key) { argc = kBpAbiUsed[mid].argc; outputs = kBpAbiUsed[mid].outputs; return true; }
        if (kBpAbiUsed[mid].key < key) lo = mid + 1; else hi = mid - 1;
    }
    return false;
}

// BP core VM (round 7). Flat byte-addressable memory model driven by the
// observed 1.678 bytecode (liptrip.exe FileVersion 1.678 / Compatibility 1.72)
// and the public behaviour reference xmoezzz/ethornell-rs (MPL-2.0, read-only
// reference; see G:/VGEmuTmp/bgi7/SUMMARY.md). Addresses follow the target
// segment layout: frame pointers carry FRAME_SEGMENT (0x08000000), string
// literals carry CODE_SEGMENT (0x04000000). Engine-side memory is a sparse
// byte map so frame slots, heap buffers and absolute pointers share one
// namespace. Native selectors are modelled by contract: argc operands are
// popped and `outputs` values pushed back, with targeted behaviour for the
// file, sentence-table, module/thread and wait selectors used by title._bp.
struct BpVm {
    static constexpr uint32_t kFrameTag = 0x08000000u;
    static constexpr uint32_t kCodeTag = 0x04000000u;
    static constexpr uint32_t kHeapBase = 0x50000000u;
    static constexpr int32_t kFrameInit = 0x20000;

    const uint8_t* code = nullptr;
    size_t len = 0, pc = 0;
    std::vector<uint8_t> code_buf;  // unified code area: main image + appended BP modules
    std::vector<int32_t> st;
    std::unordered_map<uint32_t, uint8_t> mem;   // sparse flat memory (frame + heap + globals)
    std::vector<size_t> callstack;
    int32_t base = kFrameInit;
    int executed = 0, natives = 0, selector_known = 0, unsupported = 0;
    bool halted = false, stopped_unsupported = false, stopped_budget = false;
    bool clean_ret = false;
    bool yielded = false;
    int threads_started = 0, loops_detected = 0, code_calls = 0, code_rets = 0, yields_seen = 0;
    std::string trace;
    int trace_limit = 0;
    std::map<uint32_t, int> selector_hits;
    uint32_t heap_bump = 0, handle_next = 1;
    bool native_utf8 = false;   // 81:00 mode (0 = CP932, 1 = UTF-8)
    int native_utf8_mode = -1;  // last 81:00 argument observed (-1 = never called)
    static constexpr int kMaxOut = 16;

    // Optional host callbacks (empty in the synthetic self-test).
    std::function<bool(const std::string&, std::vector<uint8_t>&)> read_res;
    std::function<bool(const std::string&, uint64_t&)> stat_res;

    // ---- round 9: cooperative threads, waits and simulated engine tick ----
    // CThread model (facts from ethornell-rs native_contract_reference.rs,
    // MPL-2.0 read-only documentation): every BP program thread owns its own
    // pc/base/operand stack/call stack and a message FIFO (CThread+0x5C/60).
    // 80:5F ends the current cooperative pass; 80:5C/80:5A suspend the thread
    // until the engine tick reaches a deadline. Extra threads are created by
    // 80:44 LoadProgramThread. The main thread is tctx[0] (CThread id 1).
    struct ThreadCtx {
        size_t pc = 0;
        int32_t base = kFrameInit;
        std::vector<int32_t> st;
        std::vector<size_t> callstack;
        bool done = false;
        bool waiting = false;
        int wake_tick = 0;
        int wait_input = 0, wait_scope = 0;
        int timer_deadline = 0;        // CThread+0x84 (80:58 / 80:59 / 80:5A)
        std::vector<int32_t> inbox;    // message FIFO (80:48 / 80:4A / 80:4C)
        int id = 1;
        std::string name;
        bool started = false;
        int passes = 0, waits = 0, yields = 0, steps = 0, callbacks = 0;
        int state = 0;                 // 0 ready, 1 waiting
        bool clean = false, yielded_flag = false;
    };
    std::vector<ThreadCtx> tctx;
    int cur = 0;                       // current thread index into tctx
    int tick = 0;                      // simulated engine clock (ms)
    int instr_clock = 0, instr_per_ms = 4000;  // instructions per simulated millisecond
    int slice_quota = 20000, preemptions = 0;  // per-thread time slice (instructions per pass)
    uint32_t input_bits = 0;           // host-injected input event bits (headless: 0)
    int tick_step = 16;                // ms added by an idle cooperative pass
    int sim_passes = 0, sim_idle_passes = 0, sim_waits = 0, sim_resumes = 0, sim_yields = 0, sim_switches = 0;
    int msg_enq = 0, msg_deq = 0;      // message FIFO traffic counters (80:48/49/4A/4B/4C)
    int stop_reason = 0;               // 0 none, 1 clean ret, 2 time wait, 3 yield, 4 unsupported, 5 budget, 6 end, 7 thread exit
    bool exclusive_thread = false;
    int switch_request = 0;            // 80:5E target thread id (0 = none)
    std::vector<std::string> thread_events;  // bounded evidence log

    ThreadCtx grab_ctx() const {
        ThreadCtx t;
        t.pc = pc; t.base = base; t.st = st; t.callstack = callstack;
        return t;
    }
    void put_ctx(const ThreadCtx& t) {
        pc = t.pc; base = t.base; st = t.st; callstack = t.callstack;
    }
    void init_tctx() {
        if (!tctx.empty()) return;
        tctx.push_back(grab_ctx());
        tctx[0].id = 1; tctx[0].name = "main"; tctx[0].started = true;
        cur = 0;
    }
    void save_cur() { if (!tctx.empty() && cur >= 0 && cur < (int)tctx.size()) { ThreadCtx& t = tctx[(size_t)cur]; t.pc = pc; t.base = base; t.st = st; t.callstack = callstack; } }
    void load_cur(int i) { cur = i; put_ctx(tctx[(size_t)i]); }
    void ev(const std::string& s) { if (thread_events.size() < 2000) thread_events.push_back(s); }
    int find_thread(int32_t id) const {
        if (id == 0) id = 1;  // handle 0 addresses the script (main) thread
        for (size_t i = 0; i < tctx.size(); ++i) if (tctx[i].id == id) return (int)i;
        return -1;
    }

    // Observations recorded for evidence output.
    struct ModuleRec { std::string archive, file; int stack_depth = 0; bool called = false; int handle = 0; size_t start = 0, end = 0; };
    std::map<int, size_t> mediation;            // FF F0 script_load slots -> code offset
    std::vector<std::string> mediation_loaded;  // "slot=0x40 archive:file @start"
    std::vector<std::string> module_calls;      // ff NN slot invocations
    // Decode a BP module from the overlay and append its code to the unified
    // code area (FF F0 mediation programs and 80:40 LoadProgramModule).
    // Returns the unified code offset (0 = not loadable).
    size_t append_bp_module(const std::string& archive, const std::string& file, size_t* end_out = nullptr) {
        (void)archive;
        std::vector<uint8_t> raw, dec;
        const uint8_t* ptr = nullptr; size_t cnt = 0;
        if (read_res && read_res(file, raw) && raw.size() >= 8) {
            if (raw.size() >= 16 && std::memcmp(raw.data(), "DSC FORMAT 1.00\0", 16) == 0) {
                std::string de;
                if (dsc_decompress(raw.data(), raw.size(), dec, &de)) { ptr = dec.data(); cnt = dec.size(); }
            } else { ptr = raw.data(); cnt = raw.size(); }
        }
        if (!ptr || cnt <= 8) return 0;
        const uint32_t hdr = le32(ptr);
        if (hdr < 4 || hdr >= cnt) return 0;
        while (code_buf.size() % 16) code_buf.push_back(0);
        const size_t start = code_buf.size();
        code_buf.insert(code_buf.end(), ptr + hdr, ptr + cnt);
        if (end_out) *end_out = code_buf.size();
        code = code_buf.data(); len = code_buf.size();
        return start;
    }
    std::vector<ModuleRec> modules;
    struct ThreadRec { std::string archive, file; int32_t slots = 0, code_bytes = 0, data_bytes = 0, id = 0; bool started = false; };
    std::vector<ThreadRec> threads;
    std::vector<std::string> module_loaded;    // "archive:file"
    std::vector<std::string> module_called;    // "archive:file"
    std::vector<std::string> symbols;          // "FileExists x -> 1", "FileSize ...", "ReadFileBytes ..."
    std::vector<std::string> sentence_tables;  // "len=.. ptr=.. head=hex -> 1"
    std::vector<std::string> namespace_tables; // "table=N count=K: [a] [b]"
    std::vector<std::string> scrip_messages;   // message()/ShowMessage texts
    std::vector<std::string> title_texts;      // 80:66 SetWindowTitle
    std::map<int, std::vector<std::string>> namespaces;
    int reads_ok = 0, reads_miss = 0, writes_bytes = 0, copies_bytes = 0, format_calls = 0;
    // Round 9: graph primitive observations (90:xx). The bitmap surface is
    // still an adapter; these counters/logs record what title._bp asks the
    // real engine's bitmap subsystem to load / create / blit.
    int g_load_bitmap = 0, g_create_bitmap = 0, g_blit = 0, g_region = 0, g_clone = 0, g_release = 0;
    std::vector<std::string> bitmap_loads;   // "load bmp=0x.. archive=[..] resource=[..]"
    std::vector<std::string> bitmap_specs;   // "create bmp=0x.. w=.. h=.. fmt=.." / "clone ..." / "region ..."

    // ---- round 12: real bitmap slots, display objects and icon-input items ----
    // Behaviour facts from the public ethornell-rs contract notes (MPL-2.0,
    // read-only): 90:10 loads a 0..0x3FFF bitmap slot from (archive, name);
    // 90:11/90:12 create/release; 90:16 writes {0, pitch, w, h, fmt, bpp};
    // 90:1F copies a source rectangle into another slot; 91:1F clones;
    // 90:18 blits source over destination at (x, y); 90:50/90:80 allocate
    // sprite (0x80000000|slot) and window (0xB0000000|slot) objects.
    struct BpBitmap { int w = 0, h = 0, fmt = 2; bool loaded = false; std::string res; };
    std::map<int, BpBitmap> bitmaps;
    struct BpGraphOp { uint8_t kind = 0; int a = 0, b = 0, c = 0, d = 0, e = 0, f = 0; std::string res; };
    // kinds: 1 load(a=slot), 2 create(a=slot,b=w,c=h,d=fmt), 3 region(a=dst,b=src,c=x,d=y,e=w,f=h),
    //        4 clone(a=dst,b=src), 5 blit(a=dst,b=x,c=y,d=src,e=mode,f=level), 6 fill(a=slot),
    //        7 release(a=slot)
    std::vector<BpGraphOp> graph_ops;
    std::vector<std::string> blit_log;
    void gop(const BpGraphOp& o) { if (graph_ops.size() < 8192) graph_ops.push_back(o); }
    struct BpSpriteObj { int x = 0, y = 0, bmp = -1, blend = 0, transp = 0, priority = 0, poff_x = 0, poff_y = 0; bool enabled = true, suppressed = false, configured = false; };
    std::map<int, BpSpriteObj> sprites;      // handle 0x80000000|slot -> sprite
    std::map<int, int> filter_handles;       // 0x90000000|slot -> 1
    struct BpWindowObj { int w = 0, h = 0, x = 0, y = 0, blend = 0, transp = 0, priority = 0, back_bmp = -1; int vx = 0, vy = 0, vw = 0, vh = 0; bool configured = false; };
    std::map<int, BpWindowObj> windows;      // handle 0xB0000000|slot -> window
    int default_priority = 0;
    // Host hook: resolve a real resource name to its decoded dimensions (w, h, format).
    std::function<bool(const std::string&, int&, int&, int&)> graph_resource;
    BpSpriteObj* sprite_at(int h) { auto it = sprites.find(h); return it == sprites.end() ? nullptr : &it->second; }
    BpWindowObj* window_at(int h) { auto it = windows.find(h); return it == windows.end() ? nullptr : &it->second; }

    // Extended icon-input processor (91:B8 create / 91:BA configure / 90:BF pop).
    // Descriptor tree layout (40-byte root -> 64-byte groups -> 196-byte items)
    // as documented by the public contract notes; item rects come from
    // (x, y) plus the resolved normal bitmap size.
    struct BpInputItem { int group = 0, index = 0, ordinal = 0; int depth = 0, x = 0, y = 0, w = 0, h = 0; int normal = -1, hover = -1, selected = -1, hover_selected = -1, mask = -1; int flags = 0; bool selected_now = false; };
    struct BpInputGroup { int index = 0, nav_cols = 0, initial_item = -1, selection_enabled = 0, pointer_selection = 0, pointer_activation = 0, exclusion_key = -1, ext_flags = 0; bool selection_on = false; };
    struct BpInputProcessor {
        int handle = 0;
        bool extended = true, configured = false, pointer_enabled = true;
        int initial_group = -1, current_group = -1, current_item = -1, hover_item = -1;
        std::vector<BpInputGroup> groups;
        std::vector<BpInputItem> items;
        std::vector<std::array<int32_t, 3>> events;   // FIFO [code, payload, parameter]
        int state = 0, state_group = -1, state_item = -1;
    };
    std::map<int, BpInputProcessor> input_procs;
    std::vector<std::string> icon_trace;
    int icon_proc_next = 1;
    uint32_t graph_events_emitted = 0;
    int graph_events_popped = 0, icon_polls = 0;
    int parse_extended_input_descriptor(BpInputProcessor& p, uint32_t root) {
        // 40-byte root: +0 group count, +4 groups pointer, +8 initial group,
        // +12..+39 seven i32 flags; +0x20 == 0 enables pointer processing.
        p.groups.clear(); p.items.clear();
        if (!root) return 3;
        const int group_count = std::max(0, std::min(256, rd_int(root, 2)));
        const uint32_t groups_ptr = (uint32_t)rd_int(root + 4u, 2);
        p.initial_group = rd_int(root + 8u, 2);
        p.pointer_enabled = rd_int(root + 32u, 2) == 0;
        p.current_group = p.initial_group;
        if (!groups_ptr) { p.configured = true; return 0; }
        int ordinal = 0;
        for (int g = 0; g < group_count; ++g) {
            const uint32_t gp = groups_ptr + (uint32_t)g * 64u;
            const int raw_count = rd_int(gp, 2);
            const int region_count = std::min(256, raw_count & 0xffff);
            const uint32_t regions_ptr = (uint32_t)rd_int(gp + 8u, 2);
            BpInputGroup gr;
            gr.index = g; gr.nav_cols = rd_int(gp + 4u, 2); gr.initial_item = rd_int(gp + 12u, 2);
            gr.selection_enabled = rd_int(gp + 20u, 2) != 0;
            gr.pointer_selection = rd_int(gp + 24u, 2) != 0;
            gr.pointer_activation = rd_int(gp + 28u, 2) != 0;
            gr.exclusion_key = rd_int(gp + 32u, 2);
            gr.ext_flags = rd_int(gp + 60u, 2);
            gr.selection_on = gr.selection_enabled;
            p.groups.push_back(gr);
            if (!regions_ptr) continue;
            for (int i = 0; i < region_count; ++i) {
                const uint32_t ip = regions_ptr + (uint32_t)i * 196u;
                BpInputItem it;
                it.group = g; it.index = i; it.ordinal = ordinal++;
                const int first = rd_int(ip, 2);
                it.depth = rd_int(ip + 4u, 2);
                it.x = rd_int(ip + 8u, 2); it.y = rd_int(ip + 12u, 2);
                it.normal = rd_int(ip + 32u, 2); it.hover = rd_int(ip + 36u, 2);
                it.selected = rd_int(ip + 40u, 2); it.hover_selected = rd_int(ip + 44u, 2);
                it.mask = first == 0 ? -2 : rd_int(ip + 48u, 2);
                it.flags = rd_int(ip + 192u, 2);
                auto bt = bitmaps.find(it.normal);
                if (bt != bitmaps.end()) { it.w = bt->second.w; it.h = bt->second.h; }
                it.selected_now = (i == p.groups[(size_t)g].initial_item);
                p.items.push_back(it);
            }
            if (p.groups[(size_t)g].initial_item >= 0) {
                bool ok = false;
                for (const auto& it : p.items) if (it.group == g && it.index == p.groups[(size_t)g].initial_item && it.depth != 0) ok = true;
                if (!ok) { p.groups[(size_t)g].initial_item = -1; for (auto& it : p.items) if (it.group == g) it.selected_now = false; }
            }
        }
        p.configured = true;
        return 0;
    }
    std::function<void(int processor, int code, int payload, int param)> on_input_event;
    void push_input_event(int processor, int code, int payload, int param) {
        auto it = input_procs.find(processor);
        if (it == input_procs.end()) return;
        if (it->second.events.size() >= 256) return;
        it->second.events.push_back({code, payload, param});
        ++graph_events_emitted;
    }

    struct StepRec { uint32_t at; uint8_t op; uint8_t sub; };
    std::vector<StepRec> recent;  // ring of last executed instructions (debug/evidence)
    void note_step(size_t at, int op, int kind, int sub) {
        StepRec r{(uint32_t)at, (uint8_t)op, (uint8_t)(kind == 1 ? sub : 0)};
        recent.push_back(r);
        if (recent.size() > 64) recent.erase(recent.begin());
    }
    std::string recent_text() const {
        std::string o;
        for (const auto& r : recent) {
            char b[32];
            if (r.sub) std::snprintf(b, sizeof b, "%05x:%02x/%02x ", (unsigned)r.at, (unsigned)r.op, (unsigned)r.sub);
            else std::snprintf(b, sizeof b, "%05x:%02x ", (unsigned)r.at, (unsigned)r.op);
            o += b;
        }
        return o;
    }

    void push(int32_t v) { st.push_back(v); }
    int32_t pop() { if (st.empty()) return 0; int32_t v = st.back(); st.pop_back(); return v; }

    // ---- sparse byte memory -------------------------------------------------
    uint8_t rd8(uint32_t a) const {
        if (a >= kCodeTag && (size_t)(a - kCodeTag) < len) return code[(size_t)(a - kCodeTag)];
        auto it = mem.find(a);
        return it == mem.end() ? (uint8_t)0 : it->second;
    }
    void wr8(uint32_t a, uint8_t v) {
        if (a >= kCodeTag && (size_t)(a - kCodeTag) < len) return;  // code image is immutable
        mem[a] = v;
        ++writes_bytes;
    }
    int32_t rd_int(uint32_t a, int w) const {
        if (w <= 0) return (int32_t)(int8_t)rd8(a);
        if (w == 1) return (int32_t)(int16_t)(uint16_t)((uint16_t)rd8(a) | ((uint16_t)rd8(a + 1) << 8));
        return (int32_t)((uint32_t)rd8(a) | ((uint32_t)rd8(a + 1) << 8) | ((uint32_t)rd8(a + 2) << 16) | ((uint32_t)rd8(a + 3) << 24));
    }
    void wr_int(uint32_t a, int w, int32_t v) {
        const int n = w >= 2 ? 4 : (w == 1 ? 2 : 1);
        for (int i = 0; i < n; ++i) wr8(a + (uint32_t)i, (uint8_t)(((uint32_t)v >> (8 * i)) & 0xff));
    }
    static int width_sel(int sel) { return sel == 2 ? 2 : (sel == 1 ? 1 : 0); }
    uint32_t frame_addr(uint32_t disp) const { return kFrameTag | (uint32_t)(base - (int32_t)disp); }
    uint32_t code_ptr(size_t at, int64_t rel) const { return kCodeTag + (uint32_t)((int64_t)at + rel); }
    std::string read_cstr(uint32_t a, size_t maxn = 8192) const {
        std::string s;
        if (!a) return s;
        for (size_t i = 0; i < maxn; ++i) { const uint8_t b = rd8(a + (uint32_t)i); if (!b) break; s.push_back((char)b); }
        return s;
    }
    void write_cstr(uint32_t a, const std::string& s) {
        if (!a) return;
        for (size_t i = 0; i < s.size(); ++i) wr8(a + (uint32_t)i, (uint8_t)s[i]);
        wr8(a + (uint32_t)s.size(), 0);
    }
    uint32_t heap_alloc(int32_t size) {
        if (size <= 0) size = 1;
        const uint32_t p = kHeapBase + heap_bump;
        heap_bump += ((uint32_t)size + 15u) & ~15u;
        return p;
    }

    // ---- comparisons / predicates ------------------------------------------
    static int bp_pred(int mode, int32_t a, int32_t b) {
        switch (mode & 0x0f) {
            case 0: return a == b;
            case 1: return a != b;
            case 2: return a < b;
            case 3: return a <= b;
            case 4: return a >= b;
            case 5: return a > b;
            case 6: return a & b;
            case 7: return a | b;
            case 8: return a != 0 && b != 0;
            case 9: return a != 0 || b != 0;
            default: return 0;
        }
    }
    // jcmp / cmp_imm_jc branch condition: bit 0x80 selects "jump when the
    // predicate is true"; without it the predicate is inverted.
    static bool branch_taken(int mode, int pred) { return (pred != 0) == ((mode & 0x80) != 0); }
    // jc predicate bits (kind = flag & 7): 0 nonzero, 1 zero, 2 >0, 3 >=0, 4 <=0, 5 <0.
    static bool jc_take(int flag, int32_t cond) {
        switch (flag & 7) {
            case 0: return cond != 0;
            case 1: return cond == 0;
            case 2: return cond > 0;
            case 3: return cond >= 0;
            case 4: return cond <= 0;
            case 5: return cond < 0;
            default: return false;
        }
    }

    void tr(const std::string& s) { if ((int)trace.size() < trace_limit) { trace += s; trace += '\n'; } }

    // ---- sprintf subset (enough for script formatting: %s %d %i %u %x %X %c %%) ----
    std::string render_sprintf(const std::string& fmt) {
        ++format_calls;
        std::string out;
        size_t i = 0;
        while (i < fmt.size()) {
            const char c = fmt[i++];
            if (c != '%') { out.push_back(c); continue; }
            if (i >= fmt.size()) break;
            std::string flags;
            while (i < fmt.size() && std::strchr("-+ #0", fmt[i])) flags.push_back(fmt[i++]);
            int width = 0;
            if (i < fmt.size() && fmt[i] == '*') { ++i; width = pop(); }
            else while (i < fmt.size() && fmt[i] >= '0' && fmt[i] <= '9') { width = width * 10 + (fmt[i++] - '0'); }
            int prec = -1;
            if (i < fmt.size() && fmt[i] == '.') { ++i; prec = 0; while (i < fmt.size() && fmt[i] >= '0' && fmt[i] <= '9') prec = prec * 10 + (fmt[i++] - '0'); }
            while (i < fmt.size() && (fmt[i] == 'l' || fmt[i] == 'h' || fmt[i] == 'I' || fmt[i] == 'z')) ++i;
            if (i >= fmt.size()) break;
            const char spec = fmt[i++];
            std::string piece;
            if (spec == '%') { out.push_back('%'); continue; }
            if (spec == 's') {
                const int32_t p = pop();
                std::string s = read_cstr((uint32_t)p, 4096);
                if (prec >= 0 && (int)s.size() > prec) s.resize((size_t)prec);
                piece = s;
            } else if (spec == 'c') {
                const int32_t v = pop(); piece.push_back((char)v);
            } else if (spec == 'd' || spec == 'i' || spec == 'u' || spec == 'x' || spec == 'X' || spec == 'o') {
                const int32_t v = pop();
                char buf[64];
                if (spec == 'x') std::snprintf(buf, sizeof buf, "%x", (unsigned)v);
                else if (spec == 'X') std::snprintf(buf, sizeof buf, "%X", (unsigned)v);
                else if (spec == 'o') std::snprintf(buf, sizeof buf, "%o", (unsigned)v);
                else if (spec == 'u') std::snprintf(buf, sizeof buf, "%u", (unsigned)v);
                else std::snprintf(buf, sizeof buf, "%d", v);
                piece = buf;
            } else if (spec == 'f' || spec == 'g') {
                // Scripts pass 16.16 fixed values for %f in BGI.
                const int32_t v = pop();
                char buf[64];
                std::snprintf(buf, sizeof buf, spec == 'f' ? "%.4f" : "%g", (double)v / 65536.0);
                piece = buf;
            } else {
                out.push_back('%'); out.push_back(spec); continue;
            }
            if (width > (int)piece.size()) {
                const bool left = flags.find('-') != std::string::npos;
                const char pad = (flags.find('0') != std::string::npos && spec != 's') ? '0' : ' ';
                std::string padstr((size_t)(width - (int)piece.size()), pad);
                piece = left ? piece + padstr : padstr + piece;
            }
            out += piece;
        }
        return out;
    }

    // ---- native selector contract modelling ---------------------------------
    int64_t do_native(int op, int sub) {
        ++natives;
        const uint32_t skey = ((uint32_t)op << 8) | (uint32_t)(sub & 0xFF);
        selector_hits[skey]++;
        if (op == 0xFF) {
            // User mediation programs (ipl._bp registers slots with FF F0;
            // FF NN calls the program; FF F1 frees a slot).
            if (sub == 0xF0) {
                ++selector_known;
                const int32_t slot = pop();
                const uint32_t archp = (uint32_t)pop(), filep = (uint32_t)pop();
                const std::string arch = read_cstr(archp, 512), file = read_cstr(filep, 512);
                const size_t start = append_bp_module(arch, file);
                if (start && slot >= 0 && slot < 0xF0) mediation[slot] = start;
                mediation_loaded.push_back("slot=" + std::to_string(slot) + " " + arch + ":" + file + " @" + std::to_string(start));
                return -1;
            }
            if (sub == 0xF1) { ++selector_known; const int32_t slot = pop(); mediation.erase(slot); return -1; }
            auto it = mediation.find(sub);
            if (it != mediation.end() && it->second < len) {
                ++selector_known;
                module_calls.push_back("ff:" + std::to_string(sub) + " -> " + std::to_string(it->second));
                if (callstack.size() < 4096) callstack.push_back(pc + 2);  // return to the instruction after FF NN
                return (int64_t)it->second;
            }
            // Unregistered mediation slot: both built-in mediation programs
            // (loadbmpdx 0x40 / loadsysbmp 0x41) take 3 operands and return one value.
            pop(); pop(); pop(); push(0);
            module_calls.push_back("ff:" + std::to_string(sub) + " (unregistered)");
            return -1;
        }
        int argc = 0, outputs = 0;
        bool known = bp_abi_lookup(op, sub, argc, outputs);
        if (!known) {
            // sys2 selectors present in the 1.678 generation (liptrip.exe
            // FileVersion 1.678): Amachoco-family contracts (argc, outputs),
            // read as a behaviour fact from ethornell-rs native_abi.rs.
            switch (skey) {
                case 0x8053: argc = 0; outputs = 0; known = true; break;  // ArmNextBinaryAsync
                case 0x8059: argc = 1; outputs = 1; known = true; break;  // SetAndQueryThreadTimer
                case 0x805D: argc = 1; outputs = 0; known = true; break;  // SetExclusiveThread
                case 0x8100: argc = 1; outputs = 1; known = true; break;  // native string encoding: 1=UTF-8, 0=CP932 -> valid
                case 0x8121: argc = 2; outputs = 0; known = true; break;  // CP932 -> UTF-8 convert (dst, src)
                case 0x81D8: argc = 2; outputs = 1; known = true; break;  // register sentence table (pointer, length) -> ok
                case 0x81DA: argc = 3; outputs = 1; known = true; break;  // lookup sentence (dst, group, key) -> bytes
                case 0x8127: argc = 1; outputs = 1; known = true; break;
                default: break;
            }
        }
        if (!known) { push(0); return -1; }   // unknown selector: opaque stub return
        ++selector_known;
        int32_t a[24];
        const int n = std::min(argc, 24);
        for (int i = 0; i < argc; ++i) { const int32_t v = pop(); if (i < n) a[i] = v; }
        int32_t out[kMaxOut];
        for (int i = 0; i < kMaxOut; ++i) out[i] = 0;
        int outn = outputs;
        const std::string s0 = argc > 0 ? read_cstr((uint32_t)a[0], 1024) : std::string();
        const std::string s1 = argc > 1 ? read_cstr((uint32_t)a[1], 1024) : std::string();
        switch (skey) {
            case 0x8001: out[0] = 0x1234; break;
            case 0x8002: { const uint32_t m = (uint32_t)a[0]; out[0] = (int32_t)(m ? (0x1234u % m) : 0); break; }  // RandMax
            case 0x8004: out[0] = (int32_t)(0x1000u + (uint32_t)tick); break;                                        // GetEngineTick (32-bit ms clock)
            case 0x800F: out[0] = 1; break;     // QueryWindowActive
            case 0x8017: out[0] = 1; break;     // QueryConfiguredInputGate
            case 0x801A: out[0] = 0; break;     // QueryInputEventBits (no input)
            case 0x8020: out[0] = (int32_t)heap_alloc(argc > 0 ? a[0] : 0x1000); break;  // Alloc
            case 0x8021: out[0] = 1; break;     // Free
            case 0x8030: {                      // ReadFileBytes(dst, archive, file)
                const int32_t dst = argc > 2 ? a[2] : 0;
                std::vector<uint8_t> raw;
                if (read_res && read_res(s1, raw) && !raw.empty()) {
                    std::vector<uint8_t> dec;
                    const uint8_t* ptr = raw.data(); size_t cnt = raw.size();
                    if (cnt >= 16 && std::memcmp(raw.data(), "DSC FORMAT 1.00\0", 16) == 0) {
                        std::string de;
                        if (dsc_decompress(raw.data(), raw.size(), dec, &de)) { ptr = dec.data(); cnt = dec.size(); }
                    }
                    const size_t lim = std::min<size_t>(cnt, 1u << 20);
                    if (dst) for (size_t i = 0; i < lim; ++i) wr8((uint32_t)dst + (uint32_t)i, ptr[i]);
                    out[0] = (int32_t)cnt; ++reads_ok;
                    symbols.push_back("ReadFileBytes " + s1 + " -> " + std::to_string(cnt) + " bytes");
                } else { out[0] = 0; ++reads_miss; symbols.push_back("ReadFileBytes " + s1 + " -> miss"); }
                break;
            }
            case 0x8033: out[0] = 0; break;     // DeleteFile: read-only model, never mutates the game dir
            case 0x8034: {                      // FileExists(archive, file)
                uint64_t sz = 0;
                const bool ex = (stat_res && !s0.empty() && stat_res(s0, sz));
                out[0] = ex ? 1 : 0;
                symbols.push_back("FileExists " + s0 + " -> " + (ex ? "1" : "0"));
                break;
            }
            case 0x8035: {                      // FileSize(archive, file)
                uint64_t sz = 0;
                const bool ex = (stat_res && !s0.empty() && stat_res(s0, sz));
                out[0] = ex ? (int32_t)sz : 0;
                symbols.push_back("FileSize " + s0 + " -> " + (ex ? std::to_string(sz) : std::string("0")));
                break;
            }
            case 0x8040: {                      // LoadProgramModule(archive, file): append module code, return its offset
                ModuleRec m; m.archive = s1; m.file = s0; m.handle = (int)modules.size();
                m.start = append_bp_module(s1, s0, &m.end);
                const bool ok = m.start != 0;
                if (ok) m.handle = (int)m.start;
                modules.push_back(m);
                module_loaded.push_back(s1 + ":" + s0 + (ok ? " @" + std::to_string(m.start) : std::string(" (missing)")));
                out[0] = ok ? (int32_t)m.start : 0;
                break;
            }
            case 0x8041: {                      // FreeLastProgramModule: roll back code end, push remaining module count (main counts)
                if (!modules.empty()) {
                    const ModuleRec& m = modules.back();
                    if (m.end > m.start && m.end == code_buf.size()) {
                        code_buf.resize(m.start);
                        code = code_buf.data(); len = code_buf.size();
                    }
                    modules.pop_back();
                }
                out[0] = (int32_t)(1 + modules.size());
                break;
            }
            case 0x8044: {                      // LoadProgramThread(archive, file, slots, code_bytes, data_bytes)
                // Pop order (BGI 1.622 contract): data_bytes, code_bytes, operand_slots, file, archive.
                ++threads_started;
                const std::string tfile = argc > 3 ? read_cstr((uint32_t)a[3], 512) : std::string();
                const std::string tarch = argc > 4 ? read_cstr((uint32_t)a[4], 512) : std::string();
                const int32_t tslots = argc > 2 ? a[2] : 0, tcode = argc > 1 ? a[1] : 0, tdata = argc > 0 ? a[0] : 0;
                threads.push_back({tarch, tfile, tslots, tcode, tdata, 0x2000 + threads_started, false});
                out[0] = 0x2000 + threads_started;
                symbols.push_back("LoadProgramThread " + tarch + ":" + tfile + " slots=" + std::to_string(tslots) + " code_bytes=" + std::to_string(tcode) + " data_bytes=" + std::to_string(tdata));
                // Round 9: create the executable thread context. Its module is
                // loaded into the unified code area; the thread enters at the
                // module's first instruction on its first scheduled pass.
                init_tctx();
                {
                    ThreadCtx nt;
                    nt.id = 0x2000 + threads_started;
                    nt.name = tarch + ":" + tfile;
                    nt.pc = append_bp_module(tarch, tfile);
                    nt.base = kFrameInit;
                    nt.started = false;
                    nt.state = 0;
                    ev("thread_create id=0x" + std::to_string((unsigned)nt.id) + " " + nt.name + " entry=" + std::to_string((unsigned)nt.pc));
                    tctx.push_back(nt);
                }
                break;
            }
            case 0x8046: out[0] = (cur >= 0 && cur < (int)tctx.size()) ? tctx[(size_t)cur].id : 1; break;  // CurrentThreadId
            case 0x8047: out[0] = ((argc > 0 && a[0] != 0) && find_thread(a[0]) >= 0) ? 1 : 0; break;  // ThreadExists (0 is never present)
            case 0x8048: {                      // EnqueueMessage(thread_or_program, message) -> appends to CThread+0x5C FIFO
                const int ti = (argc > 1 && a[1] != 0) ? find_thread(a[1]) : -1;
                if (ti >= 0 && argc > 0) { tctx[(size_t)ti].inbox.push_back(a[0]); ++msg_enq; }
                { char b[128]; std::snprintf(b, sizeof b, "enq from=t%d to=%d id0x%x msg=0x%x", (int)tctx[(size_t)cur].id, ti, (unsigned)(argc > 1 ? a[1] : 0), (unsigned)(argc > 0 ? a[0] : 0)); ev(b); }
                outn = 0;
                break;
            }
            case 0x8049: {                      // DequeueMessage(output_ptr) -> available
                const uint32_t outp = argc > 0 ? (uint32_t)a[0] : 0;
                ThreadCtx& self = tctx[(size_t)cur];
                if (!self.inbox.empty()) {
                    const int32_t v = self.inbox.front(); self.inbox.erase(self.inbox.begin());
                    if (outp) wr_int(outp, 2, v);
                    out[0] = 1; ++msg_deq;
                    if (self.inbox.size() < 16) { char b[96]; std::snprintf(b, sizeof b, "deq t%d msg=0x%x left=%d pc=%u", (int)self.id, (unsigned)v, (int)self.inbox.size(), (unsigned)pc); ev(b); }
                } else out[0] = 0;
                break;
            }
            case 0x804A: {                      // EnqueueMessageArray(handle, count, array_ptr)
                const uint32_t ptr = argc > 0 ? (uint32_t)a[0] : 0;
                const int cnt = argc > 1 ? a[1] : 0;
                const int ti = argc > 2 ? find_thread(a[2]) : -1;
                if (ti >= 0) for (int i = 0; i < cnt && i < 64; ++i) { tctx[(size_t)ti].inbox.push_back(rd_int(ptr + 4u * (uint32_t)i, 2)); ++msg_enq; }
                outn = 0;
                break;
            }
            case 0x804B: {                      // DequeueMessageArray(max_count, array_ptr) -> written
                const uint32_t ptr = argc > 0 ? (uint32_t)a[0] : 0;
                int cnt = argc > 1 ? a[1] : 0; if (cnt > 64) cnt = 64;
                ThreadCtx& self = tctx[(size_t)cur];
                int w = 0;
                while (w < cnt && !self.inbox.empty()) { const int32_t v = self.inbox.front(); self.inbox.erase(self.inbox.begin()); if (ptr) wr_int(ptr + 4u * (uint32_t)w, 2, v); ++w; ++msg_deq; }
                out[0] = w;
                break;
            }
            case 0x804C: {                      // InvokeThreadCallback(thread, a, b, c): queue on the target's procedure
                const int ti = (argc > 3 && a[3] != 0) ? find_thread(a[3]) : -1;
                if (ti >= 0) {
                    if (argc > 2) { tctx[(size_t)ti].inbox.push_back(a[2]); ++msg_enq; }
                    if (argc > 1) { tctx[(size_t)ti].inbox.push_back(a[1]); ++msg_enq; }
                    if (argc > 0) { tctx[(size_t)ti].inbox.push_back(a[0]); ++msg_enq; }
                    tctx[(size_t)ti].callbacks++;
                    { char b[160]; std::snprintf(b, sizeof b, "callback from=t%d to=t%d handle=0x%x a=0x%x b=0x%x c=0x%x", (int)tctx[(size_t)cur].id, (int)tctx[(size_t)ti].id, (unsigned)a[3], (unsigned)(argc > 2 ? a[2] : 0), (unsigned)(argc > 1 ? a[1] : 0), (unsigned)(argc > 0 ? a[0] : 0)); ev(b); }
                    out[0] = 1;
                } else out[0] = 0;
                break;
            }
            case 0x8050: outn = 0; break;       // SetSystemWaitState (dword_507688)
            case 0x8052: outn = 0; break;       // SetMainLoopWaitOverride
            case 0x8053: outn = 0; break;       // ArmNextBinaryAsync
            case 0x8058:                        // SetThreadTimer(duration): CThread+0x84 = now + duration
                if (argc > 0) tctx[(size_t)cur].timer_deadline = tick + a[0];
                outn = 0; break;
            case 0x8059: {                      // SetAndQueryThreadTimer(duration): deadline += duration; push remaining != 0
                ThreadCtx& self = tctx[(size_t)cur];
                if (argc > 0) self.timer_deadline += a[0];
                out[0] = (self.timer_deadline - tick) > 0 ? 1 : 0;
                break;
            }
            case 0x805A: {                      // WaitTiming(): remaining = thread.deadline - now; wait if positive; push remaining != 0
                ThreadCtx& self = tctx[(size_t)cur];
                const int rem = self.timer_deadline - tick;
                out[0] = rem > 0 ? 1 : 0;
                outn = 1;
                if (rem > 0) { self.waiting = true; self.wake_tick = tick + rem; self.wait_input = 0; self.waits++; sim_waits++; ++yields_seen; yielded = true; halted = true; stop_reason = 2; ev("wait_timing rem=" + std::to_string(rem)); }
                break;
            }
            case 0x805C: {                      // WaitTimingOrInput: pops scope, input flag, duration; CProcWaitTimingEx
                const int32_t scope = argc > 0 ? a[0] : 0;
                const int32_t input_en = argc > 1 ? a[1] : 0;
                const int32_t duration = argc > 2 ? a[2] : 0;
                ThreadCtx& self = tctx[(size_t)cur];
                outn = 0;
                if (duration > 0 || input_en != 0) {
                    self.waiting = true;
                    self.wake_tick = tick + (duration > 0 ? duration : 0);
                    self.wait_input = input_en != 0 ? 1 : 0;
                    self.wait_scope = scope;
                    self.waits++;
                    sim_waits++;
                    yielded = true; halted = true; ++yields_seen; stop_reason = 2;
                    char b[96]; std::snprintf(b, sizeof b, "wait_timing_or_input dur=%d input=%d scope=0x%x", duration, input_en, (unsigned)scope);
                    ev(std::string("t") + std::to_string(self.id) + " " + b);
                }
                break;
            }
            case 0x805D: exclusive_thread = argc > 0 && a[0] != 0; outn = 0; break;  // SetExclusiveThread
            case 0x805E: {                      // SwitchThread(thread_id): run that thread next in the same pass
                const int32_t id = argc > 0 ? a[0] : 0;
                const int ti = find_thread(id);
                if (ti >= 0 && id != 1) { switch_request = id; sim_switches++; }
                outn = 0;
                halt_pass(3);
                break;
            }
            case 0x805F:                        // Yield: end the current cooperative pass, resume at next instruction
                outn = 0; yielded = true; ++yields_seen; sim_yields++;
                if (cur >= 0 && cur < (int)tctx.size()) tctx[(size_t)cur].yields++;
                stop_reason = 3;
                halt_pass(3);
                break;
            case 0x8066: title_texts.push_back(s0); break;  // SetWindowTitle
            case 0x80DA: {                      // ReplaceStringNamespace(table_id, count, source)
                const int table = argc > 2 ? a[2] : 0;
                const int count = argc > 1 ? a[1] : 0;
                const uint32_t src = argc > 0 ? (uint32_t)a[0] : 0;
                if (count <= 0) { namespaces.erase(table); out[0] = 1; }
                else if (!src) out[0] = 0;
                else {
                    std::vector<std::string> vals; uint32_t cur = src;
                    for (int i = 0; i < count && i < 64; ++i) {
                        std::string s = read_cstr(cur, 512); vals.push_back(s); cur += (uint32_t)s.size() + 1;
                    }
                    namespaces[table] = vals;
                    std::string j = "table=" + std::to_string(table) + " count=" + std::to_string(vals.size()) + ":";
                    for (const auto& v : vals) j += "[" + v + "]";
                    namespace_tables.push_back(j);
                    out[0] = 1;
                }
                break;
            }
            case 0x80DC: {                      // InternStringNamespace(table_id, value)
                const int table = argc > 1 ? a[1] : 0;
                auto& v = namespaces[table];
                int idx = -1;
                for (size_t i = 0; i < v.size(); ++i) if (v[i] == s0) { idx = (int)i; break; }
                if (idx < 0) { idx = (int)v.size(); v.push_back(s0); }
                out[0] = idx;
                break;
            }
            case 0x80A1: break;                 // PostQueuedEvent
            case 0x80FD: out[0] = 0; break;     // QueryLauncherMode: normal game launch (0), launcher mode = 1
            case 0x80E3: out[0] = 0; break;     // ShellOpen: never launched
            case 0x8100: {                      // native string encoding (0=CP932, 1=UTF-8) -> valid
                const int mode = argc > 0 ? a[0] : 0;
                native_utf8_mode = mode;
                if (mode >= 0 && mode <= 1) native_utf8 = (mode == 1);
                out[0] = (mode >= 0 && mode <= 1) ? 1 : 0;
                break;
            }
            case 0x8121: break;                 // ConvertStringCp932ToUtf8(dst, src): bytes kept as-is in this model
            case 0x81D8: {                      // RegisterSentenceTable(pointer, length)
                const int32_t length = argc > 0 ? a[0] : 0;
                const uint32_t ptr = argc > 1 ? (uint32_t)a[1] : 0;
                bool ok = false; std::string head;
                if (length == 0 && ptr == 0) ok = true;
                else if (length > 0 && length < (1 << 22)) {
                    static const char* hx = "0123456789abcdef";
                    const size_t take = std::min<int>(length, 24);
                    for (size_t i = 0; i < take; ++i) { const uint8_t b = rd8(ptr + (uint32_t)i); head.push_back(hx[b >> 4]); head.push_back(hx[b & 15]); }
                    ok = true;
                }
                char pb[40]; std::snprintf(pb, sizeof pb, "0x%08x", (unsigned)ptr);
                sentence_tables.push_back("len=" + std::to_string(length) + " ptr=" + pb + " head=" + head + " -> " + (ok ? "1" : "0"));
                out[0] = ok ? 1 : 0;
                break;
            }
            case 0x81DA: out[0] = 0; break;     // LookupSentence(dst, group, key): miss -> script uses fallback text
            case 0x9009: default_priority = argc > 0 ? a[0] : 0; outn = 0; break;  // SetDefaultPriority
            case 0x9010: {                      // GraphLoadBitmap(slot, archive, resource): real size from overlay
                ++g_load_bitmap;
                const int32_t bmp = argc > 2 ? a[2] : 0;
                int w = 0, h = 0, fmt = 2;
                const bool ok = (graph_resource && bmp >= 0 && bmp < 0x4000 && !s0.empty()) ? graph_resource(s0, w, h, fmt) : false;
                if (ok) { BpBitmap b; b.w = w; b.h = h; b.fmt = fmt; b.loaded = true; b.res = s0; bitmaps[bmp] = b; }
                else bitmaps.erase(bmp);
                BpGraphOp o; o.kind = 1; o.a = bmp; o.b = ok ? w : 0; o.c = ok ? h : 0; o.res = s0; gop(o);
                if (bitmap_loads.size() < 64) {
                    char b[360]; std::snprintf(b, sizeof b, "load bmp=0x%x archive=[%s] resource=[%s] ok=%d w=%d h=%d", (unsigned)bmp, s1.c_str(), s0.c_str(), ok ? 1 : 0, w, h);
                    bitmap_loads.push_back(b);
                }
                break;
            }
            case 0x9011: {                      // GraphCreateBitmap(slot, width, height, format)
                ++g_create_bitmap;
                const int32_t bmp = argc > 3 ? a[3] : 0, w = argc > 2 ? a[2] : 0, h = argc > 1 ? a[1] : 0, fmt = argc > 0 ? a[0] : 0;
                const bool ok = bmp >= 0 && bmp < 0x4000 && w > 0 && w <= 8192 && h > 0 && h <= 8192;
                if (ok) { BpBitmap b; b.w = w; b.h = h; b.fmt = fmt == 7 ? 1 : fmt; bitmaps[bmp] = b; }
                BpGraphOp o; o.kind = 2; o.a = bmp; o.b = w; o.c = h; o.d = fmt; gop(o);
                if (bitmap_specs.size() < 64) {
                    char b[128]; std::snprintf(b, sizeof b, "create bmp=0x%x w=%d h=%d fmt=%d", (unsigned)bmp, w, h, fmt);
                    bitmap_specs.push_back(b);
                }
                break;
            }
            case 0x9012: {                      // GraphReleaseBitmap(slot) -> 1 when released
                ++g_release;
                const int32_t bmp = argc > 0 ? a[0] : -1;
                out[0] = bitmaps.erase(bmp) ? 1 : 0;
                BpGraphOp o; o.kind = 7; o.a = bmp; gop(o);
                break;
            }
            case 0x9013: {                      // GraphFillBitmap(bitmap, color)
                const int32_t bmp = argc > 1 ? a[1] : -1;
                BpGraphOp o; o.kind = 6; o.a = bmp; o.b = argc > 0 ? a[0] : 0; gop(o);
                break;
            }
            case 0x9016: {                      // GraphQueryBitmapInfo(info*, bitmap) -> found
                const uint32_t info = argc > 1 ? (uint32_t)a[1] : 0;
                const int32_t bmp = argc > 0 ? a[0] : -1;
                auto it = bitmaps.find(bmp);
                const bool found = it != bitmaps.end();
                if (info) {
                    int32_t w = 0, h = 0, fmt = 0, bpp = 0, pitch = 0;
                    if (found) {
                        w = it->second.w; h = it->second.h; fmt = it->second.fmt;
                        bpp = fmt == 0 ? 16 : (fmt == 3 ? 8 : 32);
                        pitch = w * bpp / 8;
                    }
                    const int32_t rec[6] = {0, pitch, w, h, fmt, bpp};
                    for (int i = 0; i < 6; ++i) wr_int(info + 4u * (uint32_t)i, 2, rec[i]);
                }
                out[0] = found ? 1 : 0;
                break;
            }
            case 0x9017: {                      // GraphValidateBitmapFormat(bitmap, expected)
                const int32_t bmp = argc > 1 ? a[1] : -1, expected = argc > 0 ? a[0] : 0;
                auto it = bitmaps.find(bmp);
                out[0] = it == bitmaps.end() ? 1 : ((it->second.fmt == expected || (it->second.fmt == 2 && expected == 1)) ? 0 : 2);
                break;
            }
            case 0x9018: {                      // GraphBlitBitmap(dst, x, y, source, mode, level)
                ++g_blit;
                const int32_t dst = argc > 5 ? a[5] : -1, x = argc > 4 ? a[4] : 0, y = argc > 3 ? a[3] : 0;
                const int32_t src = argc > 2 ? a[2] : -1, mode = argc > 1 ? a[1] : 0, level = argc > 0 ? a[0] : 0;
                BpGraphOp o; o.kind = 5; o.a = dst; o.b = x; o.c = y; o.d = src; o.e = mode; o.f = level; gop(o);
                if (blit_log.size() < 160) { char b[128]; std::snprintf(b, sizeof b, "blit dst=0x%x x=%d y=%d src=0x%x mode=0x%x level=%d", (unsigned)dst, x, y, (unsigned)src, (unsigned)mode, level); blit_log.push_back(b); }
                break;
            }
            case 0x901F: {                      // GraphCreateBitmapRegion(dst, src, x, y, w, h)
                ++g_region;
                const int32_t dst = argc > 5 ? a[5] : -1, src = argc > 4 ? a[4] : -1, x = argc > 3 ? a[3] : 0, y = argc > 2 ? a[2] : 0, w = argc > 1 ? a[1] : 0, h = argc > 0 ? a[0] : 0;
                auto it = bitmaps.find(src);
                if (it != bitmaps.end() && w > 0 && h > 0 && dst >= 0 && dst < 0x4000) { BpBitmap b; b.w = w; b.h = h; b.fmt = it->second.fmt; b.res = it->second.res; bitmaps[dst] = b; }
                BpGraphOp o; o.kind = 3; o.a = dst; o.b = src; o.c = x; o.d = y; o.e = w; o.f = h; gop(o);
                if (bitmap_specs.size() < 96) {
                    char b[160]; std::snprintf(b, sizeof b, "region dst=0x%x src=0x%x x=%d y=%d w=%d h=%d", (unsigned)dst, (unsigned)src, x, y, w, h);
                    bitmap_specs.push_back(b);
                }
                break;
            }
            case 0x911F: {                      // GraphCloneBitmap(dst, src)
                ++g_clone;
                const int32_t dst = argc > 1 ? a[1] : -1, src = argc > 0 ? a[0] : -1;
                auto it = bitmaps.find(src);
                if (it != bitmaps.end() && dst >= 0 && dst < 0x4000) bitmaps[dst] = it->second;
                BpGraphOp o; o.kind = 4; o.a = dst; o.b = src; gop(o);
                break;
            }
            case 0x9031: { const int32_t obj = argc > 1 ? a[1] : 0; if (BpSpriteObj* s = sprite_at(obj)) s->enabled = argc > 0 && a[0] != 0; break; }
            case 0x9033: { const int32_t obj = argc > 2 ? a[2] : 0; BpSpriteObj* s = sprite_at(obj); if (s) { s->x = argc > 1 ? a[1] : 0; s->y = argc > 0 ? a[0] : 0; } BpWindowObj* w = window_at(obj); if (w) { w->x = argc > 1 ? a[1] : 0; w->y = argc > 0 ? a[0] : 0; } break; }
            case 0x9034: break;                 // SetObjectMaskAlpha
            case 0x9037: { const int32_t obj = argc > 2 ? a[2] : 0; if (BpSpriteObj* s = sprite_at(obj)) { s->poff_x = argc > 1 ? a[1] : 0; s->poff_y = argc > 0 ? a[0] : 0; } break; }
            case 0x9038: break;                 // SetObjectProperty (class specific)
            case 0x904C: break;                 // SetCurrentObjectRenderControls
            case 0x9050: {                      // CreateSpriteObject -> 0x80000000|slot (first free of 512)
                int slot = 0; while (slot < 512 && sprites.count((int)(0x80000000u | (uint32_t)slot))) ++slot;
                const int h = (int)(0x80000000u | (uint32_t)slot);
                if (slot < 512) sprites[h] = BpSpriteObj{};
                out[0] = h;
                break;
            }
            case 0x9056: {                      // ConfigureSpriteSingleBitmap(sprite, x, y, bitmap, blend, transparency, priority)
                const int32_t hd = argc > 6 ? a[6] : 0;
                BpSpriteObj* s = sprite_at(hd);
                if (s) { s->x = argc > 5 ? a[5] : 0; s->y = argc > 4 ? a[4] : 0; s->bmp = argc > 3 ? a[3] : -1; s->blend = argc > 2 ? a[2] : 0; s->transp = argc > 1 ? a[1] : 0; s->priority = argc > 0 ? a[0] : 0; s->configured = true; }
                break;
            }
            case 0x9057: {                      // ReplaceSpritePrimaryBitmap(sprite, bitmap)
                const int32_t hd = argc > 1 ? a[1] : 0;
                if (BpSpriteObj* s = sprite_at(hd)) s->bmp = argc > 0 ? a[0] : -1;
                break;
            }
            case 0x9060: {                      // CreateFilterObject -> 0x90000000|slot
                int slot = 0; while (slot < 64 && filter_handles.count((int)(0x90000000u | (uint32_t)slot))) ++slot;
                const int h = (int)(0x90000000u | (uint32_t)slot);
                if (slot < 64) filter_handles[h] = 1;
                out[0] = h;
                break;
            }
            case 0x9080: {                      // CreateWindowObject(width, height) -> 0xB0000000|slot
                int w = argc > 1 ? a[1] : 0, hh = argc > 0 ? a[0] : 0;
                if (w < 32) w *= 32;
                if (hh < 20) hh *= 32;
                int slot = 0; while (slot < 16 && windows.count((int)(0xB0000000u | (uint32_t)slot))) ++slot;
                const int h = (int)(0xB0000000u | (uint32_t)slot);
                if (slot < 16) { BpWindowObj o; o.w = w; o.h = hh; windows[h] = o; }
                out[0] = h;
                break;
            }
            case 0x9085: {                      // ConfigureWindowObject(window, x, y, blend, transparency, reserved, priority)
                const int32_t hd = argc > 6 ? a[6] : 0;
                if (BpWindowObj* w = window_at(hd)) { w->x = argc > 5 ? a[5] : 0; w->y = argc > 4 ? a[4] : 0; w->blend = argc > 3 ? a[3] : 0; w->transp = argc > 2 ? a[2] : 0; w->priority = argc > 0 ? a[0] : 0; w->configured = true; }
                break;
            }
            case 0x9086: {                      // SetWindowBackgroundBitmap(window, decoration, frame, back)
                const int32_t hd = argc > 3 ? a[3] : 0;
                if (BpWindowObj* w = window_at(hd)) w->back_bmp = argc > 0 ? a[0] : -1;
                break;
            }
            case 0x9088: {                      // SetWindowValidRegion(window, x, y, width, height)
                const int32_t hd = argc > 4 ? a[4] : 0;
                if (BpWindowObj* w = window_at(hd)) { w->vx = argc > 3 ? a[3] : 0; w->vy = argc > 2 ? a[2] : 0; w->vw = argc > 1 ? a[1] : 0; w->vh = argc > 0 ? a[0] : 0; }
                break;
            }
            case 0x9131: { const int32_t obj = argc > 1 ? a[1] : 0; if (BpSpriteObj* s = sprite_at(obj)) s->suppressed = argc > 0 && a[0] != 0; break; }
            case 0x90B7: out[0] = 1; break;     // ApplyIconInputLayoutEx -> status
            case 0x90B9: { if (argc > 0) input_procs.erase(a[0]); if (icon_trace.size() < 200) icon_trace.push_back("90:b9 release proc=0x" + std::to_string((unsigned)(argc > 0 ? a[0] : 0))); break; }  // ReleaseIconInputProcessor
            case 0x90BC: {                      // GetIconInputState(out*, processor) -> 1 when processor exists
                const uint32_t outp = argc > 1 ? (uint32_t)a[1] : 0;
                auto it = input_procs.find(argc > 0 ? a[0] : -1);
                if (it == input_procs.end()) { out[0] = 0; break; }
                if (outp) { const int32_t rec[6] = {it->second.configured ? 1 : 0, it->second.state_group, it->second.state_item, it->second.state, 0, 0}; for (int i = 0; i < 6; ++i) wr_int(outp + 4u * (uint32_t)i, 2, rec[i]); }
                out[0] = 1;
                break;
            }
            case 0x90BF: {                      // PopIconInputEvent(out*, processor): [code, payload, parameter]
                const uint32_t outp = argc > 1 ? (uint32_t)a[1] : 0;
                auto it = input_procs.find(argc > 0 ? a[0] : -1);
                if (it == input_procs.end()) { out[0] = 0; break; }
                ++icon_polls;
                int32_t ev[3] = {0, 0, 0};
                if (!it->second.events.empty()) { ev[0] = it->second.events.front()[0]; ev[1] = it->second.events.front()[1]; ev[2] = it->second.events.front()[2]; it->second.events.erase(it->second.events.begin()); ++graph_events_popped;
                    if (icon_trace.size() < 200) { char b[128]; std::snprintf(b, sizeof b, "90:bf pop proc=0x%x code=0x%x payload=0x%x param=%d pc=%u", (unsigned)a[0], (unsigned)ev[0], (unsigned)ev[1], ev[2], (unsigned)pc); icon_trace.push_back(b); } }
                if (outp) for (int i = 0; i < 3; ++i) wr_int(outp + 4u * (uint32_t)i, 2, ev[i]);
                out[0] = 1;
                break;
            }
            case 0x91B8: {                      // CreateExtendedIconInputProcessor(window) -> DCIPIconEx handle
                const int h = (int)(0xC0000000u | (uint32_t)icon_proc_next++);
                BpInputProcessor p; p.handle = h; p.extended = true; p.configured = false;
                input_procs[h] = p;
                out[0] = h;
                if (icon_trace.size() < 200) { char b[96]; std::snprintf(b, sizeof b, "91:b8 create proc=0x%x window=0x%x", (unsigned)h, (unsigned)(argc > 0 ? a[0] : 0)); icon_trace.push_back(b); }
                break;
            }
            case 0x91BA: {                      // ConfigureExtendedIconInputProcessor(processor, descriptor) -> status
                const int32_t ph = argc > 1 ? a[1] : 0;
                const uint32_t root = argc > 0 ? (uint32_t)a[0] : 0;
                auto it = input_procs.find(ph);
                if (it == input_procs.end()) { out[0] = 1; break; }
                if (!it->second.extended) { out[0] = 4; break; }
                out[0] = parse_extended_input_descriptor(it->second, root);
                if (icon_trace.size() < 200) { char b[128]; std::snprintf(b, sizeof b, "91:ba configure proc=0x%x root=0x%x status=%d groups=%d items=%d", (unsigned)ph, (unsigned)root, out[0], (int)it->second.groups.size(), (int)it->second.items.size()); icon_trace.push_back(b); }
                break;
            }
            case 0x91BB: {                      // SetExtendedIconInputItemState(processor, group, item, state)
                const int32_t ph = argc > 3 ? a[3] : 0; const int g = argc > 2 ? a[2] : -1, i = argc > 1 ? a[1] : -1;
                auto it = input_procs.find(ph);
                if (it == input_procs.end()) { out[0] = 1; break; }
                if (!it->second.extended) { out[0] = 4; break; }
                if (g < 0 || g >= (int)it->second.groups.size()) { out[0] = 2; break; }
                const int idx = argc > 0 ? a[0] : 0;
                it->second.state = idx; it->second.state_group = g; it->second.state_item = i;
                out[0] = 0;
                break;
            }
            case 0x90B8: out[0] = (int32_t)(0xC0000000u | (uint32_t)icon_proc_next++); break;  // CreateIconInputProcessor (compact)
            case 0xA024: out[0] = 1; break;     // PlaySe -> channel/status
            case 0xB006: out[0] = 1; break;     // QueryCursorVisible
            case 0xB080: scrip_messages.push_back("ShowMessage: " + s0); break;
            case 0xB08C: out[0] = 0; break;     // ShowPathDialog: cancelled
            default: break;
        }
        if (outn > kMaxOut) outn = kMaxOut;
        for (int i = 0; i < outn; ++i) {
            int32_t v = out[i];
            if (i == 0 && outputs == 1 && v == 0) {
                // Default status for unmodelled bool/handle-returning selectors:
                // specific overrides above already set explicit zeroes.
                switch (skey) {
                    case 0x8002: case 0x801A: case 0x8030: case 0x8033: case 0x8034: case 0x8035: case 0x8047: case 0x8049: case 0x804B: case 0x804C: case 0x8059: case 0x805A: case 0x80DA: case 0x80E3: case 0x80FD:
                    case 0x8100: case 0x81D8: case 0x81DA: case 0x9012: case 0x9016: case 0x9017: case 0x903D: case 0x90BC: case 0x90BF: case 0xB08C:
                        break;
                    default: v = 1; break;
                }
            }
            push(v);
        }
        return -1;
    }

    // ---- decode + execute ---------------------------------------------------
    bool step() {
        if (halted) return false;
        if (pc >= len) { halted = true; return false; }
        const size_t at = pc;
        int kind = 0, sub = 0; int64_t imm = 0;
        const int size = bp_decode(code, len, pc, kind, sub, imm);
        if (size <= 0) { unsupported++; stopped_unsupported = true; halted = true; return false; }
        const int op = code[at];
        const size_t next = pc + (size_t)size;
        ++executed;
        // Round 9: instruction-driven sub-millisecond clock so busy-wait loops
        // (GetEngineTick polling) observe time passing inside one pass.
        if (instr_per_ms > 0 && ++instr_clock >= instr_per_ms) { instr_clock = 0; ++tick; }
        note_step(at, op, kind, sub);
        if (trace_limit > 0 && (int)trace.size() < trace_limit) { char b[64]; std::snprintf(b, sizeof b, "%05x op=%02x ", (unsigned)at, (unsigned)op); trace += b; }
        if (kind == 1) { const int64_t tgt = do_native(op, sub); if (tgt >= 0) { pc = (size_t)tgt; return true; } pc = next; return true; }
        auto jump = [&](int64_t target) {
            if (target < (int64_t)at) ++loops_detected;
            pc = (size_t)target;
        };
        if (kind == 2) {
            switch (op) {
                case 0x03: {  // pushx: compact batch / fixed-width literal
                    const int mode = (int8_t)code[at + 1];
                    if (mode >= 0) {
                        size_t q = at + 2;
                        for (int i = 0; i <= mode; ++i) { int64_t v = 0; q += bp_sleb(code, len, q, &v); push((int32_t)v); }
                    } else if (!(mode & 0x7C)) {
                        const int width = mode & 3;   // 0=8-bit, 1=16-bit, 2=32-bit, 3=64-bit
                        if (width == 0) push((int32_t)(int8_t)code[at + 2]);
                        else if (width == 1) push((int32_t)(int16_t)le16(code + at + 2));
                        else push((int32_t)le32(code + at + 2));
                    } else {
                        push(0);
                    }
                    pc = next; return true;
                }
                case 0x0D: {   // store_typed_imm: [ptr] = typed imm
                    const uint32_t ptr = (uint32_t)pop();
                    wr_int(ptr, width_sel((int)(imm & 3)), (int32_t)(imm >> 2));
                    pc = next; return true;
                }
                case 0x0E: {   // store_rel_typed_imm: frame[disp] = typed imm
                    const uint32_t disp = (uint32_t)le16(code + at + 1);
                    wr_int(frame_addr(disp), width_sel((int)(imm & 3)), (int32_t)(imm >> 2));
                    pc = next; return true;
                }
                case 0x12: base += (int32_t)imm; pc = next; return true;   // adjust frame pointer
                case 0x15: {   // jc(flag[, rel16])
                    const int flag = code[at + 1];
                    const int32_t cond = pop();
                    if (jc_take(flag, cond)) {
                        if (flag & 0x08) { jump((int64_t)at + imm); return true; }
                        const int32_t t = pop();
                        if (t > 0 && (size_t)t < len) { pc = (size_t)t; return true; }
                        halted = true; return false;
                    }
                    pc = next; return true;
                }
                case 0x1A: {   // load frame dword + add immediate
                    const uint32_t packed = (uint32_t)le16(code + at + 1);
                    const int32_t v = rd_int(frame_addr(packed & 0x3fff), width_sel((int)((packed >> 14) & 3)));
                    push((int32_t)((uint32_t)v + (uint32_t)(int32_t)imm));
                    pc = next; return true;
                }
                case 0x1B: {   // load frame * imm + popped addend
                    const uint32_t packed = (uint32_t)le16(code + at + 1);
                    const int32_t addend = pop();
                    const int32_t v = rd_int(frame_addr(packed & 0x3fff), width_sel((int)((packed >> 14) & 3)));
                    push((int32_t)((uint32_t)addend + (uint32_t)(int32_t)imm * (uint32_t)v));
                    pc = next; return true;
                }
                case 0x1F: {   // load through popped pointer + offset (packed width/offset)
                    const uint32_t ptr = (uint32_t)pop() + ((uint32_t)imm >> 2);
                    push(rd_int(ptr, width_sel((int)(imm & 3))));
                    pc = next; return true;
                }
                case 0x2C: push((int32_t)((uint32_t)pop() + (uint32_t)(int32_t)imm)); pc = next; return true;
                case 0x2D: push((int32_t)((uint32_t)pop() * (uint32_t)imm)); pc = next; return true;
                case 0x2E: { const int32_t right = pop(); const int32_t left = pop(); push((int32_t)((uint32_t)left + (uint32_t)(int32_t)imm * (uint32_t)right)); pc = next; return true; }
                case 0x2F: { const int32_t right = pop(); const int64_t f = imm; push(f == 0 ? -1 : (int32_t)((int64_t)right / f)); pc = next; return true; }
                case 0x36: {   // cmp_imm: push predicate(popped, imm)
                    const int mode = code[at + 1];
                    const int32_t left = pop();
                    push(bp_pred(mode & 15, left, (int32_t)imm) != 0 ? 1 : 0);
                    pc = next; return true;
                }
                case 0x37: {   // cmp_imm_jc
                    const int mode = code[at + 1];
                    const int32_t left = pop();
                    const int rel = (int16_t)le16(code + at + 2);
                    const int pred = bp_pred(mode & 15, left, (int32_t)imm);
                    if (branch_taken(mode, pred)) jump((int64_t)at + rel);
                    else pc = next;
                    return true;
                }
                case 0x3B: {   // jcmp(mode, rel16): compares two popped operands
                    const int mode = code[at + 1];
                    const int32_t right = pop();
                    const int32_t left = pop();
                    const int pred = bp_pred(mode & 15, left, right);
                    if (branch_taken(mode, pred)) jump((int64_t)at + imm);
                    else pc = next;
                    return true;
                }
                case 0xE2: case 0xE3: {   // load_frame_batch: count+1 packed frame slots (same encoding both)
                    const int count = code[at + 1] + 1;
                    for (int i = 0; i < count; ++i) {
                        const uint32_t packed = (uint32_t)le16(code + at + 2 + i * 2);
                        push(rd_int(frame_addr(packed & 0x3fff), width_sel((int)((packed >> 14) & 3))));
                    }
                    pc = next; return true;
                }
                case 0xE4: case 0xE5: case 0xE6: case 0xE7: {
                    const uint32_t packed = (uint32_t)le16(code + at + 1);
                    const int f = (int32_t)imm;
                    const int sel = width_sel((int)(f & 3));
                    const int32_t factor = f >> 2;
                    const int field = rd_int(frame_addr(packed & 0x3fff), width_sel((int)((packed >> 14) & 3)));
                    int32_t addend = 0, destination = 0;
                    if (op == 0xE5 || op == 0xE7) addend = pop();
                    if (op == 0xE6 || op == 0xE7) destination = pop();
                    const int32_t value = (op == 0xE5 || op == 0xE7)
                        ? (int32_t)((uint32_t)addend + (uint32_t)factor * (uint32_t)field)
                        : (int32_t)((uint32_t)field + (uint32_t)factor);
                    if (op == 0xE6 || op == 0xE7) {
                        wr_int((uint32_t)destination, sel, value);
                    } else {
                        push(rd_int((uint32_t)value, sel));
                    }
                    pc = next; return true;
                }
                default:
                    unsupported++; stopped_unsupported = true; halted = true; return false;
            }
        }
        // ---- base opcodes ----
        switch (op) {
            case 0x00: push((int32_t)(int8_t)code[at + 1]); pc = next; return true;
            case 0x01: push((int32_t)(int16_t)le16(code + at + 1)); pc = next; return true;
            case 0x02: push((int32_t)le32(code + at + 1)); pc = next; return true;
            case 0x04: push((int32_t)(kFrameTag | (uint32_t)(base - (int32_t)(int16_t)le16(code + at + 1)))); pc = next; return true;  // push_base_offset
            case 0x13: jump((int64_t)at + (int64_t)bp_s16(code + at + 1)); return true;      // jump_relative(i16 from this opcode)
            case 0x1C: {   // load frame value, shift by signed imm8
                const uint32_t packed = (uint32_t)le16(code + at + 1);
                const int sh = (int)(int8_t)code[at + 3];
                const int32_t v = rd_int(frame_addr(packed & 0x3fff), width_sel((int)((packed >> 14) & 3)));
                push(sh >= 0 ? (int32_t)((uint32_t)v << (sh & 31)) : (v >> ((-sh) & 31)));
                pc = next; return true;
            }
            case 0x1D: {   // popped operand * frame value
                const uint32_t packed = (uint32_t)le16(code + at + 1);
                const int32_t x = pop();
                const int32_t v = rd_int(frame_addr(packed & 0x3fff), width_sel((int)((packed >> 14) & 3)));
                push((int32_t)((uint32_t)x * (uint32_t)v));
                pc = next; return true;
            }
            case 0x1E: {   // popped operand / frame value
                const uint32_t packed = (uint32_t)le16(code + at + 1);
                const int32_t x = pop();
                const int32_t v = rd_int(frame_addr(packed & 0x3fff), width_sel((int)((packed >> 14) & 3)));
                push(v ? x / v : 0);
                pc = next; return true;
            }
            case 0x3C: {   // shift_imm(signed imm8)
                const int sh = (int)(int8_t)code[at + 1];
                const int32_t a = pop();
                push(sh >= 0 ? (int32_t)((uint32_t)a << (sh & 31)) : (a >> ((-sh) & 31)));
                pc = next; return true;
            }
            case 0x05: push((int32_t)code_ptr(at, (int16_t)le16(code + at + 1))); pc = next; return true;  // push_string (code pointer)
            case 0x06: push((int32_t)(at + (size_t)(int16_t)le16(code + at + 1))); pc = next; return true; // push_offset (code offset)
            case 0x08: { const int w = width_sel(code[at + 1]); const uint32_t ptr = (uint32_t)pop(); push(rd_int(ptr, w)); pc = next; return true; }
            case 0x09: { const int w = width_sel(code[at + 1]); const int32_t v = pop(); const uint32_t ptr = (uint32_t)pop(); wr_int(ptr, w, v); push(v); pc = next; return true; }
            case 0x0A: { const int w = width_sel(code[at + 1]); const uint32_t ptr = (uint32_t)pop(); const int32_t v = pop(); wr_int(ptr, w, v); pc = next; return true; }
            case 0x0B: { const uint32_t ptr = (uint32_t)pop(); const int cnt = code[at + 1]; for (int i = 0; i < cnt; ++i) wr8(ptr + (uint32_t)i, code[at + 2 + i]); pc = next; return true; }
            case 0x0C: {  // copystack(width, count): pop count values then dst; store ascending
                const int w = width_sel(code[at + 1]); const int count = code[at + 2];
                const uint32_t stride = 1u << (w >= 2 ? 2 : w);
                std::vector<int32_t> vals; vals.reserve((size_t)count);
                for (int i = 0; i < count; ++i) vals.push_back(pop());
                const uint32_t dst = (uint32_t)pop();
                for (int i = 0; i < count; ++i) wr_int(dst + stride * (uint32_t)i, w, vals[(size_t)count - 1 - (size_t)i]);
                pc = next; return true;
            }
            case 0x0F: {  // store_base_typed(packed16): frame[disp] = pop (width from bits 14..15)
                const uint32_t packed = (uint32_t)le16(code + at + 1);
                const int32_t v = pop();
                wr_int(frame_addr(packed & 0x3fff), width_sel((int)((packed >> 14) & 3)), v);
                pc = next; return true;
            }
            case 0x10: push(base); pc = next; return true;
            case 0x11: base = pop(); pc = next; return true;
            case 0x14: {  // jmp
                const uint32_t t = (uint32_t)pop();
                if ((int32_t)t < (int64_t)at) ++loops_detected;
                pc = (size_t)t; return true;
            }
            case 0x16: {  // call
                const uint32_t t = (uint32_t)pop();
                if (t >= len) { halted = true; return false; }
                for (auto& m : modules) if (m.start && t == (uint32_t)m.start) {
                    m.called = true;
                    module_called.push_back(m.archive + ":" + m.file);
                }
                ++code_calls;
                callstack.push_back(next);
                pc = (size_t)t; return true;
            }
            case 0x17:
                if (callstack.empty()) { halted = true; clean_ret = true; stop_reason = 1; return false; }
                ++code_rets;
                pc = callstack.back(); callstack.pop_back(); return true;
            case 0x18: {  // load_typed_ptr(packed32): raw address | width in top 2 bits
                const uint32_t packed = (uint32_t)le32(code + at + 1);
                push(rd_int(packed & 0x3fffffff, width_sel((int)(packed >> 30))));
                pc = next; return true;
            }
            case 0x19: {  // load_base_typed(packed16)
                const uint32_t packed = (uint32_t)le16(code + at + 1);
                push(rd_int(frame_addr(packed & 0x3fff), width_sel((int)((packed >> 14) & 3))));
                pc = next; return true;
            }
            case 0x20: case 0x21: case 0x22: case 0x23: case 0x24: case 0x25: case 0x26: case 0x27:
            case 0x29: case 0x2A: case 0x2B: case 0x30: case 0x31: case 0x32: case 0x33: case 0x34: case 0x35: case 0x38: case 0x39: {
                const int32_t b = pop(), a = pop();
                int32_t r = 0;
                switch (op) {
                    case 0x20: r = (int32_t)((uint32_t)a + (uint32_t)b); break;
                    case 0x21: r = (int32_t)((uint32_t)a - (uint32_t)b); break;
                    case 0x22: r = (int32_t)((uint32_t)a * (uint32_t)b); break;
                    case 0x23: r = b ? a / b : 0; break;
                    case 0x24: r = b ? a % b : 0; break;
                    case 0x25: r = a & b; break;
                    case 0x26: r = a | b; break;
                    case 0x27: r = a ^ b; break;
                    case 0x29: r = (int32_t)((uint32_t)a << ((uint32_t)b & 31)); break;
                    case 0x2A: r = (int32_t)((uint32_t)a >> ((uint32_t)b & 31)); break;
                    case 0x2B: r = a >> ((uint32_t)b & 31); break;
                    case 0x30: r = a == b; break; case 0x31: r = a != b; break;
                    case 0x32: r = a <= b; break; case 0x33: r = a >= b; break;
                    case 0x34: r = a < b; break;  case 0x35: r = a > b; break;
                    case 0x38: r = (a != 0) && (b != 0); break; case 0x39: r = (a != 0) || (b != 0); break;
                }
                push(r); pc = next; return true;
            }
            case 0x28: push(~pop()); pc = next; return true;
            case 0x3A: push(pop() == 0 ? 1 : 0); pc = next; return true;
            case 0x40: { const int32_t f = pop(); const int32_t t = pop(); const int32_t cond = pop(); push(cond ? t : f); pc = next; return true; }
            case 0x48: case 0x49: { const double ang = (double)pop() / 65536.0; push((int32_t)((op == 0x48 ? std::sin(ang) : std::cos(ang)) * 65536.0)); pc = next; return true; }
            case 0x60: {  // memcpy(dst, src, size)
                const int32_t size = pop(), src = pop(), dst = pop();
                const int n = std::max(0, std::min(size, 1 << 20));
                for (int i = 0; i < n; ++i) { const uint8_t byte = rd8((uint32_t)src + (uint32_t)i); wr8((uint32_t)dst + (uint32_t)i, byte); }
                copies_bytes += n;
                pc = next; return true;
            }
            case 0x61: {  // memclr(ptr, size)
                const int32_t size = pop(), ptr = pop();
                const int n = std::max(0, std::min(size, 1 << 20));
                for (int i = 0; i < n; ++i) wr8((uint32_t)ptr + (uint32_t)i, 0);
                pc = next; return true;
            }
            case 0x62: {  // memset(ptr, size, value)
                const int32_t value = pop(), size = pop(), ptr = pop();
                const int n = std::max(0, std::min(size, 1 << 20));
                for (int i = 0; i < n; ++i) wr8((uint32_t)ptr + (uint32_t)i, (uint8_t)value);
                pc = next; return true;
            }
            case 0x63: {  // memcmp(left, right, size)
                const int32_t size = pop(), right = pop(), left = pop();
                bool eq = true;
                const int n = std::max(0, std::min(size, 1 << 20));
                for (int i = 0; i < n; ++i) if (rd8((uint32_t)left + (uint32_t)i) != rd8((uint32_t)right + (uint32_t)i)) { eq = false; break; }
                push(eq ? 1 : 0); pc = next; return true;
            }
            case 0x66: {  // strstr(haystack, needle) -> byte offset or -1
                const uint32_t needle = (uint32_t)pop(), hay = (uint32_t)pop();
                const std::string h = read_cstr(hay), nd = read_cstr(needle);
                const size_t pos = h.find(nd);
                push(pos == std::string::npos ? -1 : (int32_t)pos); pc = next; return true;
            }
            case 0x67: {  // strreplace(dst, haystack, needle, replacement) -> count
                const uint32_t repl = (uint32_t)pop(), needle = (uint32_t)pop(), hay = (uint32_t)pop(), dst = (uint32_t)pop();
                std::string h = read_cstr(hay);
                const std::string nd = read_cstr(needle), rp = read_cstr(repl);
                int count = 0;
                if (!nd.empty()) {
                    size_t pos = 0;
                    while ((pos = h.find(nd, pos)) != std::string::npos) { h.replace(pos, nd.size(), rp); pos += rp.size(); ++count; if (count > 65536) break; }
                }
                write_cstr(dst, h); push(count); pc = next; return true;
            }
            case 0x68: { const uint32_t ptr = (uint32_t)pop(); push((int32_t)read_cstr(ptr, 1 << 20).size()); pc = next; return true; }
            case 0x69: { const uint32_t right = (uint32_t)pop(), left = (uint32_t)pop(); push(read_cstr(left) == read_cstr(right) ? 1 : 0); pc = next; return true; }
            case 0x6A: {  // strcpy(dst, src)
                const uint32_t src = (uint32_t)pop(), dst = (uint32_t)pop();
                write_cstr(dst, read_cstr(src)); pc = next; return true;
            }
            case 0x6B: {  // concat(dst, left, right)
                const uint32_t right = (uint32_t)pop(), left = (uint32_t)pop(), dst = (uint32_t)pop();
                write_cstr(dst, read_cstr(left) + read_cstr(right)); pc = next; return true;
            }
            case 0x6F: {  // sprintf(dst, fmt, args...)
                const uint32_t fmt = (uint32_t)pop(), dst = (uint32_t)pop();
                write_cstr(dst, render_sprintf(read_cstr(fmt))); pc = next; return true;
            }
            case 0x70: { const int32_t size = pop(); push((int32_t)heap_alloc(size)); pc = next; return true; }
            case 0x71: { (void)pop(); push(1); pc = next; return true; }
            case 0x79: { const uint32_t ptr = (uint32_t)pop(); scrip_messages.push_back("message: " + read_cstr(ptr)); pc = next; return true; }
            default:
                unsupported++; stopped_unsupported = true; halted = true; return false;
        }
    }

    void halt_pass(int why) { halted = true; stop_reason = why; }
    // Round 9: cooperative scheduler. Each pass visits the threads in order;
    // a thread runs until it yields (80:5F), waits for time/input (80:5C/5A),
    // returns from its entry (clean ret), or the budget runs out. When every
    // live thread is time-waiting the simulated engine clock jumps to the
    // earliest deadline.
    bool run(int budget) {
        init_tctx();
        if (cur == 0) save_cur();
        const int n0 = (int)tctx.size();
        int start_hint = 0;
        int stuck_guard = 0;
        while (executed < budget) {
            bool any = false;
            const int n = (int)tctx.size();
            for (int k = 0; k < n && executed < budget; ++k) {
                const int i = (start_hint + k) % n;
                if (i >= (int)tctx.size()) continue;
                if (tctx[(size_t)i].done) continue;
                if (tctx[(size_t)i].waiting) {
                    const int wk = tctx[(size_t)i].wake_tick;
                    const int wi = tctx[(size_t)i].wait_input;
                    const bool hit = (wi != 0) && (input_bits & ((uint32_t)tctx[(size_t)i].wait_scope | 0x80000181u)) != 0;
                    if (!hit && tick < wk) continue;
                    if (tick < wk) tick = wk;  // input woke the wait before its deadline
                    tctx[(size_t)i].waiting = false;
                    ++sim_resumes;
                    ev("t" + std::to_string(tctx[(size_t)i].id) + " resume tick=" + std::to_string(tick) + (hit ? " input=1" : " deadline=1"));
                }
                any = true;
                load_cur(i);
                if (!tctx[(size_t)i].started) {
                    tctx[(size_t)i].started = true;
                    ev("t" + std::to_string(tctx[(size_t)i].id) + " start pc=" + std::to_string((unsigned)tctx[(size_t)i].pc));
                    for (auto& tr : threads) if (tr.id == tctx[(size_t)i].id) tr.started = true;
                }
                halted = false; clean_ret = false; yielded = false; stop_reason = 0;
                // Round 9: time-slice the thread so a polling loop cannot starve
                // the clock and the other cooperative threads of a pass.
                const int slice_end = executed + slice_quota;
                while (!halted && executed < budget && executed < slice_end) { if (!step()) break; }
                if (!halted && executed >= budget) { stopped_budget = true; stop_reason = 5; }
                else if (!halted && executed >= slice_end) { stop_reason = 8; ++preemptions; }
                save_cur();
                ++tctx[(size_t)i].passes;
                tctx[(size_t)i].clean = clean_ret;
                tctx[(size_t)i].yielded_flag = yielded;
                if (stopped_unsupported) break;
                if (executed >= budget) break;
                if (stop_reason == 1 || tctx[(size_t)i].pc >= len) {
                    if (!tctx[(size_t)i].done) { tctx[(size_t)i].done = true; ev("t" + std::to_string(tctx[(size_t)i].id) + " done pc=" + std::to_string((unsigned)tctx[(size_t)i].pc)); }
                }
                if (switch_request) {
                    const int si = find_thread(switch_request);
                    if (si >= 0) start_hint = si;
                    switch_request = 0;
                }
            }
            ++sim_passes;
            if (stopped_unsupported || executed >= budget) break;
            if (!any) {
                // No thread was runnable in this pass: all live threads wait.
                int minwake = -1;
                bool live = false;
                for (const auto& t : tctx) {
                    if (t.done) continue;
                    live = true;
                    if (t.waiting && (minwake < 0 || t.wake_tick < minwake)) minwake = t.wake_tick;
                }
                if (!live || minwake < 0) break;
                if (++stuck_guard > 200000) break;
                ++sim_idle_passes;
                tick = minwake > tick ? minwake : tick + tick_step;
            } else {
                stuck_guard = 0;
                // Each cooperative pass is one engine frame: the engine clock
                // advances by the frame step even while threads poll (Yield).
                tick += tick_step;
            }
        }
        // Restore the main thread registers so callers (and the synthetic
        // self-test) observe the main program's final operand stack.
        (void)n0;
        if (!tctx.empty()) {
            cur = 0;
            put_ctx(tctx[0]);
            halted = tctx[0].done;
            clean_ret = tctx[0].clean;
            yielded = tctx[0].yielded_flag;
        }
        return halted;
    }
};

// Program builder for the synthetic VM self-test.
struct BpAsm {
    std::vector<uint8_t> c;
    size_t here() const { return c.size(); }
    BpAsm& b(int v) { c.push_back((uint8_t)v); return *this; }
    BpAsm& w(int v) { c.push_back((uint8_t)(v & 0xff)); c.push_back((uint8_t)((v >> 8) & 0xff)); return *this; }
    BpAsm& d(int32_t v) { for (int i = 0; i < 4; ++i) c.push_back((uint8_t)(((uint32_t)v >> (8 * i)) & 0xff)); return *this; }
    BpAsm& op(int o) { return b(o); }
    BpAsm& push_dword(int32_t v) { return op(0x02).d(v); }
    BpAsm& push_offset_to(size_t at, size_t target) { int rel = (int)((long long)target - (long long)at); return op(0x06).w(rel & 0xffff); }
    BpAsm& push_word(int v) { return op(0x01).w(v); }
    BpAsm& sleb(int64_t value) {
        bool more = true;
        while (more) {
            uint8_t byte = (uint8_t)(value & 0x7f);
            value >>= 7;
            const bool sign = (byte & 0x40) != 0;
            if ((value == 0 && !sign) || (value == -1 && sign)) more = false; else byte |= 0x80;
            c.push_back(byte);
        }
        return *this;
    }
    BpAsm& jc_rel(int flag, size_t at) { int rel = (int)((long long)at - (long long)(c.size() + 4)); return op(0x15).b(flag).w(rel & 0xffff); }
    BpAsm& mul_imm(int v) { op(0x2D); size_t q = c.size(); c.push_back(0); c.back() = (uint8_t)(v & 0x7f); if (v < -64 || v > 63) { c[q] |= 0x80; c.push_back((uint8_t)((v >> 7) & 0x7f)); } return *this; }
    BpAsm& add_base_imm(int v) { op(0x12); size_t q = c.size(); c.push_back(0); c.back() = (uint8_t)(v & 0x7f); if (v < -64 || v > 63) { c[q] |= 0x80; c.push_back((uint8_t)((v >> 7) & 0x7f)); } return *this; }
};

}  // namespace

namespace {

inline bool ascii_ident(const std::string& s) {
    if (s.empty()) return false;
    for (char c : s) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
        if (!ok) return false;
    }
    return true;
}
inline bool ends_with_ci(const std::string& s, const char* suffix) {
    const size_t n = std::strlen(suffix);
    if (s.size() < n) return false;
    return lower_ascii(s.substr(s.size() - n)) == lower_ascii(suffix);
}

const int kTextSize = 31;
const int kTextWidth = 1660;
const int kTextX = 118;
const int kLineHeight = 42;
const int kMaxLines = 4;
const int kWinH = 228;

}  // namespace

struct BgiEngine::Impl {
    BgiEngine* q = nullptr;
    enum class Mode { Title, Story } mode = Mode::Title;

    std::string lang = "sc";
    bool external_font_active = false;  // round 7: config/env font overrides the OTF default face
    std::map<std::string, BsiPack> packs;
    bool libs_preloaded = false;

    // image cache (name -> decoded BGRA image)
    struct CacheEntry { bool tried = false, ok = false; std::shared_ptr<Image> img; };
    std::map<std::string, CacheEntry> cache;
    std::set<std::string> logged_missing;

    // title state
    int selected = 0;
    bool confirm_exit = false;
    int hint_frames = 0;
    std::string hint;

    // ---- round 12: live title._bp runtime (executes inside the engine title loop) ----
    std::unique_ptr<BpVm> title_vm;
    bool title_bp_started = false;
    size_t title_ops_applied = 0;
    std::map<int, std::shared_ptr<Image>> bp_pixels;          // bitmap slot -> composed BGRA pixels
    std::map<std::string, std::shared_ptr<Image>> bp_images;  // decoded resource cache (BP-only; not stats_.images_decoded)
    bool title_bp_visible = false;
    std::vector<BgiHotZone> title_bp_zones;
    std::vector<BgiHotZone> title_bp_items_all;
    int title_bp_zone_cursor = -1;
    std::string title_bp_source;      // evidence: how the visible title was composed
    int title_bp_back_slot = -1;      // bitmap slot holding title._bp's own background composite (0x700)
    std::map<std::string, std::vector<int>> title_bp_sheet_regions;  // lower resource name -> BP region slots
    int title_bp_boot_quota = 300000;
    int title_bp_frame_quota = 24000;

    // ---- round 12: MPEG-1 movie playback (core mpeg_video.cpp / pl_mpeg) ----
    std::unique_ptr<MpegVideoFile> movie;
    std::string movie_res;
    int movie_frames_decoded = 0;
    double movie_step_acc = 0.0;
    Image movie_frame;                // last decoded frame (BGRA)
    bool movie_from_bcs = false;      // BCS VM is paused while the movie plays

    // ---- round 12: live title._bp runtime: helpers ----
    std::shared_ptr<Image> bp_decode_image(const std::string& res) {
        const std::string key = lower_ascii(res);
        auto it = bp_images.find(key);
        if (it != bp_images.end()) return it->second;
        std::vector<uint8_t> raw; OverlayReadProvenance prov;
        std::shared_ptr<Image> out;
        if (q && !key.empty() && q->read_resource(key, raw, &prov)) {
            BgiImage im; std::string err;
            if (bgi_image_decode(raw.data(), raw.size(), im, &err)) {
                out = std::make_shared<Image>();
                out->width = im.width; out->height = im.height; out->has_alpha = im.alpha;
                out->bgra.resize(im.rgba.size());
                for (size_t i = 0; i < im.rgba.size(); i += 4) {
                    out->bgra[i] = im.rgba[i + 2]; out->bgra[i + 1] = im.rgba[i + 1];
                    out->bgra[i + 2] = im.rgba[i]; out->bgra[i + 3] = im.rgba[i + 3];
                }
            }
        }
        bp_images[key] = out;
        return out;
    }
    static void bp_blit_pixels(Image& dst, int dx, int dy, const Image& src, int mode, int level) {
        if (level < 0) level = 0;
        if (level > 256) level = 256;
        (void)mode;
        for (int y = 0; y < src.height; ++y) {
            const int ty = dy + y;
            if (ty < 0 || ty >= dst.height) continue;
            for (int x = 0; x < src.width; ++x) {
                const int tx = dx + x;
                if (tx < 0 || tx >= dst.width) continue;
                const uint8_t* s = &src.bgra[((size_t)y * (size_t)src.width + (size_t)x) * 4];
                uint8_t* d = &dst.bgra[((size_t)ty * (size_t)dst.width + (size_t)tx) * 4];
                int a = s[3];
                if (level > 0) a = a * (256 - level) / 256;
                if (a <= 0) continue;
                if (a >= 255) { d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = 255; continue; }
                for (int c = 0; c < 3; ++c) d[c] = (uint8_t)((s[c] * a + d[c] * (255 - a)) / 255);
                d[3] = (uint8_t)std::max<int>(d[3], a);
            }
        }
    }
    // Incremental replay of title._bp's own graph requests into pixel bitmaps.
    void title_bp_apply_ops() {
        if (!title_vm) return;
        std::vector<BpVm::BpGraphOp>& ops = title_vm->graph_ops;
        while (title_ops_applied < ops.size()) {
            const BpVm::BpGraphOp o = ops[title_ops_applied++];
            switch (o.kind) {
                case 1: { auto im = bp_decode_image(o.res); if (im) bp_pixels[o.a] = im; else bp_pixels.erase(o.a); break; }
                case 2: {
                    if (o.b > 0 && o.c > 0 && (int64_t)o.b * (int64_t)o.c <= 4096 * 4096) {
                        auto im = std::make_shared<Image>(); im->width = o.b; im->height = o.c; im->has_alpha = true;
                        im->bgra.assign((size_t)o.b * (size_t)o.c * 4, 0);
                        bp_pixels[o.a] = im;
                    } else bp_pixels.erase(o.a);
                    break;
                }
                case 3: {
                    auto sit = bp_pixels.find(o.b);
                    if (sit != bp_pixels.end() && sit->second && o.e > 0 && o.f > 0 && o.e <= 4096 && o.f <= 4096) {
                        auto im = std::make_shared<Image>(); im->width = o.e; im->height = o.f; im->has_alpha = sit->second->has_alpha;
                        im->bgra.assign((size_t)o.e * (size_t)o.f * 4, 0);
                        const Image& s = *sit->second;
                        for (int y = 0; y < o.f; ++y) {
                            const int sy = o.d + y; if (sy < 0 || sy >= s.height) continue;
                            for (int x = 0; x < o.e; ++x) {
                                const int sx = o.c + x; if (sx < 0 || sx >= s.width) continue;
                                std::memcpy(&im->bgra[((size_t)y * (size_t)o.e + (size_t)x) * 4], &s.bgra[((size_t)sy * (size_t)s.width + (size_t)sx) * 4], 4);
                            }
                        }
                        bp_pixels[o.a] = im;
                    } else bp_pixels.erase(o.a);
                    break;
                }
                case 4: { auto sit = bp_pixels.find(o.b); if (sit != bp_pixels.end() && sit->second) bp_pixels[o.a] = sit->second; else bp_pixels.erase(o.a); break; }
                case 5: {
                    auto dit = bp_pixels.find(o.a), sit = bp_pixels.find(o.d);
                    if (dit != bp_pixels.end() && dit->second && sit != bp_pixels.end() && sit->second) bp_blit_pixels(*dit->second, o.b, o.c, *sit->second, o.e, o.f);
                    break;
                }
                case 6: {
                    auto dit = bp_pixels.find(o.a);
                    if (dit != bp_pixels.end() && dit->second) { const uint32_t c = (uint32_t)o.b; for (size_t i = 0; i + 3 < dit->second->bgra.size(); i += 4) { dit->second->bgra[i] = (uint8_t)(c >> 16); dit->second->bgra[i + 1] = (uint8_t)(c >> 8); dit->second->bgra[i + 2] = (uint8_t)c; dit->second->bgra[i + 3] = 255; } }
                    break;
                }
                case 7: bp_pixels.erase(o.a); break;
                default: break;
            }
        }
        title_bp_index();
    }
    // Index title._bp's own graph outputs: the full-screen composite slot
    // (SGTitle990000 background + ver_number/ver_append overlays) and the
    // 320x90 / 112..148x39 region bitmaps it cut from each SGTitle sheet
    // (normal / dim / active cells).
    void title_bp_index() {
        title_bp_back_slot = -1;
        title_bp_sheet_regions.clear();
        if (!title_vm) return;
        for (const auto& kv : title_vm->bitmaps) {
            const std::string r = lower_ascii(kv.second.res);
            if (kv.second.loaded) { if (r == "sgtitle990000") title_bp_back_slot = kv.first; }
            else if (!r.empty() && ((kv.second.w == 320 && kv.second.h == 90) || (kv.second.h >= 38 && kv.second.h <= 39 && kv.second.w >= 100 && kv.second.w <= 160)))
                title_bp_sheet_regions[r].push_back(kv.first);
        }
    }
    const Image* bp_sheet_cell(const std::string& res, int cell_index) {
        auto it = title_bp_sheet_regions.find(lower_ascii(res));
        if (it == title_bp_sheet_regions.end() || cell_index < 0 || (int)it->second.size() <= cell_index) return nullptr;
        auto pit = bp_pixels.find(it->second[(size_t)cell_index]);
        if (pit == bp_pixels.end() || !pit->second) return nullptr;
        return pit->second.get();
    }
    static std::string bp_menu_id_from_res(const std::string& res) {
        const std::string r = lower_ascii(res);
        if (r.rfind("sgtitle", 0) != 0) return {};
        const std::string d = r.substr(7);
        if (d == "000000") return "menu:start";
        if (d == "000100" || d == "000103") return "menu:continue";
        if (d == "000200" || d == "000203") return "menu:load";
        if (d == "000300") return "menu:config";
        if (d == "000400") return "menu:gallery";
        if (d == "000500") return "menu:exit";
        if (d == "000600") return "menu:official";
        if (d == "000700" || d == "000750") return "menu:append";
        if (d == "001000") return "lang:jp";
        if (d == "001100") return "lang:en";
        if (d == "001200") return "lang:tc";
        if (d == "001300") return "lang:sc";
        if (d == "001400") return "lang:kr";
        return {};
    }
    // Bind title._bp's icon-input item table to clickable hot zones (geometry from the BP descriptor).
    void bind_title_bp_items() {
        title_bp_items_all.clear(); title_bp_zones.clear();
        if (!title_vm) return;
        for (const auto& kv : title_vm->input_procs) {
            const BpVm::BpInputProcessor& p = kv.second;
            for (const auto& it : p.items) {
                if (!it.w || !it.h || it.depth == 0 || it.mask == -2) continue;
                BgiHotZone z; z.x = it.x; z.y = it.y; z.w = it.w; z.h = it.h;
                auto bt = title_vm->bitmaps.find(it.normal);
                if (bt != title_vm->bitmaps.end()) z.id = bp_menu_id_from_res(bt->second.res);
                if (z.id.empty()) { char b[48]; std::snprintf(b, sizeof b, "bp:%d:%d", it.group, it.index); z.id = b; }
                else title_bp_zones.push_back(z);
                title_bp_items_all.push_back(z);
            }
        }
    }
    void start_title_bp() {
        if (title_bp_started) return;
        title_bp_started = true;
        if (!q) return;
        std::vector<uint8_t> raw; OverlayReadProvenance prov;
        if (!q->read_resource("title._bp", raw, &prov) || raw.size() < 8) { log("title._bp missing; visible title stays adapter-composited"); return; }
        std::vector<uint8_t> dec;
        if (raw.size() >= 16 && std::memcmp(raw.data(), "DSC FORMAT 1.00\0", 16) == 0) {
            std::string e;
            if (!dsc_decompress(raw.data(), raw.size(), dec, &e)) { log("title._bp DSC decode failed: " + e); return; }
        } else dec = raw;
        if (dec.size() < 8) return;
        const uint32_t hdr = le32(dec.data());
        if (hdr < 4 || hdr >= dec.size()) return;
        std::unique_ptr<BpVm> vm(new BpVm());
        vm->code_buf.assign(dec.begin() + (std::ptrdiff_t)hdr, dec.end());
        vm->code = vm->code_buf.data(); vm->len = vm->code_buf.size();
        vm->trace_limit = 0;
        vm->read_res = [this](const std::string& p, std::vector<uint8_t>& out) { return q->read_resource(p, out); };
        vm->stat_res = [this](const std::string& p, uint64_t& sz) -> bool {
            if (q->src_.file_size && q->src_.file_size(p, sz)) return true;
            std::vector<uint8_t> r;
            if (!q->read_resource(p, r) || r.empty()) return false;
            if (r.size() >= 16 && std::memcmp(r.data(), "DSC FORMAT 1.00\0", 16) == 0) {
                std::vector<uint8_t> d; std::string de;
                if (dsc_decompress(r.data(), r.size(), d, &de)) { sz = d.size(); return true; }
            }
            sz = r.size();
            return true;
        };
        vm->graph_resource = [this](const std::string& name, int& w, int& h, int& fmt) {
            auto im = bp_decode_image(name);
            if (!im) return false;
            w = im->width; h = im->height; fmt = 2;
            return true;
        };
        const size_t m40 = vm->append_bp_module("sysprg.arc", "loadbmpdx._bp");
        const size_t m41 = vm->append_bp_module("sysprg.arc", "loadsysbmp._bp");
        if (m40) vm->mediation[0x40] = m40;
        if (m41) vm->mediation[0x41] = m41;
        title_vm = std::move(vm);
        log("title._bp live runtime: attached (bytes=" + std::to_string(dec.size()) + " code=" + std::to_string(title_vm->len) +
            " from=" + prov.layer + "); pumping inside the engine title loop");
    }
    void pump_title_bp(int quota) {
        if (!q) return;
        BgiStats& S = q->stats_;
        if (!title_vm) { start_title_bp(); if (!title_vm) return; }
        title_vm->run(title_vm->executed + quota);
        title_bp_apply_ops();
        S.bp_title_executed = title_vm->executed;
        S.bp_title_blits = title_vm->g_blit;
        S.bp_title_sprites = (int)title_vm->sprites.size();
        S.bp_title_windows = (int)title_vm->windows.size();
        int items = 0; for (const auto& kv : title_vm->input_procs) items += (int)kv.second.items.size();
        S.bp_title_items = items;
        S.bp_title_polls = title_vm->icon_polls;
        S.bp_title_events = title_vm->graph_events_popped;
        int served = 0; for (const auto& kv : title_vm->bitmaps) if (kv.second.loaded || !kv.second.res.empty()) ++served;
        S.bp_title_bitmaps = served;
        bind_title_bp_items();
    }
    // Route a pointer click through title._bp's own icon-input processors: queue the
    // documented DCIPIconEx events (01 raw hit / 02 pointer-current / 04 selection / 06 state)
    // on the matching processor, pump the VM, then return the menu id of the hit item.
    std::string title_bp_click(int px, int py) {
        if (!title_vm || title_bp_items_all.empty()) return {};
        int hit_proc = 0;
        const BpVm::BpInputItem* hit = nullptr;
        for (const auto& kv : title_vm->input_procs) {
            const BpVm::BpInputProcessor& p = kv.second;
            for (const auto& it : p.items) {
                if (!it.w || !it.h || it.depth == 0 || it.mask == -2) continue;
                if (px >= it.x && px < it.x + it.w && py >= it.y && py < it.y + it.h) { if (!hit || it.ordinal > hit->ordinal) { hit = &it; hit_proc = kv.first; } }
            }
        }
        if (!hit) return {};
        const int payload = ((hit->group & 0xffff) << 16) | (hit->index & 0xffff);
        title_vm->push_input_event(hit_proc, 0x10000001, payload, 0);
        title_vm->push_input_event(hit_proc, 0x10000002, payload, hit->hover >= 0 ? 1 : 0);
        title_vm->push_input_event(hit_proc, 0x10000004, payload, 0);
        title_vm->push_input_event(hit_proc, 0x10000006, payload, 1);
        for (auto& kv : title_vm->input_procs) {
            BpVm::BpInputProcessor& p = kv.second;
            if (kv.first != hit_proc) continue;
            p.current_group = hit->group; p.current_item = hit->index; p.hover_item = hit->index;
            p.state_group = hit->group; p.state_item = hit->index; p.state = 1;
            for (auto& it : p.items) it.selected_now = (it.group == hit->group && it.index == hit->index);
        }
        std::string id;
        auto bt = title_vm->bitmaps.find(hit->normal);
        if (bt != title_vm->bitmaps.end()) id = bp_menu_id_from_res(bt->second.res);
        char b[256];
        std::snprintf(b, sizeof b, "title._bp click: pointer=(%d,%d) item=group%d:item%d ordinal=%d rect=(%d,%d %dx%d) res=%s id=%s -> queued icon-input events 0x10000001/02/04/06",
                      px, py, hit->group, hit->index, hit->ordinal, hit->x, hit->y, hit->w, hit->h,
                      bt != title_vm->bitmaps.end() ? bt->second.res.c_str() : "-", id.empty() ? "-" : id.c_str());
        log(b);
        pump_title_bp(120000);
        ++q->stats_.bp_title_clicks;
        return id;
    }
    // story state
    std::string script_name;
    std::vector<uint8_t> code;
    size_t pc = 0;
    std::vector<BcsVal> stack;
    std::map<int32_t, BcsVal> mem;
    std::map<int32_t, BcsVal> argmem;
    std::map<int32_t, BcsVal> globals;
    int32_t base = 0;
    std::vector<size_t> call_stack;
    int pending_nargs = -1;
    int msg_index = 0;
    bool done = false;
    bool story_done = false;
    bool has_current_msg = false;
    int cur_idx = -1;
    std::string cur_orig_text_, cur_orig_speaker_;
    int pages = 1, page = 0;
    std::vector<std::string> wrapped;
    std::map<int, std::string> layers;
    bool dirty = true;

    // audio
    AudioChunk bgm, voice;
    size_t bgm_cursor = 0, voice_cursor = 0;
    std::string bgm_name, voice_name;

    // in-memory save slot
    struct SaveState {
        std::string script_name;
        std::vector<uint8_t> code;
        size_t pc = 0;
        std::vector<BcsVal> stack;
        std::map<int32_t, BcsVal> mem, argmem, globals;
        int32_t base = 0;
        std::vector<size_t> call_stack;
        int pending_nargs = -1, msg_index = 0, cur_idx = -1, page = 0;
        std::string cur_orig_text, cur_orig_speaker, bgm_name, lang;
        uint64_t code_hash = 0;
        std::map<int, std::string> layers;
        bool has_current_msg = false;
    };
    bool has_save = false;
    SaveState save;
    SaveState mem_slots[3];
    bool mem_slot_ok[3] = {false, false, false};
    std::string save_dir;              // disk save directory; empty = memory only
    int chapter_index = -1;
    bool auto_chapters = true;  // follow main's chapter order after a chapter ends

    // Ordered story chapters registered by `main` through f_0f0 ("exec_script").
    static const std::vector<std::string>& chapter_order() {
        static const std::vector<std::string> c = {
            "riptrip_01", "riptrip_02", "riptrip_03", "riptrip_04", "riptrip_04_01a", "riptrip_04_02",
            "riptrip_05", "riptrip_06", "riptrip_07", "riptrip_07_01a", "riptrip_07_02", "riptrip_07_03a",
            "riptrip_07_04", "riptrip_08", "riptrip_08_01a", "riptrip_08_02", "riptrip_08_03a", "riptrip_08_04",
            "riptrip_09"};
        return c;
    }
    std::string otf_face_for_language() const {
        if (lang == "tc") return "Noto Sans Mono CJK TC";
        if (lang == "kr") return "Noto Sans Mono CJK KR";
        return "Noto Sans Mono CJK SC";  // sc / jp / en
    }
    static std::string hex_enc(const std::string& s) {
        static const char* d = "0123456789abcdef"; std::string o; o.reserve(s.size() * 2);
        for (unsigned char c : s) { o.push_back(d[c >> 4]); o.push_back(d[c & 15]); }
        return o;
    }
    static std::string hex_dec(const std::string& s) {
        auto d = [](char c) -> int { if (c >= '0' && c <= '9') return c - '0'; if (c >= 'a' && c <= 'f') return c - 'a' + 10; if (c >= 'A' && c <= 'F') return c - 'A' + 10; return -1; };
        std::string o; o.reserve(s.size() / 2);
        for (size_t i = 0; i + 1 < s.size(); i += 2) { const int hi = d(s[i]), lo = d(s[i + 1]); if (hi < 0 || lo < 0) break; o.push_back((char)((hi << 4) | lo)); }
        return o;
    }
    static uint64_t code_hash(const std::vector<uint8_t>& c) { uint64_t h = 1469598103934665603ULL; for (uint8_t b : c) { h ^= b; h *= 1099511628211ULL; } return h; }
    std::string save_path(int slot) const { return save_dir + "/bgi_save_slot" + std::to_string(slot) + ".bgsv"; }

    // ---------- small helpers ----------
    void log(const std::string& s) { if (q) q->log_line(s); }
    void set_hint(const std::string& s, int frames = 120) { hint = s; hint_frames = frames; }
    static const std::vector<std::string>& lang_list() {
        static const std::vector<std::string> l = {"sc", "tc", "jp", "en", "kr"};
        return l;
    }
    static std::string lang_file(const std::string& l) { return l == "jp" ? "jp" : l; }

    // ---------- BSI localization ----------
    bool ensure_pack(const std::string& l) {
        auto it = packs.find(l);
        if (it != packs.end()) return it->second.ok;
        BsiPack p;
        std::vector<uint8_t> raw;
        if (q && q->read_resource(l + "._bsi", raw) && !raw.empty()) {
            std::vector<uint8_t> dec;
            const uint8_t* ptr = raw.data(); size_t n = raw.size();
            if (raw.size() >= 16 && std::memcmp(raw.data(), "DSC FORMAT 1.00\0", 16) == 0) {
                std::string e;
                if (dsc_decompress(raw.data(), raw.size(), dec, &e)) { ptr = dec.data(); n = dec.size(); }
                else { n = 0; }
            }
            if (n && bsi_parse(std::vector<uint8_t>(ptr, ptr + n), p) && p.ok) {
                info_packs_loaded++;
                if (q) q->stats_.localizations_loaded = info_packs_loaded;
            }
        }
        packs[l] = std::move(p);
        return packs[l].ok;
    }
    int info_packs_loaded = 0;
    bool lookup_script_text(const std::string& l, const std::string& script, int idx, std::string& out) {
        if (!ensure_pack(l)) return false;
        const auto& p = packs[l];
        auto t = p.tables.find(script);
        if (t == p.tables.end()) return false;
        if (idx < 0 || (size_t)idx >= t->second.items.size()) return false;
        out = bsi_normalize_text(t->second.items[(size_t)idx].second);
        return true;
    }
    std::string lookup_kv(const std::string& l, const std::string& table, const std::string& key) {
        if (!ensure_pack(l)) return {};
        const auto& p = packs[l];
        auto t = p.tables.find(table);
        if (t == p.tables.end()) return {};
        auto m = t->second.map.find(key);
        if (m == t->second.map.end()) return {};
        return bsi_normalize_text(m->second);
    }

    void apply_localization() {
        if (cur_idx < 0) return;
        BgiStats& S = q->stats_;
        std::string shown, used;
        bool localized = false;
        if (lookup_script_text(lang, script_name, cur_idx, shown)) { localized = true; }
        else { shown = cur_orig_text_; used = "script"; }
        if (localized) ++S.text_localized; else ++S.text_fallback;
        std::string spk;
        if (!cur_orig_speaker_.empty()) {
            std::string mapped = lookup_kv(lang, "[name]", cur_orig_speaker_);
            if (!mapped.empty()) { spk = mapped; ++S.names_localized; } else spk = cur_orig_speaker_;
        }
        q->message_ = shown; q->speaker_ = spk;
        BgiMessageRecord rec;
        rec.script = script_name; rec.index = cur_idx; rec.speaker = spk;
        rec.original = cur_orig_text_; rec.text = shown; rec.lang = localized ? lang : used;
        rec.localized = localized;
        if (q->message_log_.empty() || q->message_log_.back().script != rec.script || q->message_log_.back().index != rec.index)
            q->message_log_.push_back(rec);
        else
            q->message_log_.back() = rec;
    }

    // Half-width cells: ASCII and half-width katakana (U+FF61..U+FF9F). The
    // original engine lays half-width characters out with proportional metrics
    // when ConfigureWindowFont (graphcall 91:88) is enabled; our renderer always
    // uses those metrics directly, so no script patch is needed for dgg.
    static bool is_halfwidth_cp(uint32_t cp) { return cp < 0x80 || (cp >= 0xFF61 && cp <= 0xFF9F); }
    static bool is_kinsoku_head(uint32_t cp) {
        switch (cp) {
            case 0x3001: case 0x3002: case 0xFF0C: case 0xFF0E: case 0xFF01: case 0xFF1F: case 0xFF1A: case 0xFF1B:
            case 0x300D: case 0x300F: case 0xFF09: case 0x3011: case 0x3015: case 0x300B: case 0x3009:
            case 0x2026: case 0x2015: case 0x30FC: case 0xFF5E: return true;
            default: return false;
        }
    }
    static bool is_kinsoku_tail(uint32_t cp) {
        switch (cp) {
            case 0x300C: case 0x300E: case 0xFF08: case 0x3010: case 0x3014: case 0x300A: case 0x3008: return true;
            default: return false;
        }
    }
    static int cp_advance(uint32_t cp, int size) { return is_halfwidth_cp(cp) ? std::max(1, size / 2) : size; }
    static std::string cps_to_utf8(const std::vector<uint32_t>& cps) {
        std::string s;
        for (uint32_t cp : cps) {
            if (cp < 0x80) s.push_back((char)cp);
            else if (cp < 0x800) { s.push_back((char)(0xC0 | (cp >> 6))); s.push_back((char)(0x80 | (cp & 0x3F))); }
            else if (cp < 0x10000) { s.push_back((char)(0xE0 | (cp >> 12))); s.push_back((char)(0x80 | ((cp >> 6) & 0x3F))); s.push_back((char)(0x80 | (cp & 0x3F))); }
            else { s.push_back((char)(0xF0 | (cp >> 18))); s.push_back((char)(0x80 | ((cp >> 12) & 0x3F))); s.push_back((char)(0x80 | ((cp >> 6) & 0x3F))); s.push_back((char)(0x80 | (cp & 0x3F))); }
        }
        return s;
    }
    std::vector<std::string> bgi_wrap(const std::string& text, int size, int max_width) {
        std::vector<std::string> lines; std::vector<uint32_t> cur; int cur_w = 0;
        auto flush = [&]() { lines.push_back(cps_to_utf8(cur)); cur.clear(); cur_w = 0; };
        for (uint32_t cp : utf8_codepoints(text)) {
            if (cp == '\r') continue;
            if (cp == '\n') { flush(); continue; }
            const int w = cp_advance(cp, size);
            if (cur_w > 0 && cur_w + w > max_width) {
                if (is_kinsoku_head(cp)) { cur.push_back(cp); cur_w += w; ++q->stats_.kinsoku_moves; continue; }  // hanging punctuation
                if (is_kinsoku_tail(cur.back()) && cur.size() > 1) {
                    const uint32_t moved = cur.back(); cur.pop_back(); flush();
                    cur.push_back(moved); cur_w += cp_advance(moved, size); ++q->stats_.kinsoku_moves;
                } else flush();
            }
            cur.push_back(cp); cur_w += w;
            if (is_halfwidth_cp(cp) && cp != ' ' && cp != 0x3000) ++q->stats_.halfwidth_chars;
        }
        if (!cur.empty() || lines.empty()) flush();
        return lines;
    }
    void compute_pages() {
        wrapped = bgi_wrap(q->message_, kTextSize, kTextWidth);
        if (wrapped.empty()) wrapped.push_back("");
        pages = std::max(1, (int)((wrapped.size() + kMaxLines - 1) / kMaxLines));
        if (page >= pages) page = pages - 1;
        if (page < 0) page = 0;
    }
    // Draw one pre-wrapped line with the same half-width metrics used for wrapping.
    void draw_line_bgi(const std::string& line, int x, int y, const SoftTextStyle& st) {
        if (!q->glyph_ || line.empty()) return;
        int cx = x;
        for (uint32_t cp : utf8_codepoints(line)) {
            if (cp == '\r') continue;
            const int w = cp_advance(cp, st.size);
            if (cp == ' ' || cp == 0x3000) { cx += w; continue; }
            SoftGlyph g;
            if (q->glyph_(cp, st.size, g) && g.width > 0 && g.height > 0) {
                if (st.shadow) q->surface_.draw_glyph(g, cx - 2 + 2, y - 2 + 2, 0, 0, 0, (uint8_t)(st.a * 3 / 4));
                q->surface_.draw_glyph(g, cx - 2, y - 2, st.r, st.g, st.b, st.a);
                ++q->stats_.glyphs_rasterized;
            }
            cx += w + st.spacing;
        }
    }

    // ---------- images ----------
    std::shared_ptr<Image> get_image(const std::string& name) {
        const std::string key = lower_ascii(name);
        auto it = cache.find(key);
        if (it != cache.end() && it->second.tried) return it->second.ok ? it->second.img : nullptr;
        CacheEntry e; e.tried = true;
        std::vector<uint8_t> raw; OverlayReadProvenance prov;
        if (q && q->read_resource(key, raw, &prov)) {
            BgiImage im; std::string err;
            if (bgi_image_decode(raw.data(), raw.size(), im, &err)) {
                auto img = std::make_shared<Image>();
                img->width = im.width; img->height = im.height; img->has_alpha = im.alpha;
                img->bgra.resize(im.rgba.size());
                for (size_t i = 0; i < im.rgba.size(); i += 4) {
                    img->bgra[i] = im.rgba[i + 2]; img->bgra[i + 1] = im.rgba[i + 1];
                    img->bgra[i + 2] = im.rgba[i]; img->bgra[i + 3] = im.rgba[i + 3];
                }
                e.ok = true; e.img = img;
                ++q->stats_.images_decoded;
                log("image decoded: " + key + " " + std::to_string(im.width) + "x" + std::to_string(im.height) +
                    " bpp=" + std::to_string(im.bpp) + " from=" + prov.layer);
            } else {
                ++q->stats_.images_failed;
                log("image decode failed: " + key + " from=" + prov.layer + " reason=" + err);
            }
        } else {
            if (logged_missing.insert(key).second) log("image missing: " + key);
        }
        cache[key] = e;
        // Bounded cache: drop entries not referenced by the active layers.
        if (cache.size() > 18) {
            std::set<std::string> keep;
            for (const auto& kv : layers) keep.insert(lower_ascii(kv.second));
            for (const char* t : {"sgtitle990000", "sgmsgwnd990000", "sgmsgwnd990100"}) keep.insert(t);
            for (auto ci = cache.begin(); ci != cache.end();) {
                if (!keep.count(ci->first)) { ci = cache.erase(ci); ++q->stats_.images_evicted; }
                else ++ci;
            }
        }
        return e.ok ? e.img : nullptr;
    }

    void draw_full(const std::string& name, bool count_layer = true) {
        auto img = get_image(name);
        if (!img) return;
        q->surface_.blit_bgra_scaled(*img, 0, 0, q->stats_.width, q->stats_.height);
        if (count_layer) ++q->stats_.layers_drawn;
    }
    bool draw_at(const std::string& name, int x, int y) {
        auto img = get_image(name);
        if (!img) return false;
        q->surface_.blit_bgra(*img, x, y);
        return true;
    }

    void set_layer(int id, const std::string& name) {
        if (name.empty()) return;
        if (ends_with_ci(name, ".mpg") || ends_with_ci(name, ".mpeg") || ends_with_ci(name, ".bm")) {
            // Round 12: MPEG-1 PS is played through core mpeg_video (pl_mpeg);
            // BMV stays BLOCKED (private codec) and is counted as skipped.
            start_movie(name);
            return;
        }
        if (id == 0) {
            // A new scene background drops transient character sprites from the previous scene.
            for (auto it = layers.begin(); it != layers.end();) { if (it->first >= 100) it = layers.erase(it); else ++it; }
        }
        layers[id] = name;
        dirty = true;
        log("layer[" + std::to_string(id) + "] = " + name);
    }

    // ---------- title layout ----------
    struct MenuDef { const char* id; const char* img; const char* fallback; };
    static const MenuDef* menu_defs(int& n) {
        // Image -> label mapping verified by decoding each sheet and viewing it
        // individually (the multi-image batch earlier had shuffled the order).
        static const MenuDef d[] = {
            {"menu:start", "SGTitle000000", "START"},
            {"menu:continue", "SGTitle000100", "CONTINUE"},
            {"menu:load", "SGTitle000200", "LOAD"},
            {"menu:config", "SGTitle000300", "CONFIG"},
            {"menu:gallery", "SGTitle000400", "GALLERY"},
            {"menu:exit", "SGTitle000500", "EXIT"},
            {"menu:official", "SGTitle000600", "OFFICIAL"},
            {"menu:append", "SGTitle000700", "APPEND"},
        };
        n = 8; return d;
    }
    struct LangDef { const char* id; const char* img; const char* fallback; };
    static const LangDef* lang_defs(int& n) {
        static const LangDef d[] = {
            {"lang:jp", "SGTitle001000", "日本語"},
            {"lang:en", "SGTitle001100", "English"},
            {"lang:tc", "SGTitle001200", "繁體中文"},
            {"lang:sc", "SGTitle001300", "简体中文"},
            {"lang:kr", "SGTitle001400", "한국어"},
        };
        n = 5; return d;
    }
    static constexpr int kMenuX = 1570, kMenuY0 = 335, kMenuStep = 90, kMenuW = 320, kMenuH = 90;

    // Language button rectangles (native sheet cells). Uses cached image size when available.
    std::vector<BgiHotZone> lang_zones() {
        std::vector<BgiHotZone> out;
        int n = 0; const LangDef* d = lang_defs(n);
        int x = 56; const int bottom = 1066, gap = 14;
        for (int i = 0; i < n; ++i) {
            auto img = get_image(d[i].img);
            int cw = img ? img->width / 3 : 150;
            int ch = img ? img->height : 44;
            BgiHotZone z; z.id = d[i].id; z.x = x; z.y = bottom - ch; z.w = cw; z.h = ch;
            out.push_back(z);
            x += cw + gap;
        }
        return out;
    }

    std::vector<BgiHotZone> hotzones() {
        std::vector<BgiHotZone> out;
        if (confirm_exit) {
            out.push_back({"dialog:no", 0, 0, q->stats_.width, q->stats_.height});
            return out;
        }
        if (mode != Mode::Title) return out;
        // Round 12: clickable geometry comes from title._bp's own icon-input item
        // table (91:BA descriptor rects) once the live title VM has bound it.
        if (!title_bp_zones.empty()) return title_bp_zones;
        int n = 0; const MenuDef* m = menu_defs(n);
        for (int i = 0; i < n; ++i) {
            BgiHotZone z; z.id = m[i].id; z.x = kMenuX; z.y = kMenuY0 + i * kMenuStep; z.w = kMenuW; z.h = kMenuH;
            out.push_back(z);
        }
        for (const auto& z : lang_zones()) out.push_back(z);
        return out;
    }
    std::string hover_zone_id() {
        for (const auto& z : hotzones())
            if (q->pointer_x_ >= z.x && q->pointer_x_ < z.x + z.w && q->pointer_y_ >= z.y && q->pointer_y_ < z.y + z.h) return z.id;
        return {};
    }
    std::string menu_id_at(int idx) {
        int n = 0; const MenuDef* m = menu_defs(n);
        if (idx < 0 || idx >= n) return {};
        return m[idx].id;
    }

    void compose_title() {
        BgiStats& S = q->stats_;
        const int W = S.width, H = S.height;
        if (q->surface_.rgba.size() != (size_t)W * (size_t)H * 4) q->surface_.reset(W, H);
        q->surface_.clear(8, 8, 12, 255);
        // Round 12: the visible title is assembled from title._bp's own executed graph
        // outputs: its background composite (SGTitle990000 + the ver_number/ver_append
        // overlays the BP program blitted into slot 0x700) and the per-state region
        // bitmaps it cut from every SGTitle sheet (normal / dim / active cells).
        // Menu placement stays the adapter layout: title._bp's sprite placement refers to
        // object-internal bitmaps (0x4xx) whose allocator is not modelled yet.
        bool bp_art = false;
        {
            auto bit = title_bp_back_slot >= 0 ? bp_pixels.find(title_bp_back_slot) : bp_pixels.end();
            if (bit != bp_pixels.end() && bit->second) { q->surface_.blit_bgra_scaled(*bit->second, 0, 0, W, H); bp_art = true; }
            else { auto bg = get_image("sgtitle990000"); if (bg) q->surface_.blit_bgra_scaled(*bg, 0, 0, W, H); else q->surface_.clear(14, 12, 24, 255); }
        }
        // Real localized title logo over the artwork.
        auto logo = get_image("sgtitle990100_" + lang_file(lang));
        if (!logo) logo = get_image("sgtitle990100_jp");
        if (logo) q->surface_.blit_bgra_scaled(*logo, 0, 0, W, H);

        std::string hover = hover_zone_id();
        std::string hl = !hover.empty() ? hover : menu_id_at(selected);
        SoftGlyphRaster& glyph = q->glyph_;

        // Menu buttons: title._bp region bitmaps (cell 0 normal, cell 2 active) first,
        // then the sheet-cell fallback, then the text fallback.
        int n = 0; const MenuDef* m = menu_defs(n);
        for (int i = 0; i < n; ++i) {
            const int x = kMenuX, y = kMenuY0 + i * kMenuStep;
            const bool act = hl == m[i].id;
            const int cell = act ? 2 : 0;
            const Image* bpi = bp_sheet_cell(m[i].img, cell);
            if (bpi && bpi->width > 0) { q->surface_.blit_bgra(*bpi, x, y, 255); bp_art = true; continue; }
            auto img = get_image(m[i].img);
            if (img && img->width >= 3) {
                const int cw = img->width / 3, ch = img->height;
                q->surface_.blit_bgra_rect(*img, cell * cw, 0, cw, ch, x, y, 255);
            } else if (glyph) {
                q->surface_.fill_rect(x, y, kMenuW, kMenuH, act ? 230 : 70, act ? 60 : 60, act ? 120 : 74, 235);
                SoftTextStyle st; st.size = 34; st.r = st.g = st.b = 250; st.shadow = true;
                soft_draw_text(q->surface_, glyph, m[i].fallback, x + 24, y + 26, kMenuW - 40, st, 1);
            }
        }
        // Language buttons: title._bp region bitmaps first, then the sheet-cell fallback.
        int ln = 0; const LangDef* ld = lang_defs(ln);
        auto lz = lang_zones();
        for (int i = 0; i < ln && i < (int)lz.size(); ++i) {
            const bool cur = lang == std::string(ld[i].id + 5);
            const bool act = (hl == ld[i].id) || cur;
            const int cell = act ? 2 : 0;
            const Image* bpi = bp_sheet_cell(ld[i].img, cell);
            if (bpi && bpi->width > 0) { q->surface_.blit_bgra(*bpi, lz[(size_t)i].x, lz[(size_t)i].y, 255); bp_art = true; continue; }
            auto img = get_image(ld[i].img);
            if (img && img->width >= 3) {
                const int cw = img->width / 3, ch = img->height;
                q->surface_.blit_bgra_rect(*img, cell * cw, 0, cw, ch, lz[(size_t)i].x, lz[(size_t)i].y, 255);
            } else if (glyph) {
                q->surface_.fill_rect(lz[(size_t)i].x, lz[(size_t)i].y, lz[(size_t)i].w, lz[(size_t)i].h, cur ? 230 : 60, cur ? 60 : 60, cur ? 120 : 80, 235);
                SoftTextStyle st; st.size = 24; st.r = st.g = st.b = 250;
                soft_draw_text(q->surface_, glyph, ld[i].fallback, lz[(size_t)i].x + 10, lz[(size_t)i].y + 8, lz[(size_t)i].w - 16, st, 1);
            }
        }
        title_bp_visible = bp_art;
        S.bp_title_visible = bp_art;
        if (glyph) {
            // Footer / adapter transparency line (not part of the original UI).
            SoftTextStyle st; st.size = 18; st.r = 235; st.g = 235; st.b = 240; st.shadow = true;
            const std::string foot = std::string(bp_art ? "BGI/Ethornell 标题（可见标题图元来自 title._bp 图元请求：合成底图+区域位图）" : "BGI/Ethornell 标题菜单（适配器合成回退）") + "  语言=" + lang +
                                     "（" + lang_file(lang) + "._bsi）  章节=" + std::to_string(chapter_order().size()) +
                                     "  字体=" + (q->stats_.font_face.empty() ? std::string("-") : q->stats_.font_face) +
                                     "  存档=" + (save_dir.empty() ? std::string("内存") : std::string("磁盘槽0-2"));
            soft_draw_text(q->surface_, glyph, foot, 24, 16, W - 48, st, 1);
            if (hint_frames > 0 && !hint.empty()) {
                q->surface_.fill_rect(40, 70, std::min(W - 80, 40 + soft_text_width(hint, 26) + 32), 46, 10, 10, 20, 200);
                SoftTextStyle hs; hs.size = 26; hs.r = 255; hs.g = 225; hs.b = 140; hs.shadow = true;
                soft_draw_text(q->surface_, glyph, hint, 56, 78, W - 112, hs, 1);
            }
        }
        if (confirm_exit) {
            std::string dlg = "sgdialog990000_" + lang_file(lang);
            auto dimg = get_image(dlg);
            if (!dimg) dimg = get_image("sgdialog990000");
            if (dimg) q->surface_.blit_bgra_scaled(*dimg, 0, 0, W, H);
            else {
                q->surface_.fill_rect(0, 0, W, H, 0, 0, 0, 170);
                if (glyph) {
                    SoftTextStyle st; st.size = 44; st.r = st.g = st.b = 255; st.shadow = true;
                    soft_draw_text(q->surface_, glyph, "要退出吗？（点击/Enter = 退出，Backspace = 取消）", 460, 500, W - 920, st, 1);
                }
            }
        }
        q->status_ = bp_art ? std::string("标题（title._bp 图元合成）") : std::string("标题菜单（适配器合成回退）");
        dirty = false;
        if (bp_art && title_bp_source.empty()) {
            title_bp_source = "title._bp";
            char b[200];
            std::snprintf(b, sizeof b, "title._bp drives visible title: background composite slot=0x%x, %d sheet region set(s), executed=%d",
                          title_bp_back_slot, (int)title_bp_sheet_regions.size(), title_vm ? title_vm->executed : 0);
            log(b);
        }
    }

    // ---------- story: BCS VM ----------
    std::string str_at(uint32_t off) {
        if (off >= code.size()) return {};
        size_t e = off;
        while (e < code.size() && code[e]) ++e;
        return bgi_decode_text(code.data() + off, e - off, "data01000.arc");
    }
    BcsVal popv() { if (stack.empty()) { BcsVal v; return v; } BcsVal v = std::move(stack.back()); stack.pop_back(); return v; }
    int32_t popi() { BcsVal v = popv(); return (v.kind == BcsVal::Str) ? 0 : v.i; }
    void pushi(int32_t v) { BcsVal x; x.kind = BcsVal::Int; x.i = v; stack.push_back(std::move(x)); }

    void play_bgm(const std::string& name) {
        if (bgm_name == name && !bgm.pcm.empty()) return;
        std::vector<uint8_t> raw; OverlayReadProvenance prov;
        if (!q->read_resource(name, raw, &prov) || raw.size() < 16) { log("BGM missing: " + name); return; }
        const uint32_t off = le32(raw.data());
        if (std::memcmp(raw.data() + 4, "bw  ", 4) != 0 || off < 8 || off >= raw.size()) { log("BGM format not BW: " + name); return; }
        OggPcm dec;
        if (!decode_ogg(raw.data() + off, raw.size() - off, dec) || dec.pcm.empty()) { log("BGM decode failed: " + name); return; }
        bgm.sample_rate = dec.sample_rate; bgm.channels = dec.channels; bgm.pcm = std::move(dec.pcm); bgm_cursor = 0;
        bgm_name = name; q->stats_.sample_rate = bgm.sample_rate; q->stats_.channels = bgm.channels;
        ++q->stats_.bgm_tracks; ++q->stats_.audio;
        log("BGM: " + name + " from=" + prov.layer + " rate=" + std::to_string(bgm.sample_rate) +
            " channels=" + std::to_string(bgm.channels) + " samples=" + std::to_string(bgm.pcm.size()));
    }
    void play_voice(const std::string& name) {
        std::vector<uint8_t> raw; OverlayReadProvenance prov;
        if (!q->read_resource(name, raw, &prov) || raw.size() < 16) { log("voice missing: " + name); return; }
        const uint32_t off = le32(raw.data());
        if (std::memcmp(raw.data() + 4, "bw  ", 4) != 0 || off < 8 || off >= raw.size()) { log("voice format not BW: " + name); return; }
        OggPcm dec;
        if (!decode_ogg(raw.data() + off, raw.size() - off, dec) || dec.pcm.empty()) { log("voice decode failed: " + name); return; }
        voice.sample_rate = dec.sample_rate; voice.channels = dec.channels; voice.pcm = std::move(dec.pcm);
        voice_cursor = 0; voice_name = name;
        ++q->stats_.voices_decoded;
        log("voice: " + name + " from=" + prov.layer + " rate=" + std::to_string(voice.sample_rate) +
            " channels=" + std::to_string(voice.channels) + " samples=" + std::to_string(voice.pcm.size()));
    }
    void play_se(const std::string& name) {
        std::vector<uint8_t> raw; OverlayReadProvenance prov;
        if (!q->read_resource(name, raw, &prov) || raw.size() < 16) { log("SE missing: " + name); return; }
        const uint32_t off = le32(raw.data());
        if (std::memcmp(raw.data() + 4, "bw  ", 4) != 0 || off < 8 || off >= raw.size()) return;
        OggPcm dec;
        if (!decode_ogg(raw.data() + off, raw.size() - off, dec) || dec.pcm.empty()) { log("SE decode failed: " + name); return; }
        ++q->stats_.se_decoded;
        log("SE: " + name + " from=" + prov.layer + " rate=" + std::to_string(dec.sample_rate) +
            " channels=" + std::to_string(dec.channels) + " samples=" + std::to_string(dec.pcm.size()));
    }

    enum class StepResult { Continue, Yield, Finished, Error, Unsupported, Movie };

    // ---------- round 12: MPEG-1 movie playback (core mpeg_video.cpp / pl_mpeg) ----------
    bool movie_active() const { return movie && movie->valid(); }
    bool start_movie(const std::string& name) {
        BgiStats& S = q->stats_;
        const std::string lname = lower_ascii(name);
        if (ends_with_ci(lname, ".bm")) {
            // BGI BMV: container metadata only (private arithmetic-coded DCT blocks,
            // no public decoder) -> stays skipped / BLOCKED, never reported as played.
            ++S.movies_skipped;
            if (logged_missing.insert("movie:" + lname).second) {
                std::vector<uint8_t> raw; OverlayReadProvenance prov;
                std::string extra;
                if (q->read_resource(name, raw, &prov) && raw.size() >= 64) {
                    BmvHeaderInfo info; std::string be;
                    if (probe_bmv(raw.data(), raw.size(), info, &be)) {
                        extra = " container=BF_Movie " + std::to_string(info.width) + "x" + std::to_string(info.height) + " bpp=" + std::to_string(info.bpp) +
                                " fps=" + std::to_string(info.fps) + " frames=" + std::to_string(info.frame_count) + " key_interval=" + std::to_string(info.key_interval) +
                                " quant_jpeg_div5=" + (info.quant_tables_jpeg_div5 ? "1" : "0") + " codec=BLOCKED(private arithmetic DCT)";
                    } else extra = " container probe failed: " + be;
                }
                log("movie not played (BMV codec BLOCKED): " + name + extra);
            }
            return false;
        }
        if (!ends_with_ci(lname, ".mpg") && !ends_with_ci(lname, ".mpeg")) return false;
        if (movie) end_movie(false);
        std::vector<uint8_t> raw; OverlayReadProvenance prov;
        if (!q->read_resource(name, raw, &prov) || raw.size() < 0x100) { log("movie missing: " + name); return false; }
        std::unique_ptr<MpegVideoFile> mv(new MpegVideoFile());
        std::string e;
        if (!mv->open(raw, &e)) { log("movie open failed: " + name + " reason=" + e + " bytes=" + std::to_string(raw.size())); return false; }
        movie = std::move(mv); movie_res = name; movie_frames_decoded = 0; movie_step_acc = 0.0;
        movie_frame = Image{};
        S.movie_name = name; S.movie_width = movie->width(); S.movie_height = movie->height(); ++S.movies_played;
        log("movie play: " + name + " " + std::to_string(movie->width()) + "x" + std::to_string(movie->height()) + " fps=" + std::to_string(movie->fps()) +
            " duration_ms=" + std::to_string((long long)movie->duration_ms()) + " bytes=" + std::to_string(raw.size()) + " from=" + prov.layer + " decoder=pl_mpeg(MPEG-1 PS)");
        // present the first decoded frame immediately
        if (!movie_next_frame()) { log("movie decode failed on first frame: " + name); end_movie(true); return false; }
        return true;
    }
    bool movie_next_frame() {
        if (!movie) return false;
        std::string e;
        if (!movie->decode_next(&e)) return false;
        const uint8_t* px = movie->frame_bgra();
        const int w = movie->width(), h = movie->height();
        if (!px || w <= 0 || h <= 0) return false;
        // pl_mpeg's plm_frame_to_bgra writes B,G,R only (alpha byte not filled by the
        // converter), so treat the frame as opaque: has_alpha=false makes the surface
        // blit use the RGB channels at full opacity.
        movie_frame.width = w; movie_frame.height = h; movie_frame.has_alpha = false;
        movie_frame.bgra.assign(px, px + (size_t)w * (size_t)h * 4);
        ++movie_frames_decoded; ++q->stats_.movie_frames;
        return true;
    }
    void end_movie(bool eof) {
        if (!movie) return;
        const std::string name = movie_res;
        const int frames = movie_frames_decoded;
        movie->close(); movie.reset(); movie_res.clear(); movie_frame = Image{};
        dirty = true;
        log(std::string(eof ? "movie end (eof): " : "movie end (skipped): ") + name + " frames=" + std::to_string(frames));
        if (mode == Mode::Story && movie_from_bcs) { movie_from_bcs = false; if (!done) run_until_yield(); }
    }
    // One engine frame (30 fps) of the active movie: pace the 25 fps source by
    // pl_mpeg decode_next and blit the BGRA frame scaled to the 1920x1080 surface.
    void compose_movie() {
        BgiStats& S = q->stats_;
        if (!movie) return;
        const int W = S.width, H = S.height;
        movie_step_acc += movie->fps() / 30.0;
        while (movie && movie_step_acc >= 1.0 - 1e-9) { if (!movie_next_frame()) { end_movie(true); return; } movie_step_acc -= 1.0; }
        if (!movie) return;
        if (q->surface_.rgba.size() != (size_t)W * (size_t)H * 4) q->surface_.reset(W, H);
        q->surface_.clear(0, 0, 0, 255);
        if (!movie_frame.bgra.empty() && movie_frame.width > 0 && movie_frame.height > 0) q->surface_.blit_bgra_scaled(movie_frame, 0, 0, W, H);
        char b[200];
        std::snprintf(b, sizeof b, "MPEG-1 播放中: %s 帧#%d (%dx%d, pl_mpeg)", movie_res.c_str(), movie_frames_decoded, movie_frame.width, movie_frame.height);
        q->status_ = b;
    }

    void handle_msg(const std::vector<BcsVal>& args) {
        std::string orig_text, orig_speaker;
        if (args.size() >= 5) {
            const BcsVal& namev = args[args.size() - 2];
            const BcsVal& textv = args[args.size() - 1];
            if (textv.kind == BcsVal::Str) orig_text = textv.s;
            if (namev.kind == BcsVal::Str) orig_speaker = namev.s;
        } else {
            for (auto it = args.rbegin(); it != args.rend(); ++it)
                if (it->kind == BcsVal::Str) { orig_text = it->s; break; }
        }
        cur_orig_text_ = orig_text; cur_orig_speaker_ = orig_speaker;
        cur_idx = msg_index++;
        has_current_msg = true;
        apply_localization();
        ++q->stats_.messages; ++q->stats_.bcs_yields;
        page = 0; compute_pages();
        dirty = true;
        log("BCS msg #" + std::to_string(cur_idx) + " [" + lang + "] " + (q->speaker_.empty() ? std::string("-") : q->speaker_) +
            ": " + q->message_);
    }

    void handle_script_call(std::vector<BcsVal>& args) {
        std::string fn;
        for (auto it = args.rbegin(); it != args.rend(); ++it)
            if (it->kind == BcsVal::Str && ascii_ident(it->s)) { fn = it->s; break; }
        std::string res;
        for (const auto& v : args) {
            if (v.kind == BcsVal::Str && v.s != fn && !v.s.empty() && v.s[0] != '_' && !ends_with_ci(v.s, ".txt")) { res = v.s; break; }
        }
        int slot = (!args.empty() && args[0].kind != BcsVal::Str) ? args[0].i : 0;
        if (fn == "DrawBustFace") { if (!res.empty()) set_layer(220 + slot, res); }
        else if (fn == "DrawStandgraphic") { if (!res.empty()) set_layer(100 + slot, res); }
        else if (fn == "PlusStandgraphic1") { if (!res.empty()) set_layer(100 + slot, res); }
        else if (fn == "FadeAllBustshots2") {
            for (auto it = layers.begin(); it != layers.end();) { if (it->first >= 200 && it->first < 300) it = layers.erase(it); else ++it; }
            dirty = true; log("script_call FadeAllBustshots2: bust layers cleared");
        }
        else if (fn == "DrawScene2") { if (!res.empty()) set_layer(0, res); }
        else if (fn == "_PlayBGM") { if (!res.empty()) play_bgm(res); }
        else if (fn == "_PlayVoice") { if (!res.empty()) play_voice(res); }
        else if (fn == "_PlaySE") { if (!res.empty()) play_se(res); }
        else { ++q->stats_.bcs_unsupported; set_hint("未实现的脚本函数调用: " + fn, 90); log("script_call (not implemented): " + fn); }
    }

    StepResult bcs_step() {
        BgiStats& S = q->stats_;
        if (pc + 4 > code.size()) return StepResult::Finished;
        const size_t ins_pc = pc; (void)ins_pc;
        const uint32_t op = le32(code.data() + pc); pc += 4;
        int32_t i1 = 0, i2 = 0, i3 = 0;
        auto rd_i = [&](int32_t& v) -> bool {
            if (pc + 4 > code.size()) return false;
            v = (int32_t)le32(code.data() + pc); pc += 4; return true;
        };
        bool has_i = false;
        auto need_check = [&]() -> bool { return pc <= code.size(); };
        // Operand shapes (public BCS format: opcode + fixed operand words).
        switch (op) {
            case 0x000: case 0x002: case 0x004: case 0x005: case 0x006: case 0x007:
            case 0x008: case 0x009: case 0x00a: case 0x00b: case 0x00c: case 0x00d: case 0x00e: case 0x00f:
            case 0x012: case 0x013: case 0x014: case 0x015: case 0x016: case 0x017:
            case 0x019: case 0x03f:
                if (!rd_i(i1)) return StepResult::Finished;
                has_i = true; break;
            case 0x001: case 0x003: case 0x07e:
                if (!rd_i(i1)) return StepResult::Finished;
                has_i = true; break;
            case 0x07b:
                if (!rd_i(i1) || !rd_i(i2) || !rd_i(i3)) return StepResult::Finished;
                break;
            case 0x07f:
                if (!rd_i(i1) || !rd_i(i2)) return StepResult::Finished;
                break;
            default: break;
        }
        (void)has_i; (void)need_check;
        ++S.bcs_instructions;
        switch (op) {
            case 0x000: pushi(i1); return StepResult::Continue;
            case 0x001: { BcsVal v; v.kind = BcsVal::Addr; v.i = i1; stack.push_back(v); return StepResult::Continue; }
            case 0x002: { BcsVal v; v.kind = BcsVal::BaseOff; v.i = i1; stack.push_back(v); return StepResult::Continue; }
            case 0x003: { BcsVal v; v.kind = BcsVal::Str; v.s = str_at((uint32_t)i1); stack.push_back(std::move(v)); return StepResult::Continue; }
            case 0x004: case 0x005: case 0x006: case 0x007: pushi(i1); return StepResult::Continue;
            case 0x008: { auto it = mem.find(i1); stack.push_back(it == mem.end() ? BcsVal{} : it->second); return StepResult::Continue; }
            case 0x009: { BcsVal v = popv(); mem[i1] = v; stack.push_back(std::move(v)); return StepResult::Continue; }
            case 0x00a: { BcsVal v = popv(); argmem[i1] = std::move(v); return StepResult::Continue; }
            case 0x00b: case 0x00c: case 0x00d: case 0x00e: case 0x00f: case 0x012: case 0x013: case 0x014: case 0x015: case 0x016: case 0x017:
                ++S.bcs_unsupported; return StepResult::Continue;
            case 0x010: pushi(base); return StepResult::Continue;
            case 0x011: base = popi(); return StepResult::Continue;
            case 0x018: { const int32_t t = popi(); if (t >= 0 && (size_t)t + 4 <= code.size()) { pc = (size_t)t; return StepResult::Continue; } return StepResult::Error; }
            case 0x019: {  // jc(flag): stack [cond, target]
                const int32_t target = popi(); const int32_t cond = popi();
                const bool take = ((cond != 0) == (i1 != 0));  // jc(mode): jump when cond truthiness matches mode
                if (take) { if (target >= 0 && (size_t)target < code.size()) pc = (size_t)target; else return StepResult::Error; }
                return StepResult::Continue;
            }
            case 0x01a: { const int32_t t = popi(); call_stack.push_back(pc); if (t >= 0 && (size_t)t < code.size()) { pc = (size_t)t; return StepResult::Continue; } return StepResult::Error; }
            case 0x01b:
                if (!call_stack.empty()) { pc = call_stack.back(); call_stack.pop_back(); return StepResult::Continue; }
                return StepResult::Finished;
            case 0x01e: (void)popi(); return StepResult::Continue;
            case 0x01f: return StepResult::Continue;
            case 0x020: case 0x021: case 0x022: case 0x023: case 0x024: case 0x025: case 0x026: case 0x027: case 0x029: case 0x02a: case 0x02b: {
                const int32_t b = popi(), a = popi(); int32_t r = 0;
                switch (op) {
                    case 0x020: r = (int32_t)((uint32_t)a + (uint32_t)b); break;
                    case 0x021: r = (int32_t)((uint32_t)a - (uint32_t)b); break;
                    case 0x022: r = (int32_t)((uint32_t)a * (uint32_t)b); break;
                    case 0x023: r = b ? a / b : 0; break;
                    case 0x024: r = b ? a % b : 0; break;
                    case 0x025: r = a & b; break;
                    case 0x026: r = a | b; break;
                    case 0x027: r = a ^ b; break;
                    case 0x029: r = (int32_t)((uint32_t)a << ((uint32_t)b & 31)); break;
                    case 0x02a: r = (int32_t)((uint32_t)a >> ((uint32_t)b & 31)); break;
                    case 0x02b: r = a >> ((uint32_t)b & 31); break;
                }
                pushi(r); return StepResult::Continue;
            }
            case 0x028: pushi(~popi()); return StepResult::Continue;
            case 0x030: case 0x031: case 0x032: case 0x033: case 0x034: case 0x035: case 0x038: case 0x039: {
                const int32_t b = popi(), a = popi(); int32_t r = 0;
                switch (op) {
                    case 0x030: r = a == b; break; case 0x031: r = a != b; break;
                    case 0x032: r = a <= b; break; case 0x033: r = a >= b; break;
                    case 0x034: r = a < b; break;  case 0x035: r = a > b; break;
                    case 0x038: r = (a != 0) && (b != 0); break; case 0x039: r = (a != 0) || (b != 0); break;
                }
                pushi(r); return StepResult::Continue;
            }
            case 0x03a: pushi(popi() == 0 ? 1 : 0); return StepResult::Continue;
            case 0x03f: pending_nargs = i1; return StepResult::Continue;
            case 0x040: { const int32_t f = popi(), t = popi(), c = popi(); pushi(c != 0 ? t : f); return StepResult::Continue; }
            case 0x048: case 0x049: { const double ang = (double)popi() / 65536.0; pushi((int32_t)((op == 0x048 ? std::sin(ang) : std::cos(ang)) * 65536.0)); return StepResult::Continue; }
            case 0x07b: case 0x07e: case 0x07f: return StepResult::Continue;
            case 0x0e0: { BcsVal v = popv(); const int32_t idx = popi(); globals[idx] = std::move(v); return StepResult::Continue; }
            case 0x0e1: { const int32_t idx = popi(); auto it = globals.find(idx); stack.push_back(it == globals.end() ? BcsVal{} : it->second); return StepResult::Continue; }
            case 0x0e2: case 0x0e3: return StepResult::Continue;
            case 0x0e5: { int n = pending_nargs; pending_nargs = -1; while (n-- > 0) (void)popv(); pushi(0); return StepResult::Continue; }
            case 0x0e6: return StepResult::Continue;
            case 0x0e7: { int n = pending_nargs; pending_nargs = -1; while (n-- > 0) (void)popv(); pushi(0); return StepResult::Continue; }
            case 0x0f0: case 0x0f3: {  // exec_script: consume pending args (script registration in `main`)
                int n = pending_nargs; pending_nargs = -1;
                if (n > 0) { while (n-- > 0) (void)popv(); }
                else { while (!stack.empty()) (void)popv(); }
                return StepResult::Continue;
            }
            case 0x0f4: return StepResult::Continue;
            case 0x0f6: (void)popv(); return StepResult::Continue;
            case 0x0f7: { (void)popv(); pushi(1); return StepResult::Continue; }  // resolver_entry -> resolved
            case 0x0f9: (void)popv(); return StepResult::Continue;
            case 0x0fe: return StepResult::Continue;
            default: break;
        }
        // ---- native / engine commands ----
        int n = pending_nargs; pending_nargs = -1;
        std::vector<BcsVal> args;
        if (op == 0x140 || op == 0x01c) {
            if (n >= 0) { const size_t take = std::min((size_t)n, stack.size()); args.assign(stack.end() - (std::ptrdiff_t)take, stack.end()); stack.erase(stack.end() - (std::ptrdiff_t)take, stack.end()); }
            else { args.swap(stack); }
        } else if (n > 0) {
            const size_t take = std::min((size_t)n, stack.size());
            args.assign(stack.end() - (std::ptrdiff_t)take, stack.end());
            stack.erase(stack.end() - (std::ptrdiff_t)take, stack.end());
        }
        switch (op) {
            case 0x140: handle_msg(args); return StepResult::Yield;
            case 0x141: case 0x145: case 0x151: case 0x156: return StepResult::Continue;  // message window control
            case 0x160: case 0x16f: log("selection op " + std::to_string(op) + " (no options in this script; ignored)"); return StepResult::Continue;
            case 0x180: case 0x190: {
                for (const auto& v : args) if (v.kind == BcsVal::Str) { play_bgm(v.s); break; }
                return StepResult::Continue;
            }
            case 0x185: case 0x186: case 0x189: case 0x196: case 0x1a7: return StepResult::Continue;  // fades (visual/audio envelope only)
            case 0x195: bgm.pcm.clear(); bgm_name.clear(); return StepResult::Continue;               // fade out BGM
            case 0x1a0: for (const auto& v : args) if (v.kind == BcsVal::Str) { play_se(v.s); break; } return StepResult::Continue;
            case 0x1a4: for (const auto& v : args) if (v.kind == BcsVal::Str) { play_voice(v.s); break; } return StepResult::Continue;
            case 0x1a6: voice.pcm.clear(); voice_cursor = 0; voice_name.clear(); return StepResult::Continue;
            case 0x1bf: {
                // Scenario movie call: MPEG-1 PS plays through pl_mpeg; BMV stays skipped.
                std::string mv;
                for (const auto& v : args) if (v.kind == BcsVal::Str) { mv = v.s; break; }
                if (!mv.empty() && start_movie(mv)) { movie_from_bcs = true; return StepResult::Movie; }
                if (mv.empty()) ++S.movies_skipped;
                return StepResult::Continue;
            }
            case 0x01c: handle_script_call(args); return StepResult::Continue;
            case 0x110: case 0x111: case 0x11d: case 0x120: case 0x121: case 0x122: case 0x123: case 0x124:
            case 0x126: case 0x139: case 0x13b: case 0x13f:
                return StepResult::Continue;
            case 0x12c: pushi(0); return StepResult::Continue;
            case 0x220: return StepResult::Continue;  // preload hint
            case 0x230: case 0x231: case 0x232: case 0x233: case 0x2c0: case 0x2c2: case 0x2c8:
            case 0x340: case 0x348: case 0x380: case 0x388: case 0x38d:
                return StepResult::Continue;  // effect / filter / wait timing
            case 0x300: case 0x301: case 0x304: {
                int layer = 0; std::string name;
                for (const auto& v : args) if (v.kind != BcsVal::Str) { layer = v.i; break; }
                for (const auto& v : args) if (v.kind == BcsVal::Str) { name = v.s; break; }
                set_layer(layer, name);
                return StepResult::Continue;
            }
            case 0x306: { int id = 0; for (const auto& v : args) if (v.kind != BcsVal::Str) { id = v.i; break; } layers.erase(id); dirty = true; log("layer[" + std::to_string(id) + "] cleared"); return StepResult::Continue; }
            case 0x307: case 0x308: return StepResult::Continue;
            case 0x280: case 0x281: case 0x284: {
                for (const auto& v : args) if (v.kind == BcsVal::Str) { set_layer(0, v.s); break; }
                return StepResult::Continue;
            }
            case 0x2d0: { for (const auto& v : args) if (v.kind == BcsVal::Str) { set_layer(300, v.s); break; } return StepResult::Continue; }
            case 0x2d2: return StepResult::Continue;
            default: break;
        }
        ++S.bcs_unsupported;
        if (logged_missing.insert("bcsop:" + std::to_string(op)).second) log("unsupported scenario opcode: 0x" + std::to_string(op));
        return StepResult::Continue;
    }

    void finish_story() {
        BgiStats& S = q->stats_;
        done = true; has_current_msg = false; q->waiting_click_ = false;
        log("BCS finish: " + script_name + " messages=" + std::to_string(msg_index) + " instructions=" +
            std::to_string(S.bcs_instructions) + " unsupported=" + std::to_string(S.bcs_unsupported));
        ++S.chapters_completed;
        const auto& order = chapter_order();
        const std::string finished = script_name;
        q->message_.clear(); q->speaker_.clear();
        // Multi-chapter playback: follow the chapter order registered by `main`.
        int next = -1;
        if (auto_chapters && chapter_index >= 0 && chapter_index + 1 < (int)order.size()) next = chapter_index + 1;
        else if (chapter_index < 0) {
            for (size_t i = 0; i + 1 < order.size(); ++i) if (order[i] == finished) { next = (int)i + 1; break; }
        }
        if (next >= 0) {
            const std::string nxt = order[(size_t)next];
            log("BCS next chapter: " + finished + " -> " + nxt + " (" + std::to_string(next + 1) + "/" + std::to_string(order.size()) + ")");
            if (start_story(nxt)) return;
            log("next chapter not loadable: " + nxt);
        }
        story_done = true; mode = Mode::Title; selected = 0; confirm_exit = false; dirty = true;
        q->status_ = finished + " 播放完毕（最终章 END），返回标题菜单";
    }

    bool load_script_code(const std::string& script, std::vector<uint8_t>& out_code, std::string& layer, size_t& decoded_size) {
        std::vector<uint8_t> raw; OverlayReadProvenance prov;
        if (!q->read_resource(script, raw, &prov) || raw.size() < 0x20) return false;
        std::vector<uint8_t> dec;
        if (raw.size() >= 16 && std::memcmp(raw.data(), "DSC FORMAT 1.00\0", 16) == 0) {
            std::string e;
            if (!dsc_decompress(raw.data(), raw.size(), dec, &e)) return false;
        } else dec = raw;
        if (dec.size() < 0x20 || std::memcmp(dec.data(), "BurikoCompiledScriptVer1.00\0", 28) != 0) return false;
        const uint32_t hdr = le32(dec.data() + 0x1c);
        const size_t body = (size_t)0x1c + (size_t)hdr;
        if (body + 16 > dec.size()) return false;
        out_code.assign(dec.begin() + (std::ptrdiff_t)body, dec.end());
        layer = prov.layer; decoded_size = dec.size();
        return true;
    }

    void run_until_yield() {
        BgiStats& S = q->stats_;
        int budget = 200000;
        while (!done && budget-- > 0) {
            const size_t before = pc;
            const StepResult r = bcs_step();
            if (r == StepResult::Movie) { q->waiting_click_ = false; dirty = true; return; }  // BCS paused; movie frames take over
            if (r == StepResult::Yield) { q->waiting_click_ = true; page = 0; compute_pages(); dirty = true; return; }
            if (r == StepResult::Finished) { finish_story(); return; }
            if (r == StepResult::Error) {
                log("BCS control-flow error near pc=0x" + std::to_string(pc) + " (before 0x" + std::to_string(before) + ")");
                finish_story(); return;
            }
        }
        if (!done) { q->waiting_click_ = true; set_hint("场景 VM 单步预算耗尽，点击重试"); log("BCS run budget exhausted at pc=" + std::to_string(pc)); }
        (void)S;
    }

    bool start_story(const std::string& script) {
        BgiStats& S = q->stats_;
        std::vector<uint8_t> raw; OverlayReadProvenance prov;
        if (!q->read_resource(script, raw, &prov) || raw.size() < 0x20) { log("story script not found: " + script); return false; }
        std::vector<uint8_t> dec;
        if (raw.size() >= 16 && std::memcmp(raw.data(), "DSC FORMAT 1.00\0", 16) == 0) {
            std::string e;
            if (!dsc_decompress(raw.data(), raw.size(), dec, &e)) { log("story script DSC decode failed: " + script + ": " + e); return false; }
        } else dec = raw;
        if (dec.size() < 0x20 || std::memcmp(dec.data(), "BurikoCompiledScriptVer1.00\0", 28) != 0) { log("story script header invalid: " + script); return false; }
        const uint32_t hdr = le32(dec.data() + 0x1c);
        const size_t body = (size_t)0x1c + (size_t)hdr;
        if (body + 16 > dec.size()) { log("story script body offset invalid: " + script); return false; }
        script_name = script;
        {
            const auto& order = chapter_order();
            chapter_index = -1;
            for (size_t i = 0; i < order.size(); ++i) if (order[i] == script) { chapter_index = (int)i; break; }
            S.current_chapter = script;
        }
        code.assign(dec.begin() + (std::ptrdiff_t)body, dec.end());
        pc = 0; stack.clear(); mem.clear(); argmem.clear(); globals.clear(); base = 0; call_stack.clear();
        pending_nargs = -1; msg_index = 0; done = false; story_done = false; has_current_msg = false; cur_idx = -1;
        cur_orig_text_.clear(); cur_orig_speaker_.clear(); pages = 1; page = 0; wrapped.clear();
        layers.clear(); bgm.pcm.clear(); voice.pcm.clear(); bgm_cursor = voice_cursor = 0; bgm_name.clear(); voice_name.clear();
        q->message_.clear(); q->speaker_.clear();
        mode = Mode::Story; confirm_exit = false; dirty = true; q->waiting_click_ = true; q->status_ = "BCS 场景运行中: " + script;
        ++S.scenes;
        log("BCS start: " + script + " chapter=" + (chapter_index >= 0 ? std::to_string(chapter_index + 1) + "/" + std::to_string(chapter_order().size()) : std::string("-")) +
            " from=" + prov.layer + " decoded=" + std::to_string(dec.size()) +
            " code=" + std::to_string(code.size()) + " lang=" + lang);
        run_until_yield();
        return true;
    }

    void advance_story() {
        if (mode != Mode::Story) return;
        if (movie) return;  // movie frames advance on their own; a click skips via on_confirm
        if (pages > 1 && page + 1 < pages) { ++page; dirty = true; return; }
        if (!q->waiting_click_) return;
        q->waiting_click_ = false;
        run_until_yield();
    }

    bool capture_state(SaveState& st) {
        if (mode != Mode::Story || !has_current_msg) return false;
        st = SaveState{};
        st.script_name = script_name; st.pc = pc; st.stack = stack; st.mem = mem; st.argmem = argmem; st.globals = globals;
        st.base = base; st.call_stack = call_stack; st.pending_nargs = pending_nargs; st.msg_index = msg_index; st.cur_idx = cur_idx;
        st.page = page; st.cur_orig_text = cur_orig_text_; st.cur_orig_speaker = cur_orig_speaker_; st.bgm_name = bgm_name;
        st.layers = layers; st.has_current_msg = true; st.lang = lang; st.code_hash = code_hash(code);
        return true;
    }
    static std::string serialize_state(const SaveState& st) {
        std::string o = "BGISAVE 1\n";
        o += "script=" + st.script_name + "\n";
        o += "lang=" + st.lang + "\n";
        o += "code_hash=" + std::to_string(st.code_hash) + "\n";
        o += "pc=" + std::to_string(st.pc) + "\n";
        o += "msg_index=" + std::to_string(st.msg_index) + "\n";
        o += "cur_idx=" + std::to_string(st.cur_idx) + "\n";
        o += "page=" + std::to_string(st.page) + "\n";
        o += "base=" + std::to_string(st.base) + "\n";
        o += "pending_nargs=" + std::to_string(st.pending_nargs) + "\n";
        o += "has_current_msg=" + std::to_string(st.has_current_msg ? 1 : 0) + "\n";
        o += "orig_text=" + hex_enc(st.cur_orig_text) + "\n";
        o += "orig_speaker=" + hex_enc(st.cur_orig_speaker) + "\n";
        o += "bgm=" + hex_enc(st.bgm_name) + "\n";
        for (const auto& v : st.stack) o += "stack=" + std::to_string((int)v.kind) + ":" + std::to_string(v.i) + ":" + hex_enc(v.s) + "\n";
        for (const auto& kv : st.mem) o += "mem=" + std::to_string(kv.first) + ":" + std::to_string((int)kv.second.kind) + ":" + std::to_string(kv.second.i) + ":" + hex_enc(kv.second.s) + "\n";
        for (const auto& kv : st.argmem) o += "arg=" + std::to_string(kv.first) + ":" + std::to_string((int)kv.second.kind) + ":" + std::to_string(kv.second.i) + ":" + hex_enc(kv.second.s) + "\n";
        for (const auto& kv : st.globals) o += "glob=" + std::to_string(kv.first) + ":" + std::to_string((int)kv.second.kind) + ":" + std::to_string(kv.second.i) + ":" + hex_enc(kv.second.s) + "\n";
        for (size_t v : st.call_stack) o += "call=" + std::to_string(v) + "\n";
        for (const auto& kv : st.layers) o += "layer=" + std::to_string(kv.first) + ":" + hex_enc(kv.second) + "\n";
        return o;
    }
    static bool parse_state(const std::string& text, SaveState& st, std::string& err) {
        st = SaveState{};
        if (text.rfind("BGISAVE 1", 0) != 0) { err = "bad magic"; return false; }
        auto pv = [](const std::string& v, BcsVal& x) -> bool {
            const size_t a = v.find(':'); if (a == std::string::npos) return false;
            const size_t b = v.find(':', a + 1); if (b == std::string::npos) return false;
            x.kind = (BcsVal::Kind)std::atoi(v.substr(0, a).c_str());
            x.i = (int32_t)std::strtol(v.substr(a + 1, b - a - 1).c_str(), nullptr, 10);
            x.s = hex_dec(v.substr(b + 1));
            return true;
        };
        size_t pos = 0;
        while (pos < text.size()) {
            size_t e = text.find('\n', pos); if (e == std::string::npos) e = text.size();
            const std::string line = text.substr(pos, e - pos); pos = e + 1;
            if (line.empty()) continue;
            const size_t eq = line.find('=');
            const std::string k = eq == std::string::npos ? line : line.substr(0, eq);
            const std::string v = eq == std::string::npos ? std::string() : line.substr(eq + 1);
            if (k == "script") st.script_name = v;
            else if (k == "lang") st.lang = v;
            else if (k == "code_hash") st.code_hash = std::strtoull(v.c_str(), nullptr, 10);
            else if (k == "pc") st.pc = (size_t)std::strtoull(v.c_str(), nullptr, 10);
            else if (k == "msg_index") st.msg_index = std::atoi(v.c_str());
            else if (k == "cur_idx") st.cur_idx = std::atoi(v.c_str());
            else if (k == "page") st.page = std::atoi(v.c_str());
            else if (k == "base") st.base = (int32_t)std::strtol(v.c_str(), nullptr, 10);
            else if (k == "pending_nargs") st.pending_nargs = std::atoi(v.c_str());
            else if (k == "has_current_msg") st.has_current_msg = std::atoi(v.c_str()) != 0;
            else if (k == "orig_text") st.cur_orig_text = hex_dec(v);
            else if (k == "orig_speaker") st.cur_orig_speaker = hex_dec(v);
            else if (k == "bgm") st.bgm_name = hex_dec(v);
            else if (k == "stack") { BcsVal x; if (pv(v, x)) st.stack.push_back(std::move(x)); }
            else if (k == "mem" || k == "arg" || k == "glob") {
                const size_t c = v.find(':'); if (c == std::string::npos) continue;
                const int32_t key = (int32_t)std::strtol(v.substr(0, c).c_str(), nullptr, 10);
                BcsVal x; if (pv(v.substr(c + 1), x)) { if (k == "mem") st.mem[key] = std::move(x); else if (k == "arg") st.argmem[key] = std::move(x); else st.globals[key] = std::move(x); }
            } else if (k == "call") st.call_stack.push_back((size_t)std::strtoull(v.c_str(), nullptr, 10));
            else if (k == "layer") {
                const size_t c = v.find(':'); if (c == std::string::npos) continue;
                st.layers[(int)std::strtol(v.substr(0, c).c_str(), nullptr, 10)] = hex_dec(v.substr(c + 1));
            }
        }
        if (st.script_name.empty()) { err = "missing script"; return false; }
        return true;
    }
    int count_disk_slots() const {
        if (save_dir.empty()) return 0;
        int n = 0;
        for (int s = 0; s < 3; ++s) { std::vector<uint8_t> raw; if (read_file_utf8(save_path(s), raw) && !raw.empty()) ++n; }
        return n;
    }
    bool save_slot(int slot) {
        if (slot < 0 || slot > 2) return false;
        SaveState st;
        if (!capture_state(st)) { set_hint("当前没有可存档的对话"); return false; }
        mem_slots[slot] = st; mem_slot_ok[slot] = true; has_save = true; if (slot == 0) save = st;
        bool disk = false; size_t bytes = 0;
        if (!save_dir.empty()) {
            ensure_dir_utf8(save_dir);
            const std::string text = serialize_state(st); bytes = text.size();
            if (write_file_utf8(save_path(slot), text.data(), text.size())) disk = true;
            else log("save write failed: " + save_path(slot));
        }
        ++q->stats_.saves_written;
        q->stats_.save_slots_found = count_disk_slots();
        set_hint("已存档（槽 " + std::to_string(slot) + (disk ? " · 磁盘" : " · 内存") + "）: " + script_name + " #" + std::to_string(cur_idx));
        log("SAVE slot" + std::to_string(slot) + ": script=" + script_name + " msg=" + std::to_string(cur_idx) + " pc=" + std::to_string(pc) +
            (disk ? " to=" + save_path(slot) + " bytes=" + std::to_string(bytes) : std::string(" memory-only")));
        return true;
    }
    bool load_slot(int slot) {
        if (slot < 0 || slot > 2) return false;
        SaveState st; bool ok = false; bool from_disk = false;
        if (mem_slot_ok[slot]) { st = mem_slots[slot]; ok = true; }
        else if (!save_dir.empty()) {
            std::vector<uint8_t> raw;
            if (read_file_utf8(save_path(slot), raw) && !raw.empty()) {
                std::string e;
                ok = parse_state(std::string(raw.begin(), raw.end()), st, e);
                if (!ok) log("save parse failed (" + save_path(slot) + "): " + e);
                from_disk = true;
            }
        }
        if (!ok) return false;
        std::vector<uint8_t> new_code; std::string layer; size_t decoded = 0;
        if (!load_script_code(st.script_name, new_code, layer, decoded)) { log("LOAD slot" + std::to_string(slot) + ": script missing " + st.script_name); return false; }
        if (code_hash(new_code) != st.code_hash) { log("LOAD slot" + std::to_string(slot) + ": script hash mismatch for " + st.script_name + " (script changed since save)"); return false; }
        code = new_code;
        script_name = st.script_name; pc = st.pc; stack = st.stack; mem = st.mem; argmem = st.argmem; globals = st.globals;
        base = st.base; call_stack = st.call_stack; pending_nargs = st.pending_nargs; msg_index = st.msg_index; cur_idx = st.cur_idx;
        cur_orig_text_ = st.cur_orig_text; cur_orig_speaker_ = st.cur_orig_speaker;
        layers = st.layers; has_current_msg = st.has_current_msg; done = false; story_done = false;
        chapter_index = -1;
        { const auto& order = chapter_order(); for (size_t i = 0; i < order.size(); ++i) if (order[i] == script_name) { chapter_index = (int)i; break; } }
        q->stats_.current_chapter = script_name;
        mode = Mode::Story; confirm_exit = false; q->waiting_click_ = true;
        if (!st.bgm_name.empty() && bgm_name != st.bgm_name) play_bgm(st.bgm_name);
        voice.pcm.clear(); voice_cursor = 0; voice_name.clear();
        apply_localization();
        compute_pages();
        page = st.page; if (page >= pages) page = pages - 1; if (page < 0) page = 0;
        dirty = true;
        ++q->stats_.saves_loaded;
        set_hint("已读取存档（槽 " + std::to_string(slot) + (from_disk ? " · 磁盘" : " · 内存") + "）: " + script_name + " #" + std::to_string(cur_idx));
        log("LOAD slot" + std::to_string(slot) + ": script=" + script_name + " msg=" + std::to_string(cur_idx) + " pc=" + std::to_string(pc) + (from_disk ? " from=disk" : " from=memory"));
        return true;
    }
    void quick_save() { save_slot(0); }
    bool load_save() {
        for (int s = 0; s < 3; ++s) if (mem_slot_ok[s] && load_slot(s)) return true;
        if (!save_dir.empty()) for (int s = 0; s < 3; ++s) {
            std::vector<uint8_t> raw;
            if (read_file_utf8(save_path(s), raw) && !raw.empty() && load_slot(s)) return true;
        }
        return false;
    }

    void return_to_title() {
        mode = Mode::Title; selected = 0; confirm_exit = false; dirty = true;
        has_current_msg = false; q->waiting_click_ = false;
        q->message_.clear(); q->speaker_.clear();
        log("return to title");
    }

    // ---------- input ----------
    void activate(const std::string& id) {
        if (id == "menu:start") { start_story("riptrip_01"); return; }
        if (id == "menu:load" || id == "menu:continue") { if (!load_save()) set_hint(save_dir.empty() ? "没有可读取的存档（剧情中按 2 快速存档到槽 0）" : "没有可读取的存档（剧情中按 2 快速存档：内存+磁盘槽 0）"); return; }
        if (id == "menu:exit") { confirm_exit = true; dirty = true; log("EXIT clicked: confirming"); return; }
        if (id == "menu:official") { set_hint("OFFICIAL: https://sukerasparo.com/somero/liptrip/index.html"); return; }
        if (id == "menu:config") { set_hint("CONFIG 未实现（可用底部语言按钮切换语言）"); return; }
        if (id == "menu:gallery") { set_hint("GALLERY 未实现（omake._bp/omakecg._bp 未执行）"); return; }
        if (id == "menu:append") { set_hint("APPEND 未实现（标题为追加内容入口，本版本无数据）"); return; }
        if (id.rfind("lang:", 0) == 0) { set_language(id.substr(5)); return; }
        if (id == "dialog:no") { confirm_exit = false; dirty = true; return; }
    }

    bool set_language(const std::string& l) {
        bool valid = false; for (const auto& x : lang_list()) if (x == l) valid = true;
        if (!valid) return false;
        const std::string old = lang;
        lang = l; q->stats_.language = l; ensure_pack(l);
#ifdef VGEMU_BGI_WIN32
        if (q->glyph_is_default_ && !external_font_active && q->stats_.otf_fonts_loaded > 0 && q->stats_.cfg_font_source == "none") {
            q->glyph_ = make_bgi_gdi_glyph_raster(otf_face_for_language(), &q->stats_.font_face);
            log("glyph raster face=" + q->stats_.font_face + " lang=" + l);
        }
#endif
        if (mode == Mode::Story && has_current_msg) { apply_localization(); compute_pages(); }
        dirty = true; set_hint("语言已切换: " + old + " -> " + l);
        log("language set: " + l + " pack=" + (ensure_pack(l) ? "ok" : "missing"));
        return true;
    }

    void on_confirm() {
        if (movie) { end_movie(false); return; }  // click skips the running movie and resumes the scenario
        if (confirm_exit) { q->exited_ = true; dirty = true; return; }
        if (mode == Mode::Title) {
            // Round 12: route the click through title._bp's icon-input processors first.
            const std::string bp_id = title_bp_click(q->pointer_x_, q->pointer_y_);
            if (!bp_id.empty()) { activate(bp_id); return; }
            const std::string hz = hover_zone_id();
            if (!hz.empty()) activate(hz);
            else activate(menu_id_at(selected));
        } else {
            advance_story();
        }
    }
    void on_key(int key, bool down) {
        if (key == 0) {
            if (down && !q->confirm_down_) on_confirm();
            q->confirm_down_ = down;
            return;
        }
        if (!down) return;
        if (key == 1) {
            if (mode == Mode::Title) { if (confirm_exit) { confirm_exit = false; dirty = true; } }
            else return_to_title();
        } else if (key == 2) {
            if (mode == Mode::Title) { selected = (selected + 7) % 8; dirty = true; }
            else quick_save();
        } else if (key == 3) {
            if (mode == Mode::Title) { selected = (selected + 1) % 8; dirty = true; }
            else advance_story();
        }
    }

    // ---------- compose ----------
    void compose_story() {
        BgiStats& S = q->stats_;
        const int W = S.width, H = S.height;
        if (q->surface_.rgba.size() != (size_t)W * (size_t)H * 4) q->surface_.reset(W, H);
        q->surface_.clear(0, 0, 0, 255);
        for (const auto& kv : layers) draw_full(kv.second);
        // Message window artwork (real SGMsgWnd990000, 1920x228).
        if (!draw_at("sgmsgwnd990000", 0, H - kWinH)) q->surface_.fill_rect(40, H - kWinH + 14, W - 80, kWinH - 28, 30, 20, 22, 228);
        SoftGlyphRaster& glyph = q->glyph_;
        if (glyph) {
            int text_y = H - kWinH + 46;
            if (!q->speaker_.empty()) {
                if (!draw_at("sgmsgwnd990100", 72, H - kWinH - 28)) q->surface_.fill_rect(72, H - kWinH - 28, 260, 54, 58, 36, 40, 235);
                SoftTextStyle ns; ns.size = 30; ns.r = 255; ns.g = 244; ns.b = 236; ns.shadow = true;
                soft_draw_text(q->surface_, glyph, q->speaker_, 98, H - kWinH - 17, 214, ns, 1);
            }
            const int first = page * kMaxLines;
            SoftTextStyle ts; ts.size = kTextSize; ts.r = 250; ts.g = 247; ts.b = 240; ts.shadow = true;
            for (int i = 0; i < kMaxLines && first + i < (int)wrapped.size(); ++i)
                draw_line_bgi(wrapped[(size_t)(first + i)], kTextX, text_y + i * kLineHeight, ts);
            if (pages > 1) {
                SoftTextStyle ps; ps.size = 22; ps.r = 255; ps.g = 220; ps.b = 150; ps.shadow = true;
                const std::string pg = std::to_string(page + 1) + "/" + std::to_string(pages);
                soft_draw_text(q->surface_, glyph, pg, W - 170, H - 88, 120, ps, 1);
            }
            // advance marker (small triangle-like indicator)
            const int mx = W - 100, my = H - 76;
            for (int i = 0; i < 8; ++i) q->surface_.fill_rect(mx + i, my + i, 16 - 2 * i, 2, 255, 226, 170, 230);
        }
    }

    // ---------- audio output ----------
    void build_audio(AudioChunk& audio) {
        audio = AudioChunk{};
        if (bgm.channels > 0 && bgm.sample_rate > 0 && !bgm.pcm.empty()) {
            audio.sample_rate = bgm.sample_rate; audio.channels = bgm.channels;
            const size_t frames = (size_t)(bgm.sample_rate / 30);
            const size_t samples = std::max<size_t>((size_t)bgm.channels, frames * (size_t)bgm.channels);
            const size_t total = bgm.pcm.size();
            const size_t start = bgm_cursor % total;
            const size_t first = std::min(samples, total - start);
            audio.pcm.insert(audio.pcm.end(), bgm.pcm.begin() + (std::ptrdiff_t)start, bgm.pcm.begin() + (std::ptrdiff_t)(start + first));
            if (first < samples) audio.pcm.insert(audio.pcm.end(), bgm.pcm.begin(), bgm.pcm.begin() + (std::ptrdiff_t)(samples - first));
            bgm_cursor = (start + samples) % total;
        }
        if (!voice.pcm.empty() && voice.channels == (audio.channels ? audio.channels : voice.channels) &&
            (audio.sample_rate == 0 || audio.sample_rate == voice.sample_rate)) {
            if (audio.sample_rate == 0) { audio.sample_rate = voice.sample_rate; audio.channels = voice.channels; }
            const size_t n = voice.pcm.size();
            const size_t frames = (size_t)(audio.sample_rate / 30) * (size_t)audio.channels;
            size_t remaining = frames;
            while (remaining > 0 && voice_cursor < n) {
                const size_t chunk = std::min(remaining, n - voice_cursor);
                if (audio.pcm.size() < voice_cursor + chunk) audio.pcm.resize(voice_cursor + chunk, 0);
                for (size_t i = 0; i < chunk; ++i) {
                    const int32_t mix = (int32_t)audio.pcm[voice_cursor + i] + (int32_t)voice.pcm[voice_cursor + i];
                    audio.pcm[voice_cursor + i] = (int16_t)std::max<int32_t>(-32768, std::min<int32_t>(32767, mix));
                }
                voice_cursor += chunk; remaining -= chunk;
            }
            if (voice_cursor >= n) { voice.pcm.clear(); voice_cursor = 0; voice_name.clear(); }
        }
    }

    std::string current_status() const {
        if (movie) return "MPEG-1 播放中: " + movie_res + " 帧#" + std::to_string(movie_frames_decoded) + " (" + std::to_string(movie_frame.width) + "x" + std::to_string(movie_frame.height) + ", pl_mpeg)";
        if (mode == Mode::Title && story_done) return script_name + " 播放完毕（END），返回标题菜单";
        if (mode == Mode::Title) return confirm_exit ? "退出确认" : (title_bp_visible ? std::string("标题（title._bp 图元合成）") : std::string("标题菜单（START/LOAD/语言/EXIT）"));
        std::string s = "场景 " + script_name + " 消息#" + std::to_string(cur_idx) + " 语言=" + lang;
        if (pages > 1) s += " 页" + std::to_string(page + 1) + "/" + std::to_string(pages);
        return s;
    }
};

// ============================================================================
// BgiEngine methods (round 5)
// ============================================================================
BgiEngine::BgiEngine() : impl_(new Impl()) { impl_->q = this; }
BgiEngine::~BgiEngine() = default;

const std::vector<std::string>& BgiEngine::languages() { return Impl::lang_list(); }

void BgiEngine::log_line(const std::string& line) {
    log_ += line; log_ += '\n'; std::fprintf(stderr, "[bgi] %s\n", line.c_str());
}

int BgiEngine::probe(const GameSource& src) const {
    if (!src.file_size) return 0;
    uint64_t n = 0; int score = 0;
    if (src.file_size("BGI.hvl", n) && n >= 0x110) score += 25;
    if (src.file_size("BGI.gdb", n) && n >= 32) score += 15;
    if (src.file_size("data01000.arc", n) && n >= 16) score += 30;
    std::vector<uint8_t> sig;
    if (src.read_file && src.read_file("data01000.arc", sig) && sig.size() >= 12 && std::memcmp(sig.data(), "BURIKO ARC20", 12) == 0) score += 30;
    return std::min(score, 100);
}

bool BgiEngine::load_archives(std::string* err) {
    std::vector<DirEntry> dir;
    if (!list_dir_utf8(src_.root, dir)) { if (err) *err = "cannot enumerate game directory"; return false; }
    std::vector<std::string> names;
    std::set<std::string> ordered_names;
    std::vector<uint8_t> hvl;
    if (src_.read_file && src_.read_file("BGI.hvl", hvl) && hvl.size() >= 16 &&
        std::memcmp(hvl.data(), "BHV_V2__", 8) == 0) {
        const uint32_t count = le32(hvl.data() + 12);
        if (count <= 1024 && 16ull + (uint64_t)count * 0x100 <= hvl.size()) {
            for (uint32_t i = 0; i < count; ++i) {
                const uint8_t* row = hvl.data() + 16 + (size_t)i * 0x100;
                std::string name = decode_name(row, 0x100);
                if (name.empty()) continue;
                const std::string ln = lower_ascii(name);
                if (ln.size() >= 4 && ln.substr(ln.size() - 4) == ".arc") {
                    if (ordered_names.insert(ln).second) names.push_back(name);
                }
            }
            stats_.hvl_ordered_archives = (int)names.size();
            log_line("BGI.hvl order parsed: listed_arc_layers=" + std::to_string(names.size()));
        } else if (count <= 1024 && hvl.size() >= 16ull + (uint64_t)count * 0x100) {
            log_line("BGI.hvl directory rejected: signature valid but row shape mismatch");
        } else {
            const uint64_t row_bytes = 0x100;
            const uint64_t max_rows = hvl.size() > 16 ? (hvl.size() - 16) / row_bytes : 0;
            if (count <= 1024 && max_rows >= count) {
                for (uint32_t i = 0; i < count; ++i) {
                    const uint8_t* row = hvl.data() + 16 + (size_t)i * row_bytes;
                    std::string name = decode_name(row, (size_t)row_bytes);
                    if (name.empty()) continue;
                    const std::string ln = lower_ascii(name);
                    if (ln.size() >= 4 && ln.substr(ln.size() - 4) == ".arc" && ordered_names.insert(ln).second) names.push_back(name);
                }
                stats_.hvl_ordered_archives = (int)names.size();
                log_line("BGI.hvl fixed-row order parsed: listed_arc_layers=" + std::to_string(names.size()));
            } else log_line("BGI.hvl directory rejected: invalid count or truncated records");
        }
    } else log_line("BGI.hvl missing or unsupported; archive order falls back to filename sort");
    std::vector<std::string> fallback;
    for (const auto& e : dir) {
        if (e.is_dir) continue;
        std::string ln = lower_ascii(e.name);
        if (ln.size() >= 4 && ln.substr(ln.size() - 4) == ".arc" && !ordered_names.count(ln)) fallback.push_back(e.name);
    }
    // The BGI.hvl table supplies the native mount order. Unlisted ARC files
    // (typically patches or external packs) are appended deterministically.
    std::sort(fallback.begin(), fallback.end(), [](const std::string& a, const std::string& b) {
        return lower_ascii(a) < lower_ascii(b);
    });
    names.insert(names.end(), fallback.begin(), fallback.end());
    int priority = 100;
    int patch_priority = 1100;
    for (const auto& name : names) {
        auto ar = std::make_shared<Archive>(); ar->name = name; ar->path = src_.root + "/" + name;
        if (!file_size_utf8(ar->path, ar->size) || ar->size < 16) continue;
        ar->fp = open_file_utf8(ar->path, "rb"); if (!ar->fp) continue;
        std::vector<uint8_t> first(16);
#ifdef VGEMU_BGI_WIN32
        if (_fseeki64(ar->fp, 0, SEEK_SET) != 0 || std::fread(first.data(), 1, first.size(), ar->fp) != first.size()) continue;
#else
        if (fseeko(ar->fp, 0, SEEK_SET) != 0 || std::fread(first.data(), 1, first.size(), ar->fp) != first.size()) continue;
#endif
        if (std::memcmp(first.data(), "BURIKO ARC20", 12) != 0) { log_line("skip non ARC20: " + name); continue; }
        uint32_t count = le32(first.data() + 12);
        if (count > 0xfffff || 16ull + (uint64_t)count * 0x80 > ar->size) { log_line("reject invalid ARC20 directory: " + name); continue; }
        std::vector<uint8_t> index(16 + (size_t)count * 0x80);
#ifdef VGEMU_BGI_WIN32
        if (_fseeki64(ar->fp, 0, SEEK_SET) != 0 || std::fread(index.data(), 1, index.size(), ar->fp) != index.size()) continue;
#else
        if (fseeko(ar->fp, 0, SEEK_SET) != 0 || std::fread(index.data(), 1, index.size(), ar->fp) != index.size()) continue;
#endif
        std::string e;
        const std::string lname = lower_ascii(name);
        const bool is_patch_pack = lname.find("patch") != std::string::npos || lname.find("chs") != std::string::npos || lname.find("cn") != std::string::npos;
        if (!bgi_arc20_parse(index, ar->size, ar->entries, ar->data_offset, &e, is_patch_pack)) { log_line("ARC20 parse failed: " + name + ": " + e); continue; }
        std::vector<OverlayEntry> virtual_entries; virtual_entries.reserve(ar->entries.size());
        for (const auto& item : ar->entries) {
            OverlayEntry v; v.path = item.path; v.size = item.size;
            v.read = [owner = ar, item](std::vector<uint8_t>& out) { return owner->read(item, out); };
            virtual_entries.push_back(std::move(v));
        }
        const int layer_priority = is_patch_pack ? patch_priority++ : priority++;
        if (!overlay_->add_entries(name, layer_priority, std::move(virtual_entries), &e)) {
            log_line("overlay add failed: " + name + ": " + e); continue;
        }
        stats_.archives++; stats_.entries += (int)ar->entries.size(); archives_.push_back(std::move(ar));
    }
    if (!stats_.archives) { if (err) *err = "no readable BURiKO ARC20 archives"; return false; }
    return true;
}

void BgiEngine::discover_resources() {
    resources_.clear();
    std::set<std::string> seen;
    for (const auto& ar : archives_) {
        for (const auto& e : ar->entries) {
            const std::string ext = lower_ascii(e.path);
            if (ext.size() >= 4 && (ext.substr(ext.size() - 4) == "._bp" || ext.substr(ext.size() - 4) == ".scr" || ext.substr(ext.size() - 4) == "._bsi")) {
                if (seen.insert(ext).second) { resources_.push_back({ext, true}); ++stats_.scripts; }
            }
        }
    }
}

bool BgiEngine::start(const GameSource& src, std::string* err) {
    src_ = src; overlay_.reset(new OverlaySource()); archives_.clear(); resources_.clear();
    err_.clear(); log_.clear(); status_.clear(); message_.clear(); speaker_.clear(); stats_ = BgiStats{};
    g_bgi_decode_override_count = 0; g_bgi_decode_fallback_count = 0; g_bgi_stats_for_decode = &stats_;
    frame_no_ = 0; pointer_x_ = pointer_y_ = 0; confirm_down_ = false; exited_ = false; message_log_.clear();
    waiting_click_ = false;
    { const bool keep_external = glyph_ && !glyph_is_default_; glyph_is_default_ = false; if (!keep_external) glyph_ = SoftGlyphRaster(); }
    impl_.reset(new Impl()); impl_->q = this;
    auto fail = [&](const std::string& s) { err_ = s; if (err) *err = s; log_line("start FAIL: " + s); return false; };
    // Round 7: external per-game config (vgemu_config.json > VGEMU_TEXT_ENCODING /
    // VGEMU_FONT_FILE env > built-in detector). Invalid JSON/font stops start
    // with a diagnostic, matching the shared game_config contract.
    if (!vgemu::load_vgemu_config(src.root, g_bgi_cfg)) return fail("vgemu_config: " + g_bgi_cfg.error);
    stats_.cfg_present = g_bgi_cfg.present;
    stats_.cfg_encoding = g_bgi_cfg.text.encoding_name;
    stats_.cfg_encoding_source = g_bgi_cfg.text.encoding_source;
    stats_.cfg_font_source = g_bgi_cfg.text.font_source;
    stats_.cfg_font_path = g_bgi_cfg.text.font_path;
    for (const auto& n : g_bgi_cfg.notes) log_line("[vgemu_config] " + n);
    log_line("[vgemu_config] present=" + std::string(g_bgi_cfg.present ? "1" : "0") + " encoding=[" + g_bgi_cfg.text.encoding_name + "] source=" +
             g_bgi_cfg.text.encoding_source + " font_source=" + g_bgi_cfg.text.font_source + " font=[" + g_bgi_cfg.text.font_path + "]");
    std::vector<DirEntry> top;
    std::string e;
    if (!load_archives(&e)) return fail(e);
    if (!list_dir_utf8(src.root, top)) return fail("cannot enumerate game directory for loose overlays");
    std::vector<std::string> patch_dirs;
    for (const auto& entry : top) {
        if (!entry.is_dir) continue;
        const std::string ln = lower_ascii(entry.name);
        if (ln == "userdata") continue;
        if (ln.find("patch") != std::string::npos || ln.find("chs") != std::string::npos ||
            ln.find("cn") != std::string::npos || ln.find("translation") != std::string::npos || ln == "overlay")
            patch_dirs.push_back(entry.name);
    }
    std::vector<OverlayEntry> loose_entries;
    for (const auto& entry : top) {
        if (entry.is_dir) continue;
        const std::string ln = lower_ascii(entry.name);
        if (ln.size() >= 4 && ln.substr(ln.size() - 4) == ".arc") continue;
        const std::string full = src.root + "/" + entry.name;
        uint64_t size = 0;
        if (!file_size_utf8(full, size)) continue;
        OverlayEntry v; v.path = entry.name; v.size = size;
        v.read = [full](std::vector<uint8_t>& out) { return read_file_utf8(full, out); };
        loose_entries.push_back(std::move(v));
    }
    if (!overlay_->add_entries("loose-game", 1000, std::move(loose_entries), &e)) return fail("loose game layer: " + e);
    int loose_priority = 1200;
    for (const auto& patch_dir : patch_dirs) {
        std::string er;
        const int current_priority = loose_priority++;
        const bool ok = overlay_->add_directory("loose-patch:" + patch_dir, src.root + "/" + patch_dir, current_priority, &er);
        log_line("patch directory mount: " + patch_dir + " priority=" + std::to_string(current_priority) +
                 " result=" + (ok ? "ok" : er));
    }
    discover_resources();
    stats_.game_title = "リップ・トリップ～編集長はわたしの解熱剤～";
    stats_.width = 1920; stats_.height = 1080;
    surface_.reset(stats_.width, stats_.height);
#ifdef VGEMU_BGI_WIN32
    // Consume the CJK OpenType fonts shipped in system.arc (NotoSansMonoCJK*):
    // register them as private process fonts and use them for the default
    // glyph raster (falls back to Microsoft YaHei when unavailable, e.g. a
    // synthetic stage without system.arc). Platform layers may still inject
    // their own raster through set_glyph_raster().
    {
        struct OtfRes { const char* res; const char* face; };
        const OtfRes otfs[] = {
            {"NotoSansMonoCJKsc-Regular.otf", "Noto Sans Mono CJK SC"},
            {"NotoSansMonoCJKtc-Regular.otf", "Noto Sans Mono CJK TC"},
            {"NotoSansMonoCJKkr-Regular.otf", "Noto Sans Mono CJK KR"},
        };
        for (const auto& o : otfs) {
            std::vector<uint8_t> raw;
            if (read_resource(o.res, raw) && bgi_register_otf_face(raw)) {
                ++stats_.otf_fonts_loaded;
                log_line(std::string("OTF font registered from system.arc: ") + o.res + " (" + std::to_string(raw.size()) + " bytes) face=" + o.face);
            } else log_line(std::string("OTF font unavailable: ") + o.res);
        }
    }
    if (g_bgi_cfg.text.has_font_file && !glyph_) {
        std::string fpath, ferr;
        if (vgemu::game_config_resolve_font(g_bgi_cfg, src.root, fpath, &ferr)) {
            stats_.cfg_font_path = fpath;
            std::string face;
            if (bgi_register_font_file_win(fpath, face)) {
                glyph_ = make_bgi_gdi_glyph_raster(face, &stats_.font_face);
                glyph_is_default_ = true; impl_->external_font_active = true; stats_.cfg_font_applied = true;
                log_line("[vgemu_config] font applied: " + fpath + " face=[" + face + "]");
            } else {
                log_line("[vgemu_config] font ignored: cannot read sfnt name table: " + fpath);
            }
        } else {
            log_line("[vgemu_config] font ignored: " + ferr);
        }
    } else if (g_bgi_cfg.text.has_font_file) {
        log_line("[vgemu_config] font configured (" + g_bgi_cfg.text.font_path + ") but external set_glyph_raster takes priority");
    }
    if (!glyph_) {
        const char* face = stats_.otf_fonts_loaded > 0 ? "Noto Sans Mono CJK SC" : "Microsoft YaHei";
        glyph_ = make_bgi_gdi_glyph_raster(face, &stats_.font_face);
        glyph_is_default_ = true;
        log_line(std::string("glyph raster: default GDI face requested=") + face + " resolved=" + stats_.font_face);
    } else if (!stats_.cfg_font_applied) {
        log_line("glyph raster: external raster supplied by platform");
    }
#else
    // Non-Windows (e.g. iOS): no built-in raster backend is compiled. The
    // OTF faces inside system.arc are only reported; glyph drawing requires
    // the platform to inject a raster via set_glyph_raster() (SoftGlyphRaster).
    {
        struct OtfRes { const char* res; const char* face; };
        const OtfRes otfs[] = {
            {"NotoSansMonoCJKsc-Regular.otf", "Noto Sans Mono CJK SC"},
            {"NotoSansMonoCJKtc-Regular.otf", "Noto Sans Mono CJK TC"},
            {"NotoSansMonoCJKkr-Regular.otf", "Noto Sans Mono CJK KR"},
        };
        for (const auto& o : otfs) {
            std::vector<uint8_t> raw;
            if (read_resource(o.res, raw) && raw.size() > 64)
                log_line(std::string("OTF font resource present (platform raster required): ") + o.res + " (" + std::to_string(raw.size()) + " bytes) face=" + o.face);
            else log_line(std::string("OTF font unavailable: ") + o.res);
        }
    }
    if (g_bgi_cfg.text.has_font_file) {
        log_line("[vgemu_config] font configured (" + g_bgi_cfg.text.font_path + ") but this build has no built-in raster backend; supply set_glyph_raster()");
    }
    if (!glyph_) {
        log_line("glyph raster: no built-in backend on this platform; relying on platform set_glyph_raster (external raster). Text drawing is disabled until a raster is supplied.");
    } else if (!stats_.cfg_font_applied) {
        log_line("glyph raster: external raster supplied by platform");
    }
#endif
    stats_.chapters_total = (int)Impl::chapter_order().size();
    // Load the built-in multi-language text packs (data07000.arc *_._bsi).
    stats_.language = impl_->lang;
    for (const auto& l : languages()) impl_->ensure_pack(l);
    stats_.localizations_loaded = impl_->info_packs_loaded;
    log_line("localization packs: loaded=" + std::to_string(stats_.localizations_loaded) + "/5 default=" + impl_->lang);
    // Title BGM (same resource the 2nd-round adapter decoded: ov_bgm110, BW/Ogg).
    impl_->play_bgm("ov_bgm110");
    // Round 12: attach title._bp to the engine title loop and pump one boot slice so
    // its own graph requests (bitmaps, window, sprites, icon-input items) exist before
    // the first visible frame is composed.
    impl_->start_title_bp();
    impl_->pump_title_bp(impl_->title_bp_boot_quota);
    impl_->compose_title();
    stats_.save_slots_found = impl_->count_disk_slots();
    stats_.cfg_decode_override = g_bgi_decode_override_count;
    stats_.cfg_decode_fallback = g_bgi_decode_fallback_count;
    stats_.external_raster = glyph_ && !glyph_is_default_;
    log_line("chapters registered by main: " + std::to_string(stats_.chapters_total) + " (" + chapter_list_text() + ")");
    log_line("start ok: BGI/Ethornell ARC20 archives=" + std::to_string(stats_.archives) + " entries=" + std::to_string(stats_.entries) +
             " scripts=" + std::to_string(stats_.scripts) + " size=1920x1080 overlay=archive<loose<patch");
    log_line("title._bp live runtime: executed=" + std::to_string(stats_.bp_title_executed) + " bitmaps=" + std::to_string(stats_.bp_title_bitmaps) +
             " windows=" + std::to_string(stats_.bp_title_windows) + " sprites=" + std::to_string(stats_.bp_title_sprites) +
             " items=" + std::to_string(stats_.bp_title_items) + " visible_from_bp=" + (stats_.bp_title_visible ? "1" : "0") +
             (stats_.bp_title_visible ? std::string("") : std::string(" (adapter-composited fallback)")));
    log_line("overlay audit follows through overlay_audit_text()");
    return true;
}

bool BgiEngine::read_resource(const std::string& path, std::vector<uint8_t>& out, OverlayReadProvenance* provenance) const {
    if (!overlay_) return false;
    std::string p = normalize_member(path);
    if (overlay_->read_file(p, out, provenance, nullptr)) return true;
    // Some BGI callers omit the virtual extension and archive paths are flat.
    if (p.find('.') == std::string::npos) {
        if (overlay_->read_file(p + "._bp", out, provenance, nullptr)) return true;
        if (overlay_->read_file(p + ".bgi", out, provenance, nullptr)) return true;
        if (overlay_->read_file(p + ".bg", out, provenance, nullptr)) return true;
    }
    return false;
}

std::string BgiEngine::overlay_audit_text() const { return overlay_ ? overlay_->audit_text() : std::string(); }

bool BgiEngine::set_language(const std::string& lang) { return impl_ && impl_->set_language(lang); }
void BgiEngine::set_auto_chapters(bool on) { if (impl_) impl_->auto_chapters = on; }
std::string BgiEngine::title_bp_summary() const {
    if (!impl_ || !impl_->title_vm) return "title._bp: not attached";
    const BpVm& vm = *impl_->title_vm;
    int items = 0, procs = 0;
    for (const auto& kv : vm.input_procs) { ++procs; items += (int)kv.second.items.size(); }
    char b[512];
    std::snprintf(b, sizeof b, "title._bp live: executed=%d visible_from_bp=%d bitmaps=%d blits=%d windows=%d sprites=%d processors=%d items=%d polls=%d events_popped=%u events_queued=%u bytes=%d",
                  vm.executed, stats_.bp_title_visible ? 1 : 0, (int)vm.bitmaps.size(), vm.g_blit, (int)vm.windows.size(), (int)vm.sprites.size(),
                  procs, items, vm.icon_polls, (unsigned)vm.graph_events_popped, (unsigned)vm.graph_events_emitted, (int)vm.len);
    return b;
}
bool BgiEngine::title_bp_visible() const { return impl_ && stats_.bp_title_visible; }
bool BgiEngine::title_bp_click_at(int x, int y) {
    if (!impl_) return false;
    const std::string id = impl_->title_bp_click(x, y);
    if (id.empty()) return false;
    impl_->activate(id);
    return true;
}
bool BgiEngine::play_movie(const std::string& resource) { return impl_ && impl_->start_movie(resource); }
bool BgiEngine::movie_active() const { return impl_ && impl_->movie != nullptr; }
bool BgiEngine::movie_frame_info(int& w, int& h, int& decoded) const {
    if (!impl_ || !impl_->movie) return false;
    w = impl_->movie_frame.width; h = impl_->movie_frame.height; decoded = impl_->movie_frames_decoded;
    return true;
}
bool BgiEngine::start_story(const std::string& script) { return impl_ && impl_->start_story(script); }
bool BgiEngine::in_story() const { return impl_ && impl_->mode == Impl::Mode::Story; }
bool BgiEngine::story_done() const { return impl_ && impl_->story_done; }
std::vector<BgiHotZone> BgiEngine::hotzones() const { return impl_ ? impl_->hotzones() : std::vector<BgiHotZone>{}; }

bool BgiEngine::set_save_dir(const std::string& dir) {
    if (!impl_) return false;
    impl_->save_dir = dir;
    if (!dir.empty()) ensure_dir_utf8(dir);
    stats_.save_slots_found = impl_->count_disk_slots();
    if (!dir.empty()) log_line("save dir set: " + dir + " existing_slots=" + std::to_string(stats_.save_slots_found));
    return true;
}
const std::string& BgiEngine::save_dir() const { static const std::string empty; return impl_ ? impl_->save_dir : empty; }
std::vector<BgiSaveSlotInfo> BgiEngine::save_slots() const {
    std::vector<BgiSaveSlotInfo> out;
    for (int s = 0; s < 3; ++s) {
        BgiSaveSlotInfo z; z.slot = s;
        if (impl_ && impl_->mem_slot_ok[s]) {
            const auto& st = impl_->mem_slots[s];
            z.exists = true; z.script = st.script_name; z.message_index = st.cur_idx; z.page = st.page;
            z.layers = (int)st.layers.size(); z.text = st.cur_orig_text; z.path = "memory";
            std::string shown; if (impl_->lookup_script_text(impl_->lang, st.script_name, st.cur_idx, shown)) z.text = shown;
        } else if (impl_ && !impl_->save_dir.empty()) {
            std::vector<uint8_t> raw;
            if (read_file_utf8(impl_->save_path(s), raw) && !raw.empty()) {
                Impl::SaveState st; std::string e;
                if (Impl::parse_state(std::string(raw.begin(), raw.end()), st, e)) {
                    z.exists = true; z.script = st.script_name; z.message_index = st.cur_idx; z.page = st.page;
                    z.layers = (int)st.layers.size(); z.bytes = raw.size(); z.path = impl_->save_path(s); z.text = st.cur_orig_text;
                    std::string shown; if (impl_->lookup_script_text(impl_->lang, st.script_name, st.cur_idx, shown)) z.text = shown;
                }
            }
        }
        out.push_back(z);
    }
    return out;
}
bool BgiEngine::save_to_slot(int slot) { return impl_ && impl_->save_slot(slot); }
bool BgiEngine::load_from_slot(int slot) { return impl_ && impl_->load_slot(slot); }
const std::string& BgiEngine::chapter_list_text() const {
    static std::string s;
    s.clear();
    const auto& c = Impl::chapter_order();
    for (size_t i = 0; i < c.size(); ++i) { if (i) s += ","; s += c[i]; }
    return s;
}

void BgiEngine::set_pointer(int x, int y) { pointer_x_ = x; pointer_y_ = y; }

void BgiEngine::input(int key, bool down) { if (impl_) impl_->on_key(key, down); }

bool BgiEngine::step(Frame& frame, AudioChunk& audio) {
    audio = AudioChunk{}; ++frame_no_;
    if (!impl_) { frame = Frame{}; return false; }
    if (impl_->hint_frames > 0 && --impl_->hint_frames == 0) impl_->hint.clear();
    if (exited_) { frame = Frame{}; frame.width = 0; frame.height = 0; frame.rgba.clear(); return false; }
    if (impl_->movie) {
        // Round 12: an active MPEG-1 movie takes over the frame (30 fps pacing -> pl_mpeg BGRA).
        impl_->compose_movie();
        if (!impl_->movie && impl_->dirty) {
            if (impl_->mode == Impl::Mode::Story) impl_->compose_story();
            else if (impl_->mode == Impl::Mode::Title) impl_->compose_title();
        }
    } else if (impl_->mode == Impl::Mode::Title) {
        if (impl_->title_vm) {
            // Round 12: title._bp runs live in the title loop (one cooperative slice per frame).
            impl_->pump_title_bp(impl_->title_bp_frame_quota);
            ++stats_.bp_title_frames;
            impl_->dirty = true;
        }
        if (impl_->dirty) impl_->compose_title();
    } else {
        if (impl_->dirty) impl_->compose_story();
    }
    impl_->build_audio(audio);
    status_ = impl_->current_status();
    surface_.to_frame(frame);
    return true;
}

// ---------------------------------------------------------------------------
// BP (._bp) inspection: full decoder + core-subset VM trace.
// ---------------------------------------------------------------------------
BgiBpResult BgiEngine::bp_inspect(const std::string& script, int budget, bool execute) {
    BgiBpResult r; r.script = script;
    std::vector<uint8_t> raw; OverlayReadProvenance prov;
    if (!read_resource(script, raw, &prov) || raw.size() < 8) { r.error = "script not found in overlay"; return r; }
    std::vector<uint8_t> dec;
    if (raw.size() >= 16 && std::memcmp(raw.data(), "DSC FORMAT 1.00\0", 16) == 0) {
        std::string e;
        if (!dsc_decompress(raw.data(), raw.size(), dec, &e)) { r.error = "DSC decode failed: " + e; return r; }
    } else dec = raw;
    if (dec.size() < 8) { r.error = "script too small"; return r; }
    const uint32_t hdr = le32(dec.data());
    if (hdr < 4 || hdr >= dec.size()) { r.error = "bad BP header size"; return r; }
    r.bytes = (int)dec.size(); r.header_size = (int)hdr;
    const uint8_t* code = dec.data() + hdr; const size_t n = dec.size() - hdr;
    // Code end: last ret (0x17) followed by zero padding up to a 16-byte boundary
    // (public reference rule); else last ret byte.
    size_t code_end = n;
    { long last_padded = -1, last_any = -1;
      for (size_t i = 0; i < n; ++i) {
          if (code[i] != 0x17) continue;
          last_any = (long)i;
          const size_t pe = ((i + 1 + 15) / 16) * 16;
          if (pe <= n) { bool z = true; for (size_t k = i + 1; k < pe; ++k) if (code[k]) { z = false; break; } if (z) last_padded = (long)i; }
      }
      if (last_padded >= 0) code_end = (size_t)last_padded + 1;
      else if (last_any >= 0) code_end = (size_t)last_any + 1;
    }
    r.code_end = (int)code_end;
    // Linear decode pass (instruction count / native count).
    { size_t pc = 0; int count = 0, natives = 0, bad = 0;
      while (pc < code_end) {
          int kind = 0, sub = 0; int64_t imm = 0;
          const int sz = bp_decode(code, n, pc, kind, sub, imm);
          if (sz <= 0) { ++bad; break; }
          if (kind == 1) ++natives;
          ++count; pc += (size_t)sz;
      }
      r.instructions = count; r.natives = natives;
      if (bad) r.error = "linear decode stopped before code_end (unknown opcode or variable width)";
      stats_.bp_decoded_ops += count;
    }
    if (execute) {
        BpVm vm; vm.code_buf.assign(code, code + n); vm.code = vm.code_buf.data(); vm.len = vm.code_buf.size(); vm.trace_limit = 48;
        // Round 7: host callbacks let the BP VM read real game resources
        // (read-only) for FileExists / FileSize / ReadFileBytes.
        vm.read_res = [this](const std::string& p, std::vector<uint8_t>& out) { return read_resource(p, out); };
        vm.stat_res = [this](const std::string& p, uint64_t& sz) -> bool {
            if (src_.file_size && src_.file_size(p, sz)) return true;
            std::vector<uint8_t> raw;
            if (!read_resource(p, raw) || raw.empty()) return false;
            if (raw.size() >= 16 && std::memcmp(raw.data(), "DSC FORMAT 1.00\0", 16) == 0) {
                std::vector<uint8_t> dec;
                std::string de;
                if (dsc_decompress(raw.data(), raw.size(), dec, &de)) { sz = dec.size(); return true; }
            }
            sz = raw.size();
            return true;
        };
        // Round 12: GraphLoadBitmap resolves real resources through the overlay so
        // QueryBitmapInfo / bitmap regions / blits / object placement use real sizes.
        vm.graph_resource = [this](const std::string& name, int& w, int& h, int& fmt) {
            std::vector<uint8_t> raw;
            if (name.empty() || !read_resource(name, raw) || raw.empty()) return false;
            BgiImage im; std::string e;
            if (!bgi_image_decode(raw.data(), raw.size(), im, &e)) return false;
            w = im.width; h = im.height; fmt = 2;
            return true;
        };
        // BGI 1.678 boot prelude: ipl._bp registers the built-in mediation
        // programs before the game program runs (FF F0 slots): 0x40 =
        // sysprg.arc:loadbmpdx._bp, 0x41 = sysprg.arc:loadsysbmp._bp.
        {
            const size_t m40 = vm.append_bp_module("sysprg.arc", "loadbmpdx._bp");
            const size_t m41 = vm.append_bp_module("sysprg.arc", "loadsysbmp._bp");
            if (m40) vm.mediation[0x40] = m40;
            if (m41) vm.mediation[0x41] = m41;
        }
        vm.run(budget);
        r.executed = vm.executed; r.unsupported = vm.unsupported; r.stopped_on_budget = vm.stopped_budget;
        r.stopped_on_unsupported = vm.stopped_unsupported; r.trace = vm.trace;
        r.tail = vm.recent_text();
        r.halted_clean = vm.clean_ret; r.yielded = vm.yielded;
        r.loops_detected = vm.loops_detected; r.threads_started = vm.threads_started;
        r.code_calls = vm.code_calls; r.code_rets = vm.code_rets; r.yields_seen = vm.yields_seen;
        r.modules_loaded = (int)vm.modules.size(); r.modules_called = (int)vm.module_called.size();
        r.sentences_registered = (int)vm.sentence_tables.size();
        r.namespaces_registered = (int)vm.namespace_tables.size();
        r.messages_seen = (int)vm.scrip_messages.size();
        r.native_utf8_mode = vm.native_utf8_mode;
        r.sim_passes = vm.sim_passes; r.sim_resumes = vm.sim_resumes; r.sim_switches = vm.sim_switches;
        r.sim_preemptions = vm.preemptions; r.sim_tick = vm.tick;
        r.msg_enqueued = vm.msg_enq; r.msg_dequeued = vm.msg_deq;
        for (const auto& t : vm.tctx) { if (t.started && t.passes > 0) ++r.threads_active; if (t.done) ++r.threads_done; }
        {
            std::string obs;
            for (const auto& m : vm.modules) obs += "module " + m.archive + ":" + m.file + " code_start=" + std::to_string((unsigned)m.start) + " bytes=" + std::to_string((unsigned)(m.end - m.start)) + (m.called ? " called=1" : " called=0") + "\n";
            for (const auto& t : vm.threads) obs += "thread id=0x" + std::to_string((unsigned)t.id) + " " + t.archive + ":" + t.file + " started=" + (t.started ? "1" : "0") + "\n";
            for (const auto& t : vm.tctx) {
                char b[256]; std::snprintf(b, sizeof b, "tctx id=0x%x name=%s pc=%u passes=%d waits=%d yields=%d callbacks=%d inbox=%d done=%d waiting=%d clean=%d yielded=%d", (unsigned)t.id, t.name.c_str(), (unsigned)t.pc, t.passes, t.waits, t.yields, t.callbacks, (int)t.inbox.size(), t.done ? 1 : 0, t.waiting ? 1 : 0, t.clean ? 1 : 0, t.yielded_flag ? 1 : 0);
                obs += b; obs += "\n";
            }
            {
                char b[220]; std::snprintf(b, sizeof b, "scheduler passes=%d idle=%d waits=%d resumes=%d yields=%d switches=%d preemptions=%d tick=%d msg_enq=%d msg_deq=%d events=%d", vm.sim_passes, vm.sim_idle_passes, vm.sim_waits, vm.sim_resumes, vm.sim_yields, vm.sim_switches, vm.preemptions, vm.tick, vm.msg_enq, vm.msg_deq, (int)vm.thread_events.size());
                obs += b; obs += "\n";
                for (const auto& e : vm.thread_events) obs += "event " + e + "\n";
            }
            for (const auto& m : vm.mediation_loaded) obs += "mediation " + m + "\n";
            for (const auto& c : vm.module_calls) obs += "script_call " + c + "\n";
            for (const auto& s : vm.symbols) obs += s + "\n";
            for (const auto& s : vm.sentence_tables) obs += "sentence_table " + s + "\n";
            for (const auto& s : vm.namespace_tables) obs += "namespace " + s + "\n";
            for (const auto& s : vm.title_texts) obs += "title " + s + "\n";
            {
                char g[220]; std::snprintf(g, sizeof g, "graph load_bitmap=%d create_bitmap=%d blit=%d region=%d clone=%d release=%d", vm.g_load_bitmap, vm.g_create_bitmap, vm.g_blit, vm.g_region, vm.g_clone, vm.g_release);
                obs += g; obs += "\n";
                for (const auto& s : vm.bitmap_loads) obs += "bitmap_" + s + "\n";
                for (const auto& s : vm.bitmap_specs) obs += "bitmap_" + s + "\n";
                for (const auto& s : vm.blit_log) obs += "graph_" + s + "\n";
                for (const auto& kv : vm.windows) {
                    const auto& w = kv.second;
                    char b[200]; std::snprintf(b, sizeof b, "window handle=0x%x w=%d h=%d x=%d y=%d blend=%d transp=%d prio=%d back=0x%x valid=%d,%d,%d,%d", (unsigned)kv.first, w.w, w.h, w.x, w.y, w.blend, w.transp, w.priority, (unsigned)w.back_bmp, w.vx, w.vy, w.vw, w.vh);
                    obs += "graph_object "; obs += b; obs += "\n";
                }
                for (const auto& kv : vm.sprites) {
                    const auto& s = kv.second;
                    auto bt = vm.bitmaps.find(s.bmp);
                    char b[220]; std::snprintf(b, sizeof b, "sprite handle=0x%x x=%d y=%d bmp=0x%x bw=%d bh=%d blend=%d transp=%d prio=%d enabled=%d suppressed=%d configured=%d", (unsigned)kv.first, s.x, s.y, (unsigned)s.bmp, bt == vm.bitmaps.end() ? 0 : bt->second.w, bt == vm.bitmaps.end() ? 0 : bt->second.h, s.blend, s.transp, s.priority, s.enabled ? 1 : 0, s.suppressed ? 1 : 0, s.configured ? 1 : 0);
                    obs += "graph_object "; obs += b; obs += "\n";
                }
                for (const auto& kv : vm.input_procs) {
                    const auto& p = kv.second;
                    char b[160]; std::snprintf(b, sizeof b, "processor handle=0x%x extended=%d configured=%d pointer=%d groups=%d items=%d init_group=%d", (unsigned)kv.first, p.extended ? 1 : 0, p.configured ? 1 : 0, p.pointer_enabled ? 1 : 0, (int)p.groups.size(), (int)p.items.size(), p.initial_group);
                    obs += "graph_input "; obs += b; obs += "\n";
                    for (const auto& it : p.items) {
                        char q[220]; std::snprintf(q, sizeof q, "processor_item handle=0x%x group=%d index=%d depth=%d x=%d y=%d w=%d h=%d normal=0x%x hover=0x%x selected=0x%x mask=%d flags=0x%x sel=%d", (unsigned)kv.first, it.group, it.index, it.depth, it.x, it.y, it.w, it.h, (unsigned)it.normal, (unsigned)it.hover, (unsigned)it.selected, it.mask, (unsigned)it.flags, it.selected_now ? 1 : 0);
                        obs += "graph_input "; obs += q; obs += "\n";
                    }
                }
                { char g2[160]; std::snprintf(g2, sizeof g2, "graph_model ops=%d bitmaps=%d blits=%d sprites=%d windows=%d events_emitted=%u events_popped=%d icon_polls=%d", (int)vm.graph_ops.size(), (int)vm.bitmaps.size(), vm.g_blit, (int)vm.sprites.size(), (int)vm.windows.size(), (unsigned)vm.graph_events_emitted, vm.graph_events_popped, vm.icon_polls); obs += g2; obs += "\n"; }
                for (const auto& o : vm.graph_ops) {
                    char b[220];
                    switch (o.kind) {
                        case 1: std::snprintf(b, sizeof b, "load slot=0x%x w=%d h=%d res=%s", o.a, o.b, o.c, o.res.c_str()); break;
                        case 2: std::snprintf(b, sizeof b, "create slot=0x%x w=%d h=%d fmt=%d", o.a, o.b, o.c, o.d); break;
                        case 3: std::snprintf(b, sizeof b, "region dst=0x%x src=0x%x x=%d y=%d w=%d h=%d", o.a, o.b, o.c, o.d, o.e, o.f); break;
                        case 4: std::snprintf(b, sizeof b, "clone dst=0x%x src=0x%x", o.a, o.b); break;
                        case 5: std::snprintf(b, sizeof b, "blit dst=0x%x x=%d y=%d src=0x%x mode=0x%x level=%d", o.a, o.b, o.c, o.d, o.e, o.f); break;
                        case 6: std::snprintf(b, sizeof b, "fill slot=0x%x color=0x%x", o.a, o.b); break;
                        case 7: std::snprintf(b, sizeof b, "release slot=0x%x", o.a); break;
                        default: b[0] = 0; break;
                    }
                    obs += "graph_op "; obs += b; obs += "\n";
                }
                for (const auto& kv : vm.bitmaps) { char b[180]; std::snprintf(b, sizeof b, "slot=0x%x w=%d h=%d fmt=%d loaded=%d res=%s", (unsigned)kv.first, kv.second.w, kv.second.h, kv.second.fmt, kv.second.loaded ? 1 : 0, kv.second.res.c_str()); obs += "graph_bitmap "; obs += b; obs += "\n"; }
                for (const auto& s : vm.icon_trace) obs += "graph_icon_trace " + s + "\n";
            }
            for (const auto& s : vm.scrip_messages) obs += "msg " + s + "\n";
            r.observations = obs;
        }
        r.natives = vm.natives; r.selector_known = vm.selector_known;
        std::vector<std::pair<uint32_t, int>> hits(vm.selector_hits.begin(), vm.selector_hits.end());
        std::sort(hits.begin(), hits.end(), [](const std::pair<uint32_t, int>& a, const std::pair<uint32_t, int>& b) {
            if (a.second != b.second) return a.second > b.second;
            return a.first < b.first;
        });
        for (const auto& h : hits) {
            char buf[64]; int ac = 0, oc = 0;
            const bool kn = bp_abi_lookup((int)(h.first >> 8), (int)(h.first & 0xFF), ac, oc);
            const bool handled = kn || (h.first >> 8) == 0xFF ||
                                 h.first == 0x8100 || h.first == 0x8121 || h.first == 0x81D8 || h.first == 0x81DA || h.first == 0x8127;
            std::snprintf(buf, sizeof buf, "%02x:%02x x%d%s ", (unsigned)(h.first >> 8), (unsigned)(h.first & 0xFF), h.second, handled ? "" : "?");
            r.selector_hits += buf;
        }
        stats_.bp_executed += vm.executed;
        stats_.bp_selector_calls += vm.natives;
        stats_.bp_selectors_abi = kBpAbiUsedCount;
    }
    r.ok = true;
    return r;
}

int BgiEngine::bp_self_test(std::string* report, int* checks_out) {
    int checks = 0, failed = 0; std::string rep;
    auto check = [&](const char* name, bool ok) { ++checks; if (!ok) ++failed; rep += ok ? "PASS " : "FAIL "; rep += name; rep += "\n"; };
    auto run = [](BpAsm& a, BpVm& vm) { vm.code = a.c.data(); vm.len = a.c.size(); vm.run(1000); };
    // 1. push/add/sub
    { BpAsm a; a.push_dword(5).push_dword(7).op(0x20).push_dword(2).op(0x21).op(0x17);
      BpVm vm; run(a, vm); check("bp: push/add/sub 5+7-2=10", vm.halted && vm.st.size() == 1 && vm.st[0] == 10); }
    // 2. mul_imm / div_imm
    { BpAsm a; a.push_dword(12).mul_imm(3); a.op(0x17);
      BpVm vm; run(a, vm); check("bp: mul_imm 12*3=36", vm.halted && vm.st.size() == 1 && vm.st[0] == 36); }
    { BpAsm a; a.push_dword(60); a.op(0x2F).b(5); a.op(0x17);
      BpVm vm; run(a, vm); check("bp: div_imm 60/5=12", vm.halted && vm.st.size() == 1 && vm.st[0] == 12); }
    // 3. typed immediate store + typed pointer load
    { BpAsm a; a.push_dword(0x1234); a.op(0x0D); a.sleb((42 << 2) | 2); a.op(0x18).d(0x1234); a.op(0x17);
      BpVm vm; run(a, vm); check("bp: store_typed_imm/load_typed_ptr (42)", vm.halted && vm.st.size() == 1 && vm.st[0] == 42); }
    // 4. frame: add_base_imm + typed store/load relative to the frame pointer
    { BpAsm a; a.add_base_imm(8); a.push_dword(777); a.op(0x0F).w(0x8004); a.op(0x19).w(0x8004); a.op(0x17);
      BpVm vm; run(a, vm); check("bp: frame store_base_typed/load_base_typed = 777", vm.halted && vm.st.size() == 1 && vm.st[0] == 777); }
    // 5. push_offset + call + ret
    { BpAsm a; const size_t p0 = a.here(); a.op(0x06).w(0); a.op(0x16); a.op(0x17);
      const size_t fn = a.here(); a.push_dword(123); a.op(0x17);
      const int rel = (int)fn - (int)p0; a.c[p0 + 1] = (uint8_t)(rel & 0xff); a.c[p0 + 2] = (uint8_t)((rel >> 8) & 0xff);
      BpVm vm; run(a, vm); check("bp: push_offset/call/ret returns 123", vm.halted && vm.st.size() == 1 && vm.st[0] == 123 && vm.callstack.empty()); }
    // 6. jc taken (flag 0x2 = jump if nonzero) skips one push
    { BpAsm a; a.push_dword(1); const size_t at = a.here(); a.jc_rel(0x2, at);  // placeholder, patched below
      const size_t target = a.c.size(); a.push_dword(5); a.op(0x17);
      // skipped block must be inserted before target: rebuild
      BpAsm b; b.push_dword(1); const size_t jat = b.here(); b.op(0x15).b(0x0A).w(0);
      b.push_dword(666); const size_t bt = b.here(); b.push_dword(5); b.op(0x17);
      const int rel = (int)bt - (int)jat; b.c[jat + 2] = (uint8_t)(rel & 0xff); b.c[jat + 3] = (uint8_t)((rel >> 8) & 0xff);
      BpVm vm; run(b, vm); check("bp: jc(kind=2, cond>0) taken skips 666, stack=[5]", vm.halted && vm.st.size() == 1 && vm.st[0] == 5);
      (void)at; (void)target; }
    // 6b. jc not taken falls through
    { BpAsm b; b.push_dword(0); const size_t jat = b.here(); b.op(0x15).b(0x0A).w(0);
      b.push_dword(8); b.op(0x17); const size_t bt = b.here(); b.push_dword(999); b.op(0x17);
      const int rel = (int)bt - (int)jat; b.c[jat + 2] = (uint8_t)(rel & 0xff); b.c[jat + 3] = (uint8_t)((rel >> 8) & 0xff);
      BpVm vm; run(b, vm); check("bp: jc(kind=2, cond=0) not taken executes 8", vm.halted && vm.st.size() == 1 && vm.st[0] == 8); }
    // 7. pushx multi-immediate (mode 1 -> two SLEB values)
    { BpAsm a; a.op(0x03).b(0x01).b(5).b(7).op(0x17); BpVm vm; run(a, vm);
      check("bp: pushx(mode=1) pushes 5,7", vm.halted && vm.st.size() == 2 && vm.st[0] == 5 && vm.st[1] == 7); }
    // 8. jmp via push_offset + jmp
    { BpAsm a; const size_t p0 = a.here(); a.op(0x06).w(0); a.op(0x14); a.push_dword(999);
      const size_t t = a.here(); a.push_dword(8); a.op(0x17);
      const int rel = (int)t - (int)p0; a.c[p0 + 1] = (uint8_t)(rel & 0xff); a.c[p0 + 2] = (uint8_t)((rel >> 8) & 0xff);
      BpVm vm; run(a, vm); check("bp: jmp skips 999, stack=[8]", vm.halted && vm.st.size() == 1 && vm.st[0] == 8); }
    // 9. native sub-op group is counted and returns a stub 0
    { BpAsm a; a.op(0x7F).b(0x00).op(0x17); BpVm vm; run(a, vm);
      check("bp: subop group 7F/00 counted as native, stub 0", vm.halted && vm.natives == 1 && vm.st.size() == 1 && vm.st[0] == 0); }
    // 10. bool + ternary (stack: cond, trueval, falseval)
    { BpAsm a; a.push_dword(3).push_dword(3).op(0x30).push_dword(11).push_dword(22).op(0x40).op(0x17);
      BpVm vm; run(a, vm); check("bp: eq(3,3)=1 -> ternary picks 11", vm.halted && vm.st.size() == 1 && vm.st[0] == 11); }
    { BpAsm a; a.push_dword(0).push_dword(11).push_dword(22).op(0x40).op(0x17);
      BpVm vm; run(a, vm); check("bp: ternary cond=0 picks 22", vm.halted && vm.st.size() == 1 && vm.st[0] == 22); }
    // 11. opcode outside the core subset stops cleanly
    { BpAsm a; a.push_dword(1).op(0x42).push_dword(2).op(0x17); BpVm vm; run(a, vm);
      check("bp: unsupported op 0x42 (muldiv) stops VM cleanly", vm.stopped_unsupported && vm.unsupported == 1 && vm.executed == 2); }
    // 12. sleep: stack comparisons / bitwise
    { BpAsm a; a.push_dword(6).push_dword(3).op(0x29); a.push_dword(0x0f).push_dword(0x33).op(0x25).op(0x26).op(0x17);
      BpVm vm; run(a, vm); check("bp: shl/and/or (6<<3) | (15&0x33) = 51", vm.halted && vm.st.size() == 1 && vm.st[0] == 51); }
    // 13. jcmp(mode 0x85 = predicate 5 gt + bit 0x80 jump-when-true) jumps when left > right
    { BpAsm a; a.push_dword(9).push_dword(4); const size_t at = a.here(); a.op(0x3B).b(0x85).w(0);
      a.push_dword(100); const size_t t = a.here(); a.push_dword(7); a.op(0x17);
      const int rel = (int)t - (int)at; a.c[at + 2] = (uint8_t)(rel & 0xff); a.c[at + 3] = (uint8_t)((rel >> 8) & 0xff);
      BpVm vm; run(a, vm); check("bp: jcmp(0x85) 9>4 jumps over 100, stack=[7]", vm.halted && vm.st.size() == 1 && vm.st[0] == 7); }
    // 13b. jcmp without bit 0x80 jumps when the predicate is FALSE (inverted)
    { BpAsm a; a.push_dword(9).push_dword(4); const size_t at = a.here(); a.op(0x3B).b(0x02).w(0);
      a.push_dword(100); const size_t t = a.here(); a.push_dword(7); a.op(0x17);
      const int rel = (int)t - (int)at; a.c[at + 2] = (uint8_t)(rel & 0xff); a.c[at + 3] = (uint8_t)((rel >> 8) & 0xff);
      BpVm vm; run(a, vm); check("bp: jcmp(0x02) inverted (9<4 false) jumps over 100, stack=[7]", vm.halted && vm.st.size() == 1 && vm.st[0] == 7); }
    // 14. memclr pops size+ptr and clears frame cells in range
    { BpAsm a; a.push_dword(0x2000); a.op(0x0D); a.sleb((55 << 2) | 2);  // mem[0x2000] = 55
      a.push_dword(0x2000).push_dword(4).op(0x61);                     // memclr(ptr, size)
      a.op(0x18).d(0x2000); a.op(0x17);                                // load mem[0x2000] -> 0
      BpVm vm; run(a, vm); check("bp: memclr zeroes mem[0x2000]", vm.halted && vm.st.size() == 1 && vm.st[0] == 0); }
    // 15. cmp_imm_jc(mode 0x80 = eq + jump-when-true, rel, imm 5) taken on equal
    { BpAsm a; a.push_dword(5); const size_t at = a.here(); a.op(0x37).b(0x80).w(0).b(5);
      a.push_dword(200); const size_t t = a.here(); a.push_dword(6); a.op(0x17);
      const int rel = (int)t - (int)at; a.c[at + 2] = (uint8_t)(rel & 0xff); a.c[at + 3] = (uint8_t)((rel >> 8) & 0xff);
      BpVm vm; run(a, vm); check("bp: cmp_imm_jc(==5) from 5 skips 200, stack=[6]", vm.halted && vm.st.size() == 1 && vm.st[0] == 6); }
    // 16. jump_relative (0x13): target = opcode address + i16
    { BpAsm a; const size_t at = a.here(); a.op(0x13).w(0); a.push_dword(99); const size_t t = a.here(); a.push_dword(8); a.op(0x17);
      const int rel = (int)t - (int)at; a.c[at + 1] = (uint8_t)(rel & 0xff); a.c[at + 2] = (uint8_t)((rel >> 8) & 0xff);
      BpVm vm; run(a, vm); check("bp: jump_relative skips 99, stack=[8]", vm.halted && vm.st.size() == 1 && vm.st[0] == 8); }
    // 17. shift_base_typed (0x1C) arithmetic right shift of a frame dword
    { BpAsm a; a.add_base_imm(8); a.push_dword(0x100); a.op(0x0F).w(0x8004); a.op(0x1C).w(0x8004).b(0xFC); a.op(0x17);
      BpVm vm; run(a, vm); check("bp: shift_base_typed 0x100 >> 4 = 0x10", vm.halted && vm.st.size() == 1 && vm.st[0] == 0x10); }
    // 18. mad_imm (0x2E): left + imm * right
    { BpAsm a; a.push_dword(100).push_dword(7).op(0x2E).sleb(4).op(0x17);
      BpVm vm; run(a, vm); check("bp: mad_imm 100 + 4*7 = 128", vm.halted && vm.st.size() == 1 && vm.st[0] == 128); }
    // 19. div_imm by zero returns the -1 sentinel
    { BpAsm a; a.push_dword(60).op(0x2F).sleb(0).op(0x17);
      BpVm vm; run(a, vm); check("bp: div_imm by zero -> -1 sentinel", vm.halted && vm.st.size() == 1 && vm.st[0] == -1); }
    // 20. load_frame_batch (0xE3) and store/load through frame pointers (0xE4/0xE6)
    { BpAsm a; a.add_base_imm(16); a.push_dword(11).op(0x0F).w(0x8004); a.push_dword(22).op(0x0F).w(0x8008);
      a.op(0xE3).b(1).w(0x8008).w(0x8004).op(0x17);
      BpVm vm; run(a, vm); check("bp: load_frame_batch pushes [22,11]", vm.halted && vm.st.size() == 2 && vm.st[0] == 22 && vm.st[1] == 11); }
    { BpAsm a; a.add_base_imm(8); a.push_dword(0x3000).op(0x0F).w(0x8004);
      a.push_dword(0x3004).op(0x0D).sleb((0x5678 << 2) | 2);
      a.op(0xE4).w(0x8004).b(0x12).op(0x17);   // field + (sel 2, factor 4) -> read dword at 0x3004
      BpVm vm; run(a, vm); check("bp: load_frame_indirect (0xE4) reads 0x5678", vm.halted && vm.st.size() == 1 && vm.st[0] == 0x5678); }
    { BpAsm a; a.add_base_imm(8); a.push_dword(5).op(0x0F).w(0x8004);
      a.push_dword(0x4000).op(0xE6).w(0x8004).b(0x0E); a.op(0x18).d(0x4000).op(0x17);  // field + 3
      BpVm vm; run(a, vm); check("bp: store_frame_add (0xE6) writes 8", vm.halted && vm.st.size() == 1 && vm.st[0] == 8); }
    // 21. sys2 81:00 contract (1 pop / 1 output) is recognised for the 1.678 generation
    { BpAsm a; a.push_dword(1).op(0x81).b(0x00).op(0x17);
      BpVm vm; run(a, vm); check("bp: 81:00 (native string encoding) returns 1", vm.halted && vm.st.size() == 1 && vm.st[0] == 1 && vm.selector_known == vm.natives); }
    // ---- round 9: cooperative scheduler / waits / threads / messages ----
    // 22. 80:5F Yield ends the current pass and resumes at the next instruction.
    { BpAsm a; a.push_dword(5).op(0x80).b(0x5F).push_dword(7).op(0x17);
      BpVm vm; run(a, vm);
      check("bp: 80:5f Yield ends pass and resumes; stack=[5,7]", vm.halted && vm.clean_ret && vm.st.size() == 2 && vm.st[0] == 5 && vm.st[1] == 7 && vm.yields_seen == 1 && vm.sim_yields == 1 && vm.sim_passes >= 2); }
    // 23. 80:5C WaitTimingOrInput(duration, input_enabled, scope) suspends until the deadline.
    { BpAsm a; a.push_dword(50).push_dword(0).push_dword(0).op(0x80).b(0x5C).push_dword(9).op(0x17);
      BpVm vm; run(a, vm);
      check("bp: 80:5c wait(50ms) resumes on deadline; stack=[9]", vm.halted && vm.clean_ret && vm.st.size() == 1 && vm.st[0] == 9 && vm.sim_resumes == 1 && vm.sim_waits == 1 && vm.tick >= 50); }
    // 24. 80:58 SetThreadTimer + 80:5A WaitTiming: first call waits and returns 1, second returns 0.
    { BpAsm a; a.push_dword(30).op(0x80).b(0x58).op(0x80).b(0x5A).op(0x80).b(0x5A).op(0x17);
      BpVm vm; run(a, vm);
      check("bp: 80:58/80:5a timer wait returns [1,0]", vm.halted && vm.clean_ret && vm.st.size() == 2 && vm.st[0] == 1 && vm.st[1] == 0 && vm.sim_resumes == 1 && vm.tick >= 30); }
    // 25. 80:46/80:47 thread identity queries on the main thread (id 1).
    { BpAsm a; a.op(0x80).b(0x46).push_dword(1).op(0x80).b(0x47).op(0x17);
      BpVm vm; run(a, vm);
      check("bp: 80:46 main id=1, 80:47 ThreadExists(1)=1", vm.halted && vm.st.size() == 2 && vm.st[0] == 1 && vm.st[1] == 1); }
    // 26. 80:48 EnqueueMessage + 80:49 DequeueMessage round trip through the caller's FIFO.
    { BpAsm a; a.push_dword(1).push_dword(0x12345678).op(0x80).b(0x48);   // (thread, message)
      a.push_dword(0x6000).op(0x80).b(0x49);                         // dequeue -> [0x6000]
      a.op(0x18).d(0x80006000).op(0x17);
      BpVm vm; run(a, vm);
      check("bp: 80:48/80:49 message FIFO delivers 0x12345678", vm.halted && vm.st.size() == 2 && vm.st[0] == 1 && vm.st[1] == 0x12345678 && vm.msg_enq == 1 && vm.msg_deq == 1); }
    // 27. Two cooperative threads: main and a LoadProgramThread-style context alternate on Yield.
    { BpAsm a; a.push_dword(1).op(0x80).b(0x5F).push_dword(2).op(0x17);
      const size_t sub = a.here();
      a.push_dword(3).op(0x80).b(0x5F).push_dword(4).op(0x17);
      BpVm vm; vm.code = a.c.data(); vm.len = a.c.size(); vm.init_tctx();
      BpVm::ThreadCtx t; t.id = 0x2001; t.name = "synthetic"; t.pc = sub; t.base = BpVm::kFrameInit;
      vm.tctx.push_back(t);
      vm.run(1000);
      check("bp: two cooperative threads both finish (main [1,2], sub [3,4])",
            vm.halted && vm.tctx.size() == 2 && vm.tctx[0].done && vm.tctx[1].done && vm.st.size() == 2 && vm.st[0] == 1 && vm.st[1] == 2 &&
            vm.tctx[1].st.size() == 2 && vm.tctx[1].st[0] == 3 && vm.tctx[1].st[1] == 4 && vm.sim_passes >= 2); }
    if (report) *report = rep;
    if (checks_out) *checks_out = checks;
    return failed;
}

REGISTER_ENGINE(BgiEngine, "bgi", "BGI/Ethornell (BURiKO)")

}  // namespace vgemu
