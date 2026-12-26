// VGEmu core — 最小 WebM / Matroska 解复用器实现（EBML；无第三方、无 GPL）
//   R12-14：解析层改为经 WebmByteSource 随机访问（内存或文件）；open_file 默认流式，
//   只在内存保留包索引 + 256KB 读缓存，包载荷按需读入复用缓冲（packet_buf_）。
//   另：BlockGroup.DiscardPadding 解析 + webm_decode_opus（libopus，BSD-3-Clause）。
#include "vgemu/webm_demux.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#ifdef _WIN32
#include <windows.h>  // MultiByteToWideChar + _wfopen/_fseeki64（UTF-8 路径）
#endif

#include "opus.h"
#include "opus_multistream.h"
#include "vgemu/fsutil.h"

namespace vgemu {

// ============================ 随机访问字节源（内存 / 文件流式） ============================
struct WebmByteSource {
    const uint8_t* mem = nullptr;   // 内存模式（open / open_file(load_all=true)）
    size_t mem_size = 0;
    FILE* fp = nullptr;             // 文件模式（流式）：按偏移读取 + 256KB 顺序读缓存
    uint64_t fsize = 0;
    std::vector<uint8_t> cache;
    uint64_t cache_off = 0;
    size_t cache_len = 0;
    static const size_t kCacheBytes = 256 * 1024;

    ~WebmByteSource() {
        if (fp) std::fclose(fp);
        fp = nullptr;
    }
    bool is_file() const { return fp != nullptr; }
    uint64_t size() const { return fp ? fsize : (uint64_t)mem_size; }

    static FILE* open_wide(const std::string& path) {
        FILE* f = nullptr;
#ifdef _WIN32
        int n = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
        if (n > 0) {
            std::wstring w((size_t)n, L'\0');
            MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, &w[0], n);
            f = _wfopen(w.c_str(), L"rb");
        }
#endif
        if (!f) f = std::fopen(path.c_str(), "rb");
        return f;
    }

    bool open_path(const std::string& path) {
        fp = open_wide(path);
        if (!fp) return false;
#ifdef _WIN32
        if (_fseeki64(fp, 0, SEEK_END) != 0) { std::fclose(fp); fp = nullptr; return false; }
        const long long sz = _ftelli64(fp);
#else
        if (fseeko(fp, 0, SEEK_END) != 0) { std::fclose(fp); fp = nullptr; return false; }
        const off_t sz = ftello(fp);
#endif
        if (sz < 0 || seek_to(0) != 0) { std::fclose(fp); fp = nullptr; return false; }
        fsize = (uint64_t)sz;
        return true;
    }
    int seek_to(uint64_t off) {
#ifdef _WIN32
        return _fseeki64(fp, (long long)off, SEEK_SET);
#else
        return fseeko(fp, (off_t)off, SEEK_SET);
#endif
    }

    bool file_read(uint64_t off, void* dst, size_t n) {
        if (seek_to(off) != 0) return false;
        return std::fread(dst, 1, n, fp) == n;
    }
    bool fill_cache(uint64_t off) {
        const uint64_t rem = fsize > off ? fsize - off : 0;
        const size_t want = (size_t)std::min<uint64_t>(kCacheBytes, rem);
        if (cache.size() < want) cache.resize(want);
        cache_off = off;
        cache_len = 0;
        if (want == 0) return true;
        if (!file_read(off, cache.data(), want)) return false;
        cache_len = want;
        return true;
    }
    // 精确读取 [off, off+n)。越界/IO 失败返回 false。
    bool read_at(uint64_t off, void* dst, size_t n) {
        if (n == 0) return true;
        if (!fp) {
            if (off > (uint64_t)mem_size || n > (uint64_t)mem_size - off) return false;
            std::memcpy(dst, mem + (size_t)off, n);
            return true;
        }
        if (off > fsize || n > fsize - off) return false;
        if (n < kCacheBytes) {
            if (!(off >= cache_off && off + n <= cache_off + cache_len)) {
                if (!fill_cache(off)) return false;
            }
            if (off >= cache_off && off + n <= cache_off + cache_len) {
                std::memcpy(dst, cache.data() + (size_t)(off - cache_off), n);
                return true;
            }
        }
        return file_read(off, dst, n);
    }
    // 取 [off, off+len) 的连续可读指针：内存模式零拷贝指向 mem；文件模式读入 tmp（≤256MB 保护）。
    bool read_span(uint64_t off, uint64_t len, std::vector<uint8_t>& tmp, const uint8_t*& ptr) {
        if (!fp) {
            if (off > (uint64_t)mem_size || len > (uint64_t)mem_size - off) return false;
            ptr = mem + (size_t)off;
            return true;
        }
        if (off > fsize || len > fsize - off || len > (256ull << 20)) return false;
        tmp.resize((size_t)len);
        if (len && !read_at(off, tmp.data(), (size_t)len)) return false;
        ptr = tmp.empty() ? nullptr : tmp.data();
        return true;
    }
};

