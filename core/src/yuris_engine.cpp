// VGEmu core — Yu-Ris (YS) engine implementation (R7-10).
//
// Attribution / license notes (see include/vgemu/yuris_engine.h):
//   Format behaviour ported from Yuris-rs (MIT OR Apache-2.0) and GARbro ArcYPF.cs (MIT).
//   All code below is a C++17 re-implementation; no GPL/AGPL/MPL source was used.
#include "vgemu/yuris_engine.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <unordered_map>
#include <utility>

#ifndef MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#endif
#include "../third_party/miniz.h"

#include "vgemu/fsutil.h"
#include "vgemu/jpeg.h"
#include "vgemu/overlay.h"
#include "vgemu/png.h"
#include "vgemu/pb3.h"

namespace vgemu {
namespace {

#ifdef _WIN32
#define Y_FSEEK _fseeki64
#define Y_FTELL _ftelli64
#else
#define Y_FSEEK fseeko
#define Y_FTELL ftello
#endif

// ------------------------------------------------------------------ little endian helpers
uint16_t le16(const uint8_t* p) { return (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8)); }
uint32_t le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
uint64_t le64(const uint8_t* p) { return (uint64_t)le32(p) | ((uint64_t)le32(p + 4) << 32); }

std::string lower_ascii(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}
std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}
// Logical key: '/' separators, ASCII lowercase, raw Shift-JIS bytes preserved otherwise.
std::string make_key(const std::string& raw_name) {
    std::string k = raw_name;
    for (char& c : k) {
        if (c == '\\') c = '/';
        else if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    }
    return k;
}
bool starts_with(const std::string& s, const char* p) { return s.rfind(p, 0) == 0; }
bool ends_with(const std::string& s, const std::string& suf) {
    return s.size() >= suf.size() && s.compare(s.size() - suf.size(), suf.size(), suf) == 0;
}
std::string basename_of(const std::string& path) {
    size_t p = path.find_last_of("/\\");
    return p == std::string::npos ? path : path.substr(p + 1);
}
std::string dirname_of(const std::string& path) {
    size_t p = path.find_last_of("/\\");
    return p == std::string::npos ? std::string() : path.substr(0, p);
}

// ------------------------------------------------------------------ checksums (YPF name hashes)
uint32_t adler32_bytes(const uint8_t* p, size_t n) {
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < n; ++i) {
        a = (a + p[i]) % 65521u;
        b = (b + a) % 65521u;
    }
    return (b << 16) | a;
}
uint32_t crc32_bytes(const uint8_t* p, size_t n) {
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < n; ++i) {
        crc ^= p[i];
        for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ (0xedb88320u & (uint32_t)(0 - (crc & 1u)));
    }
    return ~crc;
}
uint32_t murmur2_bytes(const uint8_t* p, size_t n) {
    const uint32_t M = 0x5bd1e995u;
    uint32_t h = (uint32_t)n;
    size_t words = n / 4;
    for (size_t i = 0; i < words; ++i) {
        uint32_t mixed = le32(p + i * 4) * M;
        h = (h * M) ^ ((mixed ^ (mixed >> 24)) * M);
    }
    size_t tail = n & 3;
    if (tail) {
        const uint8_t* t = p + words * 4;
        uint32_t v = 0;
        for (size_t i = 0; i < tail; ++i) v ^= (uint32_t)t[i] << (8 * i);
        h ^= v;
        h *= M;
    }
    h = (h ^ (h >> 13)) * M;
    return h ^ (h >> 15);
}
uint32_t name_hash(int kind, const uint8_t* p, size_t n) {
    if (kind == 0) return adler32_bytes(p, n);
    if (kind == 1) return crc32_bytes(p, n);
    return murmur2_bytes(p, n);
}

// YPF decrypted-name length swaps (GARbro SwapTable00 / Yuris-rs COMMON, EARLY, LATE).
const uint8_t kSwapCommon[] = {3, 72, 6, 53, 9, 11, 12, 16, 13, 19, 17, 25, 21, 27, 28, 30, 32, 35, 38, 41, 44, 47, 46, 50};
const uint8_t kSwapEarly[] = {9, 11, 12, 16, 13, 19, 17, 25, 21, 27, 28, 30, 32, 35, 38, 41, 44, 47, 46, 50};
const uint8_t kSwapLate[] = {3, 10, 6, 53, 9, 11, 12, 16, 13, 19, 17, 24, 20, 46, 21, 27, 28, 30, 32, 35, 38, 41, 44, 47};

uint8_t ypf_name_length(uint8_t enc_len, const uint8_t* swaps, int swap_bytes) {
    uint8_t len = (uint8_t)(~enc_len);
    for (int i = 0; i + 1 < swap_bytes; i += 2) {
        if (len == swaps[i]) return swaps[i + 1];
        if (len == swaps[i + 1]) return swaps[i];
    }
    return len;
}

struct YpfLayout {
    bool relative_index;  // field at +12 may be "index bytes after 0x20"
    int offset_width;     // 4 or 8
    const uint8_t* swaps;
    int swap_bytes;
    int hash;  // 0 adler32, 1 crc32, 2 murmur2
};

bool ypf_layouts(uint32_t version, std::vector<YpfLayout>& out) {
    out.clear();
    switch (version) {
        case 247: out.push_back({true, 4, kSwapEarly, (int)sizeof(kSwapEarly), 0}); return true;
        case 290: out.push_back({true, 4, kSwapCommon, (int)sizeof(kSwapCommon), 1}); return true;
        case 474: out.push_back({false, 4, kSwapCommon, (int)sizeof(kSwapCommon), 1}); return true;
        case 481:
        case 490: out.push_back({false, 8, kSwapCommon, (int)sizeof(kSwapCommon), 2}); return true;
        case 500:
            out.push_back({false, 4, kSwapCommon, (int)sizeof(kSwapCommon), 1});
            out.push_back({false, 8, kSwapLate, (int)sizeof(kSwapLate), 2});
            return true;
        default: return false;
    }
}

bool zlib_inflate_expected(const uint8_t* src, size_t n, size_t expected, std::vector<uint8_t>& out) {
    if (expected == 0) { out.clear(); return true; }
    if (expected > (size_t)512u * 1024u * 1024u) return false;
    out.assign(expected, 0);
    mz_ulong dst = (mz_ulong)expected;
    int rc = mz_uncompress(out.data(), &dst, src, (mz_ulong)n);
    if (rc != MZ_OK) {
        size_t heap_len = 0;
        void* heap = tinfl_decompress_mem_to_heap(src, n, &heap_len, TINFL_FLAG_PARSE_ZLIB_HEADER);
        if (!heap) return false;
        size_t c = std::min(heap_len, expected);
        std::memcpy(out.data(), heap, c);
        mz_free(heap);
        if (heap_len < expected) out.resize(heap_len);
        return c > 0 || expected == 0;
    }
    if (dst < expected) out.resize((size_t)dst);
    return true;
}

struct YpfEntry {
    std::string name;       // decoded raw name (Shift-JIS bytes)
    std::string key;        // normalized lowercase logical path
    uint32_t name_checksum = 0;
    uint8_t file_type = 0;
    bool compressed = false;
    uint32_t unpacked_size = 0;
    uint32_t packed_size = 0;
    uint64_t offset = 0;
    uint32_t checksum = 0;
};

struct YpfArchive {
    std::string label;  // "bn.ypf"
    std::string path;
    uint32_t version = 0;
    uint64_t file_size = 0;
    std::vector<YpfEntry> entries;
    std::FILE* fp = nullptr;
    int priority = 0;

    YpfArchive() = default;
    ~YpfArchive() { close(); }
    YpfArchive(const YpfArchive&) = delete;
    YpfArchive& operator=(const YpfArchive&) = delete;
    void close() {
        if (fp) { std::fclose(fp); fp = nullptr; }
    }

    bool open(const std::string& file_path, const std::string& display, int prio, std::vector<uint8_t>& index_storage,
              std::string* err) {
        label = display;
        path = file_path;
        priority = prio;
        fp = open_file_utf8(file_path, "rb");
        if (!fp) { if (err) *err = "cannot open " + display; return false; }
        Y_FSEEK(fp, 0, SEEK_END);
        file_size = (uint64_t)Y_FTELL(fp);
        Y_FSEEK(fp, 0, SEEK_SET);
        if (file_size < 32) { if (err) *err = "too small"; close(); return false; }
        uint8_t hdr[32];
        if (std::fread(hdr, 1, 32, fp) != 32 || std::memcmp(hdr, "YPF\0", 4) != 0) {
            if (err) *err = "not YPF";
            close();
            return false;
        }
        version = le32(hdr + 4);
        uint32_t count = le32(hdr + 8);
        uint32_t field = le32(hdr + 12);
        std::vector<YpfLayout> lays;
        if (!ypf_layouts(version, lays)) { if (err) *err = "unsupported version " + std::to_string(version); close(); return false; }
        if (count == 0 || count > 4000000u) { if (err) *err = "bad count"; close(); return false; }
        std::string last_err = "index parse failed";
        for (const auto& lay : lays) {
            std::vector<uint64_t> starts;
            if (lay.relative_index) { starts.push_back((uint64_t)field + 32); starts.push_back((uint64_t)field); }
            else starts.push_back((uint64_t)field);
            for (uint64_t dstart : starts) {
                if (dstart < 32 || dstart > file_size) continue;
                uint64_t idx_size = dstart - 32;
                if (idx_size > (64ull << 20)) { last_err = "index too large"; continue; }
                if ((uint64_t)count * (uint64_t)(20 + lay.offset_width) > idx_size) { last_err = "count exceeds index"; continue; }
                index_storage.assign((size_t)idx_size, 0);
                if (idx_size && (Y_FSEEK(fp, 32, SEEK_SET) != 0 || std::fread(index_storage.data(), 1, (size_t)idx_size, fp) != idx_size)) {
                    last_err = "index read failed"; continue;
                }
                const uint8_t* idx = index_storage.data();
                size_t n = index_storage.size(), p = 0;
                std::vector<YpfEntry> tmp;
                tmp.reserve(count);
                bool ok = true;
                for (uint32_t i = 0; i < count && ok; ++i) {
                    if (p + 5 > n) { ok = false; last_err = "truncated record"; break; }
                    uint32_t nchk = le32(idx + p); p += 4;
                    uint8_t enc = idx[p++];
                    uint8_t nl = ypf_name_length(enc, lay.swaps, lay.swap_bytes);
                    if (nl == 0 || p + nl + 2 + 8 + (size_t)lay.offset_width + 4 > n) { ok = false; last_err = "bad name length"; break; }
                    YpfEntry e;
                    e.name.assign((const char*)idx + p, nl); p += nl;
                    e.file_type = idx[p];
                    uint8_t flag = idx[p + 1]; p += 2;
                    if (flag > 1) { ok = false; last_err = "bad compression flag"; break; }
                    e.compressed = flag != 0;
                    e.unpacked_size = le32(idx + p); p += 4;
                    e.packed_size = le32(idx + p); p += 4;
                    e.offset = lay.offset_width == 4 ? (uint64_t)le32(idx + p) : le64(idx + p);
                    p += (size_t)lay.offset_width;
                    e.checksum = le32(idx + p); p += 4;
                    e.name_checksum = nchk;
                    if (e.offset < dstart || e.offset > file_size || (uint64_t)e.packed_size > file_size - e.offset) {
                        ok = false; last_err = "entry range outside archive"; break;
                    }
                    if (!e.compressed && e.unpacked_size != e.packed_size) { ok = false; last_err = "stored sizes differ"; break; }
                    tmp.push_back(std::move(e));
                }
                if (!ok) continue;
                if (p != n) { last_err = "trailing index bytes"; continue; }
                // Recover the filename XOR mask by matching stored name checksums.
                int found = 0;
                uint8_t mask = 0;
                std::vector<uint8_t> buf;
                for (int m = 0; m < 256 && found < 2; ++m) {
                    bool all = true;
                    for (const auto& e : tmp) {
                        buf.resize(e.name.size());
                        for (size_t k = 0; k < e.name.size(); ++k) buf[k] = (uint8_t)e.name[k] ^ (uint8_t)m;
                        if (name_hash(lay.hash, buf.data(), buf.size()) != e.name_checksum) { all = false; break; }
                    }
                    if (all) { ++found; mask = (uint8_t)m; }
                }
                if (found != 1) { last_err = "filename checksum mask not unique"; continue; }
                for (auto& e : tmp) {
                    for (char& c : e.name) c = (char)((uint8_t)c ^ mask);
                    e.key = make_key(e.name);
                }
                entries = std::move(tmp);
                return true;
            }
        }
        if (err) *err = last_err;
        close();
        return false;
    }

    bool read_entry(size_t index, std::vector<uint8_t>& out, std::string* err) const {
        if (index >= entries.size() || !fp) { if (err) *err = "bad entry index"; return false; }
        const YpfEntry& e = entries[index];
        std::vector<uint8_t> packed(e.packed_size);
        if (e.packed_size && (Y_FSEEK(fp, (int64_t)e.offset, SEEK_SET) != 0 ||
                              std::fread(packed.data(), 1, e.packed_size, fp) != e.packed_size)) {
            if (err) *err = "read failed for " + e.key;
            return false;
        }
        if (e.compressed) {
            std::string ierr;
            if (!zlib_inflate_expected(packed.data(), packed.size(), e.unpacked_size, out)) {
                if (err) *err = "zlib inflate failed for " + e.key;
                return false;
            }
            return true;
        }
        out = std::move(packed);
        return true;
    }
};

int archive_priority(const std::string& lower_name) {
    if (lower_name.find("upchs") != std::string::npos) return 1000;
    if (lower_name.find("chs") != std::string::npos || lower_name.find("_cn") != std::string::npos ||
        lower_name.find("patch") != std::string::npos)
        return 900;
    if (starts_with(lower_name, "update")) {
        int n = 0;
        for (char c : lower_name)
            if (c >= '0' && c <= '9') n = n * 10 + (c - '0');
        return 10 + std::min(n, 60) * 10;
    }
    return 0;
}

