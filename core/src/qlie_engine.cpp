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

    void log_line(const std::string& s) { log += s; log += "\n"; }

    // ---------------- title
    void build_title() {
        title_ready = true;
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
                } else {
                    ++stats.title_images_failed;
                    log_line("title: button image failed: " + o.name + " -> " + o.list_images[0].second + " " + derr);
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
                    else draws.push_back({std::move(im), o.x - im.width / 2, o.y - im.height / 2, false});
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
        surf.reset(W, H);
    }
    static std::string normalize_join(const std::string& dir, const std::string& name) {
        std::string n = name;
        for (char& c : n) if (c == '\\') c = '/';
        if (starts_with(n, "/")) return QlieVfs::normalize(n);
        return QlieVfs::normalize(dir + n);
    }

    // ---------------- story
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
    void enter_story() {
        title_mode = false;
        track_index = 0;
        ++stats.advances;
        log_line("title -> scenario (Start)");
        start_dialogue();
    }
    void advance() {
        if (title_mode) { enter_story(); return; }
        if (track_index + 1 < track.size()) { ++track_index; ++stats.advances; start_dialogue(); }
        else finished = true;
    }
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
    void render_story(Frame& frame) {
        if (surf.width != W || surf.height != H || surf.rgba.empty()) surf.reset(W, H);
        surf.clear(16, 18, 28, 255);
        for (int y = 0; y < H; ++y) {
            uint8_t v = (uint8_t)((y * 40) / std::max(1, H));
            surf.fill_rect(0, y, W, 1, (uint8_t)(16 + v), (uint8_t)(18 + v), (uint8_t)(28 + v / 2), 255);
        }
        const QlieDialogue* d = track.empty() ? nullptr : &track[std::min(track_index, track.size() - 1)];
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
        // top info bar
        SoftTextStyle is;
        is.size = std::max(13, W / 96);
        is.r = 225; is.g = 232; is.b = 244; is.a = 235;
        std::string info = "QLIE  " + (d ? d->file : std::string("-"));
        if (d && d->line_no) info += ":" + std::to_string(d->line_no);
        if (d && !d->voice.empty()) info += "  voice=" + d->voice;
        info += "  " + std::to_string(track.empty() ? 0 : track_index + 1) + "/" + std::to_string(track.size());
        int iw = soft_text_width(info, is.size) + 24;
        surf.fill_rect(12, 10, std::min(iw, W - 24), is.size + 14, 6, 8, 18, 170);
        draw_text_fb(surf, info, 24, 16, W - 48, is, 1);
        SoftTextStyle cs;
        cs.size = std::max(14, W / 90);
        cs.r = (uint8_t)((stats.frames / 20) % 2 ? 255 : 170);
        cs.g = (uint8_t)((stats.frames / 20) % 2 ? 226 : 150);
        cs.b = 120; cs.a = 255;
        std::string more = finished ? std::string("END") : std::string("\xE2\x96\xBC");
        draw_text_fb(surf, more, bx + bw - pad - soft_text_width(more, cs.size), by + box_h - cs.size - 14, 200, cs, 1);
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
const QlieDialogue* QlieEngine::current_dialogue() const {
    if (impl_->track.empty()) return nullptr;
    return &impl_->track[std::min(impl_->track_index, impl_->track.size() - 1)];
}
int QlieEngine::current_index() const { return (int)impl_->track_index; }
bool QlieEngine::in_title() const { return impl_->title_mode; }
bool QlieEngine::finished() const { return impl_->finished; }
std::string QlieEngine::last_error() const { return impl_->last_err; }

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
    I.W = 1280; I.H = 720; I.prev_down[0] = I.prev_down[1] = false;
    for (bool& b : I.prev_down) b = false;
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
    // scenario text track
    std::vector<std::string> names = I.vfs.names();
    std::vector<std::string> scen;
    for (const std::string& n : names)
        if (starts_with(n, "scenario/") && ends_with(n, ".s")) scen.push_back(n);
    std::sort(scen.begin(), scen.end());
    int voice_lines = 0;
    for (const std::string& sn : scen) {
        std::vector<uint8_t> raw;
        if (!I.vfs.read(sn, raw)) { ++I.stats.script_fail; continue; }
        ++I.stats.script_files;
        std::string text, enc;
        if (!qlie_decode_script(I.cfg, raw.data(), raw.size(), text, &enc)) {
            ++I.stats.script_fail;
            I.log_line("script decode failed: " + sn);
            continue;
        }
        ++I.stats.script_ok;
        std::string el = lower_ascii(enc);
        if (el.find("utf-16") != std::string::npos) ++I.stats.enc_utf16;
        else if (el.find("932") != std::string::npos || el.find("sjis") != std::string::npos) ++I.stats.enc_cp932;
        else if (el.find("utf-8") != std::string::npos) ++I.stats.enc_utf8;
        else if (el.find("gb") != std::string::npos) ++I.stats.enc_gbk;
        else ++I.stats.enc_other;
        qlie_parse_dialogues(sn, text, I.track, &voice_lines);
    }
    I.stats.dialogues = (int)I.track.size();
    for (const auto& d : I.track) if (!d.voice.empty()) ++I.stats.voices_linked;
    I.log_line("scenario: files=" + std::to_string(I.stats.script_files) + " ok=" + std::to_string(I.stats.script_ok) +
               " fail=" + std::to_string(I.stats.script_fail) + " dialogues=" + std::to_string(I.stats.dialogues) +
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
    if (I.title_mode) {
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
    if (I.auto_click) {
        if (++I.auto_timer >= 6) { I.auto_timer = 0; I.advance(); }
    }
    I.render_story(frame);
    if (I.has_pending_audio) {
        audio = std::move(I.pending_audio);
        I.pending_audio = AudioChunk();
        I.has_pending_audio = false;
    }
    return true;
}

void QlieEngine::set_pointer(int x, int y) { impl_->pointer_x = x; impl_->pointer_y = y; }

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
    if (action == 0) {
        ++I.stats.clicks;
        I.advance();
    } else if (action == 9) {
        static const int deltas[] = {0, 4, 8, 12, -4};
        static int idx9 = 0;
        idx9 = (idx9 + 1) % 5;
        I.font_delta = deltas[idx9];
    }
}

// ---------------------------------------------------------------- save slots (VGQL1)
namespace {
std::string qlie_save_dir() {
    const char* env = std::getenv("VGEMU_SAVEDIR");
    return (env && *env) ? std::string(env) : std::string();
}
std::string qlie_slot_path(int slot) {
    return qlie_save_dir() + "/qlie_slot" + std::to_string(slot) + ".sav";
}
}  // namespace

bool QlieEngine::save_slot(int slot, std::string* err) {
    Impl& I = *impl_;
    if (!I.started) { if (err) *err = "engine not started"; return false; }
    std::string dir = qlie_save_dir();
    if (dir.empty()) { if (err) *err = "VGEMU_SAVEDIR not set"; return false; }
    ensure_dir_utf8(dir);
    const QlieDialogue* d = I.track.empty() ? nullptr : &I.track[std::min(I.track_index, I.track.size() - 1)];
    std::string data = "VGQL1\n";
    data += "title=" + std::to_string(I.title_mode ? 1 : 0) + "\n";
    data += "index=" + std::to_string(I.track_index) + "\n";
    data += "total=" + std::to_string(I.track.size()) + "\n";
    data += "finished=" + std::to_string(I.finished ? 1 : 0) + "\n";
    if (d) {
        data += "file=" + d->file + "\n";
        data += "line=" + std::to_string(d->line_no) + "\n";
        std::string t = d->text;
        for (char& c : t) if (c == '\n') c = ' ';
        data += "text=" + t + "\n";
    }
    if (!write_file_utf8(qlie_slot_path(slot), data.data(), data.size())) { if (err) *err = "write failed"; return false; }
    ++I.stats.saves;
    return true;
}

bool QlieEngine::load_slot(int slot, std::string* err) {
    Impl& I = *impl_;
    if (!I.started) { if (err) *err = "engine not started"; return false; }
    std::vector<uint8_t> raw;
    if (!read_file_utf8(qlie_slot_path(slot), raw)) { if (err) *err = "save slot missing"; return false; }
    std::string s(raw.begin(), raw.end());
    if (!starts_with(s, "VGQL1\n")) { if (err) *err = "bad save magic"; return false; }
    auto field = [&](const std::string& key, std::string& out) -> bool {
        size_t p = s.find("\n" + key + "=");
        if (p == std::string::npos) return false;
        size_t a = p + 1 + key.size() + 1;
        size_t e = s.find('\n', a);
        out = s.substr(a, e == std::string::npos ? std::string::npos : e - a);
        return true;
    };
    std::string v;
    if (field("title", v)) I.title_mode = v == "1";
    field("index", v); int idx = std::atoi(v.c_str());
    if (field("finished", v)) I.finished = v == "1";
    if (I.title_mode) { I.track_index = 0; }
    else if (!I.track.empty()) {
        if (idx < 0) idx = 0;
        if ((size_t)idx >= I.track.size()) idx = (int)I.track.size() - 1;
        I.track_index = (size_t)idx;
        I.start_dialogue();
    }
    if (I.title_mode && !I.title_ready) I.build_title();
    ++I.stats.loads;
    return true;
}

REGISTER_ENGINE(QlieEngine, "qlie", "QLIE (Warmth/Ko-Ta)")

}  // namespace vgemu