namespace {

// EBML / Matroska 元素 ID
constexpr uint32_t ID_EBML = 0x1A45DFA3u;
constexpr uint32_t ID_DocType = 0x4282u;
constexpr uint32_t ID_Segment = 0x18538067u;
constexpr uint32_t ID_SeekHead = 0x114D9B74u;
constexpr uint32_t ID_Info = 0x1549A966u;
constexpr uint32_t ID_TimestampScale = 0x2AD7B1u;
constexpr uint32_t ID_Duration = 0x4489u;
constexpr uint32_t ID_MuxingApp = 0x4D80u;
constexpr uint32_t ID_WritingApp = 0x5741u;
constexpr uint32_t ID_Tracks = 0x1654AE6Bu;
constexpr uint32_t ID_TrackEntry = 0xAEu;
constexpr uint32_t ID_TrackNumber = 0xD7u;
constexpr uint32_t ID_TrackType = 0x83u;
constexpr uint32_t ID_DefaultDuration = 0x23E383u;
constexpr uint32_t ID_Name = 0x536Eu;
constexpr uint32_t ID_Language = 0x22B59Cu;
constexpr uint32_t ID_CodecID = 0x86u;
constexpr uint32_t ID_CodecPrivate = 0x63A2u;
constexpr uint32_t ID_Video = 0xE0u;
constexpr uint32_t ID_PixelWidth = 0xB0u;
constexpr uint32_t ID_PixelHeight = 0xBAu;
constexpr uint32_t ID_DisplayWidth = 0x54B0u;
constexpr uint32_t ID_DisplayHeight = 0x54BAu;
constexpr uint32_t ID_Colour = 0x55B0u;
constexpr uint32_t ID_MatrixCoefficients = 0x55B1u;
constexpr uint32_t ID_BitsPerChannel = 0x55B2u;
constexpr uint32_t ID_ChromaSubsamplingHorz = 0x55B3u;
constexpr uint32_t ID_ChromaSubsamplingVert = 0x55B4u;
constexpr uint32_t ID_Range = 0x55B9u;
constexpr uint32_t ID_TransferCharacteristics = 0x55BAu;
constexpr uint32_t ID_Primaries = 0x55BBu;
constexpr uint32_t ID_Audio = 0xE1u;
constexpr uint32_t ID_SamplingFrequency = 0xB5u;
constexpr uint32_t ID_Channels = 0x9Fu;
constexpr uint32_t ID_BitDepth = 0x6264u;
constexpr uint32_t ID_Cluster = 0x1F43B675u;
constexpr uint32_t ID_ClusterTimestamp = 0xE7u;
constexpr uint32_t ID_SimpleBlock = 0xA3u;
constexpr uint32_t ID_BlockGroup = 0xA0u;
constexpr uint32_t ID_Block = 0xA1u;
constexpr uint32_t ID_BlockDuration = 0x9Bu;
constexpr uint32_t ID_ReferenceBlock = 0xFBu;
constexpr uint32_t ID_DiscardPadding = 0x75A2u;  // R12：BlockGroup.DiscardPadding（signed int，纳秒）
constexpr uint32_t ID_Cues = 0x1C53BB6Bu;
constexpr uint32_t ID_Chapters = 0x1043A770u;
constexpr uint32_t ID_Tags = 0x1254C367u;
constexpr uint32_t ID_Attachments = 0x1941A469u;

struct Cursor {
    const uint8_t* d = nullptr;
    size_t n = 0;
    size_t pos = 0;
};

// 读取元素 ID（保留 marker 位，1..4 字节）
bool read_id(Cursor& c, uint32_t& id) {
    if (c.pos >= c.n) return false;
    uint8_t b = c.d[c.pos];
    if (b == 0) return false;
    int l = 1;
    uint8_t mask = 0x80;
    while (l <= 4 && !(b & mask)) {
        mask >>= 1;
        ++l;
    }
    if (l > 4 || c.pos + (size_t)l > c.n) return false;
    uint32_t v = 0;
    for (int i = 0; i < l; ++i) v = (v << 8) | (uint32_t)c.d[c.pos + i];
    id = v;
    c.pos += (size_t)l;
    return true;
}

// 读取 EBML 变长整数（去 marker）；all-ones 表示 unknown size
bool read_vint(Cursor& c, uint64_t& val, bool& unknown) {
    if (c.pos >= c.n) return false;
    uint8_t b = c.d[c.pos];
    if (b == 0) return false;
    int l = 1;
    uint8_t mask = 0x80;
    while (l <= 8 && !(b & mask)) {
        mask >>= 1;
        ++l;
    }
    if (l > 8 || c.pos + (size_t)l > c.n) return false;
    uint64_t v = (uint64_t)(b & (uint8_t)(mask - 1));
    for (int i = 1; i < l; ++i) v = (v << 8) | (uint64_t)c.d[c.pos + (size_t)i];
    const uint64_t allones = (1ULL << (7 * l)) - 1ULL;
    unknown = (v == allones);
    val = unknown ? 0 : v;
    c.pos += (size_t)l;
    return true;
}

bool read_header(Cursor& c, uint32_t& id, uint64_t& size, bool& unknown) {
    Cursor save = c;
    if (!read_id(c, id)) {
        c = save;
        return false;
    }
    if (id == 0) {
        c = save;
        return false;
    }
    if (!read_vint(c, size, unknown)) {
        c = save;
        return false;
    }
    return true;
}

// 从随机访问源在 pos 处读一个元素头（id + vint 大小），限制在 [pos, end) 内；payload = 负载起始偏移。
bool read_header_at(WebmByteSource& src, uint64_t pos, uint64_t end, uint32_t& id, uint64_t& size, bool& unknown,
                    uint64_t& payload) {
    if (pos >= end) return false;
    const uint64_t avail = std::min<uint64_t>(12, end - pos);  // 最大头 4B id + 8B vint
    uint8_t b[12];
    if (!src.read_at(pos, b, (size_t)avail)) return false;
    Cursor c{b, (size_t)avail, 0};
    uint32_t i = 0;
    uint64_t sz = 0;
    bool u = false;
    if (!read_header(c, i, sz, u)) return false;
    id = i;
    size = sz;
    unknown = u;
    payload = pos + c.pos;
    return true;
}

uint64_t read_uint(const uint8_t* p, size_t n) {
    uint64_t v = 0;
    for (size_t i = 0; i < n && i < 8; ++i) v = (v << 8) | (uint64_t)p[i];
    return v;
}

int64_t read_sint(const uint8_t* p, size_t n) {
    uint64_t v = read_uint(p, n);
    if (n > 0 && n < 8) {
        const uint64_t sign = 1ULL << (8 * n - 1);
        if (v & sign) v |= ~((1ULL << (8 * n)) - 1ULL);
    }
    return (int64_t)v;
}

double read_float(const uint8_t* p, size_t n) {
    if (n == 4) {
        uint32_t u = (uint32_t)read_uint(p, 4);
        float f;
        std::memcpy(&f, &u, 4);
        return (double)f;
    }
    if (n == 8) {
        uint64_t u = read_uint(p, 8);
        double d;
        std::memcpy(&d, &u, 8);
        return d;
    }
    return 0.0;
}

std::string read_str(const uint8_t* p, size_t n) {
    size_t m = n;
    while (m > 0 && p[m - 1] == 0) --m;
    return std::string((const char*)p, m);
}

bool is_cluster_child(uint32_t id) {
    switch (id) {
        case ID_ClusterTimestamp:
        case 0x5854u:  // SilentTracks
        case 0xA7u:    // Position
        case 0xABu:    // PrevSize
        case ID_SimpleBlock:
        case ID_BlockGroup:
        case 0xAFu:    // EncryptedBlock
        case 0xECu:    // Void
        case 0xBFu:    // CRC-32
            return true;
        default:
            return false;
    }
}

struct ParseState {
    WebmByteSource* src = nullptr;
    WebmFileInfo info;
    std::vector<WebmEntry> entries;
    int bad_blocks = 0;
};

// 解析 SimpleBlock / Block 的负载（d 为缓冲区首字节；off/len 为块负载在缓冲区内的范围）：
// track vint、rel int16、flags、可选 lacing。frames 为相对缓冲区 d 的 (offset, size)。
bool parse_block(const uint8_t* d, size_t n, size_t off, size_t len, uint32_t& track, int16_t& rel, uint8_t& flags,
                 std::vector<std::pair<size_t, size_t>>& frames) {
    frames.clear();
    if (off + len > n || len < 4) return false;
    const uint8_t* p = d + off;
    Cursor c{p, len, 0};
    uint64_t tnum = 0;
    bool unk = false;
    if (!read_vint(c, tnum, unk) || unk || tnum == 0) return false;
    if (c.pos + 3 > len) return false;
    track = (uint32_t)tnum;
    rel = (int16_t)((uint16_t)p[c.pos] << 8 | p[c.pos + 1]);
    flags = p[c.pos + 2];
    c.pos += 3;
    const int lacing = (flags >> 1) & 3;
    size_t nframes = 1;
    if (lacing != 0) {
        if (c.pos >= len) return false;
        nframes = (size_t)p[c.pos++] + 1;
    }
    std::vector<size_t> sizes;
    if (lacing == 0) {
        sizes.push_back(len - c.pos);
    } else if (lacing == 1) {
        // Xiph lacing
        size_t total = 0;
        for (size_t i = 0; i + 1 < nframes; ++i) {
            size_t s = 0;
            for (;;) {
                if (c.pos >= len) return false;
                uint8_t b = p[c.pos++];
                s += b;
                if (b != 255) break;
            }
            sizes.push_back(s);
            total += s;
        }
        const size_t rem = len - c.pos;
        if (total > rem) return false;
        sizes.push_back(rem - total);
    } else if (lacing == 2) {
        // fixed-size lacing
        const size_t rem = len - c.pos;
        if (rem % nframes != 0) return false;
        for (size_t i = 0; i < nframes; ++i) sizes.push_back(rem / nframes);
    } else {
        // EBML lacing
        size_t total = 0;
        uint64_t first = 0;
        bool u2 = false;
        if (!read_vint(c, first, u2) || u2) return false;
        sizes.push_back((size_t)first);
        total += (size_t)first;
        for (size_t i = 1; i + 1 < nframes; ++i) {
            // signed vint：value - (2^(7*len-1) - 1)
            size_t start_pos = c.pos;
            uint64_t sv = 0;
            bool u3 = false;
            if (!read_vint(c, sv, u3) || u3) return false;
            const size_t vlen = c.pos - start_pos;
            const int64_t bias = (int64_t)((1ULL << (7 * vlen - 1)) - 1ULL);
            const int64_t delta = (int64_t)sv - bias;
            const int64_t next = (int64_t)sizes.back() + delta;
            if (next < 0) return false;
            sizes.push_back((size_t)next);
            total += (size_t)next;
        }
        const size_t rem = len - c.pos;
        if (total > rem) return false;
        sizes.push_back(rem - total);
    }
    size_t cur = off + c.pos;
    for (size_t s : sizes) {
        frames.push_back({cur, s});
        cur += s;
    }
    return true;
}

void add_frames(ParseState& st, uint64_t cluster_tc, uint32_t track, int16_t rel, uint8_t flags, bool key_override,
                bool use_override, int64_t dur_units, uint64_t base_off, int64_t discard_pad_ns,
                const std::vector<std::pair<size_t, size_t>>& frames) {
    size_t before = st.entries.size();
    for (const auto& fr : frames) {
        WebmEntry e;
        e.track = track;
        e.pts_units = (int64_t)cluster_tc + (int64_t)rel;
        e.dur_units = dur_units;
        e.discard_padding_ns = discard_pad_ns;
        e.key = (flags & 0x80) != 0;
        e.invisible = (flags & 0x08) != 0;
        e.discardable = (flags & 0x01) != 0;
        e.off = (size_t)(base_off + (uint64_t)fr.first);
        e.size = fr.second;
        st.entries.push_back(e);
    }
    if (use_override) {
        for (size_t i = before; i < st.entries.size(); ++i) st.entries[i].key = key_override;
    }
}

// 解析 BlockGroup 负载（buf 为 BlockGroup 元素负载；abs_off 为 buf 在文件/内存中的绝对偏移）
void parse_block_group(ParseState& st, uint64_t cluster_tc, uint64_t abs_off, const uint8_t* d, size_t len) {
    Cursor c{d, len, 0};
    bool have_block = false, has_ref = false;
    uint32_t track = 0;
    int16_t rel = 0;
    uint8_t flags = 0;
    int64_t dur_units = 0;
    int64_t discard_pad_ns = 0;
    std::vector<std::pair<size_t, size_t>> frames;
    while (c.pos < len) {
        uint32_t id;
        uint64_t sz;
        bool unk;
        Cursor save = c;
        if (!read_header(c, id, sz, unk) || unk) break;
        size_t p = c.pos;
        if (sz > len - p) {
            c = save;
            break;
        }
        if (id == ID_Block) {
            if (parse_block(d, len, p, (size_t)sz, track, rel, flags, frames)) have_block = true;
        } else if (id == ID_BlockDuration) {
            dur_units = (int64_t)read_uint(d + p, (size_t)sz);
        } else if (id == ID_ReferenceBlock) {
            has_ref = true;
        } else if (id == ID_DiscardPadding) {
            discard_pad_ns = read_sint(d + p, (size_t)sz);
        }
        c.pos = p + (size_t)sz;
    }
    if (have_block)
        add_frames(st, cluster_tc, track, rel, flags, !has_ref, true, dur_units, abs_off, discard_pad_ns, frames);
    else
        ++st.bad_blocks;
}

// 解析 Cluster；返回解析停止位置（已知大小 Cluster 为 end；未知大小 Cluster 遇非子元素时停在
// 下一个顶层元素头之前，由 Segment 循环继续读取）。
uint64_t parse_cluster(ParseState& st, uint64_t start, uint64_t end, bool unknown_cluster) {
    WebmByteSource& src = *st.src;
    uint64_t pos = start;
    uint64_t tc = 0;
    std::vector<uint8_t> tmp;
    std::vector<std::pair<size_t, size_t>> frames;
    while (pos < end) {
        uint32_t id;
        uint64_t sz;
        bool unk;
        uint64_t p;
        if (!read_header_at(src, pos, end, id, sz, unk, p)) break;
        if (unknown_cluster && !is_cluster_child(id)) break;
        if (unk || sz > end - p) break;
        if (id == ID_ClusterTimestamp) {
            uint8_t b[8];
            const size_t n = (size_t)std::min<uint64_t>(sz, 8);
            if (n && src.read_at(p, b, n)) tc = read_uint(b, n);
        } else if (id == ID_SimpleBlock) {
            const uint8_t* bp = nullptr;
            if (src.read_span(p, sz, tmp, bp)) {
                uint32_t track = 0;
                int16_t rel = 0;
                uint8_t flags = 0;
                if (parse_block(bp, (size_t)sz, 0, (size_t)sz, track, rel, flags, frames))
                    add_frames(st, tc, track, rel, flags, false, false, 0, p, 0, frames);
                else
                    ++st.bad_blocks;
            } else {
                ++st.bad_blocks;
            }
        } else if (id == ID_BlockGroup) {
            const uint8_t* bp = nullptr;
            if (src.read_span(p, sz, tmp, bp))
                parse_block_group(st, tc, p, bp, (size_t)sz);
            else
                ++st.bad_blocks;
        }
        pos = p + sz;
    }
    return pos;
}

// ---- Tracks / Info / EBML 头子解析（作用于连续缓冲区 d[off..off+len)）----
void parse_colour(const uint8_t* d, size_t n, WebmTrackInfo& t, size_t off, size_t len) {
    (void)n;
    t.has_colour = true;
    Cursor c{d, off + len, off};
    while (c.pos < off + len) {
        uint32_t id;
        uint64_t sz;
        bool unk;
        Cursor save = c;
        if (!read_header(c, id, sz, unk) || unk) break;
        size_t p = c.pos;
        if (sz > off + len - p) {
            c = save;
            break;
        }
        uint32_t v = (uint32_t)read_uint(d + p, (size_t)sz);
        switch (id) {
            case ID_MatrixCoefficients: t.matrix_coefficients = v; break;
            case ID_Range: t.range = v; break;
            case ID_TransferCharacteristics: t.transfer_characteristics = v; break;
            case ID_Primaries: t.primaries = v; break;
            case ID_ChromaSubsamplingHorz: t.chroma_subsampling_horz = v; break;
            case ID_ChromaSubsamplingVert: t.chroma_subsampling_vert = v; break;
            case ID_BitsPerChannel: t.bits_per_channel = v; break;
            default: break;
        }
        c.pos = p + (size_t)sz;
    }
}

void parse_video(const uint8_t* d, size_t n, WebmTrackInfo& t, size_t off, size_t len) {
    (void)n;
    Cursor c{d, off + len, off};
    while (c.pos < off + len) {
        uint32_t id;
        uint64_t sz;
        bool unk;
        Cursor save = c;
        if (!read_header(c, id, sz, unk) || unk) break;
        size_t p = c.pos;
        if (sz > off + len - p) {
            c = save;
            break;
        }
        if (id == ID_PixelWidth) t.width = (int)read_uint(d + p, (size_t)sz);
        else if (id == ID_PixelHeight) t.height = (int)read_uint(d + p, (size_t)sz);
        else if (id == ID_DisplayWidth) t.display_width = (int)read_uint(d + p, (size_t)sz);
        else if (id == ID_DisplayHeight) t.display_height = (int)read_uint(d + p, (size_t)sz);
        else if (id == ID_Colour) parse_colour(d, n, t, p, (size_t)sz);
        c.pos = p + (size_t)sz;
    }
}

void parse_audio(const uint8_t* d, size_t n, WebmTrackInfo& t, size_t off, size_t len) {
    (void)n;
    Cursor c{d, off + len, off};
    while (c.pos < off + len) {
        uint32_t id;
        uint64_t sz;
        bool unk;
        Cursor save = c;
        if (!read_header(c, id, sz, unk) || unk) break;
        size_t p = c.pos;
        if (sz > off + len - p) {
            c = save;
            break;
        }
        if (id == ID_SamplingFrequency) t.sample_rate = read_float(d + p, (size_t)sz);
        else if (id == ID_Channels) t.channels = (int)read_uint(d + p, (size_t)sz);
        else if (id == ID_BitDepth) t.bit_depth = (int)read_uint(d + p, (size_t)sz);
        c.pos = p + (size_t)sz;
    }
}

void parse_track_entry(const uint8_t* d, size_t n, WebmFileInfo& info, size_t off, size_t len) {
    WebmTrackInfo t;
    Cursor c{d, off + len, off};
    while (c.pos < off + len) {
        uint32_t id;
        uint64_t sz;
        bool unk;
        Cursor save = c;
        if (!read_header(c, id, sz, unk) || unk) break;
        size_t p = c.pos;
        if (sz > off + len - p) {
            c = save;
            break;
        }
        switch (id) {
            case ID_TrackNumber: t.number = (uint32_t)read_uint(d + p, (size_t)sz); break;
            case ID_TrackType: t.type = (uint32_t)read_uint(d + p, (size_t)sz); break;
            case ID_DefaultDuration: t.default_duration_ns = read_uint(d + p, (size_t)sz); break;
            case ID_Name: t.name = read_str(d + p, (size_t)sz); break;
            case ID_Language: t.language = read_str(d + p, (size_t)sz); break;
            case ID_CodecID: t.codec_id = read_str(d + p, (size_t)sz); break;
            case ID_CodecPrivate: t.codec_private.assign(d + p, d + p + (size_t)sz); break;
            case ID_Video: parse_video(d, n, t, p, (size_t)sz); break;
            case ID_Audio: parse_audio(d, n, t, p, (size_t)sz); break;
            default: break;
        }
        c.pos = p + (size_t)sz;
    }
    if (t.number != 0) info.tracks.push_back(std::move(t));
}

void parse_tracks(const uint8_t* d, size_t n, WebmFileInfo& info, size_t off, size_t len) {
    Cursor c{d, off + len, off};
    while (c.pos < off + len) {
        uint32_t id;
        uint64_t sz;
        bool unk;
        Cursor save = c;
        if (!read_header(c, id, sz, unk) || unk) break;
        size_t p = c.pos;
        if (sz > off + len - p) {
            c = save;
            break;
        }
        if (id == ID_TrackEntry) parse_track_entry(d, n, info, p, (size_t)sz);
        c.pos = p + (size_t)sz;
    }
}

void parse_info(const uint8_t* d, size_t n, WebmFileInfo& info, size_t off, size_t len) {
    (void)n;
    Cursor c{d, off + len, off};
    while (c.pos < off + len) {
        uint32_t id;
        uint64_t sz;
        bool unk;
        Cursor save = c;
        if (!read_header(c, id, sz, unk) || unk) break;
        size_t p = c.pos;
        if (sz > off + len - p) {
            c = save;
            break;
        }
        if (id == ID_TimestampScale) {
            uint64_t ts = read_uint(d + p, (size_t)sz);
            if (ts > 0 && ts <= 4000000000ULL) info.timestamp_scale_ns = (uint32_t)ts;
        } else if (id == ID_Duration) {
            info.duration_ms = read_float(d + p, (size_t)sz);
        } else if (id == ID_MuxingApp) {
            info.muxing_app = read_str(d + p, (size_t)sz);
        } else if (id == ID_WritingApp) {
            info.writing_app = read_str(d + p, (size_t)sz);
        }
        c.pos = p + (size_t)sz;
    }
}

void parse_ebml(const uint8_t* d, size_t n, WebmFileInfo& info, size_t off, size_t len) {
    (void)n;
    Cursor c{d, off + len, off};
    while (c.pos < off + len) {
        uint32_t id;
        uint64_t sz;
        bool unk;
        Cursor save = c;
        if (!read_header(c, id, sz, unk) || unk) break;
        size_t p = c.pos;
        if (sz > off + len - p) {
            c = save;
            break;
        }
        if (id == ID_DocType) info.doc_type = read_str(d + p, (size_t)sz);
        c.pos = p + (size_t)sz;
    }
}

}  // namespace

