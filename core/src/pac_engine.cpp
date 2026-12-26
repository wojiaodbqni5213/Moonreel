// VGEmu core — CRYSTALiA / Amuse Craft PAC reader and conservative visual adapter.
#include "vgemu/pac_engine.h"
#include "vgemu/pac_sv20.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <map>
#include <set>
#include <utility>
#include <unordered_map>
#include <cmath>

#include "vgemu/fsutil.h"

namespace vgemu {
namespace {

uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
uint32_t rd32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
int32_t rdi32(const uint8_t* p) { return (int32_t)rd32(p); }

std::string lower_ascii(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}

std::string normalize_member(std::string s) {
    for (char& c : s) {
        if (c == '\\') c = '/';
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    }
    while (!s.empty() && s.front() == '/') s.erase(s.begin());
    return s;
}

std::string decode_pac_name(const uint8_t* p, size_t n) {
    size_t len = 0;
    while (len < n && p[len]) ++len;
    if (!len) return {};
    // PAC member names are ASCII in the inspected titles; CP932 bytes are
    // preserved as opaque UTF-8-compatible names if they occur in other games.
    return std::string((const char*)p, len);
}

bool read_file_piece(std::FILE* fp, uint64_t offset, size_t size, std::vector<uint8_t>& out) {
    if (!fp) return false;
#ifdef _WIN32
    if (_fseeki64(fp, (int64_t)offset, SEEK_SET) != 0) return false;
#else
    if (fseeko(fp, (off_t)offset, SEEK_SET) != 0) return false;
#endif
    out.resize(size);
    if (size && std::fread(out.data(), 1, size, fp) != size) { out.clear(); return false; }
    return true;
}

class PgdBits {
public:
    PgdBits(const uint8_t* p, size_t n) : p_(p), n_(n) {}
    bool read_byte(uint8_t& v) {
        if (pos_ >= n_) return false;
        v = p_[pos_++]; return true;
    }
    bool read_u16(uint16_t& v) {
        if (pos_ + 2 > n_) return false;
        v = rd16(p_ + pos_); pos_ += 2; return true;
    }
    bool read_bytes(uint8_t* dst, size_t n) {
        if (n > n_ - std::min(pos_, n_)) return false;
        std::memcpy(dst, p_ + pos_, n); pos_ += n; return true;
    }
private:
    const uint8_t* p_ = nullptr;
    size_t n_ = 0, pos_ = 0;
};

bool pgd_ge_unpack(const uint8_t* data, size_t size, int width, int height, int method,
                   const uint8_t* packed, size_t packed_size, std::vector<uint8_t>& out,
                   std::string* err) {
    const uint64_t pixels = (uint64_t)width * (uint64_t)height;
    if (width <= 0 || height <= 0 || width > 16384 || height > 16384 || pixels > 128ull * 1024 * 1024) {
        if (err) *err = "PGD dimensions outside safety bounds";
        return false;
    }
    const uint64_t decoded_size = method == 2 ? pixels * 3 : pixels * 4;
    const uint32_t unpacked_size = rd32(data + 0x20);
    const uint32_t stored_size = rd32(data + 0x24);
    if (unpacked_size > 512u * 1024u * 1024u || stored_size > size || decoded_size > 512ull * 1024 * 1024) {
        if (err) *err = "PGD payload length outside safety bounds";
        return false;
    }
    if (method < 1 || method > 3) {
        if (err) *err = "unsupported PGD GE method";
        return false;
    }
    std::vector<uint8_t> raw(unpacked_size);
    PgdBits bits(packed, packed_size);
    size_t dst = 0;
    int ctl = 2;
    while (dst < raw.size()) {
        ctl >>= 1;
        if (ctl == 1) {
            uint8_t flags = 0;
            if (!bits.read_byte(flags)) { if (err) *err = "PGD compressed stream truncated at flags"; return false; }
            ctl = flags | 0x100;
        }
        size_t count = 0;
        if (ctl & 1) {
            uint16_t token = 0;
            if (!bits.read_u16(token)) { if (err) *err = "PGD back-reference truncated"; return false; }
            count = token & 7;
            if ((token & 8) == 0) {
                uint8_t lo = 0;
                if (!bits.read_byte(lo)) { if (err) *err = "PGD back-reference length truncated"; return false; }
                count = (count << 8) | lo;
            }
            count += 4;
            const size_t distance = token >> 4;
            if (!distance || distance > dst || count > raw.size() - dst) {
                if (err) *err = "invalid PGD back-reference";
                return false;
            }
            for (size_t i = 0; i < count; ++i) raw[dst + i] = raw[dst + i - distance];
        } else {
            uint8_t literal_count = 0;
            if (!bits.read_byte(literal_count)) { if (err) *err = "PGD literal length truncated"; return false; }
            count = literal_count;
            if (!count || count > raw.size() - dst || !bits.read_bytes(raw.data() + dst, count)) {
                if (err) *err = "PGD literal payload truncated";
                return false;
            }
        }
        dst += count;
    }

    out.clear();
    if (method == 1) {
        if (raw.size() < pixels * 4) { if (err) *err = "PGD method 1 plane data too short"; return false; }
        out.resize((size_t)pixels * 4);
        const size_t plane = (size_t)pixels;
        // Plane order is alpha, red, green, blue. Engine output is BGRA.
        for (size_t i = 0; i < plane; ++i) {
            out[i * 4] = raw[plane * 3 + i];
            out[i * 4 + 1] = raw[plane * 2 + i];
            out[i * 4 + 2] = raw[plane + i];
            out[i * 4 + 3] = raw[i];
        }
        return true;
    }
    if (method == 2) {
        const size_t segment = (size_t)pixels / 4;
        if (raw.size() < segment * 3 || (width & 1) || (height & 1)) { if (err) *err = "PGD method 2 data invalid"; return false; }
        size_t src0 = 0, src1 = segment, src2 = segment * 2;
        out.assign((size_t)pixels * 4, 255);
        const int offsets[4] = {0, 1, width, width + 1};
        for (int y = 0; y < height / 2; ++y) {
            for (int x = 0; x < width / 2; ++x) {
                const int8_t i0 = (int8_t)raw[src0++], i1 = (int8_t)raw[src1++];
                const int bb = 226 * i0, gg = -43 * i0 - 89 * i1, rr = 179 * i1;
                for (int k = 0; k < 4; ++k) {
                    const int dx = x * 2 + (k & 1), dy = y * 2 + (k >> 1);
                    const size_t at = ((size_t)dy * width + dx) * 4;
                    const int base = raw[src2 + (size_t)offsets[k]] << 7;
                    out[at] = (uint8_t)std::clamp((base + bb) >> 7, 0, 255);
                    out[at + 1] = (uint8_t)std::clamp((base + gg) >> 7, 0, 255);
                    out[at + 2] = (uint8_t)std::clamp((base + rr) >> 7, 0, 255);
                }
                src2 += 2;
            }
            src2 += width;
        }
        return true;
    }
    if (raw.size() < 8) { if (err) *err = "PGD method 3 pixel header missing"; return false; }
    const uint16_t bpp = rd16(raw.data() + 2), w = rd16(raw.data() + 4), h = rd16(raw.data() + 6);
    if ((bpp != 24 && bpp != 32) || w != width || h != height || raw.size() < 8 + height + pixels * (bpp / 8)) {
        if (err) *err = "PGD method 3 dimensions or data invalid";
        return false;
    }
    const int pixel_size = bpp / 8;
    const size_t stride = (size_t)width * pixel_size;
    std::vector<uint8_t> decoded(stride * height);
    size_t src = 8 + height;
    for (int y = 0; y < height; ++y) {
        const uint8_t flags = raw[8 + y];
        const size_t row = (size_t)y * stride;
        if (flags & 1) {
            std::memcpy(decoded.data() + row, raw.data() + src, pixel_size);
            src += pixel_size;
            for (size_t x = pixel_size; x < stride; ++x) decoded[row + x] = (uint8_t)(decoded[row + x - pixel_size] - raw[src++]);
        } else if (flags & 2) {
            if (y == 0) { if (err) *err = "PGD method 3 invalid first-row predictor"; return false; }
            const size_t above = row - stride;
            for (size_t x = 0; x < stride; ++x) decoded[row + x] = (uint8_t)(decoded[above + x] - raw[src++]);
        } else {
            std::memcpy(decoded.data() + row, raw.data() + src, pixel_size); src += pixel_size;
            for (size_t x = pixel_size; x < stride; ++x) {
                const uint8_t above = y ? decoded[row - stride + x] : decoded[row + x - pixel_size];
                const uint8_t left = decoded[row + x - pixel_size];
                decoded[row + x] = (uint8_t)((above + left) / 2 - raw[src++]);
            }
        }
    }
    out.resize((size_t)pixels * 4);
    for (size_t i = 0; i < (size_t)pixels; ++i) {
        out[i * 4] = decoded[i * (size_t)pixel_size];
        out[i * 4 + 1] = decoded[i * (size_t)pixel_size + 1];
        out[i * 4 + 2] = decoded[i * (size_t)pixel_size + 2];
        out[i * 4 + 3] = pixel_size == 4 ? decoded[i * (size_t)pixel_size + 3] : 255;
    }
    return true;
}

// Decompress a PGD LZ stream into its raw predictor stream. Shared by PGD3/PGD2
// incremental overlays and (for diagnostics) standalone calls.
bool pgd_unpack_stream(const uint8_t* packed, size_t packed_size, size_t unpacked_size,
                       std::vector<uint8_t>& raw, std::string* err) {
    if (unpacked_size > 512u * 1024u * 1024u) { if (err) *err = "PGD stream output too large"; return false; }
    raw.assign(unpacked_size, 0);
    PgdBits bits(packed, packed_size);
    size_t dst = 0;
    int ctl = 2;
    while (dst < raw.size()) {
        ctl >>= 1;
        if (ctl == 1) {
            uint8_t flags = 0;
            if (!bits.read_byte(flags)) { if (err) *err = "PGD compressed stream truncated at flags"; return false; }
            ctl = flags | 0x100;
        }
        size_t count = 0;
        if (ctl & 1) {
            uint16_t token = 0;
            if (!bits.read_u16(token)) { if (err) *err = "PGD back-reference truncated"; return false; }
            count = token & 7;
            if ((token & 8) == 0) {
                uint8_t lo = 0;
                if (!bits.read_byte(lo)) { if (err) *err = "PGD back-reference length truncated"; return false; }
                count = (count << 8) | lo;
            }
            count += 4;
            const size_t distance = token >> 4;
            if (!distance || distance > dst || count > raw.size() - dst) {
                if (err) *err = "invalid PGD back-reference";
                return false;
            }
            for (size_t i = 0; i < count; ++i) raw[dst + i] = raw[dst + i - distance];
        } else {
            uint8_t literal_count = 0;
            if (!bits.read_byte(literal_count)) { if (err) *err = "PGD literal length truncated"; return false; }
            count = literal_count;
            if (!count || count > raw.size() - dst || !bits.read_bytes(raw.data() + dst, count)) {
                if (err) *err = "PGD literal payload truncated";
                return false;
            }
        }
        dst += count;
    }
    return true;
}

// Row predictor used by incremental PGD3/PGD2 overlays and by GE method 3.
// data_offset is 0 for PGD3 overlays and 8 for GE method 3 (inner pixel header).
bool pgd_postprocess_pal(const std::vector<uint8_t>& raw, size_t data_offset, int width, int height,
                         int pixel_size, std::vector<uint8_t>& decoded, std::string* err) {
    if (width <= 0 || height <= 0 || (pixel_size != 3 && pixel_size != 4)) {
        if (err) *err = "PGD palette predictor arguments invalid";
        return false;
    }
    const size_t stride = (size_t)width * (size_t)pixel_size;
    if (data_offset > raw.size() || (size_t)height > raw.size() - data_offset ||
        stride > (raw.size() - data_offset - (size_t)height) / (size_t)height) {
        if (err) *err = "PGD palette predictor payload truncated";
        return false;
    }
    const size_t needed = data_offset + (size_t)height + stride * (size_t)height;
    decoded.assign(stride * (size_t)height, 0);
    size_t ctl = data_offset, src = data_offset + (size_t)height, dst = 0;
    for (int y = 0; y < height; ++y) {
        const uint8_t flags = raw[ctl++];
        if (flags & 1) {
            std::memcpy(decoded.data() + dst, raw.data() + src, (size_t)pixel_size);
            src += (size_t)pixel_size;
            size_t prev = dst;
            dst += (size_t)pixel_size;
            for (size_t x = (size_t)pixel_size; x < stride; ++x) {
                decoded[dst] = (uint8_t)(decoded[prev] - raw[src]);
                ++prev; ++dst; ++src;
            }
        } else if (flags & 2) {
            if (y == 0) { if (err) *err = "PGD palette predictor uses above on first row"; return false; }
            size_t prev = dst - stride;
            for (size_t x = 0; x < stride; ++x) { decoded[dst++] = (uint8_t)(decoded[prev] - raw[src]); ++prev; ++src; }
        } else {
            if (y == 0) { if (err) *err = "PGD palette predictor uses average on first row"; return false; }
            std::memcpy(decoded.data() + dst, raw.data() + src, (size_t)pixel_size);
            src += (size_t)pixel_size;
            dst += (size_t)pixel_size;
            size_t prev = dst - stride;
            for (size_t x = (size_t)pixel_size; x < stride; ++x) {
                const uint8_t above = decoded[prev++];
                const uint8_t left = decoded[dst - (size_t)pixel_size];
                decoded[dst] = (uint8_t)(((int)above + (int)left) / 2 - raw[src]);
                ++dst; ++src;
            }
        }
    }
    if (src > raw.size() || needed > raw.size()) {
        if (err) *err = "PGD palette predictor overrun";
        return false;
    }
    return true;
}

// Decode a standalone GE image and report its actual packed pixel size.
bool pgd_decode_ge(const uint8_t* data, size_t size, Image& out, PacImageInfo* info, int* bpp_out,
                   std::string* err) {
    out = Image{};
    if (!data || size < 0x28 || std::memcmp(data, "GE ", 3) != 0) {
        if (err) *err = "unsupported PGD signature (expected GE )";
        return false;
    }
    PacImageInfo meta;
    meta.x = rdi32(data + 4); meta.y = rdi32(data + 8);
    meta.width = (int)rd32(data + 12); meta.height = (int)rd32(data + 16);
    meta.method = (int)rd16(data + 28);
    if (meta.width <= 0 || meta.height <= 0 || meta.width > 16384 || meta.height > 16384) {
        if (err) *err = "invalid PGD geometry";
        return false;
    }
    const uint32_t packed_size = rd32(data + 0x24);
    if ((uint64_t)0x28 + packed_size > size) { if (err) *err = "PGD compressed data exceeds entry"; return false; }
    std::vector<uint8_t> bgra;
    std::string why;
    if (!pgd_ge_unpack(data, size, meta.width, meta.height, meta.method, data + 0x28, packed_size, bgra, &why)) {
        if (err) *err = why;
        return false;
    }
    out.width = meta.width; out.height = meta.height; out.has_alpha = true; out.bgra = std::move(bgra);
    if (info) *info = meta;
    if (bpp_out) {
        if (meta.method == 2) *bpp_out = 3;
        else if (meta.method == 1) *bpp_out = 4;
        else {
            const uint32_t raw_unpacked = rd32(data + 0x20);
            std::vector<uint8_t> raw;
            if (!pgd_unpack_stream(data + 0x28, packed_size, raw_unpacked, raw, nullptr) || raw.size() < 8) {
                if (err) *err = "PGD method 3 pixel header missing";
                return false;
            }
            const uint16_t inner_bpp = rd16(raw.data() + 2);
            *bpp_out = inner_bpp == 24 ? 3 : 4;
        }
    }
    if (err) err->clear();
    return true;
}

// PGD3/PGD2 incremental image: XOR a sparse overlay onto a same-named GE base.
bool pgd_decode_incremental(const uint8_t* data, size_t size, const PacResourceLookup& lookup,
                            Image& out, PacImageInfo* info, std::string* err) {
    out = Image{};
    if (!data || size < 0x38 || (std::memcmp(data, "PGD3", 4) != 0 && std::memcmp(data, "PGD2", 4) != 0)) {
        if (err) *err = "not an incremental PGD3/PGD2 image";
        return false;
    }
    const int x = rd16(data + 4), y = rd16(data + 6), width = rd16(data + 8), height = rd16(data + 10);
    const int bpp = rd16(data + 12);
    if (width <= 0 || height <= 0 || width > 16384 || height > 16384 || (bpp != 24 && bpp != 32)) {
        if (err) *err = "invalid PGD incremental geometry/bpp";
        return false;
    }
    const int overlay_bpp = bpp / 8;
    char base_buf[35] = {0};
    std::memcpy(base_buf, data + 0x0E, 34);
    std::string base_name(base_buf);
    while (!base_name.empty() && (base_name.back() == '\r' || base_name.back() == '\n' || base_name.back() == ' ')) base_name.pop_back();
    if (base_name.empty()) { if (err) *err = "PGD incremental base name missing"; return false; }
    const uint32_t unpacked_size = rd32(data + 0x30);
    const uint32_t stored_size = rd32(data + 0x34);
    if ((uint64_t)0x38 + stored_size > size) { if (err) *err = "PGD incremental compressed data exceeds entry"; return false; }
    std::vector<uint8_t> raw, overlay;
    if (!pgd_unpack_stream(data + 0x38, stored_size, unpacked_size, raw, err)) return false;
    if (!pgd_postprocess_pal(raw, 0, width, height, overlay_bpp, overlay, err)) return false;
    if (!lookup) { if (err) *err = "PGD incremental base lookup unavailable"; return false; }
    std::vector<uint8_t> base_data;
    if (!lookup(base_name, base_data)) { if (err) *err = "PGD incremental base not found: " + base_name; return false; }
    Image base;
    PacImageInfo base_info;
    int base_bpp = 0;
    std::string base_err;
    if (!pgd_decode_ge(base_data.data(), base_data.size(), base, &base_info, &base_bpp, &base_err)) {
        if (err) *err = "PGD incremental base " + base_name + ": " + base_err;
        return false;
    }
    if (x + width > base.width || y + height > base.height) {
        if (err) *err = "PGD incremental overlay outside base dimensions";
        return false;
    }
    const bool apply_alpha = overlay_bpp == 4 && base_bpp == 4;
    for (int row = 0; row < height; ++row) {
        for (int col = 0; col < width; ++col) {
            const size_t at = ((size_t)(y + row) * (size_t)base.width + (size_t)(x + col)) * 4;
            const uint8_t* ov = overlay.data() + ((size_t)row * (size_t)width + (size_t)col) * (size_t)overlay_bpp;
            base.bgra[at] ^= ov[0];
            base.bgra[at + 1] ^= ov[1];
            base.bgra[at + 2] ^= ov[2];
            if (apply_alpha) base.bgra[at + 3] ^= ov[3];
        }
    }
    out = std::move(base);
    if (info) {
        *info = base_info;
        info->incremental = true;
        info->method = (data[3] == '3') ? 43 : 42;
    }
    if (err) err->clear();
    return true;
}

}  // namespace

struct PacArchive::Impl {
    std::string path;
    std::FILE* fp = nullptr;
    uint64_t file_size = 0;
    std::vector<PacEntry> entries;
    ~Impl() { if (fp) std::fclose(fp); }
};

PacArchive::PacArchive() : impl_(new Impl()) {}
PacArchive::~PacArchive() = default;
bool PacArchive::is_open() const { return impl_ && impl_->fp; }
const std::string& PacArchive::path() const { return impl_->path; }
const std::vector<PacEntry>& PacArchive::entries() const { return impl_->entries; }
void PacArchive::close() { impl_.reset(new Impl()); }

bool PacArchive::open(const std::string& path, std::string* err) {
    close();
    std::FILE* fp = nullptr;
    auto fail = [&](const char* why) {
        if (err) *err = why;
        if (fp) { std::fclose(fp); fp = nullptr; }
        return false;
    };
    fp = open_file_utf8(path, "rb");
    if (!fp) return fail("cannot open PAC archive");
#ifdef _WIN32
    if (_fseeki64(fp, 0, SEEK_END) != 0) return fail("cannot seek PAC archive");
    const int64_t file_length = _ftelli64(fp);
#else
    if (fseeko(fp, 0, SEEK_END) != 0) return fail("cannot seek PAC archive");
    const off_t file_length = ftello(fp);
#endif
    if (file_length < 0x804 || std::fseek(fp, 0, SEEK_SET) != 0) return fail("PAC archive is truncated");
    std::vector<uint8_t> head(12);
    if (std::fread(head.data(), 1, head.size(), fp) != head.size() || std::memcmp(head.data(), "PAC ", 4) != 0)
        return fail("not a PAC/AMUSE archive");
    const uint32_t count = rd32(head.data() + 8);
    if (!count || count > 200000 || (uint64_t)0x804 + (uint64_t)count * 40 > (uint64_t)file_length)
        return fail("PAC index count or size invalid");
    std::vector<uint8_t> index((size_t)count * 40);
#ifdef _WIN32
    if (_fseeki64(fp, 0x804, SEEK_SET) != 0) return fail("cannot seek PAC index");
#else
    if (fseeko(fp, 0x804, SEEK_SET) != 0) return fail("cannot seek PAC index");
#endif
    if (std::fread(index.data(), 1, index.size(), fp) != index.size()) return fail("PAC index truncated");
    auto parsed = std::unique_ptr<Impl>(new Impl());
    parsed->path = path; parsed->file_size = (uint64_t)file_length; parsed->entries.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* row = index.data() + (size_t)i * 40;
        PacEntry e; e.name = decode_pac_name(row, 32); e.size = rd32(row + 32); e.offset = rd32(row + 36);
        if (e.name.empty() || e.offset > parsed->file_size || e.size > parsed->file_size - e.offset)
            return fail("PAC entry exceeds archive bounds");
        parsed->entries.push_back(std::move(e));
    }
    parsed->fp = fp;
    fp = nullptr;
    impl_ = std::move(parsed);
    if (err) err->clear();
    return true;
}

bool PacArchive::read(size_t index, std::vector<uint8_t>& out) const {
    if (!is_open() || index >= impl_->entries.size()) return false;
    const PacEntry& e = impl_->entries[index];
    return read_file_piece(impl_->fp, e.offset, e.size, out);
}

int PacArchive::find(const std::string& name) const {
    const std::string wanted = normalize_member(name);
    for (size_t i = 0; i < impl_->entries.size(); ++i)
        if (normalize_member(impl_->entries[i].name) == wanted) return (int)i;
    return -1;
}

bool pac_pgd_decode_ex(const uint8_t* data, size_t size, const PacResourceLookup& lookup, Image& out,
                       PacImageInfo* info, std::string* err) {
    if (!data || size < 4) { out = Image{}; if (err) *err = "empty PGD image"; return false; }
    if (std::memcmp(data, "GE ", 3) == 0) return pgd_decode_ge(data, size, out, info, nullptr, err);
    if (std::memcmp(data, "PGD3", 4) == 0 || std::memcmp(data, "PGD2", 4) == 0)
        return pgd_decode_incremental(data, size, lookup, out, info, err);
    out = Image{};
    if (err) *err = "unsupported PGD signature (expected GE / PGD2 / PGD3)";
    return false;
}

bool pac_pgd_decode(const uint8_t* data, size_t size, Image& out, PacImageInfo* info, std::string* err) {
    return pac_pgd_decode_ex(data, size, PacResourceLookup(), out, info, err);
}

struct PacEngine::ArchiveLayer {
    std::shared_ptr<PacArchive> archive;
    std::string name;
    bool patch = false;
};
PacEngine::PacEngine() = default;
PacEngine::~PacEngine() = default;

int PacEngine::probe(const GameSource& src) const {
    if (!src.file_size) return 0;
    int score = 0; uint64_t n = 0;
    for (const char* p : {"data.pac", "system.pac", "csv.pac"}) if (src.file_size(p, n) && n > 0x804) score += 20;
    if (src.read_file) {
        std::vector<uint8_t> head;
        if (src.read_file("data.pac", head) && head.size() >= 12 && std::memcmp(head.data(), "PAC ", 4) == 0) score += 40;
    }
    return std::min(score, 100);
}

void PacEngine::log_line(const std::string& text) {
    log_ += text; log_ += '\n'; std::fprintf(stderr, "[pac] %s\n", text.c_str());
}

bool PacEngine::register_loose_patch(const std::string& dir, const std::string& name, int priority, std::string* err) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path base = fs::u8path(dir);
    if (!fs::is_directory(base, ec)) {
        if (err) *err = "loose patch directory does not exist: " + dir;
        return false;
    }
    struct LooseFile { std::string alias, path; uint64_t size = 0; };
    std::vector<LooseFile> files;
    fs::recursive_directory_iterator it(base, fs::directory_options::skip_permission_denied, ec), end;
    for (; it != end; it.increment(ec)) {
        if (ec) { ec.clear(); continue; }
        const auto st = it->symlink_status(ec);
        if (ec) { ec.clear(); continue; }
        if (!fs::is_regular_file(st)) continue;
        const fs::path rel_path = fs::relative(it->path(), base, ec);
        if (ec) { ec.clear(); continue; }
        const std::string rel = rel_path.generic_u8string();
        if (rel.empty() || rel == ".") continue;
        const std::string low_rel = lower_ascii(rel);
        if (low_rel.find(".ds_store") != std::string::npos || low_rel.find("thumbs.db") != std::string::npos) continue;
        // CRYSTALiA archives use a flat namespace (BGM_BTN01.PGD, not
        // system/BGM_BTN01.PGD). Localization folders widely mirror that
        // layout under system/, tip/ and tips/; flatten those files to the
        // archive names so they really override the original resources.
        LooseFile f;
        f.alias = rel_path.has_parent_path() ? rel_path.filename().generic_u8string() : rel;
        f.path = it->path().u8string();
        f.size = it->file_size(ec);
        if (ec) { ec.clear(); continue; }
        if (f.alias.empty() || normalize_member(f.alias).empty()) continue;
        files.push_back(std::move(f));
    }
    if (files.empty()) {
        if (err) *err = "loose patch directory contains no regular files: " + dir;
        return false;
    }
    std::sort(files.begin(), files.end(), [](const LooseFile& a, const LooseFile& b) {
        if (lower_ascii(a.alias) != lower_ascii(b.alias)) return lower_ascii(a.alias) < lower_ascii(b.alias);
        return a.path < b.path;
    });
    std::vector<OverlayEntry> entries;
    entries.reserve(files.size());
    for (const auto& f : files) {
        OverlayEntry e;
        e.path = f.alias;
        e.size = f.size;
        e.read = [p = f.path](std::vector<uint8_t>& out) { return read_file_utf8(p, out); };
        entries.push_back(std::move(e));
    }
    if (!overlay_->add_entries(name, priority, std::move(entries), err)) return false;
    stats_.loose_patch_entries += (int)files.size();
    return true;
}

