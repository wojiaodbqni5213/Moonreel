// VGEmu core — Ogg Theora (.ogv) demux + 解码实现
//   - Ogg 容器：手工解页（OggS / lacing / 续包重组），抽取 Theora 逻辑流（BOS "\x80theora"）
//   - 解码：libtheora 1.1.1 解码器子集（third_party/theora，无 asm 纯 C）
//   - 输出：Y'CbCr 4:2:0/4:2:2/4:4:4 → BGRA（BT.601 limited range）
#include "vgemu/ogv_video.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>

extern "C" {
#include <ogg/ogg.h>
#include <theora/codec.h>
#include <theora/theoradec.h>
}

namespace vgemu {

namespace {

struct OgvPacket {
    std::vector<uint8_t> data;
    int64_t granule = -1;
    bool bos = false;
    bool eos = false;
};

uint32_t rd32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
int64_t rd64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; --i) v = (v << 8) | p[i];
    return (int64_t)v;
}

// 解析 Ogg 页流，返回指定 serial 的完整包（按页顺序）
bool parse_ogg(const std::vector<uint8_t>& d, uint32_t want_serial, bool have_serial,
               std::vector<OgvPacket>& out, uint32_t* serial_out, std::string* err) {
    size_t pos = 0;
    std::map<uint32_t, std::vector<uint8_t>> partial;
    uint32_t serial = have_serial ? want_serial : 0;
    bool has_theora = have_serial;
    int pages = 0;
    while (pos + 27 <= d.size()) {
        if (std::memcmp(d.data() + pos, "OggS", 4) != 0) {
            // 找下一个 OggS
            const uint8_t* q = (const uint8_t*)std::memchr(d.data() + pos + 1, 'O', d.size() - pos - 1);
            if (!q) break;
            pos = (size_t)(q - d.data());
            continue;
        }
        uint8_t hdr_type = d[pos + 5];
        int64_t gran = rd64(d.data() + pos + 6);
        uint32_t s = rd32(d.data() + pos + 14);
        uint8_t nseg = d[pos + 26];
        if (pos + 27 + (size_t)nseg > d.size()) break;
        const uint8_t* lace = d.data() + pos + 27;
        size_t payload_pos = pos + 27 + nseg;
        size_t total = 0;
        for (int i = 0; i < nseg; ++i) total += lace[i];
        if (payload_pos + total > d.size()) break;
        if (!has_theora) {
            // 检查本页首个包是否 Theora BOS
            if (hdr_type & 0x02) {
                size_t first_len = nseg > 0 ? lace[0] : 0;
                if (first_len >= 7 && total >= 7 &&
                    d[payload_pos] == 0x80 && std::memcmp(d.data() + payload_pos + 1, "theora", 6) == 0) {
                    has_theora = true;
                    serial = s;
                    *serial_out = s;
                }
            }
        }
        if (has_theora && s == serial) {
            std::vector<uint8_t>& cur = partial[s];
            if (!(hdr_type & 0x01)) cur.clear();  // 非续页：丢弃未完成包
            size_t off = 0;
            for (int i = 0; i < nseg; ++i) {
                size_t seg = lace[i];
                cur.insert(cur.end(), d.data() + payload_pos + off, d.data() + payload_pos + off + seg);
                off += seg;
                if (seg < 255) {
                    OgvPacket pkt;
                    pkt.data.swap(cur);
                    pkt.bos = (pages == 0) || false;
                    pkt.eos = (hdr_type & 0x04) != 0 && i == nseg - 1;
                    pkt.granule = (i == nseg - 1) ? gran : -1;
                    out.push_back(std::move(pkt));
                    cur.clear();
                }
            }
        }
        pos = payload_pos + total;
        ++pages;
    }
    if (!has_theora) {
        if (err) *err = "ogg: no theora stream";
        return false;
    }
    return !out.empty();
}

// Y'CbCr (BT.601 limited range) → BGRA
void yuv_to_bgra(const th_ycbcr_buffer ycbcr, th_pixel_fmt fmt,
                 int pic_x, int pic_y, int w, int h, std::vector<uint8_t>& out) {
    out.resize((size_t)w * (size_t)h * 4);
    const th_img_plane& Y = ycbcr[0];
    const th_img_plane& Cb = ycbcr[1];
    const th_img_plane& Cr = ycbcr[2];
    int sx = (fmt == TH_PF_422) ? 1 : 0;  // 4:2:2: 水平 1/2，垂直全采样
    for (int y = 0; y < h; ++y) {
        int yy = std::clamp(pic_y + y, 0, Y.height - 1);
        int cy = (fmt == TH_PF_444) ? std::clamp(pic_y + y, 0, Cb.height - 1)
                                    : std::clamp((pic_y + y) >> 1, 0, Cb.height - 1);
        if (sx) cy = std::clamp(pic_y + y, 0, Cb.height - 1);
        const uint8_t* yrow = Y.data + (size_t)yy * Y.stride;
        const uint8_t* cbrow = Cb.data + (size_t)cy * Cb.stride;
        const uint8_t* crrow = Cr.data + (size_t)cy * Cr.stride;
        uint8_t* orow = out.data() + (size_t)y * w * 4;
        for (int x = 0; x < w; ++x) {
            int xx = std::clamp(pic_x + x, 0, Y.width - 1);
            int cx = (fmt == TH_PF_444) ? std::clamp(pic_x + x, 0, Cb.width - 1)
                                        : std::clamp((pic_x + x) >> 1, 0, Cb.width - 1);
            int Yv = (int)yrow[xx] - 16;
            if (Yv < 0) Yv = 0;
            int cb = (int)cbrow[cx] - 128;
            int cr = (int)crrow[cx] - 128;
            int r = (298 * Yv + 409 * cr + 128) >> 8;
            int g = (298 * Yv - 100 * cb - 208 * cr + 128) >> 8;
            int b = (298 * Yv + 516 * cb + 128) >> 8;
            uint8_t* q = orow + (size_t)x * 4;
            q[0] = (uint8_t)std::clamp(b, 0, 255);
            q[1] = (uint8_t)std::clamp(g, 0, 255);
            q[2] = (uint8_t)std::clamp(r, 0, 255);
            q[3] = 255;
        }
    }
}

}  // namespace