WebmDemuxer::WebmDemuxer() = default;
WebmDemuxer::~WebmDemuxer() = default;

void WebmDemuxer::close() {
    src_.reset();
    data_.clear();
    data_.shrink_to_fit();
    packet_buf_.clear();
    packet_buf_.shrink_to_fit();
    info_ = WebmFileInfo{};
    entries_.clear();
    entries_.shrink_to_fit();
    track_entries_.clear();
    track_cursor_.clear();
    all_cursor_ = 0;
    valid_ = false;
    file_backed_ = false;
    format_ = "webm";
}

bool WebmDemuxer::open(const uint8_t* data, size_t size, std::string* err) {
    close();
    if (!data || size < 8) {
        if (err) *err = "webm: empty or too small";
        return false;
    }
    data_.assign(data, data + size);
    std::unique_ptr<WebmByteSource> src(new WebmByteSource());
    src->mem = data_.data();
    src->mem_size = data_.size();
    src_ = std::move(src);
    file_backed_ = false;
    const bool ok = parse(err);
    if (!ok) {
        close();
        return false;
    }
    valid_ = true;
    format_ = info_.doc_type.empty() ? std::string("webm") : info_.doc_type;
    return true;
}

bool WebmDemuxer::open_file(const std::string& path, std::string* err, bool load_all) {
    if (load_all) {
        // R11 行为：整文件读入内存（packet.data 在 close 前一直有效）
        std::vector<uint8_t> buf;
        if (!read_file_utf8(path, buf) || buf.size() < 8) {
            if (err) *err = "webm: cannot read file: " + path;
            return false;
        }
        return open(buf.data(), buf.size(), err);
    }
    close();
    std::unique_ptr<WebmByteSource> src(new WebmByteSource());
    if (!src->open_path(path) || src->size() < 8) {
        if (err) *err = "webm: cannot read file: " + path;
        return false;
    }
    src_ = std::move(src);
    file_backed_ = true;
    if (!parse(err)) {
        close();
        return false;
    }
    valid_ = true;
    format_ = info_.doc_type.empty() ? std::string("webm") : info_.doc_type;
    if (err) err->clear();
    return true;
}

