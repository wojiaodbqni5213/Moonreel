#include "vgemu/siglus_format.h"
#include "vgemu/jpeg.h"

#include <algorithm>
#include <cstring>
#include <utility>

namespace vgemu::siglus {
namespace {
constexpr size_t kChunkLimit = 128 * 1024 * 1024;
// Fixed on-disk Siglus masks, cross-checked against siglus_rs's format tables.
constexpr char kSceneMask[] =
    "70f8a6b0a1a5284fb52f48fae1e94bdeb74f62958be00380e7cf0f6b9201ebf8"
    "a288ce630438d26d8cd28876a792718f4eb68d017988830af9e92cdb67db9114"
    "d59a4e79172308960e1d15f9a5a06f5817c8a946da22fffd871242fba9b8676c"
    "916764f9d11ee450646ff20bde40e747f103cc2aad7f3421a06426986ced69f4"
    "b523086e7d92f6eb93f07a895ef9f87aafe8a948c2ac116b2b33a7400ddc7da7"
    "5bcfc831d177528d82ac41b873a54f267c0f39da5b374adea4490b7c17a343ae"
    "77066473c043a3185a0f9f024c7e8b019f2dae725413ff96ae0b3458cfe30078"
    "bee3f561e4877cfc80afc48d463a5dd036bce5607768084fbbabe27807e873bf";
constexpr char kConfigMask[] =
    "d829b9163d1a76d0879b2d0c7bd1a919229f91736a35b17ed1b5e7e6d5f506d6"
    "babff3453ff161dd4c676a6f74ec7a6f26740edb274ca5f10e2d70c4405d4fda"
    "9ec5497bbde8dfeecaf492dee47610dd2a52dc734e548c303d9ab29bb8932955"
    "fa7ac9da1097e5b62302dd384c9b1f9ad549e9340f282d1b52395c368956a796"
    "14be2ec53e085f47a9df889fd4cc691f309fe7cd8045f3e72a1d16b2f154c86c"
    "2b0dd465f7e336d4a53bd1794c54f02ab4b256452eab7b88c5fa74ad03b89ed5"
    "f56fdcfa444931f68332ffc2b1e9e1983d6f310dacb108839d0d10d141f900ba"
    "1acf1371e486212f2365c345a0c392489deadd312ce9e21022aae1ad2cc42d7f";
constexpr char kJpegMask[] =
    "450c85c07514e55d8b55ecc05b8bc38b81ff0000040085ff6a0076b043007649"
    "008b7de88b75a1e00c85c0c0757830440085ff7637811dd0ff000075448bb043"
    "45f88d55fc52007668000004006a438bb143006a05ff50ffd3a1e0040056152c"
    "440085c07409c3a15f5e338be55de030040081c6000081ef0400853044000000"
    "5dc38b55f88d5e5b4dfc51c4045f8be54300ebd88b45ff15e883c05756522cb1"
    "01008b7de88900e845f48b20506a4728005053ff1534e46ab143000c8b45006a"
    "8b4dec89088a85c045f0848b45107405f528010083c4526a08894583c22000e8"
    "e8f4fbffff8b8b5d450c83c074c5f853c40885c0755630448b1dd0f0a1e00083";
static_assert(sizeof kSceneMask == 513 && sizeof kConfigMask == 513 && sizeof kJpegMask == 513);

int hex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
void unmask(uint8_t* p, size_t n, const char* mask, const Key* key) {
    for (size_t i = 0; i < n; ++i) {
        const auto j = (i & 255) * 2;
        p[i] ^= uint8_t((hex(mask[j]) * 16 + hex(mask[j + 1])) ^ (key ? (*key)[i & 15] : 0));
    }
}
bool range(size_t size, size_t pos, size_t n) { return pos <= size && n <= size - pos; }
bool unpack(const uint8_t* p, size_t n, Bytes& out, bool pixels = false) {
    if (n < 8) return false;
    const size_t end = le32(p), want = le32(p + 4), unit = pixels ? 4 : 1;
    if (end < 8 || end > n || !want || want > kChunkLimit || want % unit ||
        uint64_t(want) > uint64_t(end - 8) * (pixels ? 32 : 9)) return false;
    Bytes dst;
    dst.reserve(want);
    size_t pos = 8;
    while (dst.size() < want && pos < end) {
        unsigned flags = p[pos++];
        for (int bit = 0; bit < 8 && dst.size() < want; ++bit, flags >>= 1) {
            if (flags & 1) {
                size_t count = pixels ? 3 : 1;
                if (!range(end, pos, count)) return false;
                dst.insert(dst.end(), p + pos, p + pos + count);
                pos += count;
                if (pixels) dst.push_back(255);
            } else {
                if (!range(end, pos, 2)) return false;
                const unsigned token = le16(p + pos);
                const size_t distance = (token >> 4) * unit;
                if (!distance || distance > dst.size()) return false;
                size_t count = std::min(((token & 15) + (pixels ? 1 : 2)) * unit, want - dst.size());
                pos += 2;
                while (count--) dst.push_back(dst[dst.size() - distance]);
            }
        }
    }
    if (dst.size() != want) return false;
    out.swap(dst);
    return true;
}
void append_cp(std::string& out, uint32_t cp) {
    if (cp < 0x80) out.push_back(char(cp));
    else if (cp < 0x800) {
        out.push_back(char(0xc0 | (cp >> 6))); out.push_back(char(0x80 | (cp & 63)));
    } else if (cp < 0x10000) {
        out.push_back(char(0xe0 | (cp >> 12))); out.push_back(char(0x80 | ((cp >> 6) & 63)));
        out.push_back(char(0x80 | (cp & 63)));
    } else {
        out.push_back(char(0xf0 | (cp >> 18))); out.push_back(char(0x80 | ((cp >> 12) & 63)));
        out.push_back(char(0x80 | ((cp >> 6) & 63))); out.push_back(char(0x80 | (cp & 63)));
    }
}
bool strings(const Bytes& b, size_t list, size_t count, size_t data, bool encrypted,
             std::vector<std::string>& out) {
    if (count > 100000 || !range(b.size(), list, 8 * count) || data > b.size()) return false;
    size_t total = 0;
    out.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        uint32_t off = le32(b.data() + list + i * 8), len = le32(b.data() + list + i * 8 + 4);
        if (off > (b.size() - data) / 2 || len > (b.size() - data) / 2 - off ||
            len > kChunkLimit / 2 - total) return false;
        total += len;
        out.push_back(utf16le(b.data() + data + off * size_t(2), len,
                              encrypted ? uint16_t(i * 28807) : 0));
    }
    return true;
}
bool words(const Bytes& b, size_t pos, size_t count, std::vector<uint32_t>& out) {
    if (count > 1000000 || !range(b.size(), pos, count * 4)) return false;
    out.reserve(count);
    for (size_t i = 0; i < count; ++i) out.push_back(le32(b.data() + pos + i * 4));
    return true;
}
size_t pixel_bytes(int w, int h) {
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192 || size_t(w) * h > kChunkLimit / 4) return 0;
    return size_t(w) * h * 4;
}
}  // namespace