bool PacEngine::load_archives(std::string* err) {
    // CRYSTALiA installs use a stable set of top-level PAC names. Avoid relying
    // on directory enumeration here: some Windows code pages cannot enumerate
    // the CJK game root even though direct UTF-8 file opens work correctly.
    static const char* known[] = {"battle.pac", "bgm.pac", "bk.pac", "csv.pac", "data.pac", "em.pac", "etc.pac", "ev.pac", "face.pac", "mask.pac", "movie.pac", "patch.pac", "sd.pac", "se.pac", "st.pac", "system.pac", "tips.pac", "voice.pac"};
    std::vector<std::string> paths;
    for (const char* name : known) { uint64_t size = 0; if (src_.file_size && src_.file_size(name, size) && size > 0x804) paths.emplace_back(name); }
    std::sort(paths.begin(), paths.end(), [](const std::string& a, const std::string& b) { return lower_ascii(a) < lower_ascii(b); });
    auto add_archive = [&](const std::string& filename, bool patch, int priority) -> bool {
        auto archive = std::make_shared<PacArchive>();
        std::string e;
        const std::string path = src_.root + "/" + filename;
        if (!archive->open(path, &e)) { log_line("archive skipped: " + filename + " reason=" + e); return false; }
        std::vector<OverlayEntry> entries; entries.reserve(archive->entries().size());
        const auto& members = archive->entries();
        for (size_t i = 0; i < members.size(); ++i) {
            OverlayEntry overlay_entry;
            overlay_entry.path = members[i].name;
            overlay_entry.size = members[i].size;
            overlay_entry.read = [archive, i](std::vector<uint8_t>& out) { return archive->read(i, out); };
            entries.push_back(std::move(overlay_entry));
            const std::string ext = lower_ascii(members[i].name);
            if (ext.size() >= 4 && (ext.substr(ext.size() - 4) == ".src" || ext.substr(ext.size() - 4) == "._bp")) ++stats_.scripts;
            else if (ext.size() >= 4 && (ext.substr(ext.size() - 4) == ".pgd" || ext.substr(ext.size() - 4) == ".tga" || ext.substr(ext.size() - 4) == ".bmp")) ++stats_.images;
            else if (ext.size() >= 4 && (ext.substr(ext.size() - 4) == ".ogg" || ext.substr(ext.size() - 4) == ".mpg")) ++stats_.audio;
        }
        if (!overlay_->add_entries(patch ? "archive-patch:" + filename : "archive:" + filename,
                                   priority, std::move(entries), &e)) {
            log_line("archive mount failed: " + filename + " reason=" + e); return false;
        }
        auto layer = std::make_shared<ArchiveLayer>(); layer->archive = std::move(archive); layer->name = filename; layer->patch = patch;
        archives_.push_back(std::move(layer));
        stats_.archives++; stats_.archive_entries += (int)members.size();
        if (patch) { ++stats_.patch_archives; stats_.patch_entries += (int)members.size(); }
        log_line(std::string("archive mounted: ") + filename + " priority=" + std::to_string(priority) + " entries=" + std::to_string(members.size()) + (patch ? " patch=yes" : " patch=no"));
        return true;
    };
    int base_priority = 100;
    for (const auto& path : paths) if (lower_ascii(path) != "patch.pac") add_archive(path, false, base_priority++);
    // The game's standard patch.pac is applied after all original resource packs.
    for (const auto& path : paths) if (lower_ascii(path) == "patch.pac") add_archive(path, true, 700);
    std::vector<DirEntry> items;
    list_dir_utf8(src_.root, items); // optional: loose translation directories
    for (const auto& item : items) {
        if (!item.is_dir) continue;
        const std::string low = lower_ascii(item.name);
        if (low.find("backup") != std::string::npos || low.find("备份") != std::string::npos ||
            low.find("補丁備份") != std::string::npos || low.find("附件") != std::string::npos ||
            low.find("save") != std::string::npos || low == "bak") continue;
        const bool cn_named = low.size() >= 3 && low.compare(low.size() - 3, 3, "_cn") == 0;
        const bool likely_patch = low == "patch" || low == "patches" || low == "overlay" ||
                                  low.find("patch") != std::string::npos || low.find("chs") != std::string::npos ||
                                  low.find("mekurabe") != std::string::npos || low.find("yureaka") != std::string::npos ||
                                  low.find("汉化") != std::string::npos || low.find("漢化") != std::string::npos || cn_named;
        if (!likely_patch) continue;
        std::string e;
        if (register_loose_patch(src_.root + "/" + item.name, "loose-patch:" + item.name, 900, &e)) {
            ++stats_.loose_patch_files;
            log_line("loose patch mounted: " + item.name + " priority=900 recursiveEntries=see-audit");
        } else log_line("loose patch ignored: " + item.name + " reason=" + e);
    }
    if (archives_.empty()) { if (err) *err = "no valid PAC/AMUSE archives found"; return false; }
    // Sv20 script VM tables (loose patch > patch.pac > originals).
    sv20_.reset(new Sv20Vm());
    sv20_->set_config(&game_cfg_);
    if (sv20_->load(*overlay_)) {
        const Sv20Stats& vs = sv20_->stats();
        log_line("sv20: script=" + std::to_string(vs.script_bytes) + "B layer=" + vs.script_layer + " entry=0x" + [&]{ char b[16]; std::snprintf(b, sizeof b, "%x", vs.entry_pc); return std::string(b); }() +
                 " points=" + std::to_string(vs.points) + " textEntries=" + std::to_string(vs.text_entries) + " textLayer=" + vs.text_layer +
                 " gbk=" + std::to_string(vs.text_gbk) + " cp932=" + std::to_string(vs.text_cp932) + " decodeFailed=" + std::to_string(vs.text_decode_failed) +
                 " mem=" + std::to_string(vs.mem_bytes) + "B");
    } else {
        log_line("sv20: not loaded reason=" + sv20_->stats().error);
    }
    // Count only patch archive names shadowing original archive resources. Generic
    // archive collisions (e.g. same common system asset in two base packs) are not
    // reported as patch coverage.
    std::set<std::string> originals;
    for (const auto& layer : archives_) {
        if (layer->patch) continue;
        for (const auto& e : layer->archive->entries()) originals.insert(normalize_member(e.name));
    }
    for (const auto& layer : archives_) {
        if (!layer->patch) continue;
        for (const auto& e : layer->archive->entries()) if (originals.count(normalize_member(e.name))) ++stats_.patch_overrides;
    }
    if (err) err->clear();
    return true;
}

bool PacEngine::start(const GameSource& src, std::string* err) {
    src_ = src; overlay_.reset(new OverlaySource()); archives_.clear(); gallery_.clear();
    err_.clear(); log_.clear(); current_resource_.clear(); stats_ = PacStats{};
    frame_no_ = 0; gallery_index_ = 0; confirm_down_ = clicked_ = in_gallery_ = exited_ = false;
    auto fail = [&](const std::string& why) { err_ = why; if (err) *err = why; log_line("start FAIL: " + why); return false; };
    font_path_.clear(); config_encoding_used_ = false; game_cfg_ = VgemuConfig{};
    if (!load_vgemu_config(src.root, game_cfg_)) return fail("vgemu_config: " + game_cfg_.error);
    for (const auto& n : game_cfg_.notes) log_line("[vgemu_config] " + n);
    if (game_cfg_.text.has_encoding)
        log_line("[vgemu_config] text encoding=" + game_cfg_.text.encoding_name + " source=" + game_cfg_.text.encoding_source);
    if (game_cfg_.text.has_font_file) {
        std::string ferr;
        if (game_config_resolve_font(game_cfg_, src.root, font_path_, &ferr)) log_line("[vgemu_config] font=" + font_path_ + " source=" + game_cfg_.text.font_source);
        else log_line("[vgemu_config] font ignored: " + ferr);
    }
    std::string e;
    if (!load_archives(&e)) return fail(e);
    stats_.title = "CRYSTALiA / AMUSE CRAFT";
    stats_.width = 1280; stats_.height = 720;
    for (const char* candidate : {"TITLE_BASE00.PGD", "TITLE_BASE00B.PGD", "TITLE_BASE01.PGD", "MAIN_BASE00.PGD", "BK000D.PGD", "CG_BASE.PGD"}) {
        std::vector<uint8_t> raw;
        OverlayReadProvenance p;
        if (!overlay_->read_file(candidate, raw, &p, nullptr)) continue;
        Image image; PacImageInfo meta;
        if (!pac_pgd_decode(raw.data(), raw.size(), image, &meta, nullptr)) continue;
        stats_.width = image.width; stats_.height = image.height;
        gallery_.push_back(candidate);
        stats_.initial_resource = candidate;
        log_line("initial image resolved: " + std::string(candidate) + " layer=" + p.layer + " encoding=PGD/GE method=" + std::to_string(meta.method));
        break;
    }
    // Build an image browser list from the effective virtual archive index. This
    // keeps the container useful for inspection without pretending to execute
    // the proprietary SCRIPT.SRC virtual machine.
    std::set<std::string> seen;
    if (!stats_.initial_resource.empty()) seen.insert(normalize_member(stats_.initial_resource));
    for (const auto& layer : archives_) for (const auto& entry : layer->archive->entries()) {
        const std::string lower = lower_ascii(entry.name);
        if (lower.size() < 4 || lower.substr(lower.size() - 4) != ".pgd") continue;
        const std::string normalized = normalize_member(entry.name);
        if (!seen.insert(normalized).second) continue;
        gallery_.push_back(entry.name);
    }
    if (gallery_.empty()) return fail("PAC archives opened but no supported PGD image was found");
    log_line("coverage: archives=" + std::to_string(stats_.archives) + " entries=" + std::to_string(stats_.archive_entries) +
             " patchArchives=" + std::to_string(stats_.patch_archives) + " patchEntries=" + std::to_string(stats_.patch_entries) +
             " loosePatchLayers=" + std::to_string(stats_.loose_patch_files) + " loosePatchEntries=" + std::to_string(stats_.loose_patch_entries) +
             " patchArchiveOverrides=" + std::to_string(stats_.patch_overrides));
    log_line("runtime scope: PAC index + PGD/GE image preview + Sv20 VM core (SCRIPT.SRC group-1 interpreter + builtin stubs; see --vm)");
    surface_.reset(stats_.width, stats_.height);
    render_title();
    title_base_ = surface_;
    vm_runtime_ = false; vm_scene_active_ = false; vm_release_pending_ = false;
    if (sv20_loaded()) {
        sv20_->set_resource_loader([this](const std::string& name, std::vector<uint8_t>& out) { return read_resource(name, out); });
        sv20_->set_interactive(true);
        sv20_->reset(sv20_->stats().entry_pc);
        if (const char* sd = std::getenv("VG_PAC_SAVE_DIR")) if (*sd) sv20_->set_save_dir(sd);
        vm_runtime_ = true;
        log_line("sv20 runtime: native title state machine armed (click buttons to dispatch callbacks)");
    }
    return true;
}

bool PacEngine::read_resource(const std::string& path, std::vector<uint8_t>& out, OverlayReadProvenance* provenance) const {
    return overlay_ && overlay_->read_file(path, out, provenance, nullptr);
}

bool PacEngine::fetch_image(const std::string& path, Image& image, PacImageInfo* info, OverlayReadProvenance* provenance) {
    std::vector<uint8_t> raw;
    if (!read_resource(path, raw, provenance)) {
        ++stats_.image_failed;
        log_line("image read failed: " + path + " reason=not found in overlay");
        return false;
    }
    std::string why;
    const PacResourceLookup lookup = [this](const std::string& base, std::vector<uint8_t>& out) {
        return read_resource(base, out, nullptr);
    };
    if (!pac_pgd_decode_ex(raw.data(), raw.size(), lookup, image, info, &why)) {
        ++stats_.image_failed;
        log_line("image decode failed: " + path + " reason=" + why);
        return false;
    }
    ++stats_.image_decoded;
    return true;
}

bool PacEngine::preview_image(const std::string& path, Image& image, PacImageInfo* info,
                              OverlayReadProvenance* provenance) {
    return fetch_image(path, image, info, provenance);
}

void PacEngine::render_title() {
    surface_.reset(stats_.width, stats_.height); surface_.clear(0, 0, 0, 255);
    const std::vector<std::string> title_layers = {"TITLE_BASE00.PGD", "TITLE_BASE01.PGD", "TITLE_BTN_START.PGD"};
    for (const auto& layer : title_layers) {
        std::vector<uint8_t> raw_probe;
        if (!read_resource(layer, raw_probe, nullptr)) continue;  // optional layer absent in this title
        Image image; PacImageInfo meta; OverlayReadProvenance provenance;
        if (!fetch_image(layer, image, &meta, &provenance)) continue;
        if (meta.x == 0 && meta.y == 0 && image.width == stats_.width && image.height == stats_.height)
            surface_.blit_bgra(image, 0, 0);
        else surface_.blit_bgra(image, meta.x, meta.y);
        if (layer == "TITLE_BASE00.PGD") current_resource_ = layer;
        log_line("title layer drawn: " + layer + " source=" + provenance.layer + " origin=" + std::to_string(meta.x) + "," + std::to_string(meta.y));
    }
    if (current_resource_.empty() && !gallery_.empty()) current_resource_ = gallery_.front();
}

void PacEngine::render_resource_gallery() {
    surface_.clear(0, 0, 0, 255);
    if (gallery_.empty()) return;
    current_resource_ = gallery_[gallery_index_ % gallery_.size()];
    Image image; PacImageInfo meta; OverlayReadProvenance provenance;
    if (!fetch_image(current_resource_, image, &meta, &provenance)) return;
    const double sx = (double)stats_.width / (double)image.width;
    const double sy = (double)stats_.height / (double)image.height;
    const double scale = std::min(1.0, std::min(sx, sy));
    const int dw = std::max(1, (int)(image.width * scale));
    const int dh = std::max(1, (int)(image.height * scale));
    surface_.blit_bgra_scaled(image, (stats_.width - dw) / 2, (stats_.height - dh) / 2, dw, dh);
    log_line("preview resource=" + current_resource_ + " layer=" + provenance.layer + " size=" + std::to_string(image.width) + "x" + std::to_string(image.height));
}

void PacEngine::step_vm_runtime() {
    Sv20Vm& vm = *sv20_;
    vm.begin_frame();
    vm.tick_advance(16);
    if (clicked_) {
        clicked_ = false;
        const bool hit = vm.mouse_click(pointer_x_, pointer_y_);
        log_line(std::string("vm click ") + (hit ? "hit button" : "no button") + " at " + std::to_string(pointer_x_) + "," + std::to_string(pointer_y_));
        if (hit) vm_scene_active_ = true;
        vm_release_pending_ = true;
    }
    if (vm_release_pending_) { vm.mouse_release(); vm_release_pending_ = false; }
    vm.thread_slice();   // R11-08: native script thread runs before the main script in each frame
    const int budget = 600000;
    for (int n = 0; n < budget; ++n) {
        if (vm.blocked()) break;
        if (!vm.step()) break;
        if (vm.blocked()) break;
    }
    vm.run(0);
    const Sv20Stats& vs = vm.stats();
    if (vs.halted && !vm_halt_logged_) { vm_halt_logged_ = true; log_line("vm runtime halted: " + vs.halt_reason); }
    if (!vm_scene_active_ && vm.text_visible && !vm.cur_text.empty()) vm_scene_active_ = true;
    if (frame_no_ <= 2 || frame_no_ % 600 == 0) {
        log_line("vm runtime frame=" + std::to_string(frame_no_) + " pc=0x" + [&]{ char b[16]; std::snprintf(b, sizeof b, "%x", vs.pc); return std::string(b); }() +
                 " steps=" + std::to_string(vs.steps) + " text_calls=" + std::to_string(vs.text_calls) + " shown=" + std::to_string(vs.text_shown) +
                 " buttons=" + std::to_string(vs.buttons_registered) + " clicked=" + std::to_string(vs.buttons_clicked) +
                 " callbacks=" + std::to_string(vs.callback_points_run) + " blocked=" + std::string(vm.blocked() ? "1" : "0") + " scene=" + std::string(vm_scene_active_ ? "1" : "0"));
    }
    if (vm_scene_active_) {
        surface_.clear(0, 0, 0, 255);
        bool drew = false;
        vm.render_scene(surface_, glyph_, stats_.width, stats_.height, &drew);
        if (!drew && vm.text_visible && !vm.cur_text.empty()) surface_.clear(12, 12, 16, 255);
    } else {
        // Keep the cached title artwork under the VM button/sprites until the title callback fires.
        surface_ = title_base_;
        bool drew = false;
        vm.render_scene(surface_, glyph_, stats_.width, stats_.height, &drew);
    }
}

const std::string& PacEngine::overlay_audit_text() const {
    audit_cache_ = overlay_ ? overlay_->audit_text() : std::string();
    return audit_cache_;
}

bool PacEngine::step(Frame& frame, AudioChunk& audio) {
    audio = AudioChunk{};
    ++frame_no_;
    if (vm_runtime_ && sv20_loaded()) {
        step_vm_runtime();
        if (!exited_) sv20_->mix_audio(audio, 16);  // R9-03: BGM/SE/voice Ogg Vorbis PCM, 16 ms per frame
        if (exited_) { frame = Frame{}; return false; }
        surface_.to_frame(frame);
        return true;
    }
    if (clicked_) {
        clicked_ = false;
        if (!in_gallery_) { in_gallery_ = true; gallery_index_ = 0; }
        else if (!gallery_.empty()) gallery_index_ = (gallery_index_ + 1) % gallery_.size();
        render_resource_gallery();
    }
    if (exited_) { frame = Frame{}; return false; }
    if (in_gallery_) render_resource_gallery();
    surface_.to_frame(frame);
    return true;
}

void PacEngine::input(int key, bool down) {
    if (vm_runtime_) {
        if (key == 0) { if (down) clicked_ = true; else vm_release_pending_ = true; }
        return;
    }
    if (key == 0) {
        if (down && !confirm_down_) clicked_ = true;
        confirm_down_ = down;
    } else if ((key == 2 || key == 3) && down && in_gallery_ && !gallery_.empty()) {
        if (key == 2) gallery_index_ = gallery_index_ ? gallery_index_ - 1 : gallery_.size() - 1;
        else gallery_index_ = (gallery_index_ + 1) % gallery_.size();
        render_resource_gallery();
    } else if (key == 1 && down && in_gallery_) {
        in_gallery_ = false; render_title();
    }
}

void PacEngine::set_pointer(int x, int y) { pointer_x_ = x; pointer_y_ = y; if (sv20_) sv20_->mouse_move(x, y); }