struct OgvVideoFile::Impl {
    th_info info;
    th_comment comment;
    th_setup_info* setup = nullptr;
    th_dec_ctx* dec = nullptr;
    std::vector<OgvPacket> packets;  // 数据包（不含 3 个头部包）
    bool header_done = false;
};

OgvVideoFile::OgvVideoFile() = default;
OgvVideoFile::~OgvVideoFile() {
    if (impl_) {
        if (impl_->dec) th_decode_free(impl_->dec);
        if (impl_->setup) th_setup_free(impl_->setup);
        th_comment_clear(&impl_->comment);
        th_info_clear(&impl_->info);
    }
}

bool OgvVideoFile::open(const std::vector<uint8_t>& data, std::string* err) {
    impl_.reset();
    frame_bgra_.clear();
    decoded_ = 0;
    next_packet_ = 0;
    std::vector<OgvPacket> all;
    uint32_t serial = 0;
    if (!parse_ogg(data, 0, false, all, &serial, err)) return false;
    std::unique_ptr<Impl> im(new Impl());
    th_info_init(&im->info);
    th_comment_init(&im->comment);
    int ret = 1;
    size_t i = 0;
    for (; i < all.size() && ret != 0; ++i) {
        ogg_packet op;
        std::memset(&op, 0, sizeof(op));
        op.packet = all[i].data.data();
        op.bytes = (long)all[i].data.size();
        op.b_o_s = (i == 0) ? 1 : 0;
        op.e_o_s = all[i].eos ? 1 : 0;
        op.granulepos = all[i].granule;
        op.packetno = (ogg_int64_t)i;
        ret = th_decode_headerin(&im->info, &im->comment, &im->setup, &op);
        if (ret < 0) {
            if (err) *err = "theora: bad header";
            return false;
        }
    }
    if (!im->setup || im->info.frame_width == 0 || im->info.frame_height == 0) {
        if (err) *err = "theora: missing headers";
        return false;
    }
    im->dec = th_decode_alloc(&im->info, im->setup);
    if (!im->dec) {
        if (err) *err = "theora: decode alloc failed";
        return false;
    }
    im->header_done = true;
    for (; i < all.size(); ++i) im->packets.push_back(std::move(all[i]));
    width_ = (int)im->info.pic_width > 0 ? (int)im->info.pic_width : (int)im->info.frame_width;
    height_ = (int)im->info.pic_height > 0 ? (int)im->info.pic_height : (int)im->info.frame_height;
    pic_x_ = (int)im->info.pic_x;
    pic_y_ = (int)im->info.pic_y;
    fps_ = (im->info.fps_numerator > 0 && im->info.fps_denominator > 0)
               ? (double)im->info.fps_numerator / (double)im->info.fps_denominator
               : 25.0;
    frame_count_ = (int)im->packets.size();
    impl_ = std::move(im);
    return true;
}

bool OgvVideoFile::open_file(const std::string& path, std::string* err) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
        if (err) *err = "cannot open " + path;
        return false;
    }
    std::fseek(f, 0, SEEK_END);
    long sz = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (sz <= 0) { std::fclose(f); if (err) *err = "empty file"; return false; }
    std::vector<uint8_t> d((size_t)sz);
    size_t got = std::fread(d.data(), 1, d.size(), f);
    std::fclose(f);
    if (got != d.size()) { if (err) *err = "read failed"; return false; }
    return open(d, err);
}

int OgvVideoFile::width() const { return width_; }
int OgvVideoFile::height() const { return height_; }
double OgvVideoFile::fps() const { return fps_; }

bool OgvVideoFile::finished() const {
    return impl_ && next_packet_ >= (int)impl_->packets.size();
}

void OgvVideoFile::rewind() {
    if (!impl_ || !impl_->dec) return;
    // 重新分配解码器并从头喂包
    th_decode_free(impl_->dec);
    impl_->dec = th_decode_alloc(&impl_->info, impl_->setup);
    next_packet_ = 0;
    decoded_ = 0;
}

bool OgvVideoFile::decode_next() {
    if (!impl_ || !impl_->dec) return false;
    while (next_packet_ < (int)impl_->packets.size()) {
        const OgvPacket& pk = impl_->packets[next_packet_++];
        ogg_packet op;
        std::memset(&op, 0, sizeof(op));
        op.packet = const_cast<unsigned char*>(pk.data.data());
        op.bytes = (long)pk.data.size();
        op.b_o_s = 0;
        op.e_o_s = pk.eos ? 1 : 0;
        op.granulepos = pk.granule;
        op.packetno = (ogg_int64_t)(next_packet_ + 3);
        ogg_int64_t gp = -1;
        int r = th_decode_packetin(impl_->dec, &op, &gp);
        if (r < 0) continue;  // TH_EAGAIN 或坏包：继续下一包
        th_ycbcr_buffer buf;
        std::memset(buf, 0, sizeof(buf));
        if (th_decode_ycbcr_out(impl_->dec, buf) == 0) {
            yuv_to_bgra(buf, impl_->info.pixel_fmt, pic_x_, pic_y_,
                        width_, height_, frame_bgra_);
            ++decoded_;
            return true;
        }
    }
    return false;
}

}  // namespace vgemu
