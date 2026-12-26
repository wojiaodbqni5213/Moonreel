// VGEmu core — QLIE engine adapter (R9 E-01). See include/vgemu/qlie_engine.h for the
// attribution / scope notes. Archive + cipher logic is a clean C++17 re-implementation of
// the MIT-licensed format facts in GARbro (morkt) and galgame-renpy-port; no code is copied.
#include "vgemu/qlie_engine.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <utility>

#include "vgemu/fsutil.h"
#include "vgemu/image_io.h"
#include "vgemu/overlay.h"

#ifdef _WIN32
#define QLIE_FSEEK _fseeki64
#define QLIE_FTELL _ftelli64
#else
#define QLIE_FSEEK fseeko
#define QLIE_FTELL ftello
#endif

namespace vgemu {

namespace {

std::string lower_ascii(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}
bool ends_with(const std::string& s, const std::string& suf) {
    return s.size() >= suf.size() && s.compare(s.size() - suf.size(), suf.size(), suf) == 0;
}
bool starts_with(const std::string& s, const std::string& pre) {
    return s.size() >= pre.size() && s.compare(0, pre.size(), pre) == 0;
}
uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
uint32_t rd32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
uint64_t rd64(const uint8_t* p) {
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}
void wr32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
void wr64(uint8_t* p, uint64_t v) { wr32(p, (uint32_t)v); wr32(p + 4, (uint32_t)(v >> 32)); }

std::string utf16_to_utf8(const uint16_t* u, size_t n) {
    std::string o;
    o.reserve(n * 3);
    for (size_t i = 0; i < n; ++i) {
        uint32_t cp = u[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < n && u[i + 1] >= 0xDC00 && u[i + 1] <= 0xDFFF) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (u[i + 1] - 0xDC00);
            ++i;
        } else if (cp >= 0xD800 && cp <= 0xDFFF) {
            cp = 0xFFFD;
        }
        if (cp < 0x80) o.push_back((char)cp);
        else if (cp < 0x800) { o.push_back((char)(0xC0 | (cp >> 6))); o.push_back((char)(0x80 | (cp & 0x3F))); }
        else if (cp < 0x10000) {
            o.push_back((char)(0xE0 | (cp >> 12))); o.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            o.push_back((char)(0x80 | (cp & 0x3F)));
        } else {
            o.push_back((char)(0xF0 | (cp >> 18))); o.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
            o.push_back((char)(0x80 | ((cp >> 6) & 0x3F))); o.push_back((char)(0x80 | (cp & 0x3F)));
        }
    }
    return o;
}

std::string decode_cp932(const uint8_t* p, size_t n) {
    if (!p || n == 0) return std::string();
    TextEncoding used = TextEncoding::Unknown;
    return decode_text_to_utf8(p, n, &used, TextEncoding::Cp932);
}

int pack_order_number(const std::string& name) {
    int v = 0;
    bool seen = false;
    for (char c : name) {
        if (c >= '0' && c <= '9') { v = v * 10 + (c - '0'); seen = true; if (v > 100000) break; }
        else if (seen) break;
    }
    return seen ? v : 0;
}

}  // namespace

// ---------------------------------------------------------------- packed-lane ops
uint64_t qlie_paddw(uint64_t a, uint64_t b) {
    uint64_t r = 0;
    for (int i = 0; i < 4; ++i)
        r |= (uint64_t)(uint16_t)(((a >> (16 * i)) & 0xffff) + ((b >> (16 * i)) & 0xffff)) << (16 * i);
    return r;
}
uint64_t qlie_paddd(uint64_t a, uint64_t b) {
    uint64_t r = 0;
    for (int i = 0; i < 2; ++i)
        r |= (uint64_t)(uint32_t)(((a >> (32 * i)) & 0xffffffffu) + ((b >> (32 * i)) & 0xffffffffu)) << (32 * i);
    return r;
}
uint64_t qlie_paddb(uint64_t a, uint64_t b) {
    uint64_t r = 0;
    for (int i = 0; i < 8; ++i)
        r |= (uint64_t)(uint8_t)(((a >> (8 * i)) & 0xff) + ((b >> (8 * i)) & 0xff)) << (8 * i);
    return r;
}
uint64_t qlie_pslld(uint64_t a, int n) {
    uint64_t r = 0;
    for (int i = 0; i < 2; ++i)
        r |= (uint64_t)(uint32_t)((((a >> (32 * i)) & 0xffffffffu) << n) & 0xffffffffu) << (32 * i);
    return r;
}
uint64_t qlie_psrld(uint64_t a, int n) {
    uint64_t r = 0;
    for (int i = 0; i < 2; ++i)
        r |= (uint64_t)(uint32_t)(((a >> (32 * i)) & 0xffffffffu) >> n) << (32 * i);
    return r;
}

uint32_t qlie_hash_v3(const uint8_t* data, size_t size) {
    uint64_t h = 0, k = 0;
    for (size_t i = 0; i + 8 <= size; i += 8) {
        h = qlie_paddw(h, 0x0307030703070307ull);
        k = qlie_paddw(k, rd64(data + i) ^ h);
    }
    return (uint32_t)(k ^ (k >> 32));
}

uint32_t qlie_hash_v31(const uint8_t* data, size_t size) {
    uint64_t h = 0, k = 0;
    for (size_t i = 0; i + 8 <= size; i += 8) {
        h = qlie_paddw(h, 0xA35793A7A35793A7ull);
        k = qlie_paddw(k, rd64(data + i) ^ h);
        k = qlie_pslld(k, 3) | qlie_psrld(k, 29);
    }
    auto s16 = [](uint64_t v) -> int32_t { int16_t x = (int16_t)(uint16_t)(v & 0xffff); return (int32_t)x; };
    return (uint32_t)(s16(k) * s16(k >> 32) + s16(k >> 16) * s16(k >> 48));
}

QlieMt::QlieMt(uint32_t seed) {
    mt[0] = seed;
    for (int i = 1; i < 64; ++i) mt[i] = 0x6611BC19u * (mt[i - 1] ^ (mt[i - 1] >> 30)) + (uint32_t)i;
    mti = 64;
}
void QlieMt::xor_state(const uint8_t* data, size_t size) {
    size_t n = std::min<size_t>(size / 4, 64);
    for (size_t i = 0; i < n; ++i) mt[i] ^= rd32(data + i * 4);
}
uint32_t QlieMt::rand() {
    static const uint32_t mag01[2] = {0, 0x9908B0DFu};
    if (mti >= 64) {
        int kk;
        for (kk = 0; kk < 64 - 39; ++kk) {
            uint32_t y = (mt[kk] & 0x80000000u) | ((mt[kk + 1] & 0x7FFFFFFFu) >> 1);
            mt[kk] = mt[kk + 39] ^ y ^ mag01[mt[kk + 1] & 1];
        }
        for (; kk < 63; ++kk) {
            uint32_t y = (mt[kk] & 0x80000000u) | ((mt[kk + 1] & 0x7FFFFFFFu) >> 1);
            mt[kk] = mt[kk + 39 - 64] ^ y ^ mag01[mt[kk + 1] & 1];
        }
        uint32_t y = (mt[63] & 0x80000000u) | ((mt[0] & 0x7FFFFFFFu) >> 1);
        mt[63] = mt[38] ^ y ^ mag01[mt[62] & 1];
        mti = 0;
    }
    uint32_t y = mt[mti++];
    y ^= y >> 11;
    y ^= (y << 7) & 0x9C4F88E3u;
    y ^= (y << 15) & 0xE7F70000u;
    y ^= y >> 18;
    return y;
}
uint64_t QlieMt::rand64() {
    uint64_t v = rand();
    return v | ((uint64_t)rand() << 32);
}

bool qlie_decompress_1pc(const uint8_t* data, size_t size, std::vector<uint8_t>& out) {
    out.clear();
    if (!data || size < 12 || rd32(data) != 0xFF435031u) return false;
    const bool is16 = (data[4] & 1) != 0;
    const int32_t olen = (int32_t)rd32(data + 8);
    if (olen < 0 || olen > (64 << 20)) return false;
    out.reserve((size_t)olen);
    size_t src = 12;
    uint8_t nl[256], nr[256];
    std::vector<uint8_t> stack;
    while (src < size) {
        for (int i = 0; i < 256; ++i) nl[i] = (uint8_t)i;
        int i = 0;
        while (i < 256) {
            if (src >= size) break;
            int count = data[src++];
            if (count > 127) { i += count - 127; count = 0; }
            if (i > 255) break;
            count++;
            for (int k = 0; k < count; ++k) {
                if (src >= size) return false;
                nl[i] = data[src++];
                if (nl[i] != (uint8_t)i) {
                    if (src >= size) return false;
                    nr[i] = data[src++];
                }
                ++i;
                if (i > 255) break;
            }
        }
        if (src >= size) break;
        size_t block = 0;
        if (is16) {
            if (src + 2 > size) break;
            block = rd16(data + src); src += 2;
        } else {
            if (src + 4 > size) break;
            block = rd32(data + src); src += 4;
        }
        stack.clear();
        while (block > 0 || !stack.empty()) {
            uint8_t v;
            if (!stack.empty()) { v = stack.back(); stack.pop_back(); }
            else {
                if (src >= size) return false;
                v = data[src++];
                --block;
            }
            if (nl[v] == v) {
                if (out.size() >= (size_t)olen) return false;
                out.push_back(v);
            } else {
                stack.push_back(nr[v]);
                stack.push_back(nl[v]);
                if (stack.size() > 4096) return false;
            }
        }
    }
    if (out.size() != (size_t)olen) { out.clear(); return false; }
    return true;
}

std::vector<uint8_t> qlie_decrypt_name_v2(const uint8_t* raw, size_t len, uint32_t name_key) {
    uint32_t key = (uint32_t)len + (name_key ^ 0x3Eu);
    std::vector<uint8_t> o(len);
    for (size_t k = 0; k < len; ++k) o[k] = (uint8_t)(raw[k] ^ (uint8_t)(((k + 1) ^ key) + k + 1));
    return o;
}

std::vector<uint8_t> qlie_decrypt_name_v31(const uint8_t* raw, size_t len, uint32_t name_key) {
    size_t cc = len / 2;
    uint32_t h = (uint32_t)((cc * cc) ^ cc);
    h ^= 0x3E13u ^ (name_key >> 16) ^ name_key;
    h &= 0xFFFFu;
    uint32_t key = h;
    std::vector<uint8_t> o(raw, raw + len);
    for (size_t i = 0; i < cc; ++i) {
        key = h + (uint32_t)i + 8 * key;
        o[i * 2] ^= (uint8_t)(key & 0xff);
        o[i * 2 + 1] ^= (uint8_t)((key >> 8) & 0xff);
    }
    return o;
}

void qlie_decrypt_v2_entry(uint8_t* data, size_t size, uint32_t arc_key) {
    uint64_t h = 0xA73C5F9DA73C5F9Dull;
    uint32_t x = ((uint32_t)size + arc_key) ^ 0xFEC9753Eu;
    uint64_t x64 = (uint64_t)x | ((uint64_t)x << 32);
    for (size_t i = 0; i + 8 <= size; i += 8) {
        h = qlie_paddd(h, 0xCE24F523CE24F523ull) ^ x64;
        uint64_t cur = rd64(data + i) ^ h;
        wr64(data + i, cur);
        x64 = cur;
    }
}

void qlie_decrypt_v3_entry(uint8_t* data, size_t size, const uint8_t* rawname, size_t rawname_len,
                           uint32_t arc_key, const std::vector<uint8_t>* keyfile,
                           const std::vector<uint8_t>* gamekey) {
    const bool has_gk = gamekey != nullptr && !gamekey->empty();
    if (keyfile == nullptr || keyfile->empty() || size < 8) {
        qlie_decrypt_v2_entry(data, size, arc_key);
        return;
    }
    uint32_t hash = 0x85F532, seed = 0x33F641;
    for (size_t i = 0; i < rawname_len; ++i) {
        hash += (uint32_t)(i & 0xFF) * rawname[i];
        seed ^= hash;
    }
    uint32_t len = (uint32_t)size;
    seed += arc_key ^ (7 * (len & 0xFFFFFFu) + len + hash + (hash ^ len ^ 0x8F32DCu));
    seed = 9 * (seed & 0xFFFFFFu);
    if (has_gk) seed ^= 0x453A;
    QlieMt mt(seed);
    mt.xor_state(keyfile->data(), keyfile->size());
    if (has_gk) mt.xor_state(gamekey->data(), gamekey->size());
    uint64_t table[16];
    for (int i = 0; i < 16; ++i) table[i] = mt.rand64();
    for (int i = 0; i < 9; ++i) mt.rand();
    uint64_t h64 = mt.rand64();
    uint32_t t = mt.rand() & 0xF;
    for (size_t i = 0; i + 8 <= size; i += 8) {
        uint64_t tv = table[t];
        h64 = qlie_paddd(h64 ^ tv, tv);
        uint64_t d = rd64(data + i) ^ h64;
        wr64(data + i, d);
        h64 = qlie_paddb(h64, d) ^ d;
        h64 = qlie_paddw(qlie_pslld(h64, 1), d);
        t = (t + 1) & 0xF;
    }
}

namespace {
std::vector<uint32_t> v31_table(size_t length, uint32_t seed, uint32_t key) {
    std::vector<uint32_t> t(length);
    for (size_t i = 0; i < length; ++i) {
        uint64_t x = (uint64_t)key * (uint64_t)(seed ^ key);
        seed = (uint32_t)((x >> 32) + x);
        t[i] = seed;
    }
    return t;
}
}  // namespace

void qlie_decrypt_v31_entry(uint8_t* data, size_t size, const uint16_t* name16, size_t name_len, int32_t method,
                            uint32_t arc_key, const std::vector<uint8_t>* keyfile) {
    if (method == 0) return;
    if (size < 8) return;
    const uint32_t len = (uint32_t)size;
    if (method == 1) {
        uint32_t hash = 0x85F532, seed = 0x33F641;
        for (size_t i = 0; i < name_len; ++i) {
            hash += (uint32_t)name16[i] << (i & 7);
            seed ^= hash;
        }
        seed += arc_key ^ (7 * (len & 0xFFFFFFu) + len + hash + (hash ^ len ^ 0x8F32DCu));
        seed = 9 * (seed & 0xFFFFFFu);
        std::vector<uint32_t> table = v31_table(0x20, seed, 0x8DF21431u);
        uint32_t k = 2 * (table[0xD] & 0xF);
        uint64_t h64 = (uint64_t)table[6] | ((uint64_t)table[7] << 32);
        for (size_t i = 0; i + 8 <= size; i += 8) {
            uint64_t tv = (uint64_t)table[k] | ((uint64_t)table[k + 1] << 32);
            h64 = qlie_paddd(h64 ^ tv, tv);
            uint64_t d = rd64(data + i) ^ h64;
            wr64(data + i, d);
            h64 = qlie_paddb(h64, d) ^ d;
            h64 = qlie_paddw(qlie_pslld(h64, 1), d);
            k = (k + 2) & 0x1F;
        }
    } else {
        uint32_t hash = 0x86F7E2, seed = 0x4437F1;
        for (size_t i = 0; i < name_len; ++i) {
            hash += (uint32_t)name16[i] << (i & 7);
            seed ^= hash;
        }
        seed += arc_key ^ (13 * (len & 0xFFFFFFu) + len + hash + (hash ^ len ^ 0x56E213u));
        seed = 13 * (seed & 0xFFFFFFu);
        std::vector<uint32_t> table = v31_table(0x20, seed, 0x8A77F473u);
        // key data: 0x400 bytes, optionally XORed with the key file.
        uint8_t kd[0x400];
        for (int i = 0; i < 0x100; ++i) {
            int32_t h = (i % 3) ? (i + 7) * -(i + 3) : (i + 7) * (i + 3);
            wr32(kd + i * 4, (uint32_t)h);
        }
        if (keyfile != nullptr && keyfile->size() >= 128) {
            size_t kf = keyfile->size();
            size_t k = (*keyfile)[49] % 73 + 128;
            size_t l = (*keyfile)[79] % 7 + 7;
            for (size_t i = 0; i < sizeof(kd); ++i) {
                k = (k + l) % kf;
                kd[i] ^= (*keyfile)[k];
            }
        }
        uint32_t k = (8 * (table[8] & 0xD)) & 0x7F;
        uint64_t h64 = (uint64_t)table[6] | ((uint64_t)table[7] << 32);
        for (size_t i = 0; i + 8 <= size; i += 8) {
            size_t ti = 2 * (k & 0xF);
            uint64_t tv = ((uint64_t)table[ti] | ((uint64_t)table[ti + 1] << 32)) ^ rd64(kd + 8 * k);
            h64 = qlie_paddd(h64 ^ tv, tv);
            uint64_t d = rd64(data + i) ^ h64;
            wr64(data + i, d);
            h64 = qlie_paddb(h64, d) ^ d;
            h64 = qlie_paddw(qlie_pslld(h64, 1), d);
            k = (k + 1) & 0x7F;
        }
    }
}

bool qlie_find_game_key(const uint8_t* exe, size_t size, std::vector<uint8_t>& key) {
    key.clear();
    if (!exe || size < 0x110) return false;
    static const char kMarker[] = "IconKeyImage";
    static const char kIcon[] = "\x05TIcon";
    // Look for the Delphi form's IconKeyImage picture payload (original GARbro heuristic:
    // TFORM1 resource -> IconKeyImage -> Picture.Data starting with \x05TIcon -> 256 bytes).
    const uint8_t* p = exe;
    const uint8_t* end = exe + size;
    while (p + sizeof(kMarker) <= end) {
        const uint8_t* f = std::search(p, end, kMarker, kMarker + sizeof(kMarker) - 1);
        if (f == end) break;
        const uint8_t* lim = std::min(end, f + 4096);
        const uint8_t* t = std::search(f, lim, kIcon, kIcon + 6);
        if (t != lim && (size_t)(end - t) >= 6 + 0x100) {
            key.assign(t + 6, t + 6 + 0x100);
            return true;
        }
        p = f + 1;
    }
    return false;
}

// ---------------------------------------------------------------- QliePack
struct QliePack::Impl {
    std::FILE* fp = nullptr;
    std::string path;
    int major = 0, minor = 0;
    uint32_t arc_key = 0;
    int mode = 0;  // 2 = V2, 30 = V3.0, 31 = V3.1
    std::vector<QliePackEntry> entries;
    std::vector<uint8_t> keyfile;
    std::vector<uint8_t> gamekey;

    bool read_raw(const QliePackEntry& e, std::vector<uint8_t>& out) const {
        if (!fp) return false;
        out.resize(e.size);
        if (e.size == 0) return true;
        if (QLIE_FSEEK(fp, (int64_t)e.offset, SEEK_SET) != 0) return false;
        return std::fread(out.data(), 1, e.size, fp) == e.size;
    }
    bool decode_entry(const QliePackEntry& e, std::vector<uint8_t>& out, std::string* err) const {
        if (!read_raw(e, out)) { if (err) *err = "read failed at offset " + std::to_string(e.offset); return false; }
        if (e.method != 0 && out.size() >= 8) {
            if (mode == 31)
                qlie_decrypt_v31_entry(out.data(), out.size(), e.name16.empty() ? nullptr : e.name16.data(),
                                       e.name16.size(), e.method, arc_key,
                                       keyfile.empty() ? nullptr : &keyfile);
            else if (mode == 30)
                qlie_decrypt_v3_entry(out.data(), out.size(), e.rawname.data(), e.rawname.size(), arc_key,
                                      keyfile.empty() ? nullptr : &keyfile,
                                      gamekey.empty() ? nullptr : &gamekey);
            else
                qlie_decrypt_v2_entry(out.data(), out.size(), arc_key);
        }
        if (e.packed && out.size() >= 4 && rd32(out.data()) == 0xFF435031u) {
            std::vector<uint8_t> dec;
            if (qlie_decompress_1pc(out.data(), out.size(), dec)) out.swap(dec);
        }
        return true;
    }
};

QliePack::QliePack() : impl_(new Impl) {}
QliePack::~QliePack() { close(); }
void QliePack::close() {
    if (impl_ && impl_->fp) { std::fclose(impl_->fp); impl_->fp = nullptr; }
    if (impl_) { impl_->entries.clear(); impl_->keyfile.clear(); impl_->gamekey.clear(); }
}
bool QliePack::is_open() const { return impl_ && impl_->fp != nullptr; }
int QliePack::major() const { return impl_->major; }
int QliePack::minor() const { return impl_->minor; }
uint32_t QliePack::arc_key() const { return impl_->arc_key; }
const std::string& QliePack::path() const { return impl_->path; }
const std::vector<QliePackEntry>& QliePack::entries() const { return impl_->entries; }