// ============================================================================
// Sv20 script VM + TEXT.DAT table decoder (round 5, t-pac5).
// Reverse engineered from mekurabe.exe (CRYSTALiA/Softpal engine):
//   0x458440  table decrypt routine        -> pac_sv20_decrypt
//   0x431a70  expression token evaluator   -> sv20_get/sv20_set
//   0x452dc0  Sv20 script executor loop    -> Sv20Vm::step
//   0x4320b0  builtin command dispatcher   -> Sv20Vm::Impl::invoke
//   0x402720  command registration table   -> kSv20Builtin (static pops/pushes)
// ============================================================================
namespace {
struct Sv20BuiltinInfo { uint32_t cmd; int16_t pops; int16_t pushes; };
static const Sv20BuiltinInfo kSv20Builtin[] = {
    {0x010001U,0,0}, {0x010002U,0,0}, {0x010003U,0,0}, {0x010004U,0,0}, {0x010005U,0,0}, {0x010006U,0,0},
    {0x010007U,0,0}, {0x010008U,0,0}, {0x010009U,0,0}, {0x01000aU,0,0}, {0x01000bU,0,0}, {0x01000cU,0,0},
    {0x01000dU,0,0}, {0x01000eU,0,0}, {0x01000fU,0,0}, {0x010010U,0,0}, {0x010011U,0,0}, {0x010012U,0,0},
    {0x010013U,0,0}, {0x010014U,0,0}, {0x010015U,0,0}, {0x010016U,0,0}, {0x010017U,0,0}, {0x010018U,2,0},
    {0x010019U,0,0}, {0x01001aU,0,0}, {0x01001bU,0,0}, {0x01001cU,0,0}, {0x01001dU,0,0}, {0x01001eU,1,0},
    {0x01001fU,0,1}, {0x010020U,1,1}, {0x010021U,0,0}, {0x020000U,8,0}, {0x020001U,4,0}, {0x020002U,3,0},
    {0x020003U,1,0}, {0x020004U,1,0}, {0x020005U,1,0}, {0x020006U,0,0}, {0x020007U,5,0}, {0x020008U,0,0},
    {0x020009U,1,0}, {0x02000aU,0,0}, {0x02000bU,2,0}, {0x02000cU,1,0}, {0x02000dU,0,0}, {0x02000eU,2,0},
    {0x02000fU,3,0}, {0x020010U,3,0}, {0x020011U,3,0}, {0x020012U,3,0}, {0x020013U,4,0}, {0x020014U,3,0},
    {0x020015U,0,0}, {0x020016U,4,0}, {0x020017U,1,0}, {0x020018U,0,0}, {0x020019U,5,0}, {0x02001aU,0,0},
    {0x02001bU,0,0}, {0x02001cU,4,0}, {0x02001dU,0,0}, {0x02001eU,1,0}, {0x02001fU,4,0}, {0x020020U,1,0},
    {0x020021U,0,0}, {0x020022U,0,0}, {0x020023U,3,0}, {0x020024U,2,0}, {0x020025U,0,0}, {0x020026U,3,0},
    {0x020027U,2,0}, {0x020028U,0,0}, {0x020029U,1,0}, {0x02002aU,2,0}, {0x02002bU,0,0}, {0x02002cU,0,0},
    {0x02002dU,0,0}, {0x02002eU,0,0}, {0x02002fU,3,0}, {0x020030U,1,0}, {0x020031U,1,0}, {0x020032U,3,0},
    {0x030002U,4,0}, {0x030003U,5,0}, {0x030004U,2,0}, {0x030005U,1,0}, {0x030006U,2,0}, {0x030007U,1,0},
    {0x030008U,2,0}, {0x030009U,3,0}, {0x03000bU,2,0}, {0x03000cU,2,0}, {0x03000dU,3,0}, {0x03000eU,4,0},
    {0x03000fU,3,0}, {0x030010U,2,0}, {0x030011U,2,0}, {0x030012U,4,0}, {0x030013U,5,0}, {0x030014U,4,0},
    {0x030015U,1,0}, {0x030016U,5,0}, {0x030017U,1,0}, {0x030018U,5,0}, {0x030019U,4,0}, {0x03001aU,1,0},
    {0x03001bU,2,0}, {0x03001cU,4,0}, {0x03001dU,1,0}, {0x03001eU,1,0}, {0x03001fU,9,0}, {0x030020U,6,0},
    {0x030021U,1,0}, {0x030022U,2,0}, {0x030023U,1,0}, {0x030024U,1,0}, {0x030025U,2,0}, {0x030026U,9,0},
    {0x030027U,4,0}, {0x030028U,6,0}, {0x030029U,3,0}, {0x03002aU,1,0}, {0x03002bU,1,0}, {0x03002cU,1,0},
    {0x03002dU,1,0}, {0x03002eU,1,0}, {0x03002fU,1,0}, {0x030030U,1,0}, {0x030031U,5,0}, {0x030032U,4,0},
    {0x030033U,1,0}, {0x030034U,3,0}, {0x030035U,2,0}, {0x030036U,1,0}, {0x030037U,9,0}, {0x030038U,9,0},
    {0x030039U,3,0}, {0x03003aU,5,0}, {0x03003bU,2,0}, {0x03003cU,2,0}, {0x03003dU,0,0}, {0x03003eU,3,0},
    {0x03003fU,6,0}, {0x030040U,3,0}, {0x030041U,4,0}, {0x040000U,7,0}, {0x040001U,2,0}, {0x040002U,0,0},
    {0x040003U,0,0}, {0x040004U,0,0}, {0x040005U,3,0}, {0x040006U,2,0}, {0x040007U,3,0}, {0x040008U,1,0},
    {0x040009U,5,0}, {0x04000aU,3,0}, {0x04000bU,0,0}, {0x04000cU,0,0}, {0x04000dU,1,0}, {0x04000eU,1,0},
    {0x04000fU,1,0}, {0x040010U,1,0}, {0x040011U,2,0}, {0x040012U,0,0}, {0x050000U,3,0}, {0x050001U,3,0},
    {0x050002U,5,0}, {0x050003U,2,0}, {0x050004U,2,0}, {0x050005U,1,0}, {0x050006U,1,0}, {0x050007U,1,0},
    {0x050008U,4,0}, {0x050009U,1,0}, {0x05000aU,2,0}, {0x05000bU,2,0}, {0x05000cU,1,0}, {0x05000dU,1,0},
    {0x05000eU,2,0}, {0x060000U,4,0}, {0x060001U,7,0}, {0x060002U,0,0}, {0x060003U,0,0}, {0x060004U,0,0},
    {0x060005U,2,0}, {0x060006U,3,0}, {0x060007U,1,0}, {0x060008U,0,0}, {0x060009U,0,0}, {0x06000aU,0,0},
    {0x070000U,0,0}, {0x070001U,0,0}, {0x070002U,0,0}, {0x070003U,1,0}, {0x070004U,0,0}, {0x070005U,0,0},
    {0x070006U,0,0}, {0x070007U,0,0}, {0x070008U,0,0}, {0x070009U,0,0}, {0x07000aU,0,0}, {0x07000bU,0,0},
    {0x07000cU,0,0}, {0x080000U,3,0}, {0x080001U,1,0}, {0x080003U,7,0}, {0x080004U,2,0}, {0x080005U,2,0},
    {0x080006U,4,0}, {0x080007U,6,0}, {0x080008U,2,0}, {0x080009U,5,0}, {0x08000aU,5,0}, {0x08000bU,2,0},
    {0x08000cU,2,0}, {0x08000dU,3,0}, {0x08000eU,4,0}, {0x08000fU,3,0}, {0x080010U,3,0}, {0x080011U,1,0},
    {0x080012U,3,0}, {0x080013U,2,0}, {0x080014U,1,0}, {0x080015U,4,0}, {0x080016U,2,0}, {0x080017U,1,0},
    {0x080018U,2,0}, {0x080019U,1,0}, {0x08001aU,1,0}, {0x08001bU,9,0}, {0x08001cU,3,0}, {0x08001dU,4,0},
    {0x08001eU,2,0}, {0x08001fU,3,0}, {0x080020U,2,0}, {0x080021U,2,0}, {0x080022U,2,0}, {0x080023U,2,0},
    {0x080024U,1,0}, {0x080025U,2,0}, {0x080026U,2,0}, {0x080027U,2,0}, {0x080028U,3,0}, {0x080029U,13,0},
    {0x08002aU,1,0}, {0x090000U,1,0}, {0x090001U,0,0}, {0x090002U,1,0}, {0x090003U,0,0}, {0x090004U,1,0},
    {0x090005U,0,0}, {0x090006U,1,0}, {0x090007U,1,0}, {0x090008U,1,0}, {0x090009U,0,0}, {0x09000aU,0,0},
    {0x09000bU,0,0}, {0x09000cU,2,0}, {0x09000dU,3,0}, {0x09000eU,0,0}, {0x09000fU,1,0}, {0x090010U,0,0},
    {0x090011U,1,0}, {0x090012U,2,0}, {0x090013U,2,0}, {0x090014U,1,0}, {0x090015U,0,0}, {0x090016U,0,0},
    {0x090017U,1,0}, {0x090018U,1,0}, {0x090019U,0,0}, {0x09001aU,0,0}, {0x09001bU,1,0}, {0x09001cU,0,0},
    {0x09001dU,0,0}, {0x09001eU,1,0}, {0x09001fU,0,0}, {0x090020U,0,0}, {0x090021U,0,0}, {0x090022U,0,0},
    {0x090023U,0,0}, {0x090024U,2,0}, {0x090025U,1,0}, {0x090026U,1,0}, {0x090027U,0,0}, {0x090028U,0,0},
    {0x090029U,2,0}, {0x09002aU,2,0}, {0x09002bU,1,0}, {0x09002cU,1,0}, {0x09002dU,1,0}, {0x09002eU,1,0},
    {0x09002fU,0,0}, {0x090030U,3,0}, {0x090031U,1,0}, {0x090032U,0,0}, {0x090033U,1,0}, {0x090034U,0,0},
    {0x090035U,0,0}, {0x090036U,1,0}, {0x090037U,1,0}, {0x090038U,0,0}, {0x090039U,1,0}, {0x09003aU,0,0},
    {0x09003bU,0,0}, {0x09003cU,0,0}, {0x09003dU,1,0}, {0x0a0000U,1,0}, {0x0a0001U,1,0}, {0x0a0002U,1,0},
    {0x0a0003U,4,0}, {0x0a0004U,2,0}, {0x0a0005U,4,0}, {0x0a0006U,4,0}, {0x0a0007U,1,0}, {0x0a0008U,5,0},
    {0x0a0009U,1,0}, {0x0a000aU,2,0}, {0x0a000bU,1,0}, {0x0a000cU,1,0}, {0x0a000dU,5,0}, {0x0a000eU,5,0},
    {0x0a000fU,2,0}, {0x0a0010U,4,0}, {0x0a0011U,0,0}, {0x0a0015U,0,0}, {0x0a0016U,0,0}, {0x0a0017U,1,0},
    {0x0a0018U,1,0}, {0x0a0019U,0,0}, {0x0a001aU,1,0}, {0x0a001bU,2,0}, {0x0a001cU,1,0}, {0x0a001dU,2,0},
    {0x0a001eU,2,0}, {0x0a001fU,1,0}, {0x0a0020U,2,0}, {0x0a0021U,1,0}, {0x0a0022U,0,0}, {0x0a0023U,0,0},
    {0x0a0024U,1,0}, {0x0a0025U,0,0}, {0x0a0026U,0,0}, {0x0a0027U,0,0}, {0x0a0028U,2,0}, {0x0b0000U,2,0},
    {0x0b0001U,8,5}, {0x0b0002U,1,0}, {0x0b0003U,1,0}, {0x0b0004U,1,0}, {0x0b0005U,1,0}, {0x0b0006U,2,0},
    {0x0b0007U,1,0}, {0x0b0008U,0,0}, {0x0b0009U,0,0}, {0x0b000aU,0,0}, {0x0b000bU,1,0}, {0x0c0000U,3,0},
    {0x0c0001U,1,0}, {0x0c0002U,2,0}, {0x0d0000U,4,0}, {0x0d0001U,2,0}, {0x0d0002U,0,0}, {0x0d0003U,0,0},
    {0x0d0004U,4,0}, {0x0d0005U,3,0}, {0x0d0006U,1,0}, {0x0d0007U,1,0}, {0x0d0008U,4,0}, {0x0d0009U,2,0},
    {0x0d000aU,2,0}, {0x0d000bU,1,0}, {0x0d000cU,3,0}, {0x0d000dU,1,0}, {0x0d000eU,1,0}, {0x0d000fU,1,0},
    {0x0d0010U,4,0}, {0x0d0011U,0,0}, {0x0d0012U,1,0}, {0x0d0013U,3,0}, {0x0d0014U,1,0}, {0x0d0015U,1,0},
    {0x0d0016U,0,0}, {0x0d0017U,2,0}, {0x0d0018U,1,0}, {0x0d0019U,4,0}, {0x0d001aU,1,0}, {0x0d001bU,1,0},
    {0x0d001cU,0,0}, {0x0e0000U,9,0}, {0x0e0001U,0,0}, {0x0e0002U,0,0}, {0x0e0003U,0,0}, {0x0e0004U,1,0},
    {0x0e0005U,0,0}, {0x0e0006U,0,0}, {0x0e0007U,0,0}, {0x0e0008U,0,0}, {0x0e0009U,0,0}, {0x0e000aU,4,0},
    {0x0e000bU,0,0}, {0x0e000cU,1,0}, {0x0e000dU,2,0}, {0x0e000eU,0,0}, {0x0e000fU,3,0}, {0x0e0010U,0,0},
    {0x0e0011U,1,0}, {0x0e0012U,1,0}, {0x0e0013U,0,0}, {0x0e0014U,4,0}, {0x0e0015U,0,0}, {0x0e0016U,5,0},
    {0x0e0017U,0,0}, {0x0e0018U,3,0}, {0x0e0019U,2,0}, {0x0f0000U,1,0}, {0x0f0001U,0,0}, {0x0f0002U,2,0},
    {0x0f0003U,0,0}, {0x0f0004U,2,0}, {0x0f0005U,1,0}, {0x0f0006U,0,0}, {0x0f0007U,0,0}, {0x0f0008U,0,0},
    {0x0f0009U,1,0}, {0x0f000aU,0,0}, {0x0f000bU,1,0}, {0x0f000cU,0,0}, {0x0f000dU,0,0}, {0x100000U,2,0},
    {0x100001U,4,0}, {0x100002U,4,0}, {0x100003U,4,0}, {0x100004U,4,0}, {0x100005U,4,0}, {0x110000U,2,0},
    {0x110001U,2,0}, {0x110002U,2,0}, {0x110003U,1,0}, {0x110004U,1,0}, {0x110005U,6,0}, {0x110006U,5,0},
    {0x110007U,5,0}, {0x110008U,4,0}, {0x110009U,2,0}, {0x11000aU,6,0}, {0x11000bU,4,0}, {0x11000cU,0,0},
    {0x11000dU,0,0}, {0x11000eU,6,0}, {0x11000fU,6,0}, {0x110010U,5,0}, {0x110011U,6,0}, {0x110012U,5,0},
    {0x110013U,7,0}, {0x110014U,5,0}, {0x110015U,7,0}, {0x110017U,1,0}, {0x110018U,0,0}, {0x110019U,1,0},
    {0x11001aU,1,0}, {0x11001bU,1,0}, {0x11001cU,0,0}, {0x11001dU,6,0}, {0x11001eU,1,0}, {0x11001fU,1,0},
    {0x110020U,1,0}, {0x110021U,1,0}, {0x110022U,1,0}, {0x110023U,1,0}, {0x110024U,1,0}, {0x120001U,0,0},
    {0x120002U,0,0}, {0x120003U,0,0}, {0x120004U,1,0}, {0x120005U,3,0}, {0x120006U,0,0}, {0x120007U,3,0},
    {0x120008U,0,0}, {0x120009U,3,0}, {0x12000aU,1,0}, {0x12000bU,0,0}, {0x12000cU,1,0}, {0x12000dU,1,0},
    {0x12000eU,1,0}, {0x12000fU,0,0}, {0x120010U,1,0}, {0x120011U,0,0}, {0x120012U,3,0}, {0x120013U,0,0},
    {0x120014U,0,0}, {0x120015U,0,0}, {0x120016U,7,0}, {0x120017U,0,0}, {0x120018U,0,0}, {0x120019U,0,0},
    {0x12001aU,0,0}, {0x12001bU,0,0}, {0x12001cU,0,0}, {0x12001dU,0,0}, {0x12001eU,1,0}, {0x12001fU,3,0},
    {0x120020U,1,0}, {0x120021U,3,0}, {0x120022U,3,0}, {0x120023U,1,0}, {0x120024U,5,0}, {0x120025U,4,0},
    {0x120026U,4,0}, {0x120027U,4,0}, {0x120028U,1,0}, {0x120029U,0,0}, {0x12002aU,0,0}, {0x12002bU,1,0},
    {0x12002cU,4,0}, {0x12002dU,1,0}, {0x12002eU,2,0}, {0x12002fU,0,0}, {0x120030U,1,0}, {0x120031U,1,0},
    {0x120032U,1,0}, {0x120033U,1,0}, {0x120034U,2,0}, {0x120035U,0,0}, {0x120036U,0,0}, {0x120037U,2,0},
    {0x120038U,1,0}, {0x120039U,2,0}, {0x12003aU,3,0}, {0x12003bU,1,0}, {0x12003cU,1,0}, {0x12003dU,4,0},
    {0x12003eU,1,0}, {0x12003fU,2,0}, {0x120040U,0,0}, {0x120041U,0,0}, {0x120042U,3,0}, {0x120043U,1,0},
    {0x120044U,2,0}, {0x120045U,0,0}, {0x120046U,1,0}, {0x120047U,0,0}, {0x120048U,2,0}, {0x120049U,1,0},
    {0x12004aU,0,0}, {0x12004bU,0,0}, {0x12004cU,0,0}, {0x12004dU,0,0}, {0x12004eU,0,0}, {0x12004fU,1,0},
    {0x120050U,3,0}, {0x120051U,1,0}, {0x120052U,2,0}, {0x120053U,3,0}, {0x120054U,0,0}, {0x120055U,0,0},
    {0x120056U,3,0}, {0x120057U,0,0}, {0x120058U,0,0}, {0x120059U,0,0}, {0x12005aU,8,0}, {0x12005bU,1,0},
    {0x12005cU,0,0}, {0x12005dU,0,0}, {0x12005eU,0,0}, {0x12005fU,0,0}, {0x120060U,0,0}, {0x120061U,2,0},
    {0x120062U,2,0}, {0x120063U,1,0}, {0x120064U,2,0}, {0x120065U,0,0}, {0x120066U,0,0}, {0x120067U,2,0},
    {0x120068U,1,0}, {0x120069U,1,0}, {0x12006aU,1,0}, {0x12006bU,1,0}, {0x12006cU,0,0}, {0x12006dU,0,0},
    {0x12006eU,0,0}, {0x12006fU,0,0}, {0x120070U,1,0}, {0x120071U,1,0}, {0x120072U,1,0}, {0x120073U,0,0},
    {0x120074U,0,0}, {0x120075U,0,0}, {0x120076U,0,0}, {0x130000U,1,0}, {0x130001U,2,0}, {0x130002U,1,0},
    {0x130003U,4,0}, {0x140000U,2,0}, {0x140001U,1,0}, {0x140002U,1,0}, {0x140003U,1,0}, {0x140004U,1,0},
    {0x140005U,1,0}, {0x140006U,1,0}, {0x140007U,1,0}, {0x140008U,2,0}, {0x140009U,1,0}, {0x14000aU,2,0},
    {0x14000bU,2,0}, {0x150000U,1,0}, {0x150001U,0,0}, {0x150002U,1,0}, {0x150003U,0,0}, {0x150004U,0,0},
    {0x160000U,3,0}, {0x160001U,0,0}, {0x160002U,0,0}, {0x170000U,1,0}, {0x170001U,0,0}, {0x170002U,1,0},
};
const Sv20BuiltinInfo* sv20_builtin_info(uint32_t cmd) {
    static const std::unordered_map<uint32_t, Sv20BuiltinInfo> map = [] {
        std::unordered_map<uint32_t, Sv20BuiltinInfo> m;
        for (const auto& e : kSv20Builtin) m.emplace(e.cmd, e);
        return m;
    }();
    auto it = map.find(cmd);
    return it == map.end() ? nullptr : &it->second;
}
uint32_t sv20_rd32(const std::vector<uint8_t>& b, size_t p) {
    uint32_t v = 0;
    if (p + 4 <= b.size()) std::memcpy(&v, b.data() + p, 4);
    return v;
}
std::string sv20_utf8_from_encoding(const std::vector<uint8_t>& b, size_t p, size_t n, TextEncoding enc, bool* ok) {
    std::string out;
    if (ok) *ok = true;
    if (enc == TextEncoding::Utf8) { out.assign((const char*)b.data() + p, n); return out; }
    if (decode_text_strict(b.data() + p, n, enc, out, nullptr)) return out;
    if (ok) *ok = false;
    out.clear(); return out;
}
}  // namespace

void pac_sv20_decrypt(uint8_t* data, size_t size) {
    const size_t n = size & ~(size_t)3;
    unsigned cl = 4;
    for (size_t i = 0; i < n; i += 4) {
        const unsigned r = cl & 7u;
        if (r) { const uint8_t b = data[i]; data[i] = (uint8_t)((b << r) | (b >> (8 - r))); }
        uint32_t dw; std::memcpy(&dw, data + i, 4);
        dw ^= 0xf7d5859dU;
        std::memcpy(data + i, &dw, 4);
        ++cl;
    }
}