const Key rewrite_key = {0x36,0x0f,0xc9,0x37,0x2e,0xba,0x09,0xdc,0xe4,0x0d,0xf2,0x00,0x23,0xa3,0x6e,0x94};
// 以下密钥由 siglus-static-key-tool（resource-crack 模式，已知 Scene.pck/Gameexe.dat 样本）恢复并硬校验；
// 仅用于解密归档自身，不随附任何游戏数据。
const Key stella_key = {0x4e,0x2a,0xb3,0x14,0x4c,0x8c,0x7d,0xed,0xbb,0x08,0xbe,0x12,0xd1,0x4e,0x8b,0x1e};
const Key tsukikana_key = {0x7d,0x32,0x9b,0x22,0x17,0xf2,0x7d,0xf2,0xac,0x04,0xa7,0x0c,0xe9,0x5f,0xbe,0x2d};
const Key ssr_key = {0x64,0x34,0xfd,0x2b,0x6a,0xc2,0x78,0xdd,0xb6,0x21,0xc6,0x32,0xe6,0x43,0x9d,0x1b};
// 银色遥远（银色遥远 V5 / ぎんいろ…）Scene.pck + Gameexe.dat：由 siglus-static-key-tool resource-crack 模式
// 对该作只读数据副本恢复并硬校验（16 场景完整解压校验通过；证据 siglus7/logs/keytool_ysyy.log）。
const Key ysyy_key = {0x03,0x5e,0xa6,0x00,0x5a,0x98,0x24,0x97,0xc9,0x61,0xdf,0x47,0x8f,0x65,0x98,0x1d};

