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
#include "vgemu/fsutil.h"

#ifdef _WIN32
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

std::string decode_bgi_text_impl(const uint8_t* p, size_t n, const std::string& layer) {
    if (!p || !n) return {};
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

#ifdef _WIN32
SoftGlyphRaster make_bgi_gdi_glyph_raster() {
    struct GlyphState { HDC dc = nullptr; HFONT font = nullptr; HBITMAP bmp = nullptr; void* bits = nullptr; int size = -1, w = 0, h = 0; };
    auto st = std::make_shared<GlyphState>();
    return [st](uint32_t cp, int size, SoftGlyph& out) -> bool {
        if (!cp || cp > 0xFFFF || size < 6 || size > 128) return false;
        if (!st->dc) st->dc = CreateCompatibleDC(nullptr);
        if (st->size != size || !st->bmp) {
            if (st->bmp) { DeleteObject(st->bmp); st->bmp = nullptr; }
            if (st->font) { DeleteObject(st->font); st->font = nullptr; }
            st->font = CreateFontW(-size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                   OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH,
                                   L"Microsoft YaHei");
            if (!st->font) st->font = CreateFontW(-size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                                  OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                                  DEFAULT_PITCH, L"Yu Gothic UI");
            st->w = size + 6; st->h = size + size / 2 + 6;
            BITMAPINFO bi{}; bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER); bi.bmiHeader.biWidth = st->w;
            bi.bmiHeader.biHeight = -st->h; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            st->bmp = CreateDIBSection(st->dc, &bi, DIB_RGB_COLORS, &st->bits, nullptr, 0); st->size = size;
        }
        if (!st->bmp || !st->font) return false;
        HGDIOBJ oldbmp = SelectObject(st->dc, st->bmp), oldfont = SelectObject(st->dc, st->font);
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
#ifdef _WIN32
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
struct BpVm {
    const uint8_t* code = nullptr;
    size_t len = 0, pc = 0;
    std::vector<int32_t> st;
    std::unordered_map<uint32_t, int32_t> mem;
    std::vector<size_t> callstack;
    int32_t base = 0x10000;
    int executed = 0, natives = 0, unsupported = 0;
    bool halted = false, stopped_unsupported = false, stopped_budget = false;
    std::string trace;
    int trace_limit = 0;

    void push(int32_t v) { st.push_back(v); }
    int32_t pop() { if (st.empty()) return 0; int32_t v = st.back(); st.pop_back(); return v; }
    int32_t rd(uint32_t a) const { auto it = mem.find(a); return it == mem.end() ? 0 : it->second; }
    void wr(uint32_t a, int32_t v) { mem[a] = v; }
    void tr(const std::string& s) { if ((int)trace.size() < trace_limit) { trace += s; trace += '\n'; } }

    static bool jc_take(int flag, int32_t cond) {
        return ((flag & 1) && cond == 0) || ((flag & 2) && cond != 0) || ((flag & 4) && cond < 0);
    }

    // Returns false when halted.
    bool step() {
        if (halted) return false;
        if (pc >= len) { halted = true; return false; }
        const size_t at = pc;
        int kind = 0, sub = 0; int64_t imm = 0;
        const int size = bp_decode(code, len, pc, kind, sub, imm);
        if (size <= 0) { unsupported++; stopped_unsupported = true; halted = true; return false; }
        const int op = code[pc];
        const size_t next = pc + (size_t)size;
        ++executed;
        if (trace_limit > 0) { char b[64]; std::snprintf(b, sizeof b, "%04x op=%02x ", (unsigned)at, (unsigned)op); trace += b; }
        if (kind == 1) {
            ++natives;
            push(0);  // stub return value for unknown native selector groups
            pc = next;
            return true;
        }
        if (kind == 2) {
            // Only a small set of variable-length ops is implemented.
            switch (op) {
                case 0x2C: push((int32_t)((uint32_t)pop() + (uint32_t)imm)); pc = next; return true;          // add_imm
                case 0x2D: push((int32_t)((uint32_t)pop() * (uint32_t)imm)); pc = next; return true;          // mul_imm
                case 0x2F: { int32_t a = pop(); push(imm ? a / (int32_t)imm : 0); pc = next; return true; }     // div_imm
                case 0x12: base += (int32_t)imm; pc = next; return true;                                      // add_base_imm
                case 0x03: {  // pushx
                    const int mode = (int8_t)code[at + 1];
                    if (mode >= 0) {
                        size_t q = at + 2;
                        for (int i = 0; i <= mode; ++i) { int64_t v = 0; size_t k = bp_sleb(code, len, q, &v); q += k; push((int32_t)v); }
                    } else if (!(mode & 0x7C)) {
                        const int width = mode & 3;
                        push(width == 0 ? (int32_t)(int8_t)code[at + 2] : width == 1 ? bp_s16(code + at + 2) : bp_s32(code + at + 2));
                    } else { push(0); }
                    pc = next; return true;
                }
                case 0x15: {  // jc(flag[, rel16])
                    const int flag = code[at + 1];
                    const int32_t cond = pop();
                    if (jc_take(flag, cond)) { if (flag & 0x08) pc = next + (size_t)(int32_t)imm; else { int32_t t = pop(); pc = (size_t)t; } }
                    else pc = next;
                    return true;
                }
                case 0x0D: case 0x0E: case 0x1A: case 0x1B: break;  // handled by the base switch below
                default:
                    unsupported++; stopped_unsupported = true; halted = true; return false;
            }
        }
        // ---- base opcodes ----
        switch (op) {
            case 0x00: push((int32_t)(int8_t)code[at + 1]); pc = next; return true;
            case 0x01: case 0x04: case 0x05: case 0x06: case 0x13: {
                const int32_t h = bp_s16(code + at + 1);
                if (op == 0x01) push(h);
                else if (op == 0x04) push(base - h);
                else if (op == 0x05) push((int32_t)(at + (size_t)h));  // pstring: address inside code region
                else if (op == 0x06) push((int32_t)(at + (size_t)h));  // poffset: target addr relative to insn start
                else base -= h;                                         // add_base_word
                pc = next; return true;
            }
            case 0x02: push(bp_s32(code + at + 1)); pc = next; return true;
            case 0x08: push(rd((uint32_t)(base - (int8_t)code[at + 1]))); pc = next; return true;
            case 0x09: wr((uint32_t)(base - (int8_t)code[at + 1]), pop()); pc = next; return true;
            case 0x0A: wr(0x40000000u + (uint8_t)code[at + 1], pop()); pc = next; return true;
            case 0x0B: push(rd((uint32_t)(int32_t)(int8_t)code[at + 1])); pc = next; return true;
            case 0x0D: { const int32_t a = pop(); wr((uint32_t)a, (int32_t)(imm >> 2)); pc = next; return true; }
            case 0x0E: wr((uint32_t)(base - (int32_t)le16(code + at + 1)), (int32_t)(imm >> 2)); pc = next; return true;
            case 0x0F: wr(le16(code + at + 1), base); pc = next; return true;
            case 0x10: push(base); pc = next; return true;
            case 0x11: base = pop(); pc = next; return true;
            case 0x14: { const int32_t t = pop(); pc = (size_t)t; return true; }
            case 0x16: { const int32_t t = pop(); callstack.push_back(next); pc = (size_t)t; return true; }
            case 0x17: if (callstack.empty()) { halted = true; return false; } pc = callstack.back(); callstack.pop_back(); return true;
            case 0x18: push(rd((uint32_t)bp_s32(code + at + 1))); pc = next; return true;
            case 0x19: push(rd(le16(code + at + 1))); pc = next; return true;
            case 0x1A: push(rd(le16(code + at + 1)) + (int32_t)(imm >> 2)); pc = next; return true;
            case 0x1B: if (callstack.empty()) { halted = true; return false; } push(rd((uint32_t)(base - (int32_t)(imm >> 2)))); pc = callstack.back(); callstack.pop_back(); return true;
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
            case 0x48: case 0x49: { const double ang = (double)pop() / 65536.0; push((int32_t)((op == 0x48 ? std::sin(ang) : std::cos(ang)) * 65536.0)); pc = next; return true; }
            case 0x40: { const int32_t f = pop(); const int32_t t = pop(); const int32_t cond = pop(); push(cond ? t : f); pc = next; return true; }
            default:
                unsupported++; stopped_unsupported = true; halted = true; return false;
        }
    }

    bool run(int budget) {
        while (!halted && executed < budget) { if (!step()) break; }
        if (!halted && executed >= budget) stopped_budget = true;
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
        std::string cur_orig_text, cur_orig_speaker, bgm_name;
        std::map<int, std::string> layers;
        bool has_current_msg = false;
    };
    bool has_save = false;
    SaveState save;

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

    void compute_pages() {
        wrapped = soft_wrap_text(q->message_, kTextSize, kTextWidth);
        if (wrapped.empty()) wrapped.push_back("");
        pages = std::max(1, (int)((wrapped.size() + kMaxLines - 1) / kMaxLines));
        if (page >= pages) page = pages - 1;
        if (page < 0) page = 0;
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
        if (ends_with_ci(name, ".mpg") || ends_with_ci(name, ".bm")) {
            ++q->stats_.movies_skipped;
            if (logged_missing.insert("movie:" + lower_ascii(name)).second) log("movie not played (skipped): " + name);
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
        {
            auto bg = get_image("sgtitle990000");
            if (bg) q->surface_.blit_bgra_scaled(*bg, 0, 0, W, H);
            else q->surface_.clear(14, 12, 24, 255);
        }
        // Real localized title logo over the artwork.
        auto logo = get_image("sgtitle990100_" + lang_file(lang));
        if (!logo) logo = get_image("sgtitle990100_jp");
        if (logo) q->surface_.blit_bgra_scaled(*logo, 0, 0, W, H);

        std::string hover = hover_zone_id();
        std::string hl = !hover.empty() ? hover : menu_id_at(selected);
        SoftGlyphRaster& glyph = q->glyph_;

        // Menu buttons from the real SGTitle sheets (3 cells: normal / dim / active).
        int n = 0; const MenuDef* m = menu_defs(n);
        for (int i = 0; i < n; ++i) {
            const int x = kMenuX, y = kMenuY0 + i * kMenuStep;
            auto img = get_image(m[i].img);
            const bool act = hl == m[i].id;
            if (img && img->width >= 3) {
                const int cw = img->width / 3, ch = img->height;
                const int cell = act ? 2 : 0;
                if (cw <= kMenuW && ch <= kMenuH) {
                    q->surface_.blit_bgra_rect(*img, cell * cw, 0, cw, ch, x, y, 255);
                } else {
                    q->surface_.blit_bgra_rect(*img, cell * cw, 0, cw, ch, x, y, 255);
                }
            } else if (glyph) {
                q->surface_.fill_rect(x, y, kMenuW, kMenuH, act ? 230 : 70, act ? 60 : 60, act ? 120 : 74, 235);
                SoftTextStyle st; st.size = 34; st.r = st.g = st.b = 250; st.shadow = true;
                soft_draw_text(q->surface_, glyph, m[i].fallback, x + 24, y + 26, kMenuW - 40, st, 1);
            }
        }
        // Language buttons.
        int ln = 0; const LangDef* ld = lang_defs(ln);
        auto lz = lang_zones();
        for (int i = 0; i < ln && i < (int)lz.size(); ++i) {
            auto img = get_image(ld[i].img);
            const bool cur = lang == std::string(ld[i].id + 5);
            const bool act = (hl == ld[i].id) || cur;
            if (img && img->width >= 3) {
                const int cw = img->width / 3, ch = img->height;
                q->surface_.blit_bgra_rect(*img, (act ? 2 : 0) * cw, 0, cw, ch, lz[(size_t)i].x, lz[(size_t)i].y, 255);
            } else if (glyph) {
                q->surface_.fill_rect(lz[(size_t)i].x, lz[(size_t)i].y, lz[(size_t)i].w, lz[(size_t)i].h, cur ? 230 : 60, cur ? 60 : 60, cur ? 120 : 80, 235);
                SoftTextStyle st; st.size = 24; st.r = st.g = st.b = 250;
                soft_draw_text(q->surface_, glyph, ld[i].fallback, lz[(size_t)i].x + 10, lz[(size_t)i].y + 8, lz[(size_t)i].w - 16, st, 1);
            }
        }
        if (glyph) {
            // Footer / adapter transparency line (not part of the original UI).
            SoftTextStyle st; st.size = 18; st.r = 235; st.g = 235; st.b = 240; st.shadow = true;
            const std::string foot = "BGI/Ethornell 适配器标题菜单（真实按钮素材 SGTitle*/语言 Logo；title._bp 未全量执行）  语言=" + lang +
                                     "（" + lang_file(lang) + "._bsi）  START → BCS 场景 VM: riptrip_01";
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
        q->status_ = "标题菜单（START/LOAD/语言切换/EXIT）";
        dirty = false;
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

    enum class StepResult { Continue, Yield, Finished, Error, Unsupported };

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
                ++S.movies_skipped;
                for (const auto& v : args) if (v.kind == BcsVal::Str) {
                    if (logged_missing.insert("movie:" + lower_ascii(v.s)).second) log("movie not played (skipped): " + v.s);
                    break;
                }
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
        done = true; story_done = true; has_current_msg = false; q->waiting_click_ = false;
        log("BCS finish: " + script_name + " messages=" + std::to_string(msg_index) + " instructions=" +
            std::to_string(q->stats_.bcs_instructions) + " unsupported=" + std::to_string(q->stats_.bcs_unsupported));
        q->message_.clear(); q->speaker_.clear();
        mode = Mode::Title; selected = 0; confirm_exit = false; dirty = true;
        q->status_ = script_name + " 播放完毕（END），返回标题菜单";
    }

    void run_until_yield() {
        BgiStats& S = q->stats_;
        int budget = 200000;
        while (!done && budget-- > 0) {
            const size_t before = pc;
            const StepResult r = bcs_step();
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
        code.assign(dec.begin() + (std::ptrdiff_t)body, dec.end());
        pc = 0; stack.clear(); mem.clear(); argmem.clear(); globals.clear(); base = 0; call_stack.clear();
        pending_nargs = -1; msg_index = 0; done = false; story_done = false; has_current_msg = false; cur_idx = -1;
        cur_orig_text_.clear(); cur_orig_speaker_.clear(); pages = 1; page = 0; wrapped.clear();
        layers.clear(); bgm.pcm.clear(); voice.pcm.clear(); bgm_cursor = voice_cursor = 0; bgm_name.clear(); voice_name.clear();
        q->message_.clear(); q->speaker_.clear();
        mode = Mode::Story; confirm_exit = false; dirty = true; q->waiting_click_ = true; q->status_ = "BCS 场景运行中: " + script;
        ++S.scenes;
        log("BCS start: " + script + " from=" + prov.layer + " decoded=" + std::to_string(dec.size()) +
            " code=" + std::to_string(code.size()) + " lang=" + lang);
        run_until_yield();
        return true;
    }

    void advance_story() {
        if (mode != Mode::Story) return;
        if (pages > 1 && page + 1 < pages) { ++page; dirty = true; return; }
        if (!q->waiting_click_) return;
        q->waiting_click_ = false;
        run_until_yield();
    }

    void quick_save() {
        if (mode != Mode::Story || !has_current_msg) { set_hint("当前没有可存档的对话"); return; }
        save = SaveState{};
        save.script_name = script_name; save.code = code; save.pc = pc; save.stack = stack; save.mem = mem;
        save.argmem = argmem; save.globals = globals; save.base = base; save.call_stack = call_stack;
        save.pending_nargs = pending_nargs; save.msg_index = msg_index; save.cur_idx = cur_idx; save.page = page;
        save.cur_orig_text = cur_orig_text_; save.cur_orig_speaker = cur_orig_speaker_; save.bgm_name = bgm_name;
        save.layers = layers; save.has_current_msg = true;
        has_save = true;
        set_hint("已快速存档（槽 0）: " + script_name + " #" + std::to_string(cur_idx));
        log("SAVE slot0: script=" + script_name + " msg=" + std::to_string(cur_idx) + " pc=" + std::to_string(pc));
    }

    bool load_save() {
        if (!has_save) return false;
        script_name = save.script_name; code = save.code; pc = save.pc; stack = save.stack; mem = save.mem;
        argmem = save.argmem; globals = save.globals; base = save.base; call_stack = save.call_stack;
        pending_nargs = save.pending_nargs; msg_index = save.msg_index; cur_idx = save.cur_idx;
        cur_orig_text_ = save.cur_orig_text; cur_orig_speaker_ = save.cur_orig_speaker;
        layers = save.layers; has_current_msg = save.has_current_msg; done = false; story_done = false;
        mode = Mode::Story; confirm_exit = false; q->waiting_click_ = true;
        if (!save.bgm_name.empty()) { const std::string keep = bgm_name; if (keep != save.bgm_name) play_bgm(save.bgm_name); }
        voice.pcm.clear(); voice_cursor = 0; voice_name.clear();
        apply_localization();
        compute_pages();
        page = save.page; if (page >= pages) page = pages - 1;
        dirty = true;
        set_hint("已读取存档（槽 0）: " + script_name + " #" + std::to_string(cur_idx));
        log("LOAD slot0: script=" + script_name + " msg=" + std::to_string(cur_idx) + " pc=" + std::to_string(pc));
        return true;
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
        if (id == "menu:load" || id == "menu:continue") { if (!load_save()) set_hint("没有可读取的存档（剧情中按 2 快速存档到槽 0）"); return; }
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
        if (mode == Mode::Story && has_current_msg) { apply_localization(); compute_pages(); }
        dirty = true; set_hint("语言已切换: " + old + " -> " + l);
        log("language set: " + l + " pack=" + (ensure_pack(l) ? "ok" : "missing"));
        return true;
    }

    void on_confirm() {
        if (confirm_exit) { q->exited_ = true; dirty = true; return; }
        if (mode == Mode::Title) {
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
            std::string text;
            const int first = page * kMaxLines;
            for (int i = 0; i < kMaxLines && first + i < (int)wrapped.size(); ++i) {
                if (i) text.push_back('\n');
                text += wrapped[(size_t)(first + i)];
            }
            SoftTextStyle ts; ts.size = kTextSize; ts.r = 250; ts.g = 247; ts.b = 240; ts.shadow = true;
            soft_draw_text(q->surface_, glyph, text, kTextX, text_y, kTextWidth, ts, kMaxLines);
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
        if (mode == Mode::Title && story_done) return script_name + " 播放完毕（END），返回标题菜单";
        if (mode == Mode::Title) return confirm_exit ? "退出确认" : "标题菜单（START/LOAD/语言/EXIT）";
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
#ifdef _WIN32
        if (_fseeki64(ar->fp, 0, SEEK_SET) != 0 || std::fread(first.data(), 1, first.size(), ar->fp) != first.size()) continue;
#else
        if (fseeko(ar->fp, 0, SEEK_SET) != 0 || std::fread(first.data(), 1, first.size(), ar->fp) != first.size()) continue;
#endif
        if (std::memcmp(first.data(), "BURIKO ARC20", 12) != 0) { log_line("skip non ARC20: " + name); continue; }
        uint32_t count = le32(first.data() + 12);
        if (count > 0xfffff || 16ull + (uint64_t)count * 0x80 > ar->size) { log_line("reject invalid ARC20 directory: " + name); continue; }
        std::vector<uint8_t> index(16 + (size_t)count * 0x80);
#ifdef _WIN32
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
    frame_no_ = 0; pointer_x_ = pointer_y_ = 0; confirm_down_ = false; exited_ = false; message_log_.clear();
    impl_.reset(new Impl()); impl_->q = this;
    auto fail = [&](const std::string& s) { err_ = s; if (err) *err = s; log_line("start FAIL: " + s); return false; };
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
#ifdef _WIN32
    if (!glyph_) glyph_ = make_bgi_gdi_glyph_raster();
#endif
    // Load the built-in multi-language text packs (data07000.arc *_._bsi).
    stats_.language = impl_->lang;
    for (const auto& l : languages()) impl_->ensure_pack(l);
    stats_.localizations_loaded = impl_->info_packs_loaded;
    log_line("localization packs: loaded=" + std::to_string(stats_.localizations_loaded) + "/5 default=" + impl_->lang);
    // Title BGM (same resource the 2nd-round adapter decoded: ov_bgm110, BW/Ogg).
    impl_->play_bgm("ov_bgm110");
    impl_->compose_title();
    log_line("start ok: BGI/Ethornell ARC20 archives=" + std::to_string(stats_.archives) + " entries=" + std::to_string(stats_.entries) +
             " scripts=" + std::to_string(stats_.scripts) + " size=1920x1080 overlay=archive<loose<patch");
    log_line("title adapter: real SGTitle* button sheets + localized SGTitle990100_* logo; title._bp not executed (adapter menu)");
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
bool BgiEngine::start_story(const std::string& script) { return impl_ && impl_->start_story(script); }
bool BgiEngine::in_story() const { return impl_ && impl_->mode == Impl::Mode::Story; }
bool BgiEngine::story_done() const { return impl_ && impl_->story_done; }
std::vector<BgiHotZone> BgiEngine::hotzones() const { return impl_ ? impl_->hotzones() : std::vector<BgiHotZone>{}; }

void BgiEngine::set_pointer(int x, int y) { pointer_x_ = x; pointer_y_ = y; }

void BgiEngine::input(int key, bool down) { if (impl_) impl_->on_key(key, down); }

bool BgiEngine::step(Frame& frame, AudioChunk& audio) {
    audio = AudioChunk{}; ++frame_no_;
    if (!impl_) { frame = Frame{}; return false; }
    if (impl_->hint_frames > 0 && --impl_->hint_frames == 0) impl_->hint.clear();
    if (exited_) { frame = Frame{}; frame.width = 0; frame.height = 0; frame.rgba.clear(); return false; }
    if (impl_->mode == Impl::Mode::Title) { if (impl_->dirty) impl_->compose_title(); }
    else { if (impl_->dirty) impl_->compose_story(); }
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
        BpVm vm; vm.code = code; vm.len = n; vm.trace_limit = 48; vm.run(budget);
        r.executed = vm.executed; r.unsupported = vm.unsupported; r.stopped_on_budget = vm.stopped_budget;
        r.stopped_on_unsupported = vm.stopped_unsupported; r.trace = vm.trace;
        stats_.bp_executed += vm.executed;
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
    // 4. frame: add_base_imm + move/load relative to base
    { BpAsm a; a.add_base_imm(16); a.push_dword(777); a.op(0x09).b(4); a.op(0x08).b(4); a.op(0x17);
      BpVm vm; run(a, vm); check("bp: frame move(4)/load(4) = 777", vm.halted && vm.st.size() == 1 && vm.st[0] == 777); }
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
      const int rel = (int)bt - (int)(jat + 4); b.c[jat + 2] = (uint8_t)(rel & 0xff); b.c[jat + 3] = (uint8_t)((rel >> 8) & 0xff);
      BpVm vm; run(b, vm); check("bp: jc(0x2) taken skips 666, stack=[5]", vm.halted && vm.st.size() == 1 && vm.st[0] == 5);
      (void)at; (void)target; }
    // 6b. jc not taken falls through
    { BpAsm b; b.push_dword(0); const size_t jat = b.here(); b.op(0x15).b(0x0A).w(0);
      b.push_dword(8); b.op(0x17); const size_t bt = b.here(); b.push_dword(999); b.op(0x17);
      const int rel = (int)bt - (int)(jat + 4); b.c[jat + 2] = (uint8_t)(rel & 0xff); b.c[jat + 3] = (uint8_t)((rel >> 8) & 0xff);
      BpVm vm; run(b, vm); check("bp: jc(0x2) not taken executes 8", vm.halted && vm.st.size() == 1 && vm.st[0] == 8); }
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
    { BpAsm a; a.push_dword(1).op(0x60).push_dword(2).op(0x17); BpVm vm; run(a, vm);
      check("bp: unsupported op 0x60 stops VM cleanly", vm.stopped_unsupported && vm.unsupported == 1 && vm.executed == 2); }
    // 12. sleep: stack comparisons / bitwise
    { BpAsm a; a.push_dword(6).push_dword(3).op(0x29); a.push_dword(0x0f).push_dword(0x33).op(0x25).op(0x26).op(0x17);
      BpVm vm; run(a, vm); check("bp: shl/and/or (6<<3) | (15&0x33) = 51", vm.halted && vm.st.size() == 1 && vm.st[0] == 51); }
    if (report) *report = rep;
    if (checks_out) *checks_out = checks;
    return failed;
}

REGISTER_ENGINE(BgiEngine, "bgi", "BGI/Ethornell (BURiKO)")

}  // namespace vgemu