struct Sv20Vm::Impl {
    // ---- static script data ----
    std::vector<uint8_t> S;                 // Script.src (raw)
    std::vector<uint8_t> memd;              // Mem.dat decrypted
    uint32_t point_count = 0;
    // ---- VM state ----
    uint32_t pc = 0x31c;
    std::vector<uint32_t> vars;             // token 0x4xxxxxxx  (engine+0x32da4)
    std::vector<uint32_t> stk;              // value stack      (engine+0x32ca4)
    std::vector<uint32_t> mem;              // temp memory      (M5 region, 0x5xxxxxxx)
    std::vector<uint32_t> argstk;           // packed arg stack (0x8xxxxxxx, pack_args/drop_args)
    std::vector<uint32_t> a1, a2;           // user_mem (0x1xxxxxxx) / system_mem (0x2xxxxxxx)
    uint32_t mbase = 0;                     // argument base    (0x9xxxxxxx "MBASE")
    uint32_t midx = 0;                      // engine+0x391a4
    uint32_t temp = 0;                      // engine+0x32ca0
    uint32_t param = 0;                     // engine+0x399c0
    std::vector<uint32_t> frames;
    uint32_t tick = 0;
    uint32_t keys_on = 0, keys_push = 0, keys_pull = 0;
    // R11-08: asynchronous virtual-key state for get_async_key(vk) (bit = Windows VK code, 0..31).
    uint32_t async_on = 0, async_push = 0;
    uint32_t wait_sync_begin_ms = 0, wait_sync_release_ms = 0;
    std::vector<uint32_t> wait_time_stack;
    std::vector<uint32_t> pending_callbacks;
    // ---- R11-08 native script thread (category 0x15: create_thread/exit_thread/suspend_thread/get_thread) ----
    // One lightweight scheduler slot with its own vars/stack/arg-stack/MBASE/call frames; user_mem,
    // system_mem, temp memory, buttons and the clock are shared with the main script.
    struct ThreadCtx {
        bool running = false;
        int last_id = 0, target_point = 0;
        uint32_t pc = 0;
        std::vector<uint32_t> vars, stk, argstk, frames;
        uint32_t mbase = 0, param = 0;
        int wait_kind = 0;        // 0 none, 1 frame, 2 time, 3 click, 4 click-or-time
        int wait_frames = 0;
        uint32_t wait_until = 0;
    };
    ThreadCtx th;
    bool in_thread = false;
    int thread_wait_req = 0;      // requested by an extcall while in_thread: 1 frame, 2 time, 3 click, 4 click-or-time
    uint32_t thread_wait_arg = 0;
    int thread_slices = 0, thread_steps = 0, thread_exits = 0;
    // ---- R7-06 native runtime state ----
    bool interactive = false;
    bool blocked = false;
    std::string block_reason;
    int mouse_x = -1, mouse_y = -1;
    const std::vector<uint8_t>* file_dec_ = nullptr;
    uint32_t file_stride_ = 32;
    std::function<bool(const std::string&, std::vector<uint8_t>&)> res_loader_;
    std::vector<std::string> dyn_strings;
    int dyn_cursor = 0;
    int n_buttons_clicked = 0, n_callbacks = 0, n_sprites_loaded = 0;
    int n_bgm_plays = 0, n_se_plays = 0, n_voice_plays = 0, n_saves_written = 0, n_saves_read = 0;
    std::vector<std::string>* resource_names_ = nullptr;
    std::vector<std::string>* audio_events_ = nullptr;
    struct BtnState {
        int group = 0, index = 0;
        uint32_t callback = 0;
        std::string name;
        int x = 0, y = 0, w = 0, h = 0;   // w,h = one cell (image width, cell height)
        bool visible = true, enabled = true;
        int alpha = 255, toggle = 0;
        uint64_t seq = 0;
        std::shared_ptr<Image> img;
    };
    std::map<std::pair<int, int>, BtnState> buttons;
    std::map<int, uint32_t> group_push_index;
    std::vector<int> locked_groups;
    uint64_t btn_seq = 0;
    // ---- R11-08 keyboard/mouse shortcut slots (category 0x0c system_btn_set/release/enable) ----
    // Slot -> script point id queued as an interrupt when the slot's input edge arrives (softpal-rs system_buttons).
    struct SysBtn { uint32_t image = 0, state = 0; bool enabled = true; };
    std::map<int, SysBtn> sys_buttons;
    int n_sys_shortcuts = 0;
    struct SpriteState {
        std::shared_ptr<Image> img;
        std::string name;
        int x = 0, y = 0, priority = 0, alpha = 255;
        bool visible = true;
        uint64_t seq = 0;
    };
    std::map<int, SpriteState> sprites;
    uint64_t spr_seq = 0;
    // audio
    std::string bgm_name, last_se_name, last_voice_name;
    // ---- R9-03 PCM audio (Ogg Vorbis decoded through stb_vorbis / decode_ogg) ----
    struct AudioChannel {
        std::string name;
        std::shared_ptr<OggPcm> pcm;
        size_t pos = 0;      // frame cursor
        int volume = 100;    // percent
        bool active = false;
        bool loop = false;
    };
    struct DecodedClip {
        std::shared_ptr<OggPcm> pcm;   // null when decode failed
        bool ok = false;
    };
    std::map<std::string, DecodedClip> pcm_cache;   // upper-case resource name -> decoded PCM
    AudioChannel bgm_ch, bgm_preload, voice_ch;
    std::vector<AudioChannel> se_chs;
    std::array<std::string, 16> se_slot_names;   // R10-09: se_load(name, slot, volume) preload table
    int bgm_volume = 100, se_volume = 100, voice_volume = 100, master_volume = 100;
    bool bgm_muted = false;
    int n_bgm_decoded = 0, n_voice_decoded = 0, n_se_decoded = 0;
    int n_bgm_decode_failed = 0, n_voice_decode_failed = 0, n_se_decode_failed = 0;
    int last_bgm_pcm_frames = 0, last_voice_pcm_frames = 0;
    uint64_t mixed_frames = 0, clipped_samples = 0;
    int mixed_peak = 0;
    static constexpr int kAudioRate = 44100;
    // Loads (and caches) NAME(.OGG) from the overlay and decodes Ogg Vorbis to PCM.
    // is_new is set when this call performed the decode; ok reports whether PCM is available.
    std::shared_ptr<OggPcm> decode_clip(const std::string& raw_name, bool* is_new = nullptr, bool* ok_out = nullptr) {
        if (is_new) *is_new = false;
        if (ok_out) *ok_out = false;
        if (raw_name.empty() || !res_loader_) return nullptr;
        std::string up = raw_name;
        for (char& ch : up) if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
        auto it = pcm_cache.find(up);
        if (it != pcm_cache.end()) { if (ok_out) *ok_out = it->second.ok; return it->second.pcm; }
        std::vector<uint8_t> raw;
        std::vector<std::string> cands;
        const bool has_ext = up.size() >= 4 && up.substr(up.size() - 4) == ".OGG";
        if (has_ext) { cands.push_back(up); }
        else { cands.push_back(up + ".OGG"); cands.push_back(up); }
        bool got = false;
        for (const auto& cd : cands) { if (res_loader_(cd, raw) && !raw.empty()) { got = true; break; } }
        DecodedClip clip;
        if (got && raw.size() >= 4 && std::memcmp(raw.data(), "OggS", 4) == 0) {
            auto pcm = std::make_shared<OggPcm>();
            if (decode_ogg(raw.data(), raw.size(), *pcm) && pcm->sample_rate > 0 && pcm->channels > 0 && pcm->frames() > 0) {
                clip.pcm = std::move(pcm); clip.ok = true;
            }
        }
        pcm_cache[up] = clip;
        if (is_new) *is_new = true;
        if (ok_out) *ok_out = clip.ok;
        return clip.pcm;
    }
    void start_channel(AudioChannel& ch, const std::string& name, bool loop, int volume, int* decoded_ctr, int* failed_ctr) {
        ch = AudioChannel{};
        ch.name = name; ch.loop = loop; ch.volume = volume; ch.pos = 0;
        if (name.empty()) return;
        bool is_new = false, ok = false;
        auto pcm = decode_clip(name, &is_new, &ok);
        if (pcm) {
            ch.pcm = pcm; ch.active = true;
            if (is_new && decoded_ctr) ++*decoded_ctr;
            if (&ch == &bgm_ch) last_bgm_pcm_frames = (int)pcm->frames();
            else if (&ch == &voice_ch) last_voice_pcm_frames = (int)pcm->frames();
        } else if (is_new && failed_ctr) {
            ++*failed_ctr;
        }
    }
    // ---- R9-03 dynamic strings / INI / file tables (Sv20 category 0x12) ----
    struct OpenFile {
        std::string name;
        std::vector<uint8_t> bytes;
        bool table = false;                    // parsed as CSV table (entries are 32-bit words)
        std::vector<int32_t> entries;
        std::map<uint32_t, std::string> strings;
        size_t cursor = 0;                     // byte cursor (raw mode)
        size_t table_cursor = 0;               // byte cursor inside the 32-bit entry table
    };
    std::vector<OpenFile> open_files;          // handle = index + 1
    std::map<std::string, std::map<std::string, std::string>> ini_data;  // section -> key -> raw value
    bool ini_loaded = false;
    int n_openfile_ok = 0, n_openfile_fail = 0, n_readfile_calls = 0;
    static bool is_dyn_str(uint32_t v) { return (v & 0xf0000000u) == 0x10000000u; }
    static std::string lower_ascii_str(std::string s) { for (char& c : s) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a'); return s; }
    void ensure_dyn(uint32_t slot) { if (dyn_strings.size() <= slot) dyn_strings.resize((size_t)slot + 1); }
    uint32_t alloc_dyn_str(const std::string& v) {
        const size_t slot = dyn_strings.size();
        dyn_strings.push_back(v);
        return 0x10000000u | (uint32_t)slot;
    }
    bool dyn_get(uint32_t v, std::string* out) const {
        if (!is_dyn_str(v)) return false;
        const uint32_t slot = v & 0x0fffffffu;
        if (out) *out = slot < dyn_strings.size() ? dyn_strings[slot] : std::string();
        return true;
    }
    // Script string: dynamic-string handle, 0x0FFFFFFF = empty, otherwise a Text.dat record.
    std::string resolve_str(uint32_t v) {
        if (v == 0x0fffffffu) return std::string();
        std::string d;
        if (dyn_get(v, &d)) return d;
        std::string t = resolve_text_value(v);
        if (!t.empty()) return t;
        return resolve_resource_name(v);
    }
    // Resource string: dynamic-string handle, 0x0FFFFFFF = empty, otherwise a File.dat slot.
    std::string resolve_res_str(uint32_t v) {
        if (v == 0x0fffffffu) return std::string();
        std::string d;
        if (dyn_get(v, &d)) return d;
        std::string r = resolve_resource_name(v);
        if (!r.empty()) return r;
        return resolve_text_value(v);
    }
    void load_ini_once() {
        if (ini_loaded) return;
        ini_loaded = true;
        if (!res_loader_) return;
        std::vector<uint8_t> raw;
        if (!res_loader_("SYSTEM.INI", raw) || raw.empty()) {
            for (const char* alt : {"system.ini", "System.ini"}) if (res_loader_(alt, raw) && !raw.empty()) break;
        }
        if (raw.empty()) return;
        std::string text((const char*)raw.data(), raw.size()), section;
        size_t pos = 0;
        while (pos <= text.size()) {
            const size_t nl = text.find('\n', pos);
            std::string line = text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
            pos = nl == std::string::npos ? text.size() + 1 : nl + 1;
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
            size_t b = 0; while (b < line.size() && (line[b] == ' ' || line[b] == '\t')) ++b;
            line = line.substr(b);
            if (line.empty() || line[0] == ';' || line[0] == '#' || line[0] == '\xEF' || line[0] == '\xFF' || line[0] == '\xFE') continue;
            if (line.front() == '[') { const size_t e = line.find(']'); if (e != std::string::npos) section = lower_ascii_str(line.substr(1, e - 1)); continue; }
            const size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string key = lower_ascii_str(line.substr(0, eq));
            std::string val = line.substr(eq + 1);
            while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) key.pop_back();
            size_t vb = 0; while (vb < val.size() && (val[vb] == ' ' || val[vb] == '\t')) ++vb;
            val = val.substr(vb);
            if (val.size() >= 2 && val.front() == '"' && val.back() == '"') val = val.substr(1, val.size() - 2);
            if (!key.empty()) ini_data[section][key] = val;
        }
    }
    bool ini_lookup(const std::string& section, const std::string& key, std::string* out) {
        load_ini_once();
        auto s = ini_data.find(lower_ascii_str(section));
        if (s == ini_data.end()) return false;
        auto k = s->second.find(lower_ascii_str(key));
        if (k == s->second.end()) return false;
        if (out) *out = k->second;
        return true;
    }
    // CSV/table parse (behavior: strip // comments and whitespace outside quotes; comma/newline split;
    // quoted token -> 0x80000000|string_offset entry; numeric -> int).
    static void parse_table(OpenFile& f) {
        std::string text((const char*)f.bytes.data(), f.bytes.size());
        std::string compact; compact.reserve(text.size());
        bool inq = false;
        for (size_t i = 0; i < text.size(); ++i) {
            const char ch = text[i];
            if (!inq && ch == '/' && i + 1 < text.size() && text[i + 1] == '/') {
                while (i < text.size() && text[i] != '\n') ++i;
                if (i < text.size()) compact.push_back('\n');
                continue;
            }
            if (ch == '"') { inq = !inq; compact.push_back(ch); continue; }
            if (!inq && (ch == ' ' || ch == '\t' || ch == '\r')) continue;
            compact.push_back(ch);
        }
        std::vector<std::string> tokens; std::string cur; inq = false;
        for (size_t i = 0; i < compact.size(); ++i) {
            const char ch = compact[i];
            if (ch == '"') {
                cur.push_back(ch);
                if (inq && i + 1 < compact.size() && compact[i + 1] == '"') { cur.push_back('"'); ++i; }
                else inq = !inq;
                continue;
            }
            if (!inq && (ch == ',' || ch == '\n')) { tokens.push_back(cur); cur.clear(); continue; }
            cur.push_back(ch);
        }
        if (!cur.empty()) tokens.push_back(cur);
        int32_t string_offset = 0;
        for (auto tok : tokens) {
            auto trim = [](std::string& s) { size_t b = 0, e = s.size(); while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r')) ++b; while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r')) --e; s = s.substr(b, e - b); };
            trim(tok);
            if (tok.empty()) continue;
            if (tok.size() >= 2 && tok.front() == '"' && tok.back() == '"') {
                std::string value = tok.substr(1, tok.size() - 2);
                std::string un; for (size_t i = 0; i < value.size(); ++i) { if (value[i] == '"' && i + 1 < value.size() && value[i + 1] == '"') { un.push_back('"'); ++i; } else un.push_back(value[i]); }
                f.entries.push_back((int32_t)(0x80000000u + (uint32_t)string_offset));
                f.strings[(uint32_t)string_offset] = un;
                string_offset = (int32_t)((uint32_t)string_offset + 2u + std::min<uint32_t>((uint32_t)un.size(), 0x7fffffffu));
            } else {
                int32_t v = 0;
                if (tok.size() > 2 && tok[0] == '0' && (tok[1] == 'x' || tok[1] == 'X')) v = (int32_t)std::strtoul(tok.c_str() + 2, nullptr, 16);
                else v = (int32_t)std::strtol(tok.c_str(), nullptr, 10);
                f.entries.push_back(v);
            }
        }
        f.table = true; f.table_cursor = 0;
    }
    // external config (game_config)
    const VgemuConfig* vcfg_ = nullptr;
    bool config_encoding_used_ = false;
    // save
    std::string save_dir;
    std::vector<uint8_t> last_save_snapshot;
    uint32_t save_title_value = 0;
    static void put32(std::vector<uint8_t>& b, uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back((uint8_t)(v >> (8 * i))); }
    static bool get32(const std::vector<uint8_t>& b, size_t& p, uint32_t& v) { if (p + 4 > b.size()) return false; v = 0; for (int i = 0; i < 4; ++i) v |= (uint32_t)b[p + i] << (8 * i); p += 4; return true; }
    bool serialize_save(std::vector<uint8_t>& out) const {
        out.clear();
        const char magic[12] = {'V','G','E','M','U','S','A','V','1',0,0,0};
        out.insert(out.end(), magic, magic + 12);
        put32(out, pc); put32(out, tick); put32(out, mbase); put32(out, temp); put32(out, param); put32(out, (uint32_t)mbase);
        put32(out, last_text_value); put32(out, last_name_value); put32(out, save_title_value);
        auto put_vec = [&](const std::vector<uint32_t>& v) { put32(out, (uint32_t)v.size()); for (uint32_t x : v) put32(out, x); };
        put_vec(vars); put_vec(stk); put_vec(argstk); put_vec(frames); put_vec(mem); put_vec(a1); put_vec(a2);
        put32(out, (uint32_t)memd.size()); out.insert(out.end(), memd.begin(), memd.end());
        return true;
    }
    bool restore_save(const std::vector<uint8_t>& in) {
        if (in.size() < 12 || std::memcmp(in.data(), "VGEMUSAV1", 9) != 0) return false;
        size_t p = 12; uint32_t vals[9];
        for (int i = 0; i < 9; ++i) if (!get32(in, p, vals[i])) return false;
        if (p + 16 > in.size()) return false;
        auto get_vec = [&](std::vector<uint32_t>& v) -> bool {
            uint32_t n = 0; if (!get32(in, p, n) || n > (1u << 22)) return false;
            if (p + (size_t)n * 4 > in.size()) return false;
            v.resize(n); for (uint32_t i = 0; i < n; ++i) get32(in, p, v[i]); return true;
        };
        Impl fresh = *this;  // shallow copy of untouched state (pointers preserved)
        fresh.vars.assign(65536, 0); fresh.mem.assign(1u << 20, 0); fresh.a1.assign(1u << 20, 0); fresh.a2.assign(1u << 20, 0);
        fresh.stk.clear(); fresh.argstk.clear(); fresh.frames.clear();
        if (!get_vec(fresh.vars) || !get_vec(fresh.stk) || !get_vec(fresh.argstk) || !get_vec(fresh.frames) || !get_vec(fresh.mem) || !get_vec(fresh.a1) || !get_vec(fresh.a2)) return false;
        uint32_t md = 0; if (!get32(in, p, md) || md > 64u * 1024u * 1024u || p + md > in.size()) return false;
        fresh.memd.assign(in.begin() + p, in.begin() + p + md);
        fresh.pc = vals[0]; fresh.tick = vals[1]; fresh.mbase = vals[2]; fresh.temp = vals[3]; fresh.param = vals[4];
        fresh.last_text_value = vals[6]; fresh.last_name_value = vals[7]; fresh.save_title_value = vals[8];
        fresh.blocked = false; fresh.block_reason.clear();
        // Keep pointer bindings of the live object.
        auto rn = resource_names_; auto ae = audio_events_; auto fd = file_dec_; auto rl = res_loader_;
        *this = fresh;
        resource_names_ = rn; audio_events_ = ae; file_dec_ = fd; res_loader_ = rl;
        // Re-point the Sv20Vm-owned logs through reset-side pointers:
        resource_names_ = rn; audio_events_ = ae;
        return true;
    }
    bool save_slot_file(const std::string& dir, int slot) {
        std::string name = slot == -1 ? "continue.dat" : ("save" + [&]{ char b[16]; std::snprintf(b, sizeof b, "%03d", slot); return std::string(b); }() + ".dat");
        // Native-compatible prefix header (0x224 bytes) + VGEmu snapshot trailer.
        std::vector<uint8_t> blob; serialize_save(blob);
        std::vector<uint8_t> out(0x224, 0);
        std::string title = save_title_value && texts_ && save_title_value < texts_->size() ? (*texts_)[save_title_value] : std::string("VGEmu PAC save");
        if (cur_text_ && !cur_text_->empty()) title = ((!cur_name_ || cur_name_->empty()) ? std::string() : *cur_name_ + " ") + *cur_text_;
        if (title.size() > 0x1ff) title.resize(0x1ff);
        std::memcpy(out.data() + 8, title.data(), title.size());
        const int w = 128, h = 72;
        auto wi = [&](int off, int32_t v) { std::memcpy(out.data() + off, &v, 4); };
        wi(0x208, 0); wi(0x20c, (int32_t)pc); wi(0x210, -1); wi(0x214, w); wi(0x218, h); wi(0x21c, 0); wi(0x220, 1);
        out.insert(out.end(), blob.begin(), blob.end());
        bool ok = false;
        const std::string path = dir + "/" + name;
#ifdef _WIN32
        FILE* fp = open_file_utf8(path, "wb");
        if (!fp) { std::string err; for (char& c : err) (void)c; fp = std::fopen(path.c_str(), "wb"); }
#else
        FILE* fp = std::fopen(path.c_str(), "wb");
#endif
        if (fp) { ok = std::fwrite(out.data(), 1, out.size(), fp) == out.size(); std::fclose(fp); }
        if (ok) { ++n_saves_written; last_save_snapshot = blob; write_system_and_config(dir); write_history_file(dir); }
        return ok;
    }
    bool load_slot_file(const std::string& dir, int slot) {
        std::string name = slot == -1 ? "continue.dat" : ("save" + [&]{ char b[16]; std::snprintf(b, sizeof b, "%03d", slot); return std::string(b); }() + ".dat");
        const std::string path = dir + "/" + name;
        std::vector<uint8_t> raw;
#ifdef _WIN32
        std::FILE* fp = open_file_utf8(path, "rb");
        if (fp) { std::fseek(fp, 0, SEEK_END); long sz = std::ftell(fp); std::fseek(fp, 0, SEEK_SET); if (sz > 0 && sz < 128 * 1024 * 1024) { raw.resize((size_t)sz); if (std::fread(raw.data(), 1, raw.size(), fp) != raw.size()) raw.clear(); } std::fclose(fp); }
#endif
        if (raw.empty()) return false;
        // Our own trailer follows the native 0x224-byte prefix.
        if (raw.size() > 0x224 + 12 && std::memcmp(raw.data() + 0x224, "VGEMUSAV1", 9) == 0) {
            std::vector<uint8_t> blob(raw.begin() + 0x224, raw.end());
            if (restore_save(blob)) { ++n_saves_read; return true; }
        }
        // Native save without VGEmu trailer: count as readable, header-only.
        ++n_saves_read; last_save_snapshot = raw;
        return false;
    }
    void write_system_and_config(const std::string& dir) {
        // config.dat: 9 little-endian i32 (observed: 0,0,1280,720,17435,0,1,2,1)
        {
            std::vector<uint8_t> cfg(36, 0);
            auto wi = [&](int idx, int32_t v) { std::memcpy(cfg.data() + idx * 4, &v, 4); };
            wi(2, 1280); wi(3, 720); wi(4, 17435); wi(6, 1); wi(7, 2); wi(8, 1);
            const std::string path = dir + "/config.dat";
#ifdef _WIN32
            FILE* fp = open_file_utf8(path, "wb");
            if (!fp) fp = std::fopen(path.c_str(), "wb");
#else
            FILE* fp = std::fopen(path.c_str(), "wb");
#endif
            if (fp) { std::fwrite(cfg.data(), 1, cfg.size(), fp); std::fclose(fp); }
        }
        // system.dat: minimal system payload ("VGEMUSYS1" + tick + version + zeros to 14,569 bytes native sample size)
        {
            std::vector<uint8_t> sys(14569, 0);
            const char magic[9] = "VGEMUSYS";
            std::memcpy(sys.data(), magic, 8); sys[8] = '1';
            std::memcpy(sys.data() + 9, &tick, 4);
            const std::string path = dir + "/system.dat";
#ifdef _WIN32
            FILE* fp = open_file_utf8(path, "wb");
            if (!fp) fp = std::fopen(path.c_str(), "wb");
#else
            FILE* fp = std::fopen(path.c_str(), "wb");
#endif
            if (fp) { std::fwrite(sys.data(), 1, sys.size(), fp); std::fclose(fp); }
        }
    }
    void write_history_file(const std::string& dir) {
        // hist00000001.dat: minimal UTF-8 dialogue log records (VGEmu container; native stride differs).
        std::string body;
        if (dialogue_log_) for (const auto& l : *dialogue_log_) { body += l; body += '\n'; }
        const std::string path = dir + "/hist00000001.dat";
#ifdef _WIN32
        FILE* fp = open_file_utf8(path, "wb");
        if (!fp) fp = std::fopen(path.c_str(), "wb");
#else
        FILE* fp = std::fopen(path.c_str(), "wb");
#endif
        if (fp) { std::fwrite(body.data(), 1, body.size(), fp); std::fclose(fp); }
    }

    bool group_locked(int g) const { return std::find(locked_groups.begin(), locked_groups.end(), g) != locked_groups.end(); }
    bool any_group_locked(int g) const { return g < 0 ? !locked_groups.empty() : group_locked(g); }

    std::string resolve_resource_name(uint32_t v) const {
        if (v == 0x0fffffffu) return std::string();
        if ((v & 0xf0000000u) == 0x10000000u) {
            const uint32_t slot = v & 0xffffu;
            if (slot < dyn_strings.size()) return dyn_strings[slot];
            return std::string();
        }
        if (!file_dec_ || !file_stride_) return std::string();
        const size_t off = (size_t)v * (size_t)file_stride_;
        if (off >= file_dec_->size()) return std::string();
        std::string s;
        for (size_t i = off; i < file_dec_->size() && i < off + file_stride_ && (*file_dec_)[i]; ++i) {
            const char c = (char)(*file_dec_)[i];
            if (c == '*' || (unsigned char)c < 0x20) break;
            s += c;
        }
        return s;
    }
    std::shared_ptr<Image> load_image_named(const std::string& name, PacImageInfo* meta_out = nullptr) {
        if (!res_loader_ || name.empty()) return nullptr;
        if (name[0] == '#' || (name.rfind("BK_", 0) == 0 && name == "BK_BLACK")) { /* try real asset first, fallback handled by caller */ }
        std::vector<std::string> cands;
        std::string up = name; for (char& c : up) if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        if (up.size() >= 4 && up.substr(up.size() - 4) == ".PGD") cands.push_back(up);
        else cands.push_back(up + ".PGD");
        std::vector<uint8_t> raw;
        for (const auto& c : cands) if (res_loader_(c, raw)) break;
        if (raw.empty()) return nullptr;
        auto img = std::make_shared<Image>();
        PacImageInfo info;
        const PacResourceLookup lookup = [this](const std::string& base, std::vector<uint8_t>& out) -> bool {
            std::string b = base; for (char& c : b) if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
            if (b.size() < 4 || b.substr(b.size() - 4) != ".PGD") b += ".PGD";
            return res_loader_ && res_loader_(b, out);
        };
        if (!pac_pgd_decode_ex(raw.data(), raw.size(), lookup, *img, &info, nullptr)) return nullptr;
        if (meta_out) *meta_out = info;
        return img;
    }
    // ---- R10-09 PAL bitmap font (DEFAULT_FONT.DAT, CP932/SJIS glyph cells) ----
    // Layout (verified on ikikoi / RE:D / setsuna / white / yureaka): 0x00..0x7F zero, a u32
    // slot table at 0x80 (slot = single byte b, or ((hi+0x80)&0xFF)*255 + lo; 0 = missing),
    // 24-byte glyph records {w,h,ox,oy i32, incx/incy i16, bitmap_bytes u32} + 64-level
    // coverage bitmap (row stride = (w+3)&~3), then a 56-byte metric footer (height, ascent).
    struct PalGlyph { uint32_t off = 0; uint16_t w = 0, h = 0; int16_t ox = 0, oy = 0, incx = 0; uint32_t nb = 0; };
    struct PalFont {
        bool tried = false, ready = false;
        int height = 36, ascent = 31, glyph_count = 0;
        mutable int draw_calls = 0;
        std::vector<uint8_t> dat;
        std::unordered_map<uint32_t, PalGlyph> by_cp;
    };
    PalFont pal_font;
    void load_pal_font(const std::function<bool(const char*, std::vector<uint8_t>&)>& reader) {
        if (pal_font.tried) return;
        pal_font.tried = true;
        std::vector<uint8_t> raw;
        if (!reader("DEFAULT_FONT.DAT", raw) || raw.size() < 0x100) return;
        const size_t sz = raw.size();
        const int fh = (int)sv20_rd32(raw, sz - 56), fa = (int)sv20_rd32(raw, sz - 52);
        if (fh < 8 || fh > 128 || fa < 1 || fa > fh) return;
        const uint32_t first = sv20_rd32(raw, 0x80);
        if (first <= 0x80 || first > sz - 56 || (first - 0x80) % 4 != 0) return;
        const size_t n_slots = (first - 0x80) / 4;
        pal_font.height = fh; pal_font.ascent = fa; pal_font.dat = raw;
        for (size_t slot = 1; slot < n_slots; ++slot) {
            const uint32_t off = sv20_rd32(raw, 0x80 + slot * 4);
            if (off < first || (size_t)off + 24 > sz - 56) continue;
            const uint32_t w = sv20_rd32(raw, off), h = sv20_rd32(raw, off + 4);
            const int32_t ox = (int32_t)sv20_rd32(raw, off + 8), oy = (int32_t)sv20_rd32(raw, off + 12);
            const int16_t incx = (int16_t)sv20_rd32(raw, off + 16);
            const uint32_t nb = sv20_rd32(raw, off + 20);
            if (w == 0 || h == 0 || w > 128 || h > 128 || (size_t)off + 24 + nb > sz - 56) continue;
            if (nb < h * ((w + 3) & ~3u)) continue;
            // slot -> CP932 byte sequence -> Unicode codepoint (portable via decode_text_strict).
            // Slot packing (validated against glyph shapes): row = slot / 255, rem = slot % 255,
            // trail byte = rem + 0x20; row 0 = single-byte ASCII 0x20..0x7E, row >= 1 = lead byte
            // (row + 0x80) & 0xFF (0x81..0x9F, 0xE0..0xEE, 0xFA..0xFC).  e.g. '!'=slot 1, あ=0x27E.
            const uint32_t row = (uint32_t)(slot / 255), rem = (uint32_t)(slot % 255), lo = rem + 0x20;
            if (lo > 0xff) continue;
            uint8_t sj[2]; size_t sn = 0;
            if (row == 0) { if (lo >= 0x80) continue; sj[0] = (uint8_t)lo; sn = 1; }
            else { if (row >= 0x80) continue; sj[0] = (uint8_t)((row + 0x80) & 0xff); sj[1] = (uint8_t)lo; sn = 2; }
            std::string u8;
            if (!decode_text_strict(sj, sn, TextEncoding::Cp932, u8) || u8.empty()) continue;
            const std::vector<uint32_t> cps = utf8_codepoints(u8);
            if (cps.size() != 1) continue;
            PalGlyph g; g.off = off; g.w = (uint16_t)w; g.h = (uint16_t)h; g.ox = (int16_t)ox; g.oy = (int16_t)oy; g.incx = incx; g.nb = nb;
            pal_font.by_cp[cps[0]] = g;
        }
        pal_font.glyph_count = (int)pal_font.by_cp.size();
        pal_font.ready = pal_font.glyph_count > 0;
    }
    const PalGlyph* pal_find(uint32_t cp) const {
        auto it = pal_font.by_cp.find(cp);
        return it == pal_font.by_cp.end() ? nullptr : &it->second;
    }
    bool pal_can_draw(const std::string& text) const {
        if (!pal_font.ready) return false;
        // Japanese CP932 lines: the JP glyph set covers nearly all of them and kana is present.
        // CN/GBK lines (white/yureaka) have no kana and low coverage -> platform raster fallback.
        int need = 0, have = 0, kana = 0;
        for (uint32_t cp : utf8_codepoints(text)) {
            if (cp == '\r' || cp == '\n' || cp == ' ' || cp == 0x3000) continue;
            ++need; if (pal_find(cp)) ++have;
            if ((cp >= 0x3040 && cp <= 0x30ff) || (cp >= 0xff61 && cp <= 0xff9f)) ++kana;
        }
        return need > 0 && have * 100 >= need * 85 && kana * 100 >= need * 20;
    }
    // Draws with the PAL cell metrics: advance = cell_inc_x, glyph top-left = pen + origin,
    // baseline = line top + ascent. Coverage levels are 0..0x40 (64 steps).
    int pal_draw_text(SoftSurface& surface, const std::string& text, int x, int y, int max_width, const SoftTextStyle& style, int max_lines) const {
        const PalFont& f = pal_font;
        if (!f.ready || style.size <= 0 || f.dat.empty()) return 0;
        const double s = (double)style.size / (double)f.height;
        auto sc = [s](int v) { return (int)std::lround((double)v * s); };
        const int line_h = style.line_height > 0 ? style.line_height : sc(f.height) + 4;
        int cx = x, cy = y, lines = 1;
        for (uint32_t cp : utf8_codepoints(text)) {
            if (cp == '\r') continue;
            if (cp == '\n') {
                if (max_lines > 0 && lines >= max_lines) break;
                ++lines; cx = x; cy += line_h; continue;
            }
            const bool space = cp == ' ' || cp == 0x3000;
            const PalGlyph* g = space ? nullptr : pal_find(cp);
            int adv;
            if (space) adv = cp < 0x80 ? std::max(1, sc(f.height / 2)) : sc(f.height);
            else if (g) adv = std::max(1, sc(g->incx));
            else adv = cp < 0x80 ? std::max(1, style.size / 2) : style.size;
            if (max_width > 0 && cx > x && cx + adv > x + max_width) {
                if (max_lines > 0 && lines >= max_lines) break;
                ++lines; cx = x; cy += line_h;
            }
            if (g && g->w > 0 && g->h > 0 && g->incx > 0) {
                const int gw = std::max(1, sc((int)g->w)), gh = std::max(1, sc((int)g->h));
                SoftGlyph sg; sg.width = gw; sg.height = gh; sg.alpha.assign((size_t)gw * (size_t)gh, 0);
                const size_t stride = ((size_t)g->w + 3) & ~(size_t)3;
                const uint8_t* src = f.dat.data() + g->off + 24;
                for (int yy = 0; yy < gh; ++yy) {
                    const size_t sy = (size_t)yy * (size_t)g->h / (size_t)gh;
                    for (int xx = 0; xx < gw; ++xx) {
                        const size_t sx = (size_t)xx * (size_t)g->w / (size_t)gw;
                        uint8_t v = src[sy * stride + sx];
                        if (v > 0x40) v = 0x40;
                        sg.alpha[(size_t)yy * (size_t)gw + (size_t)xx] = (uint8_t)(v == 0x40 ? 255 : v * 255 / 64);
                    }
                }
                const int baseline = cy + sc(f.ascent);
                const int gx = cx + sc(g->ox), gy = baseline - sc(g->oy);
                if (style.shadow) surface.draw_glyph(sg, gx + 2, gy + 2, 0, 0, 0, (uint8_t)(style.a * 3 / 4));
                surface.draw_glyph(sg, gx, gy, style.r, style.g, style.b, style.a);
            }
            cx += adv + style.spacing;
        }
        ++f.draw_calls;
        return lines;
    }
    void log_audio(const std::string& s) { if (audio_events_) audio_events_->push_back(s); }
    bool halted = false;
    std::string halt_reason;
    std::unordered_map<uint32_t, uint64_t> invokes;

    Impl() {
        vars.assign(65536, 0);
        mem.assign(1u << 20, 0);
        a1.assign(1u << 20, 0);
        a2.assign(1u << 20, 0);
    }
    uint32_t pt(uint32_t idx) const {
        if (idx == 0) return 0;
        if (idx >= point_count || point_count == 0) return 0;
        return point_values[point_count - idx];
    }
    std::vector<uint32_t> point_values;

    // R12-08: Mem.dat was already stripped of its 16-byte "$MEM_LIST___****" header in load_table()
    // and decrypted, so M6[idx] is payload word idx (same indexing Point.dat uses).  The old
    // `0x10 + 4*idx` skipped a second 16 bytes: the TITLE_FORM.CSV button table at M6[1594..]
    // (key->callback pairs, 0->12, 1->13, 2->14, ... 52->32, -1) was read 4 words late, so
    // record "0" (continue) never matched and the title menu registered zero buttons.
    uint32_t memd_read(uint32_t idx) const {
        const size_t off = 4u * (size_t)idx;
        return off + 4 <= memd.size() ? sv20_rd32(memd, off) : 0;
    }
    void memd_write(uint32_t idx, uint32_t v) {
        const size_t off = 4u * (size_t)idx;
        if (off + 4 > memd.size()) {
            if (off > 64u * 1024u * 1024u) return;
            memd.resize(off + 4, 0);
        }
        std::memcpy(memd.data() + off, &v, 4);
    }
    void temp_write(uint32_t k, uint32_t v) { if (k < mem.size()) mem[k] = v; }
    uint32_t temp_read(uint32_t k) const { return k < mem.size() ? mem[k] : 0; }

    uint32_t get(uint32_t t) {
        const uint32_t hi = t & 0xf0000000u; const uint32_t lo = t & 0xffffu; const uint32_t bank = (t >> 16) & 0xfffu;
        switch (hi) {
            case 0x40000000u: return vars[lo];
            case 0x30000000u: return lo < stk.size() ? stk[lo] : 0;
            case 0x90000000u: return mbase;
            case 0x80000000u: { if (lo == 0 || lo > argstk.size()) return 0; return argstk[argstk.size() - lo]; }
            case 0x50000000u: { const uint32_t k = vars[lo] + (bank ? bank + mbase : 0u); return temp_read(k); }
            case 0x10000000u: { const uint32_t k = vars[lo]; if (k == 85u || k == 87u) { static const bool dbg = std::getenv("VG_PAC_DBG_X87") != nullptr; if (dbg) std::fprintf(stderr, "[x1] get X1[%u] pc=%x thread=%d vars0=%u\n", k, pc, in_thread ? 1 : 0, vars[0]); } return k < a1.size() ? a1[k] : 0; }
            case 0x20000000u: { const uint32_t k = vars[lo]; return k < a2.size() ? a2[k] : 0; }
            case 0x60000000u: return memd_read(vars[lo] + bank);
            case 0x70000000u: { const uint32_t inner = (memd_read(bank + 4) >> 16) & 0xfffu; return memd_read(vars[lo] + inner); }
            default: return t;
        }
    }
    void set(uint32_t t, uint32_t v) {
        const uint32_t hi = t & 0xf0000000u; const uint32_t lo = t & 0xffffu; const uint32_t bank = (t >> 16) & 0xfffu;
        switch (hi) {
            case 0x40000000u: vars[lo] = v; break;
            case 0x30000000u: if (lo >= stk.size()) stk.resize(lo + 1, 0); stk[lo] = v; break;
            case 0x90000000u: mbase = v; break;
            case 0x80000000u: { if (lo != 0 && lo <= argstk.size()) argstk[argstk.size() - lo] = v; break; }
            case 0x50000000u: { const uint32_t k = vars[lo] + (bank ? bank + mbase : 0u); temp_write(k, v); break; }
            case 0x10000000u: { const uint32_t k = vars[lo]; if (k < a1.size()) a1[k] = v; if (k == 85u || k == 87u) { static const bool dbg = std::getenv("VG_PAC_DBG_X87") != nullptr; if (dbg) std::fprintf(stderr, "[x1] set X1[%u]=%u pc=%x thread=%d\n", k, v, pc, in_thread ? 1 : 0); } break; }
            case 0x20000000u: { const uint32_t k = vars[lo]; if (k < a2.size()) a2[k] = v; if (k == 250u || k == 251u) { static const bool dbg = std::getenv("VG_PAC_DBG_X87") != nullptr; if (dbg) std::fprintf(stderr, "[x2] set X2[%u]=%u pc=%x thread=%d\n", k, v, pc, in_thread ? 1 : 0); } break; }
            case 0x60000000u: memd_write(vars[lo] + bank, v); break;
            case 0x70000000u: { const uint32_t inner = (memd_read(bank + 4) >> 16) & 0xfffu; memd_write(vars[lo] + inner, v); break; }
            default: temp = v; break;
        }
    }
    uint32_t rd() { const uint32_t t = sv20_rd32(S, pc); pc += 4; return t; }
    static int32_t s32(uint32_t x) { return (int32_t)x; }
    uint32_t pop() { if (stk.empty()) return 0; const uint32_t v = stk.back(); stk.pop_back(); return v; }
    void push(uint32_t v) { stk.push_back(v); }

    void invoke(uint32_t c);
    void logf(const std::string& s) { if (printf_log_) printf_log_->push_back(s); }
    std::vector<std::string>* printf_log_ = nullptr;
    std::vector<std::string>* event_log_ = nullptr;
    std::vector<std::string>* dialogue_log_ = nullptr;
    std::vector<std::string>* scene_lines_ = nullptr;
    bool* wait_click_pending_ = nullptr;
    std::string* cur_name_ = nullptr; std::string* cur_text_ = nullptr; bool* text_visible_ = nullptr;
    const std::vector<uint8_t>* text_dec_ = nullptr;
    uint32_t last_text_value = 0, last_name_value = 0;
    int n_text_calls = 0, n_text_shown = 0, n_wait_clicks = 0, n_dialogue_lines = 0;
    std::vector<uint32_t>* text_shown_ids_ = nullptr;
    const std::vector<std::string>* texts_ = nullptr;

    // R12-08: original-Text.dat record header offset -> record id, used only when a loose CN
    // Text.dat was extracted from a fan-patch exe that re-packed the records at different
    // offsets (RE:D / 刹那).  The script's compiled TEXT values are offsets into the ORIGINAL
    // table; those are mapped to the record id and the translated string is taken by id.
    std::unordered_map<uint32_t, uint32_t> orig_text_offsets;

    // TEXT values passed to the `text` extcall (0x020002) are byte offsets into the live
    // Text.dat buffer, which still carries its 16-byte header: the record starts at
    // value - 0x10 in the decrypted payload. 0x0FFFFFFF means "no value".
    std::string resolve_text_value(uint32_t v) const {
        if (v == 0x0fffffffu) return std::string();
        if (!texts_ || !text_dec_) return std::string();
        if (v >= 16) {
            const uint32_t off = v - 16;
            if (!orig_text_offsets.empty()) {
                // Loose CN table re-packed at foreign offsets: the script values are offsets into
                // the original table, so resolve through the original header map first (a loose
                // record boundary may sit at the same byte offset under a different id).
                auto it = orig_text_offsets.find(off);
                if (it != orig_text_offsets.end() && it->second < texts_->size()) return (*texts_)[it->second];
            }
            if ((size_t)off + 4 <= text_dec_->size()) {
                const uint32_t id = sv20_rd32(*text_dec_, off);
                if (id < texts_->size()) return (*texts_)[id];
            }
        }
        if (v < texts_->size()) return (*texts_)[v];
        return std::string();
    }

    std::string format_text(const std::string& fmt, const std::vector<uint32_t>& args, size_t first) {
        std::string out; size_t ai = first;
        for (size_t i = 0; i < fmt.size(); ++i) {
            if (fmt[i] != '%' || i + 1 >= fmt.size()) { out += fmt[i]; continue; }
            char k = fmt[i + 1];
            if (k == '%') { out += '%'; ++i; continue; }
            // skip flags/width
            size_t j = i + 1;
            while (j < fmt.size() && (std::strchr("-+ #0123456789.l", fmt[j]) != nullptr)) ++j;
            if (j >= fmt.size()) { out += fmt.substr(i); break; }
            const char conv = fmt[j];
            const uint32_t a = ai < args.size() ? args[ai++] : 0;
            char buf[64];
            if (conv == 'd' || conv == 'i') { std::snprintf(buf, sizeof buf, "%d", (int)a); out += buf; }
            else if (conv == 'u') { std::snprintf(buf, sizeof buf, "%u", a); out += buf; }
            else if (conv == 'x' || conv == 'X') { std::snprintf(buf, sizeof buf, "%x", a); out += buf; }
            else if (conv == 'c') { out += (char)(a & 0xff); }
            else if (conv == 's') {
                const unsigned idx = a & 0xffffu;   // string handle -> text-like id when in range
                if (texts_ && idx < texts_->size()) out += (*texts_)[idx];
                else out += "(str)";
            } else { out += fmt.substr(i, j - i + 1); }
            i = j;
        }
        return out;
    }
};

