// VGEmu core — CRYSTALiA / Amuse Craft PAC reader and conservative visual adapter.
#include "vgemu/pac_engine.h"
#include "vgemu/pac_sv20.h"

#include <algorithm>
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

const std::string& PacEngine::overlay_audit_text() const {
    audit_cache_ = overlay_ ? overlay_->audit_text() : std::string();
    return audit_cache_;
}

bool PacEngine::step(Frame& frame, AudioChunk& audio) {
    audio = AudioChunk{};
    ++frame_no_;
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

void PacEngine::set_pointer(int x, int y) { pointer_x_ = x; pointer_y_ = y; }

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
    {0x65537U,0,0}, {0x65538U,0,0}, {0x65539U,0,0}, {0x65540U,0,0}, {0x65541U,0,0}, {0x65542U,0,0},
    {0x65543U,0,0}, {0x65544U,0,0}, {0x65545U,0,0}, {0x65546U,0,0}, {0x65547U,0,0}, {0x65548U,0,0},
    {0x65549U,0,0}, {0x65550U,0,0}, {0x65551U,0,0}, {0x65552U,0,0}, {0x65553U,0,0}, {0x65554U,0,0},
    {0x65555U,0,0}, {0x65556U,0,0}, {0x65557U,0,0}, {0x65558U,0,0}, {0x65559U,0,0}, {0x65560U,2,0},
    {0x65561U,0,0}, {0x65562U,0,0}, {0x65563U,0,0}, {0x65564U,0,0}, {0x65565U,0,0}, {0x65566U,1,0},
    {0x65567U,0,1}, {0x65568U,1,1}, {0x65569U,0,0}, {0x131072U,8,0}, {0x131073U,4,0}, {0x131074U,3,0},
    {0x131075U,1,0}, {0x131076U,1,0}, {0x131077U,1,0}, {0x131078U,0,0}, {0x131079U,5,0}, {0x131080U,0,0},
    {0x131081U,1,0}, {0x131082U,0,0}, {0x131083U,2,0}, {0x131084U,1,0}, {0x131085U,0,0}, {0x131086U,2,0},
    {0x131087U,3,0}, {0x131088U,3,0}, {0x131089U,3,0}, {0x131090U,3,0}, {0x131091U,4,0}, {0x131092U,3,0},
    {0x131093U,0,0}, {0x131094U,4,0}, {0x131095U,1,0}, {0x131096U,0,0}, {0x131097U,5,0}, {0x131098U,0,0},
    {0x131099U,0,0}, {0x131100U,4,0}, {0x131101U,0,0}, {0x131102U,1,0}, {0x131103U,4,0}, {0x131104U,1,0},
    {0x131105U,0,0}, {0x131106U,0,0}, {0x131107U,3,0}, {0x131108U,2,0}, {0x131109U,0,0}, {0x131110U,3,0},
    {0x131111U,2,0}, {0x131113U,1,0}, {0x131114U,2,0}, {0x131115U,0,0}, {0x131116U,0,0}, {0x131117U,0,0},
    {0x131118U,0,0}, {0x131119U,3,0}, {0x131120U,1,0}, {0x131121U,1,0}, {0x131122U,3,0}, {0x196610U,4,0},
    {0x196611U,5,0}, {0x196612U,2,0}, {0x196613U,1,0}, {0x196614U,2,0}, {0x196615U,1,0}, {0x196616U,2,0},
    {0x196617U,3,0}, {0x196619U,2,0}, {0x196620U,2,0}, {0x196621U,3,0}, {0x196622U,4,0}, {0x196623U,3,0},
    {0x196624U,2,0}, {0x196625U,2,0}, {0x196626U,4,0}, {0x196627U,5,0}, {0x196628U,4,0}, {0x196629U,1,0},
    {0x196630U,5,0}, {0x196631U,1,0}, {0x196632U,5,0}, {0x196633U,4,0}, {0x196634U,1,0}, {0x196635U,2,0},
    {0x196636U,4,0}, {0x196637U,1,0}, {0x196638U,1,0}, {0x196639U,9,0}, {0x196640U,6,0}, {0x196641U,1,0},
    {0x196642U,2,0}, {0x196643U,1,0}, {0x196644U,1,0}, {0x196645U,2,0}, {0x196646U,9,0}, {0x196647U,4,0},
    {0x196648U,6,0}, {0x196649U,3,0}, {0x196650U,1,0}, {0x196651U,1,0}, {0x196652U,1,0}, {0x196653U,1,0},
    {0x196654U,1,0}, {0x196655U,1,0}, {0x196656U,1,0}, {0x196657U,5,0}, {0x196658U,4,0}, {0x196659U,1,0},
    {0x196660U,3,0}, {0x196661U,2,0}, {0x196662U,1,0}, {0x196663U,9,0}, {0x196664U,9,0}, {0x196665U,3,0},
    {0x196666U,5,0}, {0x196667U,0,0}, {0x196668U,2,0}, {0x196669U,0,0}, {0x196670U,3,0}, {0x196671U,6,0},
    {0x196672U,3,0}, {0x196673U,4,0}, {0x262144U,7,0}, {0x262145U,2,0}, {0x262146U,0,0}, {0x262147U,0,0},
    {0x262148U,0,0}, {0x262149U,3,0}, {0x262150U,2,0}, {0x262151U,3,0}, {0x262152U,1,0}, {0x262153U,5,0},
    {0x262154U,3,0}, {0x262155U,0,0}, {0x262156U,0,0}, {0x262157U,1,0}, {0x262158U,1,0}, {0x262159U,1,0},
    {0x262160U,1,0}, {0x262161U,2,0}, {0x262162U,0,0}, {0x327680U,3,0}, {0x327681U,3,0}, {0x327682U,5,0},
    {0x327683U,2,0}, {0x327684U,2,0}, {0x327685U,1,0}, {0x327686U,1,0}, {0x327687U,1,0}, {0x327688U,4,0},
    {0x327689U,1,0}, {0x327690U,2,0}, {0x327691U,2,0}, {0x327692U,1,0}, {0x327693U,1,0}, {0x327694U,2,0},
    {0x393216U,4,0}, {0x393217U,7,0}, {0x393218U,0,0}, {0x393219U,0,0}, {0x393220U,0,0}, {0x393221U,2,0},
    {0x393222U,3,0}, {0x393223U,1,0}, {0x393224U,0,0}, {0x393225U,0,0}, {0x393226U,0,0}, {0x458752U,0,0},
    {0x458753U,0,0}, {0x458754U,0,0}, {0x458755U,1,0}, {0x458756U,0,0}, {0x458757U,0,0}, {0x458758U,0,0},
    {0x458759U,0,0}, {0x458760U,0,0}, {0x458761U,0,0}, {0x458762U,0,0}, {0x458763U,0,0}, {0x458764U,0,0},
    {0x524288U,3,0}, {0x524289U,1,0}, {0x524291U,7,0}, {0x524292U,2,0}, {0x524293U,2,0}, {0x524294U,4,0},
    {0x524295U,6,0}, {0x524296U,2,0}, {0x524297U,5,0}, {0x524298U,5,0}, {0x524299U,2,0}, {0x524300U,2,0},
    {0x524301U,3,0}, {0x524302U,4,0}, {0x524303U,3,0}, {0x524304U,3,0}, {0x524305U,1,0}, {0x524306U,3,0},
    {0x524307U,2,0}, {0x524308U,1,0}, {0x524309U,4,0}, {0x524310U,2,0}, {0x524311U,1,0}, {0x524312U,2,0},
    {0x524313U,1,0}, {0x524314U,1,0}, {0x524315U,9,0}, {0x524316U,3,0}, {0x524317U,4,0}, {0x524318U,2,0},
    {0x524319U,3,0}, {0x524320U,2,0}, {0x524321U,2,0}, {0x524322U,2,0}, {0x524323U,2,0}, {0x524324U,1,0},
    {0x524325U,2,0}, {0x524326U,2,0}, {0x524327U,2,0}, {0x524328U,3,0}, {0x524329U,13,0}, {0x524330U,1,0},
    {0x589824U,1,0}, {0x589825U,0,0}, {0x589826U,1,0}, {0x589827U,0,0}, {0x589828U,1,0}, {0x589829U,0,0},
    {0x589830U,1,0}, {0x589831U,1,0}, {0x589832U,1,0}, {0x589833U,0,0}, {0x589834U,0,0}, {0x589835U,0,0},
    {0x589836U,2,0}, {0x589837U,3,0}, {0x589838U,0,0}, {0x589839U,0,0}, {0x589840U,0,0}, {0x589841U,1,0},
    {0x589842U,2,0}, {0x589843U,2,0}, {0x589844U,0,0}, {0x589845U,0,0}, {0x589846U,0,0}, {0x589847U,1,0},
    {0x589848U,1,0}, {0x589849U,0,0}, {0x589850U,0,0}, {0x589851U,1,0}, {0x589852U,0,0}, {0x589853U,0,0},
    {0x589854U,1,0}, {0x589855U,0,0}, {0x589856U,0,0}, {0x589857U,0,0}, {0x589858U,0,0}, {0x589859U,0,0},
    {0x589860U,2,0}, {0x589861U,1,0}, {0x589862U,1,0}, {0x589863U,0,0}, {0x589864U,0,0}, {0x589865U,2,0},
    {0x589866U,2,0}, {0x589867U,1,0}, {0x589868U,1,0}, {0x589869U,1,0}, {0x589870U,1,0}, {0x589871U,0,0},
    {0x589872U,3,0}, {0x589873U,1,0}, {0x589874U,0,0}, {0x589875U,1,0}, {0x589876U,0,0}, {0x589877U,0,0},
    {0x589878U,1,0}, {0x589879U,1,0}, {0x589880U,0,0}, {0x589881U,1,0}, {0x589882U,0,0}, {0x589883U,0,0},
    {0x589884U,0,0}, {0x589885U,1,0}, {0x655360U,1,0}, {0x655361U,1,0}, {0x655362U,1,0}, {0x655363U,4,0},
    {0x655364U,2,0}, {0x655365U,4,0}, {0x655366U,4,0}, {0x655367U,1,0}, {0x655368U,5,0}, {0x655369U,1,0},
    {0x655370U,2,0}, {0x655371U,1,0}, {0x655372U,1,0}, {0x655373U,5,0}, {0x655374U,5,0}, {0x655375U,2,0},
    {0x655376U,4,0}, {0x655377U,0,0}, {0x655381U,0,0}, {0x655382U,0,0}, {0x655383U,1,0}, {0x655384U,1,0},
    {0x655385U,0,0}, {0x655386U,1,0}, {0x655387U,2,0}, {0x655388U,1,0}, {0x655389U,2,0}, {0x655390U,2,0},
    {0x655391U,1,0}, {0x655392U,2,0}, {0x655393U,1,0}, {0x655394U,0,0}, {0x655395U,0,0}, {0x655396U,1,0},
    {0x655397U,0,0}, {0x655398U,0,0}, {0x655399U,0,0}, {0x655400U,2,0}, {0x720896U,2,0}, {0x720897U,8,5},
    {0x720898U,0,0}, {0x720899U,0,0}, {0x720900U,1,0}, {0x720901U,1,0}, {0x720902U,2,0}, {0x720903U,1,0},
    {0x720904U,0,0}, {0x720905U,0,0}, {0x720906U,0,0}, {0x720907U,1,0}, {0x786432U,3,0}, {0x786433U,1,0},
    {0x786434U,2,0}, {0x851968U,4,0}, {0x851969U,2,0}, {0x851970U,0,0}, {0x851971U,0,0}, {0x851972U,4,0},
    {0x851973U,3,0}, {0x851974U,1,0}, {0x851975U,1,0}, {0x851976U,4,0}, {0x851977U,2,0}, {0x851978U,2,0},
    {0x851979U,1,0}, {0x851980U,3,0}, {0x851981U,1,0}, {0x851982U,1,0}, {0x851983U,1,0}, {0x851984U,4,0},
    {0x851985U,0,0}, {0x851986U,1,0}, {0x851987U,3,0}, {0x851988U,1,0}, {0x851989U,0,0}, {0x851990U,0,0},
    {0x851991U,2,0}, {0x851992U,1,0}, {0x851993U,4,0}, {0x851994U,1,0}, {0x851995U,1,0}, {0x851996U,0,0},
    {0x917504U,9,0}, {0x917505U,0,0}, {0x917506U,0,0}, {0x917507U,0,0}, {0x917508U,1,0}, {0x917509U,0,0},
    {0x917510U,0,0}, {0x917511U,0,0}, {0x917512U,0,0}, {0x917513U,0,0}, {0x917514U,4,0}, {0x917515U,0,0},
    {0x917516U,1,0}, {0x917517U,2,0}, {0x917518U,0,0}, {0x917519U,3,0}, {0x917520U,0,0}, {0x917521U,1,0},
    {0x917522U,1,0}, {0x917523U,0,0}, {0x917524U,4,0}, {0x917525U,0,0}, {0x917526U,5,0}, {0x917527U,0,0},
    {0x917528U,2,0}, {0x917529U,2,0}, {0x983040U,1,0}, {0x983041U,0,0}, {0x983042U,2,0}, {0x983043U,0,0},
    {0x983044U,2,0}, {0x983045U,1,0}, {0x983046U,0,0}, {0x983047U,0,0}, {0x983048U,0,0}, {0x983049U,1,0},
    {0x983050U,0,0}, {0x983051U,1,0}, {0x983052U,0,0}, {0x983053U,0,0}, {0x1048576U,2,0}, {0x1048577U,4,0},
    {0x1048578U,4,0}, {0x1048579U,4,0}, {0x1048580U,4,0}, {0x1048581U,4,0}, {0x1114112U,2,0}, {0x1114113U,2,0},
    {0x1114114U,2,0}, {0x1114115U,1,0}, {0x1114116U,1,0}, {0x1114117U,1,0}, {0x1114118U,1,0}, {0x1114119U,1,0},
    {0x1114120U,1,0}, {0x1114121U,1,0}, {0x1114122U,1,0}, {0x1114123U,1,0}, {0x1114124U,0,0}, {0x1114125U,0,0},
    {0x1114126U,1,0}, {0x1114127U,1,0}, {0x1114128U,1,0}, {0x1114129U,1,0}, {0x1114130U,1,0}, {0x1114131U,1,0},
    {0x1114132U,1,0}, {0x1114133U,1,0}, {0x1114135U,1,0}, {0x1114136U,0,0}, {0x1114137U,1,0}, {0x1114138U,1,0},
    {0x1114139U,1,0}, {0x1114140U,0,0}, {0x1114141U,1,0}, {0x1114142U,1,0}, {0x1114143U,1,0}, {0x1114144U,1,0},
    {0x1114145U,1,0}, {0x1114146U,1,0}, {0x1114147U,1,0}, {0x1114148U,1,0}, {0x1179649U,0,0}, {0x1179650U,0,0},
    {0x1179651U,0,0}, {0x1179652U,1,0}, {0x1179653U,3,0}, {0x1179654U,0,0}, {0x1179655U,3,0}, {0x1179656U,0,0},
    {0x1179657U,3,0}, {0x1179658U,1,0}, {0x1179659U,0,0}, {0x1179660U,1,0}, {0x1179661U,1,0}, {0x1179662U,1,0},
    {0x1179663U,0,0}, {0x1179664U,1,0}, {0x1179665U,0,0}, {0x1179666U,3,0}, {0x1179667U,0,0}, {0x1179668U,0,0},
    {0x1179669U,0,0}, {0x1179670U,7,0}, {0x1179671U,0,0}, {0x1179672U,0,0}, {0x1179673U,0,0}, {0x1179674U,0,0},
    {0x1179675U,0,0}, {0x1179676U,0,0}, {0x1179677U,0,0}, {0x1179678U,1,0}, {0x1179679U,3,0}, {0x1179680U,1,0},
    {0x1179681U,3,0}, {0x1179682U,3,0}, {0x1179683U,1,0}, {0x1179684U,5,0}, {0x1179685U,4,0}, {0x1179686U,4,0},
    {0x1179687U,4,0}, {0x1179688U,1,0}, {0x1179689U,0,0}, {0x1179690U,0,0}, {0x1179691U,1,0}, {0x1179692U,4,0},
    {0x1179693U,1,0}, {0x1179694U,2,0}, {0x1179695U,0,0}, {0x1179696U,1,0}, {0x1179697U,1,0}, {0x1179698U,1,0},
    {0x1179699U,1,0}, {0x1179700U,2,0}, {0x1179701U,0,0}, {0x1179702U,0,0}, {0x1179703U,2,0}, {0x1179704U,1,0},
    {0x1179705U,2,0}, {0x1179706U,3,0}, {0x1179707U,1,0}, {0x1179708U,1,0}, {0x1179709U,4,0}, {0x1179710U,1,0},
    {0x1179711U,2,0}, {0x1179712U,0,0}, {0x1179713U,0,0}, {0x1179714U,3,0}, {0x1179715U,1,0}, {0x1179716U,2,0},
    {0x1179717U,0,0}, {0x1179718U,1,0}, {0x1179719U,0,0}, {0x1179720U,2,0}, {0x1179721U,1,0}, {0x1179722U,0,0},
    {0x1179723U,0,0}, {0x1179724U,0,0}, {0x1179725U,0,0}, {0x1179726U,0,0}, {0x1179727U,1,0}, {0x1179728U,3,0},
    {0x1179729U,1,0}, {0x1179730U,2,0}, {0x1179731U,3,0}, {0x1179732U,0,0}, {0x1179733U,0,0}, {0x1179734U,3,0},
    {0x1179735U,0,0}, {0x1179736U,0,0}, {0x1179737U,0,0}, {0x1179738U,0,0}, {0x1179739U,0,0}, {0x1179740U,0,0},
    {0x1179741U,0,0}, {0x1179742U,0,0}, {0x1179743U,0,0}, {0x1179744U,0,0}, {0x1179745U,2,0}, {0x1179746U,2,0},
    {0x1179747U,1,0}, {0x1179748U,2,0}, {0x1179749U,0,0}, {0x1179750U,0,0}, {0x1179751U,2,0}, {0x1179752U,1,0},
    {0x1179753U,1,0}, {0x1179754U,1,0}, {0x1179755U,1,0}, {0x1179756U,0,0}, {0x1179757U,0,0}, {0x1179758U,0,0},
    {0x1179759U,0,0}, {0x1179760U,1,0}, {0x1179761U,1,0}, {0x1179762U,1,0}, {0x1179763U,0,0}, {0x1179764U,0,0},
    {0x1179765U,0,0}, {0x1179766U,0,0}, {0x1245184U,1,0}, {0x1245185U,2,0}, {0x1245186U,1,0}, {0x1245187U,4,0},
    {0x1310720U,2,0}, {0x1310721U,1,0}, {0x1310722U,1,0}, {0x1310723U,1,0}, {0x1310724U,1,0}, {0x1310725U,1,0},
    {0x1310726U,1,0}, {0x1310727U,1,0}, {0x1310728U,2,0}, {0x1310729U,1,0}, {0x1310730U,2,0}, {0x1310731U,2,0},
    {0x1376256U,1,0}, {0x1376257U,0,0}, {0x1376258U,1,0}, {0x1376259U,0,0}, {0x1376260U,0,0}, {0x1441792U,3,0},
    {0x1441793U,0,0}, {0x1441794U,0,0}, {0x1507328U,1,0}, {0x1507329U,0,0}, {0x1507330U,1,0},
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
    std::vector<uint32_t> stk;              // run stack        (engine+0x32ca4, 64 slots in original)
    std::vector<uint32_t> mem;              // memory stack     (engine+0x391a8 / M5 region)
    std::vector<uint32_t> a1, a2;           // token 0x1 / 0x2 regions
    uint32_t mbase = 0;                     // engine+0x391a0
    uint32_t midx = 0;                      // engine+0x391a4
    uint32_t temp = 0;                      // engine+0x32ca0
    uint32_t param = 0;                     // engine+0x399c0
    std::vector<uint32_t> frames;
    uint32_t tick = 0;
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

    uint32_t get(uint32_t t) {
        const uint32_t hi = t & 0xf0000000u; const uint32_t lo = t & 0xffffu;
        switch (hi) {
            case 0x40000000u: return vars[lo];
            case 0x30000000u: return lo < stk.size() ? stk[lo] : 0;
            case 0x90000000u: return mbase;
            case 0x80000000u: { const uint32_t k = midx - lo; return k < mem.size() ? mem[k] : 0; }
            case 0x50000000u: { const uint32_t k = vars[lo] + ((t >> 16) & 0xfffu) + mbase; return k < mem.size() ? mem[k] : 0; }
            case 0x10000000u: case 0x20000000u: return t;  // auxiliary banks: allocation extcalls not modelled, behave as literal (harness preview approximation)
            case 0x60000000u: {
                const uint32_t idx = vars[lo] + ((t >> 16) & 0xfffu);
                const size_t off = 0x10u + 4u * (size_t)idx;
                return off + 4 <= memd.size() ? sv20_rd32(memd, off) : 0;
            }
            default: return t;
        }
    }
    void set(uint32_t t, uint32_t v) {
        const uint32_t hi = t & 0xf0000000u; const uint32_t lo = t & 0xffffu;
        switch (hi) {
            case 0x40000000u: vars[lo] = v; break;
            case 0x30000000u: if (lo >= stk.size()) stk.resize(lo + 1, 0); stk[lo] = v; break;
            case 0x90000000u: mbase = v; break;
            case 0x80000000u: { const uint32_t k = midx - lo; if (k < mem.size()) mem[k] = v; break; }
            case 0x50000000u: { const uint32_t k = vars[lo] + ((t >> 16) & 0xfffu) + mbase; if (k < mem.size()) mem[k] = v; break; }
            case 0x10000000u: case 0x20000000u: break;  // see get(): auxiliary banks approximated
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

    // TEXT values passed to the `text` extcall (0x020002) are byte offsets into the live
    // Text.dat buffer, which still carries its 16-byte header: the record starts at
    // value - 0x10 in the decrypted payload. 0x0FFFFFFF means "no value".
    std::string resolve_text_value(uint32_t v) const {
        if (v == 0x0fffffffu) return std::string();
        if (!texts_ || !text_dec_) return std::string();
        if (v >= 16) {
            const uint32_t off = v - 16;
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
    switch (c) {
        case 0x0f0004: { uint32_t a = pop(), b = pop(); char buf[64]; std::snprintf(buf, sizeof buf, "debug_print id=%u val=%u", b, a); logf(buf); return; }
        case 0x0f0005: { uint32_t ms = pop(); if (ms > 60000) ms = 1; tick += ms ? ms : 1; vars[param] = tick; return; }   // sleep(ms) + GetTickCount
        case 0x0f0006: vars[param] = tick; return;                                                                    // GetTickCount
        case 0x0f0007: vars[param] = (uint32_t)stk.size(); return;
        case 0x0f0008: { uint32_t n = pop(); if (n < stk.size()) stk.resize(n); return; }
        case 0x0f0009: vars[param] = mbase; return;
        case 0x0f000b: vars[param] = (uint32_t)stk.size(); return;
        case 0x0f000c: mbase = pop(); return;
        case 0x0f000a: return;
        case 0x0f0000: halted = true; halt_reason = "script debug_break"; return;
        case 0x140000: { int32_t a = (int32_t)pop(), b = (int32_t)pop(); if (b < a) std::swap(a, b); vars[param] = (uint32_t)(a + (int32_t)(tick * 1103515245u >> 16) % (b - a + 1)); return; }  // random
        case 0x140001: { int32_t x = (int32_t)pop(); vars[param] = (uint32_t)(x < 0 ? -x : x); return; }             // abs
        case 0x140008: { uint32_t a = pop(), b = pop(); uint32_t r = 1; for (uint32_t i = 0; i < a && i < 32; ++i) r *= b; vars[param] = r; return; }
        case 0x140009: { uint32_t x = pop(); vars[param] = (uint32_t)std::sqrt((double)x); return; }
        case 0x14000a: { uint32_t a = pop(), b = pop(); vars[param] = a * b; return; }
        case 0x14000b: { uint32_t a = pop(), b = pop(); vars[param] = a ? b / a : 0; return; }
        case 0x120006: { pop(); vars[param] = 0x10000000u | (uint32_t)stk.size(); return; }                         // new string handle
        case 0x120009: {                                                                                              // script printf (10 args)
            std::vector<uint32_t> a; a.reserve(10);
            for (int i = 0; i < 10; ++i) a.push_back(pop());
            std::reverse(a.begin(), a.end());
            // push order: 8 varargs (nil=0x0fffffff), fmt id, value -> reversed: [v0..v7, fmt, val]
            const uint32_t fmt_id = a[8];
            const std::string fmt = (texts_ && fmt_id < texts_->size()) ? (*texts_)[fmt_id] : std::string();
            std::vector<uint32_t> va(a.begin(), a.begin() + 8);
            logf(format_text(fmt, va, 0));
            return;
        }
        // ---- text pipeline (behavior facts only; independently written) ----
        // text(mode, text_value, name_value, voice_value): 4 args pushed in source order.
        case 0x020002: {
            const uint32_t a3 = pop(); const uint32_t a2 = pop(); const uint32_t a1 = pop(); const uint32_t a0 = pop();
            (void)a0; (void)a3;
            ++n_text_calls;
            last_text_value = a1; last_name_value = a2;
            if (cur_text_) *cur_text_ = resolve_text_value(a1);
            if (cur_name_) *cur_name_ = resolve_text_value(a2);
            if (text_visible_) *text_visible_ = true;
            if (event_log_) { char b[96]; std::snprintf(b, sizeof b, "text value=0x%x(%u) name=0x%x(%u)", a1, a1, a2, a2); event_log_->push_back(b); }
            if (scene_lines_ && cur_text_ && !cur_text_->empty()) scene_lines_->push_back((cur_name_ ? *cur_name_ : std::string()) + "\t" + *cur_text_);
            return;
        }
        case 0x020003: { (void)pop(); if (text_visible_) *text_visible_ = false; return; }                               // text_hide
        case 0x020004: {                                                                                              // text_show
            const uint32_t a = pop();
            if (event_log_) { char buf[64]; std::snprintf(buf, sizeof buf, "text_show arg=%u", a); event_log_->push_back(buf); }
            if (last_text_value != 0 && cur_text_ && !cur_text_->empty()) {
                if (text_visible_) *text_visible_ = true;
                ++n_text_shown; ++n_dialogue_lines;
                if (text_shown_ids_) text_shown_ids_->push_back(last_text_value);
                if (dialogue_log_) dialogue_log_->push_back((cur_name_ ? *cur_name_ : std::string()) + "\t" + *cur_text_);
            }
            return;
        }
        case 0x020008: { last_text_value = 0; last_name_value = 0; if (cur_text_) cur_text_->clear(); if (cur_name_) cur_name_->clear(); return; }  // text_clear
        // ---- wait family (auto-advance preview mode: time passes, never blocks) ----
        case 0x070000: {                                                                                              // wait(duration_ms, skip_cancel)
            const uint32_t d = pop(); (void)pop();
            const int32_t sd = (int32_t)d;
            tick += (sd > 0 && sd < 3600000) ? (uint32_t)sd : 1u;
            return;
        }
        case 0x070001: {                                                                                              // wait_click(duration_ms)
            const uint32_t d = pop(); ++n_wait_clicks;
            const int32_t sd = (int32_t)d;
            if (sd == -1 && wait_click_pending_) *wait_click_pending_ = true;
            tick += (sd > 0 && sd < 3600000) ? (uint32_t)sd : 16u;
            return;
        }
        default: break;
    }
    const Sv20BuiltinInfo* info = sv20_builtin_info(c);
    int pops = info ? info->pops : 0; int pushes = info ? info->pushes : 0;
    for (int i = 0; i < pops; ++i) pop();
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
        const size_t n = text_decrypted.size();
        size_t pos = 0; int64_t last_id = -1; int parsed = 0;
        while (pos + 4 <= n) {
            const uint32_t id = sv20_rd32(text_decrypted, pos);
            if (!(last_id < 0 ? id == 0 : (id > (uint32_t)last_id && id <= (uint32_t)last_id + 64))) { ++pos; continue; }
            pos += 4;
            const size_t start = pos; while (pos < n && text_decrypted[pos] != 0) ++pos;
            const size_t len = pos - start;
            std::string utf8; TextEncoding enc = text_loose ? TextEncoding::Gbk : TextEncoding::Cp932;
            auto try_dec = [&](TextEncoding e) -> bool { std::string t; if (!decode_text_strict(text_decrypted.data() + start, len, e, t, nullptr)) return false; utf8 = t; enc = e; return true; };
            auto has_kana = [](const std::string& u8) { for (uint32_t c : utf8_codepoints(u8)) if (c >= 0x3040u && c <= 0x30FFu) return true; return false; };
            if (text_loose) {
                // The loose CN table rewrites most records as GBK but keeps untouched records
                // byte-identical CP932. Decide per string: CP932 kana => CP932, otherwise a
                // strict GBK decode wins, then CP932, then UTF-8. (Strict decoders only.)
                std::string jp, cn;
                const bool jp_ok = decode_text_strict(text_decrypted.data() + start, len, TextEncoding::Cp932, jp, nullptr);
                const bool gb_ok = decode_text_strict(text_decrypted.data() + start, len, TextEncoding::Gbk, cn, nullptr);
                if (!len) { utf8.clear(); enc = TextEncoding::Gbk; }
                else if (jp_ok && has_kana(jp)) { utf8 = jp; enc = TextEncoding::Cp932; }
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
    if (load_table("File.dat", file_decrypted)) stats_.file_entries = (int)file_decrypted.size() / 0x24;
    stats_.loaded = true;
    return true;
}

void Sv20Vm::reset(uint32_t entry_pc) {
    impl_->pc = entry_pc; impl_->stk.clear(); impl_->frames.clear(); impl_->mbase = 0; impl_->midx = 0; impl_->temp = 0;
    std::fill(impl_->vars.begin(), impl_->vars.end(), 0);
    std::fill(impl_->mem.begin(), impl_->mem.end(), 0);
    std::fill(impl_->a1.begin(), impl_->a1.end(), 0);
    std::fill(impl_->a2.begin(), impl_->a2.end(), 0);
    impl_->halted = false; impl_->halt_reason.clear(); impl_->tick = 0; impl_->invokes.clear();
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
    const size_t N = m.S.size();
    if (m.pc + 4 > N) { m.halted = true; m.halt_reason = "pc out of range"; stats_.halted = true; stats_.halt_reason = m.halt_reason; return false; }
    const uint32_t pc0 = m.pc; const uint32_t cmd = m.rd();
    const uint32_t g = cmd >> 16, lo = cmd & 0xffffu;
    if (const char* tfp = std::getenv("VG_PAC_TRACE")) {
        if (stats_.steps < 3000) {
            if (FILE* tf = std::fopen(tfp, stats_.steps == 0 ? "w" : "a")) {
                std::fprintf(tf, "%x\n", pc0);
                std::fclose(tf);
            }
        }
    }
    ++stats_.steps;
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
        case 0x0f: { uint32_t a = m.rd(), b = m.rd(); m.set(a, (int32_t)m.get(a) < (int32_t)m.get(b) ? 1 : 0); break; }
        case 0x10: { uint32_t a = m.rd(), b = m.rd(); m.set(a, (int32_t)m.get(a) > (int32_t)m.get(b) ? 1 : 0); break; }
        case 0x11: { uint32_t a = m.rd(), b = m.rd(); m.set(a, (int32_t)m.get(a) >= (int32_t)m.get(b) ? 1 : 0); break; }
        case 0x12: { uint32_t a = m.rd(), b = m.rd(); m.set(a, (m.get(a) || m.get(b)) ? 1 : 0); break; }
        case 0x13: { uint32_t a = m.rd(), b = m.rd(); m.set(a, (m.get(a) && m.get(b)) ? 1 : 0); break; }
        case 0x14: { uint32_t a = m.rd(); m.set(a, m.get(a) == 0 ? 1 : 0); break; }
        case 0x15: case 0x16: break;
        case 0x17: { uint32_t c = sv20_rd32(m.S, m.pc); m.pc += 4; m.param = sv20_rd32(m.S, m.pc); m.pc += 4; ++stats_.invokes; m.invoke(c); break; }
        case 0x18: { if (!m.frames.empty()) { m.pc = m.frames.back(); m.frames.pop_back(); } else { m.halted = true; m.halt_reason = "ret with empty call stack"; } break; }
        case 0x19: { m.halted = true; m.halt_reason = "script end"; break; }
        case 0x1a: { uint32_t a = m.rd(), b = m.rd(); int32_t x = (int32_t)m.get(a), y = (int32_t)m.get(b); if (y) m.set(a, (uint32_t)(x - (x / y) * y)); break; }
        case 0x1b: { uint32_t a = m.rd(), b = m.rd(); m.set(a, m.get(a) << (m.get(b) & 31)); break; }
        case 0x1c: { uint32_t a = m.rd(), b = m.rd(); m.set(a, (uint32_t)((int32_t)m.get(a) >> (m.get(b) & 31))); break; }
        case 0x1d: { uint32_t a = m.rd(); m.set(a, (uint32_t)(-(int32_t)m.get(a))); break; }
        case 0x1e: { uint32_t a = m.rd(); m.set(a, m.pop()); break; }
        case 0x1f: { uint32_t a = m.rd(); m.push(m.get(a)); break; }
        case 0x20: { uint32_t a = m.rd(); uint32_t n = m.get(a); for (uint32_t i = 0; i < n; ++i) { uint32_t v = m.pop(); if (m.midx < m.mem.size()) m.mem[m.midx] = v; ++m.midx; } m.push(m.midx); break; }
        case 0x21: { uint32_t a = m.rd(); uint32_t n = m.get(a); m.midx = m.midx >= n ? m.midx - n : 0; break; }
        default: m.halted = true; m.halt_reason = "unimplemented group-1 opcode"; break;
    }
    if (m.halted) { stats_.halted = true; stats_.halt_reason = m.halt_reason; }
    (void)pc0;
    return !m.halted;
}

void Sv20Vm::run(int max_steps) {
    for (int i = 0; i < max_steps && !impl_->halted; ++i) if (!step()) break;
    stats_.pc = impl_->pc;
    stats_.distinct_invokes = (int)impl_->invokes.size();
    stats_.halted = impl_->halted; stats_.halt_reason = impl_->halt_reason;
    stats_.text_calls = impl_->n_text_calls; stats_.text_shown = impl_->n_text_shown; stats_.wait_clicks = impl_->n_wait_clicks;
    stats_.dialogue_lines = impl_->n_dialogue_lines; stats_.text_record = impl_->last_text_value; stats_.name_record = impl_->last_name_value;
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
    if (!cur_name.empty() && glyph) {
        SoftTextStyle ns; ns.size = 28; ns.r = 255; ns.g = 224; ns.b = 132; ns.a = 255; ns.shadow = true;
        soft_draw_text(surface, glyph, sv20_plain_text(cur_name), box_x + 28, ty, box_w - 56, ns, 1);
        ty += 42;
    }
    if (!glyph) return false;
    SoftTextStyle ts; ts.size = 28; ts.r = 246; ts.g = 246; ts.b = 255; ts.a = 255; ts.shadow = true; ts.line_height = 38;
    soft_draw_text(surface, glyph, sv20_plain_text(cur_text), box_x + 28, ty, box_w - 56, ts, 5);
    return true;
}

std::string Sv20Vm::text(uint32_t id) const { return id < texts.size() ? texts[id] : std::string(); }
bool Sv20Vm::text_is_gbk(uint32_t id) const { return id < text_enc.size() && text_enc[id] != 0; }


REGISTER_ENGINE(PacEngine, "pac", "CRYSTALiA PAC")

}  // namespace vgemu