bool WebmDemuxer::parse(std::string* err) {
    WebmByteSource& src = *src_;
    const uint64_t n = src.size();
    ParseState st;
    st.src = &src;
    uint64_t pos = 0;
    bool saw_seg = false;
    std::vector<uint8_t> tmp;
    while (pos < n) {
        uint32_t id;
        uint64_t sz;
        bool unk;
        uint64_t payload;
        if (!read_header_at(src, pos, n, id, sz, unk, payload)) break;
        if (id == ID_EBML) {
            if (unk || sz > n - payload) break;
            const uint8_t* bp = nullptr;
            if (src.read_span(payload, sz, tmp, bp)) parse_ebml(bp, (size_t)sz, st.info, 0, (size_t)sz);
            pos = payload + sz;
        } else if (id == ID_Segment) {
            saw_seg = true;
            const uint64_t seg_end = unk ? n : (sz > n - payload ? n : payload + sz);
            uint64_t sp = payload;
            while (sp < seg_end) {
                uint32_t sid;
                uint64_t ssz;
                bool sunk;
                uint64_t spay;
                if (!read_header_at(src, sp, seg_end, sid, ssz, sunk, spay)) break;
                if (sid == ID_Info || sid == ID_Tracks) {
                    if (sunk || ssz > seg_end - spay) break;
                    const uint8_t* bp = nullptr;
                    if (src.read_span(spay, ssz, tmp, bp)) {
                        if (sid == ID_Info)
                            parse_info(bp, (size_t)ssz, st.info, 0, (size_t)ssz);
                        else
                            parse_tracks(bp, (size_t)ssz, st.info, 0, (size_t)ssz);
                    }
                    sp = spay + ssz;
                } else if (sid == ID_Cluster) {
                    const uint64_t cend = sunk ? seg_end : (ssz > seg_end - spay ? seg_end : spay + ssz);
                    const uint64_t before = spay;
                    const uint64_t stop = parse_cluster(st, spay, cend, sunk);
                    sp = sunk ? stop : cend;
                    if (sp <= before) break;  // 未知大小 Cluster 未消耗任何子元素 → 防止死循环
                } else {
                    if (sunk) break;
                    if (ssz > seg_end - spay) break;
                    sp = spay + ssz;
                }
            }
            pos = seg_end;
        } else {
            if (unk) break;
            if (sz > n - payload) break;
            pos = payload + sz;
        }
    }
    if (!saw_seg) {
        if (err) *err = "webm: no Segment element";
        return false;
    }
    if (st.entries.empty() && st.bad_blocks == 0) {
        if (err) *err = "webm: no packets found";
        return false;
    }
    info_ = std::move(st.info);
    entries_ = std::move(st.entries);
    track_entries_.clear();
    for (size_t i = 0; i < entries_.size(); ++i) track_entries_[entries_[i].track].push_back(i);
    track_cursor_.clear();
    all_cursor_ = 0;
    return true;
}

