// VGEmu core — Artemis Engine PFS (PF6 / PF8) 归档读取实现
#include "vgemu/pfs.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>

#include "vgemu/fsutil.h"

namespace vgemu {

// ---------------------------------------------------------------------------
// SHA1（PF8 密钥 = SHA1(索引区)，20 字节）
// ---------------------------------------------------------------------------
void pfs_sha1(const uint8_t* data, size_t len, uint8_t out[20]) {
    uint32_t h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
    uint64_t bitlen = (uint64_t)len * 8;
    size_t total = ((len + 8) / 64 + 1) * 64;
    std::vector<uint8_t> buf(total, 0);
    if (len) std::memcpy(buf.data(), data, len);
    buf[len] = 0x80;
    for (int i = 0; i < 8; ++i) buf[total - 8 + i] = (uint8_t)(bitlen >> (56 - 8 * i));
    auto rol = [](uint32_t v, int n) { return (v << n) | (v >> (32 - n)); };
    for (size_t off = 0; off < total; off += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i) {
            const uint8_t* p = buf.data() + off + i * 4;
            w[i] = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
        }
        for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; ++i) {
            uint32_t f, k;
            if (i < 20) { f = (b & c) | ((~b) & d); k = 0x5A827999u; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1u; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6u; }
            uint32_t t = rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    for (int i = 0; i < 5; ++i) {
        out[i * 4] = (uint8_t)(h[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(h[i] >> 8);
        out[i * 4 + 3] = (uint8_t)h[i];
    }
}

static uint32_t rd32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static std::string normalize(const std::string& s) {
    std::string r;
    r.reserve(s.size());
    for (char ch : s) {
        if (ch == '\\') ch = '/';
        r.push_back((char)std::tolower((unsigned char)ch));
    }
    while (!r.empty() && (r.front() == '/' || r.front() == ':')) r.erase(r.begin());
    return r;
}

PfsArchive::~PfsArchive() { close(); }

void PfsArchive::close() {
    ok_ = false; pf8_ = false; index_size_ = 0;
    entries_.clear(); index_.clear(); path_.clear();
    std::memset(key_, 0, sizeof(key_));
}

bool PfsArchive::open(const std::string& path, std::string* err) {
    close();
    std::FILE* fp = open_file_utf8(path, "rb");
    if (!fp) { if (err) *err = "cannot open " + path; return false; }
    uint8_t head[11] = {};
    if (std::fread(head, 1, 11, fp) != 11) { std::fclose(fp); if (err) *err = "pfs: short header"; return false; }
    if (std::memcmp(head, "pf8", 3) != 0 && std::memcmp(head, "pf6", 3) != 0) {
        std::fclose(fp); if (err) *err = "pfs: not pf6/pf8"; return false;
    }
    pf8_ = std::memcmp(head, "pf8", 3) == 0;
    index_size_ = rd32(head + 3);
    uint32_t count = rd32(head + 7);
    if (index_size_ < 8 || index_size_ > (1u << 30) || count == 0 || count > (1u << 22)) {
        std::fclose(fp); if (err) *err = "pfs: bad index size/count"; return false;
    }
    std::vector<uint8_t> idx(index_size_);
    if (pf8_) {
        // SHA1(data[0x07 .. 0x07+index_size]) = head[7..11] + idx[0..index_size-4]
        std::memcpy(idx.data(), head + 7, 4);
    }
    if (std::fread(idx.data() + (pf8_ ? 4 : 0), 1, index_size_ - (pf8_ ? 4 : 0), fp) !=
        index_size_ - (pf8_ ? 4 : 0)) {
        std::fclose(fp); if (err) *err = "pfs: short index"; return false;
    }
    // PF6 的索引同样从 0x0B 开始；head[7..11] 不属于索引内容
    std::vector<uint8_t> ib;
    const uint8_t* base;
    if (!pf8_) {
        ib.assign(index_size_, 0);
        std::memcpy(ib.data(), head + 7, 4);
        // 上面已把 idx 当成索引读（PF6 时多读了 4 字节，重新对齐）
        std::fseek(fp, 11, SEEK_SET);
        if (std::fread(ib.data() + 4, 1, index_size_ - 4, fp) != index_size_ - 4) {
            std::fclose(fp); if (err) *err = "pfs: short index"; return false;
        }
        base = ib.data();
    } else {
        base = idx.data();
    }
    std::fclose(fp);

    if (pf8_) pfs_sha1(base, index_size_, key_);

    // entries 从索引区 +4 开始（0x0B），到 filesize 表之前
    size_t p = 4;
    const size_t lim = index_size_;
    for (uint32_t i = 0; i < count && p + 12 <= lim; ++i) {
        uint32_t n = rd32(base + p); p += 4;
        if (n == 0 || n > 1024 || p + n + 12 > lim) break;
        std::string raw((const char*)(base + p), n);
        while (!raw.empty() && raw.back() == '\0') raw.pop_back();
        p += n;
        p += 4;  // 4 zero bytes
        uint32_t off = rd32(base + p), sz = rd32(base + p + 4); p += 8;
        PfsEntry e;
        e.name = raw;
        e.norm = normalize(raw);
        e.offset = off;
        e.size = sz;
        std::string ln = e.norm;
        std::transform(ln.begin(), ln.end(), ln.begin(), [](unsigned char c) { return (char)std::tolower(c); });
        e.encrypted = pf8_ && !(ln.find("mp4") != std::string::npos || ln.find("flv") != std::string::npos);
        index_[e.norm] = entries_.size();
        entries_.push_back(std::move(e));
    }
    if (entries_.empty()) { if (err) *err = "pfs: no entries parsed"; close(); return false; }
    path_ = path;
    ok_ = true;
    return true;
}

std::string PfsArchive::key_hex() const {
    if (!pf8_) return {};
    static const char* hx = "0123456789abcdef";
    std::string s;
    for (int i = 0; i < 20; ++i) { s.push_back(hx[key_[i] >> 4]); s.push_back(hx[key_[i] & 15]); }
    return s;
}

const PfsEntry* PfsArchive::find(const std::string& name) const {
    auto it = index_.find(normalize(name));
    return it == index_.end() ? nullptr : &entries_[it->second];
}

bool PfsArchive::read_at(const PfsEntry& e, std::vector<uint8_t>& out, std::string* err) const {
    if (!ok_) { if (err) *err = "pfs: not open"; return false; }
    std::FILE* fp = open_file_utf8(path_, "rb");
    if (!fp) { if (err) *err = "pfs: cannot reopen"; return false; }
#ifdef _WIN32
    // MSVCRT 的 fseek 偏移是 32 位 long；3.4GB 归档后段必须走 64 位版本
    if (_fseeki64(fp, (__int64)e.offset, SEEK_SET) != 0) { std::fclose(fp); if (err) *err = "pfs: seek failed"; return false; }
#else
    if (std::fseek(fp, (long)e.offset, SEEK_SET) != 0) { std::fclose(fp); if (err) *err = "pfs: seek failed"; return false; }
#endif
    out.assign(e.size, 0);
    bool ok = e.size == 0 || std::fread(out.data(), 1, e.size, fp) == e.size;
    std::fclose(fp);
    if (!ok) { if (err) *err = "pfs: short read"; return false; }
    if (e.encrypted) {
        for (size_t i = 0; i < out.size(); ++i) out[i] ^= key_[i % 20];
    }
    return true;
}

bool PfsArchive::read(const std::string& name, std::vector<uint8_t>& out, std::string* err) const {
    const PfsEntry* e = find(name);
    if (!e) { if (err) *err = "pfs: entry not found: " + name; return false; }
    return read_at(*e, out, err);
}

}  // namespace vgemu