void Sv20Vm::Impl::invoke(uint32_t c) {
    ++invokes[c];
    auto take = [this](int n) { std::vector<uint32_t> v; v.reserve((size_t)n); for (int i = 0; i < n; ++i) v.push_back(pop()); return v; };
    switch (c) {
        case 0x0f0004: {  // debug_print: consumes 8 args (7 nil varargs + format/value)
            uint32_t a[8]; for (int i = 0; i < 8; ++i) a[i] = pop();
            char buf[96]; std::snprintf(buf, sizeof buf, "debug_print fmt=%u val=%u", a[6], a[7]); logf(buf); return;
        }
        case 0x0f0005: { uint32_t ms = pop(); if (ms > 60000) ms = 1;
            if (in_thread) { thread_wait_req = 2; thread_wait_arg = ms ? ms : 1; vars[param] = tick + thread_wait_arg; return; }  // R11-08: sleep blocks only the script thread
            tick += ms ? ms : 1; vars[param] = tick; return; }   // sleep(ms) + GetTickCount
        case 0x0f0006: vars[param] = tick; return;                                                                    // GetTickCount
        case 0x0f0007: vars[param] = (uint32_t)stk.size(); return;
        case 0x0f0008: { vars[param] = 0; return; }
        case 0x0f0009: { (void)pop(); vars[param] = 0; return; }
        case 0x0f000b: { (void)pop(); vars[param] = (uint32_t)stk.size(); return; }
        case 0x0f000c: { return; }
        case 0x0f000a: return;
        case 0x0f0000: { (void)pop(); halted = true; halt_reason = "script debug_break"; return; }
        case 0x140000: { int32_t a = (int32_t)pop(), b = (int32_t)pop(); if (b < a) std::swap(a, b); vars[param] = (uint32_t)(a + (int32_t)(tick * 1103515245u >> 16) % (b - a + 1)); return; }  // random
        case 0x140001: { int32_t x = (int32_t)pop(); vars[param] = (uint32_t)(x < 0 ? -x : x); return; }             // abs
        case 0x140008: { uint32_t a = pop(), b = pop(); uint32_t r = 1; for (uint32_t i = 0; i < a && i < 32; ++i) r *= b; vars[param] = r; return; }
        case 0x140009: { uint32_t x = pop(); vars[param] = (uint32_t)std::sqrt((double)x); return; }
        case 0x14000a: { uint32_t a = pop(), b = pop(); vars[param] = a * b; return; }
        case 0x14000b: { uint32_t a = pop(), b = pop(); vars[param] = a ? b / a : 0; return; }
        case 0x120006: {  // string_alloc(unused): rotating 16-slot dynamic string handle
            (void)pop();
            const uint32_t slot = (uint32_t)(dyn_cursor % 16); dyn_cursor = (dyn_cursor + 1) % 16;
            if (dyn_strings.size() <= slot) dyn_strings.resize(slot + 1);
            dyn_strings[slot].clear();
            vars[param] = 0x10000000u | slot; return;
        }
        case 0x120009: {  // wsprint(dst_dyn, format, v0..v7): wsprintf-style formatter into a dynamic string
            std::vector<uint32_t> a; a.reserve(10);
            for (int i = 0; i < 10; ++i) a.push_back(pop());
            const std::string fmt = resolve_str(a[1]);
            std::string out; size_t vi = 2;
            for (size_t i = 0; i < fmt.size(); ++i) {
                if (fmt[i] != '%') { out += fmt[i]; continue; }
                size_t j = i + 1; bool zero_pad = false; int width = 0;
                if (j < fmt.size() && fmt[j] == '%') { out += '%'; i = j; continue; }
                if (j < fmt.size() && fmt[j] == '0') { zero_pad = true; ++j; }
                while (j < fmt.size() && fmt[j] >= '0' && fmt[j] <= '9') { width = width * 10 + (fmt[j] - '0'); ++j; }
                if (j >= fmt.size()) { out += fmt.substr(i); break; }
                const char spec = fmt[j];
                const uint32_t av = vi < 10 ? a[vi++] : 0;
                char buf[64];
                int32_t num = (int32_t)av;
                std::string dstr;
                if (dyn_get(av, &dstr)) { char* e = nullptr; long pv = std::strtol(dstr.c_str(), &e, 10); if (e && e != dstr.c_str()) num = (int32_t)pv; }
                if (spec == 's' || spec == 'S' || spec == 'f' || spec == 'F') out += resolve_str(av);
                else if (spec == 'd' || spec == 'i' || spec == 'D' || spec == 'I') { std::snprintf(buf, sizeof buf, zero_pad ? "%0*d" : "%*d", width, num); out += buf; }
                else if (spec == 'x') { std::snprintf(buf, sizeof buf, zero_pad ? "%0*x" : "%*x", width, num); out += buf; }
                else if (spec == 'X') { std::snprintf(buf, sizeof buf, zero_pad ? "%0*X" : "%*X", width, num); out += buf; }
                else { out += '%'; if (zero_pad) out += '0'; if (width) out += std::to_string(width); out += spec; }
                i = j;
            }
            if (is_dyn_str(a[0])) { ensure_dyn(a[0] & 0x0fffffffu); dyn_strings[a[0] & 0x0fffffffu] = out; }
            if (std::getenv("VG_PAC_DBG_EXTCALL")) std::fprintf(stderr, "[ext] wsprint fmt=[%s] -> [%s]\n", fmt.c_str(), out.c_str());
            vars[param] = 1; return;
        }
        // ---- text pipeline (behavior facts only; independently written) ----
        case 0x020000: {  // text_init(mode, ...8 args): native sets initialized + visible (softpal-rs dispatch text index 0)
            for (int i = 0; i < 8; ++i) (void)pop();
            if (text_visible_) *text_visible_ = true;
            if (std::getenv("VG_PAC_DBG_TEXT")) std::fprintf(stderr, "[text] init thread=%d\n", in_thread ? 1 : 0);
            vars[param] = 1; return;
        }
        // text(mode, text_value, name_value, voice_value): 4 args pushed in source order.
        case 0x020002: {
            const uint32_t a3 = pop(); const uint32_t a2 = pop(); const uint32_t a1 = pop(); const uint32_t a0 = pop();
            (void)a0; (void)a3;
            ++n_text_calls;
            last_text_value = a1; last_name_value = a2;
            if (cur_text_) *cur_text_ = resolve_text_value(a1);
            if (cur_name_) *cur_name_ = resolve_text_value(a2);
            if (text_visible_) *text_visible_ = true;
            if (std::getenv("VG_PAC_DBG_TEXT")) std::fprintf(stderr, "[text] text val=%u name=%u thread=%d\n", a1, a2, in_thread ? 1 : 0);
            if (event_log_) { char b[96]; std::snprintf(b, sizeof b, "text value=0x%x(%u) name=0x%x(%u)", a1, a1, a2, a2); event_log_->push_back(b); }
            if (scene_lines_ && cur_text_ && !cur_text_->empty()) scene_lines_->push_back((cur_name_ ? *cur_name_ : std::string()) + "\t" + *cur_text_);
            if (interactive && cur_text_ && !cur_text_->empty()) {
                // Linear ADV body parks on each line in a click wait (native text task).
                if (!in_thread) {
                    if (dialogue_log_) dialogue_log_->push_back((cur_name_ ? *cur_name_ : std::string()) + "\t" + *cur_text_);
                    ++n_dialogue_lines;
                    if (wait_click_pending_) *wait_click_pending_ = true;
                    blocked = true; block_reason = "text";
                } else {
                    thread_wait_req = 1;   // R11-08: a text submitted from the script thread yields that thread only
                }
            }
            return;
        }
        case 0x020003: { const uint32_t a = pop(); if (text_visible_) *text_visible_ = false; if (std::getenv("VG_PAC_DBG_TEXT")) std::fprintf(stderr, "[text] hide arg=%u thread=%d\n", a, in_thread ? 1 : 0); return; }  // text_hide
        case 0x020004: {                                                                                              // text_show
            const uint32_t a = pop();
            if (event_log_) { char buf[64]; std::snprintf(buf, sizeof buf, "text_show arg=%u", a); event_log_->push_back(buf); }
            // R11-08: native text_show sets the visible flag unconditionally (softpal-rs dispatch text index 4).
            if (text_visible_) *text_visible_ = true;
            if (std::getenv("VG_PAC_DBG_TEXT")) std::fprintf(stderr, "[text] show arg=%u thread=%d last_text=%u\n", a, in_thread ? 1 : 0, last_text_value);
            if (last_text_value != 0 && cur_text_ && !cur_text_->empty()) {
                ++n_text_shown; ++n_dialogue_lines;
                if (text_shown_ids_) text_shown_ids_->push_back(last_text_value);
                if (dialogue_log_) dialogue_log_->push_back((cur_name_ ? *cur_name_ : std::string()) + "\t" + *cur_text_);
            }
            return;
        }
        case 0x020015: { vars[param] = (text_visible_ && *text_visible_) ? 1u : 0u; if (std::getenv("VG_PAC_DBG_TEXT")) std::fprintf(stderr, "[text] is_text_visible -> %u thread=%d\n", vars[param], in_thread ? 1 : 0); return; }  // is_text_visible (R11-08)
        case 0x020008: { last_text_value = 0; last_name_value = 0; if (cur_text_) cur_text_->clear(); if (cur_name_) cur_name_->clear(); return; }  // text_clear
        // ---- wait family (auto-advance preview mode: time passes, never blocks) ----
        case 0x070000: {                                                                                              // wait(duration_ms, skip_cancel)
            const uint32_t d = pop(); (void)pop();
            const int32_t sd = (int32_t)d;
            if (in_thread) { thread_wait_req = 2; thread_wait_arg = (sd > 0 && sd < 3600000) ? (uint32_t)sd : 1u; return; }
            tick += (sd > 0 && sd < 3600000) ? (uint32_t)sd : 1u;
            return;
        }
        case 0x070001: {                                                                                              // wait_click(duration_ms)
            const uint32_t d = pop(); ++n_wait_clicks;
            const int32_t sd = (int32_t)d;
            if (in_thread) {   // R11-08: thread-level wait request (click, or click-or-time for timed variants)
                vars[param] = 1;
                if (sd > 0 && sd < 3600000) { thread_wait_req = 4; thread_wait_arg = (uint32_t)sd; }
                else if (sd == 0) { thread_wait_req = 1; }
                else { thread_wait_req = 3; }
                return;
            }
            if (sd == -1) {
                if (wait_click_pending_ && text_visible_ && *text_visible_ && cur_text_ && !cur_text_->empty()) {
                    *wait_click_pending_ = true;
                    vars[param] = 1;
                    if (interactive) { blocked = true; block_reason = "wait_click"; }
                    return;
                }
                if (wait_click_pending_) *wait_click_pending_ = true;
            }
            tick += (sd > 0 && sd < 3600000) ? (uint32_t)sd : 16u;
            vars[param] = 1;
            return;
        }
        case 0x070005: { vars[param] = 1; if (interactive) { if (in_thread) thread_wait_req = 1; else { blocked = true; block_reason = "sync_step"; } } return; }  // wait_sync_step (pops 0; yields one frame)
        case 0x070007: { (void)pop(); ++n_wait_clicks;
            if (in_thread) { thread_wait_req = 3; vars[param] = 1; return; }
            if (wait_click_pending_) *wait_click_pending_ = true;
            tick += 16u; vars[param] = 1; return; }  // wait_click_no_anim
        case 0x070008: { vars[param] = wait_sync_begin_ms ? (int32_t)(tick - wait_sync_begin_ms) : (int32_t)tick; return; }  // wait_sync_get_time
        case 0x070009: { wait_time_stack.push_back(tick); vars[param] = 1; return; }                                  // wait_time_push
        case 0x07000a: { uint32_t t0 = wait_time_stack.empty() ? tick : wait_time_stack.back(); if (!wait_time_stack.empty()) wait_time_stack.pop_back(); vars[param] = tick - t0; return; }  // wait_time_pop
        case 0x070002: { wait_sync_begin_ms = tick; vars[param] = 1; return; }                                        // wait_sync_begin
        case 0x070003: { if (wait_sync_release_ms) { if (tick < wait_sync_release_ms) tick = wait_sync_release_ms; wait_sync_release_ms = 0; vars[param] = 1; } else { uint32_t d = pop(); if (d > 3600000) d = 3600000; wait_sync_release_ms = tick + (d ? d : 1); vars[param] = 1; } return; }  // wait_sync_release
        case 0x070004: { wait_sync_begin_ms = 0; wait_sync_release_ms = 0; vars[param] = 1; return; }                 // wait_sync_end
        case 0x070006: { wait_sync_begin_ms = 0; wait_sync_release_ms = 0; wait_time_stack.clear(); vars[param] = 1; return; }  // wait_clear
        // ---- R11-08 native script thread extcalls (category 0x15; behavior facts from softpal-rs ext sigs, independently written) ----
        case 0x150000: {  // create_thread(point_id): start the lightweight thread slot at point_id
            const uint32_t pid = pop();
            ThreadCtx nt;
            const bool ok = pid > 0 && pid < point_count;
            if (ok) { nt.pc = 12u + pt(pid); nt.running = true; }
            nt.last_id = (int)pid; nt.target_point = (int)pid;
            nt.vars.assign(65536, 0);
            th = std::move(nt);
            if (std::getenv("VG_PAC_DBG_THREAD")) std::fprintf(stderr, "[thread] create_thread point=%u target=0x%x running=%d\n", pid, th.pc, th.running ? 1 : 0);
            vars[param] = 1; return;
        }
        case 0x150001: {  // exit_thread(): clear the thread slot
            if (in_thread) th.running = false;
            th.running = false; th.wait_kind = 0; th.vars.clear(); th.stk.clear(); th.argstk.clear(); th.frames.clear();
            th.pc = 0; th.mbase = 0; th.param = 0; th.last_id = 0; th.target_point = 0;
            vars[param] = 1; return;
        }
        case 0x150002: {  // suspend_thread(running): set the run flag, return previous
            const uint32_t run = pop();
            const uint32_t old = th.running ? 1u : 0u;
            if (run && th.pc >= 12u) th.running = true; else th.running = false;
            vars[param] = old; return;
        }
        case 0x150003: { vars[param] = (uint32_t)th.last_id; return; }  // get_thread()
        case 0x090020: { vars[param] = keys_pull; return; }                                                          // get_pull_key
        case 0x090021: { vars[param] = keys_on; return; }                                                            // get_on_key
        case 0x090022: { vars[param] = keys_push; return; }                                                          // get_push_key
        case 0x090023: { keys_on = 0; keys_push = 0; keys_pull = 0; return; }                                        // input_clear
        case 0x090000: { (void)pop(); vars[param] = 1; return; }                                                     // skip_set
        case 0x090001: { vars[param] = 0; return; }                                                                  // skip_is
        case 0x090002: { (void)pop(); vars[param] = 1; return; }                                                     // auto_set
        case 0x090003: { vars[param] = 0; return; }                                                                  // auto_is
        case 0x090013: { (void)pop(); (void)pop(); vars[param] = 1; return; }                                        // set_font_color
        case 0x09000e: { vars[param] = 1; return; }                                                                  // legacy table (pops 0)
        case 0x090034: { vars[param] = 1; return; }                                                                  // cancel_scene_skip
        case 0x090036: {  // get_async_key(vk): 1 while the virtual key is held or was pressed this frame (softpal-rs input_control 54)
            const uint32_t vk = pop();
            const uint32_t bits = async_on | async_push;
            vars[param] = (vk < 32 && ((bits >> vk) & 1u)) ? 1u : 0u;
            return;
        }
        // ---- R7-06 sprite extcalls (best effort: load PGD, track pos/alpha/visibility) ----
        case 0x030002: case 0x030003: {
            const bool ex = c == 0x030003;
            const auto a = take(ex ? 5 : 4);
            const std::string nm = resolve_resource_name(a[0]);
            const int slot = (int)a[1];
            if (nm.empty()) { vars[param] = 0; return; }
            if (nm[0] == '#' || nm == "BTN_NULL") {
                if (ex && a[0] == 0x0fffffffu) { vars[param] = 1; return; }
            }
            SpriteState st;
            st.name = nm;
            st.img = load_image_named(nm);
            st.x = (int)a[2]; st.y = (int)a[3];
            if (st.x >= 60000 || st.x < -20000) st.x = 0;
            if (st.y >= 60000 || st.y < -20000) st.y = 0;
            st.priority = (int)(spr_seq & 0x7fffffff); st.seq = spr_seq++;
            sprites[slot] = st;
            if (st.img) ++n_sprites_loaded;
            if (resource_names_) resource_names_->push_back("sp_set slot=" + std::to_string(slot) + " name=" + nm + " img=" + (st.img ? std::to_string(st.img->width) + "x" + std::to_string(st.img->height) : std::string("none")));
            vars[param] = 1; return;
        }
        case 0x030004: case 0x030019: case 0x03000e: {  // sp_set_pos / sp_set_pos_move / sp_move_ex
            const auto a = take(4);
            auto it = sprites.find((int)a[0]);
            if (it != sprites.end() && c != 0x03000e) { it->second.x = (int)a[1]; it->second.y = (int)a[2]; }
            vars[param] = 1; return;
        }
        case 0x030005: {  // sp_cls(slot)
            const int slot = (int)pop();
            if (slot == -1) sprites.clear(); else sprites.erase(slot);
            vars[param] = 1; return;
        }
        case 0x03000b: {  // sp_cls_ex(first, count)
            const auto a = take(2);
            const int first = (int)a[0];
            if (first == -1) sprites.clear();
            else { const uint32_t cnt = a[1] > 1000 ? 1000 : a[1]; for (uint32_t i = 0; i < cnt; ++i) sprites.erase(first + (int)i); }
            vars[param] = 1; return;
        }
        case 0x030006: {  // sp_set_alpha(slot, alpha)
            const auto a = take(2);
            auto it = sprites.find((int)a[0]); const int alpha = (int)a[1];
            if (it != sprites.end()) it->second.alpha = alpha < 0 ? 0 : alpha > 255 ? 255 : alpha;
            vars[param] = 1; return;
        }
        case 0x030007: {  // set_priority(lane) — advances the native priority cursor
            (void)take(1); vars[param] = 1; return;
        }
        case 0x03002e: case 0x03002f: {  // sp_show / sp_hide(slot)
            const auto a = take(1);
            auto it = sprites.find((int)a[0]);
            if (it != sprites.end()) it->second.visible = (c == 0x03002e);
            vars[param] = 1; return;
        }
        case 0x03000f: {  // sp_set_rect_pos(slot, cx, cy)
            (void)take(3); vars[param] = 1; return;
        }
        case 0x030018: {  // sp_set_rect(slot, left, top, right, bottom)
            (void)take(5); vars[param] = 1; return;
        }
        // ---- R7-06 button extcalls (native title menu state machine) ----
        case 0x080000: {  // btn_init(group, normal_image, hover_image)
            (void)take(3); vars[param] = 1; return;
        }
        case 0x080001: {  // btn_uninit(group)
            const int g = (int)pop();
            for (auto it = buttons.begin(); it != buttons.end();) { if (g < 0 || it->first.first == g) it = buttons.erase(it); else ++it; }
            if (g < 0) { locked_groups.clear(); group_push_index.clear(); } else { locked_groups.erase(std::remove(locked_groups.begin(), locked_groups.end(), g), locked_groups.end()); group_push_index.erase(g); }
            vars[param] = 1; return;
        }
        case 0x080029: {  // R12-08 btn_register_frame: table-driven button constructor (13 args; softpal-rs button ext index 41)
            // RE:D / 刹那 TITLE_FORM.CSV reader (0xbbaf8 / 0xc2d08) registers every title-menu button here:
            // pop order a[0]=group, a[1]=index, a[2]=name (dynamic string), a[3]=callback point,
            // a[4]/a[5]=hover callbacks, a[6]=entry flag, a[7..12]=x, y, w, h, offset w, offset h (cell size).
            const auto a = take(13);
            BtnState b;
            b.group = (int)a[0]; b.index = (int)a[1];
            b.name = resolve_resource_name(a[2]);
            b.callback = a[3];
            b.seq = btn_seq++;
            const int gx = (int)a[7], gy = (int)a[8];
            const int gw = (int)a[9], gh = (int)a[10];
            const int cw = (int)a[11], ch = (int)a[12];
            PacImageInfo binfo;
            b.img = load_image_named(b.name, &binfo);
            if (b.img) { b.w = b.img->width; b.h = b.img->height; }
            b.x = (gx >= -20000 && gx < 60000) ? gx : 0;
            b.y = (gy >= -20000 && gy < 60000) ? gy : 0;
            // The CSV "offset w / offset h" columns are the button cell (hit) size; "w / h" are the
            // whole strip image dimensions (e.g. 346x244 strip of 4 state rows => 346x61 cell).
            if (cw > 0 && cw <= 4096) b.w = cw; else if (b.w <= 0 || b.w > 4096) b.w = gw > 0 ? gw : 0;
            if (ch > 0 && ch <= 4096) b.h = ch; else if (b.h <= 0 || b.h > 4096) b.h = gh > 0 ? gh : 0;
            const auto key = std::make_pair(b.group, b.index);
            buttons[key] = b;
            if (resource_names_) resource_names_->push_back("btn_frame group=" + std::to_string(b.group) + " index=" + std::to_string(b.index) + " name=" + b.name + " cb=" + std::to_string(b.callback) + " rect=" + std::to_string(b.x) + "," + std::to_string(b.y) + "," + std::to_string(b.w) + "," + std::to_string(b.h));
            if (std::getenv("VG_PAC_DBG_BTN")) std::fprintf(stderr, "[btn_frame] group=%d index=%d name=%s cb=%u rect=%d,%d,%d,%d img=%d\n", b.group, b.index, b.name.c_str(), b.callback, b.x, b.y, b.w, b.h, b.img ? 1 : 0);
            vars[param] = 1; return;
        }
        case 0x080003: {  // btn_set(flag2, flag1, flag0, callback, name, index, group) in pop order
            const auto a = take(7);
            BtnState b;
            b.group = (int)a[0]; b.index = (int)a[1];
            b.name = resolve_resource_name(a[2]);
            b.callback = a[3];
            b.seq = btn_seq++;
            PacImageInfo binfo;
            b.img = load_image_named(b.name, &binfo);
            if (b.img) {
                // R10-09: PGD origin metadata is the native button placement (softpal-rs btn_set: desc.position = decoded.offset).
                if ((binfo.x != 0 || binfo.y != 0) && binfo.x >= -20000 && binfo.x < 60000 && binfo.y >= -20000 && binfo.y < 60000) { b.x = binfo.x; b.y = binfo.y; }
                b.w = b.img->width;
                // Title buttons are vertical strips of 4 state cells (346x244 => 346x61 cells).
                b.h = (b.img->height > 0 && b.img->height % 4 == 0 && b.img->height / 4 >= 40 && b.img->height / 4 <= 120) ? b.img->height / 4 : b.img->height;
            }
            const auto key = std::make_pair(b.group, b.index);
            buttons[key] = b;
            if (resource_names_) resource_names_->push_back("btn_set group=" + std::to_string(b.group) + " index=" + std::to_string(b.index) + " name=" + b.name + " cb=" + std::to_string(b.callback));
            vars[param] = 1; return;
        }
        case 0x080004: case 0x080005: {  // btn_hide / btn_show(group, index)
            const auto a = take(2);
            for (auto& kv : buttons) {
                if ((a[0] == 0xffffffffu || kv.first.first == (int)a[0]) && (a[1] == 0xffffffffu || kv.first.second == (int)a[1])) kv.second.visible = (c == 0x080005);
            }
            vars[param] = 1; return;
        }
        case 0x080006: {  // btn_set_pos(group, index, x, y)
            const auto a = take(4);
            for (auto& kv : buttons) {
                if ((a[0] == 0xffffffffu || kv.first.first == (int)a[0]) && (a[1] == 0xffffffffu || kv.first.second == (int)a[1])) { kv.second.x = (int)a[2]; kv.second.y = (int)a[3]; }
            }
            vars[param] = 1; return;
        }
        case 0x080007: {  // btn_set_rect(group, index, left, top, right, bottom)
            const auto a = take(6);
            for (auto& kv : buttons) {
                if (kv.first.first == (int)a[0] && kv.first.second == (int)a[1]) { kv.second.x = (int)a[2]; kv.second.y = (int)a[3]; if ((int)a[4] > (int)a[2] && (int)a[5] > (int)a[3]) { kv.second.w = (int)a[4] - (int)a[2]; kv.second.h = (int)a[5] - (int)a[3]; } }
            }
            vars[param] = 1; return;
        }
        case 0x080008: {  // btn_release(group, index)
            const auto a = take(2);
            for (auto it = buttons.begin(); it != buttons.end();) {
                const bool gm = a[0] == 0xffffffffu || it->first.first == (int)a[0];
                const bool im = a[1] == 0xffffffffu || it->first.second == (int)a[1];
                if (gm && im) it = buttons.erase(it); else ++it;
            }
            vars[param] = 1; return;
        }
        case 0x08000d: {  // btn_set_toggle(group, index, toggle)
            const auto a = take(3);
            for (auto& kv : buttons) if (kv.first.first == (int)a[0] && kv.first.second == (int)a[1]) kv.second.toggle = (int)a[2];
            vars[param] = 1; return;
        }
        case 0x08000f: {  // btn_enable(group, index, enabled)
            const auto a = take(3);
            for (auto& kv : buttons) {
                if ((a[0] == 0xffffffffu || kv.first.first == (int)a[0]) && (a[1] == 0xffffffffu || kv.first.second == (int)a[1])) kv.second.enabled = (a[2] != 0);
            }
            vars[param] = 1; return;
        }
        case 0x080010: {  // btn_set_alpha_0x(group,index,alpha)
            const auto a = take(3);
            for (auto& kv : buttons) if (kv.first.first == (int)a[0] && kv.first.second == (int)a[1]) kv.second.alpha = (int)a[2] & 0xff;
            vars[param] = 1; return;
        }
        case 0x080011: {  // btn_get_push(group)
            const int g = (int)pop();
            auto it = group_push_index.find(g); vars[param] = it == group_push_index.end() ? 0u : it->second; return;
        }
        case 0x080013: {  // btn_lock(group, duration_ms)
            const auto a = take(2);
            if (a[0] == 0xffffffffu) { /* all */ } else if (!group_locked((int)a[0])) locked_groups.push_back((int)a[0]);
            vars[param] = 1; return;
        }
        case 0x080014: {  // btn_unlock(group)
            const int g = (int)pop();
            if (g == -1) locked_groups.clear(); else locked_groups.erase(std::remove(locked_groups.begin(), locked_groups.end(), g), locked_groups.end());
            vars[param] = 1; return;
        }
        case 0x08000e: {  // R12-08 btn_get_pos(group, index, x_slot, y_slot): writes the button position into absolute temp slots
            // (softpal-rs ext_btn_get_pos).  The 刹那 YES/NO dialog reads the coords of the just-registered
            // POP_YES/POP_NO buttons through slots 0/1 and offsets from them; leaving the slots stale placed
            // both dialog buttons at garbage coordinates so the confirm click could never hit them.
            const auto a = take(4);
            auto it = buttons.find(std::make_pair((int)a[0], (int)a[1]));
            if (it == buttons.end()) { vars[param] = 0; return; }
            temp_write(a[2], (uint32_t)it->second.x);
            temp_write(a[3], (uint32_t)it->second.y);
            vars[param] = 1; return;
        }
        case 0x080015: {  // btn_set_anim(group,index,anim_resource,play_flag)
            const auto a = take(4);
            const std::string an = resolve_resource_name(a[2]);
            log_audio("btn_set_anim group=" + std::to_string((int)a[0]) + " index=" + std::to_string((int)a[1]) + " anim=" + an + " play=" + std::to_string((int)a[3]));
            vars[param] = 1; return;
        }
        case 0x080016: {  // btn_set_hit(group,index): synthetic click reaction
            const auto a = take(2);
            auto it = buttons.find(std::make_pair((int)a[0], (int)a[1]));
            if (it != buttons.end()) {
                if (it->second.callback) pending_callbacks.push_back(it->second.callback);
                group_push_index[(int)a[0]] = a[1];
                ++n_buttons_clicked; ++n_callbacks;
            }
            vars[param] = 1; return;
        }
        // ---- R11-08 system button / shortcut slots (category 0x0c; behavior facts from softpal-rs system_buttons) ----
        case 0x0c0000: {  // system_btn_set(slot, point_id, state)
            const auto a = take(3);
            SysBtn b; b.image = a[1]; b.state = a[2]; b.enabled = true;
            sys_buttons[(int)a[0]] = b;
            if (std::getenv("VG_PAC_DBG_SYSBTN")) std::fprintf(stderr, "[sysbtn] set slot=%d point=%u state=%u\n", (int)a[0], a[1], a[2]);
            vars[param] = 1; return;
        }
        case 0x0c0001: {  // system_btn_release(slot) — 0xFFFF / -1 releases every slot
            const int slot = (int)pop();
            if (slot == 0xffff || slot == -1) sys_buttons.clear(); else sys_buttons.erase(slot);
            if (std::getenv("VG_PAC_DBG_SYSBTN")) std::fprintf(stderr, "[sysbtn] release slot=%d\n", slot);
            vars[param] = 1; return;
        }
        case 0x0c0002: {  // system_btn_enable(slot, enabled)
            const auto a = take(2);
            const int slot = (int)a[0]; const bool en = a[1] != 0;
            if (slot == 0xffff || slot == -1) { for (auto& kv : sys_buttons) kv.second.enabled = en; }
            else sys_buttons[slot].enabled = en;
            if (std::getenv("VG_PAC_DBG_SYSBTN")) std::fprintf(stderr, "[sysbtn] enable slot=%d en=%d\n", slot, en ? 1 : 0);
            vars[param] = 1; return;
        }
        case 0x08001d: {  // btn_set_state(group,index,ctrl,state)
            const auto a = take(4);
            for (auto& kv : buttons) if (kv.first.first == (int)a[0] && kv.first.second == (int)a[1]) { kv.second.enabled = a[2] != 0; kv.second.toggle = (int)a[3]; }
            vars[param] = 1; return;
        }
        // ---- R9-03 audio extcalls: R7 state tracking + Ogg Vorbis PCM decode/mixing ----
        case 0x040000: {  // bgm_play(slot, name_value, flags, fade_units, initial_bytes, loop_start_bytes, loop_end_bytes)
            const auto a = take(7);
            bgm_name = resolve_resource_name(a[1]); ++n_bgm_plays;
            start_channel(bgm_ch, bgm_name, true, bgm_volume, &n_bgm_decoded, &n_bgm_decode_failed);
            log_audio("bgm_play id=" + std::to_string(a[1]) + " name=" + bgm_name + " flags=" + std::to_string((int)a[2]) +
                      " pcm=" + (bgm_ch.pcm ? std::to_string(bgm_ch.pcm->frames()) + "f/" + std::to_string(bgm_ch.pcm->sample_rate) + "Hz/" + std::to_string(bgm_ch.pcm->channels) + "ch" : std::string("none")));
            vars[param] = 1; return;
        }
        case 0x040001: {  // bgm_stop(slot, fade_ms)
            (void)take(2); bgm_ch.active = false; bgm_ch.pcm.reset(); log_audio("bgm_stop"); vars[param] = 1; return;
        }
        case 0x040009: {  // bgm_load(slot, name_value, initial_bytes, loop_start_bytes, loop_end_bytes)
            const auto a = take(5);
            bgm_name = resolve_resource_name(a[1]);
            bgm_preload = AudioChannel{};
            bgm_preload.name = bgm_name; bgm_preload.loop = true; bgm_preload.volume = bgm_volume;
            { bool is_new = false, ok = false; auto pcm = decode_clip(bgm_name, &is_new, &ok);
              if (pcm) { bgm_preload.pcm = pcm; last_bgm_pcm_frames = (int)pcm->frames(); if (is_new) ++n_bgm_decoded; }
              else if (is_new) ++n_bgm_decode_failed; }
            log_audio("bgm_load id=" + std::to_string(a[1]) + " name=" + bgm_name + " pcm=" + (bgm_preload.pcm ? std::to_string(bgm_preload.pcm->frames()) + "f" : std::string("none")));
            vars[param] = 1; return;
        }
        case 0x04000a: {  // bgm_play2(slot, flags, fade_ms) — plays the preloaded track
            (void)take(3);
            ++n_bgm_plays;
            if (bgm_preload.pcm) { bgm_ch = bgm_preload; bgm_ch.pos = 0; bgm_ch.active = true; bgm_ch.volume = bgm_volume; }
            else start_channel(bgm_ch, bgm_name, true, bgm_volume, &n_bgm_decoded, &n_bgm_decode_failed);
            log_audio("bgm_play2 name=" + bgm_name + " pcm=" + (bgm_ch.pcm ? std::to_string(bgm_ch.pcm->frames()) + "f" : std::string("none")));
            vars[param] = 1; return;
        }
        case 0x040002: {  // bgm_set_volume(volume) — global BGM percent
            const auto a = take(1);
            const int v = (int)a[0];
            if (v >= 0 && v <= 100) bgm_volume = v;
            log_audio("bgm_set_volume value=" + std::to_string(v)); vars[param] = 1; return;
        }
        case 0x040003: { log_audio("bgm_get_volume"); vars[param] = (uint32_t)bgm_volume; return; }
        case 0x04000b: {  // set_master_volume(volume)
            const auto a = take(1);
            const int v = (int)a[0];
            if (v >= 0 && v <= 100) master_volume = v;
            log_audio("set_master_volume value=" + std::to_string(v)); vars[param] = 1; return;
        }
        case 0x04000d: { (void)take(1); log_audio("mute_master_volume"); vars[param] = 1; return; }
        case 0x04000e: {  // bgm_mute(muted)
            const auto a = take(1);
            bgm_muted = a[0] != 0;
            log_audio(std::string("bgm_mute value=") + (bgm_muted ? "1" : "0")); vars[param] = 1; return;
        }
        case 0x050000: {  // se_load(name_value, slot, volume): native sub_462ED0 pop order = name, slot, volume.
            const auto a = take(3);
            const std::string nm = resolve_resource_name(a[0]);
            const int slot = (int)a[1] & 15;
            if (!nm.empty()) se_slot_names[slot] = nm;
            last_se_name = nm;
            log_audio("se_load slot=" + std::to_string(slot) + " id=" + std::to_string(a[0]) + " name=" + nm);
            vars[param] = 1; return;
        }
        case 0x050001: {  // se_play(slot, flags, fade_ms): plays the SE slot preloaded by se_load.
            const auto a = take(3);
            const int slot = (int)a[0] & 15;
            last_se_name = se_slot_names[slot];
            ++n_se_plays;
            bool decoded_now = false;
            if (!last_se_name.empty()) {
                AudioChannel ch;
                bool is_new = false, ok = false; auto pcm = decode_clip(last_se_name, &is_new, &ok);
                if (pcm) {
                    if (is_new) ++n_se_decoded;
                    decoded_now = true;
                    if (se_chs.size() >= 4) se_chs.erase(se_chs.begin());
                    ch.name = last_se_name; ch.pcm = pcm; ch.active = true; ch.loop = false; ch.volume = se_volume;
                    se_chs.push_back(std::move(ch));
                } else if (is_new) ++n_se_decode_failed;
            }
            log_audio("se_play slot=" + std::to_string(slot) + " flags=" + std::to_string((int)a[1]) + " name=" + last_se_name +
                      (last_se_name.empty() ? std::string() : (decoded_now ? " pcm=ok" : " pcm=none")));
            vars[param] = 1; return;
        }
        case 0x050002: {  // se_play_ex(slot, name_value, unknown, flags, volume): 5 args, carries its own name (native sub_462990).
            const auto a = take(5);
            const int slot = (int)a[0] & 15;
            const std::string nm = resolve_resource_name(a[1]);
            if (!nm.empty()) se_slot_names[slot] = nm;
            last_se_name = nm;
            ++n_se_plays;
            bool decoded_now = false;
            if (!nm.empty()) {
                AudioChannel ch;
                bool is_new = false, ok = false; auto pcm = decode_clip(nm, &is_new, &ok);
                if (pcm) {
                    if (is_new) ++n_se_decoded;
                    decoded_now = true;
                    if (se_chs.size() >= 4) se_chs.erase(se_chs.begin());
                    ch.name = nm; ch.pcm = pcm; ch.active = true; ch.loop = false; ch.volume = se_volume;
                    se_chs.push_back(std::move(ch));
                } else if (is_new) ++n_se_decode_failed;
            }
            log_audio("se_play_ex slot=" + std::to_string(slot) + " id=" + std::to_string(a[1]) + " name=" + nm +
                      (nm.empty() ? std::string() : (decoded_now ? " pcm=ok" : " pcm=none")));
            vars[param] = 1; return;
        }
        case 0x050003: { (void)take(2); if (c == 0x050003) { se_chs.clear(); log_audio("se_stop"); } vars[param] = 1; return; }
        case 0x050004: {  // se_set_volume(volume, slot)
            const auto a = take(2);
            const int v = (int)a[0];
            if (v >= 0 && v <= 100) se_volume = v;
            log_audio("se_set_volume value=" + std::to_string(v)); vars[param] = 1; return;
        }
        case 0x05000e: { (void)take(2); log_audio("se_mute"); vars[param] = 1; return; }
        case 0x050006: { (void)take(1); vars[param] = 1; return; }  // se_unload
        case 0x0d0000: {  // voice_play(slot, name/id, flags, volume)
            const auto a = take(4);
            last_voice_name = resolve_resource_name(a[1]); ++n_voice_plays;
            start_channel(voice_ch, last_voice_name, false, voice_volume, &n_voice_decoded, &n_voice_decode_failed);
            if (n_voice_decode_failed && !voice_ch.pcm) log_audio("voice_decode_failed name=" + last_voice_name);
            log_audio("voice_play id=" + std::to_string(a[1]) + " name=" + last_voice_name +
                      " pcm=" + (voice_ch.pcm ? std::to_string(voice_ch.pcm->frames()) + "f/" + std::to_string(voice_ch.pcm->sample_rate) + "Hz/" + std::to_string(voice_ch.pcm->channels) + "ch" : std::string("none")));
            vars[param] = 1; return;
        }
        case 0x0d0001: {  // voice_stop(slot, fade_ms)
            (void)take(2); voice_ch.active = false; voice_ch.pcm.reset(); log_audio("voice_stop"); vars[param] = 1; return;
        }
        case 0x0d0002: {  // voice_set_volume(volume)
            const auto a = take(1);
            const int v = (int)a[0];
            if (v >= 0 && v <= 100) voice_volume = v;
            log_audio("voice_set_volume value=" + std::to_string(v)); vars[param] = 1; return;
        }
        case 0x0d0012: { (void)take(1); vars[param] = 1; return; }  // voice_wait -> complete
        // ---- R9-03 string / file / ini extcalls (category 0x12; behavior facts from the MPL reference, reimplemented) ----
        case 0x120003: {  // string_not_equal(lhs, rhs): case-insensitive inequality
            const auto a = take(2);
            vars[param] = lower_ascii_str(resolve_str(a[0])) != lower_ascii_str(resolve_str(a[1])) ? 1u : 0u; return;
        }
        case 0x120004: {  // strcatf_string(dst_dyn, src)
            const auto a = take(2);
            std::string cur;
            if (dyn_get(a[0], &cur)) { cur += resolve_str(a[1]); dyn_strings[a[0] & 0x0fffffffu] = cur; }
            vars[param] = 1; return;
        }
        case 0x120005: {  // strgetcf(text, offset, length): byte at offset, or digit-run integer when length > 0
            const auto a = take(3);
            const std::string text = resolve_str(a[0]);
            const int32_t off = (int32_t)a[1], len = (int32_t)a[2];
            uint32_t out = 0;
            if (off >= 0 && (size_t)off < text.size()) {
                if (len <= 0) out = (uint8_t)text[(size_t)off];
                else {
                    const size_t end = std::min(text.size(), (size_t)off + (size_t)len);
                    bool digits = end > (size_t)off;
                    for (size_t i = (size_t)off; i < end; ++i) if (!(text[i] >= '0' && text[i] <= '9')) { digits = false; break; }
                    if (digits) out = (uint32_t)std::strtoul(text.substr((size_t)off, end - (size_t)off).c_str(), nullptr, 10);
                }
            }
            vars[param] = out; return;
        }
        case 0x120007: {  // strcpyf_string(dst_dyn, src, len) — len < 0 copies the whole string
            const auto a = take(3);
            std::string val = resolve_str(a[1]);
            const int32_t len = (int32_t)a[2];
            if (len >= 0 && (size_t)len < val.size()) val.resize((size_t)len);
            if (is_dyn_str(a[0])) { ensure_dyn(a[0] & 0x0fffffffu); dyn_strings[a[0] & 0x0fffffffu] = val; }
            vars[param] = 1; return;
        }
        case 0x120079: { vars[param] = tick; return; }  // pal_time_ms: monotonically advancing PAL millisecond clock (drives wait/tween loops)
        case 0x120008: {  // file_exist(path)
            const auto a = take(1);
            const std::string name = resolve_res_str(a[0]);
            bool ex = false;
            if (!name.empty() && res_loader_) {
                std::vector<uint8_t> raw;
                ex = res_loader_(name, raw) && !raw.empty();
            }
            vars[param] = ex ? 1u : 0u; return;
        }
        case 0x12000c: case 0x120015: {  // strlen / strlenf: byte length of the resolved string
            const auto a = take(1);
            vars[param] = (uint32_t)resolve_str(a[0]).size(); return;
        }
        case 0x120012: {  // strreplace_string(dst_dyn, needle, replacement)
            const auto a = take(3);
            std::string cur;
            if (dyn_get(a[0], &cur)) {
                const std::string needle = resolve_str(a[1]), repl = resolve_str(a[2]);
                const size_t p = needle.empty() ? std::string::npos : cur.find(needle);
                if (p != std::string::npos) { cur.replace(p, needle.size(), repl); dyn_strings[a[0] & 0x0fffffffu] = cur; }
            }
            vars[param] = 1; return;
        }
        case 0x12001e: {  // openfile(name) -> handle (>= 1) or 0
            const uint32_t namev = pop();
            std::string name = resolve_res_str(namev);
            int handle = 0;
            std::vector<uint8_t> raw;
            if (!name.empty() && res_loader_) {
                std::vector<std::string> cands = {name};
                std::string up = name; for (char& ch : up) if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
                if (up != name) cands.push_back(up);
                for (const auto& cd : cands) if (res_loader_(cd, raw) && !raw.empty()) { name = cd; break; }
            }
            if (!raw.empty()) {
                OpenFile f; f.name = name; f.bytes = std::move(raw); parse_table(f);
                open_files.push_back(std::move(f)); handle = (int)open_files.size(); ++n_openfile_ok;
            } else ++n_openfile_fail;
            if (std::getenv("VG_PAC_DBG_EXTCALL") || !handle) log_audio("openfile name=" + name + " handle=" + std::to_string(handle) + (handle ? " entries=" + std::to_string(open_files.back().entries.size()) : std::string()));
            vars[param] = (uint32_t)handle; return;
        }
        case 0x12001f: {  // read_file(handle, temp_index, count): table mode returns 32-bit entries, raw mode bytes
            const auto a = take(3);
            ++n_readfile_calls;
            uint32_t out = 0;
            const int hi = (int)a[0];
            if (hi >= 1 && (size_t)hi <= open_files.size()) {
                OpenFile& f = open_files[(size_t)hi - 1];
                const uint32_t base = a[1];
                const size_t count = (size_t)(int32_t)a[2] > 0 ? (size_t)(int32_t)a[2] : 0;
                if (f.table) {
                    const size_t start = f.table_cursor / 4, avail = f.entries.size() > start ? f.entries.size() - start : 0;
                    const size_t n = std::min(avail, count);
                    for (size_t i = 0; i < n; ++i) temp_write(base + (uint32_t)i, (uint32_t)f.entries[start + i]);
                    f.table_cursor += n * 4;
                    out = n == count ? 1u : 0u;
                } else {
                    const size_t n = std::min(f.bytes.size() > f.cursor ? f.bytes.size() - f.cursor : 0, count);
                    for (size_t i = 0; i < n; ++i) temp_write(base + (uint32_t)i, (uint32_t)f.bytes[f.cursor + i]);
                    f.cursor += n;
                    out = n == count ? 1u : 0u;
                }
            }
            if (std::getenv("VG_PAC_DBG_EXTCALL")) std::fprintf(stderr, "[ext] read_file h=%u off=0x%x n=%u -> %u\n", a[0], a[1], a[2], out);
            vars[param] = out; return;
        }
        case 0x120020: {  // close_file_not_handle(handle)
            const uint32_t h = pop();
            if (h >= 1 && (size_t)h <= open_files.size()) open_files[(size_t)h - 1] = OpenFile{};
            vars[param] = 1; return;
        }
        case 0x120021: {  // set_file_pointer(handle, offset, origin) — offset counts 32-bit table entries
            const auto a = take(3);
            const int hi = (int)a[0];
            uint32_t out = 0;
            if (hi >= 1 && (size_t)hi <= open_files.size()) {
                OpenFile& f = open_files[(size_t)hi - 1];
                const int64_t total = f.table ? (int64_t)f.entries.size() * 4 : (int64_t)f.bytes.size();
                int64_t base = 0;
                const int org = (int)a[2];
                if (org == 1) base = (int64_t)(f.table ? f.table_cursor : f.cursor);
                else if (org == 2) base = total;
                int64_t next = base + (int64_t)(int32_t)a[1] * 4;
                if (next < 0) next = 0;
                if (next > total) next = total;
                if (f.table) { f.table_cursor = (size_t)next; f.cursor = std::min(f.table_cursor, f.bytes.size()); }
                else { f.cursor = (size_t)next; }
                out = 1;
            }
            vars[param] = out; return;
        }
        case 0x120022: {  // file_string(handle, entry, dst_dyn) -> handle with string stored
            const auto a = take(3);
            uint32_t out = 0;
            const int hi = (int)a[0];
            if (hi >= 1 && (size_t)hi <= open_files.size()) {
                OpenFile& f = open_files[(size_t)hi - 1];
                const uint32_t off = a[1] & 0x7fffffffu;
                auto it = f.strings.find(off);
                const std::string val = it == f.strings.end() ? std::string() : it->second;
                if (is_dyn_str(a[2])) { ensure_dyn(a[2] & 0x0fffffffu); dyn_strings[a[2] & 0x0fffffffu] = val; out = a[2]; }
                else out = alloc_dyn_str(val);
            }
            vars[param] = out; return;
        }
        case 0x120023: { (void)take(1); vars[param] = 1; return; }  // set_last_process
        case 0x120024: {  // sz_buf(section, key, default, dst_dyn, filename) -> dyn handle
            const auto a = take(5);
            const std::string def = resolve_str(a[2]);
            std::string val = def;
            const std::string file = resolve_str(a[4]);
            if (file.empty() || (lower_ascii_str(file).size() >= 4 && lower_ascii_str(file).substr(lower_ascii_str(file).size() - 4) == ".ini")) {
                std::string found; if (ini_lookup(resolve_str(a[0]), resolve_str(a[1]), &found)) val = found;
            }
            uint32_t out = 0;
            if (is_dyn_str(a[3])) { ensure_dyn(a[3] & 0x0fffffffu); dyn_strings[a[3] & 0x0fffffffu] = val; out = a[3]; }
            else out = alloc_dyn_str(val);
            vars[param] = out; return;
        }
        case 0x120025: {  // getprivateprofileint(section, key, default, filename)
            const auto a = take(4);
            uint32_t out = a[2];
            const std::string file = resolve_str(a[3]);
            const std::string lf = lower_ascii_str(file);
            if (file.empty() || (lf.size() >= 4 && lf.substr(lf.size() - 4) == ".ini")) {
                std::string found;
                if (ini_lookup(resolve_str(a[0]), resolve_str(a[1]), &found) && !found.empty()) {
                    char* end = nullptr; long v = std::strtol(found.c_str(), &end, 0);
                    if (end && end != found.c_str()) out = (uint32_t)(int32_t)v;
                }
            }
            vars[param] = out; return;
        }
        case 0x120026: {  // write_private_profile_int(section, key, value, filename) — in-memory shadow
            const auto a = take(4);
            ini_data[lower_ascii_str(resolve_str(a[0]))][lower_ascii_str(resolve_str(a[1]))] = std::to_string((int32_t)a[2]);
            vars[param] = 1; return;
        }
        case 0x120027: {  // write_private_profile_string(section, key, value, filename)
            const auto a = take(4);
            ini_data[lower_ascii_str(resolve_str(a[0]))][lower_ascii_str(resolve_str(a[1]))] = resolve_str(a[2]);
            vars[param] = 1; return;
        }
        case 0x120028: { (void)take(1); vars[param] = 1; return; }  // access_clear
        case 0x120061: case 0x120062: {  // 2-arg string helpers (diagnostic)
            const auto a = take(2);
            if (std::getenv("VG_PAC_DBG_EXTCALL")) std::fprintf(stderr, "[ext] cmd=0x%x a=0x%x b=0x%x str=[%s]\n", c, a[0], a[1], resolve_str(a[0]).c_str());
            vars[param] = 0; return;
        }
        case 0x120063: {  // 1-arg (diagnostic)
            const uint32_t a = pop();
            if (std::getenv("VG_PAC_DBG_EXTCALL")) std::fprintf(stderr, "[ext] cmd=0x120063 a=0x%x str=[%s]\n", a, resolve_str(a).c_str());
            vars[param] = 0; return;
        }
        // ---- R7-06 save extcalls (minimal read/write of SoftPAL save family) ----
        case 0x0a0000: {  // save(slot, remember)
            const auto a = take(2);
            const int slot = (int)a[0];
            int ok = 0;
            if (save_dir.empty()) {
                std::vector<uint8_t> blob; if (serialize_save(blob)) { last_save_snapshot = blob; ++n_saves_written; ok = 1; }
            } else if (save_slot_file(save_dir, slot)) ok = 1;
            log_audio("save slot=" + std::to_string(slot) + " ok=" + std::to_string(ok));
            vars[param] = (uint32_t)ok; return;
        }
        case 0x0a0001: {  // load(slot)
            const int slot = (int)pop();
            int ok = 0;
            if (save_dir.empty()) {
                if (!last_save_snapshot.empty() && restore_save(last_save_snapshot)) { ++n_saves_read; ok = 1; }
            } else if (load_slot_file(save_dir, slot)) ok = 1;
            log_audio("load slot=" + std::to_string(slot) + " ok=" + std::to_string(ok));
            vars[param] = (uint32_t)ok; return;
        }
        case 0x0a0019: {  // savesystemdata()
            if (!save_dir.empty()) { write_system_and_config(save_dir); ++n_saves_written; }
            vars[param] = 1; return;
        }
        case 0x0a0002: { const auto a = take(1); save_title_value = a[0]; vars[param] = 1; return; }  // save_set_title
        case 0x0a0012: { (void)take(1); vars[param] = 1; return; }  // save_thumbnail_mosaic_set
        case 0x0a0018: { (void)take(1); vars[param] = 1; return; }
        case 0x0a0016: { vars[param] = 0; return; }
        case 0x0a0004: { (void)take(2); vars[param] = 1; return; }
        default: break;
    }
    const Sv20BuiltinInfo* info = sv20_builtin_info(c);
    int pops = info ? info->pops : 0; int pushes = info ? info->pushes : 0;
    for (int i = 0; i < pops; ++i) pop();
    if (param < vars.size()) vars[param] = 0;
    for (int i = 0; i < pushes; ++i) push(0);
}