size_t WebmDemuxer::buffered_bytes() const {
    size_t n = data_.capacity() + packet_buf_.capacity();
    if (src_ && src_->fp) n += src_->cache.capacity();
    return n;
}

size_t WebmDemuxer::index_bytes() const {
    size_t n = entries_.capacity() * sizeof(WebmEntry);
    for (const auto& kv : track_entries_) n += kv.second.capacity() * sizeof(size_t) + sizeof(kv);
    return n;
}

uint64_t WebmDemuxer::source_size() const { return src_ ? src_->size() : 0; }

const WebmTrackInfo* WebmDemuxer::find_track(uint32_t number) const {
    for (const auto& t : info_.tracks)
        if (t.number == number) return &t;
    return nullptr;
}

const WebmTrackInfo* WebmDemuxer::first_track_of_type(uint32_t type) const {
    for (const auto& t : info_.tracks)
        if (t.type == type) return &t;
    return nullptr;
}

int WebmDemuxer::video_track_number() const {
    const WebmTrackInfo* t = first_track_of_type(1);
    return t ? (int)t->number : 0;
}

int WebmDemuxer::audio_track_number() const {
    const WebmTrackInfo* t = first_track_of_type(2);
    return t ? (int)t->number : 0;
}

size_t WebmDemuxer::packet_count(uint32_t track) const {
    auto it = track_entries_.find(track);
    return it == track_entries_.end() ? 0 : it->second.size();
}

