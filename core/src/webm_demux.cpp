// VGEmu core — 最小 WebM / Matroska 解复用器实现（EBML；无第三方、无 GPL）
#include "vgemu/webm_demux.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include "vgemu/fsutil.h"

namespace vgemu {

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

uint64_t read_uint(const uint8_t* p, size_t n) {
    uint64_t v = 0;
    for (size_t i = 0; i < n && i < 8; ++i) v = (v << 8) | (uint64_t)p[i];
    return v;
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
    const uint8_t* d = nullptr;
    size_t n = 0;
    WebmFileInfo info;
    std::vector<WebmEntry> entries;
    int bad_blocks = 0;
};

// 解析 SimpleBlock / Block 的负载：track vint、rel int16、flags、可选 lacing
bool parse_block(const uint8_t* d, size_t n, size_t off, size_t len, uint32_t& track, int16_t& rel, uint8_t& flags,
                 std::vector<std::pair<size_t, size_t>>& frames) {
    frames.clear();
    if (off + len > n || len < 4) return false;
    const uint8_t* p = d + off;
    Cursor c{p, len, 0};
    uint64_t tnum = 0;
    bool unk = false;
    if (!read_vint(c, tnum, unk) || unk || tnum == 0) return false;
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
                bool use_override, int64_t dur_units, const std::vector<std::pair<size_t, size_t>>& frames) {
    size_t before = st.entries.size();
    for (const auto& fr : frames) {
        WebmEntry e;
        e.track = track;
        e.pts_units = (int64_t)cluster_tc + (int64_t)rel;
        e.dur_units = dur_units;
        e.key = (flags & 0x80) != 0;
        e.invisible = (flags & 0x08) != 0;
        e.discardable = (flags & 0x01) != 0;
        e.off = fr.first;
        e.size = fr.second;
        st.entries.push_back(e);
    }
    if (use_override) {
        for (size_t i = before; i < st.entries.size(); ++i) st.entries[i].key = key_override;
    }
}

void parse_block_group(ParseState& st, uint64_t cluster_tc, size_t off, size_t len) {
    Cursor c{st.d, off + len, off};
    bool have_block = false, has_ref = false;
    uint32_t track = 0;
    int16_t rel = 0;
    uint8_t flags = 0;
    int64_t dur_units = 0;
    std::vector<std::pair<size_t, size_t>> frames;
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
        if (id == ID_Block) {
            if (parse_block(st.d, st.n, p, (size_t)sz, track, rel, flags, frames)) have_block = true;
        } else if (id == ID_BlockDuration) {
            dur_units = (int64_t)read_uint(st.d + p, (size_t)sz);
        } else if (id == ID_ReferenceBlock) {
            has_ref = true;
        }
        c.pos = p + (size_t)sz;
    }
    if (have_block)
        add_frames(st, cluster_tc, track, rel, flags, !has_ref, true, dur_units, frames);
    else
        ++st.bad_blocks;
}

// 解析 Cluster；返回解析停止位置（已知大小 Cluster 为 end；未知大小 Cluster 遇非子元素时停在
// 下一个顶层元素头之前，由 Segment 循环继续读取）。
size_t parse_cluster(ParseState& st, size_t start, size_t end, bool unknown_cluster) {
    Cursor c{st.d, st.n, start};
    uint64_t tc = 0;
    while (c.pos < end) {
        Cursor save = c;
        uint32_t id;
        uint64_t sz;
        bool unk;
        if (!read_header(c, id, sz, unk)) break;
        if (unknown_cluster && !is_cluster_child(id)) {
            c = save;
            break;
        }
        size_t p = c.pos;
        if (unk || sz > end - p) break;
        if (id == ID_ClusterTimestamp) {
            tc = read_uint(st.d + p, (size_t)sz);
        } else if (id == ID_SimpleBlock) {
            uint32_t track = 0;
            int16_t rel = 0;
            uint8_t flags = 0;
            std::vector<std::pair<size_t, size_t>> frames;
            if (parse_block(st.d, st.n, p, (size_t)sz, track, rel, flags, frames))
                add_frames(st, tc, track, rel, flags, false, false, 0, frames);
            else
                ++st.bad_blocks;
        } else if (id == ID_BlockGroup) {
            parse_block_group(st, tc, p, (size_t)sz);
        }
        c.pos = p + (size_t)sz;
    }
    return c.pos;
}

