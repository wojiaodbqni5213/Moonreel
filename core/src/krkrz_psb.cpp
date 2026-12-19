// VGEmu core — KrkrZ PSB (FreeMote/M2 PSB v3/v4) 最小解析器实现
// 算法对照 out/net/hxv4src/psb.py（PSBReader）：数组 = count_type/entry_type + packed 整数；
// name b-tree 三连数组；字符串池 UTF-8 NUL 结尾；dict = name-index 数组 + 相对位移数组。
#include "vgemu/krkrz_psb.h"

#include <algorithm>
#include <cstring>

namespace vgemu {

namespace {

struct Rd {
    const uint8_t* d = nullptr;
    size_t n = 0;
    bool ok = true;

    uint64_t uint_at(size_t off, size_t width) {
        if (width == 0 || width > 8 || off + width > n) {
            ok = false;
            return 0;
        }
        uint64_t v = 0;
        for (size_t i = 0; i < width; ++i) v |= (uint64_t)d[off + i] << (8 * i);
        return v;
    }
};

// packed 整数数组：count_type(0x0C+w) + count + entry_type(0x0C+w) + count 个 LE 整数
bool read_array(Rd& r, size_t off, std::vector<uint64_t>& out, size_t* end) {
    out.clear();
    if (off >= r.n) { r.ok = false; return false; }
    uint8_t count_type = r.d[off];
    size_t p = off + 1;
    size_t cw = count_type >= 0x0D && count_type <= 0x14 ? (size_t)(count_type - 0x0C) : 0;
    if (cw < 1 || cw > 8) { r.ok = false; return false; }
    uint64_t count = r.uint_at(p, cw);
    p += cw;
    if (p >= r.n) { r.ok = false; return false; }
    uint8_t entry_type = r.d[p];
    size_t ew = entry_type >= 0x0D && entry_type <= 0x14 ? (size_t)(entry_type - 0x0C) : 0;
    ++p;
    if (ew < 1 || ew > 8 || count > 0x4000000 || p + count * ew > r.n) { r.ok = false; return false; }
    out.reserve((size_t)count);
    for (uint64_t i = 0; i < count; ++i) out.push_back(r.uint_at(p + (size_t)i * ew, ew));
    p += (size_t)(count * ew);
    if (end) *end = p;
    return true;
}

struct Names {
    std::vector<uint64_t> s1, s2, s3;
    std::unordered_map<size_t, std::string> cache;

    const std::string& get(Rd& r, size_t index) {
        static const std::string empty;
        auto it = cache.find(index);
        if (it != cache.end()) return it->second;
        if (index >= s3.size()) { r.ok = false; return empty; }
        std::string out;
        uint64_t a = s3[index];
        if (a >= s2.size()) { r.ok = false; return empty; }
        uint64_t b = s2[a];
        size_t guard = 0;
        while (guard++ < 4096) {
            if (b >= s2.size()) { r.ok = false; break; }
            uint64_t c = s2[b];
            if (c >= s1.size()) { r.ok = false; break; }
            uint64_t d = s1[c];
            out.push_back((char)(b - d));
            b = c;
            if (b == 0) break;
        }
        // 反转（b-tree 是从叶到根存的）
        std::reverse(out.begin(), out.end());
        return cache.emplace(index, std::move(out)).first->second;
    }
};

struct Strings {
    std::vector<uint64_t> offs;
    const uint8_t* data = nullptr;
    size_t n = 0;
    uint64_t base = 0;
    std::unordered_map<size_t, std::string> cache;