bool QliePack::open(const std::string& path, const std::vector<uint8_t>* keyfile,
                    const std::vector<uint8_t>* gamekey, std::string* err) {
    close();
    Impl& I = *impl_;
    I.path = path;
    I.fp = open_file_utf8(path, "rb");
    if (!I.fp) { if (err) *err = "cannot open " + path; return false; }
    if (QLIE_FSEEK(I.fp, 0, SEEK_END) != 0) { close(); if (err) *err = "seek failed"; return false; }
    int64_t fsz = QLIE_FTELL(I.fp);
    if (fsz < 0x41C + 0x1C) { close(); if (err) *err = "pack too small"; return false; }
    uint64_t size = (uint64_t)fsz;
    uint8_t tr[0x1c];
    if (QLIE_FSEEK(I.fp, fsz - 0x1c, SEEK_SET) != 0 || std::fread(tr, 1, 0x1c, I.fp) != 0x1c) {
        close(); if (err) *err = "trailer read failed"; return false;
    }
    if (std::memcmp(tr, "FilePackVer", 11) != 0 || tr[12] != '.') {
        close(); if (err) *err = "not a QLIE pack (no FilePackVer trailer)"; return false;
    }
    I.major = tr[11] - '0';
    I.minor = tr[13] - '0';
    int32_t count = (int32_t)rd32(tr + 0x10);
    uint64_t idx_off = rd64(tr + 0x14);
    if (count <= 0 || count > 2000000 || idx_off >= size || size - idx_off > (uint64_t)256 << 20) {
        close(); if (err) *err = "bad pack index footer"; return false;
    }
    if (I.major == 3 && I.minor == 0) I.mode = 30;
    else if (I.major == 3 && I.minor == 1) I.mode = 31;
    else if (I.major == 2) I.mode = 2;
    else { close(); if (err) *err = "unsupported FilePackVer " + std::to_string(I.major) + "." + std::to_string(I.minor); return false; }

    uint8_t kd[0x100];
    if (QLIE_FSEEK(I.fp, fsz - 0x41C, SEEK_SET) != 0 || std::fread(kd, 1, 0x100, I.fp) != 0x100) {
        close(); if (err) *err = "key block read failed"; return false;
    }
    I.arc_key = (I.mode == 31 ? qlie_hash_v31(kd, 0x100) : qlie_hash_v3(kd, 0x100)) & 0x0FFFFFFFu;
    if (I.mode == 30) {
        if (keyfile) I.keyfile = *keyfile;
        if (gamekey) I.gamekey = *gamekey;
    }
    // read index blob
    std::vector<uint8_t> idx((size_t)(size - idx_off));
    if (QLIE_FSEEK(I.fp, (int64_t)idx_off, SEEK_SET) != 0 || std::fread(idx.data(), 1, idx.size(), I.fp) != idx.size()) {
        close(); if (err) *err = "index read failed"; return false;
    }
    I.entries.clear();
    I.entries.reserve((size_t)count);
    size_t p = 0;
    for (int32_t n = 0; n < count; ++n) {
        if (p + 2 > idx.size()) { close(); if (err) *err = "truncated index"; return false; }
        uint16_t nl = rd16(idx.data() + p);
        p += 2;
        if (nl > 0x100) { close(); if (err) *err = "bad name length"; return false; }
        size_t rawlen = (size_t)nl * (I.mode == 31 ? 2 : 1);
        if (p + rawlen + 28 > idx.size()) { close(); if (err) *err = "truncated index entry"; return false; }
        QliePackEntry e;
        if (I.mode == 31) {
            std::vector<uint8_t> dec = qlie_decrypt_name_v31(idx.data() + p, rawlen, I.arc_key);
            e.name16.resize(nl);
            for (size_t i = 0; i < nl; ++i) e.name16[i] = rd16(dec.data() + i * 2);
            e.name = utf16_to_utf8(e.name16.data(), e.name16.size());
        } else {
            e.rawname = qlie_decrypt_name_v2(idx.data() + p, rawlen, I.arc_key);
            e.name = decode_cp932(e.rawname.data(), e.rawname.size());
        }
        p += rawlen;
        e.offset = rd64(idx.data() + p);
        e.size = rd32(idx.data() + p + 8);
        e.unpacked = rd32(idx.data() + p + 12);
        e.packed = rd32(idx.data() + p + 16) != 0;
        e.method = (int32_t)rd32(idx.data() + p + 20);
        e.hash = rd32(idx.data() + p + 24);
        p += 28;
        if (e.offset > size || (uint64_t)e.size > size - e.offset) { close(); if (err) *err = "entry out of range"; return false; }
        e.name = QlieVfs::normalize(e.name);
        bool is_pkf = lower_ascii(e.name).find("pack_keyfile") != std::string::npos;
        I.entries.push_back(std::move(e));
        if (is_pkf) {
            const QliePackEntry& pe = I.entries.back();
            std::vector<uint8_t> data;
            std::string derr;
            if (I.decode_entry(pe, data, &derr)) I.keyfile = data;
        }
    }
    return true;
}

bool QliePack::read_entry(size_t index, std::vector<uint8_t>& out, std::string* err) const {
    if (!impl_ || !impl_->fp) { if (err) *err = "pack not open"; return false; }
    if (index >= impl_->entries.size()) { if (err) *err = "entry index out of range"; return false; }
    return impl_->decode_entry(impl_->entries[index], out, err);
}

// ---------------------------------------------------------------- QlieVfs
struct QlieVfs::Impl {
    std::string root, game_key_source;
    std::vector<std::unique_ptr<QliePack>> packs;
    std::vector<std::string> pack_paths;
    std::map<std::string, std::pair<int, size_t>> index;
    int keyfile_bytes = 0, entries = 0, packed = 0, encrypted = 0, plain = 0;
    bool has_gamekey = false;
};

QlieVfs::QlieVfs() : impl_(new Impl) {}
QlieVfs::~QlieVfs() { close(); }
void QlieVfs::close() {
    if (!impl_) return;
    impl_->packs.clear(); impl_->pack_paths.clear(); impl_->index.clear();
    impl_->entries = impl_->packed = impl_->encrypted = impl_->plain = 0;
    impl_->keyfile_bytes = 0; impl_->has_gamekey = false; impl_->game_key_source.clear();
}
bool QlieVfs::is_open() const { return impl_ && !impl_->packs.empty(); }
const std::string& QlieVfs::root() const { return impl_->root; }
const std::string& QlieVfs::game_key_source() const { return impl_->game_key_source; }
int QlieVfs::pack_count() const { return (int)impl_->packs.size(); }
int QlieVfs::entry_count() const { return impl_->entries; }
const std::vector<QliePackEntry>& QlieVfs::pack_entries(int pack) const { return impl_->packs[(size_t)pack]->entries(); }
const std::string& QlieVfs::pack_path(int pack) const { return impl_->pack_paths[(size_t)pack]; }
int QlieVfs::pack_major(int pack) const { return impl_->packs[(size_t)pack]->major(); }
int QlieVfs::pack_minor(int pack) const { return impl_->packs[(size_t)pack]->minor(); }

std::string QlieVfs::normalize(const std::string& name) {
    std::string s = name;
    for (char& c : s) if (c == '\\') c = '/';
    return lower_ascii(s);
}

bool QlieVfs::open(const std::string& game_root_in, std::string* err) {
    close();
    Impl& I = *impl_;
    std::string gr = game_root_in;
    while (gr.size() > 1 && (gr.back() == '/' || gr.back() == '\\')) gr.pop_back();
    I.root = gr;
    std::string gd = gr + "/GameData";
    std::vector<DirEntry> ents;
    bool gd_ok = list_dir_utf8(gd, ents);
    std::vector<std::string> pack_names;
    std::string pack_dir = gd;
    if (gd_ok) {
        for (const auto& d : ents)
            if (!d.is_dir && lower_ascii(d.name).size() > 5 && ends_with(lower_ascii(d.name), ".pack")) pack_names.push_back(d.name);
    }
    if (pack_names.empty()) {
        // Maybe the caller pointed at the GameData directory itself.
        if (list_dir_utf8(gr, ents)) {
            for (const auto& d : ents)
                if (!d.is_dir && ends_with(lower_ascii(d.name), ".pack")) pack_names.push_back(d.name);
            if (!pack_names.empty()) pack_dir = gr;
        }
    }
    if (pack_names.empty()) { if (err) *err = "no QLIE .pack found in GameData"; return false; }
    std::sort(pack_names.begin(), pack_names.end(), [](const std::string& a, const std::string& b) {
        int na = pack_order_number(a), nb = pack_order_number(b);
        if (na != nb) return na < nb;
        return lower_ascii(a) < lower_ascii(b);
    });

    // key.fkey candidates
    std::vector<uint8_t> keyfile;
    bool has_kf = false;
    const std::string kf_cands[] = {gr + "/DLL/key.fkey", gr + "/dll/key.fkey", gr + "/DLL/Key.fkey",
                                    gr + "/key.fkey", pack_dir + "/key.fkey"};
    for (const std::string& c : kf_cands) {
        if (read_file_utf8(c, keyfile)) { has_kf = !keyfile.empty(); break; }
    }
    I.keyfile_bytes = has_kf ? (int)keyfile.size() : 0;

    // game key from exe icon payload
    std::vector<uint8_t> gamekey;
    std::vector<DirEntry> rents;
    if (list_dir_utf8(gr, rents)) {
        std::vector<std::string> exes;
        for (const auto& d : rents) {
            std::string ln = lower_ascii(d.name);
            if (!d.is_dir && ends_with(ln, ".exe")) exes.push_back(d.name);
        }
        std::sort(exes.begin(), exes.end());
        for (const std::string& xn : exes) {
            uint64_t esz = 0;
            if (!file_size_utf8(gr + "/" + xn, esz) || esz < 0x200 || esz > (256ull << 20)) continue;
            std::vector<uint8_t> exe;
            if (!read_file_utf8(gr + "/" + xn, exe)) continue;
            if (qlie_find_game_key(exe.data(), exe.size(), gamekey)) { I.game_key_source = xn; break; }
        }
    }
    I.has_gamekey = !gamekey.empty();
    if (I.game_key_source.empty()) I.game_key_source = "none";

    int opened = 0;
    for (const std::string& pn : pack_names) {
        std::string p = pack_dir + "/" + pn;
        std::unique_ptr<QliePack> pk(new QliePack);
        std::string perr;
        if (!pk->open(p, has_kf ? &keyfile : nullptr, I.has_gamekey ? &gamekey : nullptr, &perr)) continue;
        for (const auto& e : pk->entries()) {
            if (lower_ascii(e.name).find("pack_keyfile") != std::string::npos) continue;
            ++I.entries;
            if (e.packed) ++I.packed;
            if (e.method != 0) ++I.encrypted; else ++I.plain;
        }
        I.pack_paths.push_back(p);
        I.packs.push_back(std::move(pk));
        ++opened;
    }
    if (opened == 0) { if (err) *err = "no readable QLIE pack"; return false; }
    for (size_t pi = 0; pi < I.packs.size(); ++pi) {
        const auto& es = I.packs[pi]->entries();
        for (size_t ei = 0; ei < es.size(); ++ei) {
            if (lower_ascii(es[ei].name).find("pack_keyfile") != std::string::npos) continue;
            I.index[es[ei].name] = {(int)pi, ei};  // higher-numbered packs override lower ones
        }
    }
    return true;
}

bool QlieVfs::find(const std::string& name, int* pack_index, size_t* entry_index) const {
    if (!impl_) return false;
    auto it = impl_->index.find(normalize(name));
    if (it == impl_->index.end()) return false;
    if (pack_index) *pack_index = it->second.first;
    if (entry_index) *entry_index = it->second.second;
    return true;
}
bool QlieVfs::exists(const std::string& name) const { return find(name, nullptr, nullptr); }
bool QlieVfs::read(const std::string& name, std::vector<uint8_t>& out, std::string* err) const {
    int pi = 0; size_t ei = 0;
    if (!find(name, &pi, &ei)) { if (err) *err = "not found: " + name; return false; }
    return impl_->packs[(size_t)pi]->read_entry(ei, out, err);
}
std::vector<std::string> QlieVfs::names() const {
    std::vector<std::string> r;
    r.reserve(impl_->index.size());
    for (const auto& kv : impl_->index) r.push_back(kv.first);
    return r;
}

// ---------------------------------------------------------------- script decoding / parsing
bool qlie_decode_script(const VgemuConfig& cfg, const uint8_t* raw, size_t size, std::string& out_utf8,
                        std::string* enc_name) {
    out_utf8.clear();
    if (enc_name) enc_name->clear();
    if (size == 0) return true;
    TextEncoding used = TextEncoding::Unknown;
    std::string derr;
    if (cfg.text.has_encoding) {
        // User / env explicit encoding: strict only, never fall back.
        if (game_config_decode_text(cfg, raw, size, out_utf8, &used, &derr)) {
            if (enc_name) *enc_name = text_encoding_name(used);
            return true;
        }
        return false;
    }
    // Auto mode. ImoScript is Shift-JIS (CP932) or UTF-16LE (with or without BOM); generic
    // statistics can mislabel Shift-JIS as GBK, so try in format order with strict decoding.
    auto strict = [&](TextEncoding te, const char* name, std::string& o) -> bool {
        VgemuConfig t;
        t.text.has_encoding = true;
        t.text.encoding = te;
        t.text.encoding_name = name;
        std::string e2;
        TextEncoding u2 = TextEncoding::Unknown;
        return game_config_decode_text(t, raw, size, o, &u2, &e2);
    };
    const bool bom16 = size >= 2 && ((raw[0] == 0xFF && raw[1] == 0xFE) || (raw[0] == 0xFE && raw[1] == 0xFF));
    const bool bom8 = size >= 3 && raw[0] == 0xEF && raw[1] == 0xBB && raw[2] == 0xBF;
    bool looks16 = bom16;
    if (!looks16 && size >= 8) {
        size_t nul_even = 0, nul_odd = 0, n = std::min<size_t>(size, 512) & ~(size_t)1;
        for (size_t i = 0; i < n; i += 2) { if (raw[i] == 0) ++nul_even; if (raw[i + 1] == 0) ++nul_odd; }
        looks16 = nul_odd > n / 8 && nul_even == 0;
    }
    if (bom8) {
        if (strict(TextEncoding::Utf8, "UTF-8", out_utf8)) { if (enc_name) *enc_name = "UTF-8"; return true; }
    } else if (looks16) {
        const char* nm = bom16 && raw[0] == 0xFE ? "UTF-16BE" : "UTF-16LE";
        if (strict(bom16 && raw[0] == 0xFE ? TextEncoding::Utf16BE : TextEncoding::Utf16LE, nm, out_utf8)) {
            if (enc_name) *enc_name = nm;
            return true;
        }
    }
    if (strict(TextEncoding::Cp932, "CP932", out_utf8)) { if (enc_name) *enc_name = "CP932"; return true; }
    if (strict(TextEncoding::Gbk, "GBK", out_utf8)) { if (enc_name) *enc_name = "GBK"; return true; }
    if (strict(TextEncoding::Utf8, "UTF-8", out_utf8)) { if (enc_name) *enc_name = "UTF-8"; return true; }
    // Lax fallback for unconfigured titles with non-standard bytes.
    used = TextEncoding::Unknown;
    out_utf8 = decode_text_to_utf8(raw, size, &used, TextEncoding::Cp932);
    if (enc_name) *enc_name = text_encoding_name(used);
    return true;
}

namespace {
std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}
// [rb,base,ruby] -> base ; [n] -> "\n" ; other [xxx,yyy] -> dropped if they look like a tag.
std::string clean_dialogue_text(const std::string& in) {
    std::string s = in;
    std::string o;
    o.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        if (s[i] == '[') {
            size_t e = s.find(']', i);
            if (e != std::string::npos) {
                std::string tag = s.substr(i + 1, e - i - 1);
                if (tag == "n") { o += "\n"; i = e + 1; continue; }
                if (starts_with(tag, "rb,")) {
                    // base = text between first and second comma
                    size_t c1 = tag.find(',');
                    size_t c2 = tag.find(',', c1 + 1);
                    if (c2 != std::string::npos) { o += tag.substr(c1 + 1, c2 - c1 - 1); i = e + 1; continue; }
                }
                if (starts_with(tag, "br")) { i = e + 1; continue; }
            }
        }
        o.push_back(s[i]);
        ++i;
    }
    std::string r = trim(o);
    // ImoScripter indents narration with full-width spaces (U+3000); they are layout, not text.
    while (starts_with(r, "\xE3\x80\x80")) r = r.substr(3);
    while (!r.empty() && r.back() == ' ') r.pop_back();
    return r;
}
bool is_ascii_word_char(char c) { return std::isalnum((unsigned char)c) || c == '_'; }
}  // namespace

void qlie_parse_dialogues(const std::string& file, const std::string& text, std::vector<QlieDialogue>& out,
                          int* voice_lines) {
    size_t p = 0;
    int line_no = 0;
    std::string pending_speaker, pending_voice;
    while (p <= text.size()) {
        size_t nl = text.find('\n', p);
        std::string line = text.substr(p, nl == std::string::npos ? std::string::npos : nl - p);
        ++line_no;
        if (nl == std::string::npos) p = text.size() + 1; else p = nl + 1;
        std::string t = trim(line);
        if (t.empty()) continue;
        if (t[0] == '@' || t[0] == '\\' || t[0] == '^') continue;
        if (starts_with(t, "\xEF\xBC\x85")) {  // U+FF05 full-width percent: voice id line
            pending_voice = trim(t.substr(3));
            if (voice_lines) ++*voice_lines;
            continue;
        }
        if (starts_with(t, "\xE3\x80\x90")) {  // 【speaker】
            size_t e = t.find("\xE3\x80\x91");
            if (e != std::string::npos) {
                pending_speaker = t.substr(3, e - 3);
                continue;
            }
        }
        // "name,char,message" one-line dialogue form (VNTranslationTools QlieScript fact).
        std::string speaker = pending_speaker, body = t;
        size_t c0 = t.find(',');
        if (c0 != std::string::npos && c0 > 0 && c0 < 24) {
            bool word = true;
            for (size_t k = 0; k < c0; ++k) if (!is_ascii_word_char(t[k])) { word = false; break; }
            size_t c1 = t.find(',', c0 + 1);
            if (word && c1 != std::string::npos && c1 > c0 + 1) {
                std::string first = t.substr(0, c0);
                if (first != "select") {
                    speaker = t.substr(c0 + 1, c1 - c0 - 1);
                    body = t.substr(c1 + 1);
                }
            }
        }
        QlieDialogue d;
        d.file = file;
        d.speaker = speaker;
        d.text = clean_dialogue_text(body);
        d.voice = pending_voice;
        d.line_no = line_no;
        pending_speaker.clear();
        pending_voice.clear();
        if (!d.text.empty()) out.push_back(std::move(d));
    }
}

// ---------------------------------------------------------------- title layout / ABMP
namespace {
std::string strip_quotes(const std::string& s) {
    std::string t = trim(s);
    if (t.size() >= 2 && t.front() == '"' && t.back() == '"') return t.substr(1, t.size() - 2);
    return t;
}
std::vector<std::string> split_commas(const std::string& s) {
    std::vector<std::string> r;
    size_t p = 0;
    while (true) {
        size_t c = s.find(',', p);
        if (c == std::string::npos) { r.push_back(s.substr(p)); break; }
        r.push_back(s.substr(p, c - p));
        p = c + 1;
    }
    return r;
}
}  // namespace

std::vector<QlieTitleObject> qlie_parse_title_layout(const std::string& text) {
    std::vector<QlieTitleObject> objs;
    int cur = -1;
    size_t p = 0;
    while (p <= text.size()) {
        size_t nl = text.find('\n', p);
        std::string line = trim(text.substr(p, nl == std::string::npos ? std::string::npos : nl - p));
        if (nl == std::string::npos) p = text.size() + 1; else p = nl + 1;
        if (line.empty()) continue;
        if (starts_with(line, "\\scp,")) {
            QlieTitleObject o;
            o.name = trim(line.substr(5));
            objs.push_back(std::move(o));
            cur = (int)objs.size() - 1;
            continue;
        }
        if (cur < 0) continue;
        if (starts_with(line, "\\del") || line == "\\ret" || starts_with(line, "\\sub") || starts_with(line, "\\go")) {
            cur = -1;
            continue;
        }
        QlieTitleObject& o = objs[(size_t)cur];
        if (starts_with(line, "\\l,")) {
            o.load = strip_quotes(line.substr(3));
        } else if (starts_with(line, "\\li,")) {
            auto parts = split_commas(line.substr(4));
            if (parts.size() >= 2) {
                int idx = std::atoi(trim(parts[0]).c_str());
                std::string nm = strip_quotes(parts[1]);
                if (!nm.empty()) o.list_images.push_back({idx, nm});
            }
        } else if (starts_with(line, "\\p,")) {
            auto parts = split_commas(line.substr(3));
            if (parts.size() >= 2) {
                o.x = std::atoi(trim(parts[0]).c_str());
                o.y = std::atoi(trim(parts[1]).c_str());
                if (parts.size() >= 3) o.z = std::atoi(trim(parts[2]).c_str());
                o.has_pos = true;
            }
        } else if (starts_with(line, "\\us,")) {
            o.handler = strip_quotes(line.substr(4));
        }
    }
    for (auto& o : objs)
        std::sort(o.list_images.begin(), o.list_images.end(),
                  [](const std::pair<int, std::string>& a, const std::pair<int, std::string>& b) { return a.first < b.first; });
    return objs;
}