// ------------------------------------------------------------------ YSTB / companion tables
// R9: full instruction/argument model for the five documented profiles.
//   * split layout (474, 481, 500, 555): 32-byte header + separate command/argument/resource/line
//     sections, each XOR-ed with the same 4-byte repeating key restarted at the section start.
//   * interleaved layout (247, 290): u8 op, u8 argc, u32 line, then descriptors inline in the
//     command section; resource section follows; both XOR-ed with a restarted 4-byte key.
// Behaviour facts ported from Yuris-rs docs/formats/ybn.md (MIT OR Apache-2.0).
struct YstbArg {
    uint16_t id = 0;
    uint8_t type = 0, assign = 0;
    uint32_t size = 0, offset = 0;
};
struct YstbInstr {
    uint8_t op = 0, argc = 0;
    uint16_t extra = 0;  // split layout extra word
    uint32_t line = 0;
    uint32_t addr = 0;   // instruction index (split) / byte offset in command section (interleaved)
    std::vector<YstbArg> args;
};
struct YstbScript {
    bool parsed = false, key_ok = false, key_none = false, interleaved = false;
    uint32_t version = 0, key = 0;
    int instructions = 0, words = 0;
    std::string err;
    std::vector<uint8_t> res;
    std::vector<YstbInstr> instrs;
    std::vector<std::string> word_bytes;  // raw WORD slices (type 0, size > 0)
};

struct YscmTable {
    uint32_t version = 0;
    std::vector<std::string> names;
    std::vector<std::vector<std::string>> argnames;  // per command: argument names in descriptor-id order
};

bool parse_yscm(const std::vector<uint8_t>& d, YscmTable& out) {
    if (d.size() < 16 || std::memcmp(d.data(), "YSCM", 4) != 0) return false;
    out.version = le32(d.data() + 4);
    uint32_t count = le32(d.data() + 8);
    if (count > 4096) return false;
    size_t p = 16, n = d.size();
    out.names.clear();
    out.argnames.clear();
    out.names.reserve(count);
    out.argnames.reserve(count);
    auto cstr = [&](std::string& s) -> bool {
        size_t e = p;
        while (e < n && d[e] != 0) ++e;
        if (e >= n) return false;
        s.assign((const char*)d.data() + p, e - p);
        p = e + 1;
        return true;
    };
    for (uint32_t i = 0; i < count; ++i) {
        std::string nm;
        if (!cstr(nm) || p >= n) return false;
        out.names.push_back(nm);
        uint8_t ac = d[p++];
        std::vector<std::string> ans;
        for (uint8_t j = 0; j < ac; ++j) {
            std::string an;
            if (!cstr(an) || p + 2 > n) return false;
            ans.push_back(an);
            p += 2;
        }
        out.argnames.push_back(std::move(ans));
    }
    return !out.names.empty();
}

void xor4(std::vector<uint8_t>& s, uint32_t key) {
    uint8_t km[4] = {(uint8_t)key, (uint8_t)(key >> 8), (uint8_t)(key >> 16), (uint8_t)(key >> 24)};
    for (size_t i = 0; i < s.size(); ++i) s[i] ^= km[i & 3];
}

// Split layout: 474, 481, 500, 555 (and any build whose 32-byte header satisfies the invariants).
YstbScript parse_ystb_split(const std::vector<uint8_t>& d, const YscmTable& cmds) {
    YstbScript r;
    if (d.size() < 32 || std::memcmp(d.data(), "YSTB", 4) != 0) { r.err = "no YSTB header"; return r; }
    r.version = le32(d.data() + 4);
    uint32_t n_cmds = le32(d.data() + 8);
    uint32_t cmds_size = le32(d.data() + 12);
    uint32_t args_size = le32(d.data() + 16);
    uint32_t res_size = le32(d.data() + 20);
    uint32_t lnos_size = le32(d.data() + 24);
    if (n_cmds > 4000000u || cmds_size != n_cmds * 4 || lnos_size != n_cmds * 4 || args_size % 12 != 0) {
        r.err = "split header invariant failed";
        return r;
    }
    uint64_t total = 32ull + cmds_size + (uint64_t)args_size + res_size + lnos_size;
    if (total > d.size()) { r.err = "sections exceed file"; return r; }
    r.instructions = (int)n_cmds;
    if (args_size == 0) {
        r.key_none = true;
        r.parsed = true;  // instruction count known; opcode stream stays encrypted without bundle key
        return r;
    }
    size_t s_cmd = 32, s_arg = s_cmd + cmds_size, s_res = s_arg + args_size, s_lno = s_res + res_size;
    std::vector<uint8_t> sec_cmd(d.begin() + s_cmd, d.begin() + s_cmd + cmds_size);
    std::vector<uint8_t> sec_arg(d.begin() + s_arg, d.begin() + s_arg + args_size);
    std::vector<uint8_t> sec_res(d.begin() + s_res, d.begin() + s_res + res_size);
    std::vector<uint8_t> sec_lno(d.begin() + s_lno, d.begin() + s_lno + lnos_size);
    // First descriptor's resource offset is zero before XOR -> encrypted dword at +8 gives the key.
    uint32_t key = le32(sec_arg.data() + 8);
    uint8_t count_mask = (uint8_t)(key >> 8);
    uint64_t arg_sum = 0;
    for (uint32_t i = 0; i < n_cmds; ++i) arg_sum += (uint64_t)(sec_cmd[i * 4 + 1] ^ count_mask);
    if (arg_sum * 12ull != args_size) { r.err = "derived XOR key does not match argument counts"; return r; }
    xor4(sec_cmd, key);
    xor4(sec_arg, key);
    xor4(sec_res, key);
    xor4(sec_lno, key);
    r.key = key;
    r.key_ok = true;
    r.res = std::move(sec_res);
    r.instrs.reserve(n_cmds);
    size_t di = 0;
    for (uint32_t i = 0; i < n_cmds; ++i) {
        YstbInstr in;
        in.op = sec_cmd[i * 4];
        in.argc = sec_cmd[i * 4 + 1];
        in.extra = le16(sec_cmd.data() + i * 4 + 2);
        in.line = le32(sec_lno.data() + i * 4);
        in.addr = i;
        std::string cname = in.op < cmds.names.size() ? cmds.names[in.op] : std::string();
        in.args.reserve(in.argc);
        for (uint8_t j = 0; j < in.argc; ++j) {
            if (di >= args_size / 12) { r.err = "argument descriptors underrun"; r.parsed = false; return r; }
            YstbArg a;
            a.id = le16(sec_arg.data() + di * 12);
            a.type = sec_arg[di * 12 + 2];
            a.assign = sec_arg[di * 12 + 3];
            a.size = le32(sec_arg.data() + di * 12 + 4);
            a.offset = le32(sec_arg.data() + di * 12 + 8);
            ++di;
            if (cname == "WORD" && a.type == 0 && (uint64_t)a.offset + a.size <= r.res.size()) {
                r.word_bytes.emplace_back((const char*)r.res.data() + a.offset, a.size);
                ++r.words;
            }
            in.args.push_back(a);
        }
        r.instrs.push_back(std::move(in));
    }
    r.parsed = true;
    return r;
}

// Interleaved layout: 247 / 290. Header words at +8/+12/+16 = command section bytes, resource
// section bytes, absolute resource offset (32 + command section bytes).
// Each command: u8 opcode, u8 argc, u32 line, then descriptors inline. Regular descriptor: 12
// bytes (u16 id, u8 type, u8 assign, u32 size, u32 offset). RETURNCODE descriptor: u16 id, u8
// type, u8 assign (+ one u32 word in 290). XOR mask restarts at lane 0 for each of the two
// sections; the key is recovered from the first regular descriptor's zero resource offset
// (byte 14 of the command section) and validated against the command table and section layout.
YstbScript parse_ystb_interleaved(const std::vector<uint8_t>& d, const YscmTable& cmds, bool have_key,
                                  uint32_t hint_key) {
    YstbScript r;
    r.interleaved = true;
    if (d.size() < 32 || std::memcmp(d.data(), "YSTB", 4) != 0) { r.err = "no YSTB header"; return r; }
    r.version = le32(d.data() + 4);
    uint32_t cmd_len = le32(d.data() + 8);
    uint32_t res_len = le32(d.data() + 12);
    uint32_t res_abs = le32(d.data() + 16);
    if (cmd_len < 8 || cmd_len > 64u * 1024u * 1024u || res_len > 512u * 1024u * 1024u) { r.err = "bad interleaved sizes"; return r; }
    if (res_abs < 32 + cmd_len || (uint64_t)res_abs + res_len > d.size()) { r.err = "interleaved sections out of range"; return r; }
    std::vector<uint8_t> sec_cmd(d.begin() + 32, d.begin() + 32 + cmd_len);
    std::vector<uint8_t> sec_res(d.begin() + res_abs, d.begin() + res_abs + res_len);
    // Locate RETURNCODE index in the command table (special descriptor width).
    int rc_op = -1;
    for (size_t i = 0; i < cmds.names.size(); ++i)
        if (cmds.names[i] == "RETURNCODE") { rc_op = (int)i; break; }
    const size_t rc_desc = r.version >= 290 ? 8 : 4;
    auto try_key = [&](uint32_t key, std::vector<YstbInstr>* out) -> bool {
        std::vector<uint8_t> c = sec_cmd;
        xor4(c, key);
        size_t p = 0, n = c.size();
        std::vector<YstbInstr> tmp;
        while (p < n) {
            if (p + 6 > n) return false;
            YstbInstr in;
            in.op = c[p];
            in.argc = c[p + 1];
            in.line = le32(c.data() + p + 2);
            in.addr = (uint32_t)p;
            if (!cmds.names.empty() && in.op >= cmds.names.size()) return false;
            p += 6;
            bool is_rc = ((int)in.op == rc_op);
            for (uint8_t j = 0; j < in.argc; ++j) {
                YstbArg a;
                if (is_rc) {
                    if (p + rc_desc > n) return false;
                    a.id = le16(c.data() + p);
                    a.type = c[p + 2];
                    a.assign = c[p + 3];
                    if (rc_desc >= 8) { a.size = 0; a.offset = le32(c.data() + p + 4); }
                    p += rc_desc;
                } else {
                    if (p + 12 > n) return false;
                    a.id = le16(c.data() + p);
                    a.type = c[p + 2];
                    a.assign = c[p + 3];
                    a.size = le32(c.data() + p + 4);
                    a.offset = le32(c.data() + p + 8);
                    p += 12;
                }
                in.args.push_back(a);
            }
            tmp.push_back(std::move(in));
        }
        if (p != n || tmp.empty()) return false;
        // Validate resource ranges after decrypting the resource section with the same key.
        std::vector<uint8_t> rs = sec_res;
        xor4(rs, key);
        for (const auto& in : tmp) {
            const std::string cn = in.op < cmds.names.size() ? cmds.names[in.op] : std::string();
            const bool branch_like = (cn == "IF" || cn == "ELSE" || cn == "LOOP");
            for (const auto& a : in.args) {
                if (a.type == 0 && ((int)in.op == rc_op || branch_like)) continue;
                if (a.size == 0) continue;
                if ((uint64_t)a.offset + a.size > rs.size()) return false;
                if (cn == "WORD" && a.type == 0) {
                    r.word_bytes.emplace_back((const char*)rs.data() + a.offset, a.size);
                }
            }
        }
        r.res = std::move(rs);
        if (out) *out = std::move(tmp);
        return true;
    };
    uint32_t key = 0;
    bool ok = false;
    if (have_key) {
        ok = try_key(hint_key, &r.instrs);
        key = hint_key;
    }
    if (!ok) {
        // Candidate: encrypted first-descriptor resource offset (zero before XOR) sits at byte 14,
        // i.e. XOR lane 2; rotating the four bytes into section order (16-bit rotate) recovers the key.
        uint32_t cands[2] = {0, 0};
        int nc = 0;
        if (cmd_len >= 18) {
            uint32_t raw = le32(sec_cmd.data() + 14);
            cands[nc++] = (raw >> 16) | (raw << 16);
            cands[nc++] = raw;
        }
        for (int i = 0; i < nc && !ok; ++i) {
            if (try_key(cands[i], &r.instrs)) { ok = true; key = cands[i]; }
        }
    }
    if (!ok) { r.err = "interleaved XOR key recovery failed"; r.instrs.clear(); r.word_bytes.clear(); return r; }
    r.key = key;
    r.key_ok = true;
    r.instructions = (int)r.instrs.size();
    r.words = (int)r.word_bytes.size();
    r.parsed = true;
    return r;
}

YstbScript parse_ystb_auto(const std::vector<uint8_t>& d, const YscmTable& cmds) {
    if (d.size() < 32 || std::memcmp(d.data(), "YSTB", 4) != 0) {
        YstbScript r;
        r.err = "no YSTB header";
        return r;
    }
    uint32_t ver = le32(d.data() + 4);
    // Split profile: header invariants hold (cmds = 4*n, lines = 4*n, args multiple of 12).
    uint32_t n = le32(d.data() + 8), csize = le32(d.data() + 12), asize = le32(d.data() + 16),
             rsize = le32(d.data() + 20), lsize = le32(d.data() + 24);
    bool split_inv = (n <= 4000000u && csize == n * 4 && lsize == n * 4 && asize % 12 == 0 &&
                      32ull + csize + asize + rsize + lsize <= d.size());
    if (ver == 247 || ver == 290) {
        if (!split_inv) return parse_ystb_interleaved(d, cmds, false, 0);
    }
    if (split_inv) return parse_ystb_split(d, cmds);
    return parse_ystb_interleaved(d, cmds, false, 0);
}

// Expression tokens: opcode byte + u16 payload length + payload bytes (Yuris-rs ybn.md).
struct YExprTok {
    char op = 0;
    const uint8_t* data = nullptr;
    uint16_t len = 0;
};

