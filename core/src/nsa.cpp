// VGEmu core — NScripter / ONScripter NSA 归档读取实现
#include "vgemu/nsa.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>

#include "vgemu/fsutil.h"
#include "vgemu/io64.h"

namespace vgemu {
namespace {

std::string norm_name(const std::string& s) {
    std::string o;
    o.reserve(s.size());
    for (unsigned char c : s) {
        if (c == '\\') o.push_back('/');
        else o.push_back((char)std::tolower(c));
    }
    return o;
}

std::string lower_ext(const std::string& name) {
    size_t dot = name.find_last_of('.');
    if (dot == std::string::npos) return {};
    std::string e = name.substr(dot + 1);
    for (auto& c : e) c = (char)std::tolower((unsigned char)c);
    return e;
}

// MSB 优先位读取器（与 DirectReader::getbit 一致）
struct BitReader {
    const uint8_t* data = nullptr;
    size_t size = 0;
    size_t pos = 0;
    int cur = 0;
    int mask = 0;

    bool getbit(int n, int& out) {
        int x = 0;
        for (int i = 0; i < n; ++i) {
            if (mask == 0) {
                if (pos >= size) return false;
                cur = data[pos++];
                mask = 0x80;
            }
            x = (x << 1) | ((cur & mask) ? 1 : 0);
            mask >>= 1;
        }
        out = x;
        return true;
    }
};

}  // namespace

bool nsa_lzss_decompress(const uint8_t* in, size_t in_size, size_t original_length, std::vector<uint8_t>& out,
                         std::string* err) {
    // DirectReader::decodeLZSS：EI=8 EJ=4 P=1，N=256，F=17
    constexpr int EI = 8, EJ = 4, P = 1;
    constexpr int N = 1 << EI;
    constexpr int F = (1 << EJ) + P;
    BitReader br{in, in_size, 0, 0, 0};
    std::vector<uint8_t> ring((size_t)N, 0);
    int r = N - F;
    out.clear();
    if (original_length) out.reserve(original_length);
    while (original_length == 0 || out.size() < original_length) {
        int flag = 0;
        if (!br.getbit(1, flag)) break;
        if (flag) {
            int c = 0;
            if (!br.getbit(8, c)) break;
            out.push_back((uint8_t)c);
            ring[(size_t)r] = (uint8_t)c;
            r = (r + 1) & (N - 1);
        } else {
            int i = 0, j = 0;
            if (!br.getbit(EI, i)) break;
            if (!br.getbit(EJ, j)) break;
            for (int k = 0; k <= j + 1; ++k) {
                uint8_t c = ring[(size_t)((i + k) & (N - 1))];
                out.push_back(c);
                ring[(size_t)r] = c;
                r = (r + 1) & (N - 1);
                if (original_length && out.size() >= original_length) break;
            }
        }
    }
    if (original_length && out.size() < original_length) {
        if (err) *err = "nsa: LZSS stream truncated";
        return false;
    }
    return true;
}

bool nsa_spb_to_bmp(const uint8_t* in, size_t in_size, std::vector<uint8_t>& bmp, std::string* err) {
    // 参考 DirectReader::decodeSPB：w/h(大端 u16) + 三次 8bit 位流（R/G/B），按 4 像素一组增量+游程
    BitReader br{in, in_size, 0, 0, 0};
    auto fail = [&](const char* m) {
        if (err) *err = m;
        return false;
    };
    int w = 0, h = 0;
    if (!br.getbit(16, w) || !br.getbit(16, h)) return fail("spb: truncated header");
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096) return fail("spb: bad size");
    size_t width = (size_t)w, height = (size_t)h;
    size_t width_pad = (4 - (width * 3) % 4) % 4;
    size_t row = width * 3 + width_pad;
    size_t total = row * height + 54;
    bmp.assign(total, 0);
    bmp[0] = 'B';
    bmp[1] = 'M';
    auto put32 = [&](size_t off, uint32_t v) {
        bmp[off] = (uint8_t)(v & 0xff);
        bmp[off + 1] = (uint8_t)((v >> 8) & 0xff);
        bmp[off + 2] = (uint8_t)((v >> 16) & 0xff);
        bmp[off + 3] = (uint8_t)((v >> 24) & 0xff);
    };
    put32(2, (uint32_t)total);
    put32(10, 54);
    put32(14, 40);
    put32(18, (uint32_t)width);
    put32(22, (uint32_t)height);
    bmp[26] = 1;
    bmp[28] = 24;
    put32(34, (uint32_t)(total - 54));