bool qlie_abmp_parse(const uint8_t* data, size_t size, std::vector<QlieAbmpImage>& out) {
    out.clear();
    if (!data || size < 0x20 || std::memcmp(data, "abmp", 4) != 0) return false;
    size_t p = 0x10;
    int guard = 0;
    while (p + 16 <= size && guard++ < 8192) {
        char tag[17];
        std::memcpy(tag, data + p, 16);
        tag[16] = 0;
        size_t q = p + 16;
        if (starts_with(tag, "abdata")) {
            if (q + 4 > size) break;
            uint32_t sz = rd32(data + q);
            q += 4;
            if ((uint64_t)sz > size - q) break;
            q += sz;
            p = q;
        } else if (starts_with(tag, "abimage") || starts_with(tag, "absound")) {
            const bool is_img = starts_with(tag, "abimage");
            if (q >= size) break;
            int cnt = data[q++];
            for (int i = 0; i < cnt; ++i) {
                if (q + 16 > size) return !out.empty();
                char t2[17];
                std::memcpy(t2, data + q, 16);
                t2[16] = 0;
                q += 16;
                std::string name;
                int typ = 9;
                uint32_t sz = 0;
                if (std::strcmp(t2, "abimgdat15") == 0) {
                    if (q + 6 > size) return !out.empty();
                    int ver = (int)rd32(data + q);
                    uint16_t nl = rd16(data + q + 4);
                    q += 6;
                    if (q + (size_t)nl * 2 > size) return !out.empty();
                    if (nl) {
                        std::vector<uint16_t> u(nl);
                        for (size_t k = 0; k < nl; ++k) u[k] = rd16(data + q + k * 2);
                        name = utf16_to_utf8(u.data(), u.size());
                    }
                    q += (size_t)nl * 2;
                    if (q + 2 > size) return !out.empty();
                    uint16_t nl2 = rd16(data + q);
                    q += 2;
                    if (q + nl2 + 1 > size) return !out.empty();
                    q += nl2;
                    typ = data[q++];
                    q += (ver == 2 ? 0x1D : 0x11);
                    if (q + 4 > size) return !out.empty();
                    sz = rd32(data + q);
                    q += 4;
                } else if (std::strcmp(t2, "absnddat12") == 0) {
                    if (q + 6 > size) return !out.empty();
                    uint16_t nl = rd16(data + q + 4);
                    q += 6;
                    if (q + (size_t)nl * 2 > size) return !out.empty();
                    name = "(sound)";
                    q += (size_t)nl * 2;
                    q += 7;
                    if (q + 4 > size) return !out.empty();
                    sz = rd32(data + q);
                    q += 4;
                    typ = 9;
                } else {
                    if (q + 2 > size) return !out.empty();
                    uint16_t nl = rd16(data + q);
                    q += 2;
                    if (q + nl > size) return !out.empty();
                    name = decode_cp932(data + q, nl);
                    q += nl;
                    if (std::strcmp(t2, "abimgdat10") != 0 && std::strcmp(t2, "absnddat10") != 0) {
                        if (q + 2 > size) return !out.empty();
                        uint16_t skipn = rd16(data + q);
                        q += 2;
                        if (q + skipn > size) return !out.empty();
                        q += skipn;
                        if (std::strcmp(t2, "abimgdat13") == 0) q += 0x0C;
                        else if (std::strcmp(t2, "abimgdat14") == 0) q += 0x4C;
                        if (q + 1 > size) return !out.empty();
                    }
                    typ = data[q++];
                    if (q + 4 > size) return !out.empty();
                    sz = rd32(data + q);
                    q += 4;
                }
                if ((uint64_t)sz > size - std::min(q, size)) return !out.empty();
                if (is_img && sz > 0) {
                    QlieAbmpImage im;
                    im.name = name;
                    im.type = typ;
                    im.data.assign(data + q, data + q + sz);
                    out.push_back(std::move(im));
                }
                q += sz;
            }
            p = q;
        } else {
            break;
        }
    }
    return !out.empty();
}

// ================================================================ DPNG (R10)
bool qlie_is_dpng(const uint8_t* data, size_t size) {
    return data && size >= 20 && std::memcmp(data, "DPNG", 4) == 0;
}

bool qlie_dpng_decode(const uint8_t* data, size_t size, Image& out, std::string* err) {
    if (!qlie_is_dpng(data, size)) { if (err) *err = "not DPNG"; return false; }
    const uint32_t count = rd32(data + 8);
    const int W = (int)rd32(data + 12), H = (int)rd32(data + 16);
    if (W <= 0 || H <= 0 || W > 4096 || H > 4096 || count > 256) { if (err) *err = "bad DPNG canvas"; return false; }
    Image canvas;
    canvas.width = W; canvas.height = H; canvas.has_alpha = true;
    canvas.bgra.assign((size_t)W * (size_t)H * 4, 0);
    size_t p = 20;
    for (uint32_t i = 0; i < count; ++i) {
        if (p + 28 > size) { if (err) *err = "truncated DPNG tile header"; return false; }
        const int x = (int)rd32(data + p), y = (int)rd32(data + p + 4);
        const uint32_t sz = rd32(data + p + 16);
        p += 28;
        if ((uint64_t)sz > size - p) { if (err) *err = "truncated DPNG tile"; return false; }
        Image tile; std::string derr;
        if (!decode_image_auto(data + p, sz, tile, &derr) || tile.width <= 0 || tile.height <= 0) {
            if (err) *err = "DPNG tile decode: " + derr;
            return false;
        }
        for (int ty = 0; ty < tile.height; ++ty) {
            const int dy = y + ty;
            if (dy < 0 || dy >= H) continue;
            const uint8_t* srow = tile.bgra.data() + (size_t)ty * (size_t)tile.width * 4;
            uint8_t* drow = canvas.bgra.data() + (size_t)dy * (size_t)W * 4;
            for (int tx = 0; tx < tile.width; ++tx) {
                const int dx = x + tx;
                if (dx < 0 || dx >= W) continue;
                const uint8_t* s = srow + (size_t)tx * 4;
                uint8_t* d = drow + (size_t)dx * 4;
                const uint32_t sa = tile.has_alpha ? s[3] : 255;
                if (sa == 0) continue;
                if (sa == 255) { d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = 255; continue; }
                const uint32_t da = d[3];
                const uint32_t sw = da * (255 - sa) / 255;
                const uint32_t oa = sa + sw;
                if (oa == 0) continue;
                for (int c = 0; c < 3; ++c)
                    d[c] = (uint8_t)(((uint32_t)s[c] * sa + (uint32_t)d[c] * sw) / oa);
                d[3] = (uint8_t)oa;
            }
        }
        p += sz;
    }
    out = std::move(canvas);
    return true;
}

// ---------------------------------------------------------------- ImoScript VM (R10)
namespace {

struct ImoVal {
    bool is_str = false;
    int64_t i = 0;
    std::string s;
    static ImoVal num(int64_t v) { ImoVal r; r.i = v; return r; }
    static ImoVal str(std::string v) { ImoVal r; r.is_str = true; r.s = std::move(v); return r; }
    int64_t to_int() const { if (!is_str) return i; return (int64_t)std::strtoll(s.c_str(), nullptr, 0); }
    std::string to_str() const { return is_str ? s : std::to_string(i); }
    bool truthy() const { return is_str ? !s.empty() : i != 0; }
};

enum class ImoOp { Label, Text, Speaker, Voice, Cmd, Bs };
struct ImoInstr {
    ImoOp op = ImoOp::Text;
    std::string name;                 // lower-case command/label name, speaker/voice payload
    std::vector<std::string> args;
    std::string raw;
    int line = 0;
};
struct ImoFile {
    std::string name;
    std::vector<ImoInstr> code;
    std::map<std::string, int> labels;   // lower-case "@@label" -> index
};

std::vector<std::string> imo_split_args(const std::string& s) {
    std::vector<std::string> res;
    std::string cur;
    int depth = 0;
    bool inq = false;
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (inq) { cur.push_back(c); if (c == '"') inq = false; continue; }
        if (c == '"') { inq = true; cur.push_back(c); continue; }
        if (c == '(' || c == '[') ++depth;
        else if (c == ')' || c == ']') { if (depth > 0) --depth; }
        if (c == ',' && depth <= 0) { res.push_back(trim(cur)); cur.clear(); continue; }
        cur.push_back(c);
    }
    res.push_back(trim(cur));
    return res;
}

std::vector<std::string> imo_split_bs_tokens(const std::string& s) {
    static const char* toks[] = {"\\then", "\\else", "\\end", "\\ret"};
    std::vector<std::string> out;
    bool inq = false;
    size_t st = 0;
    for (size_t i = 1; i < s.size(); ++i) {
        if (s[i] == '"') { inq = !inq; continue; }
        if (inq || s[i] != '\\') continue;
        for (const char* t : toks) {
            const size_t tl = std::strlen(t);
            if (s.compare(i, tl, t) == 0) {
                const size_t ae = i + tl;
                if (ae == s.size() || s[ae] == '\t' || s[ae] == ' ' || s[ae] == '\\') {
                    out.push_back(s.substr(st, i - st));
                    st = i;
                    i = ae - 1;
                    break;
                }
            }
        }
    }
    out.push_back(s.substr(st));
    return out;
}

void imo_add_bs(ImoFile& f, const std::string& seg, int ln) {
    std::string s = trim(seg);
    if (s.empty()) return;
    if (s[0] != '\\') { imo_add_bs(f, "\\" + s, ln); return; }
    std::string rest = s.substr(1);
    ImoInstr in;
    in.op = ImoOp::Bs;
    in.raw = s;
    in.line = ln;
    size_t p = 0;
    std::string nm;
    while (p < rest.size() && rest[p] != ',' && rest[p] != ' ' && rest[p] != '\t') { nm.push_back(rest[p]); ++p; }
    in.name = lower_ascii(nm);
    while (p < rest.size() && (rest[p] == ' ' || rest[p] == '\t')) ++p;
    if (p < rest.size() && rest[p] == ',') in.args = imo_split_args(rest.substr(p + 1));
    else if (p < rest.size()) in.args = imo_split_args(rest.substr(p));
    f.code.push_back(std::move(in));
}

void imo_compile(const std::string& name, const std::string& text, ImoFile& f) {
    f.name = name;
    size_t p = 0;
    int ln = 0;
    while (p <= text.size()) {
        size_t nl = text.find('\n', p);
        std::string line = text.substr(p, nl == std::string::npos ? std::string::npos : nl - p);
        ++ln;
        if (nl == std::string::npos) p = text.size() + 1; else p = nl + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::string s = trim(line);
        if (s.empty()) continue;
        const unsigned char c0 = (unsigned char)s[0];
        if (c0 == '@') {
            if (starts_with(s, "@@@")) continue;   // engine-library include directive
            size_t e = 0;
            while (e < s.size() && s[e] != ' ' && s[e] != '\t') ++e;
            ImoInstr in;
            in.op = ImoOp::Label;
            in.name = s.substr(0, e);
            in.raw = s;
            in.line = ln;
            f.labels[lower_ascii(in.name)] = (int)f.code.size();
            f.code.push_back(std::move(in));
            continue;
        }
        if (c0 == '^' || s.compare(0, 3, "\xEF\xBC\xBE") == 0) {   // '^' or full-width '＾'
            const size_t skip = (c0 == '^') ? 1 : 3;
            std::string rest = s.substr(skip);
            size_t e = 0;
            while (e < rest.size() && rest[e] != ',' && rest[e] != ':' && rest[e] != ' ' && rest[e] != '\t') ++e;
            ImoInstr in;
            in.op = ImoOp::Cmd;
            in.name = lower_ascii(rest.substr(0, e));
            in.raw = s;
            in.line = ln;
            size_t q = e;
            while (q < rest.size() && (rest[q] == ' ' || rest[q] == '\t')) ++q;
            if (q < rest.size() && rest[q] == ',') {
                std::string a = rest.substr(q + 1);
                if (!a.empty()) in.args = imo_split_args(a);
            } else if (q < rest.size()) {
                in.args.push_back(rest.substr(q));
            }
            f.code.push_back(std::move(in));
            continue;
        }
        if (starts_with(s, "\xEF\xBC\x85") || c0 == '%') {   // full-width ％ or '%'
            ImoInstr in;
            in.op = ImoOp::Voice;
            in.name = trim(s.substr(starts_with(s, "\xEF\xBC\x85") ? 3 : 1));
            in.raw = s;
            in.line = ln;
            f.code.push_back(std::move(in));
            continue;
        }
        if (starts_with(s, "\xE3\x80\x90")) {   // 【speaker】
            const size_t e = s.find("\xE3\x80\x91");
            if (e != std::string::npos) {
                ImoInstr sp;
                sp.op = ImoOp::Speaker;
                sp.name = s.substr(3, e - 3);
                sp.raw = s;
                sp.line = ln;
                f.code.push_back(std::move(sp));
                std::string rest = trim(s.substr(e + 3));
                if (!rest.empty()) {
                    ImoInstr tx;
                    tx.op = ImoOp::Text;
                    tx.name = rest;
                    tx.raw = rest;
                    tx.line = ln;
                    f.code.push_back(std::move(tx));
                }
                continue;
            }
        }
        if (c0 == '\\') {
            std::string cur;
            std::vector<std::string> pieces;
            for (char ch : s) {
                if (ch == '\t') { pieces.push_back(cur); cur.clear(); } else cur.push_back(ch);
            }
            pieces.push_back(cur);
            for (const std::string& pc : pieces) {
                std::string t = trim(pc);
                if (t.empty()) continue;
                for (const std::string& tk : imo_split_bs_tokens(t)) imo_add_bs(f, tk, ln);
            }
            continue;
        }
        ImoInstr in;
        in.op = ImoOp::Text;
        in.name = s;
        in.raw = s;
        in.line = ln;
        f.code.push_back(std::move(in));
    }
}

struct ImoFrame { std::string file; int ip = 0; int kind = 0; };   // kind: 0 main/jmp, 1 call, 2 include
struct ImoBlock { int kind = 0; int ip = 0; int extra = 0; };      // kind: 0 if, 1 for, 2 case

struct ImoRunEvent {
    enum Type { None, Text, Choice, End, Error } type = None;
    QlieDialogue dlg;
    std::vector<std::string> choices;
    std::string error;
};

std::string imo_hex_enc(const std::string& s) {
    static const char* d = "0123456789abcdef";
    std::string o;
    o.reserve(s.size() * 2);
    for (unsigned char c : s) { o.push_back(d[c >> 4]); o.push_back(d[c & 15]); }
    return o;
}
std::string imo_hex_dec(const std::string& h) {
    std::string o;
    for (size_t i = 0; i + 1 < h.size(); i += 2) {
        auto hv = [](char c) -> int { if (c >= '0' && c <= '9') return c - '0'; if (c >= 'a' && c <= 'f') return c - 'a' + 10; if (c >= 'A' && c <= 'F') return c - 'A' + 10; return 0; };
        o.push_back((char)((hv(h[i]) << 4) | hv(h[i + 1])));
    }
    return o;
}

class ImoMachine {
public:
    using Loader = std::function<bool(const std::string& norm_name, std::string& utf8)>;
    using CmdHook = std::function<void(const std::string&, const std::vector<std::string>&)>;
    Loader loader;
    CmdHook on_cmd;

    std::map<std::string, std::shared_ptr<ImoFile>> files;
    std::vector<ImoFrame> frames;
    std::vector<ImoBlock> blocks;
    std::map<std::string, ImoVal> scalars;
    std::map<std::string, std::vector<ImoVal>> arrays;
    std::map<std::string, std::vector<int>> frags;
    std::string pending_speaker, pending_voice;
    std::string scene, date;
    std::vector<std::string> cur_choices;
    bool test_mode = false;
    std::vector<std::string> trace;

    int64_t steps = 0;
    int stub_calls = 0, jmps = 0, includes = 0, texts = 0, choices = 0, errors = 0, jmp_miss = 0;

    void reset_vars() {
        scalars.clear(); arrays.clear(); frags.clear(); pending_speaker.clear(); pending_voice.clear();
        cur_choices.clear(); blocks.clear(); scene.clear(); date.clear();
        arrays["resultint"] = {ImoVal::num(0)};
        arrays["resultstr"] = {ImoVal::str("")};
        arrays["resultbtnint"] = {ImoVal::num(0)};
        arrays["resultbtnstr"] = {ImoVal::str("")};
        arrays["resultobj"] = {ImoVal::num(0)};
        arrays["paramstr"] = std::vector<ImoVal>(12, ImoVal::str(""));
        arrays["paramint"] = std::vector<ImoVal>(12, ImoVal::num(0));
        scalars["_routefile"] = ImoVal::str("");
        scalars["_selectfile"] = ImoVal::str("");
        scalars["_homefile"] = ImoVal::str("");
        scalars["_homelabel"] = ImoVal::str("");
        scalars["_selectlabel"] = ImoVal::str("");
        scalars["avg_selectcurlabel"] = ImoVal::str("");
        scalars["_branchlabel"] = ImoVal::str("");
        scalars["avg_routernumber"] = ImoVal::num(0);
    }
    void reset_all() { frames.clear(); reset_vars(); steps = stub_calls = jmps = includes = texts = choices = errors = jmp_miss = 0; trace.clear(); }
    void clear_file_cache() { files.clear(); }

    static std::string normvar(const std::string& n) { return lower_ascii(n); }

    ImoVal get(const std::string& raw_name) {
        std::string n = normvar(raw_name);
        if (n == "inull" || n == "null") return ImoVal::num(0);
        if (n == "selffilename") return ImoVal::str(self_base());
        if (n == "selfloadfilename") return ImoVal::str(self_base() + ".s");
        auto it = scalars.find(n);
        if (it != scalars.end()) return it->second;
        auto ai = arrays.find(n);
        if (ai != arrays.end() && !ai->second.empty()) return ai->second[0];
        return ImoVal::num(0);
    }
    ImoVal get_idx(const std::string& raw_name, int64_t idx) {
        std::string n = normvar(raw_name);
        auto ai = arrays.find(n);
        if (ai != arrays.end()) {
            if (idx >= 0 && (size_t)idx < ai->second.size()) return ai->second[(size_t)idx];
            return ai->second.empty() ? ImoVal::num(0) : (ai->second[0].is_str ? ImoVal::str("") : ImoVal::num(0));
        }
        if (idx == 0) { auto it = scalars.find(n); if (it != scalars.end()) return it->second; }
        return ImoVal::num(0);
    }
    void set(const std::string& raw_name, const ImoVal& v) {
        std::string n = normvar(raw_name);
        scalars[n] = v;
        auto ai = arrays.find(n);
        if (ai != arrays.end()) { if (ai->second.empty()) ai->second.push_back(v); else ai->second[0] = v; }
    }
    void set_idx(const std::string& raw_name, int64_t idx, const ImoVal& v) {
        std::string n = normvar(raw_name);
        if (idx < 0) return;
        auto& a = arrays[n];
        if ((size_t)idx >= a.size()) a.resize((size_t)idx + 1, a.empty() ? ImoVal::num(0) : a[0]);
        a[(size_t)idx] = v;
        if (idx == 0) scalars[n] = v;
    }
    bool exists(const std::string& raw_name) {
        std::string n = normvar(raw_name);
        return scalars.count(n) || arrays.count(n) || frags.count(n);
    }
    void erase(const std::string& raw_name) {
        std::string n = normvar(raw_name);
        scalars.erase(n); arrays.erase(n); frags.erase(n);
    }

    std::string self_base() {
        for (int i = (int)frames.size() - 1; i >= 0; --i) {
            if (frames[(size_t)i].kind == 2) continue;
            std::string f = frames[(size_t)i].file;
            size_t sl = f.find_last_of('/');
            std::string b = sl == std::string::npos ? f : f.substr(sl + 1);
            if (ends_with(b, ".s")) b = b.substr(0, b.size() - 2);
            return b;
        }
        return "";
    }

    std::shared_ptr<ImoFile> get_file(const std::string& name) {
        std::string norm = QlieVfs::normalize(name);
        auto it = files.find(norm);
        if (it != files.end()) return it->second;
        std::shared_ptr<ImoFile> f;
        std::string text;
        if (loader && loader(norm, text)) {
            f = std::make_shared<ImoFile>();
            imo_compile(norm, text, *f);
        }
        files[norm] = f;
        return f;
    }

    int resolve_label(const ImoFile& f, const std::string& raw) const {
        std::string l = lower_ascii(trim(raw));
        auto it = f.labels.find(l);
        if (it != f.labels.end()) return it->second;
        if (l == "@@top" || l == "top" || l == "@@main") {
            it = f.labels.find("@@main");
            if (it != f.labels.end()) return it->second;
            it = f.labels.find("@@top");
            if (it != f.labels.end()) return it->second;
            return 0;
        }
        return -1;
    }

    bool load_main(const std::string& file, const std::string& label, std::string* err) {
        std::string norm = QlieVfs::normalize(file);
        auto f = get_file(norm);
        if (!f) { if (err) *err = "scenario not found: " + norm; return false; }
        int idx = resolve_label(*f, label.empty() ? "@@TOP" : label);
        if (idx < 0) { if (err) *err = "label not found: " + label + " in " + norm; return false; }
        frames.clear();
        frames.push_back({norm, idx, 0});
        return true;
    }