const std::vector<Key>& builtin_keys() {
    static const std::vector<Key> keys = {rewrite_key, stella_key, tsukikana_key, ssr_key, ysyy_key};
    return keys;
}

uint16_t le16(const uint8_t* b) { return uint16_t(b[0] | (uint16_t(b[1]) << 8)); }
uint32_t le32(const uint8_t* b) { return uint32_t(le16(b)) | (uint32_t(le16(b + 2)) << 16); }
std::string lower_ascii(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    return s;
}
std::string utf16le(const uint8_t* p, size_t units, uint16_t mask) {
    std::string out;
    for (size_t i = 0; i < units; ++i) {
        uint32_t cp = le16(p + 2 * i) ^ mask;
        if (cp >= 0xd800 && cp <= 0xdbff && i + 1 < units) {
            uint32_t lo = le16(p + (i + 1) * 2) ^ mask;
            if (lo >= 0xdc00 && lo <= 0xdfff) { cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00); ++i; }
        }
        append_cp(out, cp >= 0xd800 && cp <= 0xdfff ? 0xfffd : cp);
    }
    return out;
}

bool read_key(const GameSource& src, Key& key) {
    Bytes data;
    if (!src.read_file || !src.read_file("key.toml", data) || data.size() > 4096) return false;
    std::string s(data.begin(), data.end());
    auto p = s.find('[');
    // The section heading may precede the byte array.
    const auto eq = s.find('=');
    if (eq != std::string::npos) p = s.find('[', eq);
    if (p == std::string::npos) return false;
    const auto end = s.find(']', ++p);
    if (end == std::string::npos) return false;
    Key candidate{};
    for (auto& byte : candidate) {
        p = s.find_first_not_of(" \t\r\n,", p);
        if (p == std::string::npos || p >= end) return false;
        const bool is_hex = s.compare(p, 2, "0x") == 0;
        if (is_hex) p += 2;
        int value = 0, digits = 0;
        while (p < end && hex(s[p]) >= 0 && (is_hex || (s[p] >= '0' && s[p] <= '9'))) {
            value = value * (is_hex ? 16 : 10) + hex(s[p++]);
            if (++digits > 3 || value > 255) return false;
        }
        if (!digits || (p < end && s.find_first_of(" \t\r\n,", p) != p)) return false;
        byte = uint8_t(value);
    }
    if (s.find_first_not_of(" \t\r\n,", p) != end) return false;
    key = candidate;
    return true;
}
bool config(const GameSource& src, const Key& key, std::string& out) {
    if (!src.read_file) return false;
    for (const char* name : {"Gameexe.chs", "Gameexe.dat"}) {
        Bytes raw, plain;
        if (!src.read_file(name, raw) || raw.size() <= 16 || raw.size() > 8 * 1024 * 1024) continue;
        unmask(raw.data() + 8, raw.size() - 8, kConfigMask, le32(raw.data() + 4) ? &key : nullptr);
        if (unpack(raw.data() + 8, raw.size() - 8, plain) && !(plain.size() % 2)) {
            out = utf16le(plain.data(), plain.size() / 2);
            return true;
        }
    }
    return false;
}