    std::vector<uint8_t> decomp(width * height + 4, 0);
    for (int ch = 0; ch < 3; ++ch) {
        size_t count = 0;
        int c = 0;
        if (!br.getbit(8, c)) return fail("spb: truncated channel");
        decomp[count++] = (uint8_t)c;
        while (count < width * height) {
            int n = 0;
            if (!br.getbit(3, n)) return fail("spb: truncated stream");
            if (n == 0) {
                for (int k = 0; k < 4 && count < decomp.size(); ++k) decomp[count++] = (uint8_t)c;
                continue;
            }
            int m = 0;
            if (n == 7) {
                int bit = 0;
                if (!br.getbit(1, bit)) return fail("spb: truncated run");
                m = bit + 1;
            } else {
                m = n + 2;
            }
            for (int j = 0; j < 4 && count < decomp.size(); ++j) {
                if (m == 8) {
                    if (!br.getbit(8, c)) return fail("spb: truncated value");
                } else {
                    int k = 0;
                    if (!br.getbit(m, k)) return fail("spb: truncated delta");
                    if (k & 1) c += (k >> 1) + 1;
                    else c -= (k >> 1);
                    c &= 0xff;
                }
                decomp[count++] = (uint8_t)c;
            }
        }
        uint8_t* pbuf = bmp.data() + 54 + row * (height - 1) + (size_t)ch;
        const uint8_t* ps = decomp.data();
        for (size_t j = 0; j < height; ++j) {
            if (j & 1) {
                for (size_t k = 0; k < width; ++k, ps++) {
                    *pbuf = *ps;
                    pbuf -= 3;
                }
                pbuf -= row - 3;
            } else {
                for (size_t k = 0; k < width; ++k, ps++) {
                    *pbuf = *ps;
                    pbuf += 3;
                }
                pbuf -= row + 3;
            }
        }
    }
    return true;
}

void NsaArchive::close() {
    path_.clear();
    entries_.clear();
    base_offset_ = 0;
    open_ = false;
}

bool NsaArchive::open(const std::string& path, std::string* err) {
    close();
    auto fail = [&](const std::string& m) {
        if (err) *err = m;
        close();
        return false;
    };
    // 64 位：先取文件大小，只读取索引区（不整读归档本体），大文件 >2GiB 可正常打开/按偏移读取。
    std::FILE* fp = open_file_utf8(path, "rb");
    if (!fp) return fail("nsa: cannot read " + path);
    if (fseek64(fp, 0, SEEK_END) != 0) { fclose(fp); return fail("nsa: seek failed"); }
    int64_t fsz = ftell64(fp);
    if (fsz < 6) { fclose(fp); return fail("nsa: file too small"); }
    const uint64_t file_size = (uint64_t)fsz;
    if (fseek64(fp, 0, SEEK_SET) != 0) { fclose(fp); return fail("nsa: seek failed"); }
    uint8_t hdr[6];
    if (fread(hdr, 1, 6, fp) != 6) { fclose(fp); return fail("nsa: file too small"); }
    auto be32b = [](const uint8_t* p) -> uint32_t {
        return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
    };
    uint32_t count = ((uint32_t)hdr[0] << 8) | hdr[1];
    uint32_t base_offset = be32b(hdr + 2);
    if (base_offset > file_size) { fclose(fp); return fail("nsa: bad base offset"); }
    const uint64_t kMaxIndex = 256ull << 20;  // 索引读取上限 256MiB（u16 条目数的索引实际远小于此）
    auto read_index = [&](uint64_t extent, std::vector<uint8_t>& data) -> bool {
        if (extent > file_size) extent = file_size;
        if (extent > kMaxIndex) extent = kMaxIndex;
        if (extent < 6) return false;
        data.resize((size_t)extent);
        if (fseek64(fp, 0, SEEK_SET) != 0) return false;
        return fread(data.data(), 1, data.size(), fp) == data.size();
    };
    auto parse_index = [&](const std::vector<uint8_t>& data, std::vector<NsaEntry>& entries, std::string& why) -> bool {
        auto be32 = [&](size_t o) -> uint32_t {
            return ((uint32_t)data[o] << 24) | ((uint32_t)data[o + 1] << 16) | ((uint32_t)data[o + 2] << 8) | data[o + 3];
        };
        size_t pos = 6;
        entries.clear();
        entries.reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            size_t start = pos;
            while (pos < data.size() && data[pos] != 0) ++pos;
            if (pos >= data.size()) { why = "nsa: truncated index (name)"; return false; }
            std::string name((const char*)data.data() + start, pos - start);
            ++pos;  // NUL
            if (pos + 13 > data.size()) { why = "nsa: truncated index (entry)"; return false; }
            NsaEntry e;
            e.name = name;
            e.compression = data[pos++];
            uint32_t off = be32(pos);
            pos += 4;
            e.length = be32(pos);
            pos += 4;
            e.original_length = be32(pos);
            pos += 4;
            e.offset = (uint64_t)off + base_offset;
            // type==0 时按扩展名补判 NBZ / SPB（与引擎 getRegisteredCompressionType 一致）
            if (e.compression == 0) {
                std::string ext = lower_ext(e.name);
                if (ext == "nbz") e.compression = 4;
                else if (ext == "spb") e.compression = 1;
            }
            if (e.offset > file_size) { why = "nsa: entry out of range: " + name; return false; }
            if (e.offset + e.length > file_size) {
                uint64_t rem = file_size - e.offset;
                if (rem < (uint64_t)e.length) e.length = (uint32_t)rem;
            }
            entries.push_back(std::move(e));
        }
        return true;
    };
    std::vector<uint8_t> data;
    std::vector<NsaEntry> entries;
    std::string why;
    // 常规情况索引区止于 base_offset；个别包索引略超出时再放宽到 min(file_size, 256MiB) 重试一次
    bool ok = base_offset >= 6 && read_index(base_offset, data) && parse_index(data, entries, why);
    if (!ok && base_offset < file_size && base_offset < kMaxIndex) {
        why.clear();
        uint64_t wider = std::min<uint64_t>(file_size, kMaxIndex);
        if (read_index(wider, data) && parse_index(data, entries, why)) ok = true;
    }
    fclose(fp);
    if (!ok) return fail(why.empty() ? "nsa: cannot read index" : why);
    path_ = path;
    base_offset_ = base_offset;
    entries_ = std::move(entries);
    open_ = true;
    return true;
}