bool ystb_decode_expr(const uint8_t* p, size_t n, std::vector<YExprTok>* out) {
    static const char* kEmpty = "!%&*+,-/<>=AOARSZ^is|";
    static const char* kInts = "BWIL";
    size_t pos = 0;
    if (out) out->clear();
    if (n == 0) return false;
    while (pos < n) {
        if (pos + 3 > n) return false;
        char op = (char)p[pos];
        uint16_t len = le16(p + pos + 1);
        if (pos + 3 + len > n) return false;
        const uint8_t* payload = p + pos + 3;
        bool known = false;
        if (std::strchr(kInts, op)) {
            size_t want = op == 'B' ? 1 : op == 'W' ? 2 : op == 'I' ? 4 : 8;
            known = (len == want);
        } else if (op == 'F') {
            known = (len == 8);
        } else if (op == 'M') {
            known = (len >= 2 && (payload[0] == '"' || payload[0] == '\'') && payload[len - 1] == payload[0]);
        } else if (op == 'H' || op == 'V' || op == 'v') {
            known = (len == 3);
        } else if (op == ')') {
            known = (len == 1 && payload[0] == 0);
        } else if (op && std::strchr(kEmpty, op)) {
            known = (len == 0);
        }
        if (!known) return false;
        if (out) out->push_back({op, payload, len});
        pos += 3 + len;
    }
    return true;
}

// Constant evaluator for single-token arguments: returns 0 non-const, 1 int, 2 float, 3 string.
struct YConst {
    int kind = 0;
    int64_t i = 0;
    double f = 0;
    std::string s;
};

YConst ystb_arg_const(const uint8_t* p, size_t n) {
    YConst c;
    if (!p || n < 4) return c;
    char op = (char)p[0];
    uint16_t len = le16(p + 1);
    if ((size_t)len + 3 != n) return c;
    const uint8_t* pl = p + 3;
    switch (op) {
        case 'B': if (len < 1) return c; c.kind = 1; c.i = (int8_t)pl[0]; break;
        case 'W': if (len < 2) return c; c.kind = 1; c.i = (int16_t)le16(pl); break;
        case 'I': if (len < 4) return c; c.kind = 1; c.i = (int32_t)le32(pl); break;
        case 'L': if (len < 8) return c; c.kind = 1; c.i = (int64_t)le64(pl); break;
        case 'F': {
            if (len < 8) return c;
            uint64_t bits = le64(pl);
            double d;
            std::memcpy(&d, &bits, 8);
            c.kind = 2;
            c.f = d;
            break;
        }
        case 'M':
            if (len >= 2 && (pl[0] == '"' || pl[0] == '\'') && pl[len - 1] == pl[0]) {
                c.kind = 3;
                c.s.assign((const char*)pl + 1, len - 2);
            }
            break;
        default: break;
    }
    return c;
}

bool parse_yscf(const std::vector<uint8_t>& d, int& width, int& height, std::string& caption, uint32_t& version) {
    if (d.size() < 32 || std::memcmp(d.data(), "YSCF", 4) != 0) return false;
    version = le32(d.data() + 4);
    width = (int)le32(d.data() + 16);
    height = (int)le32(d.data() + 20);
    caption.clear();
    for (size_t off : {(size_t)76, (size_t)64}) {
        if (off + 2 <= d.size()) {
            uint16_t len = le16(d.data() + off);
            if (len > 0 && off + 2 + len <= d.size()) {
                caption.assign((const char*)d.data() + off + 2, len);
                break;
            }
        }
    }
    return width > 0 && height > 0 && width <= 8192 && height <= 8192;
}

int parse_yslb_count(const std::vector<uint8_t>& d) {
    if (d.size() < 12 || std::memcmp(d.data(), "YSLB", 4) != 0) return 0;
    uint32_t count = le32(d.data() + 8);
    if (count > 5000000u) return 0;
    return (int)count;
}

struct YstlEntry {
    uint32_t id = 0;
    std::string path;
    uint32_t texts = 0;
};
std::vector<YstlEntry> parse_ystl(const std::vector<uint8_t>& d) {
    std::vector<YstlEntry> out;
    if (d.size() < 12 || std::memcmp(d.data(), "YSTL", 4) != 0) return out;
    uint32_t count = le32(d.data() + 8);
    size_t p = 12, n = d.size();
    if (count > 1000000u) return out;
    for (uint32_t i = 0; i < count; ++i) {
        if (p + 8 > n) break;
        YstlEntry e;
        e.id = le32(d.data() + p); p += 4;
        uint32_t plen = le32(d.data() + p); p += 4;
        if (p + plen + 8 + 12 > n) break;
        e.path.assign((const char*)d.data() + p, plen); p += plen + 8;
        p += 8;  // two counts (vars, labels)
        e.texts = le32(d.data() + p); p += 4;
        out.push_back(std::move(e));
    }
    return out;
}

int parse_yser_count(const std::vector<uint8_t>& d) {
    if (d.size() < 12 || std::memcmp(d.data(), "YSER", 4) != 0) return 0;
    uint32_t count = le32(d.data() + 8);
    return count > 1000000u ? 0 : (int)count;
}

}  // namespace

// ------------------------------------------------------------------ YSMV
bool yuris_ymv_parse(const uint8_t* data, size_t size, YurisYmvInfo& out) {
    out = YurisYmvInfo();
    if (!data || size < 32 || std::memcmp(data, "YSMV", 4) != 0) return false;
    int32_t count = (int32_t)le32(data + 8);
    if (count <= 0 || count > 1000000) return false;
    uint64_t table_end = 32ull + (uint64_t)count * 12ull;
    if (table_end > size) return false;
    int alpha_mode = (int)le32(data + 12);
    out.frames = count;
    out.width = (int)le32(data + 16);
    out.height = (int)le32(data + 20);
    out.fps = (int)le32(data + 24);
    out.alpha_mode = alpha_mode;
    if (out.width <= 0 || out.height <= 0 || out.width > 16384 || out.height > 16384) return false;
    for (int i = 0; i < count; ++i) {
        uint32_t off = le32(data + 32 + (size_t)i * 4);
        uint32_t color = le32(data + 32 + (size_t)(count + i) * 4);
        uint32_t alpha = le32(data + 32 + (size_t)(count * 2 + i) * 4);
        if (color < 2 || (alpha_mode != 0 && alpha < 2)) return false;
        if ((uint64_t)off < table_end || (uint64_t)off + color + alpha > size) return false;
    }
    out.valid = true;
    return true;
}

bool yuris_ymv_frame_planes(const uint8_t* data, size_t size, int index, std::vector<uint8_t>& color,
                            std::vector<uint8_t>& alpha) {
    YurisYmvInfo info;
    if (!yuris_ymv_parse(data, size, info) || index < 0 || index >= info.frames) return false;
    uint32_t off = le32(data + 32 + (size_t)index * 4);
    uint32_t clen = le32(data + 32 + (size_t)(info.frames + index) * 4);
    uint32_t alen = le32(data + 32 + (size_t)(info.frames * 2 + index) * 4);
    color.assign(data + off, data + off + clen);
    for (size_t i = 0; i < color.size(); ++i) color[i] ^= (uint8_t)(0x10 + (i & 15));
    alpha.clear();
    if (info.alpha_mode != 0) {
        alpha.assign(data + off + clen, data + off + clen + alen);
        for (size_t i = 0; i < alpha.size(); ++i) alpha[i] ^= (uint8_t)(0x10 + (i & 15));
    }
    return true;
}

int yuris_ystb_layout(const uint8_t* data, size_t size) {
    if (!data || size < 32 || std::memcmp(data, "YSTB", 4) != 0) return 0;
    uint32_t ver = le32(data + 4);
    uint32_t n = le32(data + 8), cs = le32(data + 12), as = le32(data + 16), rs = le32(data + 20),
             ls = le32(data + 24);
    bool split = (n <= 4000000u && cs == n * 4 && ls == n * 4 && as % 12 == 0 &&
                  32ull + cs + as + rs + ls <= size);
    if (ver == 247 || ver == 290) {
        if (!split) return (le32(data + 16) >= 32 && le32(data + 8) >= 8) ? 2 : 0;
    }
    return split ? 1 : 2;
}

bool yuris_ystb_inspect(const uint8_t* data, size_t size, const uint8_t* yscm_data, size_t yscm_size,
                        YurisYstbInfo& out) {
    out = YurisYstbInfo();
    if (!data || size < 32) { out.err = "empty input"; return false; }
    YscmTable cmds;
    if (yscm_data && yscm_size) {
        std::vector<uint8_t> yd(yscm_data, yscm_data + yscm_size);
        parse_yscm(yd, cmds);
    }
    std::vector<uint8_t> d(data, data + size);
    YstbScript r = parse_ystb_auto(d, cmds);
    out.layout = r.interleaved ? 2 : 1;
    out.version = r.version;
    out.key = r.key;
    out.instructions = r.instructions;
    out.words = r.words;
    out.key_ok = r.key_ok;
    out.key_none = r.key_none;
    out.parsed = r.parsed;
    out.err = r.err;
    if (out.parsed && !r.word_bytes.empty()) out.first_word = r.word_bytes.front();
    if (r.parsed && r.key_ok) {
        for (const auto& in : r.instrs) {
            std::string cname = in.op < cmds.names.size() ? cmds.names[in.op] : std::string();
            if (cname == "WORD" || cname == "RETURNCODE") continue;
            const bool branch_like = (cname == "IF" || cname == "ELSE" || cname == "LOOP");
            for (const auto& a : in.args) {
                if (branch_like && a.type == 0) continue;
                if (a.size == 0 || (uint64_t)a.offset + a.size > r.res.size()) continue;
                if (ystb_decode_expr(r.res.data() + a.offset, a.size, nullptr)) ++out.expr_ok;
                else ++out.expr_bad;
            }
        }
    }
    return out.parsed;
}

bool yuris_ymv_decode_frame(const uint8_t* data, size_t size, int index, Image& out, std::string* err) {
    out = Image();
    if (!data || size > (64u << 20)) { if (err) *err = "ymv input too large or empty"; return false; }
    YurisYmvInfo info;
    if (!yuris_ymv_parse(data, size, info)) { if (err) *err = "bad YSMV container"; return false; }
    if (index < 0 || index >= info.frames) { if (err) *err = "ymv frame index out of range"; return false; }
    if (info.width <= 0 || info.height <= 0 || info.width > 8192 || info.height > 8192 ||
        (int64_t)info.width * info.height > 16ll * 1024 * 1024) {
        if (err) *err = "ymv dimensions rejected";
        return false;
    }
    std::vector<uint8_t> color, alpha;
    if (!yuris_ymv_frame_planes(data, size, index, color, alpha) || color.empty()) {
        if (err) *err = "ymv plane extraction failed";
        return false;
    }
    Image col;
    std::string derr;
    if (!jpeg_decode(color.data(), color.size(), col, &derr) || col.width <= 0 || col.height <= 0 ||
        col.bgra.size() < (size_t)col.width * (size_t)col.height * 4) {
        if (err) *err = "ymv color jpeg decode failed: " + derr;
        return false;
    }
    if (col.width > 8192 || col.height > 8192 || (int64_t)col.width * col.height > 16ll * 1024 * 1024) {
        if (err) *err = "ymv decoded dimensions rejected";
        return false;
    }
    const size_t npix = (size_t)col.width * (size_t)col.height;
    if (info.alpha_mode != 0) {
        if (alpha.empty()) { if (err) *err = "ymv alpha plane missing"; return false; }
        Image am;
        std::string aerr;
        if (!jpeg_decode(alpha.data(), alpha.size(), am, &aerr) || am.width != col.width || am.height != col.height ||
            am.bgra.size() < npix * 4) {
            if (err) *err = "ymv alpha jpeg decode failed or size mismatch: " + aerr;
            return false;
        }
        for (size_t i = 0; i < npix; ++i) {
            const uint8_t* q = am.bgra.data() + i * 4;
            // The mask must be a one-component (grayscale) JPEG: libjpeg-style expansion copies
            // the gray value to R, G and B equally. Reject colour masks.
            if (q[0] != q[1] || q[1] != q[2]) { if (err) *err = "ymv alpha plane is not grayscale"; return false; }
            col.bgra[i * 4 + 3] = q[1];
        }
    } else {
        for (size_t i = 0; i < npix; ++i) col.bgra[i * 4 + 3] = 255;
    }
    col.has_alpha = (info.alpha_mode != 0);
    out = std::move(col);
    return true;
}

// ------------------------------------------------------------------ engine internals
struct ScriptEvent {
    enum Type { Dialogue, Goto, End } type = Dialogue;
    std::string text, alt, bg, bgm, speaker, target, file;
    int line_no = 0;
};

struct ScriptFile {
    std::string key;
    std::string rel;
    std::vector<ScriptEvent> events;
    std::map<std::string, size_t> labels;  // UPPER(label) -> event index
};

struct OverlayRef {
    int arc = -1;
    size_t idx = 0;
    std::string layer;
    std::string key;
    std::string raw_name;
    uint8_t file_type = 0;
};

struct YurisEngine::Impl {
    GameSource src;
    VgemuConfig cfg;
    std::string err, log;
    std::vector<std::unique_ptr<YpfArchive>> archives;
    std::map<std::string, OverlayRef> overlay;
    YurisStats stats;

    int width = 1280, height = 720;
    int font_delta = 0;
    bool started = false;
    bool title_mode = true, skip_title = false, exited = false, backlog_open = false;
    bool auto_click = false, skip_held = false;
    int title_sel = 0;
    int auto_timer = 0;
    size_t track_index = 0;
    bool at_track_end = false;
    std::string decode_log_once;

    std::map<std::string, ScriptFile> scripts;
    std::vector<YstlEntry> ystl;
    std::map<std::string, YurisDialogue> no_map_unused;
    std::vector<YurisDialogue> track;