bool Archive::open(Bytes bytes) {
    if (bytes.size() < 92 || bytes.size() > 512 * 1024 * 1024) return false;
    std::array<uint32_t, 23> h{};
    for (size_t i = 0; i < h.size(); ++i) h[i] = le32(bytes.data() + i * 4);
    if (h[0] != 92 || h[14] != h[20] || !h[14] || h[14] > 100000 || h[19] > bytes.size() ||
        !range(bytes.size(), h[17], 8 * size_t(h[20]))) return false;
    std::vector<std::string> names;
    if (!strings(bytes, h[13], h[14], h[15], false, names)) return false;
    std::unordered_map<std::string, uint32_t> next;
    for (uint32_t i = 0; i < names.size(); ++i) next.emplace(lower_ascii(names[i]), i);
    ids.swap(next);
    order = std::move(names);
    // 包级用户命令表：inc_cmd_list (scn_no, offset) 与 inc_cmd_name_index_list。
    cmd_names.clear();
    std::vector<std::string> cnames;
    if (strings(bytes, h[9], h[10], h[11], false, cnames)) cmd_names = std::move(cnames);
    inc_cmds.clear();
    if (range(bytes.size(), h[7], size_t(h[8]) * 8) && h[8] <= 100000) {
        inc_cmds.reserve(h[8]);
        for (uint32_t i = 0; i < h[8]; ++i)
            inc_cmds.emplace_back(int32_t(le32(bytes.data() + h[7] + i * 8)),
                                  int32_t(le32(bytes.data() + h[7] + i * 8 + 4)));
    }
    header = h;
    packed.swap(bytes);
    return true;
}
const std::string& Archive::name_at(size_t i) const {
    static const std::string empty;
    return i < order.size() ? order[i] : empty;
}
const std::string& Archive::cmd_name(size_t i) const {
    static const std::string empty;
    return i < cmd_names.size() ? cmd_names[i] : empty;
}
bool Archive::inc_cmd_target(size_t i, int32_t& scene_no, int32_t& offset) const {
    if (i >= inc_cmds.size()) return false;
    scene_no = inc_cmds[i].first;
    offset = inc_cmds[i].second;
    return true;
}
bool Archive::has(const std::string& name) const { return ids.count(lower_ascii(name)) != 0; }
bool Archive::probe_key(const Key& key) const {
    if (!keyed()) { (void)key; return true; }
    if (order.empty()) return false;
    // 取最短的若干场景做校验（小场景解码快且同样受密钥保护）。
    size_t tested = 0;
    for (size_t i = 0; i < order.size() && tested < 6; ++i) {
        Scene s;
        if (!scene_by_index(i, key, s) || s.code.empty()) return false;
        ++tested;
    }
    return tested > 0;
}
bool Archive::scene_by_index(size_t idx, const Key& key, Scene& out) const {
    if (idx >= order.size()) return false;
    const uint8_t* entry = packed.data() + header[17] + idx * 8;
    const size_t off = le32(entry), size = le32(entry + 4), base = header[19];
    if (size > kChunkLimit || !range(packed.size() - base, off, size)) return false;
    const uint8_t* start = packed.data() + base + off;
    Bytes b(start, start + size);
    if (header[22]) {
        unmask(b.data(), b.size(), kSceneMask, header[21] ? &key : nullptr);
        Bytes plain;
        if (!unpack(b.data(), b.size(), plain)) return false;
        b.swap(plain);
    }
    if (b.size() < 132 || le32(b.data()) != 132) return false;
    std::array<uint32_t, 33> h{};
    for (size_t i = 0; i < h.size(); ++i) h[i] = le32(b.data() + i * 4);
    Scene s;
    if (!h[2] || !range(b.size(), h[1], h[2]) || !strings(b, h[3], h[4], h[5], true, s.strings) ||
        !words(b, h[7], h[8], s.labels) || !words(b, h[9], h[10], s.zlabels) ||
        !words(b, h[31], h[32], s.flag_lines)) return false;
    s.code.assign(b.data() + h[1], b.data() + h[1] + h[2]);
    out = std::move(s);
    return true;
}
bool Archive::scene(const std::string& name, const Key& key, Scene& out) const {
    const auto it = ids.find(lower_ascii(name));
    if (it == ids.end()) return false;
    return scene_by_index(it->second, key, out);
}

bool g00_open(Bytes b, G00Page& out) {
    if (b.size() < 5) return false;
    G00Page pg;
    pg.type = b[0];
    pg.w = le16(b.data() + 1);
    pg.h = le16(b.data() + 3);
    if (pg.type == 2) {
        if (b.size() < 9) return false;
        size_t count = le32(b.data() + 5);
        if (count > 65536 || !range(b.size(), 9, count * 24)) return false;
        const size_t arg = 9 + count * 24;
        if (!unpack(b.data() + arg, b.size() - arg, pg.plain) || pg.plain.size() < 4) return false;
        count = le32(pg.plain.data());
        if (count > 65536 || !range(pg.plain.size(), 4, count * 8)) return false;
        pg.cut_count = uint32_t(count);
    } else {
        pg.cut_count = 1;
        pg.raw = std::move(b);
    }
    out = std::move(pg);
    return true;
}

