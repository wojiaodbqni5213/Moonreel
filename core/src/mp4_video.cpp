// VGEmu core — MP4 demux（H.264 视频轨）+ edge264 软解
//   edge264 支持 Progressive High profile（AVG 过场动画常见 avc1 High@L4.1），
//   输出 8bit 4:2:0 YUV，这里直接转 BGRA 供软件画布合成。
//   （h264bsd 只支持 Baseline，实测该视频 SPS 为 High profile 会直接报错，故弃用）
//
//   R9 流式改造：open_file() 不再把整文件读入内存——只扫描顶层 box、读入 moov（含在文件尾的
//   情况）和当前解码所需的样本字节；支持 64 位 box 大小 / 多个 mdat / co64。
//   open(bytes) 保留内存模式（归档内视频）；open_raw 保留裸流模式。
#include "vgemu/mp4_video.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "vgemu/io64.h"

#ifdef _WIN32
#include <windows.h>
#endif

extern "C" {
#include "edge264.h"
}

namespace vgemu {

namespace {

struct Reader {
    const uint8_t* p;
    size_t n;
    size_t pos = 0;
    bool has(size_t k) const { return pos + k <= n; }
    uint32_t u32() {
        if (!has(4)) return 0;
        uint32_t v = ((uint32_t)p[pos] << 24) | ((uint32_t)p[pos + 1] << 16) |
                     ((uint32_t)p[pos + 2] << 8) | p[pos + 3];
        pos += 4;
        return v;
    }
    uint16_t u16() {
        if (!has(2)) return 0;
        uint16_t v = (uint16_t)((p[pos] << 8) | p[pos + 1]);
        pos += 2;
        return v;
    }
    uint8_t u8() {
        if (!has(1)) return 0;
        return p[pos++];
    }
    uint64_t u64() {
        uint64_t hi = u32();
        uint64_t lo = u32();
        return (hi << 32) | lo;
    }
    void skip(size_t k) { pos = std::min(n, pos + k); }
};

struct Box {
    uint32_t type = 0;
    size_t start = 0;
    size_t end = 0;
};

struct TopBox {
    uint32_t type = 0;
    uint64_t off = 0;
    uint64_t size = 0;
};

uint32_t fourcc(const char* s) {
    return ((uint32_t)(uint8_t)s[0] << 24) | ((uint32_t)(uint8_t)s[1] << 16) |
           ((uint32_t)(uint8_t)s[2] << 8) | (uint32_t)(uint8_t)s[3];
}

uint32_t rd32be(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

std::vector<Box> boxes(const uint8_t* d, size_t pos, size_t end) {
    std::vector<Box> out;
    while (pos + 8 <= end) {
        Reader r{d, end};
        r.pos = pos;
        uint32_t sz32 = r.u32();
        uint32_t ty = r.u32();
        uint64_t sz = sz32;
        size_t hdr = 8;
        if (sz32 == 1) {
            uint64_t big = r.u64();
            sz = std::min<uint64_t>(big, (uint64_t)(end - pos));
            hdr = 16;
        } else if (sz32 == 0) {
            sz = (uint64_t)(end - pos);
        }
        if (sz < hdr || (uint64_t)(end - pos) < sz) break;
        out.push_back(Box{ty, pos + hdr, pos + (size_t)sz});
        pos += (size_t)sz;
    }
    return out;
}

const Box* find_box(const std::vector<Box>& v, const char* name) {
    uint32_t t = fourcc(name);
    for (const auto& b : v)
        if (b.type == t) return &b;
    return nullptr;
}

// 从 FILE* 顺序扫描顶层 box（只读每个 box 的头 8/16 字节，64 位大小，支持 size==0 到文件尾）
bool scan_top_boxes(FILE* f, uint64_t file_size, std::vector<TopBox>& out, uint64_t* bytes_read) {
    if (!f) return false;
    uint64_t pos = 0;
    while (pos + 8 <= file_size) {
        uint8_t h[16];
        if (fseek64(f, (int64_t)pos, SEEK_SET) != 0) break;
        size_t got = std::fread(h, 1, 8, f);
        if (bytes_read) *bytes_read += got;
        if (got < 8) break;
        uint32_t sz32 = rd32be(h);
        uint32_t ty = rd32be(h + 4);
        uint64_t hsz = 8, sz = sz32;
        if (sz32 == 1) {
            got = std::fread(h + 8, 1, 8, f);
            if (bytes_read) *bytes_read += got;
            if (got < 8) break;
            sz = 0;
            for (int i = 0; i < 8; ++i) sz = (sz << 8) | h[8 + i];
            hsz = 16;
        } else if (sz32 == 0) {
            sz = file_size - pos;
        }
        if (sz < hsz || sz > file_size - pos) break;  // 损坏/截断
        out.push_back(TopBox{ty, pos, sz});
        pos += sz;
    }
    return !out.empty();
}

// BT.601 有限范围 YUV→RGB
inline uint8_t clampi(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }

}  // namespace

Mp4VideoFile::Mp4VideoFile() = default;
Mp4VideoFile::~Mp4VideoFile() { close(); }

void Mp4VideoFile::close_file() {
    if (fp_) {
        std::fclose(fp_);
        fp_ = nullptr;
    }
    stream_mode_ = false;
}

void Mp4VideoFile::close() {
    shutdown_decoder();
    close_file();
    data_.clear();
    data_.shrink_to_fit();
    sample_buf_.clear();
    samples_.clear();
    sample_sizes_.clear();
    sync_samples_.clear();
    raw_stream_.clear();
    frame_bgra_.clear();
    annexb_.clear();
    sps_pps_.clear();
    pending_.clear();
    stream_ended_ = false;
    next_sample_ = 0;
    decoded_ = 0;
    valid_ = false;
    raw_mode_ = false;
    format_.clear();
    width_ = height_ = 0;
    fps_ = duration_ms_ = 0.0;
    file_size_ = 0;
    bytes_read_ = 0;
}

bool Mp4VideoFile::read_sample_bytes(uint64_t off, uint32_t size, std::vector<uint8_t>& out, std::string* err) {
    if (off > file_size_ || (uint64_t)size > file_size_ - off) {
        if (err) *err = "mp4: sample out of range";
        return false;
    }
    if (fp_) {
        if (fseek64(fp_, (int64_t)off, SEEK_SET) != 0) {
            if (err) *err = "mp4: seek failed";
            return false;
        }
        out.resize(size);
        size_t got = size ? std::fread(out.data(), 1, size, fp_) : 0;
        bytes_read_ += got;
        if (got != size) {
            if (err) *err = "mp4: short read";
            return false;
        }
        return true;
    }
    out.assign(data_.begin() + (size_t)off, data_.begin() + (size_t)off + size);
    return true;
}

bool Mp4VideoFile::open_file(const std::string& path, std::string* err) {
    close();
    FILE* f = nullptr;
#ifdef _WIN32
    {
        int n = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
        if (n > 0) {
            std::wstring w((size_t)n, L'\0');
            MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, &w[0], n);
            f = _wfopen(w.c_str(), L"rb");
        }
    }
#endif
    if (!f) f = std::fopen(path.c_str(), "rb");
    if (!f) {
        if (err) *err = "mp4: cannot open " + path;
        return false;
    }
    // 64 位：_fseeki64/_ftelli64（POSIX fseeko/ftello），long 在 Windows 仅 32 位会截断 >2GiB
    if (fseek64(f, 0, SEEK_END) != 0) { std::fclose(f); if (err) *err = "mp4: seek failed"; return false; }
    int64_t sz64 = ftell64(f);
    if (fseek64(f, 0, SEEK_SET) != 0) { std::fclose(f); if (err) *err = "mp4: seek failed"; return false; }
    if (sz64 <= 0) {
        std::fclose(f);
        if (err) *err = "mp4: empty file";
        return false;
    }
    const uint64_t total = (uint64_t)sz64;
    file_size_ = total;
    fp_ = f;
    bytes_read_ = 0;