    // ---------------------------------------------------------------- expression evaluator
    const std::string* es = nullptr;
    size_t ep = 0;
    void e_skip() { while (es && ep < es->size() && ((*es)[ep] == ' ' || (*es)[ep] == '\t')) ++ep; }
    ImoVal eval(const std::string& expr) {
        es = &expr; ep = 0;
        ImoVal v = e_or();
        es = nullptr;
        return v;
    }
    ImoVal e_or() {
        ImoVal a = e_and();
        while (true) {
            e_skip();
            if (ep + 1 < es->size() && (*es)[ep] == '|' && (*es)[ep + 1] == '|') { ep += 2; ImoVal b = e_and(); a = ImoVal::num((a.truthy() || b.truthy()) ? 1 : 0); }
            else break;
        }
        return a;
    }
    ImoVal e_and() {
        ImoVal a = e_cmp();
        while (true) {
            e_skip();
            if (ep + 1 < es->size() && (*es)[ep] == '&' && (*es)[ep + 1] == '&') { ep += 2; ImoVal b = e_cmp(); a = ImoVal::num((a.truthy() && b.truthy()) ? 1 : 0); }
            else break;
        }
        return a;
    }
    static int imo_cmp(const ImoVal& a, const ImoVal& b) {
        if (!a.is_str && !b.is_str) return a.i < b.i ? -1 : a.i > b.i ? 1 : 0;
        const std::string x = a.to_str(), y = b.to_str();
        return x < y ? -1 : x > y ? 1 : 0;
    }
    ImoVal e_cmp() {
        ImoVal a = e_add();
        while (true) {
            e_skip();
            if (ep >= es->size()) break;
            const std::string& s = *es;
            if (s.compare(ep, 2, "==") == 0) { ep += 2; ImoVal b = e_add(); a = ImoVal::num(imo_cmp(a, b) == 0 ? 1 : 0); }
            else if (s.compare(ep, 2, "!=") == 0) { ep += 2; ImoVal b = e_add(); a = ImoVal::num(imo_cmp(a, b) != 0 ? 1 : 0); }
            else if (s.compare(ep, 2, "<=") == 0) { ep += 2; ImoVal b = e_add(); a = ImoVal::num(imo_cmp(a, b) <= 0 ? 1 : 0); }
            else if (s.compare(ep, 2, ">=") == 0) { ep += 2; ImoVal b = e_add(); a = ImoVal::num(imo_cmp(a, b) >= 0 ? 1 : 0); }
            else if (s[ep] == '<') { ep += 1; ImoVal b = e_add(); a = ImoVal::num(imo_cmp(a, b) < 0 ? 1 : 0); }
            else if (s[ep] == '>') { ep += 1; ImoVal b = e_add(); a = ImoVal::num(imo_cmp(a, b) > 0 ? 1 : 0); }
            else break;
        }
        return a;
    }
    ImoVal e_add() {
        ImoVal a = e_mul();
        while (true) {
            e_skip();
            if (ep >= es->size()) break;
            const char c = (*es)[ep];
            if (c == '+') { ep += 1; ImoVal b = e_mul(); if (a.is_str || b.is_str) a = ImoVal::str(a.to_str() + b.to_str()); else a = ImoVal::num(a.i + b.i); }
            else if (c == '-') { ep += 1; ImoVal b = e_mul(); a = ImoVal::num(a.to_int() - b.to_int()); }
            else break;
        }
        return a;
    }
    ImoVal e_mul() {
        ImoVal a = e_unary();
        while (true) {
            e_skip();
            if (ep >= es->size()) break;
            const char c = (*es)[ep];
            if (c == '*') { ep += 1; ImoVal b = e_unary(); a = ImoVal::num(a.to_int() * b.to_int()); }
            else if (c == '/') { ep += 1; ImoVal b = e_unary(); int64_t d = b.to_int(); a = ImoVal::num(d == 0 ? 0 : a.to_int() / d); }
            else if (c == '%') { ep += 1; ImoVal b = e_unary(); int64_t d = b.to_int(); a = ImoVal::num(d == 0 ? 0 : a.to_int() % d); }
            else break;
        }
        return a;
    }
    ImoVal e_unary() {
        e_skip();
        if (ep < es->size() && (*es)[ep] == '-') { ep += 1; return ImoVal::num(-e_unary().to_int()); }
        if (ep < es->size() && (*es)[ep] == '!') { ep += 1; return ImoVal::num(e_unary().truthy() ? 0 : 1); }
        if (ep < es->size() && (*es)[ep] == '+') { ep += 1; return e_unary(); }
        return e_primary();
    }
    ImoVal e_primary() {
        e_skip();
        if (ep >= es->size()) return ImoVal::num(0);
        const std::string& s = *es;
        const char c = s[ep];
        if (c == '(') { ep += 1; ImoVal v = e_or(); e_skip(); if (ep < s.size() && s[ep] == ')') ++ep; return v; }
        if (c == '"') {
            ep += 1; std::string out;
            while (ep < s.size() && s[ep] != '"') {
                if (s[ep] == '\\' && ep + 1 < s.size() && (s[ep + 1] == '"' || s[ep + 1] == '\\')) { out.push_back(s[ep + 1]); ep += 2; }
                else if (s[ep] == '\\' && ep + 1 < s.size() && s[ep + 1] == 'n') { out.push_back('\n'); ep += 2; }
                else out.push_back(s[ep++]);
            }
            if (ep < s.size()) ++ep;
            return ImoVal::str(out);
        }
        if (c == '$') {
            ep += 1; size_t st = ep;
            while (ep < s.size() && std::isxdigit((unsigned char)s[ep])) ++ep;
            std::string hx = s.substr(st, ep - st);
            return ImoVal::num(hx.empty() ? 0 : (int64_t)std::strtoll(hx.c_str(), nullptr, 16));
        }
        if (std::isdigit((unsigned char)c)) {
            size_t st = ep;
            while (ep < s.size() && (std::isdigit((unsigned char)s[ep]) || s[ep] == '.')) ++ep;
            std::string num = s.substr(st, ep - st);
            if (num.find('.') != std::string::npos) return ImoVal::num((int64_t)std::strtod(num.c_str(), nullptr));
            return ImoVal::num((int64_t)std::strtoll(num.c_str(), nullptr, 10));
        }
        if (c == '@') {   // literal label token, e.g. \jmp,@@TOP,"file.s"
            size_t st = ep;
            while (ep < s.size() && s[ep] != ',' && s[ep] != ' ' && s[ep] != '\t' && s[ep] != ')' && s[ep] != ']') ++ep;
            return ImoVal::str(s.substr(st, ep - st));
        }
        if (std::isalpha((unsigned char)c) || c == '_' || c == '#') {
            size_t st = ep;
            ++ep;
            while (ep < s.size() && (std::isalnum((unsigned char)s[ep]) || s[ep] == '_' || s[ep] == '#' || s[ep] == '@')) ++ep;
            std::string name = s.substr(st, ep - st);
            e_skip();
            if (ep < s.size() && s[ep] == '[') {
                ep += 1;
                ImoVal idx = e_or();
                e_skip();
                if (ep < s.size() && s[ep] == ']') ++ep;
                return get_idx(name, idx.to_int());
            }
            return get(name);
        }
        ep += 1;
        return ImoVal::num(0);
    }

    // ---------------------------------------------------------------- assignment
    void set_lhs(const std::string& raw_lhs, const ImoVal& v) {
        std::string lhs = trim(raw_lhs);
        if (lhs.empty()) return;
        size_t lb = lhs.find('[');
        if (lb != std::string::npos && lhs.back() == ']') {
            std::string name = trim(lhs.substr(0, lb));
            ImoVal idx = eval(lhs.substr(lb + 1, lhs.size() - lb - 2));
            set_idx(name, idx.to_int(), v);
        } else {
            set(lhs, v);
        }
    }
    ImoVal get_lhs(const std::string& raw_lhs) {
        std::string lhs = trim(raw_lhs);
        size_t lb = lhs.find('[');
        if (lb != std::string::npos && lhs.back() == ']') {
            std::string name = trim(lhs.substr(0, lb));
            ImoVal idx = eval(lhs.substr(lb + 1, lhs.size() - lb - 2));
            return get_idx(name, idx.to_int());
        }
        return get(lhs);
    }
    size_t find_assign_eq(const std::string& s) const {
        int depth = 0; bool inq = false;
        for (size_t i = 0; i < s.size(); ++i) {
            char c = s[i];
            if (inq) { if (c == '"') inq = false; continue; }
            if (c == '"') { inq = true; continue; }
            if (c == '(' || c == '[') { ++depth; continue; }
            if (c == ')' || c == ']') { if (depth > 0) --depth; continue; }
            if (c == '=' && depth == 0) {
                bool prevop = i > 0 && (s[i - 1] == '!' || s[i - 1] == '<' || s[i - 1] == '>' || s[i - 1] == '=');
                bool nextop = i + 1 < s.size() && s[i + 1] == '=';
                bool compound = i > 0 && (s[i - 1] == '+' || s[i - 1] == '-' || s[i - 1] == '*' || s[i - 1] == '/');
                if (!prevop && !nextop) { (void)compound; return i; }
            }
        }
        return std::string::npos;
    }
    void exec_assign(const std::string& raw) {
        std::string s = trim(raw);
        if (s.empty()) return;
        if (ends_with(s, "++")) { std::string l = trim(s.substr(0, s.size() - 2)); ImoVal v = get_lhs(l); set_lhs(l, ImoVal::num(v.to_int() + 1)); return; }
        if (ends_with(s, "--")) { std::string l = trim(s.substr(0, s.size() - 2)); ImoVal v = get_lhs(l); set_lhs(l, ImoVal::num(v.to_int() - 1)); return; }
        size_t eq = find_assign_eq(s);
        if (eq == std::string::npos) return;
        std::string lhs = trim(s.substr(0, eq));
        std::string rhs = s.substr(eq + 1);
        char op = 0;
        if (!lhs.empty() && (lhs.back() == '+' || lhs.back() == '-' || lhs.back() == '*' || lhs.back() == '/')) { op = lhs.back(); lhs.pop_back(); lhs = trim(lhs); }
        ImoVal v = eval(rhs);
        if (op) {
            ImoVal cur = get_lhs(lhs);
            if (op == '+') { if (cur.is_str || v.is_str) v = ImoVal::str(cur.to_str() + v.to_str()); else v = ImoVal::num(cur.i + v.i); }
            else if (op == '-') v = ImoVal::num(cur.to_int() - v.to_int());
            else if (op == '*') v = ImoVal::num(cur.to_int() * v.to_int());
            else if (op == '/') { int64_t d = v.to_int(); v = ImoVal::num(d == 0 ? 0 : cur.to_int() / d); }
        }
        set_lhs(lhs, v);
    }

    // ---------------------------------------------------------------- block helpers
    // Scan forward from `from` for the matching \end at depth 0 (inclusive). Returns index of \end or -1.
    int find_matching_end(const ImoFile& f, int from) const {
        int depth = 0;
        for (int i = from; i < (int)f.code.size(); ++i) {
            const ImoInstr& in = f.code[(size_t)i];
            if (in.op != ImoOp::Bs) continue;
            if (in.name == "if" || in.name == "for" || in.name == "case") ++depth;
            else if (in.name == "end") { if (depth == 0) return i; --depth; }
        }
        return -1;
    }
    // For a false \if: scan from `from` to the matching \else (depth 0) or \end. Returns target ip; -1 if EOF.
    int skip_if_false(const ImoFile& f, int from) const {
        int depth = 0;
        for (int i = from; i < (int)f.code.size(); ++i) {
            const ImoInstr& in = f.code[(size_t)i];
            if (in.op != ImoOp::Bs) continue;
            if (in.name == "if" || in.name == "for" || in.name == "case") ++depth;
            else if (in.name == "end") { if (depth == 0) return i + 1; --depth; }
            else if (in.name == "else" && depth == 0) return i + 1;
        }
        return -1;
    }

    // ---------------------------------------------------------------- builtins
    bool is_sys_label(const std::string& l) const {
        return l.size() > 4 && l[0] == '@' && l[1] == '@' && (l[2] == '!' || l[3] == '!');
    }
    bool native_builtin(const std::string& raw_label) {
        std::string core = lower_ascii(trim(raw_label));
        if (core.rfind("@@", 0) == 0) core = core.substr(2);
        if (core.rfind("!", 0) == 0) core = core.substr(1);
        if (core == "filejumpname") {
            std::string sf = get("SelfFileName").to_str();
            set_idx("resultstr", 0, ImoVal::str("@@" + sf + "_end"));
            return true;
        }
        if (core == "sceneskipjudge") { set_idx("resultint", 0, ImoVal::num(0)); return true; }
        if (core == "sceneskipmenu") { set_idx("resultbtnint", 0, ImoVal::num(0)); set_idx("resultint", 0, ImoVal::num(0)); return true; }
        if (core == "selectgetselectid") {
            std::string s = "SelectButton_" + get_idx("resultstr", 0).to_str() + "_" + get_idx("resultstr", 1).to_str() + "_" + std::to_string(get_idx("resultint", 0).to_int()) + "_";
            set_idx("resultstr", 0, ImoVal::str(s));
            return true;
        }
        return false;
    }

    // ---------------------------------------------------------------- command dispatch
    void handle_cmd(const ImoFile& /*f*/, const std::string& name, const std::vector<std::string>& args, ImoRunEvent& ev) {
        if (name == "select") {
            cur_choices.clear();
            for (const std::string& a : args) { std::string t = strip_quotes(a); if (!t.empty()) cur_choices.push_back(t); }
            if (cur_choices.empty()) return;
            ++choices;
            ev.type = ImoRunEvent::Choice;
            ev.choices = cur_choices;
            return;
        }
        if (name == "include") {
            if (args.empty()) return;
            std::string nm = lower_ascii(strip_quotes(args[0]));
            for (char& c : nm) if (c == '\\') c = '/';
            const std::string cands[2] = {"include2/" + nm + ".txt", "include/" + nm + ".txt"};
            for (const std::string& c : cands) {
                auto inc = get_file(c);
                if (inc) {
                    ++includes;
                    frames.push_back({QlieVfs::normalize(c), 0, 2});
                    return;
                }
            }
            return;
        }
        if (name == "selectset1") {
            std::string base = self_base();
            std::string sl = "@@" + base + "_sel1";
            set("_selectlabel", ImoVal::str(sl));
            std::string sf = get("_selectfile").to_str();
            if (sf.empty()) { sf = get("_routefile").to_str(); set("_selectfile", ImoVal::str(sf)); }
            int64_t idx = get_idx("resultbtnint", 0).to_int();
            set("avg_selectcurlabel", ImoVal::str(sl + "_" + std::to_string(idx)));
            return;
        }
        if (name == "selectlabel") {
            int64_t idx = get_idx("resultbtnint", 0).to_int();
            std::string lbl;
            if (idx >= 0 && (size_t)idx < args.size()) lbl = strip_quotes(args[(size_t)idx]);
            set("avg_selectcurlabel", ImoVal::str(lbl));
            return;
        }
        if (name == "selectjmp") {
            std::string lbl = get("avg_selectcurlabel").to_str();
            std::string sf = get("_selectfile").to_str();
            std::string rf = get("_routefile").to_str();
            std::string cur = frames.empty() ? std::string() : frames.back().file;
            std::vector<std::string> cands;
            if (!sf.empty()) cands.push_back(QlieVfs::normalize(sf));
            if (!rf.empty()) cands.push_back(QlieVfs::normalize(rf));
            cands.push_back(cur);
            for (const std::string& tf : cands) {
                auto f = get_file(tf);
                int idx = f ? resolve_label(*f, lbl) : -1;
                if (idx >= 0) { frames.back().file = tf; frames.back().ip = idx; ++jmps; break; }
            }
            return;   // misses fall through inline
        }
        if (name == "frag") {
            if (args.size() < 2) return;
            std::string op = trim(args[0]);
            std::string nm = strip_quotes(args[1]);
            int64_t v = args.size() > 2 ? eval(strip_quotes(args[2])).to_int() : 0;
            auto& arr = frags[nm];
            if (arr.empty()) arr.push_back(0);
            if (op == "=") arr[0] = (int)v;
            else if (op == "+") arr[0] += (int)v;
            else if (op == "-") arr[0] -= (int)v;
            else if (op == "++") arr[0] += 1;
            else if (op == "--") arr[0] -= 1;
            return;
        }
        if (name == "savescene") {
            if (args.size() > 0) scene = strip_quotes(args[0]);
            if (args.size() > 1) date = strip_quotes(args[1]);
            return;
        }
        if (name == "checkpoint" || name == "savefilter") return;
        if (name == "branch1" || name == "branchjmp" || name == "branchlabel" || name.rfind("branch", 0) == 0) return;
        if (on_cmd) on_cmd(name, args);
    }

    bool jump_to(const std::string& label, const std::string& file_hint, bool go) {
        if (frames.empty()) return false;
        std::string cur = frames.back().file;
        std::string hint = trim(file_hint);
        std::string tf = (hint.empty() || lower_ascii(hint) == "self") ? cur : QlieVfs::normalize(hint);
        for (char& c : tf) if (c == '\\') c = '/';
        auto f = get_file(tf);
        int idx = f ? resolve_label(*f, label) : -1;
        std::string used = tf;
        if (idx < 0 && tf != cur) { auto fc = get_file(cur); if (fc) { idx = resolve_label(*fc, label); if (idx >= 0) used = cur; } }
        if (idx < 0) return false;
        const std::string ll = lower_ascii(trim(label));
        const bool is_top = (ll == "@@top" || ll == "@@main" || ll == "top");
        if (is_top && used != cur) set("_routefile", ImoVal::str(cur));
        if (go) { frames.resize(1); frames.back().kind = 0; }
        frames.back().file = used;
        frames.back().ip = idx;
        ++jmps;
        return true;
    }

    void handle_bs(const ImoFile& f, const ImoInstr& in, int self_idx, ImoRunEvent& ev) {
        const std::string& nm = in.name;
        auto arg = [&](size_t i) -> std::string { return i < in.args.size() ? in.args[i] : std::string(); };
        if (nm == "if") {
            bool cond = eval(arg(0)).truthy();
            if (!cond) {
                int t = skip_if_false(f, self_idx + 1);
                if (t < 0) { frames.back().ip = (int)f.code.size(); }
                else {
                    bool on_else = t > 0 && t - 1 < (int)f.code.size() && f.code[(size_t)(t - 1)].op == ImoOp::Bs &&
                                   f.code[(size_t)(t - 1)].name == "else";
                    if (on_else) blocks.push_back({0, self_idx, 0});
                    frames.back().ip = t;
                }
            } else {
                blocks.push_back({0, self_idx, 0});
            }
            return;
        }
        if (nm == "else") {
            int e = find_matching_end(f, frames.back().ip);
            if (!blocks.empty()) blocks.pop_back();
            frames.back().ip = e < 0 ? (int)f.code.size() : e + 1;
            return;
        }
        if (nm == "end") {
            if (blocks.empty()) {
                if (frames.size() > 1) frames.pop_back(); else ev.type = ImoRunEvent::End;
                return;
            }
            ImoBlock b = blocks.back();
            if (b.kind == 1) {   // for-loop
                const ImoInstr& fi = f.code[(size_t)b.ip];
                exec_assign(fi.args.size() > 2 ? fi.args[2] : std::string());
                bool cond = eval(fi.args.size() > 1 ? fi.args[1] : std::string("0")).truthy();
                if (cond) frames.back().ip = b.ip + 1;
                else blocks.pop_back();
            } else {
                blocks.pop_back();
            }
            return;
        }
        if (nm == "for") {
            exec_assign(arg(0));
            bool cond = eval(arg(1)).truthy();
            if (cond) { blocks.push_back({1, self_idx, 0}); }
            else {
                int e = find_matching_end(f, self_idx + 1);
                frames.back().ip = e < 0 ? (int)f.code.size() : e + 1;
            }
            return;
        }
        if (nm == "case") {
            ImoVal v = eval(arg(0));
            blocks.push_back({2, self_idx, 0});
            int depth = 0;
            const std::string want = v.to_str();
            for (int i = self_idx + 1; i < (int)f.code.size(); ++i) {
                const ImoInstr& c = f.code[(size_t)i];
                if (c.op != ImoOp::Bs) continue;
                if (c.name == "if" || c.name == "for" || c.name == "case") { ++depth; continue; }
                if (c.name == "end") {
                    if (depth == 0) { blocks.pop_back(); frames.back().ip = i + 1; return; }
                    --depth; continue;
                }
                if (depth != 0) continue;
                if (c.name == "ans") {
                    for (const std::string& a : c.args) {
                        std::string sa = strip_quotes(a);
                        if (sa == want) { frames.back().ip = i + 1; return; }
                    }
                } else if (c.name == "else") {
                    frames.back().ip = i + 1;
                    return;
                }
            }
            blocks.pop_back();
            frames.back().ip = (int)f.code.size();
            return;
        }
        if (nm == "ans") {
            int e = find_matching_end(f, frames.back().ip);
            if (!blocks.empty()) blocks.pop_back();
            frames.back().ip = e < 0 ? (int)f.code.size() : e + 1;
            return;
        }
        if (nm == "brk") {
            int e = find_matching_end(f, frames.back().ip);
            if (!blocks.empty()) blocks.pop_back();
            frames.back().ip = e < 0 ? (int)f.code.size() : e + 1;
            return;
        }
        if (nm == "ret") {
            if (frames.size() > 1) frames.pop_back(); else ev.type = ImoRunEvent::End;
            return;
        }
        if (nm == "cal") {
            for (const std::string& a : in.args) exec_assign(a);
            return;
        }
        if (nm == "gvar" || nm == "svar" || nm == "var" || nm == "table" || nm == "img" || nm == "btn" || nm == "list") {
            std::string type = lower_ascii(trim(arg(0)));
            for (size_t i = 1; i < in.args.size(); ++i) {
                std::string n = trim(in.args[i]);
                if (n.empty()) continue;
                size_t lb = n.find('[');
                if (lb != std::string::npos) {
                    std::string base = trim(n.substr(0, lb));
                    if (!arrays.count(normvar(base))) arrays[normvar(base)] = std::vector<ImoVal>();
                } else {
                    if (!scalars.count(normvar(n))) scalars[normvar(n)] = (type == "str") ? ImoVal::str("") : ImoVal::num(0);
                }
            }
            return;
        }
        if (nm == "del") {
            for (const std::string& a : in.args) {
                std::string n = trim(a);
                size_t lb = n.find('[');
                if (lb != std::string::npos) n = trim(n.substr(0, lb));
                if (!n.empty()) erase(n);
            }
            return;
        }
        if (nm == "vexs") {
            set_idx("resultint", 0, ImoVal::num(exists(trim(arg(0))) ? 1 : 0));
            return;
        }
        if (nm == "rnd") {
            int64_t a = eval(arg(0)).to_int(), b = eval(arg(1)).to_int();
            if (b < a) std::swap(a, b);
            int64_t r = (int64_t)((uint64_t)(steps * 2654435761u + 12345u) % (uint64_t)(b - a + 1));
            set_idx("resultint", 0, ImoVal::num(a + r));
            return;
        }
        if (nm == "pow") {
            double a = (double)eval(arg(0)).to_int(), b = (double)eval(arg(1)).to_int();
            double r = 1; int n = (int)b; for (int i = 0; i < std::abs(n); ++i) r *= a; if (n < 0 && r != 0) r = 1 / r;
            set_idx("resultint", 0, ImoVal::num((int64_t)r));
            return;
        }
        if (nm == "sub") {
            std::string label = eval(arg(0)).to_str();
            std::string farg = in.args.size() > 1 ? eval(arg(1)).to_str() : std::string();
            for (int i = 2; i < (int)in.args.size(); ++i) {
                ImoVal pv = eval(in.args[(size_t)i]);
                if (i - 2 < 12) { set_idx("paramstr", i - 2, ImoVal::str(pv.to_str())); set_idx("paramint", i - 2, ImoVal::num(pv.to_int())); }
            }
            std::string ll = lower_ascii(trim(label));
            if (is_sys_label(ll) || starts_with(label, "@@!")) {
                if (!native_builtin(label)) { ++stub_calls; if (test_mode && trace.size() < 4000) trace.push_back("stub " + label); }
                return;
            }
            std::string cur = frames.back().file;
            std::string tf = (farg.empty() || lower_ascii(farg) == "self") ? cur : QlieVfs::normalize(farg);
            for (char& c : tf) if (c == '\\') c = '/';
            auto ft = get_file(tf);
            int idx = ft ? resolve_label(*ft, label) : -1;
            if (idx < 0 && tf != cur) { idx = resolve_label(f, label); if (idx >= 0) tf = cur; }
            if (idx < 0) { ++stub_calls; if (test_mode && trace.size() < 4000) trace.push_back("stub " + label); return; }
            frames.push_back({tf, idx, 1});
            return;
        }
        if (nm == "jmp" || nm == "go") {
            std::string label = eval(arg(0)).to_str();
            std::string farg = in.args.size() > 1 ? eval(arg(1)).to_str() : std::string();
            std::string ll = lower_ascii(trim(label));
            if (is_sys_label(ll) || starts_with(label, "@@!")) {
                if (!native_builtin(label)) ++stub_calls;
                return;
            }
            if (!jump_to(label, farg, nm == "go")) {
                ++jmp_miss;
                if (frames.size() > 1) frames.pop_back(); else ev.type = ImoRunEvent::End;
            }
            return;
        }
        // \wait, \scp, \a, \i, ... : no-ops for the scenario-level VM
    }

