// VGEmu core — CRYSTALiA / Amuse Craft PAC reader and conservative visual adapter.
#include "vgemu/pac_engine.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <map>
#include <set>
#include <utility>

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
    log_line("runtime scope: PAC index + PGD/GE image preview; SCRIPT.SRC and game control VM are not implemented");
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

REGISTER_ENGINE(PacEngine, "pac", "CRYSTALiA PAC")

}  // namespace vgemu