    // 1) 顶层 box 头扫描（O(box 数)，~几十字节）
    std::vector<TopBox> top;
    scan_top_boxes(f, total, top, &bytes_read_);
    uint64_t moov_off = 0, moov_size = 0;
    bool have_moov = false;
    for (const auto& b : top) {
        if (b.type == fourcc("moov")) {
            moov_off = b.off;
            moov_size = b.size;
            have_moov = true;
            break;
        }
    }
    if (!have_moov) {
        close();
        if (err) *err = "mp4: no moov";
        return false;
    }
    if (moov_size < 8 || moov_size > (512ull << 20)) {
        close();
        if (err) *err = "mp4: bad moov size";
        return false;
    }
    // 2) 只读 moov（许多录像/转码文件 moov 在文件尾）
    std::vector<uint8_t> moov((size_t)moov_size);
    if (fseek64(f, (int64_t)moov_off, SEEK_SET) != 0) {
        close();
        if (err) *err = "mp4: seek moov failed";
        return false;
    }
    size_t got = std::fread(moov.data(), 1, moov.size(), f);
    bytes_read_ += got;
    if (got != moov.size()) {
        close();
        if (err) *err = "mp4: short read moov";
        return false;
    }
    // 3) 解析 moov（样本偏移为绝对文件偏移，供后续按需 seek+read）
    bool ok = parse_moov(moov.data(), moov.size(), err);
    if (!ok || samples_.empty()) {
        if (ok && err) *err = "mp4: no video samples";
        close();
        return false;
    }
    if (!start_decoder(err)) {
        close();
        return false;
    }
    stream_mode_ = true;
    valid_ = true;
    return true;
}

bool Mp4VideoFile::open_memory(const std::vector<uint8_t>& f, std::string* err) {
    close();
    if (f.size() < 32) {
        if (err) *err = "mp4: too small";
        return false;
    }
    data_ = f;
    file_size_ = data_.size();
    bytes_read_ = data_.size();
    if (!parse_moov(data_.data(), data_.size(), err)) return false;
    if (samples_.empty()) {
        if (err) *err = "mp4: no video samples";
        return false;
    }
    if (!start_decoder(err)) return false;
    valid_ = true;
    return true;
}

bool Mp4VideoFile::open(const std::vector<uint8_t>& f, std::string* err) {
    return open_memory(f, err);
}

bool Mp4VideoFile::open_raw(std::vector<uint8_t> stream, std::string* err) {
    close();
    if (stream.empty()) {
        if (err) *err = "h264: empty";
        return false;
    }
    raw_mode_ = true;
    raw_stream_ = std::move(stream);
    file_size_ = raw_stream_.size();
    bytes_read_ = raw_stream_.size();
    next_sample_ = 0;
    format_ = "h264-raw";
    if (!start_decoder(err)) return false;
    valid_ = true;
    return true;
}

bool Mp4VideoFile::parse_moov(const uint8_t* d, size_t n, std::string* err) {
    auto top = boxes(d, 0, n);
    const Box* moov = find_box(top, "moov");
    if (!moov) {
        if (err) *err = "mp4: no moov";
        return false;
    }
    auto mboxes = boxes(d, moov->start, moov->end);

    double movie_ms = 0.0;
    if (const Box* mvhd = find_box(mboxes, "mvhd")) {
        Reader r{d, mvhd->end};
        r.pos = mvhd->start;
        uint8_t ver = r.u8();
        r.skip(3);
        if (ver == 1) {
            r.skip(16);
            uint32_t timescale = r.u32();
            uint64_t duration = r.u64();
            if (timescale) movie_ms = (double)duration * 1000.0 / (double)timescale;
        } else {
            r.skip(8);
            uint32_t timescale = r.u32();
            uint32_t duration = r.u32();
            if (timescale) movie_ms = (double)duration * 1000.0 / (double)timescale;
        }
    }

    std::vector<uint8_t> sps_pps;
    for (const auto& trak : mboxes) {
        if (trak.type != fourcc("trak")) continue;
        auto tboxes = boxes(d, trak.start, trak.end);
        const Box* mdia = find_box(tboxes, "mdia");
        if (!mdia) continue;
        auto mdboxes = boxes(d, mdia->start, mdia->end);
        const Box* hdlr = find_box(mdboxes, "hdlr");
        if (!hdlr) continue;
        {
            Reader r{d, hdlr->end};
            r.pos = hdlr->start + 8;
            if (r.u32() != fourcc("vide")) continue;
        }
        if (const Box* tkhd = find_box(tboxes, "tkhd")) {
            Reader r{d, tkhd->end};
            r.pos = tkhd->start;
            uint8_t ver = r.u8();
            r.skip(3);
            if (ver == 1) r.skip(8 + 8 + 4 + 4 + 8);
            else r.skip(4 + 4 + 4 + 4 + 4);
            r.skip(8 + 2 + 2 + 2 + 2 + 36);  // reserved[2]/layer/alt/vol/reserved/matrix
            int w = (int)(r.u32() >> 16);
            int h = (int)(r.u32() >> 16);
            if (w > 0 && h > 0) {
                width_ = w;
                height_ = h;
            }
        }
        const Box* minf = find_box(mdboxes, "minf");
        if (!minf) continue;
        auto miboxes = boxes(d, minf->start, minf->end);
        const Box* stbl = find_box(miboxes, "stbl");
        if (!stbl) continue;
        auto sboxes = boxes(d, stbl->start, stbl->end);

        double track_ms = 0.0;
        for (const auto& b : mdboxes) {
            if (b.type != fourcc("mdhd")) continue;
            Reader r{d, b.end};
            r.pos = b.start;
            uint8_t ver = r.u8();
            r.skip(3);
            if (ver == 1) {
                r.skip(16);
                uint32_t ts = r.u32();
                uint64_t du = r.u64();
                if (ts) track_ms = (double)du * 1000.0 / (double)ts;
            } else {
                r.skip(8);
                uint32_t ts = r.u32();
                uint32_t du = r.u32();
                if (ts) track_ms = (double)du * 1000.0 / (double)ts;
            }
        }
        duration_ms_ = track_ms > 0 ? track_ms : movie_ms;

        if (const Box* stsd = find_box(sboxes, "stsd")) {
            Reader r{d, stsd->end};
            r.pos = stsd->start + 4;
            uint32_t count = r.u32();
            size_t ent_pos = r.pos;
            for (uint32_t i = 0; i < count && ent_pos + 8 <= stsd->end; ++i) {
                Reader er{d, stsd->end};
                er.pos = ent_pos;
                uint32_t sz = er.u32();
                uint32_t ty = er.u32();
                size_t ent_start = er.pos;
                if (ty == fourcc("avc1") || ty == fourcc("avc3") || ty == fourcc("avc2")) {
                    size_t sub = ent_start + 78;  // VisualSampleEntry 固定头
                    auto eb = boxes(d, sub, std::min(stsd->end, ent_start + sz));
                    for (const auto& ab : eb) {
                        if (ab.type != fourcc("avcC")) continue;
                        Reader cr{d, ab.end};
                        cr.pos = ab.start;
                        cr.u8();
                        cr.u8();
                        cr.u8();
                        cr.u8();
                        cr.u8();
                        uint8_t num_sps = (uint8_t)(cr.u8() & 0x1F);
                        static const uint8_t sc[4] = {0, 0, 0, 1};
                        for (int k = 0; k < num_sps; ++k) {
                            uint16_t len = cr.u16();
                            if (!cr.has(len)) break;
                            sps_pps.insert(sps_pps.end(), sc, sc + 4);
                            sps_pps.insert(sps_pps.end(), d + cr.pos, d + cr.pos + len);
                            cr.skip(len);
                        }
                        if (cr.has(1)) {
                            uint8_t num_pps = cr.u8();
                            for (int k = 0; k < num_pps; ++k) {
                                uint16_t len = cr.u16();
                                if (!cr.has(len)) break;
                                sps_pps.insert(sps_pps.end(), sc, sc + 4);
                                sps_pps.insert(sps_pps.end(), d + cr.pos, d + cr.pos + len);
                                cr.skip(len);
                            }
                        }
                    }
                }
                if (sz < 8) break;
                ent_pos = ent_start + sz - 8;
            }
        }

        if (const Box* stsz = find_box(sboxes, "stsz")) {
            Reader r{d, stsz->end};
            r.pos = stsz->start + 4;
            uint32_t fixed = r.u32();
            uint32_t count = r.u32();
            sample_sizes_.reserve(count);
            for (uint32_t i = 0; i < count; ++i) sample_sizes_.push_back(fixed ? fixed : r.u32());
        }
        if (const Box* stss = find_box(sboxes, "stss")) {
            Reader r{d, stss->end};
            r.pos = stss->start + 4;
            uint32_t count = r.u32();
            for (uint32_t i = 0; i < count; ++i) sync_samples_.push_back(r.u32());
        }
        struct StscEntry { uint32_t first_chunk, samples_per_chunk; };
        std::vector<StscEntry> stsc;
        if (const Box* b = find_box(sboxes, "stsc")) {
            Reader r{d, b->end};
            r.pos = b->start + 4;
            uint32_t count = r.u32();
            for (uint32_t i = 0; i < count; ++i) {
                uint32_t fc = r.u32();
                uint32_t spc = r.u32();
                r.u32();
                stsc.push_back({fc, spc});
            }
        }
        std::vector<uint64_t> chunk_offsets;
        if (const Box* b = find_box(sboxes, "stco")) {
            Reader r{d, b->end};
            r.pos = b->start + 4;
            uint32_t count = r.u32();
            for (uint32_t i = 0; i < count; ++i) chunk_offsets.push_back(r.u32());
        } else if (const Box* b2 = find_box(sboxes, "co64")) {
            Reader r{d, b2->end};
            r.pos = b2->start + 4;
            uint32_t count = r.u32();
            for (uint32_t i = 0; i < count; ++i) chunk_offsets.push_back(r.u64());
        }

        if (!stsc.empty() && !chunk_offsets.empty() && !sample_sizes_.empty()) {
            samples_.clear();
            size_t sample_idx = 0;
            for (size_t ci = 0; ci < chunk_offsets.size(); ++ci) {
                uint32_t spc = stsc.front().samples_per_chunk;
                for (size_t si = 0; si < stsc.size(); ++si) {
                    size_t next_fc = (si + 1 < stsc.size()) ? stsc[si + 1].first_chunk : chunk_offsets.size() + 1;
                    if (ci + 1 >= stsc[si].first_chunk && ci + 1 < next_fc) {
                        spc = stsc[si].samples_per_chunk;
                        break;
                    }
                }
                uint64_t off = chunk_offsets[ci];
                for (uint32_t k = 0; k < spc && sample_idx < sample_sizes_.size(); ++k) {
                    Sample s;
                    s.off = off;
                    s.size = sample_sizes_[sample_idx];
                    samples_.push_back(s);
                    off += s.size;
                    ++sample_idx;
                }
            }
        }
        if (duration_ms_ > 0 && !samples_.empty()) fps_ = (double)samples_.size() * 1000.0 / duration_ms_;
        if (fps_ <= 0 || fps_ > 240) fps_ = 30.0;
        if (sps_pps.empty()) {
            if (err) *err = "mp4: no avcC (SPS/PPS)";
            return false;
        }
        sps_pps_ = sps_pps;
        format_ = "mp4/h264";
        return !samples_.empty();
    }
    if (err) *err = "mp4: no video track";
    return false;
}

bool Mp4VideoFile::start_decoder(std::string* err) {
    shutdown_decoder();
    Edge264Decoder* dec = nullptr;
    Edge264Settings st;
    std::memset(&st, 0, sizeof(st));
    st.n_threads = 1;
    st.max_level = 62;
    st.log_verbosity = 0;
    if (edge264_open(&dec, &st) != 0 || !dec) {
        if (err) *err = "h264: edge264_open failed";
        return false;
    }
    decoder_ = dec;
    return true;
}

void Mp4VideoFile::shutdown_decoder() {
    if (decoder_) {
        Edge264Decoder* dec = (Edge264Decoder*)decoder_;
        edge264_close(&dec);
        decoder_ = nullptr;
    }
    frame_bgra_.clear();
    annexb_.clear();
    pending_.clear();
    stream_ended_ = false;
}

void Mp4VideoFile::seek_sample(size_t n) {
    size_t target = samples_.empty() ? 0 : std::min(n, samples_.size() - 1);
    size_t key = 0;
    for (size_t s : sync_samples_) {
        if (s >= 1 && (size_t)(s - 1) <= target) key = (size_t)(s - 1);
        else break;
    }
    next_sample_ = key;
    pending_.clear();
    stream_ended_ = false;
    shutdown_decoder();
    start_decoder(nullptr);
}

bool Mp4VideoFile::decode_next(std::string* err) {
    if (!valid_ || !decoder_) {
        if (err) *err = "h264: not open";
        return false;
    }
    Edge264Decoder* dec = (Edge264Decoder*)decoder_;

    auto drain = [&]() {
        Edge264Frame frm;
        while (edge264_get_frame(dec, &frm, 0) == 0) {
            yuv_to_bgra(&frm);
            if (frame_w_ > 0 && frame_h_ > 0) {
                width_ = frame_w_;
                height_ = frame_h_;
            }
            pending_.push_back(frame_bgra_);
        }
    };
    auto deliver = [&]() -> bool {
        if (pending_.empty()) return false;
        frame_bgra_ = std::move(pending_.front());
        pending_.pop_front();
        ++decoded_;
        return true;
    };
    auto feed_nal = [&](const uint8_t* nal, const uint8_t* end) {
        for (int tries = 0; tries < 256; ++tries) {
            int r = edge264_decode_NAL(dec, nal, end, nullptr, nullptr);
            drain();
            if (r == EDGE264_FULL) continue;  // 等待 get_frame 释放槽位后重喂同一 NAL
            if (r < 0) return;                // 坏 NAL 跳过
            return;
        }
    };

    // 每次调用只交付一帧；提前解出的帧按显示顺序缓存在 pending_
    for (int guard = 0; guard < 4000; ++guard) {
        if (deliver()) return true;

        // 取下一个访问单元（Annex-B），失败则冲刷尾部延迟帧
        std::vector<uint8_t> au;
        if (raw_mode_) {
            const uint8_t* base = raw_stream_.data();
            size_t n = raw_stream_.size();
            size_t p = next_sample_;
            while (p + 3 < n && !(base[p] == 0 && base[p + 1] == 0 && base[p + 2] == 1)) ++p;
            if (p + 3 < n) {
                size_t q = p + 3;
                while (q + 3 < n && !(base[q] == 0 && base[q + 1] == 0 && base[q + 2] == 1)) ++q;
                size_t stop = (q + 3 < n) ? q : n;
                au.assign(base + p, base + stop);
                next_sample_ = stop;
            }
        } else if (next_sample_ < samples_.size()) {
            const Sample& s = samples_[next_sample_];
            ++next_sample_;
            const uint8_t* p = nullptr;
            size_t n = 0;
            if (stream_mode_) {
                // 流式：只读当前样本（访问单元）的字节
                if (!read_sample_bytes(s.off, s.size, sample_buf_, err)) return false;
                p = sample_buf_.data();
                n = sample_buf_.size();
            } else {
                if (s.off + s.size > data_.size()) {
                    if (err) *err = "mp4: sample out of range";
                    return false;
                }
                p = data_.data() + (size_t)s.off;
                n = s.size;
            }
            static const uint8_t sc[4] = {0, 0, 0, 1};
            size_t i = 0;
            bool has_param = false;
            while (i + 5 <= n) {
                uint32_t len = ((uint32_t)p[i] << 24) | ((uint32_t)p[i + 1] << 16) |
                               ((uint32_t)p[i + 2] << 8) | p[i + 3];
                if (len == 0 || i + 4 + len > n) break;
                uint8_t t = (uint8_t)(p[i + 4] & 0x1F);
                if (t == 7 || t == 8) { has_param = true; break; }
                i += 4 + len;
            }
            if (!has_param && !sps_pps_.empty()) au.insert(au.end(), sps_pps_.begin(), sps_pps_.end());
            i = 0;
            while (i + 4 <= n) {
                uint32_t len = ((uint32_t)p[i] << 24) | ((uint32_t)p[i + 1] << 16) |
                               ((uint32_t)p[i + 2] << 8) | p[i + 3];
                i += 4;
                if (len == 0 || i + len > n) break;
                au.insert(au.end(), sc, sc + 4);
                au.insert(au.end(), p + i, p + i + len);
                i += len;
            }
        }

        if (au.empty()) {
            if (stream_ended_) return false;
            stream_ended_ = true;
            edge264_end_stream(dec);
            drain();
            if (deliver()) return true;
            return false;
        }

        // 逐 NAL 喂 edge264（去掉起始码后传入）
        const uint8_t* base = au.data();
        const uint8_t* end = base + au.size();
        const uint8_t* p = base;
        while (p < end) {
            const uint8_t* nal = edge264_find_start_code(p, end, 0);
            if (nal >= end) break;
            nal += 3;  // skip 00 00 01
            if (nal >= end) break;
            const uint8_t* next = edge264_find_start_code(nal, end, 0);
            const uint8_t* nal_end = next ? next : end;
            feed_nal(nal, nal_end);
            p = nal_end;
        }
    }
    return deliver();
}

void Mp4VideoFile::yuv_to_bgra(const void* frame) {
    const Edge264Frame* frm = (const Edge264Frame*)frame;
    int w = frm->width_Y, h = frm->height_Y;
    if (w <= 0 || h <= 0) return;
    frame_w_ = w;
    frame_h_ = h;
    frame_bgra_.resize((size_t)w * (size_t)h * 4);
    const bool wide = frm->bit_depth_Y > 8;
    for (int y = 0; y < h; ++y) {
        const uint8_t* yrow = frm->samples[0] + (size_t)y * frm->stride_Y;
        const uint8_t* cbrow = frm->samples[1] + (size_t)(y / 2) * frm->stride_C;
        const uint8_t* crrow = frm->samples[2] + (size_t)(y / 2) * frm->stride_C;
        uint8_t* out = frame_bgra_.data() + (size_t)y * w * 4;
        for (int x = 0; x < w; ++x) {
            int Y, Cb, Cr;
            if (wide) {
                Y = ((const uint16_t*)yrow)[x] >> 8;
                Cb = ((const uint16_t*)cbrow)[x / 2] >> 8;
                Cr = ((const uint16_t*)crrow)[x / 2] >> 8;
            } else {
                Y = yrow[x];
                Cb = cbrow[x / 2];
                Cr = crrow[x / 2];
            }
            int c = Y - 16, cb = Cb - 128, cr = Cr - 128;
            int r = (298 * c + 409 * cr + 128) >> 8;
            int g = (298 * c - 100 * cb - 208 * cr + 128) >> 8;
            int b = (298 * c + 516 * cb + 128) >> 8;
            out[x * 4 + 0] = clampi(b);
            out[x * 4 + 1] = clampi(g);
            out[x * 4 + 2] = clampi(r);
            out[x * 4 + 3] = 255;
        }
    }
}

}  // namespace vgemu