int NsaArchive::find(const std::string& name) const {
    std::string want = norm_name(name);
    for (size_t i = 0; i < entries_.size(); ++i) {
        if (norm_name(entries_[i].name) == want) return (int)i;
    }
    return -1;
}

bool NsaArchive::read(size_t index, std::vector<uint8_t>& out, std::string* err) const {
    out.clear();
    if (!open_ || index >= entries_.size()) {
        if (err) *err = "nsa: entry index out of range";
        return false;
    }
    const NsaEntry& e = entries_[index];
    std::vector<uint8_t> raw(e.length);
    if (e.length) {
        std::FILE* fp = open_file_utf8(path_, "rb");
        if (!fp) {
            if (err) *err = "nsa: cannot open " + path_;
            return false;
        }
        if (fseek64(fp, (int64_t)e.offset, SEEK_SET) != 0) {
            std::fclose(fp);
            if (err) *err = "nsa: seek failed for " + e.name;
            return false;
        }
        size_t got = std::fread(raw.data(), 1, e.length, fp);
        std::fclose(fp);
        if (got != e.length) {
            if (err) *err = "nsa: short read for " + e.name;
            return false;
        }
    }
    switch (e.compression) {
        case 0:
            out = std::move(raw);
            return true;
        case 2: {
            size_t want = e.original_length ? e.original_length : e.length * 8;
            return nsa_lzss_decompress(raw.data(), raw.size(), want, out, err);
        }
        case 1: {
            std::vector<uint8_t> bmp;
            if (!nsa_spb_to_bmp(raw.data(), raw.size(), bmp, err)) return false;
            out = std::move(bmp);
            return true;
        }
        case 4:
            if (err) *err = "nsa: NBZ(bzip2) 压缩条目暂不支持: " + e.name;
            return false;
        default:
            if (err) *err = "nsa: 未知压缩类型 " + std::to_string((int)e.compression) + ": " + e.name;
            return false;
    }
}

bool NsaArchive::read_by_name(const std::string& name, std::vector<uint8_t>& out, std::string* err) const {
    int idx = find(name);
    if (idx < 0) {
        if (err) *err = "nsa: not found: " + name;
        return false;
    }
    return read((size_t)idx, out, err);
}

}  // namespace vgemu