size_t WebmDemuxer::keyframe_count(uint32_t track) const {
    auto it = track_entries_.find(track);
    if (it == track_entries_.end()) return 0;
    size_t n = 0;
    for (size_t idx : it->second)
        if (entries_[idx].key) ++n;
    return n;
}

uint64_t WebmDemuxer::frame_bytes(uint32_t track) const {
    auto it = track_entries_.find(track);
    if (it == track_entries_.end()) return 0;
    uint64_t n = 0;
    for (size_t idx : it->second) n += entries_[idx].size;
    return n;
}

WebmPacket WebmDemuxer::emit(const Entry& e) {
    WebmPacket p;
    p.track = e.track;
    p.pts_ns = e.pts_units * (int64_t)info_.timestamp_scale_ns;
    if (e.dur_units > 0) {
        p.duration_ns = e.dur_units * (int64_t)info_.timestamp_scale_ns;
    } else {
        const WebmTrackInfo* t = find_track(e.track);
        p.duration_ns = t ? (int64_t)t->default_duration_ns : 0;
    }
    p.keyframe = e.key;
    p.invisible = e.invisible;
    p.discardable = e.discardable;
    p.discard_padding_ns = e.discard_padding_ns;
    if (!file_backed_) {
        // 内存模式：零拷贝指向整段缓冲（close 前有效）
        p.data = data_.data() + e.off;
        p.size = e.size;
        return p;
    }
    // 流式模式：按偏移读入复用缓冲（下一次读取/close 前有效）
    if (e.size == 0) {
        p.data = nullptr;
        p.size = 0;
        return p;
    }
    if (packet_buf_.size() < e.size) packet_buf_.resize(e.size);
    if (src_ && src_->read_at((uint64_t)e.off, packet_buf_.data(), e.size)) {
        p.data = packet_buf_.data();
        p.size = e.size;
    } else {
        p.data = nullptr;
        p.size = 0;
    }
    return p;
}