Sv20Vm::Sv20Vm() : impl_(new Impl()) {}
Sv20Vm::~Sv20Vm() = default;

bool Sv20Vm::load(const OverlaySource& ov) {
    stats_ = Sv20Stats{};
    auto read = [&](const char* name, std::vector<uint8_t>& out, OverlayReadProvenance* prov = nullptr) { return ov.read_file(name, out, prov, nullptr); };
    OverlayReadProvenance sp, tp;
    if (!read("Script.src", script_plain, &sp)) { stats_.error = "Script.src not found"; return false; }
    stats_.script_layer = sp.layer;
    stats_.script_bytes = (int)script_plain.size();
    if (script_plain.size() < 12 || std::memcmp(script_plain.data(), "Sv20", 4) != 0) { stats_.error = "Script.src bad magic"; return false; }
    stats_.entry_pc = sv20_rd32(script_plain, 8);
    impl_->S = script_plain;

    // ---- Text.dat (loose patch wins via overlay; CN loose tables are GBK, originals CP932) ----
    std::vector<uint8_t> traw;
    const bool have_text = read("Text.dat", traw, &tp);
    if (have_text) stats_.text_layer = tp.layer;
    const bool text_loose = have_text && tp.layer.rfind("loose-patch", 0) == 0;
    if (have_text && traw.size() >= 16) {
        text_decrypted.assign(traw.begin() + 16, traw.end());
        pac_sv20_decrypt(text_decrypted.data(), text_decrypted.size());
        impl_->orig_text_offsets.clear();
        // Red Moon CHS.TBL: 61,440 little-endian u16 entries. ASCII bytes pass through;
        // non-ASCII text is stored as big-endian 2-byte custom codes that index this table;
        // each entry is the GBK code (2 bytes BE, or 1 ASCII byte) of the Chinese glyph.
        std::vector<uint8_t> chs_raw;
        const bool have_chs = text_loose && read("CHS.TBL", chs_raw) && chs_raw.size() >= 4;
        if (have_chs) stats_.chs_table_entries = (int)(chs_raw.size() / 2);
        const size_t n = text_decrypted.size();
        size_t pos = 0; int64_t last_id = -1; int parsed = 0;
        while (pos + 4 <= n) {
            const uint32_t id = sv20_rd32(text_decrypted, pos);
            if (!(last_id < 0 ? id == 0 : (id > (uint32_t)last_id && id <= (uint32_t)last_id + 64))) { ++pos; continue; }
            pos += 4;
            const size_t start = pos; while (pos < n && text_decrypted[pos] != 0) ++pos;
            const size_t len = pos - start;
            std::string utf8; TextEncoding enc = text_loose ? TextEncoding::Gbk : TextEncoding::Cp932;
            bool cfg_done = false;
            if (impl_->vcfg_ && impl_->vcfg_->text.has_encoding) {
                // External explicit encoding wins over auto-detection (game_config: json > env).
                std::string out; TextEncoding used = TextEncoding::Unknown;
                if (game_config_decode_text(*impl_->vcfg_, text_decrypted.data() + start, len, out, &used, nullptr)) {
                    utf8 = out; enc = used; cfg_done = true; impl_->config_encoding_used_ = true;
                } else {
                    utf8.assign((const char*)text_decrypted.data() + start, len); enc = used; cfg_done = true; ++stats_.text_decode_failed;
                }
            }
            auto try_dec = [&](TextEncoding e) -> bool { std::string t; if (!decode_text_strict(text_decrypted.data() + start, len, e, t, nullptr)) return false; utf8 = t; enc = e; return true; };
            auto has_kana = [](const std::string& u8) { for (uint32_t c : utf8_codepoints(u8)) if (c >= 0x3040u && c <= 0x30FFu) return true; return false; };
            if (cfg_done) { /* encoded with game_config explicit setting */ }
            else if (text_loose) {
                // The loose CN table rewrites most records as GBK but keeps untouched records
                // byte-identical CP932. Decide per string: CP932 kana => CP932, otherwise a
                // strict GBK decode wins, then CP932, then UTF-8. (Strict decoders only.)
                std::string jp, cn;
                const bool jp_ok = decode_text_strict(text_decrypted.data() + start, len, TextEncoding::Cp932, jp, nullptr);
                const bool gb_ok = decode_text_strict(text_decrypted.data() + start, len, TextEncoding::Gbk, cn, nullptr);
                if (!len) { utf8.clear(); enc = TextEncoding::Gbk; }
                else if (jp_ok && has_kana(jp)) { utf8 = jp; enc = TextEncoding::Cp932; }
                else if (have_chs && [&]() -> bool {
                    // Map custom big-endian 2-byte codes through CHS.TBL, then strict GBK.
                    std::vector<uint8_t> mapped; bool used = false;
                    for (size_t k = 0; k < len;) {
                        const uint8_t v = text_decrypted[start + k];
                        if (v < 0x80) { mapped.push_back(v); ++k; continue; }
                        if (k + 1 >= len) return false;
                        const uint32_t code = ((uint32_t)v << 8) | text_decrypted[start + k + 1];
                        if ((size_t)(code + 1) * 2 > chs_raw.size()) return false;
                        const uint16_t m = rd16(chs_raw.data() + (size_t)code * 2);
                        if (!m) return false;
                        if (m >= 0x100) { mapped.push_back((uint8_t)(m >> 8)); mapped.push_back((uint8_t)(m & 0xff)); }
                        else mapped.push_back((uint8_t)m);
                        used = true; k += 2;
                    }
                    if (!used) return false;
                    std::string chs_utf8;
                    if (!decode_text_strict(mapped.data(), mapped.size(), TextEncoding::Gbk, chs_utf8, nullptr)) return false;
                    utf8 = chs_utf8; enc = TextEncoding::Gbk; ++stats_.text_chs_mapped; return true;
                }()) { /* decoded through CHS.TBL */ }
                else if (gb_ok) { utf8 = cn; enc = TextEncoding::Gbk; }
                else if (jp_ok) { utf8 = jp; enc = TextEncoding::Cp932; }
                else if (try_dec(TextEncoding::Utf8)) { /* utf8 */ }
                else { utf8.assign((const char*)text_decrypted.data() + start, len); enc = TextEncoding::Gbk; ++stats_.text_decode_failed; }
            } else {
                if (!try_dec(TextEncoding::Cp932)) { if (!try_dec(TextEncoding::Gbk)) { utf8.assign((const char*)text_decrypted.data() + start, len); enc = TextEncoding::Cp932; ++stats_.text_decode_failed; } }
            }
            if (texts.size() <= id) { texts.resize(id + 1); text_enc.resize(id + 1, 0); text_from_loose.resize(id + 1, 0); }
            texts[id] = utf8; text_enc[id] = enc == TextEncoding::Gbk ? 1 : 0; text_from_loose[id] = text_loose ? 1 : 0;
            if (enc == TextEncoding::Gbk) ++stats_.text_gbk; else ++stats_.text_cp932;
            ++parsed; last_id = (int64_t)id;
            if (pos < n) ++pos;
        }
        stats_.text_entries = parsed;
        // R12-08: optional original table beside a loose CN Text.dat (TEXT_ORIG.DAT in the loose
        // patch dir) -> header offset to record id map.  Fan-patch Text.dat tables (RE:D / 刹那)
        // were re-packed at different offsets while the script still carries offsets into the
        // original table; mapping offset->id keeps names and bodies resolved against the
        // translated strings by id.  Absent file = previous behaviour (loose tables aligned to
        // their own script, e.g. 白刃 / 红月 / 伊吕波).
        if (text_loose) {
            std::vector<uint8_t> oraw;
            if (read("TEXT_ORIG.DAT", oraw) && oraw.size() >= 16) {
                std::vector<uint8_t> odec(oraw.begin() + 16, oraw.end());
                pac_sv20_decrypt(odec.data(), odec.size());
                const size_t on = odec.size(); size_t opos = 0; int64_t olast = -1;
                while (opos + 4 <= on) {
                    const uint32_t oid = sv20_rd32(odec, opos);
                    if (!(olast < 0 ? oid == 0 : (oid > (uint32_t)olast && oid <= (uint32_t)olast + 64))) { ++opos; continue; }
                    impl_->orig_text_offsets[(uint32_t)opos] = oid;
                    opos += 4; while (opos < on && odec[opos] != 0) ++opos; if (opos < on) ++opos;
                    olast = (int64_t)oid;
                }
                if (std::getenv("VG_PAC_DBG_TEXT")) std::fprintf(stderr, "[text] orig offset map entries=%zu\n", impl_->orig_text_offsets.size());
            }
        }
        // count entries whose raw bytes differ from the original archive Text.dat (loose patch coverage)
        std::vector<uint8_t> orig; OverlayReadProvenance op;
        if (text_loose && ov.read_file("archive:data.pac/Text.dat", orig, &op, nullptr)) {
            // some overlay builds address archive-qualified names; fall back silently otherwise
            if (orig.size() >= 16) {
                orig.erase(orig.begin(), orig.begin() + 16); pac_sv20_decrypt(orig.data(), orig.size());
            }
        }
    }
    (void)text_loose;

    // ---- other tables ----
    auto load_table = [&](const char* name, std::vector<uint8_t>& out) -> bool {
        std::vector<uint8_t> raw; if (!read(name, raw)) return false;
        if (raw.size() < 16) { out.clear(); return false; }
        out.assign(raw.begin() + 16, raw.end()); pac_sv20_decrypt(out.data(), out.size()); return true;
    };
    if (load_table("Mem.dat", mem_decrypted)) { impl_->memd = mem_decrypted; stats_.mem_bytes = (int)mem_decrypted.size(); }
    if (load_table("Point.dat", point_decrypted)) {
        impl_->point_count = (uint32_t)(point_decrypted.size() / 4);
        impl_->point_values.resize(impl_->point_count);
        for (uint32_t i = 0; i < impl_->point_count; ++i) impl_->point_values[i] = sv20_rd32(point_decrypted, (size_t)i * 4);
        point_table = impl_->point_values;
        stats_.points = (int)impl_->point_count; stats_.point_entries = (int)impl_->point_count;
    }
    if (load_table("Graphic.dat", graphic_decrypted)) stats_.graphic_entries = (int)graphic_decrypted.size() / 0x30;
    {
        // File.dat: "$FILE_LIST__" header, u32 slot count at +0x0c, fixed-stride name slots from +0x10.
        std::vector<uint8_t> raw;
        if (read("File.dat", raw) && raw.size() >= 16) {
            const uint32_t cnt = sv20_rd32(raw, 12);
            file_decrypted.assign(raw.begin() + 16, raw.end());
            // R9-03: newer builds (e.g. file header "_FILE_LIST__") ship File.dat unencrypted.
            // Choose the plaintext interpretation when the encrypted one does not yield printable slots.
            auto printable_score = [](const std::vector<uint8_t>& b, size_t n) {
                int sc = 0; const size_t lim = std::min(n, b.size());
                for (size_t i = 0; i < lim; ++i) sc += (b[i] == 0 || (b[i] >= 0x20 && b[i] < 0x7f)) ? 1 : 0;
                return sc;
            };
            const int raw_score = printable_score(file_decrypted, 64);
            if (raw_score < 48) pac_sv20_decrypt(file_decrypted.data(), file_decrypted.size());
            else stats_.file_plain = 1;
            if (cnt && file_decrypted.size() >= (size_t)cnt && file_decrypted.size() % (size_t)cnt == 0) {
                impl_->file_stride_ = (uint32_t)(file_decrypted.size() / (size_t)cnt);
                stats_.file_entries = (int)cnt;
            } else {
                impl_->file_stride_ = 32;
                stats_.file_entries = (int)(file_decrypted.size() / 32);
            }
            impl_->file_dec_ = &file_decrypted;
        }
    }
    // R10-09: load the PAL bitmap font (DEFAULT_FONT.DAT) for dialogue/name rendering.
    impl_->load_pal_font([&](const char* name, std::vector<uint8_t>& out) { return read(name, out); });
    stats_.pal_font_glyphs = impl_->pal_font.glyph_count;
    stats_.pal_font_ready = impl_->pal_font.ready ? 1 : 0;
    stats_.loaded = true;
    return true;
}