    ImoRunEvent run(int max_steps = 200000) {
        ImoRunEvent ev;
        for (int n = 0; n < max_steps; ++n) {
            if (frames.empty()) { ev.type = ImoRunEvent::End; return ev; }
            const std::string curfile = frames.back().file;
            const int ip = frames.back().ip;
            auto f = get_file(curfile);
            if (!f) { ++errors; ev.type = ImoRunEvent::Error; ev.error = "cannot load " + curfile; return ev; }
            if (ip < 0) { frames.back().ip = 0; continue; }
            if (ip >= (int)f->code.size()) {
                if (frames.size() > 1) { frames.pop_back(); continue; }
                ev.type = ImoRunEvent::End;
                return ev;
            }
            const ImoInstr ins = f->code[(size_t)ip];
            frames.back().ip = ip + 1;
            ++steps;
            if (steps > 50000000) { ++errors; ev.type = ImoRunEvent::Error; ev.error = "global step limit"; return ev; }
            if (test_mode && trace.size() < 4000 && ins.op != ImoOp::Label) {
                std::string t = ins.raw.size() > 160 ? ins.raw.substr(0, 160) : ins.raw;
                trace.push_back(t);
            }
            switch (ins.op) {
                case ImoOp::Label: break;
                case ImoOp::Voice: pending_voice = ins.name; break;
                case ImoOp::Speaker: pending_speaker = ins.name; break;
                case ImoOp::Text: {
                    QlieDialogue d;
                    d.file = curfile;
                    d.speaker = pending_speaker;
                    d.text = clean_dialogue_text(ins.name);
                    d.voice = pending_voice;
                    d.line_no = ins.line;
                    pending_speaker.clear();
                    pending_voice.clear();
                    if (d.text.empty()) break;
                    ++texts;
                    ev.type = ImoRunEvent::Text;
                    ev.dlg = std::move(d);
                    return ev;
                }
                case ImoOp::Cmd:
                    handle_cmd(*f, ins.name, ins.args, ev);
                    if (ev.type != ImoRunEvent::None) return ev;
                    break;
                case ImoOp::Bs:
                    handle_bs(*f, ins, ip, ev);
                    if (ev.type != ImoRunEvent::None) return ev;
                    break;
            }
        }
        ++errors;
        ev.type = ImoRunEvent::Error;
        ev.error = "step limit in " + (frames.empty() ? std::string("-") : frames.back().file);
        return ev;
    }

    void answer_choice(int idx) {
        if (idx < 0) idx = 0;
        set_idx("resultbtnint", 0, ImoVal::num(idx));
        set_idx("resultint", 0, ImoVal::num(idx));
        cur_choices.clear();
    }

    // ---------------------------------------------------------------- serialization (VGQL2)
    static std::string val_enc(const ImoVal& v) { return v.is_str ? ("s:" + imo_hex_enc(v.s)) : ("i:" + std::to_string(v.i)); }
    static bool val_dec(const std::string& t, ImoVal& v) {
        if (t.size() > 2 && t[1] == ':') {
            if (t[0] == 'i') { v = ImoVal::num((int64_t)std::strtoll(t.c_str() + 2, nullptr, 10)); return true; }
            if (t[0] == 's') { v = ImoVal::str(imo_hex_dec(t.substr(2))); return true; }
        }
        return false;
    }
    std::string serialize() const {
        std::string o;
        for (const auto& fr : frames) o += "F\t" + imo_hex_enc(fr.file) + "\t" + std::to_string(fr.ip) + "\t" + std::to_string(fr.kind) + "\n";
        for (const auto& b : blocks) o += "B\t" + std::to_string(b.kind) + "\t" + std::to_string(b.ip) + "\t" + std::to_string(b.extra) + "\n";
        for (const auto& kv : scalars) o += "V\t" + imo_hex_enc(kv.first) + "\t" + val_enc(kv.second) + "\n";
        for (const auto& kv : arrays)
            for (size_t i = 0; i < kv.second.size(); ++i) o += "A\t" + imo_hex_enc(kv.first) + "\t" + std::to_string(i) + "\t" + val_enc(kv.second[i]) + "\n";
        for (const auto& kv : frags) {
            std::string f;
            for (size_t i = 0; i < kv.second.size(); ++i) f += (i ? "," : "") + std::to_string(kv.second[i]);
            o += "G\t" + imo_hex_enc(kv.first) + "\t" + f + "\n";
        }
        o += "PS\t" + imo_hex_enc(pending_speaker) + "\nPV\t" + imo_hex_enc(pending_voice) + "\n";
        o += "SC\t" + imo_hex_enc(scene) + "\t" + imo_hex_enc(date) + "\n";
        o += "CT\t" + std::to_string(texts) + "\t" + std::to_string(choices) + "\t" + std::to_string(stub_calls) + "\n";
        return o;
    }
    bool deserialize(const std::string& s) {
        frames.clear(); blocks.clear(); scalars.clear(); arrays.clear(); frags.clear(); pending_speaker.clear(); pending_voice.clear();
        size_t p = 0;
        while (p < s.size()) {
            size_t nl = s.find('\n', p);
            std::string line = s.substr(p, nl == std::string::npos ? std::string::npos : nl - p);
            p = nl == std::string::npos ? s.size() : nl + 1;
            if (line.empty()) continue;
            std::vector<std::string> c;
            { size_t q = 0; while (true) { size_t t = line.find('\t', q); if (t == std::string::npos) { c.push_back(line.substr(q)); break; } c.push_back(line.substr(q, t - q)); q = t + 1; } }
            if (c[0] == "F" && c.size() >= 4) frames.push_back({imo_hex_dec(c[1]), std::atoi(c[2].c_str()), std::atoi(c[3].c_str())});
            else if (c[0] == "B" && c.size() >= 4) blocks.push_back({std::atoi(c[1].c_str()), std::atoi(c[2].c_str()), std::atoi(c[3].c_str())});
            else if (c[0] == "V" && c.size() >= 3) {
                std::string k = imo_hex_dec(c[1]); ImoVal v;
                if (!val_dec(c[2], v)) continue;
                scalars[k] = v;
            } else if (c[0] == "G" && c.size() >= 3) {
                std::vector<int> arr; const std::string& rest = c[2]; size_t q = 0;
                while (q <= rest.size()) { size_t t = rest.find(',', q); arr.push_back(std::atoi(rest.substr(q, t == std::string::npos ? std::string::npos : t - q).c_str())); if (t == std::string::npos) break; q = t + 1; }
                frags[imo_hex_dec(c[1])] = arr;
            } else if (c[0] == "A" && c.size() >= 4) {
                std::string k = imo_hex_dec(c[1]); int idx = std::atoi(c[2].c_str()); ImoVal v;
                if (!val_dec(c[3], v)) continue;
                auto& a = arrays[k];
                if (idx >= 0) { if ((size_t)idx >= a.size()) a.resize((size_t)idx + 1, ImoVal::num(0)); a[(size_t)idx] = v; }
            } else if (c[0] == "PS") pending_speaker = c.size() > 1 ? imo_hex_dec(c[1]) : "";
            else if (c[0] == "PV") pending_voice = c.size() > 1 ? imo_hex_dec(c[1]) : "";
            else if (c[0] == "SC" && c.size() >= 3) { scene = imo_hex_dec(c[1]); date = imo_hex_dec(c[2]); }
            else if (c[0] == "CT" && c.size() >= 4) { texts = std::atoi(c[1].c_str()); choices = std::atoi(c[2].c_str()); stub_calls = std::atoi(c[3].c_str()); }
        }
        return !frames.empty();
    }
};

}  // namespace

bool qlie_imo_run_test(const std::string& main_source, const std::map<std::string, std::string>& extra_files,
                       const std::map<std::string, std::string>& init_vars, const std::vector<int>& choices,
                       QlieImoTestResult& out) {
    out = QlieImoTestResult();
    std::map<std::string, std::string> fs;
    for (const auto& kv : extra_files) fs[QlieVfs::normalize(kv.first)] = kv.second;
    fs[QlieVfs::normalize("main.s")] = main_source;
    ImoMachine vm;
    vm.test_mode = true;
    vm.loader = [&fs](const std::string& n, std::string& text) -> bool {
        auto it = fs.find(n);
        if (it == fs.end()) return false;
        text = it->second;
        return true;
    };
    vm.reset_all();
    for (const auto& kv : init_vars) {
        const std::string& v = kv.second;
        bool numeric = !v.empty();
        for (size_t i = 0; i < v.size(); ++i) {
            char c = v[i];
            if (i == 0 && (c == '-' || c == '+')) continue;
            if (!std::isdigit((unsigned char)c)) { numeric = false; break; }
        }
        if (numeric) vm.set(kv.first, ImoVal::num(std::strtoll(v.c_str(), nullptr, 10)));
        else vm.set(kv.first, ImoVal::str(v));
    }
    std::string err;
    if (!vm.load_main("main.s", "@@TOP", &err)) { out.error = err; return false; }
    size_t ci = 0;
    int guard = 0;
    while (guard++ < 4096) {
        ImoRunEvent ev = vm.run(200000);
        if (ev.type == ImoRunEvent::Text) {
            out.texts.push_back(ev.dlg.speaker + "|" + ev.dlg.voice + "|" + ev.dlg.text);
        } else if (ev.type == ImoRunEvent::Choice) {
            out.choice_sets.push_back(ev.choices);
            int pick = ci < choices.size() ? choices[ci] : 0;
            ++ci;
            vm.answer_choice(pick);
            vm.trace.push_back("choice -> " + std::to_string(pick));
        } else if (ev.type == ImoRunEvent::End) { out.ended = true; break; }
        else { out.error = ev.error.empty() ? "error" : ev.error; break; }
    }
    out.steps = vm.steps;
    out.trace = vm.trace;
    for (const auto& kv : vm.scalars) out.vars[kv.first] = kv.second.to_str();
    for (const auto& kv : vm.arrays)
        for (size_t i = 0; i < kv.second.size(); ++i) out.vars[kv.first + "[" + std::to_string(i) + "]"] = kv.second[i].to_str();
    for (const auto& kv : vm.frags) out.vars["frag:" + kv.first] = std::to_string(kv.second.empty() ? 0 : kv.second[0]);
    if (!out.error.empty()) return false;
    return true;
}

// ---------------------------------------------------------------- engine
namespace {
void flatten_abmp(const std::vector<uint8_t>& blob, int depth, std::vector<std::pair<std::string, std::vector<uint8_t>>>& leaves) {
    std::vector<QlieAbmpImage> imgs;
    if (!qlie_abmp_parse(blob.data(), blob.size(), imgs)) return;
    for (auto& im : imgs) {
        if (im.data.size() >= 0x10 && std::memcmp(im.data.data(), "abmp", 4) == 0 && depth < 4) {
            flatten_abmp(im.data, depth + 1, leaves);
        } else {
            leaves.push_back({im.name, std::move(im.data)});
        }
    }
}
std::string base_no_ext_lower(const std::string& name) {
    std::string s = name;
    size_t sl = s.find_last_of("/\\");
    if (sl != std::string::npos) s = s.substr(sl + 1);
    std::string l = lower_ascii(s);
    size_t dot = l.find_last_of('.');
    if (dot != std::string::npos) l = l.substr(0, dot);
    return l;
}
std::string dir_of(const std::string& p) {
    size_t sl = p.find_last_of('/');
    return sl == std::string::npos ? std::string() : p.substr(0, sl + 1);
}
std::string hex_str(const std::string& s) {
    static const char* d = "0123456789abcdef";
    std::string o;
    o.reserve(s.size() * 2);
    for (unsigned char c : s) { o.push_back(d[c >> 4]); o.push_back(d[c & 15]); }
    return o;
}
std::string unhex_str(const std::string& h) {
    auto hv = [](char c) -> int { if (c >= '0' && c <= '9') return c - '0'; if (c >= 'a' && c <= 'f') return c - 'a' + 10; if (c >= 'A' && c <= 'F') return c - 'A' + 10; return 0; };
    std::string o;
    for (size_t i = 0; i + 1 < h.size(); i += 2) o.push_back((char)((hv(h[i]) << 4) | hv(h[i + 1])));
    return o;
}
std::string qlie_save_dir() {
    const char* env = std::getenv("VGEMU_SAVEDIR");
    return (env && *env) ? std::string(env) : std::string();
}
std::string qlie_slot_path(int slot) {
    return qlie_save_dir() + "/qlie_slot" + std::to_string(slot) + ".sav";
}
std::vector<std::string> split_char(const std::string& s, char sep) {
    std::vector<std::string> r;
    size_t p = 0;
    while (true) {
        size_t c = s.find(sep, p);
        if (c == std::string::npos) { r.push_back(s.substr(p)); break; }
        r.push_back(s.substr(p, c - p));
        p = c + 1;
    }
    return r;
}
bool is_cjk_cp(uint32_t cp) {
    return (cp >= 0x2E80 && cp <= 0x9FFF) || (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0xFF00 && cp <= 0xFFEF) ||
           (cp >= 0x20000 && cp <= 0x2FFFF);
}
}  // namespace

struct QlieEngine::Impl {
    QlieVfs vfs;
    VgemuConfig cfg;
    SoftGlyphRaster glyph;
    QlieStats stats;
    std::string last_err, log;
    bool started = false, title_mode = true, finished = false, auto_click = false, skip_title = false;
    bool prev_down[16] = {false};
    int pointer_x = 0, pointer_y = 0;
    int W = 1280, H = 720;
    SoftSurface surf, title_surf;
    std::vector<uint8_t> title_backup;
    bool title_ready = false;
    std::vector<QlieDialogue> track;
    size_t track_index = 0;
    AudioChunk pending_audio;
    bool has_pending_audio = false;
    std::string loaded_voice;
    int font_delta = 0;
    int auto_timer = 0;

    // ---------------- R11: VM / overlay / sprites / menus
    std::string overlay_dir;                 // Chinese-translated script overlay (dir with scenario/...)
    std::unique_ptr<ImoMachine> vm;
    bool vm_mode = false;                    // ImoScript VM drives the story
    bool choice_mode = false;
    int choice_hover = 0;
    int overlay_menu_value = 0;              // 0 none, 1 system menu, 2 save list, 3 load list, 4 config
    bool quit_req = false;
    int menu_sel = 0;
    struct TitleBtn { int x0, y0, x1, y1; std::string label, handler; };
    std::vector<TitleBtn> title_btns;
    std::vector<QlieEngine::UiRect> choice_rects, menu_rects;
    Image bg_img;
    std::string bg_src;
    bool bg_counted = false;
    struct Sprite { bool active = false; bool drawn = false; Image img; int x = 0, y = 0; std::string src; };
    std::vector<Sprite> sprites;             // slots 0..9 (^chara01..^chara10)
    std::map<int, std::string> chara_parts[10];
    Image face_img;
    bool face_active = false, face_counted = false;
    std::map<std::string, std::shared_ptr<Image>> img_cache;
    std::map<std::string, std::shared_ptr<Image>> sprite_cache;
    std::set<uint32_t> cjk_cps;
    std::map<std::string, int> cmd_counts;
    int cmd_logged = 0;

    void log_line(const std::string& s) { log += s; log += "\n"; }

    // ---------------- script text (overlay first, then pack)
    bool overlay_file_exists(const std::string& norm_name) const {
        if (overlay_dir.empty()) return false;
        std::string p = overlay_dir;
        if (!p.empty() && p.back() != '/' && p.back() != '\\') p += "/";
        p += norm_name;
        uint64_t sz = 0;
        return file_size_utf8(p, sz);
    }
    bool overlay_read(const std::string& norm_name, std::vector<uint8_t>& raw) const {
        if (overlay_dir.empty()) return false;
        std::string p = overlay_dir;
        if (!p.empty() && p.back() != '/' && p.back() != '\\') p += "/";
        p += norm_name;
        return read_file_utf8(p, raw);
    }
    bool script_text(const std::string& norm_name, std::string& text, std::string* enc_out, bool* from_overlay) {
        std::vector<uint8_t> raw;
        bool ov = overlay_read(norm_name, raw);
        if (!ov) { if (!vfs.read(norm_name, raw)) return false; }
        std::string enc;
        if (!qlie_decode_script(cfg, raw.data(), raw.size(), text, &enc)) return false;
        if (enc_out) *enc_out = enc;
        if (from_overlay) *from_overlay = ov;
        return true;
    }
    static void walk_dir(const std::string& base, const std::string& rel, std::vector<std::string>& out, int depth) {
        if (depth > 6) return;
        std::vector<DirEntry> ents;
        if (!list_dir_utf8(rel.empty() ? base : base + "/" + rel, ents)) return;
        for (const auto& d : ents) {
            std::string r = rel.empty() ? d.name : rel + "/" + d.name;
            if (d.is_dir) walk_dir(base, r, out, depth + 1);
            else out.push_back(QlieVfs::normalize(r));
        }
    }

    // ---------------- image helpers
    std::shared_ptr<Image> load_vfs_image(const std::string& norm_name) {
        auto it = img_cache.find(norm_name);
        if (it != img_cache.end()) return it->second;
        std::shared_ptr<Image> r;
        std::vector<uint8_t> raw;
        if (vfs.read(norm_name, raw)) {
            auto im = std::make_shared<Image>();
            std::string e;
            if (qlie_is_dpng(raw.data(), raw.size())) {
                if (qlie_dpng_decode(raw.data(), raw.size(), *im, &e) && im->width > 0) { ++stats.dpng_ok; r = im; }
                else { ++stats.dpng_fail; log_line("[img] dpng fail " + norm_name + ": " + e); }
            } else if (decode_image_auto(raw.data(), raw.size(), *im, &e) && im->width > 0) {
                r = im;
            } else {
                log_line("[img] decode fail " + norm_name + ": " + e);
            }
        }
        img_cache[norm_name] = r;
        return r;
    }