    SoftSurface surf, bg_surf;
    // R9: YMV animation overlay (decoded frame cached by index).
    std::vector<uint8_t> ymv_raw;
    YurisYmvInfo ymv_info;
    int ymv_x = -1, ymv_y = -1, ymv_decoded_index = -1;
    Image ymv_img;
    SoftGlyphRaster glyph;
    std::map<uint64_t, SoftGlyph> glyph_cache;
    std::map<std::string, bool> bg_tried;
    std::string bg_key_cur;
    bool bg_dirty = true;

    struct BgmState {
        OggPcm pcm;
        size_t pos = 0;
        int rate = 0, ch = 0;
        std::string name;
        bool playing = false;
    } bgm;

    std::map<int, std::vector<uint8_t>> mem_slots;
    int pointer_x = 0, pointer_y = 0;
    bool prev_down[16] = {false};

    void log_line(const std::string& s) {
        if (log.size() > 200000) log.erase(0, 50000);
        log += s;
        log.push_back('\n');
    }

    std::string save_dir() const {
        const char* env = std::getenv("VGEMU_SAVEDIR");
        if (env && *env) return std::string(env);
        return std::string();
    }

    // ---- text decoding (game_config explicit encoding strict; else strict auto-detect; else loose CP932)
    std::string decode_text(const uint8_t* p, size_t n, const std::string& hint, bool record = true) {
        if (n == 0) return std::string();
        // Strip UTF-8 BOM if present.
        if (n >= 3 && p[0] == 0xEF && p[1] == 0xBB && p[2] == 0xBF) { p += 3; n -= 3; }
        if (cfg.text.has_encoding) {
            std::string out, derr;
            TextEncoding used = TextEncoding::Unknown;
            if (game_config_decode_text(cfg, p, n, out, &used, &derr)) {
                if (record) { ++stats.enc_cfg; stats.encoding = text_encoding_canonical_name(used); }
                return out;
            }
            if (record) { ++stats.enc_fail; ++stats.cfg_decode_fail; stats.encoding = "config-failed"; }
            if (decode_log_once.find(derr) == std::string::npos) {
                decode_log_once += derr;
                log_line("[vgemu_config] strict decode failed: " + derr);
            }
            return std::string();
        }
        // Patch layers (chs) prefer GBK strictly; everything else strict auto-detect.
        // Yu-Ris text is Shift-JIS (CP932) by default; Chinese patch layers (upchs/chs/cn) are GBK.
        // Explicit vgemu_config.json / VGEMU_TEXT_ENCODING overrides this (handled above).
        TextEncoding pref = TextEncoding::Cp932;
        if (hint.find("chs") != std::string::npos || hint.find("_cn") != std::string::npos || hint.find("gbk") != std::string::npos)
            pref = TextEncoding::Gbk;
        std::string out, aerr;
        TextEncoding used = TextEncoding::Unknown;
        // R9: CP932 and UTF-8 overlap — UTF-8 Japanese bytes are often valid CP932 pairs, while
        // some CP932 punctuation can be rejected by the Windows CP932 codepage table. Heuristic:
        // a slice that is strictly valid UTF-8 with real CJK/kana text and no control chars is UTF-8.
        auto utf8_candidate = [&](std::string& dst) -> bool {
            bool has_high = false;
            for (size_t i = 0; i < n; ++i) if (p[i] >= 0x80) { has_high = true; break; }
            if (!has_high) return false;
            std::string u8;
            if (!decode_text_strict(p, n, TextEncoding::Utf8, u8, nullptr)) return false;
            bool has_cjk = false, has_bad = false;
            for (size_t i = 0; i < u8.size();) {
                uint32_t cp = (unsigned char)u8[i];
                size_t adv = 1;
                if (cp >= 0xF0) { cp &= 0x07; adv = 4; } else if (cp >= 0xE0) { cp &= 0x0F; adv = 3; } else if (cp >= 0xC0) { cp &= 0x1F; adv = 2; }
                for (size_t k = 1; k < adv && i + k < u8.size(); ++k) cp = (cp << 6) | ((unsigned char)u8[i + k] & 0x3F);
                i += adv;
                if (cp < 0x20 && cp != '\n' && cp != '\r' && cp != '\t') has_bad = true;
                if ((cp >= 0x3000 && cp <= 0x30FF) || (cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0xFF00 && cp <= 0xFFEF)) has_cjk = true;
            }
            if (!has_cjk || has_bad) return false;
            dst = u8;
            return true;
        };
        bool decoded_ok = false;
        if (decode_text_auto_strict(p, n, pref, out, &used, &aerr)) {
            decoded_ok = true;
            if (used == TextEncoding::Cp932) {
                std::string u8;
                if (utf8_candidate(u8)) { out = u8; used = TextEncoding::Utf8; }
            }
        } else if (utf8_candidate(out)) {
            used = TextEncoding::Utf8;
            decoded_ok = true;
        } else if (pref == TextEncoding::Gbk && decode_text_auto_strict(p, n, TextEncoding::Unknown, out, &used, &aerr)) {
            decoded_ok = true;
        }
        // Loose CP932 fallback (never GBK auto-guess for a CP932 title, never reached with explicit cfg).
        if (!decoded_ok) {
            used = TextEncoding::Cp932;
            out = decode_text_to_utf8(p, n, &used, TextEncoding::Cp932);
            if (record) { ++stats.enc_cp932; stats.encoding = "CP932(loose)"; }
            return out;
        }
        if (record) {
            switch (used) {
                case TextEncoding::Cp932: ++stats.enc_cp932; break;
                case TextEncoding::Gbk: case TextEncoding::Gb18030: ++stats.enc_gbk; break;
                case TextEncoding::Utf8: ++stats.enc_utf8; break;
                case TextEncoding::Utf16LE: case TextEncoding::Utf16BE: ++stats.enc_utf16; break;
                default: ++stats.enc_other; break;
            }
            stats.encoding = text_encoding_canonical_name(used);
        }
        return out;
    }

    // ---- overlay / archives
    void add_archive_entry(int arc_idx, size_t idx) {
        const YpfArchive& a = *archives[(size_t)arc_idx];
        const YpfEntry& e = a.entries[idx];
        OverlayRef ref;
        ref.arc = arc_idx;
        ref.idx = idx;
        ref.layer = a.label;
        ref.key = e.key;
        ref.raw_name = e.name;
        ref.file_type = e.file_type;
        overlay[e.key] = ref;
    }

    bool read_overlay(const std::string& key, std::vector<uint8_t>& out, std::string* rerr = nullptr) const {
        auto it = overlay.find(key);
        if (it == overlay.end()) return false;
        return archives[(size_t)it->second.arc]->read_entry(it->second.idx, out, rerr);
    }

    bool has_overlay(const std::string& key) const { return overlay.find(key) != overlay.end(); }

    void load_archives() {
        std::vector<std::pair<std::string, std::string>> ypf_files;  // name(utf8), full path
        std::string pac_dir = src.root + "/pac";
        std::vector<DirEntry> ents;
        if (!src.root.empty() && list_dir_utf8(pac_dir, ents)) {
            for (const auto& de : ents) {
                if (de.is_dir) continue;
                std::string ln = lower_ascii(de.name);
                if (ends_with(ln, ".ypf")) ypf_files.emplace_back(de.name, pac_dir + "/" + de.name);
            }
        }
        if (ypf_files.empty()) {
            // Fallback for sources without directory listing: well-known archive names.
            static const char* known[] = {"bn.ypf", "sc.ypf", "upchs.ypf", "update1.ypf", "update2.ypf", "cg.ypf",
                                          "cgsys.ypf", "cgsys_ec.ypf", "bgm.ypf", "sn.ypf", "se.ypf", "vo.ypf"};
            for (const char* k : known) {
                uint64_t sz = 0;
                if (src.file_size && src.file_size(std::string("pac/") + k, sz) && sz > 32)
                    ypf_files.emplace_back(k, pac_dir + "/" + k);
            }
        }
        std::sort(ypf_files.begin(), ypf_files.end(), [](const auto& a, const auto& b) {
            int pa = archive_priority(lower_ascii(a.first)), pb = archive_priority(lower_ascii(b.first));
            if (pa != pb) return pa < pb;
            return lower_ascii(a.first) < lower_ascii(b.first);
        });
        std::vector<uint8_t> scratch;
        for (const auto& f : ypf_files) {
            auto arc = std::make_unique<YpfArchive>();
            std::string aerr;
            if (!arc->open(f.second, f.first, archive_priority(lower_ascii(f.first)), scratch, &aerr)) {
                ++stats.archives_skipped;
                continue;
            }
            int idx = (int)archives.size();
            stats.archives_opened++;
            stats.archive_entries += (int)arc->entries.size();
            if (arc->priority >= 900) {
                if (stats.patch_layer.empty() || arc->priority >= 1000) stats.patch_layer = f.first;
                stats.patch_entries += (int)arc->entries.size();
            }
            archives.push_back(std::move(arc));
            for (size_t i = 0; i < archives.back()->entries.size(); ++i) add_archive_entry(idx, i);
        }
        // Real save directory census (read-only; header magic check only).
        std::vector<DirEntry> sents;
        if (!src.root.empty() && list_dir_utf8(src.root + "/save", sents)) {
            for (const auto& de : sents) {
                if (de.is_dir || !ends_with(lower_ascii(de.name), ".sd")) continue;
                ++stats.real_saves;
                std::FILE* f = open_file_utf8(src.root + "/save/" + de.name, "rb");
                if (f) {
                    char m[4] = {0};
                    if (std::fread(m, 1, 4, f) == 4 && std::memcmp(m, "YSSD", 4) == 0) ++stats.real_saves_yssd;
                    std::fclose(f);
                }
            }
        }
        // YMV census (header validation only).
        for (const auto& de : ents) {
            if (de.is_dir || !ends_with(lower_ascii(de.name), ".ymv")) continue;
            std::vector<uint8_t> raw;
            if (!read_file_utf8(pac_dir + "/" + de.name, raw)) continue;
            YurisYmvInfo yi;
            if (yuris_ymv_parse(raw.data(), raw.size(), yi)) ++stats.ymv_files;
        }
        log_line("archives opened=" + std::to_string(stats.archives_opened) + " entries=" +
                 std::to_string(stats.archive_entries) + " patch=" + (stats.patch_layer.empty() ? "-" : stats.patch_layer) +
                 " ymv=" + std::to_string(stats.ymv_files));
    }

    // ---- YBN companions + scripts
    void load_ybn() {
        YscmTable yscm;
        std::vector<std::string> ybn_keys;
        for (const auto& kv : overlay) {
            if (starts_with(kv.first, "ysbin/") && ends_with(kv.first, ".ybn")) ybn_keys.push_back(kv.first);
        }
        std::vector<uint8_t> raw;
        // Pass 1: companions.
        for (const auto& k : ybn_keys) {
            std::string base = lower_ascii(basename_of(k));
            if (base == "yst_list.ybn" || base == "ysl.ybn" || base == "ysc.ybn" || base == "yscfg.ybn" ||
                base == "yser.ybn" || base == "yse.ybn" || base == "ysvr.ybn" || base == "ysv.ybn" ||
                base == "ystd.ybn" || base == "yst.ybn") {
                if (!read_overlay(k, raw)) continue;
                if (raw.size() < 4) continue;
                if (std::memcmp(raw.data(), "YSCM", 4) == 0 && parse_yscm(raw, yscm))
                    stats.yscm_commands = (int)yscm.names.size();
                else if (std::memcmp(raw.data(), "YSCF", 4) == 0) {
                    int w = 0, h = 0;
                    uint32_t ver = 0;
                    std::string cap;
                    if (parse_yscf(raw, w, h, cap, ver)) {
                        width = w;
                        height = h;
                        stats.yscfg_version = std::to_string(ver);
                        auto lit = overlay.find(k);
                        stats.caption = decode_text((const uint8_t*)cap.data(), cap.size(), lit == overlay.end() ? std::string() : lower_ascii(lit->second.layer), false);
                        stats.width_height = std::to_string(w) + "x" + std::to_string(h);
                    }
                } else if (std::memcmp(raw.data(), "YSLB", 4) == 0) {
                    stats.yslb_labels = parse_yslb_count(raw);
                } else if (std::memcmp(raw.data(), "YSTL", 4) == 0) {
                    ystl = parse_ystl(raw);
                    stats.ystl_scripts = (int)ystl.size();
                } else if (std::memcmp(raw.data(), "YSER", 4) == 0) {
                    stats.yser_messages = parse_yser_count(raw);
                }
            }
        }
        // Pass 2: YSTB scripts (split 474/481/500/555 + interleaved 247/290).
        cmd_table = yscm;
        std::map<int, std::vector<std::string>> words_by_script;
        for (const auto& k : ybn_keys) {
            std::string base = lower_ascii(basename_of(k));
            if (!starts_with(base, "yst") || !ends_with(base, ".ybn")) continue;
            // ystNNNNN.ybn
            int id = -1;
            if (base.size() >= 8) {
                bool digits = true;
                for (size_t i = 3; i + 4 < base.size(); ++i)
                    if (!std::isdigit((unsigned char)base[i])) { digits = false; break; }
                if (digits) id = std::atoi(base.substr(3, base.size() - 7).c_str());
            }
            if (!read_overlay(k, raw)) continue;
            if (raw.size() < 32 || std::memcmp(raw.data(), "YSTB", 4) != 0) continue;
            ++stats.ybn_files;
            YstbScript r = parse_ystb_auto(raw, yscm);
            if (!stats.ybn_version) stats.ybn_version = (int)r.version;
            if (!r.parsed) {
                ++stats.ybn_parse_failed;
                if (stats.ybn_parse_failed <= 5) log_line("YSTB parse failed " + k + ": " + r.err);
                continue;
            }
            if (r.interleaved) ++stats.ybn_interleaved; else ++stats.ybn_split;
            stats.ybn_instructions += r.instructions;
            stats.ybn_words += r.words;
            if (r.key_ok) ++stats.ybn_key_ok;
            else if (r.key_none) ++stats.ybn_key_none;
            // Expression token coverage: every non-WORD / non-RETURNCODE argument slice must decode
            // as a token stream. WORD (type 0) is raw Shift-JIS text; RETURNCODE is metadata words.
            if (r.key_ok) {
                for (const auto& in : r.instrs) {
                    std::string cname = in.op < yscm.names.size() ? yscm.names[in.op] : std::string();
                    if (cname == "WORD" || cname == "RETURNCODE") continue;
                    const bool branch_like = (cname == "IF" || cname == "ELSE" || cname == "LOOP");
                    for (const auto& a : in.args) {
                        if (branch_like && a.type == 0) continue;  // branch destination words, not an expression
                        if ((uint64_t)a.offset + a.size > r.res.size()) continue;
                        if (a.size == 0) continue;
                        if (ystb_decode_expr(r.res.data() + a.offset, a.size, nullptr)) ++stats.ybn_expr_ok;
                        else ++stats.ybn_expr_bad;
                    }
                }
            }
            if (r.interleaved) {
                if (id >= 0 && !r.word_bytes.empty()) words_by_script[id] = std::move(r.word_bytes);
            } else if (id >= 0) {
                graphs[id] = std::move(r);
            }
        }
        log_line("YBN files=" + std::to_string(stats.ybn_files) + " ver=" + std::to_string(stats.ybn_version) +
                 " instrs=" + std::to_string(stats.ybn_instructions) + " words=" + std::to_string(stats.ybn_words) +
                 " key_ok=" + std::to_string(stats.ybn_key_ok) + " key_none=" + std::to_string(stats.ybn_key_none) +
                 " failed=" + std::to_string(stats.ybn_parse_failed) + " split=" + std::to_string(stats.ybn_split) +
                 " interleaved=" + std::to_string(stats.ybn_interleaved) + " expr_ok=" + std::to_string(stats.ybn_expr_ok) +
                 " expr_bad=" + std::to_string(stats.ybn_expr_bad) + " graphs=" + std::to_string(graphs.size()) +
                 " yscm=" + std::to_string(stats.yscm_commands) + " ystl=" + std::to_string(stats.ystl_scripts) +
                 " yslb=" + std::to_string(stats.yslb_labels));
        // Track used when no external scenario track exists (euphoria HD 474, compiled-only titles):
        // walk compiled story scripts with a constant-argument macro decoder. GOSUB macro calls such as
        // MAC.BG / MAC.EV (background / event CG name in PSTR) and es.SND (PSTR2 logical sound id:
        // bgmNN -> music, SE_xxx -> SE, KOE_/BGV -> voice) update presentation state; each WORD emits
        // a dialogue record. This is a static decode of compiler-emitted macro calls, NOT execution of
        // the E-ris system bytecode (no IF/LOOP/LET/GO control flow or variable evaluation yet).
        if (scripts.empty()) {
            if (!graphs.empty()) build_macro_track();
            else if (!words_by_script.empty()) build_word_track(words_by_script);
        }
    }