void Sv20Vm::reset(uint32_t entry_pc) {
    impl_->pc = entry_pc; impl_->stk.clear(); impl_->frames.clear(); impl_->argstk.clear(); impl_->mbase = 0; impl_->midx = 0; impl_->temp = 0;
    std::fill(impl_->vars.begin(), impl_->vars.end(), 0);
    std::fill(impl_->mem.begin(), impl_->mem.end(), 0);
    std::fill(impl_->a1.begin(), impl_->a1.end(), 0);
    std::fill(impl_->a2.begin(), impl_->a2.end(), 0);
    impl_->halted = false; impl_->halt_reason.clear(); impl_->tick = 0; impl_->invokes.clear();
    impl_->keys_on = impl_->keys_push = impl_->keys_pull = 0;
    impl_->async_on = impl_->async_push = 0;
    impl_->wait_sync_begin_ms = impl_->wait_sync_release_ms = 0; impl_->wait_time_stack.clear(); impl_->pending_callbacks.clear();
    impl_->th = Impl::ThreadCtx{}; impl_->in_thread = false; impl_->thread_wait_req = 0; impl_->thread_wait_arg = 0;
    impl_->thread_slices = impl_->thread_steps = impl_->thread_exits = 0;
    impl_->blocked = false; impl_->block_reason.clear();
    impl_->buttons.clear(); impl_->sprites.clear(); impl_->locked_groups.clear(); impl_->group_push_index.clear();
    impl_->dyn_strings.clear(); impl_->dyn_cursor = 0; impl_->btn_seq = 0; impl_->spr_seq = 0;
    impl_->n_buttons_clicked = impl_->n_callbacks = impl_->n_sprites_loaded = 0;
    impl_->n_bgm_plays = impl_->n_se_plays = impl_->n_voice_plays = impl_->n_saves_written = impl_->n_saves_read = 0;
    // R9-03: stop every PCM lane and drop decoded clips on reset (res_loader_ is preserved).
    impl_->bgm_ch = Impl::AudioChannel{}; impl_->bgm_preload = Impl::AudioChannel{}; impl_->voice_ch = Impl::AudioChannel{};
    impl_->se_chs.clear(); impl_->pcm_cache.clear(); impl_->se_slot_names.fill(std::string());
    impl_->bgm_volume = impl_->se_volume = impl_->voice_volume = impl_->master_volume = 100; impl_->bgm_muted = false;
    impl_->n_bgm_decoded = impl_->n_voice_decoded = impl_->n_se_decoded = 0;
    impl_->n_bgm_decode_failed = impl_->n_voice_decode_failed = impl_->n_se_decode_failed = 0;
    impl_->last_bgm_pcm_frames = impl_->last_voice_pcm_frames = 0;
    impl_->mixed_frames = impl_->clipped_samples = 0; impl_->mixed_peak = 0;
    impl_->open_files.clear(); impl_->ini_data.clear(); impl_->ini_loaded = false;
    impl_->n_openfile_ok = impl_->n_openfile_fail = impl_->n_readfile_calls = 0;
    impl_->resource_names_ = &resource_names; impl_->audio_events_ = &audio_events;
    resource_names.clear(); audio_events.clear(); impl_->bgm_name.clear(); impl_->last_se_name.clear(); impl_->last_voice_name.clear();
    impl_->save_title_value = 0; impl_->last_save_snapshot.clear();
    impl_->printf_log_ = &printf_log; impl_->event_log_ = &event_log; impl_->text_shown_ids_ = &text_shown_ids; impl_->texts_ = &texts;
    impl_->dialogue_log_ = &dialogue_log; impl_->scene_lines_ = &scene_lines; impl_->wait_click_pending_ = &wait_click_pending;
    impl_->cur_name_ = &cur_name; impl_->cur_text_ = &cur_text; impl_->text_visible_ = &text_visible;
    impl_->text_dec_ = &text_decrypted;
    impl_->last_text_value = impl_->last_name_value = 0;
    impl_->n_text_calls = impl_->n_text_shown = impl_->n_wait_clicks = impl_->n_dialogue_lines = 0;
    cur_name.clear(); cur_text.clear(); text_visible = false; dialogue_log.clear(); scene_lines.clear(); wait_click_pending = false;
}
void Sv20Vm::reset_to_point(uint32_t point_id) {
    uint32_t off = 0;
    const uint32_t pc_count = impl_->point_count;
    if (point_id > 0 && point_id < pc_count && pc_count > 0) off = impl_->point_values[pc_count - point_id];
    reset(12u + off);
}