    // ---------------- VM <-> engine glue
    void sync_vm_stats() {
        if (!vm) return;
        stats.vm_mode = vm_mode ? 1 : 0;
        stats.vm_steps = vm->steps;
        stats.vm_texts = (int)vm->texts;
        stats.vm_choices = (int)vm->choices;
        stats.vm_stub_calls = vm->stub_calls;
        stats.vm_jmps = vm->jmps;
        stats.vm_includes = vm->includes;
        stats.vm_errors = vm->errors;
        stats.route_file = vm->frames.empty() ? std::string() : vm->frames.back().file;
        stats.scene_title = vm->scene;
        stats.scene_date = vm->date;
    }
    void rebuild_choice_rects() {
        choice_rects.clear();
        if (!choice_mode || !vm || vm->cur_choices.empty()) return;
        const int n = (int)vm->cur_choices.size();
        const int bw = std::min(W * 2 / 3, 760);
        const int bh = std::max(46, H / 12);
        const int gap = 14;
        const int total = n * bh + (n - 1) * gap;
        int y = std::max(12, (H - total) / 2 - H / 12);
        for (int i = 0; i < n; ++i) {
            int x0 = (W - bw) / 2;
            QlieEngine::UiRect r;
            r.x0 = x0; r.y0 = y; r.x1 = x0 + bw; r.y1 = y + bh;
            r.label = vm->cur_choices[(size_t)i];
            choice_rects.push_back(r);
            y += bh + gap;
        }
    }
    void vm_pump() {
        if (!vm) return;
        for (int guard = 0; guard < 200; ++guard) {
            ImoRunEvent ev = vm->run(500000);
            if (ev.type == ImoRunEvent::Text) {
                track.push_back(ev.dlg);
                track_index = track.size() - 1;
                choice_mode = false;
                choice_rects.clear();
                ++stats.vm_texts;
                start_story_dialogue();
                sync_vm_stats();
                return;
            }
            if (ev.type == ImoRunEvent::Choice) {
                choice_mode = true;
                choice_hover = 0;
                rebuild_choice_rects();
                sync_vm_stats();
                log_line("[choice] " + std::to_string(vm->cur_choices.size()) + " option(s)");
                return;
            }
            if (ev.type == ImoRunEvent::End) {
                finished = true;
                choice_mode = false;
                choice_rects.clear();
                log_line("[vm] end");
                sync_vm_stats();
                return;
            }
            if (ev.type == ImoRunEvent::Error) {
                ++stats.vm_errors;
                log_line("[vm] error: " + ev.error);
                finished = true;
                choice_mode = false;
                choice_rects.clear();
                sync_vm_stats();
                return;
            }
        }
        log_line("[vm] pump guard exceeded");
        sync_vm_stats();
    }
    void choose(int index) {
        if (!vm_mode || !vm || !choice_mode) return;
        const int n = (int)vm->cur_choices.size();
        if (index < 0) index = 0;
        if (index >= n) index = n - 1;
        if (index < 0) index = 0;
        std::string picked = index < n ? vm->cur_choices[(size_t)index] : std::string();
        vm->answer_choice(index);
        choice_mode = false;
        choice_rects.clear();
        log_line("[choice] -> " + std::to_string(index) + " " + picked);
        vm_pump();
    }

    // ---------------- story commands (^bg01, ^charaNN, ^face, ...)
    void cmd_bg(const std::string& name, const std::vector<std::string>& args) {
        std::string rel;
        for (const auto& a : args) {
            size_t c = a.find(':');
            if (c == std::string::npos) continue;
            std::string k = lower_ascii(trim(a.substr(0, c)));
            std::string v = trim(a.substr(c + 1));
            if (k == "file") rel = QlieVfs::normalize(v);
        }
        if (rel.empty()) return;
        static const char* exts[] = {".bmp", ".png", ".jpg"};
        for (const char* e : exts) {
            std::string norm = QlieVfs::normalize("\xE7\x94\xBB\xE5\x83\x8F/" + rel + e);  // 画像/
            if (!vfs.exists(norm)) continue;
            auto im = load_vfs_image(norm);
            if (!im) continue;
            bg_img = *im;
            bg_src = norm;
            bg_counted = false;
            ++stats.bgs_loaded;
            if ((int)cmd_logged < 120) { ++cmd_logged; log_line("[bg] ^" + name + " -> " + norm + " " + std::to_string(im->width) + "x" + std::to_string(im->height)); }
            return;
        }
        if ((int)cmd_logged < 120) { ++cmd_logged; log_line("[bg] missing " + rel); }
    }
    void cmd_chara(const std::string& name, const std::vector<std::string>& args) {
        int slot = std::atoi(name.c_str() + 5);
        if (slot < 1 || slot > 10) return;
        if ((int)sprites.size() < 10) sprites.resize(10);
        auto& parts = chara_parts[slot - 1];
        for (const auto& a : args) {
            size_t c = a.find(':');
            if (c == std::string::npos) continue;
            std::string k = lower_ascii(trim(a.substr(0, c)));
            std::string v = trim(a.substr(c + 1));
            if (starts_with(k, "file")) {
                int idx = std::atoi(k.c_str() + 4);
                if (idx >= 0 && idx < 8) parts[idx] = v;
            } else if (k == "show") {
                if (lower_ascii(v) == "false") { sprites[(size_t)slot - 1].active = false; return; }
            } else if (k == "x") {
                sprites[(size_t)slot - 1].x = std::atoi(v.c_str());
            } else if (k == "y") {
                sprites[(size_t)slot - 1].y = std::atoi(v.c_str());
            }
        }
        std::string rel;
        for (int i = 0; i < 8; ++i) { auto it = parts.find(i); if (it != parts.end()) rel += it->second; }
        if (rel.empty()) return;
        std::string base = QlieVfs::normalize("\xE7\xAB\x8B\xE3\x81\xA1\xE7\xB5\xB5/" + rel);  // 立ち絵/
        static const char* exts[] = {".png", ".bmp", ".jpg"};
        for (const char* e : exts) {
            std::string norm = base + e;
            if (!vfs.exists(norm)) continue;
            auto it = sprite_cache.find(norm);
            std::shared_ptr<Image> im;
            if (it != sprite_cache.end()) im = it->second;
            else {
                std::vector<uint8_t> raw;
                if (vfs.read(norm, raw)) {
                    auto p = std::make_shared<Image>();
                    std::string err;
                    if (qlie_is_dpng(raw.data(), raw.size())) {
                        if (qlie_dpng_decode(raw.data(), raw.size(), *p, &err) && p->width > 0) { ++stats.dpng_ok; im = p; }
                        else { ++stats.dpng_fail; log_line("[chara] dpng fail " + norm + ": " + err); }
                    } else if (decode_image_auto(raw.data(), raw.size(), *p, &err) && p->width > 0) {
                        im = p;
                    } else {
                        log_line("[chara] decode fail " + norm + ": " + err);
                    }
                }
                sprite_cache[norm] = im;
            }
            if (!im) continue;
            Sprite& sp = sprites[(size_t)slot - 1];
            sp.active = true;
            sp.drawn = false;
            sp.img = *im;
            sp.src = norm;
            ++stats.sprites_loaded;
            if ((int)cmd_logged < 120) { ++cmd_logged; log_line("[chara] ^" + name + " -> " + norm + " " + std::to_string(im->width) + "x" + std::to_string(im->height)); }
            return;
        }
        ++stats.sprites_missing;
        if ((int)cmd_logged < 120) { ++cmd_logged; log_line("[chara] missing " + base); }
    }
    void cmd_face(const std::string& name, const std::vector<std::string>& args) {
        (void)name;
        for (const auto& a : args) {
            size_t c = a.find(':');
            if (c == std::string::npos) continue;
            std::string k = lower_ascii(trim(a.substr(0, c)));
            std::string v = trim(a.substr(c + 1));
            if (k == "show") {
                face_active = lower_ascii(v) != "false";
            } else if (k == "file") {
                static const char* exts[] = {".png", ".bmp"};
                std::string rel = QlieVfs::normalize(v);
                for (const char* e : exts) {
                    std::string norm = QlieVfs::normalize("\xE9\xA1\x94/" + rel + e);  // 顔/
                    if (!vfs.exists(norm)) continue;
                    auto im = load_vfs_image(norm);
                    if (im) { face_img = *im; face_active = true; face_counted = false; ++stats.faces_loaded; }
                    return;
                }
            }
        }
    }
    void on_vm_cmd(const std::string& name, const std::vector<std::string>& args) {
        ++cmd_counts[name];
        if (starts_with(name, "bg") && name.size() >= 3 && std::isdigit((unsigned char)name[2])) { cmd_bg(name, args); return; }
        if (starts_with(name, "chara")) { cmd_chara(name, args); return; }
        if (name == "face") { cmd_face(name, args); return; }
        // ^music/^se/^message/^camera/^ef/^voice...: not implemented, counted only
    }

    // ---------------- title
    void ensure_title() {
        if (started && title_mode && !title_ready) build_title();
    }
    void build_title() {
        title_ready = true;
        title_btns.clear();
        title_surf.reset(W, H);
        title_surf.clear(10, 12, 20, 255);
        stats.title_background.clear();
        // 1) layout script candidates
        std::string layout_name;
        const char* cands[] = {"script/title/layout.s", "script/title/layout_normal.s", "script/btitle/layout.s"};
        for (const char* c : cands) if (vfs.exists(c)) { layout_name = c; break; }
        if (layout_name.empty()) {
            for (const std::string& n : vfs.names()) {
                if (starts_with(n, "script/") && n.find("title/") != std::string::npos && ends_with(n, "layout.s")) { layout_name = n; break; }
            }
        }
        stats.title_layout = layout_name;
        stats.title_buttons = 0;
        if (layout_name.empty()) { log_line("title: no layout script found"); return; }
        std::vector<uint8_t> raw;
        if (!vfs.read(layout_name, raw)) { log_line("title: layout read failed"); return; }
        std::string text, enc;
        if (!qlie_decode_script(cfg, raw.data(), raw.size(), text, &enc)) { log_line("title: layout decode failed"); return; }
        std::vector<QlieTitleObject> objs = qlie_parse_title_layout(text);
        stats.title_objects = (int)objs.size();
        const std::string tdir = dir_of(layout_name);

        Image bg;
        std::string bg_name;
        struct Draw { Image img; int x, y; bool full; };
        std::vector<Draw> draws;
        for (const auto& o : objs) {
            std::vector<std::pair<std::string, std::vector<uint8_t>>> leaves;
            std::string load_norm = o.load.empty() ? std::string() : normalize_join(tdir, o.load);
            std::vector<uint8_t> load_blob;
            bool have_load = false;
            if (!load_norm.empty()) have_load = vfs.read(load_norm, load_blob);
            if (have_load && load_blob.size() >= 4 && std::memcmp(load_blob.data(), "abmp", 4) == 0) flatten_abmp(load_blob, 0, leaves);

            bool is_full = !o.has_pos || (o.x == 0 && o.y == 0);
            bool btn_recorded = false;
            auto record_btn = [&](int cx, int cy, int bw, int bh) {
                if (btn_recorded || o.handler.empty() || !starts_with(o.handler, "@@")) return;
                TitleBtn b;
                b.x0 = cx - bw / 2; b.y0 = cy - bh / 2; b.x1 = b.x0 + bw; b.y1 = b.y0 + bh;
                b.label = o.handler;
                b.handler = o.handler;
                title_btns.push_back(b);
                btn_recorded = true;
            };
            if (!o.list_images.empty()) {
                std::string want = base_no_ext_lower(o.list_images[0].second);
                std::vector<uint8_t> picked;
                for (const auto& lf : leaves)
                    if (base_no_ext_lower(lf.first) == want) { picked = lf.second; break; }
                if (picked.empty()) {
                    // standalone PNG fallback: same dir as the layout / load file
                    std::string cand = normalize_join(tdir, lower_ascii(o.list_images[0].second));
                    std::vector<uint8_t> fb;
                    if (vfs.read(cand, fb)) picked.swap(fb);
                    else {
                        std::string cand2 = normalize_join(dir_of(load_norm), lower_ascii(o.list_images[0].second));
                        if (vfs.read(cand2, fb)) picked.swap(fb);
                    }
                }
                Image im;
                std::string derr;
                if (!picked.empty() && decode_image_auto(picked.data(), picked.size(), im, &derr) && im.width > 0) {
                    ++stats.title_images_decoded;
                    int dx = o.x - im.width / 2, dy = o.y - im.height / 2;
                    draws.push_back({std::move(im), dx, dy, false});
                    record_btn(o.x, o.y, (int)draws.back().img.width, (int)draws.back().img.height);
                } else {
                    ++stats.title_images_failed;
                    log_line("title: button image failed: " + o.name + " -> " + o.list_images[0].second + " " + derr);
                    record_btn(o.x, o.y, 150, 48);
                }
            } else if (!leaves.empty()) {
                // background / free image: prefer the first decodable leaf (ABMP lays the base
                // art first); keep the largest as a fallback when the first leaf is tiny.
                Image best, fallback;
                std::string best_nm, fallback_nm;
                for (const auto& lf : leaves) {
                    Image im;
                    std::string derr;
                    if (decode_image_auto(lf.second.data(), lf.second.size(), im, &derr) && im.width > 0 && im.height > 0) {
                        if (best.width == 0 && im.width >= 128 && im.height >= 96) { best = std::move(im); best_nm = lf.first; }
                        if ((int64_t)im.width * im.height > (int64_t)fallback.width * fallback.height) { fallback = std::move(im); fallback_nm = lf.first; }
                    }
                }
                if (best.width == 0) { best = std::move(fallback); best_nm = fallback_nm; }
                if (best.width > 0) {
                    ++stats.title_images_decoded;
                    if (!is_full && (int64_t)best.width * best.height < (int64_t)W * H / 3) {
                        draws.push_back({std::move(best), o.x - best.width / 2, o.y - best.height / 2, false});
                    } else if (bg.width == 0) {
                        bg = std::move(best);
                        bg_name = best_nm.empty() ? o.load : best_nm;
                    } else {
                        draws.insert(draws.begin(), {std::move(best), 0, 0, true});
                    }
                } else {
                    ++stats.title_images_failed;
                    log_line("title: background decode failed: " + o.load);
                }
            } else if (have_load) {
                Image im;
                std::string derr;
                if (decode_image_auto(load_blob.data(), load_blob.size(), im, &derr) && im.width > 0) {
                    ++stats.title_images_decoded;
                    if (is_full && bg.width == 0) { bg = std::move(im); bg_name = o.load; }
                    else {
                        draws.push_back({std::move(im), o.x - im.width / 2, o.y - im.height / 2, false});
                        record_btn(o.x, o.y, (int)draws.back().img.width, (int)draws.back().img.height);
                    }
                } else ++stats.title_images_failed;
            }
        }
        if (bg.width >= 160 && bg.height >= 120 && bg.width <= 4096 && bg.height <= 4096) {
            W = bg.width; H = bg.height;
            title_surf.reset(W, H);
            title_surf.blit_bgra(bg, 0, 0, 255);
            stats.title_background = bg_name + " " + std::to_string(bg.width) + "x" + std::to_string(bg.height);
        } else {
            log_line("title: no usable background image; gradient fallback");
            stats.title_background = "none";
            for (int y = 0; y < H; ++y) {
                uint8_t v = (uint8_t)(10 + (y * 28) / std::max(1, H));
                title_surf.fill_rect(0, y, W, 1, (uint8_t)(v + 12), v, (uint8_t)(v + 22), 255);
            }
        }
        // Some titles ship a pre-composited title art ("タイトル画面" JPEG) that already has the
        // menu baked in; overlaying the layout buttons again would double them.
        bool baked = bg_name.find("\xE3\x82\xBF\xE3\x82\xA4\xE3\x83\x88\xE3\x83\xAB") != std::string::npos ||
                     lower_ascii(bg_name).find("title") != std::string::npos;
        if (baked && !draws.empty()) {
            log_line("title: background art already contains the menu; skip " + std::to_string(draws.size()) + " button overlays");
            draws.clear();
        }
        for (auto& d : draws) title_surf.blit_bgra(d.img, d.x, d.y, 255);
        title_backup = title_surf.rgba;
        stats.frame_w = W; stats.frame_h = H;
        stats.width = W; stats.height = H;
        stats.title_buttons = (int)title_btns.size();
        surf.reset(W, H);
    }
    static std::string normalize_join(const std::string& dir, const std::string& name) {
        std::string n = name;
        for (char& c : n) if (c == '\\') c = '/';
        if (starts_with(n, "/")) return QlieVfs::normalize(n);
        return QlieVfs::normalize(dir + n);
    }

    // ---------------- story
    const QlieDialogue* current() const {
        if (track.empty()) return nullptr;
        return &track[std::min(track_index, track.size() - 1)];
    }
    void start_dialogue() {
        loaded_voice.clear();
        if (track.empty()) return;
        const QlieDialogue& d = track[std::min(track_index, track.size() - 1)];
        if (d.voice.empty()) return;
        std::string vl = lower_ascii(d.voice);
        std::string found;
        for (const std::string& n : vfs.names()) {
            if (ends_with(n, ".ogg") && (n == vl + ".ogg" || ends_with(n, "/" + vl + ".ogg"))) { found = n; break; }
        }
        if (found.empty()) { ++stats.voice_fail; log_line("voice missing: " + d.voice); return; }
        std::vector<uint8_t> raw;
        if (!vfs.read(found, raw)) { ++stats.voice_fail; return; }
        OggPcm pcm;
        if (!decode_ogg(raw.data(), raw.size(), pcm) || pcm.sample_rate <= 0 || pcm.channels <= 0 || pcm.pcm.empty()) {
            ++stats.voice_fail; log_line("voice decode failed: " + found); return;
        }
        pending_audio.sample_rate = pcm.sample_rate;
        pending_audio.channels = pcm.channels;
        pending_audio.pcm = std::move(pcm.pcm);
        has_pending_audio = true;
        loaded_voice = d.voice;
        ++stats.voice_plays;
        stats.audio_samples += (int)pending_audio.pcm.size();
        int peak = 0, clipped = 0;
        for (int16_t s : pending_audio.pcm) {
            int a = s < 0 ? -(int)s : (int)s;
            if (a > peak) peak = a;
            if (a >= 32767) ++clipped;
        }
        if (peak > stats.audio_peak) stats.audio_peak = peak;
        stats.audio_clipped += clipped;
        log_line("voice " + d.voice + " <- " + found + " rate=" + std::to_string(pcm.sample_rate) +
                 " ch=" + std::to_string(pcm.channels) + " samples=" + std::to_string(pending_audio.pcm.size()) +
                 " peak=" + std::to_string(peak));
    }
    void start_story_dialogue() { start_dialogue(); }
    void enter_story() {
        if (!title_mode) return;
        title_mode = false;
        overlay_menu_value = 0;
        ++stats.advances;
        log_line("title -> scenario (Start)");
        if (vm_mode && vm) {
            if (track.empty() && !finished && !choice_mode) vm_pump();
            else start_dialogue();
        } else {
            track_index = 0;
            start_dialogue();
        }
    }
    void advance() {
        if (title_mode) { enter_story(); return; }
        if (overlay_menu_value != 0) return;
        if (vm_mode && vm) {
            if (finished || choice_mode) return;
            ++stats.advances;
            vm_pump();
            return;
        }
        if (track_index + 1 < track.size()) { ++track_index; ++stats.advances; start_dialogue(); }
        else finished = true;
    }
    void start_story_impl(const std::string& scenario_file) {
        std::string file = scenario_file.empty() ? std::string("scenario/root.s") : scenario_file;
        file = QlieVfs::normalize(file);
        if (!vfs.exists(file) && !overlay_file_exists(file)) { last_err = "scenario not found: " + file; return; }
        title_mode = false;
        finished = false;
        overlay_menu_value = 0;
        quit_req = false;
        choice_mode = false;
        choice_rects.clear();
        track.clear();
        track_index = 0;
        has_pending_audio = false;
        if (vm_mode && vm) {
            std::string e;
            if (!vm->load_main(file, "@@TOP", &e)) { last_err = "vm: " + e; log_line("[vm] " + last_err); return; }
            vm->cur_choices.clear();
            sync_vm_stats();
            vm_pump();
            return;
        }
        start_dialogue();
    }