    std::map<int, YstbScript> graphs;
    YscmTable cmd_table;

    // Plain WORD track (no scripts with decoded graphs: e.g. YSTB 500/481 without YSTL story texts).
    void build_word_track(const std::map<int, std::vector<std::string>>& words_by_script) {
        std::map<uint32_t, std::pair<std::string, uint32_t>> ystl_map;
        for (const auto& e : ystl) ystl_map[e.id] = {e.path, e.texts};
        for (const auto& kv : words_by_script) {
            std::string path = "ysbin/yst" + std::to_string(kv.first) + ".ybn";
            auto it = ystl_map.find((uint32_t)kv.first);
            if (it != ystl_map.end()) {
                if (it->second.second == 0) continue;  // system/E-ris script (no story text)
                path = decode_text((const uint8_t*)it->second.first.data(), it->second.first.size(), "", false);
            }
            for (const auto& w : kv.second) {
                std::string u8 = decode_text((const uint8_t*)w.data(), w.size(), "");
                if (trim(u8).empty()) continue;
                YurisDialogue d;
                d.file = path;
                d.text = u8;
                d.line_no = (int)track.size();
                track.push_back(std::move(d));
                if (track.size() >= 6000) break;
            }
            if (track.size() >= 6000) break;
        }
        if (!track.empty()) stats.track_source = "ybn-words";
    }

    void build_macro_track() {
        std::map<uint32_t, std::pair<std::string, uint32_t>> ystl_map;
        for (const auto& e : ystl) ystl_map[e.id] = {e.path, e.texts};
        std::vector<int> order;
        if (!ystl.empty()) {
            for (const auto& e : ystl)
                if (e.texts > 0 && graphs.count((int)e.id)) order.push_back((int)e.id);
        } else {
            for (const auto& kv : graphs) order.push_back(kv.first);
        }
        std::string bg_state, bgm_state;
        for (int id : order) {
            auto git = graphs.find(id);
            if (git == graphs.end()) continue;
            const YstbScript& g = git->second;
            std::string path = "ysbin/yst" + std::to_string(id) + ".ybn";
            auto it = ystl_map.find((uint32_t)id);
            if (it != ystl_map.end())
                path = decode_text((const uint8_t*)it->second.first.data(), it->second.first.size(), "", false);
            for (const auto& in : g.instrs) {
                const bool have_name = in.op < cmd_table.names.size();
                const std::string& cname = have_name ? cmd_table.names[in.op] : std::string();
                auto slice = [&](const YstbArg& a, const uint8_t*& p) -> bool {
                    if ((uint64_t)a.offset + a.size > g.res.size()) return false;
                    p = g.res.data() + a.offset;
                    return true;
                };
                if (cname == "WORD" && !in.args.empty() && in.args[0].type == 0) {
                    const uint8_t* p = nullptr;
                    if (slice(in.args[0], p) && in.args[0].size) {
                        std::string u8 = decode_text(p, in.args[0].size, "");
                        if (!trim(u8).empty()) {
                            YurisDialogue d;
                            d.file = path;
                            d.bg = bg_state;
                            d.bgm = bgm_state;
                            d.text = u8;
                            d.line_no = (int)in.line;
                            track.push_back(std::move(d));
                            if (track.size() >= 6000) { return_finish_macro_track(); return; }
                        }
                    }
                    continue;
                }
                if (cname != "GOSUB" || in.args.empty()) continue;
                const uint8_t* p0 = nullptr;
                if (!slice(in.args[0], p0)) continue;
                YConst tgt = ystb_arg_const(p0, in.args[0].size);
                if (tgt.kind != 3) continue;
                ++stats.ybn_macros;
                // Look up a named argument's constant value using YSCM argument names.
                auto named = [&](const char* want) -> YConst {
                    if (!have_name || in.op >= cmd_table.argnames.size()) return YConst();
                    const auto& an = cmd_table.argnames[in.op];
                    for (const auto& a : in.args) {
                        if (a.id >= an.size() || an[a.id] != want) continue;
                        const uint8_t* p = nullptr;
                        if (!slice(a, p)) return YConst();
                        return ystb_arg_const(p, a.size);
                    }
                    return YConst();
                };
                if (tgt.s == "MAC.BG") {
                    YConst nm = named("PSTR");
                    if (nm.kind == 3 && !nm.s.empty()) {
                        if (lower_ascii(nm.s) != lower_ascii(bg_state)) bg_state = nm.s;
                        ++stats.ybn_bg_events;
                    }
                } else if (starts_with(tgt.s, "MAC.EV")) {
                    YConst nm = named("PSTR");
                    if (nm.kind == 3 && !nm.s.empty()) {
                        bg_state = nm.s;
                        ++stats.ybn_ev_events;
                    }
                } else if (tgt.s == "es.SND") {
                    YConst nm = named("PSTR2");
                    if (nm.kind == 3 && !nm.s.empty()) {
                        std::string low = lower_ascii(nm.s);
                        if (starts_with(low, "bgm")) {
                            if (bgm_state != nm.s) { bgm_state = nm.s; ++stats.ybn_bgm_events; }
                        } else if (starts_with(low, "koe") || low.find("bgv") != std::string::npos) {
                            ++stats.ybn_voice_events;
                        } else {
                            ++stats.ybn_se_events;
                        }
                    }
                }
            }
        }
        return_finish_macro_track();
    }
    void return_finish_macro_track() {
        if (!track.empty()) stats.track_source = "ybn-macro";
        log_line("macro track=" + std::to_string(track.size()) + " macros=" + std::to_string(stats.ybn_macros) +
                 " bg_events=" + std::to_string(stats.ybn_bg_events) + " ev_events=" + std::to_string(stats.ybn_ev_events) +
                 " bgm_events=" + std::to_string(stats.ybn_bgm_events) + " se_events=" + std::to_string(stats.ybn_se_events) +
                 " voice_events=" + std::to_string(stats.ybn_voice_events));
    }

    // ---- scenario scripts
    static std::string unescape_arg(const std::string& s) {
        std::string out;
        for (size_t i = 0; i < s.size(); ++i) {
            if (s[i] == '\\' && i + 1 < s.size()) {
                char c = s[i + 1];
                if (c == 'n') { out.push_back('\n'); ++i; }
                else if (c == '"' || c == '\\') { out.push_back(c); ++i; }
                else out.push_back(s[i]);
            } else out.push_back(s[i]);
        }
        return out;
    }

    struct ParsedCmd {
        std::string name;
        std::vector<std::string> args;
        size_t start = 0, end = 0;
    };

    static void strip_comments(std::string& line, bool& in_block) {
        std::string out;
        size_t i = 0, n = line.size();
        bool quote = false;
        while (i < n) {
            char c = line[i];
            if (in_block) {
                if (c == '*' && i + 1 < n && line[i + 1] == '/') { in_block = false; i += 2; }
                else ++i;
                continue;
            }
            if (quote) {
                out.push_back(c);
                if (c == '\\' && i + 1 < n) { out.push_back(line[i + 1]); i += 2; continue; }
                if (c == '"') quote = false;
                ++i;
                continue;
            }
            if (c == '"') { quote = true; out.push_back(c); ++i; continue; }
            if (c == '/' && i + 1 < n && line[i + 1] == '/') break;
            if (c == '/' && i + 1 < n && line[i + 1] == '*') { in_block = true; i += 2; continue; }
            out.push_back(c);
            ++i;
        }
        line = out;
    }

    static std::vector<ParsedCmd> parse_cmds(const std::string& line) {
        std::vector<ParsedCmd> cmds;
        size_t i = 0, n = line.size();
        while (i < n) {
            if (line[i] != '\\') { ++i; continue; }
            ParsedCmd c;
            c.start = i;
            size_t j = i + 1;
            while (j < n && (std::isalnum((unsigned char)line[j]) || line[j] == '_' || line[j] == '.')) ++j;
            c.name = line.substr(i + 1, j - i - 1);
            size_t p = j;
            if (p < n && line[p] == '(') {
                ++p;
                while (p < n) {
                    while (p < n && (line[p] == ' ' || line[p] == '\t')) ++p;
                    if (p >= n) break;
                    if (line[p] == ')') { ++p; break; }
                    if (line[p] == ',') { ++p; c.args.push_back(std::string()); continue; }
                    std::string arg;
                    if (line[p] == '"') {
                        ++p;
                        while (p < n && line[p] != '"') {
                            if (line[p] == '\\' && p + 1 < n) { arg.push_back(line[p]); arg.push_back(line[p + 1]); p += 2; }
                            else arg.push_back(line[p++]);
                        }
                        if (p < n && line[p] == '"') ++p;
                        arg = unescape_arg(arg);
                        while (p < n && line[p] != ',' && line[p] != ')') { arg.push_back(line[p]); ++p; }
                    } else {
                        while (p < n && line[p] != ',' && line[p] != ')') arg.push_back(line[p++]);
                    }
                    c.args.push_back(trim(arg));
                    if (p < n && line[p] == ',') { ++p; continue; }
                    if (p < n && line[p] == ')') { ++p; break; }
                }
            }
            c.end = p;
            cmds.push_back(std::move(c));
            i = p > i ? p : i + 1;
        }
        return cmds;
    }

    static std::string strip_id_tokens(std::string s) {
        std::string out;
        size_t i = 0, n = s.size();
        while (i < n) {
            if (s[i] == '(') {
                size_t j = i + 1;
                std::string inner;
                while (j < n && s[j] != ')') { inner.push_back(s[j]); ++j; }
                std::string t = trim(inner);
                std::string tl = lower_ascii(t);
                if (starts_with(tl, "id:")) { i = j < n ? j + 1 : j; continue; }
            }
            out.push_back(s[i++]);
        }
        return out;
    }