bool WebmDemuxer::read_next(WebmPacket& out, std::string* err) {
    if (err) err->clear();
    if (all_cursor_ < entries_.size()) {
        out = emit(entries_[all_cursor_++]);
        return true;
    }
    return false;
}

bool WebmDemuxer::read_next_track(uint32_t track, WebmPacket& out) {
    auto it = track_entries_.find(track);
    if (it == track_entries_.end()) return false;
    size_t& cur = track_cursor_[track];
    if (cur >= it->second.size()) return false;
    out = emit(entries_[it->second[cur++]]);
    return true;
}

void WebmDemuxer::rewind() { all_cursor_ = 0; }

void WebmDemuxer::rewind_track(uint32_t track) { track_cursor_[track] = 0; }

bool WebmDemuxer::seek_track_to_keyframe(uint32_t track, size_t key_index) {
    auto it = track_entries_.find(track);
    if (it == track_entries_.end()) return false;
    size_t seen = 0;
    for (size_t i = 0; i < it->second.size(); ++i) {
        if (entries_[it->second[i]].key) {
            if (seen == key_index) {
                track_cursor_[track] = i;
                return true;
            }
            ++seen;
        }
    }
    return false;
}

size_t WebmDemuxer::track_cursor(uint32_t track) const {
    auto it = track_cursor_.find(track);
    return it == track_cursor_.end() ? 0 : it->second;
}

bool webm_build_vpcC(const WebmTrackInfo& track, std::vector<uint8_t>& out) {
    out.clear();
    const auto& cp = track.codec_private;
    // 已是 vpcC FullBox 负载（version=1, flags=0）
    if (cp.size() >= 8 && cp[0] == 1 && cp[1] == 0 && cp[2] == 0 && cp[3] == 0) {
        out = cp;
        if (out.size() < 12) out.resize(12, 0);
        return true;
    }
    uint8_t profile = 0, level = 0, flagsbyte = 0x82;  // 8-bit, 4:2:0 (chroma=1), limited range
    uint8_t prim = 1, transfer = 1, matrix = 1;
    if (cp.size() >= 4) {
        profile = cp[0];
        level = cp[1];
        flagsbyte = cp[2];
        prim = cp[3];
    } else if (!cp.empty()) {
        profile = cp[0] & 0x3Fu;
    }
    if (track.has_colour) {
        if (track.primaries) prim = (uint8_t)track.primaries;
        if (track.transfer_characteristics) transfer = (uint8_t)track.transfer_characteristics;
        if (track.matrix_coefficients) matrix = (uint8_t)track.matrix_coefficients;
    }
    out = {0x01, 0x00, 0x00, 0x00, profile, level, flagsbyte, prim, transfer, matrix, 0x00, 0x00};
    return true;
}

bool webm_build_av1C(const WebmTrackInfo& track, std::vector<uint8_t>& out) {
    out.clear();
    if (track.codec_private.size() >= 4) {
        out = track.codec_private;
        return true;
    }
    // marker=1 version=1, seq_profile=0/level=0, 4:2:0 8-bit (chroma_subsampling_x=1,y=1), no delay
    out = {0x81, 0x00, 0x0C, 0x00};
    return true;
}

std::string webm_codec_fourcc(const std::string& codec_id) {
    if (codec_id == "V_VP9") return "vp09";
    if (codec_id == "V_AV1") return "av01";
    if (codec_id == "V_VP8") return "vp08";
    if (codec_id == "V_MPEG4/ISO/AVC") return "avc1";
    if (codec_id == "V_MPEGH/ISO/HEVC") return "hvc1";
    return std::string();
}

// ============================ R12：A_OPUS → libopus → 交错 int16 PCM ============================
namespace {

// 纳秒 → 48kHz 采样数（四舍五入；负值先取绝对值，避免 INT64_MIN 溢出）
uint64_t opus_ns_to_samples_48k(int64_t ns) {
    if (ns == 0) return 0;
    const uint64_t mag = ns > 0 ? (uint64_t)ns : ((uint64_t)(-(ns + 1)) + 1ull);
    return (mag * 48ull + 500000ull) / 1000000ull;
}

}  // namespace