    // ---------------- menus
    void open_menu(int m) {
        if (overlay_menu_value == 0 && m != 0) ++stats.menu_opens;
        overlay_menu_value = m;
        menu_sel = 0;
        rebuild_menu();
        log_line("[menu] -> " + std::to_string(m));
    }
    void rebuild_menu() {
        menu_rects.clear();
        const int pw = std::min(W * 3 / 5, 520);
        const int px = (W - pw) / 2, bh = 52, gap = 12;
        auto add = [&](int x, int y, int w, int h, const std::string& id) {
            QlieEngine::UiRect r; r.x0 = x; r.y0 = y; r.x1 = x + w; r.y1 = y + h; r.label = id; menu_rects.push_back(r);
        };
        if (overlay_menu_value == 1) {
            const char* ids[] = {"id:save", "id:load", "id:config", "id:resume", "id:quit"};
            const int n = 5, th = n * bh + (n - 1) * gap, ty = (H - th) / 2;
            for (int i = 0; i < n; ++i) add(px, ty + i * (bh + gap), pw, bh, ids[i]);
        } else if (overlay_menu_value == 2 || overlay_menu_value == 3) {
            const int n = 4, th = n * bh + (n - 1) * gap + bh + gap, ty = (H - th) / 2;
            for (int i = 0; i < n; ++i) add(px, ty + i * (bh + gap), pw, bh, std::string(overlay_menu_value == 2 ? "slot:s:" : "slot:l:") + std::to_string(i));
            add(px, ty + n * (bh + gap), pw, bh, "id:back");
        } else if (overlay_menu_value == 4) {
            const int th = 3 * bh + 2 * gap, ty = (H - th) / 2;
            add(px, ty, pw, bh, "font:+");
            add(px, ty + bh + gap, pw, bh, "font:-");
            add(px, ty + 2 * (bh + gap), pw, bh, "id:close");
        }
        if (menu_sel >= (int)menu_rects.size()) menu_sel = 0;
    }
    void menu_activate(const std::string& id) {
        if (id == "id:save") { open_menu(2); return; }
        if (id == "id:load") { open_menu(3); return; }
        if (id == "id:config") { open_menu(4); return; }
        if (id == "id:resume" || id == "id:close") { open_menu(0); return; }
        if (id == "id:back") { open_menu(1); return; }
        if (id == "id:quit") { quit_req = true; open_menu(0); log_line("[ui] quit requested"); return; }
        if (id == "font:+") { font_delta += 4; return; }
        if (id == "font:-") { font_delta -= 4; return; }
        if (starts_with(id, "slot:s:")) {
            int s = std::atoi(id.c_str() + 7);
            std::string e;
            if (save_slot_impl(s, &e)) { ++stats.menu_saves; log_line("[menu] save slot " + std::to_string(s) + " ok"); open_menu(1); }
            else log_line("[menu] save slot " + std::to_string(s) + " fail: " + e);
            return;
        }
        if (starts_with(id, "slot:l:")) {
            int s = std::atoi(id.c_str() + 7);
            std::string e;
            if (load_slot_impl(s, &e)) { ++stats.menu_loads; log_line("[menu] load slot " + std::to_string(s) + " ok"); }
            else log_line("[menu] load slot " + std::to_string(s) + " fail: " + e);
            return;
        }
    }
    void menu_click(int x, int y) {
        rebuild_menu();
        std::string act;
        for (const auto& r : menu_rects)
            if (x >= r.x0 && x < r.x1 && y >= r.y0 && y < r.y1) { act = r.label; break; }
        if (act.empty() && menu_sel >= 0 && menu_sel < (int)menu_rects.size()) act = menu_rects[(size_t)menu_sel].label;
        if (!act.empty()) menu_activate(act);
    }
    static const char* menu_display(const std::string& id) {
        if (id == "id:save") return "\xE5\xAD\x98\xE6\xA1\xA3  Save";
        if (id == "id:load") return "\xE8\xAF\xBB\xE6\xA1\xA3  Load";
        if (id == "id:config") return "\xE8\xAE\xBE\xE7\xBD\xAE  Config";
        if (id == "id:resume") return "\xE7\xBB\xA7\xE7\xBB\xAD  Resume";
        if (id == "id:quit") return "\xE9\x80\x80\xE5\x87\xBA  Quit";
        if (id == "id:back") return "\xE8\xBF\x94\xE5\x9B\x9E  Back";
        if (id == "id:close") return "\xE5\x85\xB3\xE9\x97\xAD  Close";
        if (id == "font:+") return "\xE5\xAD\x97\xE5\x8F\xB7 +  Font +";
        if (id == "font:-") return "\xE5\xAD\x97\xE5\x8F\xB7 -  Font -";
        return id.c_str();
    }

    // ---------------- title buttons
    void title_activate(const std::string& h) {
        std::string hl = lower_ascii(h);
        log_line("[title] click " + h);
        if (hl == "@@!start") { start_story_impl("scenario/root.s"); return; }
        if (hl == "@@!continue") {
            for (int s = 0; s < 4; ++s) { std::string e; if (load_slot_impl(s, &e)) return; }
            start_story_impl("scenario/root.s");
            return;
        }
        if (hl == "@@!load") { open_menu(3); return; }
        if (hl == "@@!config") { open_menu(4); return; }
        if (hl == "@@!quit" || hl == "@@!exit" || hl == "@@!end") { quit_req = true; log_line("[ui] quit requested"); return; }
        if (hl == "@@!after") {
            std::string f = "scenario/rootafter.s";
            if (vfs.exists(f) || overlay_file_exists(f)) start_story_impl(f); else start_story_impl("scenario/root.s");
            return;
        }
        if (hl == "@@!gallery") { log_line("[title] gallery not implemented"); return; }
        start_story_impl("scenario/root.s");
    }
    bool hit_title_button(int x, int y) {
        ensure_title();
        for (const auto& b : title_btns)
            if (x >= b.x0 && x < b.x1 && y >= b.y0 && y < b.y1) { title_activate(b.handler); return true; }
        return false;
    }
    void update_pointer(int x, int y) {
        pointer_x = x; pointer_y = y;
        if (choice_mode) {
            if (choice_rects.empty()) rebuild_choice_rects();
            for (size_t i = 0; i < choice_rects.size(); ++i)
                if (x >= choice_rects[i].x0 && x < choice_rects[i].x1 && y >= choice_rects[i].y0 && y < choice_rects[i].y1) choice_hover = (int)i;
        }
        if (overlay_menu_value != 0) {
            if (menu_rects.empty()) rebuild_menu();
            for (size_t i = 0; i < menu_rects.size(); ++i)
                if (x >= menu_rects[i].x0 && x < menu_rects[i].x1 && y >= menu_rects[i].y0 && y < menu_rects[i].y1) menu_sel = (int)i;
        }
    }
    void handle_cancel() {
        if (overlay_menu_value != 0) {
            if (overlay_menu_value == 4 || overlay_menu_value == 1) open_menu(0);
            else open_menu(1);
            return;
        }
        if (title_mode || finished) { quit_req = true; log_line("[ui] quit requested"); return; }
        open_menu(1);
    }

    // ---------------- VGQL2 save / VGQL1 legacy load
    std::string slot_save_text() {
        std::string data = "VGQL2\n";
        data += "title=" + std::to_string(title_mode ? 1 : 0) + "\n";
        data += "index=" + std::to_string(track_index) + "\n";
        data += "finished=" + std::to_string(finished ? 1 : 0) + "\n";
        data += "font=" + std::to_string(font_delta) + "\n";
        data += "vm=" + std::to_string((vm_mode && vm) ? 1 : 0) + "\n";
        data += "choice=" + std::to_string(choice_mode ? 1 : 0) + "\n";
        data += "route=" + hex_str(stats.route_file) + "\n";
        data += "scene=" + hex_str(vm ? vm->scene : std::string()) + "\n";
        data += "date=" + hex_str(vm ? vm->date : std::string()) + "\n";
        std::string ch;
        if (vm && choice_mode) {
            for (size_t i = 0; i < vm->cur_choices.size(); ++i) { if (i) ch += ","; ch += hex_str(vm->cur_choices[i]); }
        }
        data += "ch=" + ch + "\n";
        const QlieDialogue* d = current();
        if (d) {
            data += "cur=" + hex_str(d->file) + "|" + hex_str(d->speaker) + "|" + hex_str(d->voice) + "|" +
                    std::to_string(d->line_no) + "|" + hex_str(d->text) + "\n";
        }
        if (vm && vm_mode) data += "VMBEGIN\n" + vm->serialize() + "VMEND\n";
        return data;
    }
    static bool field_of(const std::string& s, const std::string& key, std::string& out) {
        std::string pat = "\n" + key + "=";
        size_t p = s.find(pat);
        if (p == std::string::npos) return false;
        size_t a = p + pat.size();
        size_t e = s.find('\n', a);
        out = s.substr(a, e == std::string::npos ? std::string::npos : e - a);
        return true;
    }
    bool load_vgql2(const std::string& s, std::string* err) {
        std::string v;
        std::string vmtext;
        size_t vb = s.find("\nVMBEGIN\n");
        if (vb != std::string::npos) {
            size_t ve = s.find("\nVMEND\n", vb + 9);
            if (ve != std::string::npos) vmtext = s.substr(vb + 9, ve - (vb + 9));
        }
        bool is_vm = false;
        if (field_of(s, "vm", v)) is_vm = v == "1";
        if (field_of(s, "title", v)) title_mode = v == "1";
        int idx = 0;
        if (field_of(s, "index", v)) idx = std::atoi(v.c_str());
        if (field_of(s, "finished", v)) finished = v == "1";
        if (field_of(s, "font", v)) font_delta = std::atoi(v.c_str());
        bool saved_choice = false;
        if (field_of(s, "choice", v)) saved_choice = v == "1";
        overlay_menu_value = 0;
        menu_rects.clear();
        choice_rects.clear();
        choice_mode = false;
        has_pending_audio = false;
        if (is_vm && vm && !vmtext.empty()) {
            if (!vm->deserialize(vmtext)) { if (err) *err = "bad VM state"; return false; }
            vm_mode = true;
            if (saved_choice) {
                std::string ch;
                if (field_of(s, "ch", ch) && !ch.empty()) {
                    auto parts = split_char(ch, ',');
                    vm->cur_choices.clear();
                    for (const auto& p : parts) vm->cur_choices.push_back(unhex_str(p));
                    choice_mode = !vm->cur_choices.empty();
                    choice_hover = 0;
                    rebuild_choice_rects();
                }
            }
            track.clear();
            track_index = 0;
            std::string cur;
            if (field_of(s, "cur", cur)) {
                auto parts = split_char(cur, '|');
                if (parts.size() >= 5) {
                    QlieDialogue d;
                    d.file = unhex_str(parts[0]);
                    d.speaker = unhex_str(parts[1]);
                    d.voice = unhex_str(parts[2]);
                    d.line_no = std::atoi(parts[3].c_str());
                    d.text = unhex_str(parts[4]);
                    // keep the saved absolute index (the VM history before the load is not stored)
                    size_t want = (size_t)(idx < 0 ? 0 : idx);
                    track.assign(want + 1, QlieDialogue());
                    track[want] = d;
                }
            }
            track_index = idx < 0 ? 0 : (size_t)idx;
            if (!title_mode) {
                if (track_index >= track.size() && !track.empty()) track_index = track.size() - 1;
                if (!choice_mode) start_dialogue();
            } else {
                track_index = 0;
            }
            sync_vm_stats();
        } else {
            if (title_mode) { track_index = 0; }
            else if (!track.empty()) {
                if (idx < 0) idx = 0;
                if ((size_t)idx >= track.size()) idx = (int)track.size() - 1;
                track_index = (size_t)idx;
                start_dialogue();
            }
        }
        if (title_mode) { ui_min_title(); ensure_title(); }
        ++stats.loads;
        ++stats.saves_read;
        log_line("[load] VGQL2 " + std::string(title_mode ? "title" : "story") + " index=" + std::to_string(track_index));
        return true;
    }
    void ui_min_title() { overlay_menu_value = 0; }
    bool save_slot_impl(int slot, std::string* err) {
        if (!started) { if (err) *err = "engine not started"; return false; }
        std::string dir = qlie_save_dir();
        if (dir.empty()) { if (err) *err = "VGEMU_SAVEDIR not set"; return false; }
        ensure_dir_utf8(dir);
        std::string data = slot_save_text();
        if (!write_file_utf8(qlie_slot_path(slot), data.data(), data.size())) { if (err) *err = "write failed"; return false; }
        ++stats.saves;
        ++stats.saves_written;
        log_line("[save] slot " + std::to_string(slot) + " bytes=" + std::to_string(data.size()) + " index=" + std::to_string(track_index));
        return true;
    }
    bool load_slot_impl(int slot, std::string* err) {
        if (!started) { if (err) *err = "engine not started"; return false; }
        std::vector<uint8_t> raw;
        if (!read_file_utf8(qlie_slot_path(slot), raw)) { if (err) *err = "save slot missing"; return false; }
        std::string s(raw.begin(), raw.end());
        if (starts_with(s, "VGQL2\n")) return load_vgql2(s, err);
        if (!starts_with(s, "VGQL1\n")) { if (err) *err = "bad save magic"; return false; }
        std::string v;
        if (field_of(s, "title", v)) title_mode = v == "1";
        int idx = 0;
        if (field_of(s, "index", v)) idx = std::atoi(v.c_str());
        if (field_of(s, "finished", v)) finished = v == "1";
        if (title_mode) { track_index = 0; }
        else if (!track.empty()) {
            if (idx < 0) idx = 0;
            if ((size_t)idx >= track.size()) idx = (int)track.size() - 1;
            track_index = (size_t)idx;
            start_dialogue();
        }
        if (title_mode && !title_ready) build_title();
        ++stats.loads;
        ++stats.saves_read;
        return true;
    }

    // ---------------- rendering
    int draw_text_fb(SoftSurface& s, const std::string& text, int x, int y, int max_width, const SoftTextStyle& st, int max_lines) {
        if (glyph) {
            int n = soft_draw_text(s, glyph, text, x, y, max_width, st, max_lines);
            if (n > 0) return n;
        }
        // deterministic placeholder glyph boxes so the text area is exercised without a raster
        std::vector<uint32_t> cps = utf8_codepoints(text);
        int line_h = st.line_height ? st.line_height : st.size + st.size / 4 + 2;
        int cx = x, cy = y, lines = 1, box = std::max(6, st.size * 3 / 5);
        for (uint32_t cp : cps) {
            if (cp == '\n') { cx = x; cy += line_h; ++lines; if (max_lines > 0 && lines > max_lines) break; continue; }
            int w = cp < 0x80 ? box * 3 / 5 : box;
            if (cx + w > x + max_width) { cx = x; cy += line_h; ++lines; if (max_lines > 0 && lines > max_lines) break; }
            s.fill_rect(cx, cy + st.size / 6, w, st.size * 2 / 3, st.r, st.g, st.b, st.a);
            cx += w + 2;
        }
        return lines;
    }
    void track_cjk(const std::string& text) {
        for (uint32_t cp : utf8_codepoints(text)) if (is_cjk_cp(cp)) cjk_cps.insert(cp);
        stats.cjk_glyphs = (int)cjk_cps.size();
    }
    void render_menu_overlay(SoftSurface& s) {
        if (menu_rects.empty()) rebuild_menu();
        s.fill_rect(0, 0, W, H, 0, 0, 0, 150);
        int pw = std::min(W * 3 / 5, 520);
        int ph = std::min(H - 40, 5 * 64 + 40);
        int px = (W - pw) / 2 - 20, py = std::max(10, (H - ph) / 2 - 20);
        s.fill_rect(px, py, pw + 40, ph + 40, 14, 18, 34, 240);
        s.fill_rect(px, py, pw + 40, 2, 214, 176, 120, 235);
        s.fill_rect(px, py + ph + 38, pw + 40, 2, 214, 176, 120, 160);
        for (size_t i = 0; i < menu_rects.size(); ++i) {
            const auto& r = menu_rects[i];
            bool sel = (int)i == menu_sel;
            s.fill_rect(r.x0, r.y0, r.x1 - r.x0, r.y1 - r.y0, sel ? 62 : 28, sel ? 74 : 36, sel ? 120 : 70, 235);
            s.fill_rect(r.x0, r.y0, 2, r.y1 - r.y0, 214, 176, 120, sel ? 255 : 120);
            const std::string& id = r.label;
            std::string txt;
            int ti = -1;
            if (starts_with(id, "slot:s:") || starts_with(id, "slot:l:")) {
                ti = std::atoi(id.c_str() + 7);
                bool exists = false;
                uint64_t sz = 0;
                exists = file_size_utf8(qlie_slot_path(ti), sz);
                txt = std::string(starts_with(id, "slot:s:") ? "\xE5\xAD\x98\xE6\xA1\xA3  " : "\xE8\xAF\xBB\xE6\xA1\xA3  ") +
                      std::to_string(ti + 1) + (exists ? "  \xE2\x97\x8F" : "  \xE2\x97\x8B");
            } else {
                txt = menu_display(id);
            }
            SoftTextStyle st;
            st.size = std::max(20, H / 22);
            st.r = 245; st.g = 245; st.b = 250; st.a = 255;
            int tw = soft_text_width(txt, st.size);
            draw_text_fb(s, txt, r.x0 + ((r.x1 - r.x0) - tw) / 2, r.y0 + ((r.y1 - r.y0) - st.size) / 2, r.x1 - r.x0 - 8, st, 1);
        }
        SoftTextStyle hs;
        hs.size = std::max(15, H / 34);
        hs.r = 200; hs.g = 208; hs.b = 224; hs.a = 230;
        const char* title = overlay_menu_value == 1 ? "\xE7\xB3\xBB\xE7\xBB\x9F\xE8\x8F\x9C\xE5\x8D\x95  SYSTEM"
                            : overlay_menu_value == 2 ? "\xE5\xAD\x98\xE6\xA1\xA3  SAVE"
                            : overlay_menu_value == 3 ? "\xE8\xAF\xBB\xE6\xA1\xA3  LOAD"
                                                     : "\xE8\xAE\xBE\xE7\xBD\xAE  CONFIG";
        draw_text_fb(s, title, px + 20, py + 14, pw, hs, 1);
    }
    void render_story(Frame& frame) {
        if (surf.width != W || surf.height != H || surf.rgba.empty()) surf.reset(W, H);
        if (title_mode && overlay_menu_value != 0 && title_backup.size() == (size_t)W * (size_t)H * 4) {
            surf.rgba = title_backup;
            render_menu_overlay(surf);
            surf.to_frame(frame);
            return;
        }
        // 1) background
        bool has_bg = false;
        if (bg_img.width > 0 && bg_img.height > 0) {
            if (bg_img.width == W && bg_img.height == H) surf.blit_bgra(bg_img, 0, 0, 255);
            else surf.blit_bgra_scaled(bg_img, 0, 0, W, H, 255);
            has_bg = true;
            if (!bg_counted) { bg_counted = true; ++stats.bg_drawn; }
        }
        if (!has_bg) {
            surf.clear(16, 18, 28, 255);
            for (int y = 0; y < H; ++y) {
                uint8_t v = (uint8_t)((y * 40) / std::max(1, H));
                surf.fill_rect(0, y, W, 1, (uint8_t)(16 + v), (uint8_t)(18 + v), (uint8_t)(28 + v / 2), 255);
            }
        }
        // 2) sprites (^chara01..10) and face
        for (auto& sp : sprites) {
            if (!sp.active || sp.img.width <= 0 || sp.img.height <= 0) continue;
            if (sp.img.width == W && sp.img.height == H && sp.x == 0 && sp.y == 0) surf.blit_bgra(sp.img, 0, 0, 255);
            else surf.blit_bgra(sp.img, sp.x, sp.y, 255);
            if (!sp.drawn) { sp.drawn = true; ++stats.sprites_drawn; }
        }
        if (face_active && face_img.width > 0 && face_img.height > 0) {
            surf.blit_bgra(face_img, (W - face_img.width) / 2, (H - face_img.height) / 2, 255);
            if (!face_counted) { face_counted = true; ++stats.face_drawn; }
        }
        const QlieDialogue* d = current();
        // 3) dialogue box
        int box_h = std::max(150, H * 30 / 100);
        int margin_x = W / 16;
        int bx = margin_x, bw = W - 2 * margin_x, by = H - box_h - H / 28;
        surf.fill_rect(bx, by, bw, box_h, 8, 10, 24, 200);
        surf.fill_rect(bx, by, bw, 2, 214, 176, 120, 235);
        surf.fill_rect(bx, by + box_h - 2, bw, 2, 214, 176, 120, 160);
        int pad = std::max(16, W / 64);
        int base_size = (W >= 1600 ? 44 : 30) + font_delta;
        if (base_size < 16) base_size = 16;
        int ty = by + pad;
        if (d) {
            track_cjk(d->text);
            track_cjk(d->speaker);
            if (!d->speaker.empty()) {
                SoftTextStyle ss;
                ss.size = std::max(18, base_size * 3 / 4);
                ss.r = 255; ss.g = 214; ss.b = 140; ss.a = 255; ss.shadow = true;
                draw_text_fb(surf, "【" + d->speaker + "】", bx + pad, ty, bw - 2 * pad, ss, 1);
                ty += ss.size + 10;
            }
            SoftTextStyle st;
            st.size = base_size;
            st.r = 248; st.g = 248; st.b = 252; st.a = 255; st.shadow = true;
            draw_text_fb(surf, d->text, bx + pad, ty, bw - 2 * pad, st, 6);
        } else {
            SoftTextStyle st;
            st.size = base_size;
            st.r = 255; st.g = 220; st.b = 160; st.a = 255;
            draw_text_fb(surf, "QLIE: no scenario text", bx + pad, ty, bw - 2 * pad, st, 2);
        }
        // 4) top info bar + menu button
        SoftTextStyle is;
        is.size = std::max(13, W / 96);
        is.r = 225; is.g = 232; is.b = 244; is.a = 235;
        std::string info = "QLIE  " + (d ? d->file : std::string("-"));
        if (d && d->line_no) info += ":" + std::to_string(d->line_no);
        if (d && !d->voice.empty()) info += "  voice=" + d->voice;
        if (vm_mode && vm) info += "  vm steps=" + std::to_string((long long)vm->steps) + " text=" + std::to_string(track.size());
        else info += "  " + std::to_string(track.empty() ? 0 : track_index + 1) + "/" + std::to_string(track.size());
        int iw = soft_text_width(info, is.size) + 24;
        int menu_x0 = W - 96, menu_y0 = 8, menu_x1 = W - 12, menu_y1 = 48;
        surf.fill_rect(12, 10, std::min(iw, menu_x0 - 20), is.size + 14, 6, 8, 18, 170);
        draw_text_fb(surf, info, 24, 16, std::max(40, menu_x0 - 40), is, 1);
        surf.fill_rect(menu_x0, menu_y0, menu_x1 - menu_x0, menu_y1 - menu_y0, 24, 30, 56, 210);
        surf.fill_rect(menu_x0, menu_y0, menu_x1 - menu_x0, 2, 214, 176, 120, 200);
        draw_text_fb(surf, "MENU", menu_x0 + 10, menu_y0 + 9, 64, is, 1);
        SoftTextStyle cs;
        cs.size = std::max(14, W / 90);
        cs.r = (uint8_t)((stats.frames / 20) % 2 ? 255 : 170);
        cs.g = (uint8_t)((stats.frames / 20) % 2 ? 226 : 150);
        cs.b = 120; cs.a = 255;
        std::string more = finished ? std::string("END") : std::string("\xE2\x96\xBC");
        draw_text_fb(surf, more, bx + bw - pad - soft_text_width(more, cs.size), by + box_h - cs.size - 14, 200, cs, 1);
        // 5) choices (^select)
        if (choice_mode && vm && !vm->cur_choices.empty()) {
            if (choice_rects.size() != vm->cur_choices.size()) rebuild_choice_rects();
            if (choice_hover < 0 || choice_hover >= (int)choice_rects.size()) choice_hover = 0;
            for (size_t i = 0; i < choice_rects.size(); ++i) {
                const auto& r = choice_rects[i];
                bool sel = (int)i == choice_hover;
                surf.fill_rect(r.x0, r.y0, r.x1 - r.x0, r.y1 - r.y0, sel ? 54 : 22, sel ? 66 : 28, sel ? 110 : 60, 235);
                surf.fill_rect(r.x0, r.y0, 2, r.y1 - r.y0, 214, 176, 120, sel ? 255 : 130);
                SoftTextStyle cst;
                cst.size = std::max(20, H / 24) + font_delta;
                if (cst.size < 16) cst.size = 16;
                cst.r = 248; cst.g = 248; cst.b = 252; cst.a = 255;
                const std::string& label = vm->cur_choices[i];
                track_cjk(label);
                int tw = soft_text_width(label, cst.size);
                draw_text_fb(surf, label, r.x0 + ((r.x1 - r.x0) - tw) / 2, r.y0 + ((r.y1 - r.y0) - cst.size) / 2, r.x1 - r.x0 - 12, cst, 1);
            }
        }
        // 6) end card
        if (finished && !choice_mode) {
            surf.fill_rect(0, 0, W, H, 0, 0, 0, 140);
            SoftTextStyle es;
            es.size = std::max(40, H / 10);
            es.r = 255; es.g = 230; es.b = 170; es.a = 255; es.shadow = true;
            const char* msg = "END";
            int tw = soft_text_width(msg, es.size);
            draw_text_fb(surf, msg, (W - tw) / 2, H / 2 - es.size, 400, es, 1);
        }
        // 7) system menu overlay
        if (overlay_menu_value != 0) render_menu_overlay(surf);
        surf.to_frame(frame);
    }
};