    void parse_scenario_file(const std::string& key, const OverlayRef& ref) {
        std::vector<uint8_t> raw;
        if (!read_overlay(key, raw)) return;
        std::string text = decode_text(raw.data(), raw.size(), lower_ascii(ref.layer));
        ScriptFile sf;
        sf.key = key;
        sf.rel = ref.raw_name;
        for (char& c : sf.rel) if (c == '\\') c = '/';
        std::string cur_bg, cur_bgm, cur_speaker;
        bool in_block = false;
        int line_no = 0;
        size_t pos = 0;
        while (pos <= text.size()) {
            size_t eol = text.find('\n', pos);
            std::string line = text.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
            pos = eol == std::string::npos ? text.size() + 1 : eol + 1;
            ++line_no;
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line_no == 1 && line.size() >= 3 && (uint8_t)line[0] == 0xEF && (uint8_t)line[1] == 0xBB && (uint8_t)line[2] == 0xBF)
                line.erase(0, 3);
            strip_comments(line, in_block);
            std::string t = trim(line);
            if (t.empty()) continue;
            if (t[0] == '#') {
                std::string label = lower_ascii(trim(t.substr(1)));
                if (!label.empty()) sf.labels[label] = sf.events.size();
                continue;
            }
            if (t[0] == '*' && t.size() > 1 && t[1] == '/') continue;
            std::vector<ParsedCmd> cmds = parse_cmds(t);
            std::string le, lc, lt, target, go_name;
            bool has_go = false;
            // Remainder text outside command invocations.
            std::string rem;
            size_t cur = 0;
            for (const auto& c : cmds) {
                if (c.start > cur) rem.append(t, cur, c.start - cur);
                cur = c.end;
                std::string up = c.name;
                for (char& ch : up) ch = (char)std::toupper((unsigned char)ch);
                std::string a0 = c.args.empty() ? std::string() : c.args[0];
                if (up == "LE") le = a0;
                else if (up == "LC") lc = a0;
                else if (up == "LT") lt = a0;
                else if (up == "T") cur_speaker = a0;
                else if (up == "BG") { if (!a0.empty()) cur_bg = a0; }
                else if (up == "BGM") { if (!a0.empty()) cur_bgm = a0; }
                else if (up == "GO") { has_go = true; go_name = "GO"; target = a0; }
                else if (up == "GO.TITLE") { has_go = true; go_name = "TITLE"; }
            }
            if (cur < t.size()) rem.append(t, cur, t.size() - cur);
            rem = trim(strip_id_tokens(rem));
            std::string alt = !lc.empty() ? lc : lt;
            std::string primary = le;
            if (primary.empty() && alt.empty()) primary = rem;
            bool only_alt = le.empty() && !alt.empty();
            if (!primary.empty() || (!alt.empty() && !only_alt)) {
                if (only_alt && !sf.events.empty() && sf.events.back().type == ScriptEvent::Dialogue &&
                    sf.events.back().alt.empty() && sf.events.back().line_no >= line_no - 1) {
                    sf.events.back().alt = alt;
                } else if (!primary.empty()) {
                    ScriptEvent ev;
                    ev.type = ScriptEvent::Dialogue;
                    ev.text = only_alt ? alt : primary;
                    ev.alt = only_alt ? std::string() : alt;
                    ev.bg = cur_bg;
                    ev.bgm = cur_bgm;
                    ev.speaker = cur_speaker;
                    ev.file = sf.rel;
                    ev.line_no = line_no;
                    sf.events.push_back(std::move(ev));
                }
            }
            if (has_go) {
                ScriptEvent ev;
                ev.file = sf.rel;
                ev.line_no = line_no;
                if (go_name == "TITLE") { ev.type = ScriptEvent::End; ev.target = "TITLE"; }
                else { ev.type = ScriptEvent::Goto; ev.target = target; }
                sf.events.push_back(std::move(ev));
            }
        }
        int count = 0;
        for (const auto& e : sf.events) if (e.type == ScriptEvent::Dialogue) ++count;
        stats.scenario_dialogues += count;
        scripts[key] = std::move(sf);
        ++stats.scenario_files;
    }

    void parse_scenarios() {
        std::vector<std::pair<std::string, OverlayRef>> files;
        for (const auto& kv : overlay) {
            if (starts_with(kv.first, "scenario/") && ends_with(kv.first, ".txt")) files.emplace_back(kv.first, kv.second);
        }
        for (const auto& f : files) parse_scenario_file(f.first, f.second);
        if (scripts.empty()) return;
        // External scenario text supersedes any WORD track gathered from compiled scripts.
        track.clear();
        stats.track_source = "none";
        // Locate the start position.
        std::string start_key;
        size_t start_ev = 0;
        auto sw = scripts.find("scenario/start.txt");
        if (sw != scripts.end()) {
            start_key = sw->first;
            auto l = sw->second.labels.find("scenario_main");
            if (l != sw->second.labels.end()) start_ev = l->second;
        } else {
            for (const auto& kv : scripts) {
                auto l = kv.second.labels.find("scenario_main");
                if (l != kv.second.labels.end()) { start_key = kv.first; start_ev = l->second; break; }
            }
            if (start_key.empty()) {
                auto s2 = scripts.find("scenario/scenario_start.txt");
                start_key = s2 != scripts.end() ? s2->first : scripts.begin()->first;
            }
        }
        auto find_file = [&](const std::string& target_lower) -> std::string {
            auto it = scripts.find("scenario/" + target_lower + ".txt");
            if (it != scripts.end()) return it->first;
            return std::string();
        };
        std::string fkey = start_key;
        size_t ev = start_ev, steps = 0;
        std::string bg_state, bgm_state;
        std::set<std::string> visited;
        stats.track_end = "unknown";
        for (int cont = 0; cont < 2; ++cont) {
        while (steps < 200000 && track.size() < 6000) {
            auto fit = scripts.find(fkey);
            if (fit == scripts.end()) { stats.track_end = "missing-file"; break; }
            visited.insert(fkey);
            const ScriptFile& sf = fit->second;
            if (ev >= sf.events.size()) { stats.track_end = "eof"; break; }
            const ScriptEvent& e = sf.events[ev++];
            ++steps;
            if (e.type == ScriptEvent::Dialogue) {
                if (!e.bg.empty()) bg_state = e.bg;
                if (!e.bgm.empty()) bgm_state = e.bgm;
                YurisDialogue d;
                d.file = e.file;
                d.bg = bg_state;
                d.bgm = bgm_state;
                d.speaker = e.speaker;
                d.text = e.text;
                d.alt = e.alt;
                d.line_no = e.line_no;
                track.push_back(std::move(d));
            } else if (e.type == ScriptEvent::Goto) {
                std::string t = trim(e.target);
                std::string tl = lower_ascii(t);
                if (tl.empty()) continue;
                size_t found_ev = (size_t)-1;
                std::string found_key;
                for (const auto& kv : scripts) {
                    auto l = kv.second.labels.find(tl);
                    if (l != kv.second.labels.end()) { found_key = kv.first; found_ev = l->second; break; }
                }
                if (found_key.empty()) {
                    // strip leading zeros? keep exact; try direct file name
                    found_key = find_file(tl);
                    found_ev = 0;
                }
                if (found_key.empty() && tl != "title") {
                    // e.g. \GO(01) when the label is "1" or file 01.txt missing: tolerate numeric alias
                    size_t nz = 0;
                    while (nz + 1 < tl.size() && tl[nz] == '0') ++nz;
                    if (nz) found_key = find_file(tl.substr(nz));
                    if (!found_key.empty()) found_ev = 0;
                }
                if (found_key.empty()) {
                    stats.track_end = "goto-unresolved:" + t;
                    log_line("scenario goto unresolved: " + t + " at " + e.file + ":" + std::to_string(e.line_no));
                    break;
                }
                fkey = found_key;
                ev = found_ev;
            } else {
                stats.track_end = "title";
                break;
            }
        }
        // Fandisc/bonus entry (e.g. longlove+plus start.txt -> talk -> TITLE): if the entry track
        // is short, continue with the unvisited scenario file that holds the most dialogue.
        if (cont == 0 && stats.track_end == "title" && track.size() < 300 && track.size() < 6000) {
            std::set<std::string> referenced;
            for (const auto& kv : scripts)
                for (const auto& e : kv.second.events)
                    if (e.type == ScriptEvent::Goto) referenced.insert(lower_ascii(trim(e.target)));
            std::string best;
            int best_count = 30;
            for (const auto& kv : scripts) {
                if (visited.count(kv.first)) continue;
                std::string stem = lower_ascii(basename_of(kv.first));
                if (ends_with(stem, ".txt")) stem = stem.substr(0, stem.size() - 4);
                if (referenced.count(stem)) continue;  // mid-route file: prefer a route start
                int cnt = 0;
                for (const auto& e : kv.second.events) if (e.type == ScriptEvent::Dialogue) ++cnt;
                if (cnt > best_count) { best_count = cnt; best = kv.first; }
            }
            if (best.empty()) {
                for (const auto& kv : scripts) {
                    if (visited.count(kv.first)) continue;
                    int cnt = 0;
                    for (const auto& e : kv.second.events) if (e.type == ScriptEvent::Dialogue) ++cnt;
                    if (cnt > best_count) { best_count = cnt; best = kv.first; }
                }
            }
            if (!best.empty()) {
                log_line("scenario entry ended at title after " + std::to_string(track.size()) + " lines; continuation -> " + best);
                fkey = best;
                ev = 0;
                stats.track_end = "unknown";
                continue;
            }
        }
        break;
        }
        if (stats.track_end == "unknown") stats.track_end = track.size() >= 6000 ? "limit" : "end";
        if (!track.empty()) stats.track_source = "scenario";
        log_line("scenario files=" + std::to_string(stats.scenario_files) + " dialogues=" +
                 std::to_string(stats.scenario_dialogues) + " track=" + std::to_string(track.size()) + " source=" +
                 stats.track_source + " end=" + stats.track_end);
    }

    // ---- glyphs / rendering
    const SoftGlyph* get_glyph(uint32_t cp, int size) {
        uint64_t key = ((uint64_t)(uint32_t)size << 32) | cp;
        auto it = glyph_cache.find(key);
        if (it != glyph_cache.end()) return it->second.width > 0 ? &it->second : nullptr;
        SoftGlyph g;
        bool ok = glyph && glyph(cp, size, g) && g.width > 0 && g.height > 0 && !g.alpha.empty() &&
                  g.alpha.size() >= (size_t)g.width * g.height;
        if (!ok) { glyph_cache[key] = SoftGlyph{}; return nullptr; }
        auto res = glyph_cache.emplace(key, std::move(g));
        return &res.first->second;
    }

    // Draw text that may contain UTF-8; falls back cleanly when no glyph raster is installed.
    int draw_text(SoftSurface& sf, const std::string& text, int x, int y, int max_w, const SoftTextStyle& st, int max_lines = 0) {
        if (!glyph || text.empty() || max_w <= 0) return 0;
        return soft_draw_text(sf, glyph, text, x, y, max_w, st, max_lines);
    }

    void render_title() {
        int W = surf.width, H = surf.height;
        // vertical gradient background
        for (int y = 0; y < H; ++y) {
            float t = (float)y / (float)std::max(1, H - 1);
            uint8_t r = (uint8_t)(10 + 18 * t), g = (uint8_t)(16 + 22 * t), b = (uint8_t)(34 + 46 * t);
            surf.fill_rect(0, y, W, 1, r, g, b, 255);
        }
        // decorative frame
        uint8_t fr = 196, fg = 172, fb = 104;
        surf.fill_rect(W / 12, H / 10, W - W / 6, 3, fr, fg, fb, 220);
        surf.fill_rect(W / 12, H - H / 10 - 3, W - W / 6, 3, fr, fg, fb, 220);
        surf.fill_rect(W / 12, H / 10, 3, H - H / 5, fr, fg, fb, 160);
        surf.fill_rect(W - W / 12 - 3, H / 10, 3, H - H / 5, fr, fg, fb, 160);
        std::string cap = stats.caption.empty() ? std::string("Yu-Ris") : stats.caption;
        int size = std::max(28, W / 14);
        while (size > 18 && soft_text_width(cap, size) > W - W / 5) size -= 2;
        SoftTextStyle st;
        st.size = size;
        st.r = 255; st.g = 240; st.b = 200; st.a = 255; st.shadow = true;
        int tw = soft_text_width(cap, size);
        draw_text(surf, cap, (W - tw) / 2, H / 5, W - W / 8, st, 2);
        st.size = std::max(16, W / 64);
        st.r = 170; st.g = 190; st.b = 220;
        std::string sub = "Yu-Ris (YS) \xC2\xB7 VGEmu";
        draw_text(surf, sub, (W - soft_text_width(sub, st.size)) / 2, H / 5 + size * 2 + 14, W - W / 6, st, 1);
        // menu
        const char* items[3] = {"\xE5\xBC\x80\xE5\xA7\x8B\xE6\xB8\xB8\xE6\x88\x8F  START",
                                "\xE7\xBB\xA7\xE7\xBB\xAD\xE6\xB8\xB8\xE6\x88\x8F  CONTINUE (slot 1)",
                                "\xE9\x80\x80\xE5\x87\xBA  QUIT"};
        int msize = std::max(22, W / 44);
        int my = H / 2 + H / 20;
        for (int i = 0; i < 3; ++i) {
            bool sel = (title_sel == i);
            SoftTextStyle ms;
            ms.size = msize;
            ms.r = sel ? 255 : 200;
            ms.g = sel ? 226 : 205;
            ms.b = sel ? 140 : 215;
            ms.a = 255;
            ms.shadow = sel;
            int w = soft_text_width(items[i], msize);
            int x = (W - w) / 2;
            if (sel) {
                int lines = draw_text(surf, items[i], x, my, W - W / 6, ms, 1);
                if (lines) surf.fill_rect(x - 18, my - 6, 4, msize + 12, 255, 226, 140, 230);
            } else {
                draw_text(surf, items[i], x, my, W - W / 6, ms, 1);
            }
            my += (int)(msize * 2.1f);
        }
        // footer info
        SoftTextStyle fs;
        fs.size = std::max(13, W / 110);
        fs.r = 150; fs.g = 165; fs.b = 190; fs.a = 255;
        std::string info = "YSTB " + std::to_string(stats.ybn_version) + "  \xC2\xB7  " + stats.width_height + "  \xC2\xB7  " +
                           (stats.patch_layer.empty() ? std::string("base") : stats.patch_layer) + "  \xC2\xB7  " +
                           stats.track_source + " " + std::to_string(track.size());
        draw_text(surf, info, 24, H - H / 10 - fs.size - 18, W - 48, fs, 1);
        std::string hint = "\xE7\x82\xB9\xE5\x87\xBB / \xE7\xA9\xBA\xE6\xA0\xBC \xE7\xA1\xAE\xE8\xAE\xA4  \xC2\xB7  \xE2\x86\x91\xE2\x86\x93 \xE9\x80\x89\xE6\x8B\xA9  \xC2\xB7  ESC \xE9\x80\x80\xE5\x87\xBA";
        draw_text(surf, hint, 24, H - H / 10 + 10, W - 48, fs, 1);
    }

    bool ensure_bg_surface(const std::string& token) {
        int W = surf.width, H = surf.height;
        if (bg_surf.width != W || bg_surf.height != H) { bg_surf.reset(W, H); bg_key_cur.clear(); }
        std::string tok = lower_ascii(token);
        if (!tok.empty() && tok == bg_key_cur) { ++stats.bg_cache_hits; return true; }
        bg_key_cur = tok;
        if (tok == "white") { bg_surf.clear(250, 250, 250, 255); return true; }
        if (tok == "black") { bg_surf.clear(0, 0, 0, 255); return true; }
        auto gradient_fallback = [&]() {
            for (int y = 0; y < H; ++y) {
                float t = (float)y / (float)std::max(1, H - 1);
                uint8_t r = (uint8_t)(18 + 24 * t), g = (uint8_t)(20 + 28 * t), b = (uint8_t)(36 + 40 * t);
                bg_surf.fill_rect(0, y, W, 1, r, g, b, 255);
            }
        };
        if (tok.empty()) { gradient_fallback(); return true; }
        static const char* dirs[] = {"cg/bg/", "cg/ev/", "cg/", "cgsys/", ""};
        for (const char* d : dirs) {
            for (const char* ext : {".png", ".PNG", ".jpg"}) {
                std::string cand = std::string(d) + tok + ext;
                if (!has_overlay(cand)) continue;
                if (bg_tried[cand]) continue;
                bg_tried[cand] = true;
                std::vector<uint8_t> data;
                if (!read_overlay(cand, data)) continue;
                Image img;
                std::string perr;
                if (!png_decode(data.data(), data.size(), img, &perr) || img.width <= 0 || img.height <= 0 || img.bgra.empty()) {
                    ++stats.bg_images_failed;
                    log_line("bg decode failed " + cand + ": " + perr);
                    continue;
                }
                ++stats.bg_images_decoded;
                bg_surf.reset(W, H);
                bg_surf.blit_bgra_scaled(img, 0, 0, W, H);
                log_line("bg " + tok + " <- " + cand + " " + std::to_string(img.width) + "x" + std::to_string(img.height));
                return true;
            }
        }
        ++stats.bg_missing;
        gradient_fallback();
        return false;
    }

    void render_story() {
        int W = surf.width, H = surf.height;
        const YurisDialogue* d = track.empty() ? nullptr : &track[std::min(track_index, track.size() - 1)];
        ensure_bg_surface(d ? d->bg : std::string());
        surf.rgba = bg_surf.rgba;
        if (backlog_open) { render_backlog(); return; }
        // YMV animation overlay: frame index advances with the scene clock (fps/60 per frame).
        if (!ymv_raw.empty() && ymv_info.valid && ymv_info.frames > 0) {
            int idx = 0;
            if (ymv_info.fps > 0)
                idx = (int)(((long long)stats.frames * ymv_info.fps / 60) % ymv_info.frames);
            if (idx < 0) idx += ymv_info.frames;
            if (idx != ymv_decoded_index || ymv_img.bgra.empty()) {
                Image im;
                std::string yerr;
                if (yuris_ymv_decode_frame(ymv_raw.data(), ymv_raw.size(), idx, im, &yerr)) {
                    ymv_img = std::move(im);
                    ymv_decoded_index = idx;
                    ++stats.ymv_frames_decoded;
                } else if (ymv_decoded_index < 0) {
                    log_line("ymv decode failed frame " + std::to_string(idx) + ": " + yerr);
                    ymv_decoded_index = -2;
                }
            }
            if (!ymv_img.bgra.empty()) {
                int dx = ymv_x >= 0 ? ymv_x : (W - ymv_img.width) / 2;
                int dy = ymv_y >= 0 ? ymv_y : (H - ymv_img.height) / 2;
                surf.blit_bgra(ymv_img, dx, dy, 255);
            }
        }
        int box_h = std::max(150, H * 30 / 100);
        int margin_x = W / 16;
        int bx = margin_x, bw = W - 2 * margin_x, by = H - box_h - H / 28;
        surf.fill_rect(bx, by, bw, box_h, 8, 10, 24, 190);
        surf.fill_rect(bx, by, bw, 2, 200, 176, 108, 230);
        surf.fill_rect(bx, by + box_h - 2, bw, 2, 200, 176, 108, 160);
        int pad = std::max(16, W / 64);
        int base_size = (W >= 1600 ? 44 : 30) + font_delta;
        if (base_size < 16) base_size = 16;
        int ty = by + pad;
        int lines = 0;
        if (d) {
            SoftTextStyle st;
            st.size = base_size;
            st.r = 248; st.g = 248; st.b = 252; st.a = 255; st.shadow = true;
            lines = draw_text(surf, d->text, bx + pad, ty, bw - 2 * pad, st, 6);
            if (!d->alt.empty()) {
                SoftTextStyle at;
                at.size = std::max(14, base_size * 2 / 3);
                at.r = 188; at.g = 204; at.b = 228; at.a = 255;
                int ay = ty + lines * (st.line_height ? st.line_height : (st.size + st.size / 4 + 2)) + 10;
                if (ay + at.size + 8 < by + box_h) draw_text(surf, d->alt, bx + pad, ay, bw - 2 * pad, at, 4);
            }
        } else {
            SoftTextStyle st;
            st.size = base_size;
            st.r = 255; st.g = 220; st.b = 160; st.a = 255;
            std::string m = "\xE6\x9C\xAA\xE6\x89\xBE\xE5\x88\xB0\xE5\x89\xA7\xE6\x83\x85\xE6\x96\x87\xE6\x9C\xAC";
            draw_text(surf, m, bx + pad, ty, bw - 2 * pad, st, 2);
        }
        // top info bar
        SoftTextStyle is;
        is.size = std::max(13, W / 96);
        is.r = 225; is.g = 232; is.b = 244; is.a = 235;
        std::string info = "Yu-Ris  " + (d ? d->file : std::string("-"));
        if (d && d->line_no) info += ":" + std::to_string(d->line_no);
        if (d && !d->bg.empty()) info += "  bg=" + d->bg;
        info += "  " + std::to_string(track_index + 1) + "/" + std::to_string(track.size());
        int iw = soft_text_width(info, is.size) + 24;
        surf.fill_rect(12, 10, std::min(iw, W - 24), is.size + 14, 6, 8, 18, 170);
        draw_text(surf, info, 24, 16, W - 48, is, 1);
        // continue marker
        SoftTextStyle cs;
        cs.size = std::max(14, W / 90);
        cs.r = (uint8_t)((stats.frames / 20) % 2 ? 255 : 170);
        cs.g = (uint8_t)((stats.frames / 20) % 2 ? 226 : 150);
        cs.b = 120; cs.a = 255;
        std::string more = at_track_end ? std::string("END") : std::string("\xE2\x96\xBC");
        draw_text(surf, more, bx + bw - pad - soft_text_width(more, cs.size), by + box_h - cs.size - 14, 200, cs, 1);
    }

    void render_backlog() {
        int W = surf.width, H = surf.height;
        surf.fill_rect(0, 0, W, H, 4, 6, 14, 220);
        SoftTextStyle ts;
        ts.size = std::max(20, W / 48);
        ts.r = 255; ts.g = 230; ts.b = 170; ts.a = 255;
        draw_text(surf, "BACKLOG / \xE5\xB1\xA5\xE5\x8E\x86", 40, 24, W - 80, ts, 1);
        int size = std::max(16, W / 72) + font_delta / 2;
        SoftTextStyle st;
        st.size = size;
        st.r = 235; st.g = 238; st.b = 245; st.a = 255;
        int per = std::max(4, (H - 110) / (size + size / 3));
        size_t end = track_index + 1;
        size_t begin = end > (size_t)per ? end - (size_t)per : 0;
        int y = 76;
        int step = size + size / 3;
        for (size_t i = begin; i < end; ++i) {
            std::string t = track[i].text;
            uint8_t cr = i == track_index ? 255 : 215, cg2 = i == track_index ? 226 : 222, cb = i == track_index ? 150 : 232;
            st.r = cr; st.g = cg2; st.b = cb;
            draw_text(surf, t, 40, y, W - 80, st, 1);
            y += step;
        }
        SoftTextStyle hs;
        hs.size = std::max(13, W / 110);
        hs.r = 160; hs.g = 175; hs.b = 200; hs.a = 255;
        draw_text(surf, "ESC / \xE7\x82\xB9\xE5\x87\xBB \xE8\xBF\x94\xE5\x9B\x9E", 40, H - 40, W - 80, hs, 1);
    }

    void render() {
        if (surf.width != width || surf.height != height || surf.rgba.empty()) surf.reset(width, height);
        if (title_mode) render_title();
        else render_story();
    }

    // ---- audio
    void stop_bgm() {
        bgm.playing = false;
        bgm.pcm = OggPcm();
        bgm.pos = 0;
        bgm.name.clear();
    }
    void update_bgm(const std::string& token) {
        if (token.empty()) return;
        if (lower_ascii(token) == lower_ascii(bgm.name) && bgm.playing) return;
        std::string tl = lower_ascii(token);
        std::vector<std::string> cands = {tl + ".ogg", tl + ".wav"};
        // Logical sound ids resolve to archive-relative paths: bgmNN -> bgm/mNN.ogg (euphoria HD
        // sn.ypf), plus plain folder candidates for other titles.
        if (tl.size() > 3 && starts_with(tl, "bgm")) {
            std::string num = tl.substr(3);
            bool digits = !num.empty();
            for (char c : num) if (!std::isdigit((unsigned char)c)) digits = false;
            if (digits) {
                cands.push_back("bgm/m" + num + ".ogg");
                cands.push_back("bgm/m" + num + ".wav");
            }
        }
        cands.push_back("bgm/" + tl + ".ogg");
        cands.push_back("music/" + tl + ".ogg");
        cands.push_back("se/" + tl + ".ogg");
        cands.push_back("voice/" + tl + ".ogg");
        std::string found_key;
        int best_pri = -1;
        for (const auto& kv : overlay) {
            std::string base = lower_ascii(basename_of(kv.first));
            bool match = false;
            for (const auto& c : cands) if (base == c || kv.first == c) { match = true; break; }
            if (!match) continue;
            const YpfArchive& a = *archives[(size_t)kv.second.arc];
            if (a.priority > best_pri) { best_pri = a.priority; found_key = kv.first; }
        }
        if (found_key.empty()) {
            ++stats.bgm_fail;
            log_line("bgm missing: " + token);
            return;
        }
        std::vector<uint8_t> data;
        if (!read_overlay(found_key, data)) { ++stats.bgm_fail; return; }
        OggPcm pcm;
        if (!decode_ogg(data.data(), data.size(), pcm) || pcm.pcm.empty() || pcm.sample_rate <= 0 || pcm.channels <= 0) {
            ++stats.bgm_fail;
            log_line("bgm decode failed: " + found_key);
            return;
        }
        bgm.pcm = std::move(pcm);
        bgm.pos = 0;
        bgm.rate = bgm.pcm.sample_rate;
        bgm.ch = bgm.pcm.channels;
        bgm.name = token;
        bgm.playing = true;
        ++stats.bgm_loads;
        log_line("bgm " + token + " <- " + found_key + " sr=" + std::to_string(bgm.rate) + " ch=" +
                 std::to_string(bgm.ch) + " frames=" + std::to_string(bgm.pcm.frames()));
    }

    void enter_story() {
        title_mode = false;
        backlog_open = false;
        track_index = 0;
        at_track_end = false;
        bg_key_cur.clear();
        bg_dirty = true;
        auto_timer = 0;
        if (!track.empty()) update_bgm(track[0].bgm);
        log_line("enter story track=" + std::to_string(track.size()) + " source=" + stats.track_source);
    }

    void advance() {
        if (title_mode) {
            if (title_sel == 0) { enter_story(); }
            else if (title_sel == 1) {
                std::string lerr;
                if (load_slot_impl(1, &lerr)) {
                    title_mode = false; backlog_open = false; bg_key_cur.clear(); bg_dirty = true;
                    log_line("continue from slot 1");
                } else {
                    log_line("continue slot 1 unavailable: " + lerr);
                }
            } else {
                exited = true;
            }
            return;
        }
        if (backlog_open) { backlog_open = false; return; }
        if (track.empty()) return;
        if (track_index + 1 < track.size()) {
            ++track_index;
            ++stats.advances;
            at_track_end = false;
            auto_timer = 0;
            update_bgm(track[track_index].bgm);
            if (track_index + 1 == track.size()) at_track_end = true;
        } else if (!at_track_end) {
            at_track_end = true;
            log_line("track end reached at #" + std::to_string(track_index));
        }
    }

    // ---- save/load (own VGYS1 format)
    std::string slot_path(int slot) const {
        std::string dir = save_dir();
        if (dir.empty()) return std::string();
        return dir + "/vgys_slot" + std::to_string(slot) + ".sav";
    }
    bool load_slot_impl(int slot, std::string* err);
};