bool g00_cut(const G00Page& pg, uint32_t index, G00Cut& out) {
    if (pg.type != 2) {
        if (index || pg.type < 0) return false;
        return g00(pg.raw, index, out);
    }
    const Bytes& plain = pg.plain;
    if (index >= pg.cut_count || !range(plain.size(), 4, size_t(pg.cut_count) * 8)) return false;
    G00Cut cut;
    const uint8_t* table = plain.data() + 4 + size_t(index) * 8;
    size_t pos = le32(table), size = le32(table + 4);
    if (!pos || size < 116 || !range(plain.size(), pos, size)) return false;
    const size_t end = pos + size;
    const uint8_t* p = plain.data() + pos;
    const size_t chips = le16(p + 2);
    cut.x = int32_t(le32(p + 4)); cut.y = int32_t(le32(p + 8));
    cut.cx = int32_t(le32(p + 20)); cut.cy = int32_t(le32(p + 24));
    cut.image.width = int32_t(le32(p + 28)); cut.image.height = int32_t(le32(p + 32));
    const size_t n = pixel_bytes(cut.image.width, cut.image.height);
    if (!n || cut.cx < -8192 || cut.cx > 8192 || cut.cy < -8192 || cut.cy > 8192 ||
        cut.x < -8192 || cut.x > 8192 || cut.y < -8192 || cut.y > 8192) return false;
    cut.image.has_alpha = true;
    cut.image.bgra.resize(n, 0);
    pos += 116;
    for (size_t i = 0; i < chips; ++i) {
        if (!range(end, pos, 92)) return false;
        p = plain.data() + pos;
        const int x = le16(p), y = le16(p + 2), sw = le16(p + 6), sh = le16(p + 8);
        const size_t len = pixel_bytes(sw, sh);
        const bool sprite = p[4] == 1;
        pos += 92;
        if (!len || !range(end, pos, len)) return false;
        const int cw = std::min(sw, cut.image.width - x), ch = std::min(sh, cut.image.height - y);
        if (cw > 0 && ch > 0) for (int row = 0; row < ch; ++row) {
            auto* dst = cut.image.bgra.data() + (size_t(y + row) * cut.image.width + x) * 4;
            std::memcpy(dst, plain.data() + pos + size_t(row) * sw * 4, size_t(cw) * 4);
            if (!sprite) for (int col = 0; col < cw; ++col) dst[col * 4 + 3] = 255;
        }
        pos += len;
    }
    out = std::move(cut);
    return true;
}

bool g00(Bytes b, uint32_t index, G00Cut& out) {
    if (b.size() < 5) return false;
    const int type = b[0], w = le16(b.data() + 1), h = le16(b.data() + 3);
    if (type == 2) {
        G00Page pg;
        if (!g00_open(std::move(b), pg)) return false;
        return g00_cut(pg, index, out);
    }
    if (index) return false;
    G00Cut cut;
    Bytes plain;
    const size_t n = pixel_bytes(w, h);
    if (!n) return false;
    cut.image.width = w;
    cut.image.height = h;
    if (type == 3) {
        unmask(b.data() + 5, b.size() - 5, kJpegMask, nullptr);
        if (!jpeg_decode(b.data() + 5, b.size() - 5, cut.image) || cut.image.width != w ||
            cut.image.height != h || cut.image.bgra.size() != n) return false;
    } else if (type == 0) {
        if (!unpack(b.data() + 5, b.size() - 5, cut.image.bgra, true) || cut.image.bgra.size() != n) return false;
    } else if (type == 1) {
        if (!unpack(b.data() + 5, b.size() - 5, plain) || plain.size() < 2) return false;
        const size_t colors = le16(plain.data()), offset = 2 + colors * 4;
        if (!colors || colors > 256 || !range(plain.size(), offset, n / 4)) return false;
        cut.image.has_alpha = true;
        cut.image.bgra.resize(n);
        for (size_t i = 0; i < n / 4; ++i) {
            if (plain[offset + i] >= colors) return false;
            std::memcpy(cut.image.bgra.data() + i * 4, plain.data() + 2 + size_t(plain[offset + i]) * 4, 4);
        }
    } else return false;
    out = std::move(cut);
    return true;
}

}  // namespace vgemu::siglus