bool webm_decode_opus(WebmDemuxer& dm, uint32_t track, OggPcm& out, double max_seconds, std::string* err) {
    out = OggPcm{};
    auto fail = [&](const std::string& m) {
        if (err) *err = m;
        return false;
    };
    if (err) err->clear();
    if (!dm.valid()) return fail("opus: demuxer not open");
    const WebmTrackInfo* t = track ? dm.find_track(track) : nullptr;
    if (!t) {
        for (const auto& tr : dm.info().tracks) {
            if (tr.type == 2 && tr.codec_id == "A_OPUS") {
                t = &tr;
                break;
            }
        }
    }
    if (!t) return fail("opus: no A_OPUS track");
    if (t->codec_id != "A_OPUS") return fail("opus: track codec is " + t->codec_id + " (expected A_OPUS)");
    const std::vector<uint8_t>& cp = t->codec_private;
    if (cp.size() < 19 || std::memcmp(cp.data(), "OpusHead", 8) != 0)
        return fail("opus: CodecPrivate is missing OpusHead");
    const int channels = (int)cp[9];
    const int pre_skip = (int)cp[10] | ((int)cp[11] << 8);
    const int16_t gain_q8 = (int16_t)((uint16_t)cp[16] | ((uint16_t)cp[17] << 8));
    const int family = (int)cp[18];
    if (channels < 1 || channels > 255) return fail("opus: invalid channel count in OpusHead");
    int streams = 1;
    int coupled = channels - 1;
    std::vector<unsigned char> mapping((size_t)channels, 0);
    for (int i = 1; i < channels; ++i) mapping[(size_t)i] = (unsigned char)i;
    const bool use_ms = (family != 0);
    if (use_ms) {
        if (cp.size() < (size_t)(21 + channels)) return fail("opus: OpusHead too short for mapping family");
        streams = (int)cp[19];
        coupled = (int)cp[20];
        if (streams < 1 || coupled < 0 || coupled > streams) return fail("opus: invalid multistream mapping in OpusHead");
        for (int i = 0; i < channels; ++i) mapping[(size_t)i] = cp[21 + (size_t)i];
    } else if (channels > 2) {
        return fail("opus: mapping family 0 allows only 1-2 channels");
    }

    int oerr = OPUS_OK;
    OpusDecoder* dec1 = nullptr;
    OpusMSDecoder* decm = nullptr;
    if (!use_ms) {
        dec1 = opus_decoder_create(48000, channels, &oerr);
        if (!dec1 || oerr != OPUS_OK) {
            if (dec1) opus_decoder_destroy(dec1);
            return fail("opus: opus_decoder_create failed code=" + std::to_string(oerr));
        }
        if (gain_q8 != 0) opus_decoder_ctl(dec1, OPUS_SET_GAIN((opus_int32)gain_q8));
    } else {
        decm = opus_multistream_decoder_create(48000, channels, streams, coupled, mapping.data(), &oerr);
        if (!decm || oerr != OPUS_OK) {
            if (decm) opus_multistream_decoder_destroy(decm);
            return fail("opus: opus_multistream_decoder_create failed code=" + std::to_string(oerr));
        }
        if (gain_q8 != 0) opus_multistream_decoder_ctl(decm, OPUS_SET_GAIN((opus_int32)gain_q8));
    }

    const int kMaxFrame = 5760;  // 120 ms @ 48kHz（Opus 单包最大时长）
    std::vector<opus_int16> fbuf((size_t)kMaxFrame * (size_t)channels);
    std::vector<int16_t> pcm;
    const size_t max_frames = max_seconds > 0.0 ? (size_t)(max_seconds * 48000.0) : 0;
    size_t packets = 0, ok_packets = 0, bad_packets = 0, header_packets = 0, pad_trimmed_packets = 0;

    dm.rewind_track(t->number);
    WebmPacket p;
    while (dm.read_next_track(t->number, p)) {
        if (p.size == 0 || !p.data) continue;
        // 少数封装把 OpusHead/OpusTags 也放进首个数据块：WebM 规范下应在 CodecPrivate，这里直接跳过
        if (p.size >= 8 && (std::memcmp(p.data, "OpusHead", 8) == 0 || std::memcmp(p.data, "OpusTags", 8) == 0)) {
            ++header_packets;
            continue;
        }
        ++packets;
        int got;
        if (!use_ms)
            got = opus_decode(dec1, p.data, (opus_int32)p.size, fbuf.data(), kMaxFrame, 0);
        else
            got = opus_multistream_decode(decm, p.data, (opus_int32)p.size, fbuf.data(), kMaxFrame, 0);
        if (got < 0) {
            ++bad_packets;
            continue;
        }
        ++ok_packets;
        if (got > 0) {
            size_t skip_head = 0;
            size_t keep = (size_t)got;
            if (p.discard_padding_ns > 0) {
                // 正 DiscardPadding：裁掉本包解码输出的尾部
                const uint64_t trim = opus_ns_to_samples_48k(p.discard_padding_ns);
                if (trim > 0) {
                    keep = trim >= keep ? 0 : keep - (size_t)trim;
                    ++pad_trimmed_packets;
                }
            } else if (p.discard_padding_ns < 0) {
                // 负 DiscardPadding：裁掉本包解码输出的头部
                const uint64_t trim = opus_ns_to_samples_48k(p.discard_padding_ns);
                skip_head = trim >= keep ? keep : (size_t)trim;
                if (trim > 0) ++pad_trimmed_packets;
            }
            if (keep > skip_head) {
                const size_t ch = (size_t)channels;
                pcm.insert(pcm.end(), fbuf.data() + skip_head * ch, fbuf.data() + keep * ch);
            }
        }
    }
    if (dec1) opus_decoder_destroy(dec1);
    if (decm) opus_multistream_decoder_destroy(decm);

    if (pcm.empty()) {
        return fail("opus: no decodable frames (packets=" + std::to_string(packets) + " bad=" + std::to_string(bad_packets) +
                    " header_skip=" + std::to_string(header_packets) + ")");
    }
    const size_t ch = (size_t)channels;
    size_t decoded = pcm.size() / ch;
    // OpusHead pre-skip：从输出开头裁掉（RFC 7845：解码输出前 pre-skip 个 48kHz 采样为编码器预热）
    const size_t start = std::min<size_t>((size_t)(pre_skip > 0 ? pre_skip : 0), decoded);
    if (start) std::memmove(pcm.data(), pcm.data() + start * ch, (decoded - start) * ch * sizeof(int16_t));
    decoded -= start;
    pcm.resize(decoded * ch);
    if (max_frames && decoded > max_frames) {
        decoded = max_frames;
        pcm.resize(decoded * ch);
    }
    if (decoded == 0) return fail("opus: zero samples after pre-skip");
    out.sample_rate = 48000;
    out.channels = channels;
    out.pcm = std::move(pcm);
    (void)ok_packets;
    (void)pad_trimmed_packets;
    return true;
}

}  // namespace vgemu