bool YurisEngine::Impl::load_slot_impl(int slot, std::string* err) {
    if (slot < 1 || slot > 99) { if (err) *err = "bad slot"; return false; }
    std::vector<uint8_t> b;
    std::string path = slot_path(slot);
    if (!path.empty() && path_exists_utf8(path)) {
        if (!read_file_utf8(path, b)) { if (err) *err = "read failed: " + path; return false; }
    } else {
        auto it = mem_slots.find(slot);
        if (it == mem_slots.end()) { if (err) *err = "empty slot " + std::to_string(slot); return false; }
        b = it->second;
    }
    if (b.size() < 36 || std::memcmp(b.data(), "VGYS1", 5) != 0 || b[5] || b[6] || b[7]) { if (err) *err = "bad save magic"; return false; }
    uint32_t ver = le32(b.data() + 8), sl = le32(b.data() + 12), title = le32(b.data() + 16);
    uint32_t idx = le32(b.data() + 20);
    int32_t fd = (int32_t)le32(b.data() + 24);
    uint32_t count = le32(b.data() + 28);
    if (ver != 1 || sl != (uint32_t)slot || count != (uint32_t)track.size() || (track.empty() ? idx != 0 : idx >= track.size())) {
        if (err) *err = "incompatible save";
        return false;
    }
    track_index = idx;
    title_mode = title != 0;
    font_delta = fd;
    backlog_open = false;
    bg_key_cur.clear();
    bg_dirty = true;
    at_track_end = false;
    if (!title_mode && !track.empty()) update_bgm(track[track_index].bgm);
    ++stats.loads;
    log_line("load slot " + std::to_string(slot) + " track_index=" + std::to_string(idx) + " title=" + std::to_string(title));
    return true;
}

