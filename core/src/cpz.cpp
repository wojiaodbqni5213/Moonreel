// VGEmu core — CPZ5 归档实现
// 算法与 tools/cpz_unpack.py / tools/cpz_fast.js 完全一致（已对 13 个包 25636 个文件验证）
#include "vgemu/cpz.h"

#include <algorithm>
#include <cstring>

#include "vgemu/fsutil.h"

namespace vgemu {
namespace {

inline uint32_t rotr(uint32_t x, int n) { n &= 31; return (x >> n) | (x << ((32 - n) & 31)); }
inline uint32_t rotl(uint32_t x, int n) { n &= 31; return (x << n) | (x >> ((32 - n) & 31)); }
inline uint8_t rotbyte_r(uint8_t x, int n) { n &= 7; return (uint8_t)((x >> n) | (x << ((8 - n) & 7))); }

inline uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
inline uint32_t rd32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
inline uint64_t rd64(const uint8_t* p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }
inline void wr32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

// ---------------- 常量 ----------------
const uint32_t kSecret[24] = {
    0xCD90F089, 0xE982B782, 0xA282AB88, 0xCD82718E, 0x52838A83, 0xA882AA82, 0x7592648E, 0xB582AB82,
    0xE182BF82, 0xDC82A282, 0x4281B782, 0x62838183, 0xA9824981, 0xA282ED82, 0xC682A282, 0xBE8CA982,
    0xC482C182, 0x968BE082, 0xC482B582, 0xB082A082, 0xA282C882, 0xBE82F182, 0xE782A982, 0x49819F82,
};
const uint32_t kDecoderFactor = 0x1A740235;
const uint32_t kEntryInitKey = 0x2547B39E;
const uint32_t kEntrySubKey = 0x5C29E87B;
const uint8_t kEntryTailKey = 0xCB;
const int kEntryKeyPos = 9;
const uint32_t kIndexSeed = 0x2A65CB4E;
const uint32_t kIndexAddend = 0x784C5962;
const uint8_t kIndexSub = 0x73;
const uint32_t kDirKeyAdd[4] = {0, 0x00112233, 0, 0x34258765};

// ---------------- CMVS 变体 MD5 (B) ----------------
const uint32_t kMd5K[64] = {
    0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
    0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
    0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
    0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
    0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
    0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
    0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
    0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
};
const int kMd5S[64] = {
    7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
    5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
    4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
    6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
};

void md5_compress(const uint32_t state[4], const uint32_t w[16], uint32_t out[4]) {
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t A = a, B = b, C = c, D = d;
    for (int i = 0; i < 64; ++i) {
        uint32_t f, g;
        if (i < 16) { f = (B & C) | (~B & D); g = (uint32_t)i; }
        else if (i < 32) { f = (D & B) | (~D & C); g = (uint32_t)((5 * i + 1) & 15); }
        else if (i < 48) { f = B ^ C ^ D; g = (uint32_t)((3 * i + 5) & 15); }
        else { f = C ^ (B | ~D); g = (uint32_t)((7 * i) & 15); }
        uint32_t t = f + A + kMd5K[i] + w[g];
        A = D; D = C; C = B;
        B = B + rotl(t, kMd5S[i]);
    }
    out[0] = a + A; out[1] = b + B; out[2] = c + C; out[3] = d + D;
}

void cmvs_md5_b(const uint32_t data4[4], uint32_t out[4]) {
    static const uint32_t init[4] = {0x53FE9B2C, 0xF2C93EA8, 0xEE81BA59, 0xA2C8973E};
    uint8_t block[64] = {0};
    for (int i = 0; i < 4; ++i) wr32(block + 4 * i, data4[i]);
    block[16] = 0x80;
    wr32(block + 56, 128);
    uint32_t w[16];
    for (int i = 0; i < 16; ++i) w[i] = rd32(block + 4 * i);
    uint32_t s[4];
    md5_compress(init, w, s);
    out[0] = s[1] ^ 0x49875325;
    out[1] = s[2] + 0x54F46D7D;
    out[2] = s[3] ^ 0xAD7948B7;
    out[3] = s[0] + 0x1D0638AD;
}

// ---------------- Decoder ----------------
struct Decoder {
    uint8_t table[256];
    void init(uint32_t key, uint32_t summand) {
        for (int i = 0; i < 256; ++i) table[i] = (uint8_t)i;
        for (int n = 0; n < 256; ++n) {
            int i0 = (key >> 16) & 0xFF, i1 = key & 0xFF;
            std::swap(table[i0], table[i1]);
            i0 = (key >> 8) & 0xFF; i1 = (key >> 24) & 0xFF;
            std::swap(table[i0], table[i1]);
            key = summand + kDecoderFactor * rotr(key, 2);
        }
    }
    void decode(uint8_t* data, int length, uint8_t key) const {
        for (int i = 0; i < length; ++i) data[i] = table[key ^ data[i]];
    }
};

void decrypt_index_stage1(uint8_t* data, size_t length, uint32_t key) {
    uint32_t sk[24];
    for (int i = 0; i < 24; ++i) sk[i] = kSecret[i] - key;
    int shift = (int)((((key >> 24) ^ (key >> 16) ^ (key >> 8) ^ key ^ 0xB) & 0xF) + 7);
    size_t n4 = length / 4;
    int i = 5;
    for (size_t n = 0; n < n4; ++n) {
        uint32_t v = rd32(data + n * 4);
        v = rotr((sk[i] ^ v) + kIndexAddend, shift) + 0x01010101;
        wr32(data + n * 4, v);
        i = (i + 1) % 24;
    }
    int m = (int)(length & 3);
    for (size_t n = 0; n < (length & 3); ++n) {
        size_t o = n4 * 4 + n;
        data[o] = (uint8_t)((data[o] ^ ((sk[i] >> (m * 4)) & 0xFF)) - kIndexSub);
        i = (i + 1) % 24;
        --m;
    }
}

void decrypt_index_directory(uint8_t* data, size_t length, const uint32_t key[4], uint32_t arc_key) {
    uint32_t seed = 0x76548AEF;
    size_t n4 = length / 4;
    int i = 0;
    for (size_t n = 0; n < n4; ++n) {
        uint32_t v = rd32(data + n * 4);
        v = rotl((v ^ key[n & 3]) - 0x4A91C262, 3) - seed;
        wr32(data + n * 4, v);
        seed = seed + (0x10FB562A ^ arc_key);
        ++i;
    }
    for (size_t n = 0; n < (length & 3); ++n) {
        size_t o = n4 * 4 + n;
        data[o] = (uint8_t)((data[o] ^ (key[i & 3] >> 6)) + 0x37);
        ++i;
    }
}

void decrypt_index_entry(uint8_t* data, size_t offset, size_t length, const uint32_t key[4], uint32_t seed, uint32_t arc_key) {
    size_t n4 = length / 4;
    int i = 0;
    for (size_t n = 0; n < n4; ++n) {
        uint8_t* p = data + offset + n * 4;
        uint32_t v = rd32(p);
        v = rotl((v ^ key[n & 3]) - seed, 2) + 0x37A19E8B;
        wr32(p, v);
        seed = seed - (0x139FA9B ^ arc_key);
        ++i;
    }
    for (size_t n = 0; n < (length & 3); ++n) {
        uint8_t* p = data + offset + n4 * 4 + n;
        *p = (uint8_t)((*p ^ (key[i & 3] >> 4)) + 5);
        ++i;
    }
}

// 条目解密（热循环）
void decrypt_entry(uint8_t* data, size_t len, const uint32_t md5[4], uint32_t seed, const uint8_t table[256]) {
    uint32_t sk[16];
    uint32_t key0 = md5[1] >> 2;
    uint8_t kb[64];
    for (int i = 0; i < 16; ++i) wr32(kb + i * 4, kSecret[i]);
    for (int i = 0; i < 64; ++i) kb[i] = (uint8_t)(key0 ^ table[kb[i]]);
    for (int i = 0; i < 16; ++i) sk[i] = rd32(kb + i * 4) ^ seed;

    int k = kEntryKeyPos;
    uint32_t key = kEntryInitKey;
    size_t n4 = len >> 2;
    uint8_t* p = data;
    for (size_t n = 0; n < n4; ++n, p += 4) {
        uint32_t v = rd32(p);
        uint32_t x = v ^ sk[(key >> 6) & 0xF] ^ (sk[k] >> 1);
        v = md5[key & 3] ^ (x - seed);
        wr32(p, v);
        k = (k + 1) & 0xF;
        key = key + seed + v;
    }
    for (size_t n = 0; n < (len & 3); ++n) {
        uint8_t* q = data + n4 * 4 + n;
        *q = table[*q ^ kEntryTailKey];
    }
}

// ---------------- 后处理：PS2A ----------------
void decrypt_ps2(uint8_t* data, size_t len) {
    uint32_t key = rd32(data + 12);
    int shift = (int)(((key >> 20) % 5) + 1);
    key = (key >> 24) + (key >> 3);
    for (size_t i = 0x30; i < len; ++i) {
        uint8_t b = (uint8_t)((key ^ ((data[i] - 0x7C) & 0xFF)) & 0xFF);
        data[i] = rotbyte_r(b, shift);
    }
}

bool unpack_lzss_ps2(const std::vector<uint8_t>& in, std::vector<uint8_t>& out) {
    if (in.size() < 0x30) return false;
    uint8_t frame[0x800] = {0};
    int frame_pos = 0x7DF;
    int32_t unpacked_size = (int32_t)rd32(in.data() + 0x28);
    size_t out_size = 0x30 + (size_t)(unpacked_size > 0 ? unpacked_size : 0);
    out.assign(out_size, 0);
    memcpy(out.data(), in.data(), std::min<size_t>(0x30, in.size()));
    size_t src = 0x30, dst = 0x30;
    uint32_t ctl = 1;
    while (dst < out_size && src < in.size()) {
        if (ctl == 1) { ctl = in[src] | 0x100; ++src; }
        if (ctl & 1) {
            if (src >= in.size()) break;
            uint8_t b = in[src++];
            out[dst++] = b;
            frame[frame_pos] = b;
            frame_pos = (frame_pos + 1) & 0x7FF;
        } else {
            if (src + 1 >= in.size()) break;
            uint8_t lo = in[src], hi = in[src + 1];
            src += 2;
            int offset = lo | ((hi & 0xE0) << 3);
            int count = (hi & 0x1F) + 2;
            for (int k = 0; k < count && dst < out_size; ++k) {
                uint8_t b = frame[(offset + k) & 0x7FF];
                out[dst++] = b;
                frame[frame_pos] = b;
                frame_pos = (frame_pos + 1) & 0x7FF;
            }
        }
        ctl >>= 1;
    }
    return true;
}

void decrypt_pb3(uint8_t* data, size_t len) {
    if (len < 0x34) return;
    uint8_t key1 = data[len - 3], key2 = data[len - 2];
    size_t src = len - 0x2F;
    for (size_t i = 8; i < 0x34; i += 2) {
        data[i] = (uint8_t)((data[i] ^ key1) - data[src]);
        ++src;
        data[i + 1] = (uint8_t)((data[i + 1] ^ key2) - data[src]);
        ++src;
    }
}

}  // namespace

// ---------------- CpzArchive ----------------
CpzArchive::~CpzArchive() { close(); }

void CpzArchive::close() {
    if (fp_) { fclose(fp_); fp_ = nullptr; }
    dirs_.clear();
    hdr_ = CpzHeader();
}

size_t CpzArchive::file_count() const {
    size_t n = 0;
    for (auto& d : dirs_) n += d.files.size();
    return n;
}

const CpzEntry* CpzArchive::find(const std::string& name, const std::string& dir) const {
    for (auto& d : dirs_) {
        if (!dir.empty() && d.name != dir) continue;
        for (auto& f : d.files)
            if (f.name == name) return &f;
    }
    return nullptr;
}

bool CpzArchive::open(const std::string& path, std::string* err) {
    close();
    fp_ = open_file_utf8(path, "rb");
    if (!fp_) { if (err) *err = "cannot open " + path; return false; }
    fseek(fp_, 0, SEEK_END);
    long file_len = ftell(fp_);
    fseek(fp_, 0, SEEK_SET);
    uint8_t hb[0x40];
    if (file_len < 0x40 || fread(hb, 1, 0x40, fp_) != 0x40) { if (err) *err = "short header"; close(); return false; }
    if (memcmp(hb, "CPZ5", 4) != 0 && memcmp(hb, "CPZ6", 4) != 0) { if (err) *err = "not CPZ"; close(); return false; }
    hdr_.version = hb[3] - '0';
    hdr_.dir_count = (-0x1C5AC27) ^ (uint32_t)(int32_t)rd32(hb + 4);
    hdr_.dir_entries_size = 0x37F298E7 ^ rd32(hb + 8);
    hdr_.file_entries_size = 0x7A6F3A2C ^ rd32(hb + 0x0C);
    hdr_.master_key = 0xAE7D39BF ^ rd32(hb + 0x30);
    hdr_.is_encrypted = 0xFB73A955 ^ rd32(hb + 0x34);
    hdr_.cmvs_md5[0] = 0x43DE7C19 ^ rd32(hb + 0x20);
    hdr_.cmvs_md5[1] = 0xCC65F415 ^ rd32(hb + 0x24);
    hdr_.cmvs_md5[2] = 0xD016A93C ^ rd32(hb + 0x28);
    hdr_.cmvs_md5[3] = 0x97A3BA9A ^ rd32(hb + 0x2C);
    uint32_t index_size = hdr_.dir_entries_size + hdr_.file_entries_size;
    std::vector<uint8_t> index(index_size);
    if (fread(index.data(), 1, index_size, fp_) != index_size) { if (err) *err = "short index"; close(); return false; }

    cmvs_md5_b(hdr_.cmvs_md5, cmvs_);
    uint32_t MK = hdr_.master_key;
    uint32_t dir_count = hdr_.dir_count, dir_size = hdr_.dir_entries_size, file_size = hdr_.file_entries_size;

    decrypt_index_stage1(index.data(), index.size(), MK ^ 0x3795B39A);
    Decoder dec;
    dec.init(MK, cmvs_[1]);
    dec.decode(index.data(), (int)dir_size, 0x3A);

    uint32_t key[4] = {
        cmvs_[0] ^ (MK + 0x76A3BF29),
        cmvs_[1] ^ MK,
        cmvs_[2] ^ (MK + 0x10000000),
        cmvs_[3] ^ MK,
    };
    decrypt_index_directory(index.data(), dir_size, key, 0);
    int32_t ds0 = (int32_t)rd32(index.data());
    if (ds0 < 0x11 || ds0 > 0x400) { if (err) *err = "index decrypt failed"; close(); return false; }
    dec.init(MK, cmvs_[2]);

    uint64_t base = 0x40 + index_size;
    size_t dir_offset = 0;
    for (uint32_t di = 0; di < dir_count; ++di) {
        if (dir_offset + 0x10 > dir_size) { if (err) *err = "bad dir offset"; close(); return false; }
        int32_t dsz = (int32_t)rd32(index.data() + dir_offset);
        int32_t file_count = (int32_t)rd32(index.data() + dir_offset + 4);
        int32_t ent_off = (int32_t)rd32(index.data() + dir_offset + 8);
        uint32_t dir_key = rd32(index.data() + dir_offset + 0xC);
        if (dsz <= 0 || dir_offset + dsz > dir_size) { if (err) *err = "bad dir size"; close(); return false; }
        // 目录名（Shift-JIS，按字节保存；本作目录名都是日文，保留原始字节）
        size_t name_end = dir_offset + 0x10;
        while (name_end < dir_offset + dsz && index[name_end] != 0) ++name_end;
        std::string dir_name((const char*)index.data() + dir_offset + 0x10, name_end - dir_offset - 0x10);

        int32_t nxt = (di + 1 == dir_count) ? (int32_t)file_size : (int32_t)rd32(index.data() + dir_offset + dsz + 8);
        int32_t cur_size = nxt - ent_off;
        size_t cur = dir_size + ent_off;
        if (cur_size <= 0 || cur + cur_size > index.size()) { if (err) *err = "bad entry range"; close(); return false; }
        dec.decode(index.data() + cur, cur_size, 0x7E);
        for (int j = 0; j < 4; ++j) key[j] = cmvs_[j] ^ (dir_key + kDirKeyAdd[j]);
        decrypt_index_entry(index.data(), cur, cur_size, key, kIndexSeed, 0);

        CpzDir cd;
        cd.name = dir_name;
        cd.key = dir_key;
        size_t c = cur;
        for (int32_t j = 0; j < file_count; ++j) {
            if (c + 0x18 > cur + cur_size) break;
            int32_t esize = (int32_t)rd32(index.data() + c);
            if (esize <= 0 || c + esize > cur + cur_size) break;
            size_t nend = c + 0x18;
            while (nend < c + esize && index[nend] != 0) ++nend;
            CpzEntry e;
            e.name.assign((const char*)index.data() + c + 0x18, nend - c - 0x18);
            e.dir = dir_name;
            e.offset = rd64(index.data() + c + 4) + base;
            e.size = rd32(index.data() + c + 0xC);
            e.checksum = rd32(index.data() + c + 0x10);
            e.ekey = rd32(index.data() + c + 0x14) + dir_key;
            cd.files.push_back(std::move(e));
            c += esize;
        }
        dirs_.push_back(std::move(cd));
        dir_offset += dsz;
    }
    if (hdr_.is_encrypted) {
        dec.init(cmvs_[3], MK);
        memcpy(entry_table_, dec.table, 256);
    } else {
        memcpy(entry_table_, dec.table, 256);
    }
    return true;
}

bool CpzArchive::extract(const CpzEntry& e, std::vector<uint8_t>& out) const {
    if (!fp_) return false;
    out.resize(e.size);
    if (fseek(fp_, (long)e.offset, SEEK_SET) != 0) return false;
    if (e.size && fread(out.data(), 1, e.size, fp_) != e.size) return false;
    uint32_t k = (((hdr_.master_key ^ e.ekey) + hdr_.dir_count) - kEntrySubKey);
    decrypt_entry(out.data(), out.size(), cmvs_, k, entry_table_);
    if (out.size() > 0x30 && memcmp(out.data(), "PS2A", 4) == 0) {
        decrypt_ps2(out.data(), out.size());
        std::vector<uint8_t> unpacked;
        if (!unpack_lzss_ps2(out, unpacked)) return false;
        out.swap(unpacked);
    } else if (out.size() > 0x40 && memcmp(out.data(), "PB3B", 4) == 0) {
        decrypt_pb3(out.data(), out.size());
    }
    return true;
}

bool CpzArchive::extract_by_name(const std::string& name, std::vector<uint8_t>& out) const {
    const CpzEntry* e = find(name);
    if (!e) return false;
    return extract(*e, out);
}

}  // namespace vgemu