void parse_colour(ParseState& st, WebmTrackInfo& t, size_t off, size_t len) {
    t.has_colour = true;
    Cursor c{st.d, off + len, off};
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
        uint32_t v = (uint32_t)read_uint(st.d + p, (size_t)sz);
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

void parse_video(ParseState& st, WebmTrackInfo& t, size_t off, size_t len) {
    Cursor c{st.d, off + len, off};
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
        if (id == ID_PixelWidth) t.width = (int)read_uint(st.d + p, (size_t)sz);
        else if (id == ID_PixelHeight) t.height = (int)read_uint(st.d + p, (size_t)sz);
        else if (id == ID_DisplayWidth) t.display_width = (int)read_uint(st.d + p, (size_t)sz);
        else if (id == ID_DisplayHeight) t.display_height = (int)read_uint(st.d + p, (size_t)sz);
        else if (id == ID_Colour) parse_colour(st, t, p, (size_t)sz);
        c.pos = p + (size_t)sz;
    }
}

void parse_audio(ParseState& st, WebmTrackInfo& t, size_t off, size_t len) {
    Cursor c{st.d, off + len, off};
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
        if (id == ID_SamplingFrequency) t.sample_rate = read_float(st.d + p, (size_t)sz);
        else if (id == ID_Channels) t.channels = (int)read_uint(st.d + p, (size_t)sz);
        else if (id == ID_BitDepth) t.bit_depth = (int)read_uint(st.d + p, (size_t)sz);
        c.pos = p + (size_t)sz;
    }
}

void parse_track_entry(ParseState& st, size_t off, size_t len) {
    WebmTrackInfo t;
    Cursor c{st.d, off + len, off};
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
            case ID_TrackNumber: t.number = (uint32_t)read_uint(st.d + p, (size_t)sz); break;
            case ID_TrackType: t.type = (uint32_t)read_uint(st.d + p, (size_t)sz); break;
            case ID_DefaultDuration: t.default_duration_ns = read_uint(st.d + p, (size_t)sz); break;
            case ID_Name: t.name = read_str(st.d + p, (size_t)sz); break;
            case ID_Language: t.language = read_str(st.d + p, (size_t)sz); break;
            case ID_CodecID: t.codec_id = read_str(st.d + p, (size_t)sz); break;
            case ID_CodecPrivate:
                t.codec_private.assign(st.d + p, st.d + p + (size_t)sz);
                break;
            case ID_Video: parse_video(st, t, p, (size_t)sz); break;
            case ID_Audio: parse_audio(st, t, p, (size_t)sz); break;
            default: break;
        }
        c.pos = p + (size_t)sz;
    }
    if (t.number != 0) st.info.tracks.push_back(std::move(t));
}

void parse_tracks(ParseState& st, size_t off, size_t len) {
    Cursor c{st.d, off + len, off};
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
        if (id == ID_TrackEntry) parse_track_entry(st, p, (size_t)sz);
        c.pos = p + (size_t)sz;
    }
}

void parse_info(ParseState& st, size_t off, size_t len) {
    Cursor c{st.d, off + len, off};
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
            uint64_t ts = read_uint(st.d + p, (size_t)sz);
            if (ts > 0 && ts <= 4000000000ULL) st.info.timestamp_scale_ns = (uint32_t)ts;
        } else if (id == ID_Duration) {
            st.info.duration_ms = read_float(st.d + p, (size_t)sz);
        } else if (id == ID_MuxingApp) {
            st.info.muxing_app = read_str(st.d + p, (size_t)sz);
        } else if (id == ID_WritingApp) {
            st.info.writing_app = read_str(st.d + p, (size_t)sz);
        }
        c.pos = p + (size_t)sz;
    }
}