// ------------------------------------------------------------------ YurisEngine
YurisEngine::YurisEngine() : p_(new Impl()) {}
YurisEngine::~YurisEngine() = default;

int YurisEngine::probe(const GameSource& src) const {
    if (!src.file_size) return 0;
    auto exists = [&](const std::string& rel, uint64_t min_size = 1) {
        uint64_t sz = 0;
        return src.file_size(rel, sz) && sz >= min_size;
    };
    bool bn = exists("pac/bn.ypf", 32);
    bool sc = exists("pac/sc.ypf", 32);
    bool cg = exists("pac/cg.ypf", 32);
    bool cgsys = exists("pac/cgsys.ypf", 32) || exists("pac/cgsys_ec.ypf", 32);
    bool ysdll = exists("YSPNG.DLL") || exists("YSSNP.DLL") || exists("YSWBP.DLL") || exists("YSZLB.DLL");
    bool cfg = exists("yscfg.dat") || exists("yssfs.dat");
    if (bn && (sc || (cg && cgsys)) && (ysdll || cfg)) return 100;
    if (bn && sc && cg) return 95;
    if (bn && (sc || cgsys) && (ysdll || cfg)) return 90;
    if (bn && (ysdll || cfg)) return 80;
    if (sc && cg && ysdll) return 70;
    if (ysdll && cfg) return 60;
    if (exists("pac/bn.ypf")) return 40;
    return 0;
}

bool YurisEngine::start(const GameSource& src, std::string* err) {
    Impl& I = *p_;
    I.src = src;
    I.err.clear();
    I.log.clear();
    I.archives.clear();
    I.overlay.clear();
    I.scripts.clear();
    I.ystl.clear();
    I.track.clear();
    I.stats = YurisStats();
    I.glyph_cache.clear();
    I.bg_tried.clear();
    I.bg_key_cur.clear();
    I.bg_dirty = true;
    I.mem_slots.clear();
    I.ymv_raw.clear();
    I.ymv_info = YurisYmvInfo();
    I.ymv_x = I.ymv_y = -1;
    I.ymv_decoded_index = -1;
    I.ymv_img = Image();
    I.stats.ymv_overlay.clear();
    I.stop_bgm();
    I.title_mode = true;
    I.backlog_open = false;
    I.exited = false;
    I.started = false;
    I.title_sel = 0;
    I.auto_timer = 0;
    I.track_index = 0;
    I.at_track_end = false;
    I.font_delta = 0;
    I.width = 1280;
    I.height = 720;

    // game_config: json explicit > env (VGEMU_TEXT_ENCODING / VGEMU_FONT_FILE) > auto. Every start re-reads.
    bool cfg_ok = load_vgemu_config(src.root, I.cfg);
    I.stats.cfg_loaded = true;
    for (const auto& n : I.cfg.notes) I.log_line("[vgemu_config] " + n);
    if (!cfg_ok) {
        I.stats.cfg_error = I.cfg.error;
        I.err = "vgemu_config: " + I.cfg.error;
        I.log_line("[vgemu_config] error: " + I.cfg.error);
        if (err) *err = I.err;
        return false;
    }
    I.stats.cfg_has_encoding = I.cfg.text.has_encoding;
    I.stats.cfg_has_font = I.cfg.text.has_font_file;
    if (I.cfg.text.has_font_file) {
        std::string fp, ferr;
        if (game_config_resolve_font(I.cfg, src.root, fp, &ferr)) {
            I.stats.font_path = fp;
            I.log_line("[vgemu_config] font_file -> " + fp);
        } else {
            I.log_line("[vgemu_config] font ignored: " + ferr);
        }
    }
    if (I.cfg.text.has_encoding) I.log_line(std::string("[vgemu_config] encoding=") + I.cfg.text.encoding_name + " source=" + I.cfg.text.encoding_source);

    I.load_archives();
    if (I.stats.archives_opened == 0) {
        I.err = "no Yu-Ris YPF archive opened under pac/";
        if (err) *err = I.err;
        return false;
    }
    I.width = 1280;
    I.height = 720;
    I.load_ybn();   // parses YSCF, sets width/height/caption, companion tables, YSTB stats, WORD track
    I.parse_scenarios();  // external scenario/*.txt track; supersedes WORD track when present
    I.stats.width = I.width;
    I.stats.height = I.height;
    if (I.stats.caption.empty()) {
        std::string root = src.root;
        while (root.size() > 1 && (root.back() == '/' || root.back() == '\\')) root.pop_back();
        I.stats.caption = basename_of(root);
    }
    I.stats.title_adapter = true;
    I.surf.reset(I.width, I.height);
    if (I.skip_title) {
        I.enter_story();
    } else {
        I.title_mode = true;
    }
    I.log_line("start ok caption=" + I.stats.caption + " size=" + I.stats.width_height + " track=" +
               std::to_string(I.track.size()) + " source=" + I.stats.track_source + " end=" + I.stats.track_end +
               " encoding=" + I.stats.encoding);
    I.started = true;
    return true;
}

bool YurisEngine::step(Frame& frame, AudioChunk& audio) {
    Impl& I = *p_;
    if (!I.started) return false;
    ++I.stats.frames;
    if (I.title_mode) {
        if ((I.auto_click || I.skip_held) && !I.exited) {
            if (++I.auto_timer >= 10) { I.auto_timer = 0; I.title_sel = 0; I.advance(); }
        }
    } else if (I.auto_click || I.skip_held) {
        int threshold = I.skip_held ? 3 : 20;
        if (++I.auto_timer >= threshold) { I.auto_timer = 0; I.advance(); }
    }
    // Audio chunk from decoded BGM.
    if (I.bgm.playing && I.bgm.rate > 0 && I.bgm.ch > 0 && !I.bgm.pcm.pcm.empty()) {
        size_t total_frames = I.bgm.pcm.frames();
        size_t per = (size_t)std::max(1, I.bgm.rate / 60);
        size_t start = I.bgm.pos % std::max<size_t>(1, total_frames);
        audio.sample_rate = I.bgm.rate;
        audio.channels = I.bgm.ch;
        audio.pcm.resize(per * (size_t)I.bgm.ch);
        for (size_t i = 0; i < per; ++i) {
            size_t f = (start + i) % std::max<size_t>(1, total_frames);
            for (int c = 0; c < I.bgm.ch; ++c)
                audio.pcm[i * (size_t)I.bgm.ch + (size_t)c] = I.bgm.pcm.pcm[f * (size_t)I.bgm.ch + (size_t)c];
        }
        I.bgm.pos = (start + per) % std::max<size_t>(1, total_frames);
    }
    I.render();
    I.surf.to_frame(frame);
    return true;
}

void YurisEngine::input(int action, bool down) {
    Impl& I = *p_;
    if (action < 0 || action >= 16) {
        if (action == 0 && down) { ++I.stats.clicks; I.advance(); }
        return;
    }
    bool prev = I.prev_down[action];
    I.prev_down[action] = down;
    if (action == 8) { I.skip_held = down; return; }
    if (!down) return;
    if (prev) return;  // ignore auto-repeat
    if (action == 0) {
        ++I.stats.clicks;
        I.advance();
    } else if (action == 1) {
        if (I.title_mode) { I.exited = true; I.log_line("quit requested on title"); }
        else { I.backlog_open = !I.backlog_open; I.log_line(std::string("backlog ") + (I.backlog_open ? "open" : "close")); }
    } else if (action == 2) {
        if (I.title_mode) I.title_sel = (I.title_sel + 2) % 3;
    } else if (action == 3) {
        if (I.title_mode) I.title_sel = (I.title_sel + 1) % 3;
    } else if (action == 9) {
        static const int deltas[] = {0, 4, 8, 12, -4};
        static int idx = 0;
        idx = (idx + 1) % 5;
        I.font_delta = deltas[idx];
        I.log_line("font delta -> " + std::to_string(I.font_delta));
    }
}

void YurisEngine::set_pointer(int x, int y) {
    p_->pointer_x = x;
    p_->pointer_y = y;
}
std::string YurisEngine::last_error() const { return p_->err; }
void YurisEngine::set_glyph_raster(SoftGlyphRaster raster) {
    p_->glyph = std::move(raster);
    p_->glyph_cache.clear();
}
void YurisEngine::set_source(const GameSource& src) { p_->src = src; }
void YurisEngine::set_auto_click(bool v) { p_->auto_click = v; }
void YurisEngine::set_skip_title(bool v) { p_->skip_title = v; }
bool YurisEngine::exited() const { return p_->exited; }
const YurisStats& YurisEngine::stats() const { return p_->stats; }
const std::string& YurisEngine::log_text() const { return p_->log; }
const std::string& YurisEngine::resolved_font_path() const { return p_->stats.font_path; }
const VgemuConfig& YurisEngine::config() const { return p_->cfg; }

size_t YurisEngine::dialogue_count() const { return p_->track.size(); }
const YurisDialogue* YurisEngine::dialogue_at(size_t i) const { return i < p_->track.size() ? &p_->track[i] : nullptr; }
const YurisDialogue* YurisEngine::current_dialogue() const {
    return (!p_->track.empty() && p_->track_index < p_->track.size()) ? &p_->track[p_->track_index] : nullptr;
}
int YurisEngine::current_index() const { return (int)p_->track_index; }
bool YurisEngine::in_title() const { return p_->title_mode; }
bool YurisEngine::in_backlog() const { return p_->backlog_open; }

bool YurisEngine::save_slot(int slot, std::string* err) {
    Impl& I = *p_;
    if (slot < 1 || slot > 99) { if (err) *err = "bad slot"; return false; }
    std::vector<uint8_t> b;
    auto push32 = [&](uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back((uint8_t)(v >> (i * 8))); };
    b.push_back('V'); b.push_back('G'); b.push_back('Y'); b.push_back('S'); b.push_back('1');
    b.push_back(0); b.push_back(0); b.push_back(0);
    push32(1);                                  // version
    push32((uint32_t)slot);
    push32(I.title_mode ? 1u : 0u);
    push32((uint32_t)I.track_index);
    push32((uint32_t)I.font_delta);
    push32((uint32_t)I.track.size());
    uint32_t sum = 0;
    for (size_t i = 0; i < I.track.size(); ++i) {
        const YurisDialogue& d = I.track[i];
        for (unsigned char c : d.text) sum = sum * 131u + c;
        for (unsigned char c : d.bg) sum = sum * 131u + c;
    }
    push32(sum);
    I.mem_slots[slot] = b;
    std::string path = I.slot_path(slot);
    if (!path.empty()) {
        std::string dir = dirname_of(path);
        if (!dir.empty()) ensure_dir_utf8(dir);
        if (!write_file_utf8(path, b.data(), b.size())) {
            if (err) *err = "write failed: " + path;
            return false;
        }
    }
    ++I.stats.saves;
    I.log_line("save slot " + std::to_string(slot) + " track_index=" + std::to_string(I.track_index) +
               (path.empty() ? " (memory)" : " -> " + path));
    return true;
}

bool YurisEngine::load_slot(int slot, std::string* err) { return p_->load_slot_impl(slot, err); }

bool YurisEngine::ymv_probe(const std::string& rel, YurisYmvInfo& out) const {
    std::vector<uint8_t> raw;
    if (p_->src.read_file) {
        if (!p_->src.read_file("pac/" + rel, raw)) {
            if (!p_->src.read_file(rel, raw)) return false;
        }
    } else {
        if (!read_file_utf8(p_->src.root + "/pac/" + rel, raw)) return false;
    }
    return yuris_ymv_parse(raw.data(), raw.size(), out);
}

bool YurisEngine::ymv_play(const std::string& rel, int x, int y, std::string* err) {
    Impl& I = *p_;
    std::string key = make_key(rel);
    if (!ends_with(key, ".ymv")) key += ".ymv";
    std::vector<uint8_t> raw;
    if (!I.read_overlay(key, raw)) {
        // YMV files usually sit loose in pac/ next to the YPF archives.
        bool ok = false;
        if (I.src.read_file) ok = I.src.read_file("pac/" + key, raw);
        if (!ok) ok = read_file_utf8(I.src.root + "/pac/" + key, raw);
        if (!ok) {
            if (err) *err = "ymv resource not found in overlay or pac/: " + key;
            return false;
        }
    }
    YurisYmvInfo info;
    if (!yuris_ymv_parse(raw.data(), raw.size(), info)) {
        if (err) *err = "bad YSMV container: " + key;
        return false;
    }
    I.ymv_raw = std::move(raw);
    I.ymv_info = info;
    I.ymv_x = x;
    I.ymv_y = y;
    I.ymv_decoded_index = -1;
    I.ymv_img = Image();
    I.stats.ymv_overlay = key;
    I.log_line("ymv overlay " + key + " frames=" + std::to_string(info.frames) + " " + std::to_string(info.width) + "x" +
               std::to_string(info.height) + " fps=" + std::to_string(info.fps) + " alpha_mode=" +
               std::to_string(info.alpha_mode));
    return true;
}

void YurisEngine::ymv_stop() {
    Impl& I = *p_;
    I.ymv_raw.clear();
    I.ymv_info = YurisYmvInfo();
    I.ymv_decoded_index = -1;
    I.ymv_img = Image();
    I.stats.ymv_overlay.clear();
}

REGISTER_ENGINE(YurisEngine, "yuris", "Yu-Ris (YS)")

}  // namespace vgemu