    const std::string& get(Rd& r, size_t index) {
        static const std::string empty;
        auto it = cache.find(index);
        if (it != cache.end()) return it->second;
        if (index >= offs.size()) { r.ok = false; return empty; }
        size_t start = (size_t)(base + offs[index]);
        if (start >= n) { r.ok = false; return empty; }
        size_t end = start;
        while (end < n && data[end] != 0) ++end;
        return cache.emplace(index, std::string((const char*)data + start, end - start)).first->second;
    }
};

// 前置声明
bool parse_value(Rd& r, Names& names, Strings& strings, size_t off, int depth, KrkrzPsbValue& out, size_t* end);

bool parse_array(Rd& r, Names& names, Strings& strings, size_t off, int depth, KrkrzPsbValue& out, size_t* end) {
    out.type = KrkrzPsbValue::Type::List;
    std::vector<uint64_t> rels;
    size_t base = 0;
    if (!read_array(r, off + 1, rels, &base)) return false;
    size_t e = base;
    out.list.reserve(rels.size());
    for (uint64_t rel : rels) {
        KrkrzPsbValue v;
        size_t ve = 0;
        if (!parse_value(r, names, strings, base + rel, depth + 1, v, &ve)) return false;
        if (ve > e) e = ve;
        out.list.push_back(std::move(v));
    }
    if (end) *end = e;
    return true;
}

bool parse_dict(Rd& r, Names& names, Strings& strings, size_t off, int depth, KrkrzPsbValue& out, size_t* end) {
    out.type = KrkrzPsbValue::Type::Dict;
    std::vector<uint64_t> name_idx, rels;
    size_t names_end = 0, base = 0;
    if (!read_array(r, off + 1, name_idx, &names_end)) return false;
    if (!read_array(r, names_end, rels, &base)) return false;
    size_t e = base;
    out.dict.reserve(name_idx.size());
    for (size_t i = 0; i < name_idx.size() && i < rels.size(); ++i) {
        const std::string& key = names.get(r, (size_t)name_idx[i]);
        KrkrzPsbValue v;
        size_t ve = 0;
        if (!parse_value(r, names, strings, base + rels[i], depth + 1, v, &ve)) return false;
        if (ve > e) e = ve;
        out.dict.emplace_back(key, std::move(v));
    }
    if (end) *end = e;
    return true;
}

bool parse_value(Rd& r, Names& names, Strings& strings, size_t off, int depth, KrkrzPsbValue& out, size_t* end) {
    if (depth > 300 || off >= r.n) { r.ok = false; return false; }
    uint8_t tag = r.d[off];
    size_t p = off + 1;
    if (tag >= 0x0D && tag <= 0x14) {  // packed int array
        out.type = KrkrzPsbValue::Type::List;
        std::vector<uint64_t> vals;
        size_t e = 0;
        if (!read_array(r, off, vals, &e)) return false;
        out.list.reserve(vals.size());
        for (uint64_t v : vals) out.list.emplace_back(KrkrzPsbValue{KrkrzPsbValue::Type::Int, false, (int64_t)v, 0.0, {}, {}, {}});
        if (end) *end = e;
        return true;
    }
    if (tag >= 0x15 && tag <= 0x18) {  // string ref
        size_t w = tag - 0x14;
        uint64_t idx = r.uint_at(p, w);
        out.type = KrkrzPsbValue::Type::String;
        out.s = strings.get(r, (size_t)idx);
        if (end) *end = p + w;
        return true;
    }
    if (tag >= 0x04 && tag <= 0x0C) {  // signed int
        size_t w = tag - 0x04;
        if (w == 0) {
            out.type = KrkrzPsbValue::Type::Int;
            out.i = 0;
            if (end) *end = p;
            return true;
        }
        uint64_t raw = r.uint_at(p, w);
        uint64_t sign = 1ull << (w * 8 - 1);
        if (raw & sign) raw -= 1ull << (w * 8);
        out.type = KrkrzPsbValue::Type::Int;
        out.i = (int64_t)raw;
        if (end) *end = p + w;
        return true;
    }
    if (tag == 0x01) { out.type = KrkrzPsbValue::Type::Null; if (end) *end = p; return true; }
    if (tag == 0x02) { out.type = KrkrzPsbValue::Type::Bool; out.b = false; if (end) *end = p; return true; }
    if (tag == 0x03) { out.type = KrkrzPsbValue::Type::Bool; out.b = true; if (end) *end = p; return true; }
    if (tag >= 0x19 && tag <= 0x1C) {  // resource ref
        size_t w = tag - 0x18;
        uint64_t idx = r.uint_at(p, w);
        out.type = KrkrzPsbValue::Type::Resource;
        out.i = (int64_t)idx;
        if (end) *end = p + w;
        return true;
    }
    if (tag == 0x1D) { out.type = KrkrzPsbValue::Type::Double; out.d = 0.0; if (end) *end = p; return true; }
    if (tag == 0x1E) {
        if (p + 4 > r.n) { r.ok = false; return false; }
        float f;
        std::memcpy(&f, r.d + p, 4);
        out.type = KrkrzPsbValue::Type::Double;
        out.d = (double)f;
        if (end) *end = p + 4;
        return true;
    }
    if (tag == 0x1F) {
        if (p + 8 > r.n) { r.ok = false; return false; }
        double dd;
        std::memcpy(&dd, r.d + p, 8);
        out.type = KrkrzPsbValue::Type::Double;
        out.d = dd;
        if (end) *end = p + 8;
        return true;
    }
    if (tag == 0x20) return parse_array(r, names, strings, off, depth, out, end);
    if (tag == 0x21) return parse_dict(r, names, strings, off, depth, out, end);
    r.ok = false;
    return false;
}

}  // namespace

struct KrkrzPsb::Impl {};

KrkrzPsb::KrkrzPsb() = default;
KrkrzPsb::~KrkrzPsb() = default;

bool KrkrzPsb::parse(const uint8_t* data, size_t size, std::string* err) {
    root_.reset();
    res_offs_.clear();
    res_lens_.clear();
    data_ = nullptr;
    size_ = 0;
    chunk_data_base_ = 0;
    if (size < 40 || std::memcmp(data, "PSB\0", 4) != 0) {
        if (err) *err = "not a PSB file";
        return false;
    }
    uint16_t version = data[4] | (data[5] << 8);
    if (version != 2 && version != 3 && version != 4) {
        if (err) *err = "unsupported PSB version";
        return false;
    }
    Rd r;
    r.d = data;
    r.n = size;
    uint64_t offs[8];
    for (int i = 0; i < 8; ++i) offs[i] = r.uint_at(8 + i * 4, 4);
    if (!r.ok) {
        if (err) *err = "PSB header truncated";
        return false;
    }
    // name b-tree：三个连续数组
    Names names;
    std::vector<uint64_t> tmp;
    size_t e = 0;
    if (!read_array(r, (size_t)offs[1], tmp, &e)) { if (err) *err = "PSB names a1"; return false; }
    names.s1 = std::move(tmp);
    if (!read_array(r, e, tmp, &e)) { if (err) *err = "PSB names a2"; return false; }
    names.s2 = std::move(tmp);
    if (!read_array(r, e, tmp, &e)) { if (err) *err = "PSB names a3"; return false; }
    names.s3 = std::move(tmp);
    // 字符串池
    Strings strings;
    if (!read_array(r, (size_t)offs[2], strings.offs, &e)) { if (err) *err = "PSB strings"; return false; }
    strings.data = data;
    strings.n = size;
    strings.base = offs[3];
    // 资源表
    std::vector<uint64_t> ro, rl;
    if (read_array(r, (size_t)offs[4], ro, &e) && read_array(r, (size_t)offs[5], rl, &e)) {
        res_offs_ = std::move(ro);
        res_lens_ = std::move(rl);
    }
    chunk_data_base_ = offs[6];
    data_ = data;
    size_ = size;
    // 根对象
    KrkrzPsbValue root;
    size_t rend = 0;
    if (!parse_value(r, names, strings, (size_t)offs[7], 0, root, &rend) || !r.ok) {
        if (err) *err = "PSB tree parse failed";
        return false;
    }
    root_ = std::make_unique<KrkrzPsbValue>(std::move(root));
    return true;
}

bool KrkrzPsb::resource(size_t index, size_t* offset, size_t* length) const {
    if (index >= res_offs_.size() || index >= res_lens_.size()) return false;
    if (offset) *offset = (size_t)(chunk_data_base_ + res_offs_[index]);
    if (length) *length = (size_t)res_lens_[index];
    return true;
}

bool KrkrzPsb::resource_bytes(size_t index, std::vector<uint8_t>& out) const {
    size_t off = 0, len = 0;
    if (!resource(index, &off, &len) || off + len > size_) return false;
    out.assign(data_ + off, data_ + off + len);
    return true;
}

}  // namespace vgemu