QlieEngine::QlieEngine() : impl_(new Impl) {}
QlieEngine::~QlieEngine() {}
void QlieEngine::set_glyph_raster(SoftGlyphRaster raster) { impl_->glyph = std::move(raster); }
void QlieEngine::set_auto_click(bool v) { impl_->auto_click = v; }
void QlieEngine::set_skip_title(bool v) { impl_->skip_title = v; }
const QlieStats& QlieEngine::stats() const { return impl_->stats; }
const std::string& QlieEngine::log_text() const { return impl_->log; }
const VgemuConfig& QlieEngine::config() const { return impl_->cfg; }
size_t QlieEngine::dialogue_count() const { return impl_->track.size(); }
const QlieDialogue* QlieEngine::dialogue_at(size_t i) const { return i < impl_->track.size() ? &impl_->track[i] : nullptr; }
const QlieDialogue* QlieEngine::current_dialogue() const { return impl_->current(); }
int QlieEngine::current_index() const { return (int)impl_->track_index; }
bool QlieEngine::in_title() const { return impl_->title_mode; }
bool QlieEngine::finished() const { return impl_->finished; }
bool QlieEngine::quit_requested() const { return impl_->quit_req; }
std::string QlieEngine::last_error() const { return impl_->last_err; }

// R11 additions
void QlieEngine::set_overlay_dir(const std::string& dir) { impl_->overlay_dir = dir; }
const std::string& QlieEngine::overlay_dir() const { return impl_->overlay_dir; }
int QlieEngine::ui_mode() const {
    const Impl& I = *impl_;
    if (I.quit_req) return 3;
    if (I.title_mode) return 0;
    if (I.finished) return 2;
    return 1;
}
int QlieEngine::overlay_menu() const { return impl_->overlay_menu_value; }
bool QlieEngine::choice_active() const { return impl_->choice_mode; }
const std::vector<std::string>& QlieEngine::choices() const {
    static const std::vector<std::string> empty;
    return (impl_->vm && impl_->choice_mode) ? impl_->vm->cur_choices : empty;
}
int QlieEngine::choice_hover() const { return impl_->choice_hover; }
void QlieEngine::choose(int index) { impl_->choose(index); }
bool QlieEngine::start_story(const std::string& scenario_file) {
    if (!impl_->started) { impl_->last_err = "engine not started"; return false; }
    impl_->start_story_impl(scenario_file);
    return !impl_->title_mode;
}
int QlieEngine::title_button_count() const {
    Impl& I = const_cast<Impl&>(*impl_);
    I.ensure_title();
    return (int)I.title_btns.size();
}
const std::string& QlieEngine::title_button_handler(int i) const {
    static const std::string empty;
    Impl& I = const_cast<Impl&>(*impl_);
    I.ensure_title();
    if (i < 0 || i >= (int)I.title_btns.size()) return empty;
    return I.title_btns[(size_t)i].handler;
}
std::vector<QlieEngine::UiRect> QlieEngine::ui_rects() const {
    Impl& I = const_cast<Impl&>(*impl_);
    std::vector<UiRect> r;
    if (!I.started) return r;
    if (I.overlay_menu_value != 0) {
        if (I.menu_rects.empty()) I.rebuild_menu();
        return I.menu_rects;
    }
    if (I.title_mode) {
        I.ensure_title();
        for (const auto& b : I.title_btns) r.push_back({b.x0, b.y0, b.x1, b.y1, b.handler});
        return r;
    }
    if (I.choice_mode) {
        if (I.choice_rects.size() != (I.vm ? I.vm->cur_choices.size() : 0)) I.rebuild_choice_rects();
        return I.choice_rects;
    }
    UiRect menu_btn;
    menu_btn.x0 = I.W - 96; menu_btn.y0 = 8; menu_btn.x1 = I.W - 12; menu_btn.y1 = 48;
    menu_btn.label = "menu";
    r.push_back(menu_btn);
    return r;
}

int QlieEngine::probe(const GameSource& src) const {
    if (src.root.empty()) return 0;
    std::string gr = src.root;
    while (gr.size() > 1 && (gr.back() == '/' || gr.back() == '\\')) gr.pop_back();
    const std::string dirs[] = {gr + "/GameData", gr};
    for (const std::string& d : dirs) {
        std::vector<DirEntry> ents;
        if (!list_dir_utf8(d, ents)) continue;
        for (const auto& de : ents) {
            if (de.is_dir || !ends_with(lower_ascii(de.name), ".pack")) continue;
            std::string p = d + "/" + de.name;
            std::FILE* f = open_file_utf8(p, "rb");
            if (!f) continue;
            if (QLIE_FSEEK(f, 0, SEEK_END) != 0) { std::fclose(f); continue; }
            int64_t sz = QLIE_FTELL(f);
            bool ok = false;
            if (sz >= 0x41C + 0x1C) {
                uint8_t tr[0x1c];
                if (QLIE_FSEEK(f, sz - 0x1c, SEEK_SET) == 0 && std::fread(tr, 1, 0x1c, f) == 0x1c) {
                    int32_t count = (int32_t)rd32(tr + 0x10);
                    uint64_t idx_off = rd64(tr + 0x14);
                    if (std::memcmp(tr, "FilePackVer", 11) == 0 && tr[12] == '.' &&
                        tr[11] >= '0' && tr[11] <= '9' && tr[13] >= '0' && tr[13] <= '9' &&
                        count > 0 && count < 2000000 && idx_off < (uint64_t)sz)
                        ok = true;
                }
            }
            std::fclose(f);
            if (ok) return 100;
        }
    }
    return 0;
}

bool QlieEngine::start(const GameSource& src, std::string* err) {
    Impl& I = *impl_;
    I.started = false;
    I.stats = QlieStats();
    I.log.clear();
    I.last_err.clear();
    I.title_mode = true; I.finished = false; I.title_ready = false; I.title_backup.clear();
    I.track.clear(); I.track_index = 0; I.has_pending_audio = false; I.pending_audio = AudioChunk();
    I.W = 1280; I.H = 720;
    for (bool& b : I.prev_down) b = false;
    I.title_btns.clear(); I.choice_rects.clear(); I.menu_rects.clear();
    I.vm.reset(); I.vm_mode = false; I.choice_mode = false; I.choice_hover = 0;
    I.overlay_menu_value = 0; I.quit_req = false; I.menu_sel = 0;
    I.bg_img = Image(); I.bg_src.clear(); I.bg_counted = false; I.sprites.clear();
    for (int i = 0; i < 10; ++i) I.chara_parts[i].clear();
    I.face_img = Image(); I.face_active = false; I.face_counted = false;
    I.img_cache.clear(); I.sprite_cache.clear(); I.cjk_cps.clear(); I.cmd_counts.clear(); I.cmd_logged = 0;
    I.font_delta = 0; I.auto_timer = 0;
    std::string verr;
    if (!I.vfs.open(src.root, &verr)) { I.last_err = "QLIE: " + verr; if (err) *err = I.last_err; return false; }
    std::string gr = I.vfs.root();
    size_t sl = gr.find_last_of("/\\");
    I.stats.caption = sl == std::string::npos ? gr : gr.substr(sl + 1);
    I.log_line("vfs: " + std::to_string(I.vfs.pack_count()) + " packs, " + std::to_string(I.vfs.entry_count()) + " entries, key=" + I.vfs.game_key_source());
    for (int i = 0; i < I.vfs.pack_count(); ++i) {
        const auto& es = I.vfs.pack_entries(i);
        int pk = 0, enc = 0, plain = 0;
        for (const auto& e : es) { if (e.packed) ++pk; if (e.method != 0) ++enc; else ++plain; }
        I.log_line("  pack " + I.vfs.pack_path(i) + " v" + std::to_string(I.vfs.pack_major(i)) + "." + std::to_string(I.vfs.pack_minor(i)) +
                   " entries=" + std::to_string(es.size()) + " packed=" + std::to_string(pk) + " enc=" + std::to_string(enc) + " plain=" + std::to_string(plain));
    }
    // per-game external config (text encoding / font)
    bool cfg_ok = load_vgemu_config(gr, I.cfg);
    I.stats.cfg_loaded = cfg_ok;
    I.stats.cfg_has_encoding = I.cfg.text.has_encoding;
    I.stats.cfg_has_font = I.cfg.text.has_font_file;
    if (!cfg_ok) I.stats.cfg_error = I.cfg.error;
    if (I.cfg.text.has_font_file) {
        std::string fp, ferr;
        if (game_config_resolve_font(I.cfg, gr, fp, &ferr)) I.stats.font_path = fp;
        else I.log_line("font config: " + ferr);
    }
    // Chinese overlay dir: explicit set_overlay_dir > VGEMU_QLIE_OVERLAY > sibling "<root>_cn" / overlay_cn
    if (I.overlay_dir.empty()) {
        const char* env = std::getenv("VGEMU_QLIE_OVERLAY");
        if (env && *env) I.overlay_dir = env;
    }
    if (I.overlay_dir.empty()) {
        const std::string cands[] = {gr + "_cn", gr + "/overlay_cn", gr + "/GameData/overlay_cn"};
        for (const std::string& c : cands) {
            uint64_t s2 = 0;
            std::string want = c + "/scenario/root.s";
            if (file_size_utf8(want, s2)) { I.overlay_dir = c; break; }
        }
    }
    I.stats.overlay_dir = I.overlay_dir;
    if (!I.overlay_dir.empty()) I.log_line("overlay: " + I.overlay_dir);
    // scenario name list: packs + overlay
    std::vector<std::string> names = I.vfs.names();
    std::vector<std::string> all_names = names;
    if (!I.overlay_dir.empty()) {
        std::vector<std::string> ovn;
        Impl::walk_dir(I.overlay_dir, "", ovn, 0);
        for (const auto& n : ovn) {
            if (starts_with(n, "scenario/") && ends_with(n, ".s")) all_names.push_back(n);
        }
    }
    std::vector<std::string> scen;
    for (const std::string& n : all_names)
        if (starts_with(n, "scenario/") && ends_with(n, ".s")) scen.push_back(n);
    std::sort(scen.begin(), scen.end());
    scen.erase(std::unique(scen.begin(), scen.end()), scen.end());
    // linear text track (also feeds stats / fallback when the VM cannot start)
    int voice_lines = 0;
    for (const std::string& sn : scen) {
        std::string text, enc;
        bool ov = false;
        if (!I.script_text(sn, text, &enc, &ov)) {
            std::vector<uint8_t> raw;
            bool have = I.overlay_read(sn, raw) || I.vfs.read(sn, raw);
            if (have) { ++I.stats.script_files; ++I.stats.script_fail; I.log_line("script decode failed: " + sn); }
            continue;
        }
        ++I.stats.script_files;
        if (ov) ++I.stats.overlay_files;
        ++I.stats.script_ok;
        std::string el = lower_ascii(enc);
        if (I.cfg.text.has_encoding) ++I.stats.enc_cfg;
        else if (el.find("utf-16") != std::string::npos) ++I.stats.enc_utf16;
        else if (el.find("932") != std::string::npos || el.find("sjis") != std::string::npos) ++I.stats.enc_cp932;
        else if (el.find("utf-8") != std::string::npos) ++I.stats.enc_utf8;
        else if (el.find("gb") != std::string::npos) ++I.stats.enc_gbk;
        else ++I.stats.enc_other;
        qlie_parse_dialogues(sn, text, I.track, &voice_lines);
    }
    I.stats.dialogues = (int)I.track.size();
    for (const auto& d : I.track) if (!d.voice.empty()) ++I.stats.voices_linked;
    I.log_line("scenario: files=" + std::to_string(I.stats.script_files) + " ok=" + std::to_string(I.stats.script_ok) +
               " fail=" + std::to_string(I.stats.script_fail) + " overlay=" + std::to_string(I.stats.overlay_files) +
               " dialogues=" + std::to_string(I.stats.dialogues) +
               " voice_lines=" + std::to_string(voice_lines) + " voices_linked=" + std::to_string(I.stats.voices_linked));
    // VFS stats snapshot (after successful reads)
    I.stats.packs = I.vfs.pack_count();
    I.stats.entries = I.vfs.entry_count();
    {
        int packed = 0, enc = 0, plain = 0;
        for (int i = 0; i < I.vfs.pack_count(); ++i)
            for (const auto& e : I.vfs.pack_entries(i)) {
                if (lower_ascii(e.name).find("pack_keyfile") != std::string::npos) continue;
                if (e.packed) ++packed;
                if (e.method != 0) ++enc; else ++plain;
            }
        I.stats.entry_packed = packed; I.stats.entry_encrypted = enc; I.stats.entry_plain = plain;
    }
    I.stats.game_key = I.vfs.game_key_source();
    // ImoScript VM: scenario/root.s @@TOP (falls back to the linear track on failure)
    {
        I.vm.reset(new ImoMachine());
        I.vm->loader = [&I](const std::string& n, std::string& t) -> bool {
            std::string e;
            bool ov = false;
            return I.script_text(n, t, &e, &ov);
        };
        I.vm->on_cmd = [&I](const std::string& nm, const std::vector<std::string>& args) { I.on_vm_cmd(nm, args); };
        I.vm->reset_all();
        std::string verr2;
        if (I.vm->load_main("scenario/root.s", "@@TOP", &verr2)) {
            I.vm_mode = true;
            I.track.clear();
            I.track_index = 0;
            I.sync_vm_stats();
            I.stats.vm_mode = 1;
            I.log_line("vm: loaded scenario/root.s @@TOP (vm_mode=1)");
        } else {
            I.vm.reset();
            I.vm_mode = false;
            I.log_line("vm: fallback to linear text track (" + verr2 + ")");
        }
    }
    // title: build lazily in the first step() (so start() stays fast); pick layout stats now
    {
        std::string layout_name;
        const char* cands[] = {"script/title/layout.s", "script/title/layout_normal.s", "script/btitle/layout.s"};
        for (const char* c : cands) if (I.vfs.exists(c)) { layout_name = c; break; }
        if (layout_name.empty())
            for (const std::string& n : names)
                if (starts_with(n, "script/") && n.find("title/") != std::string::npos && ends_with(n, "layout.s")) { layout_name = n; break; }
        I.stats.title_layout = layout_name;
    }
    I.started = true;
    if (I.stats.script_ok == 0 && I.stats.script_files > 0) {
        I.last_err = "QLIE: no scenario script decoded (check key.fkey / exe game key)";
        if (err) *err = I.last_err;
        return false;
    }
    return true;
}

bool QlieEngine::step(Frame& frame, AudioChunk& audio) {
    Impl& I = *impl_;
    if (!I.started) return false;
    ++I.stats.frames;
    if (I.title_mode && I.overlay_menu_value == 0) {
        if (!I.title_ready) I.build_title();
        if ((I.skip_title || I.auto_click) && I.stats.frames >= 2) I.enter_story();
        if (I.title_mode) {
            if (I.surf.width != I.W || I.surf.height != I.H || I.title_backup.size() != (size_t)I.W * (size_t)I.H * 4)
                I.surf.reset(I.W, I.H);
            I.surf.rgba = I.title_backup;
            I.surf.to_frame(frame);
            return true;
        }
    }
    if (I.title_mode) {  // title + overlay menu open
        I.render_story(frame);
        return true;
    }
    if (I.auto_click && I.overlay_menu_value == 0) {
        if (++I.auto_timer >= 6) {
            I.auto_timer = 0;
            if (I.choice_mode) I.choose(0); else I.advance();
        }
    }
    I.render_story(frame);
    if (I.has_pending_audio) {
        audio = std::move(I.pending_audio);
        I.pending_audio = AudioChunk();
        I.has_pending_audio = false;
    }
    return true;
}

void QlieEngine::set_pointer(int x, int y) { impl_->update_pointer(x, y); }

void QlieEngine::input(int action, bool down) {
    Impl& I = *impl_;
    if (!I.started) return;
    if (action >= 0 && action < 16) {
        bool prev = I.prev_down[action];
        I.prev_down[action] = down;
        if (action == 8) return;  // fast-forward hold: handled via set_auto_click by the shell
        if (!down || prev) return;
    } else if (action != 0) {
        return;
    }
    if (action == 9) {
        static const int deltas[] = {0, 4, 8, 12, -4};
        static int idx9 = 0;
        idx9 = (idx9 + 1) % 5;
        I.font_delta = deltas[idx9];
        return;
    }
    if (action == 2 || action == 3) {  // up / down
        const int dir = (action == 3 ? 1 : -1);
        if (I.overlay_menu_value != 0) {
            if (I.menu_rects.empty()) I.rebuild_menu();
            int n = (int)I.menu_rects.size();
            if (n > 0) I.menu_sel = ((I.menu_sel + dir) % n + n) % n;
        } else if (I.choice_mode && I.vm) {
            int n = (int)I.vm->cur_choices.size();
            if (n > 0) I.choice_hover = ((I.choice_hover + dir) % n + n) % n;
        }
        return;
    }
    if (action == 1) {  // cancel / Esc
        I.handle_cancel();
        return;
    }
    if (action != 0) return;
    ++I.stats.clicks;
    if (I.overlay_menu_value != 0) { I.menu_click(I.pointer_x, I.pointer_y); return; }
    if (I.title_mode) {
        if (I.hit_title_button(I.pointer_x, I.pointer_y)) return;
        I.enter_story();
        return;
    }
    if (I.pointer_x >= I.W - 96 && I.pointer_x < I.W - 12 && I.pointer_y >= 8 && I.pointer_y < 48) { I.open_menu(1); return; }
    if (I.choice_mode && I.vm) { I.choose(I.choice_hover); return; }
    I.advance();
}

// ---------------------------------------------------------------- save slots (VGQL1 legacy / VGQL2)

bool QlieEngine::save_slot(int slot, std::string* err) { return impl_->save_slot_impl(slot, err); }
bool QlieEngine::load_slot(int slot, std::string* err) { return impl_->load_slot_impl(slot, err); }

REGISTER_ENGINE(QlieEngine, "qlie", "QLIE (Warmth/Ko-Ta)")

}  // namespace vgemu