void parse_ebml(ParseState& st, size_t off, size_t len) {
    Cursor c{st.d, off + len, off};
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
        if (id == ID_DocType) st.info.doc_type = read_str(st.d + p, (size_t)sz);
        c.pos = p + (size_t)sz;
    }
}

}  // namespace

WebmDemuxer::WebmDemuxer() = default;
WebmDemuxer::~WebmDemuxer() = default;

void WebmDemuxer::close() {
    data_.clear();
    data_.shrink_to_fit();
    info_ = WebmFileInfo{};
    entries_.clear();
    track_entries_.clear();
    track_cursor_.clear();
    all_cursor_ = 0;
    valid_ = false;
    format_ = "webm";
}

bool WebmDemuxer::open(const uint8_t* data, size_t size, std::string* err) {
    close();
    if (!data || size < 8) {
        if (err) *err = "webm: empty or too small";
        return false;
    }
    data_.assign(data, data + size);
    const bool ok = parse(err);
    if (!ok) {
        close();
        return false;
    }
    valid_ = true;
    format_ = info_.doc_type.empty() ? std::string("webm") : info_.doc_type;
    return true;
}

bool WebmDemuxer::open_file(const std::string& path, std::string* err) {
    std::vector<uint8_t> buf;
    if (!read_file_utf8(path, buf) || buf.size() < 8) {
        if (err) *err = "webm: cannot read file: " + path;
        return false;
    }
    return open(buf.data(), buf.size(), err);
}

bool WebmDemuxer::parse(std::string* err) {
    ParseState st;
    st.d = data_.data();
    st.n = data_.size();
    Cursor c{st.d, st.n, 0};
    bool saw_seg = false;
    while (c.pos < st.n) {
        uint32_t id;
        uint64_t sz;
        bool unk;
        if (!read_header(c, id, sz, unk)) break;
        if (id == ID_EBML) {
            if (unk || sz > st.n - c.pos) break;
            parse_ebml(st, c.pos, (size_t)sz);
            c.pos += (size_t)sz;
        } else if (id == ID_Segment) {
            saw_seg = true;
            const size_t seg_end = unk ? st.n : (sz > st.n - c.pos ? st.n : c.pos + (size_t)sz);
            Cursor sc{st.d, seg_end, c.pos};
            while (sc.pos < seg_end) {
                uint32_t sid;
                uint64_t ssz;
                bool sunk;
                if (!read_header(sc, sid, ssz, sunk)) break;
                if (sid == ID_Info || sid == ID_Tracks) {
                    if (sunk || ssz > seg_end - sc.pos) break;
                    if (sid == ID_Info) parse_info(st, sc.pos, (size_t)ssz);
                    else parse_tracks(st, sc.pos, (size_t)ssz);
                    sc.pos += (size_t)ssz;
                } else if (sid == ID_Cluster) {
                    const size_t cend = sunk ? seg_end : (ssz > seg_end - sc.pos ? seg_end : sc.pos + (size_t)ssz);
                    const size_t before = sc.pos;
                    const size_t stop = parse_cluster(st, sc.pos, cend, sunk);
                    sc.pos = sunk ? stop : cend;
                    if (sc.pos <= before) break;  // 未知大小 Cluster 未消耗任何子元素 → 防止死循环
                } else {
                    if (sunk) break;
                    if (ssz > seg_end - sc.pos) break;
                    sc.pos += (size_t)ssz;
                }
            }
            c.pos = seg_end;
        } else {
            if (unk) break;
            if (sz > st.n - c.pos) break;
            c.pos += (size_t)sz;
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

WebmPacket WebmDemuxer::emit(const Entry& e) const {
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
    p.data = data_.data() + e.off;
    p.size = e.size;
    return p;
}

bool WebmDemuxer::read_next(WebmPacket& out, std::string* err) {
    if (err) err->clear();
    while (all_cursor_ < entries_.size()) {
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

}  // namespace vgemu
