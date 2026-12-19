// VGEmu core — BGI/Ethornell BURiKO ARC20 reader and conservative runtime adapter.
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

BgiEngine::BgiEngine() = default;
BgiEngine::~BgiEngine() = default;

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
            // Some retail BGI.hvl variants store one fixed-width path per 0x100
            // bytes after a 0x10-byte header; validate each row as printable.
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
    // The language variants in data07000.arc are script-index catalogs; expose
    // discovered script members for logging and later script interpreter work.
    std::set<std::string> seen;
    for (const auto& ar : archives_) {
        for (const auto& e : ar->entries) {
            const std::string ext = lower_ascii(e.path);
            if (ext.size() >= 4 && (ext.substr(ext.size()-4) == "._bp" || ext.substr(ext.size()-4) == ".scr" || ext.substr(ext.size()-4) == ".bsi")) {
                if (seen.insert(ext).second) { resources_.push_back({ext, true}); ++stats_.scripts; }
            }
        }
    }
}

bool BgiEngine::start(const GameSource& src, std::string* err) {
    src_ = src; overlay_.reset(new OverlaySource()); archives_.clear(); resources_.clear();
    err_.clear(); log_.clear(); status_.clear(); message_.clear(); speaker_.clear(); stats_ = BgiStats{};
    frame_no_ = page_ = 0; confirm_down_ = clicked_ = false; waiting_click_ = true; exited_ = in_story_ = false;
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
    bgm_audio_ = AudioChunk{}; bgm_cursor_ = 0;
    status_ = "标题画面适配中";
#ifdef _WIN32
    if (!glyph_) glyph_ = make_bgi_gdi_glyph_raster();
#endif
    // The compiled title scripts are not yet interpreted. Compose the known
    // static title layers (full background + built-in Simplified Chinese logo)
    // using the validated BGI image decoder; no menu hitboxes are invented.
    const bool have_title_bg = show_resource_image("sgtitle990000", true);
    if (!have_title_bg) surface_.clear(10, 12, 18, 255);
    bool have_title_art = show_resource_image("sgtitle990100_sc", false);
    if (!have_title_art) {
        for (const char* candidate : {"sgtitle990100_tc", "sgtitle990100_jp", "sgtitle990100_en", "sgtitle990100_kr",
                                      "title_logo00", "title_caut00_sc", "title_caut00", "eyecatch", "makerlogo"}) {
            if (!have_title_art) have_title_art = show_resource_image(candidate, false);
        }
    }
    log_line(std::string("title composition: background=") + (have_title_bg ? "sgtitle990000" : "MISSING") +
             " logo=" + (have_title_art ? "sgtitle990100_sc/family" : "MISSING") +
             " menu_script=not_executed");
    if (!try_load_audio("ov_bgm110")) try_load_audio("bgm110");
    render_title();
    log_line("start ok: BGI/Ethornell ARC20 archives=" + std::to_string(stats_.archives) + " entries=" + std::to_string(stats_.entries) + " scripts=" + std::to_string(stats_.scripts) + " size=1920x1080 overlay=archive<loose<patch");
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

bool BgiEngine::show_resource_image(const std::string& resource, bool clear_surface) {
    std::vector<uint8_t> raw; OverlayReadProvenance provenance;
    if (!read_resource(resource, raw, &provenance)) return false;
    BgiImage im; std::string e;
    if (!bgi_image_decode(raw.data(), raw.size(), im, &e)) { ++stats_.images_failed; log_line("image decode failed: " + resource + " source=" + provenance.layer + " reason=" + e); return false; }
    Image generic; generic.width = im.width; generic.height = im.height; generic.has_alpha = im.alpha; generic.bgra.resize(im.rgba.size());
    for (size_t i = 0; i < im.rgba.size(); i += 4) { generic.bgra[i] = im.rgba[i+2]; generic.bgra[i+1] = im.rgba[i+1]; generic.bgra[i+2] = im.rgba[i]; generic.bgra[i+3] = im.rgba[i+3]; }
    if (clear_surface) surface_.clear(0, 0, 0, 255);
    surface_.blit_bgra_scaled(generic, 0, 0, stats_.width, stats_.height);
    ++stats_.images_decoded;
    log_line("image displayed: " + resource + " from=" + provenance.layer + " " + std::to_string(im.width) + "x" + std::to_string(im.height) +
             (clear_surface ? " clear=1" : " clear=0 alpha_blend=1"));
    return true;
}

bool BgiEngine::try_load_audio(const std::string& resource) {
    std::vector<uint8_t> raw; OverlayReadProvenance provenance;
    if (!read_resource(resource, raw, &provenance) || raw.size() < 8) return false;
    const uint32_t offset = le32(raw.data());
    if (std::memcmp(raw.data() + 4, "bw  ", 4) != 0 || offset < 8 || offset >= raw.size()) return false;
    OggPcm decoded;
    if (!decode_ogg(raw.data() + offset, raw.size() - offset, decoded) || decoded.pcm.empty()) return false;
    bgm_audio_.sample_rate = decoded.sample_rate; bgm_audio_.channels = decoded.channels;
    bgm_audio_.pcm = std::move(decoded.pcm); bgm_cursor_ = 0;
    stats_.sample_rate = bgm_audio_.sample_rate; stats_.channels = bgm_audio_.channels; ++stats_.audio;
    log_line("BW/Ogg audio loaded: " + resource + " from=" + provenance.layer + " rate=" +
             std::to_string(stats_.sample_rate) + " channels=" + std::to_string(stats_.channels) +
             " samples=" + std::to_string(bgm_audio_.pcm.size()));
    return true;
}

void BgiEngine::render_title() {
    if (surface_.rgba.size() != (size_t)stats_.width * (size_t)stats_.height * 4) surface_.reset(stats_.width, stats_.height);
    const int w = stats_.width, h = stats_.height;
    SoftGlyphRaster glyph = glyph_;
    if (stats_.images_decoded == 0) {
        surface_.clear(10, 12, 18, 255);
        int y = 60;
        auto draw = [&](const std::string& s, int size, uint8_t r, uint8_t g, uint8_t b) {
            if (!glyph) return;
            SoftTextStyle st; st.size = size; st.r = r; st.g = g; st.b = b; st.shadow = true;
            soft_draw_text(surface_, glyph, s, 64, y, w - 128, st, 2); y += size + 24;
        };
        draw("BGI / Ethornell", 42, 220, 230, 255);
        draw("リップ・トリップ～編集長はわたしの解熱剤～", 34, 255, 255, 255);
        draw("タイトルスクリプトの実行は未対応です", 24, 225, 190, 115);
        draw("Press Enter / 左クリック", 24, 195, 205, 220);
    } else if (glyph_) {
        // Static artwork adapter only: label it as such rather than pretending
        // that buttons are live. Small bottom strip keeps the title art visible.
        surface_.fill_rect(0, h - 94, w, 94, 8, 10, 18, 185);
        SoftTextStyle st; st.size = 24; st.r = 240; st.g = 240; st.b = 245; st.shadow = true;
        soft_draw_text(surface_, glyph, "BGI/Ethornell 标题画面（资源静态合成；标题脚本/按钮尚未执行）", 40, h - 76, w - 80, st, 1);
        st.size = 20; st.r = 210; st.g = 215; st.b = 225;
        soft_draw_text(surface_, glyph, "Enter / 左クリック: 进入运行占位画面", 40, h - 40, w - 80, st, 1);
    }
    status_ = stats_.images_decoded > 0 ? "标题画面（背景+中文标题Logo静态合成，脚本未执行）" : "标题画面（运行时适配中）";
}

void BgiEngine::render_story() {
    surface_.clear(18, 14, 24, 255);
    if (glyph_) {
        SoftTextStyle st; st.size = 28; st.r = 248; st.g = 244; st.b = 232; st.shadow = true;
        int y = stats_.height - 255;
        if (!speaker_.empty()) { st.size = 24; surface_.fill_rect(42, y - 46, 450, 42, 20, 24, 36, 235); soft_draw_text(surface_, glyph_, speaker_, 54, y - 42, 420, st, 1); }
        surface_.fill_rect(32, y, stats_.width - 64, 210, 12, 18, 30, 232);
        st.size = 28;
        soft_draw_text(surface_, glyph_, message_.empty() ? "剧情脚本解码尚未实现" : message_, 64, y + 24, stats_.width - 128, st, 5);
    }
    status_ = "正文适配中";
}

void BgiEngine::advance() {
    clicked_ = false; waiting_click_ = false;
    if (!in_story_) {
        in_story_ = true; ++stats_.scenes; ++stats_.messages; page_ = 0;
        if (message_.empty()) message_ = "标题资源已加载；BGI 编译脚本解释器尚未实现。";
    } else {
        ++page_;
        ++stats_.messages;
        waiting_click_ = true;
        if (page_ > 0) exited_ = true;
    }
    render_story();
}

bool BgiEngine::step(Frame& frame, AudioChunk& audio) {
    audio = AudioChunk{}; ++frame_no_;
    if (clicked_) advance();
    if (exited_) { frame.width = 0; frame.height = 0; frame.rgba.clear(); return false; }
    if (in_story_) render_story(); else render_title();
    if (!bgm_audio_.pcm.empty() && bgm_audio_.channels > 0) {
        const size_t chunk_frames = (size_t)(bgm_audio_.sample_rate / 30);
        const size_t chunk_samples = std::max<size_t>((size_t)bgm_audio_.channels, chunk_frames * (size_t)bgm_audio_.channels);
        const size_t total = bgm_audio_.pcm.size();
        const size_t start = bgm_cursor_ % total;
        const size_t first = std::min(chunk_samples, total - start);
        audio.sample_rate = bgm_audio_.sample_rate; audio.channels = bgm_audio_.channels;
        audio.pcm.insert(audio.pcm.end(), bgm_audio_.pcm.begin() + start, bgm_audio_.pcm.begin() + start + first);
        if (first < chunk_samples) audio.pcm.insert(audio.pcm.end(), bgm_audio_.pcm.begin(), bgm_audio_.pcm.begin() + (chunk_samples - first));
        bgm_cursor_ = (start + chunk_samples) % total;
    }
    surface_.to_frame(frame);
    return true;
}

void BgiEngine::input(int key, bool down) {
    if (key == 0) {
        if (down && !confirm_down_) clicked_ = true;
        confirm_down_ = down;
    } else if (key == 1 && down) {
        if (in_story_) { in_story_ = false; render_title(); }
    } else if ((key == 2 || key == 3) && down && in_story_) {
        ++page_; render_story();
    }
}

void BgiEngine::set_pointer(int x, int y) { pointer_x_ = x; pointer_y_ = y; }

REGISTER_ENGINE(BgiEngine, "bgi", "BGI/Ethornell (BURiKO)")

}  // namespace vgemu