bool Sv20Vm::step() {
    Impl& m = *impl_;
    if (m.halted) { stats_.halted = true; return false; }
    if (!m.pending_callbacks.empty()) {
        const uint32_t pid = m.pending_callbacks.front();
        m.pending_callbacks.erase(m.pending_callbacks.begin());
        const uint32_t target = 12u + m.pt(pid);
        if (target != 12u || pid == 0) {
            if (pid < m.point_count || m.point_count == 0) {
                m.frames.push_back(m.pc);
                m.pc = target;
                if (m.event_log_) { char b[64]; std::snprintf(b, sizeof b, "callback point=%u pc=0x%x", pid, target); m.event_log_->push_back(b); }
            }
        }
    }
    const size_t N = m.S.size();
    if (m.pc + 4 > N) { m.halted = true; m.halt_reason = "pc out of range"; stats_.halted = true; stats_.halt_reason = m.halt_reason; return false; }
    const uint32_t pc0 = m.pc; const uint32_t cmd = m.rd();
    const uint32_t g = cmd >> 16, lo = cmd & 0xffffu;
    const char* wmem_env = std::getenv("VG_PAC_WATCH_MEM");
    const uint32_t wmem_idx = wmem_env ? (uint32_t)std::strtoul(wmem_env, nullptr, 0) : 0xffffffffu;
    uint32_t wmem_old = (wmem_env && wmem_idx != 0xffffffffu) ? m.memd_read(wmem_idx) : 0;
    if (const char* tfp = std::getenv("VG_PAC_TRACE")) {
        static const uint64_t trace_start = [] { const char* e = std::getenv("VG_PAC_TRACE_START"); return e ? (uint64_t)std::strtoull(e, nullptr, 10) : 0ull; }();
        static const uint64_t trace_limit = [] { const char* e = std::getenv("VG_PAC_TRACE_LIMIT"); return e ? (uint64_t)std::strtoull(e, nullptr, 10) : 3000ull; }();
        if (stats_.steps >= trace_start && stats_.steps < trace_start + trace_limit) {
            if (FILE* tf = std::fopen(tfp, stats_.steps == trace_start ? "w" : "a")) {
                std::fprintf(tf, "%x\n", pc0);
                std::fclose(tf);
            }
        }
    }
    ++stats_.steps;
    if (const char* wp = std::getenv("VG_PAC_WATCH_PC")) {
        const uint32_t watch = (uint32_t)std::strtoul(wp, nullptr, 16);
        if (pc0 == watch) {
            std::fprintf(stderr, "[watch] pc=%x step=%llu tick=%u mbase=%u v0=%u v1=%u v2=%u v3=%u argtop=%u stksize=%zu m45f=%x m45e=%x temp=%u param=%u\n", pc0,
                         (unsigned long long)stats_.steps, m.tick, m.mbase, m.vars[0], m.vars[1], m.vars[2], m.vars[3],
                         m.argstk.empty() ? 0 : m.argstk.back(), m.stk.size(), m.memd_read(0x45f), m.memd_read(0x45e), m.temp, m.param);
            std::fprintf(stderr, "[watch2] x1[0]=%u x1[85..88]=%u,%u,%u,%u x2[250]=%x x2[251]=%x x2[263]=%u x2[0]=%x x2[1]=%x\n",
                         m.a1[0], m.a1[85], m.a1[86], m.a1[87], m.a1[88], m.a2[250], m.a2[251], m.a2[263], m.a2[0], m.a2[1]);
        }
    }
    if (g != 1) { m.halted = true; m.halt_reason = "bad top-level command"; stats_.halted = true; stats_.halt_reason = m.halt_reason; return false; }
    auto jmp_pt = [&](uint32_t idx) { m.pc = 12u + m.pt(idx); };
    switch (lo) {
        case 0x01: { uint32_t a = m.rd(), b = m.rd(); m.set(a, m.get(b)); break; }
        case 0x02: { uint32_t a = m.rd(), b = m.rd(); m.set(a, m.get(a) + m.get(b)); break; }
        case 0x03: { uint32_t a = m.rd(), b = m.rd(); m.set(a, m.get(a) - m.get(b)); break; }
        case 0x04: { uint32_t a = m.rd(), b = m.rd(); m.set(a, m.get(a) * m.get(b)); break; }
        case 0x05: { uint32_t a = m.rd(), b = m.rd(); int32_t d = (int32_t)m.get(b); if (d) m.set(a, (uint32_t)((int32_t)m.get(a) / d)); break; }
        case 0x06: { uint32_t a = m.rd(), b = m.rd(); m.set(a, m.get(a) & m.get(b)); break; }
        case 0x07: { uint32_t a = m.rd(), b = m.rd(); m.set(a, m.get(a) | m.get(b)); break; }
        case 0x08: { uint32_t a = m.rd(), b = m.rd(); m.set(a, m.get(a) ^ m.get(b)); break; }
        case 0x09: { uint32_t t = m.rd(); jmp_pt(m.get(t)); break; }
        case 0x0a: { uint32_t idx = sv20_rd32(m.S, m.pc); m.pc += 4; uint32_t t = m.rd(); if (m.get(t) == 0) jmp_pt(idx); break; }
        case 0x0b: { uint32_t t = m.rd(); uint32_t idx = m.get(t); m.frames.push_back(m.pc); jmp_pt(idx); break; }
        case 0x0c: { uint32_t a = m.rd(), b = m.rd(); m.set(a, m.get(a) == m.get(b) ? 1 : 0); break; }
        case 0x0d: { uint32_t a = m.rd(), b = m.rd(); m.set(a, m.get(a) != m.get(b) ? 1 : 0); break; }
        case 0x0e: { uint32_t a = m.rd(), b = m.rd(); m.set(a, (int32_t)m.get(a) <= (int32_t)m.get(b) ? 1 : 0); break; }
        // Comparison opcode order (SoftPAL Sv20): 0x0e <=, 0x0f >=, 0x10 <, 0x11 >.
        case 0x0f: { uint32_t a = m.rd(), b = m.rd(); m.set(a, (int32_t)m.get(a) >= (int32_t)m.get(b) ? 1 : 0); break; }
        case 0x10: { uint32_t a = m.rd(), b = m.rd(); m.set(a, (int32_t)m.get(a) < (int32_t)m.get(b) ? 1 : 0); break; }
        case 0x11: { uint32_t a = m.rd(), b = m.rd(); m.set(a, (int32_t)m.get(a) > (int32_t)m.get(b) ? 1 : 0); break; }
        case 0x12: { uint32_t a = m.rd(), b = m.rd(); m.set(a, (m.get(a) || m.get(b)) ? 1 : 0); break; }
        case 0x13: { uint32_t a = m.rd(), b = m.rd(); m.set(a, (m.get(a) && m.get(b)) ? 1 : 0); break; }
        case 0x14: { uint32_t a = m.rd(); m.set(a, m.get(a) == 0 ? 1 : 0); break; }
        case 0x15: { m.halted = true; m.halt_reason = "script halt"; break; }
        case 0x16: break;
        case 0x17: { uint32_t c = sv20_rd32(m.S, m.pc); m.pc += 4; m.param = sv20_rd32(m.S, m.pc); m.pc += 4; ++stats_.invokes; m.invoke(c); break; }
        case 0x18: { if (!m.frames.empty()) { m.pc = m.frames.back(); m.frames.pop_back(); } else { m.halted = true; m.halt_reason = "ret with empty call stack"; } break; }
        case 0x19: { m.last_text_value = 0; m.last_name_value = 0; if (m.cur_text_) m.cur_text_->clear(); if (m.cur_name_) m.cur_name_->clear(); if (m.text_visible_) *m.text_visible_ = false; if (m.wait_click_pending_) *m.wait_click_pending_ = false; break; }
        case 0x1a: { uint32_t a = m.rd(), b = m.rd(); int32_t x = (int32_t)m.get(a), y = (int32_t)m.get(b); if (y) m.set(a, (uint32_t)(x - (x / y) * y)); break; }
        case 0x1b: { uint32_t a = m.rd(), b = m.rd(); m.set(a, m.get(a) << (m.get(b) & 31)); break; }
        case 0x1c: { uint32_t a = m.rd(), b = m.rd(); m.set(a, (uint32_t)((int32_t)m.get(a) >> (m.get(b) & 31))); break; }
        case 0x1d: { uint32_t a = m.rd(); m.set(a, (uint32_t)(-(int32_t)m.get(a))); break; }
        case 0x1e: { uint32_t a = m.rd(); m.set(a, m.pop()); break; }
        case 0x1f: { uint32_t a = m.rd(); m.push(m.get(a)); break; }
        case 0x20: {  // pack_args(n): pop n values into the argument stack, push new top
            uint32_t a = m.rd(); uint32_t n = m.get(a);
            if (n > m.stk.size()) n = (uint32_t)m.stk.size();
            if (m.argstk.size() + n > (1u << 20)) { m.halted = true; m.halt_reason = "arg stack overflow"; break; }
            for (uint32_t i = 0; i < n; ++i) m.argstk.push_back(m.pop());
            m.push((uint32_t)m.argstk.size());
            break;
        }
        case 0x21: {  // drop_args(n): shrink argument stack and consume the packed top marker
            uint32_t a = m.rd(); uint32_t n = m.get(a);
            if (n > m.argstk.size()) n = (uint32_t)m.argstk.size();
            m.argstk.resize(m.argstk.size() - n);
            m.pop();
            break;
        }
        default: m.halted = true; m.halt_reason = "unimplemented group-1 opcode"; break;
    }
    if (wmem_env && wmem_idx != 0xffffffffu) {
        const uint32_t now = m.memd_read(wmem_idx);
        if (now != wmem_old) std::fprintf(stderr, "[wmem] idx=%x pc=%x step=%llu %x -> %x\n", wmem_idx, pc0, (unsigned long long)stats_.steps, wmem_old, now);
    }
    if (std::getenv("VG_PAC_WATCH_MBASE")) {
        static uint32_t prev_mbase = 0;
        if (m.mbase != prev_mbase) {
            std::fprintf(stderr, "[mbase] pc=%x step=%llu %x -> %x (op lo=%x)\n", pc0, (unsigned long long)stats_.steps, prev_mbase, m.mbase, lo);
            prev_mbase = m.mbase;
        }
    }
    if (m.halted) { stats_.halted = true; stats_.halt_reason = m.halt_reason; }
    (void)pc0;
    return !m.halted;
}

// R11-08: run one per-frame slice of the native script thread (softpal-rs: run_thread_slice, budget
// min(instructions_per_frame, 64)). The thread owns vars/stack/arg-stack/MBASE/frames; shared memory
// banks, buttons, sprites and the clock stay live. Waits yield only the thread.
void Sv20Vm::thread_slice() {
    Impl& m = *impl_;
    Impl::ThreadCtx& t = m.th;
    if (!t.running || t.pc < 12u || (size_t)t.pc + 4 > m.S.size()) return;
    const bool dbg = std::getenv("VG_PAC_DBG_THREAD") != nullptr;
    if (t.wait_kind == 1) {
        if (t.wait_frames > 0) { --t.wait_frames; return; }
        t.wait_kind = 0;
    } else if (t.wait_kind == 2) {
        if (m.tick < t.wait_until) return;
        t.wait_kind = 0;
    } else if (t.wait_kind == 3) {
        if (!(m.keys_push & (1u << 23))) return;
        t.wait_kind = 0;
    } else if (t.wait_kind == 4) {
        if (!(m.keys_push & (1u << 23)) && m.tick < t.wait_until) return;
        t.wait_kind = 0;
    }
    if (m.in_thread) return;
    const uint32_t main_pc = m.pc, main_mbase = m.mbase, main_param = m.param;
    const bool main_halted = m.halted, main_blocked = m.blocked;
    const std::string main_halt_reason = m.halt_reason, main_block_reason = m.block_reason;
    std::swap(m.vars, t.vars); std::swap(m.stk, t.stk); std::swap(m.argstk, t.argstk); std::swap(m.frames, t.frames);
    m.pc = t.pc; m.mbase = t.mbase; m.param = t.param;
    m.halted = false; m.halt_reason.clear(); m.blocked = false; m.block_reason.clear();
    m.in_thread = true; m.thread_wait_req = 0; m.thread_wait_arg = 0;
    ++m.thread_slices;
    const int budget = 64;
    int n = 0;
    for (; n < budget; ++n) {
        if (!m.th.running) break;
        const uint32_t pc_before = m.pc;
        const bool cont = step();
        ++m.thread_steps;
        if (dbg) std::fprintf(stderr, "[thread] pc=0x%x -> 0x%x wait=%d halted=%d\n", pc_before, m.pc, m.thread_wait_req, m.halted ? 1 : 0);
        (void)pc_before;
        if (m.thread_wait_req) break;
        if (!cont || m.halted) { m.th.running = false; ++m.thread_exits; break; }
    }
    if (m.th.running && m.thread_wait_req) {
        if (m.thread_wait_req == 1) { t.wait_kind = 1; t.wait_frames = 1; }
        else if (m.thread_wait_req == 2) { t.wait_kind = 2; t.wait_until = m.tick + (m.thread_wait_arg ? m.thread_wait_arg : 1u); }
        else if (m.thread_wait_req == 3) { t.wait_kind = 3; }
        else if (m.thread_wait_req == 4) { t.wait_kind = 4; t.wait_until = m.tick + (m.thread_wait_arg ? m.thread_wait_arg : 1u); }
    }
    t.pc = m.pc; t.mbase = m.mbase; t.param = m.param;
    std::swap(m.vars, t.vars); std::swap(m.stk, t.stk); std::swap(m.argstk, t.argstk); std::swap(m.frames, t.frames);
    m.pc = main_pc; m.mbase = main_mbase; m.param = main_param;
    m.halted = main_halted; m.halt_reason = main_halt_reason; m.blocked = main_blocked; m.block_reason = main_block_reason;
    m.in_thread = false; m.thread_wait_req = 0; m.thread_wait_arg = 0;
    if (!m.th.running) {
        if (dbg) std::fprintf(stderr, "[thread] stopped (point=%d)\n", m.th.last_id);
        m.th.wait_kind = 0; m.th.vars.clear(); m.th.stk.clear(); m.th.argstk.clear(); m.th.frames.clear();
    }
}

void Sv20Vm::run(int max_steps) {
    for (int i = 0; i < max_steps && !impl_->halted; ++i) if (!step()) break;
    stats_.pc = impl_->pc;
    stats_.distinct_invokes = (int)impl_->invokes.size();
    stats_.halted = impl_->halted; stats_.halt_reason = impl_->halt_reason;
    stats_.text_calls = impl_->n_text_calls; stats_.text_shown = impl_->n_text_shown; stats_.wait_clicks = impl_->n_wait_clicks;
    stats_.dialogue_lines = impl_->n_dialogue_lines; stats_.text_record = impl_->last_text_value; stats_.name_record = impl_->last_name_value;
    stats_.buttons_registered = (int)impl_->buttons.size();
    stats_.buttons_clicked = impl_->n_buttons_clicked; stats_.callback_points_run = impl_->n_callbacks;
    stats_.sprites_loaded = impl_->n_sprites_loaded;
    stats_.bgm_plays = impl_->n_bgm_plays; stats_.se_plays = impl_->n_se_plays; stats_.voice_plays = impl_->n_voice_plays;
    stats_.saves_written = impl_->n_saves_written; stats_.saves_read = impl_->n_saves_read;
    stats_.bgm_decoded = impl_->n_bgm_decoded; stats_.voice_decoded = impl_->n_voice_decoded; stats_.se_decoded = impl_->n_se_decoded;
    stats_.bgm_decode_failed = impl_->n_bgm_decode_failed; stats_.voice_decode_failed = impl_->n_voice_decode_failed; stats_.se_decode_failed = impl_->n_se_decode_failed;
    stats_.bgm_pcm_frames = impl_->last_bgm_pcm_frames; stats_.voice_pcm_frames = impl_->last_voice_pcm_frames;
    stats_.audio_sample_rate = impl_->mixed_frames ? Impl::kAudioRate : 0;
    stats_.audio_mixed_frames = impl_->mixed_frames; stats_.audio_peak = impl_->mixed_peak; stats_.audio_clipped = impl_->clipped_samples;
    stats_.interactive = impl_->interactive;
    stats_.pal_font_ready = impl_->pal_font.ready ? 1 : 0;
    stats_.pal_font_glyphs = impl_->pal_font.glyph_count;
    stats_.pal_font_texts = impl_->pal_font.draw_calls;
}

namespace {
std::string sv20_plain_text(const std::string& in) {
    std::string o; o.reserve(in.size());
    for (size_t i = 0; i < in.size();) {
        if (in[i] == '<') {
            const size_t e = in.find('>', i);
            if (e != std::string::npos && e - i <= 24) {
                const std::string tag = in.substr(i, e - i + 1);
                if (tag == "<br>" || tag == "<BR>") o += '\n';
                i = e + 1; continue;
            }
        }
        o += in[i++];
    }
    return o;
}
}  // namespace

bool Sv20Vm::render_dialogue(SoftSurface& surface, const SoftGlyphRaster& glyph, int width, int height) const {
    if (!text_visible || cur_text.empty() || width <= 0 || height <= 0) return false;
    const int box_x = 48, box_w = width - 96;
    const int box_h = std::min(height - 60, 236);
    const int box_y = height - box_h - 30;
    surface.fill_rect(box_x, box_y, box_w, box_h, 10, 18, 44, 196);
    surface.fill_rect(box_x, box_y, box_w, 2, 196, 206, 240, 220);
    surface.fill_rect(box_x, box_y + box_h - 2, box_w, 2, 196, 206, 240, 220);
    int ty = box_y + 14;
    const Impl& m = *impl_;
    // R10-09: PAL bitmap glyphs (DEFAULT_FONT.DAT) take priority when they cover the string;
    // CN/GBK text not present in the JP glyph set falls back to the platform raster.
    auto draw_line = [&](const std::string& raw, int py, const SoftTextStyle& st, int max_lines) -> bool {
        const std::string plain = sv20_plain_text(raw);
        if (m.pal_can_draw(plain)) { m.pal_draw_text(surface, plain, box_x + 28, py, box_w - 56, st, max_lines); return true; }
        if (glyph) { soft_draw_text(surface, glyph, plain, box_x + 28, py, box_w - 56, st, max_lines); return true; }
        return false;
    };
    if (!cur_name.empty()) {
        SoftTextStyle ns; ns.size = 28; ns.r = 255; ns.g = 224; ns.b = 132; ns.a = 255; ns.shadow = true;
        if (draw_line(cur_name, ty, ns, 1)) ty += 42;
    }
    SoftTextStyle ts; ts.size = 28; ts.r = 246; ts.g = 246; ts.b = 255; ts.a = 255; ts.shadow = true; ts.line_height = 38;
    if (!draw_line(cur_text, ty, ts, 5)) return false;
    return true;
}

bool Sv20Vm::render_scene(SoftSurface& surface, const SoftGlyphRaster& glyph, int width, int height, bool* drew_anything) const {
    const Impl& m = *impl_;
    bool any = false;
    std::vector<const Impl::SpriteState*> sp;
    for (const auto& kv : m.sprites) {
        const auto& s = kv.second;
        if (s.visible && s.img && s.alpha > 0) sp.push_back(&s);
    }
    std::sort(sp.begin(), sp.end(), [](const Impl::SpriteState* a, const Impl::SpriteState* b) {
        if (a->priority != b->priority) return a->priority < b->priority;
        return a->seq < b->seq;
    });
    for (const auto* s : sp) {
        if (s->name == "BK_BLACK") { surface.fill_rect(0, 0, width, height, 0, 0, 0, (uint8_t)s->alpha); any = true; continue; }
        surface.blit_bgra(*s->img, s->x, s->y, (uint8_t)s->alpha);
        any = true;
    }
    std::vector<const Impl::BtnState*> bt;
    for (const auto& kv : m.buttons) {
        const auto& b = kv.second;
        if (b.visible && b.img && b.alpha > 0) bt.push_back(&b);
    }
    std::sort(bt.begin(), bt.end(), [](const Impl::BtnState* a, const Impl::BtnState* b) { return a->seq < b->seq; });
    for (const auto* b : bt) {
        const int sw = std::min(b->w, b->img->width);
        const int sh = std::min(b->h, b->img->height);
        if (sw > 0 && sh > 0) { surface.blit_bgra_rect(*b->img, 0, 0, sw, sh, b->x, b->y, (uint8_t)b->alpha); any = true; }
    }
    bool dia = false;
    if (text_visible && !cur_text.empty()) dia = render_dialogue(surface, glyph, width, height);
    if (drew_anything) *drew_anything = any || dia;
    return any || dia;
}

uint32_t Sv20Vm::debug_var(uint32_t slot) const { return slot < impl_->vars.size() ? impl_->vars[slot] : 0; }
void Sv20Vm::mix_audio(AudioChunk& audio, uint32_t elapsed_ms) {
    Impl& m = *impl_;
    audio = AudioChunk{};
    if (elapsed_ms == 0 || elapsed_ms > 1000) elapsed_ms = elapsed_ms ? 16 : 0;
    if (!elapsed_ms) return;
    bool any = m.bgm_ch.active || m.voice_ch.active;
    for (const auto& ch : m.se_chs) if (ch.active) any = true;
    if (!any) return;
    const uint32_t frames = (uint32_t)((uint64_t)elapsed_ms * (uint64_t)Impl::kAudioRate / 1000ull);
    if (!frames) return;
    std::vector<int32_t> acc((size_t)frames * 2, 0);
    bool produced = false;
    auto add = [&](Impl::AudioChannel& ch, bool is_bgm) {
        if (!ch.active || !ch.pcm) return;
        OggPcm& p = *ch.pcm;
        const size_t total = p.frames();
        const int chn = p.channels;
        if (total == 0 || chn <= 0) { ch.active = false; return; }
        int vol = ch.volume;
        if (is_bgm && m.bgm_muted) vol = 0;
        const double gain = (double)vol * (double)m.master_volume / 10000.0;
        for (uint32_t i = 0; i < frames; ++i) {
            if (ch.pos >= total) {
                if (ch.loop) ch.pos = 0;
                else { ch.active = false; break; }
            }
            int32_t l, r;
            if (chn == 1) { l = r = p.pcm[ch.pos]; }
            else { l = p.pcm[ch.pos * (size_t)chn]; r = p.pcm[ch.pos * (size_t)chn + 1]; }
            acc[(size_t)i * 2] += (int32_t)((double)l * gain);
            acc[(size_t)i * 2 + 1] += (int32_t)((double)r * gain);
            ++ch.pos;
            produced = true;
        }
    };
    add(m.bgm_ch, true);
    add(m.voice_ch, false);
    for (auto& ch : m.se_chs) add(ch, false);
    for (auto it = m.se_chs.begin(); it != m.se_chs.end();) { if (!it->active) it = m.se_chs.erase(it); else ++it; }
    if (!produced) return;
    audio.sample_rate = Impl::kAudioRate;
    audio.channels = 2;
    audio.pcm.resize((size_t)frames * 2);
    for (size_t i = 0; i < acc.size(); ++i) {
        int32_t v = acc[i];
        if (v > 32767) { v = 32767; ++m.clipped_samples; }
        else if (v < -32768) { v = -32768; ++m.clipped_samples; }
        audio.pcm[i] = (int16_t)v;
        const int a = v < 0 ? -v : v;
        if (a > m.mixed_peak) m.mixed_peak = a;
    }
    m.mixed_frames += frames;
}
void Sv20Vm::set_interactive(bool on) { impl_->interactive = on; }
void Sv20Vm::set_config(const VgemuConfig* cfg) { impl_->vcfg_ = cfg; }
bool Sv20Vm::config_encoding_used() const { return impl_->config_encoding_used_; }
void Sv20Vm::set_save_dir(const std::string& dir) { impl_->save_dir = dir; }
bool Sv20Vm::save_slot_to(const std::string& dir, int slot) { if (dir.empty()) { std::vector<uint8_t> b; if (!impl_->serialize_save(b)) return false; impl_->last_save_snapshot = b; ++impl_->n_saves_written; return true; } return impl_->save_slot_file(dir, slot); }
bool Sv20Vm::load_slot_from(const std::string& dir, int slot) { if (dir.empty()) { if (impl_->last_save_snapshot.empty()) return false; if (!impl_->restore_save(impl_->last_save_snapshot)) return false; ++impl_->n_saves_read; return true; } return impl_->load_slot_file(dir, slot); }
void Sv20Vm::set_resource_loader(std::function<bool(const std::string&, std::vector<uint8_t>&)> loader) { impl_->res_loader_ = std::move(loader); }
void Sv20Vm::tick_advance(uint32_t ms) { impl_->tick += ms; }
void Sv20Vm::mouse_move(int x, int y) { impl_->mouse_x = x; impl_->mouse_y = y; }
void Sv20Vm::key_push(uint32_t bits) { impl_->keys_on |= bits; impl_->keys_push |= bits; impl_->keys_pull &= ~bits; }
void Sv20Vm::clear_input_edges() { impl_->keys_push = 0; impl_->keys_pull = 0; }
void Sv20Vm::begin_frame() {
    Impl& m = *impl_;
    m.keys_push = 0; m.keys_pull = 0; m.async_push = 0;
    // R11-08: system shortcut slots (category 0x0c) polled once per frame in ascending slot order;
    // the first matching enabled slot queues its script point as an interrupt (softpal-rs poll_button_input_state).
    if (!m.sys_buttons.empty()) {
        const uint32_t edges = m.keys_push | m.keys_on;
        for (int slot = 0; slot < 32; ++slot) {
            auto it = m.sys_buttons.find(slot);
            if (it == m.sys_buttons.end()) continue;
            const Impl::SysBtn& b = it->second;
            if (!b.enabled || b.image == 0) continue;
            bool match = false;
            switch (slot) {
                case 0: match = (edges & (1u << 24)) != 0; break;
                case 1: case 2: match = false; break;                      // wheel
                case 3: match = (edges & (1u << 23)) != 0; break;
                case 4: case 5: case 6: case 7: case 8: case 9: case 10: case 11: case 12: case 13: case 14: case 15:
                    match = (edges & (1u << (slot + 7))) != 0; break;
                case 16: match = (edges & 1u) != 0; break;
                case 17: case 18: case 19: case 20: match = (edges & (1u << (slot - 10))) != 0; break;
                default: match = true; break;
            }
            if (!match) continue;
            if (b.image > 0) {
                m.pending_callbacks.push_back(b.image);
                if (std::getenv("VG_PAC_DBG_SYSBTN")) std::fprintf(stderr, "[sysbtn] shortcut slot=%d -> point %u\n", slot, b.image);
            }
            break;
        }
    }
    if (m.blocked && m.block_reason != "wait_click" && m.block_reason != "text") { m.blocked = false; m.block_reason.clear(); }
}
bool Sv20Vm::blocked() const { return impl_->blocked; }
void Sv20Vm::mouse_release() { impl_->keys_on &= ~(1u << 23); impl_->keys_pull |= (1u << 23); impl_->async_on &= ~(1u << 1); }
bool Sv20Vm::mouse_click(int x, int y) {
    Impl& m = *impl_;
    m.mouse_x = x; m.mouse_y = y;
    m.keys_on |= (1u << 23); m.keys_push |= (1u << 23);
    m.async_on |= (1u << 1); m.async_push |= (1u << 1);   // VK_LBUTTON = 1 (get_async_key)
    if (m.wait_click_pending_ && *m.wait_click_pending_) {
        *m.wait_click_pending_ = false;
        if (m.block_reason == "wait_click" || m.block_reason == "text") { m.blocked = false; m.block_reason.clear(); }
    }
    Impl::BtnState* best = nullptr;
    for (auto& kv : m.buttons) {
        auto& b = kv.second;
        if (!b.visible || !b.enabled || m.group_locked(b.group)) continue;
        if (x < b.x || y < b.y || x >= b.x + b.w || y >= b.y + b.h) continue;
        if (!best || b.seq >= best->seq) best = &b;
    }
    if (!best) return false;
    ++m.n_buttons_clicked;
    if (best->callback) { m.pending_callbacks.push_back(best->callback); ++m.n_callbacks; }
    m.group_push_index[best->group] = (uint32_t)best->index;
    if (m.audio_events_) m.audio_events_->push_back("button_click group=" + std::to_string(best->group) + " index=" + std::to_string(best->index) + " name=" + best->name + " cb=" + std::to_string(best->callback));
    return true;
}
std::string Sv20Vm::buttons_summary() const {
    std::string s;
    for (const auto& kv : impl_->buttons) {
        const auto& b = kv.second;
        s += "BTN group=" + std::to_string(b.group) + " index=" + std::to_string(b.index) + " name=" + b.name +
             " x=" + std::to_string(b.x) + " y=" + std::to_string(b.y) + " w=" + std::to_string(b.w) + " h=" + std::to_string(b.h) +
             " visible=" + (b.visible ? "1" : "0") + " enabled=" + (b.enabled ? "1" : "0") + " locked=" + (impl_->group_locked(b.group) ? "1" : "0") +
             " cb=" + std::to_string(b.callback) + " img=" + (b.img ? "1" : "0") + "\n";
    }
    return s;
}
uint32_t Sv20Vm::debug_pc() const { return impl_->pc; }
void Sv20Vm::queue_gosub(uint32_t point_id) { if (point_id > 0) impl_->pending_callbacks.push_back(point_id); }
std::vector<uint32_t> Sv20Vm::debug_frames() const { return impl_->frames; }
uint32_t Sv20Vm::debug_tick() const { return impl_->tick; }
std::vector<uint32_t> Sv20Vm::debug_argstack() const { return impl_->argstk; }
std::vector<std::pair<uint32_t, uint64_t>> Sv20Vm::invoke_histogram() const {
    std::vector<std::pair<uint32_t, uint64_t>> v(impl_->invokes.begin(), impl_->invokes.end());
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) {
        if (a.second != b.second) return a.second > b.second;
        return a.first < b.first;
    });
    return v;
}
std::string Sv20Vm::text(uint32_t id) const { return id < texts.size() ? texts[id] : std::string(); }
bool Sv20Vm::text_is_gbk(uint32_t id) const { return id < text_enc.size() && text_enc[id] != 0; }


REGISTER_ENGINE(PacEngine, "pac", "CRYSTALiA PAC")

}  // namespace vgemu
