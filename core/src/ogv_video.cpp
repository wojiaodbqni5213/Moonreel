// VGEmu core — Ogg Theora (.ogv) demux + 解码实现
//   - Ogg 容器：手工解页（OggS / lacing / 续包重组），抽取 Theora 逻辑流（BOS "\x80theora"）
//   - 解码：libtheora 1.1.1 解码器子集（third_party/theora，无 asm 纯 C）
//   - 输出：Y'CbCr 4:2:0/4:2:2/4:4:4 → BGRA（BT.601 limited range）
//
//   R9 流式改造：open_file() 不再把整文件读入内存（旧实现整读一遍再拷贝解析出全部包），
//   改为按页增量读取：只保留当前页/当前包；frame_count 用轻量页头扫描得到（只读页头+lacing）。
//   open(bytes) 保留内存模式（归档内 .ogv，拷贝一份字节）。
#include "vgemu/ogv_video.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <deque>

#include "vgemu/io64.h"

#ifdef _WIN32
#include <windows.h>
#endif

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

// 一页的元信息（lacing 表 + 正文位置/长度）。正文不在这里读，由调用方决定读或跳过。
struct PageInfo {
    uint8_t hdr_type = 0;
    int64_t granule = -1;
    uint32_t serial = 0;
    int nseg = 0;
    uint8_t lace[255] = {0};
    uint64_t body_off = 0;
    uint32_t body_len = 0;
};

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

    std::vector<uint8_t> mem;   // 内存模式：完整字节（open(bytes) 的拷贝）
    FILE* fp = nullptr;         // 文件模式：磁盘句柄（open_file 流式）
    uint64_t file_size = 0;
    uint64_t bytes_read = 0;    // 实际读取字节数（含页头/正文）

    // 页/包增量读取状态
    uint64_t pos = 0;                 // 下一个待读页的偏移（或内存下标）
    bool have_theora = false;
    uint32_t serial = 0;
    std::vector<uint8_t> cur;         // 跨页未完成包
    std::deque<OgvPacket> ready;      // 已解析出的完整包（供取用）
    bool src_eof = false;
    int page_idx = 0;
    int64_t packet_counter = 0;       // 已产出的 theora 包总数（含 3 个头部包）
    int header_packets = 0;           // 已喂给 th_decode_headerin 的包数

    Impl() {
        th_info_init(&info);
        th_comment_init(&comment);
    }
    ~Impl() {
        if (dec) th_decode_free(dec);
        if (setup) th_setup_free(setup);
        th_comment_clear(&comment);
        th_info_clear(&info);
        if (fp) std::fclose(fp);
    }

    // 从 [off, off+n) 读 n 字节到 dst（内存或文件），累计 bytes_read
    bool read_at(uint64_t off, uint8_t* dst, size_t n) {
        if (n == 0) return true;
        if (off > file_size || (uint64_t)n > file_size - off) return false;
        if (fp) {
            if (fseek64(fp, (int64_t)off, SEEK_SET) != 0) return false;
            size_t got = std::fread(dst, 1, n, fp);
            bytes_read += got;
            return got == n;
        }
        std::memcpy(dst, mem.data() + (size_t)off, n);
        bytes_read += n;
        return true;
    }

    // 读取 offset sp 处的页头+lacing 表；成功返回 true 并填 pi，*next_sp = 页尾偏移。
    // 页同步失败时在文件中寻找下一个 "OggS"（与旧实现相同的容错）。
    bool read_page_info(uint64_t sp, PageInfo& pi, uint64_t* next_sp) {
        for (int guard = 0; guard < 4096; ++guard) {
            if (sp + 27 > file_size) return false;
            uint8_t hdr[27];
            if (!read_at(sp, hdr, 27)) return false;
            if (std::memcmp(hdr, "OggS", 4) != 0) {
                uint8_t chunk[16384 + 3];
                uint64_t p = sp + 1;
                bool found = false;
                while (p + 4 <= file_size) {
                    size_t want = (size_t)std::min<uint64_t>(sizeof(chunk), file_size - p);
                    if (!read_at(p, chunk, want)) return false;
                    for (size_t i = 0; i + 4 <= want; ++i) {
                        if (chunk[i] == 'O' && chunk[i + 1] == 'g' && chunk[i + 2] == 'g' && chunk[i + 3] == 'S') {
                            sp = p + i;
                            found = true;
                            break;
                        }
                    }
                    if (found) break;
                    if (want < 4) break;
                    p += want - 3;
                }
                if (!found) return false;
                continue;
            }
            pi.hdr_type = hdr[5];
            pi.granule = rd64(hdr + 6);
            pi.serial = rd32(hdr + 14);
            pi.nseg = hdr[26];
            if (sp + 27 + (uint64_t)pi.nseg > file_size) return false;
            if (!read_at(sp + 27, pi.lace, (size_t)pi.nseg)) return false;
            uint32_t total = 0;
            for (int i = 0; i < pi.nseg; ++i) total += pi.lace[i];
            pi.body_off = sp + 27 + (uint64_t)pi.nseg;
            pi.body_len = total;
            if (pi.body_off + total > file_size) return false;
            if (next_sp) *next_sp = pi.body_off + total;
            return true;
        }
        return false;
    }

    // 解析下一页并把完整包放入 ready；到达文件尾返回 false
    bool pull_page() {
        PageInfo pi;
        uint64_t next = pos;
        if (!read_page_info(pos, pi, &next)) {
            src_eof = true;
            return false;
        }
        if (!have_theora) {
            // 检查本页首个包是否 Theora BOS
            if ((pi.hdr_type & 0x02) && pi.nseg > 0 && pi.lace[0] >= 7 && pi.body_len >= 7) {
                uint8_t id[7];
                if (read_at(pi.body_off, id, 7) && id[0] == 0x80 && std::memcmp(id + 1, "theora", 6) == 0) {
                    have_theora = true;
                    serial = pi.serial;
                }
            }
        }
        if (have_theora && pi.serial == serial) {
            std::vector<uint8_t> body(pi.body_len);
            if (pi.body_len && !read_at(pi.body_off, body.data(), body.size())) {
                src_eof = true;
                return false;
            }
            if (!(pi.hdr_type & 0x01)) cur.clear();  // 非续页：丢弃未完成包
            size_t off = 0;
            for (int i = 0; i < pi.nseg; ++i) {
                size_t seg = pi.lace[i];
                cur.insert(cur.end(), body.data() + off, body.data() + off + seg);
                off += seg;
                if (seg < 255) {
                    OgvPacket pkt;
                    pkt.data.swap(cur);
                    pkt.bos = (page_idx == 0);
                    pkt.eos = (pi.hdr_type & 0x04) != 0 && i == pi.nseg - 1;
                    pkt.granule = (i == pi.nseg - 1) ? pi.granule : -1;
                    ready.push_back(std::move(pkt));
                    cur.clear();
                }
            }
        }
        pos = next;
        ++page_idx;
        return true;
    }

    // 取下一个 theora 完整包（含最初 3 个头部包）
    bool next_packet(OgvPacket& out) {
        while (ready.empty()) {
            if (src_eof || !pull_page()) return false;
        }
        out = std::move(ready.front());
        ready.pop_front();
        return true;
    }

    // 轻量扫描：只读页头+lacing（不读正文），统计 theora 流的完整包数。不改变当前读取状态。
    int scan_count_packets() {
        uint64_t save_read = bytes_read;
        bool found = false;
        uint32_t ser = 0;
        int count = 0;
        if (fp) {
            // 文件模式：顺序 fread（页头 27B + lacing nseg B），正文用相对 seek 跳过——
            // 每页 1 次 seek 而非 read_page_info 的 2 次绝对 seek，149MB/3724 帧文件打开 ~1.2s → ~0.2s
            if (fseek64(fp, 0, SEEK_SET) != 0) return 0;
            uint8_t hdr[27], lace[255];
            for (long pages = 0; pages < 50000000L; ++pages) {
                if (std::fread(hdr, 1, 27, fp) != 27) break;
                if (std::memcmp(hdr, "OggS", 4) != 0) {
                    // 容错：向后逐块找下一个 OggS
                    uint8_t win[30];
                    std::memcpy(win, hdr, 27);
                    size_t wl = 27;
                    bool ok = false;
                    while (true) {
                        size_t hit = (size_t)-1;
                        for (size_t i = 0; i + 4 <= wl; ++i)
                            if (win[i] == 'O' && win[i + 1] == 'g' && win[i + 2] == 'g' && win[i + 3] == 'S') {
                                hit = i;
                                break;
                            }
                        if (hit != (size_t)-1) {
                            size_t keep = wl - hit;
                            std::memmove(win, win + hit, keep);
                            wl = keep;
                            size_t need = 27 - wl;
                            size_t g2 = std::fread(win + wl, 1, need, fp);
                            wl += g2;
                            if (wl < 27) break;
                            ok = true;
                            break;
                        }
                        if (wl < 4) break;
                        std::memmove(win, win + wl - 3, 3);
                        wl = 3;
                        size_t g2 = std::fread(win + wl, 1, 27 - wl, fp);
                        wl += g2;
                        if (wl < 27) break;
                    }
                    if (!ok) break;
                    std::memcpy(hdr, win, 27);
                }
                const uint8_t hdr_type = hdr[5];
                const uint32_t serial = rd32(hdr + 14);
                const int nseg = hdr[26];
                if (nseg > 0 && std::fread(lace, 1, (size_t)nseg, fp) != (size_t)nseg) break;
                uint32_t total = 0;
                for (int i = 0; i < nseg; ++i) total += lace[i];
                uint32_t consumed = 0;
                if (!found && (hdr_type & 0x02) && nseg > 0 && lace[0] >= 7 && total >= 7) {
                    uint8_t id[7];
                    if (std::fread(id, 1, 7, fp) != 7) break;
                    consumed = 7;
                    if (id[0] == 0x80 && std::memcmp(id + 1, "theora", 6) == 0) {
                        found = true;
                        ser = serial;
                    }
                }
                if (found && serial == ser) {
                    for (int i = 0; i < nseg; ++i)
                        if (lace[i] < 255) ++count;
                }
                if (fseek64(fp, (int64_t)(total - consumed), SEEK_CUR) != 0) break;
            }
            bytes_read = save_read;
            return count;
        }
        uint64_t sp = 0;
        while (true) {
            PageInfo pi;
            uint64_t next = sp;
            if (!read_page_info(sp, pi, &next)) break;
            if (!found) {
                if ((pi.hdr_type & 0x02) && pi.nseg > 0 && pi.lace[0] >= 7 && pi.body_len >= 7) {
                    uint8_t id[7];
                    if (read_at(pi.body_off, id, 7) && id[0] == 0x80 && std::memcmp(id + 1, "theora", 6) == 0) {
                        found = true;
                        ser = pi.serial;
                    }
                }
            }
            if (found && pi.serial == ser) {
                for (int i = 0; i < pi.nseg; ++i)
                    if (pi.lace[i] < 255) ++count;
            }
            sp = next;
        }
        bytes_read = save_read;  // 扫描读量不计入统计（仅页头，可忽略）
        return count;
    }

    // 从头解析 Ogg 头部包：找到 theora 流并喂满 3 个头部包（直到 th_decode_headerin 返回 0）
    bool read_headers(std::string* err) {
        int ret = 1;
        while (ret != 0) {
            OgvPacket pk;
            if (!next_packet(pk)) {
                if (err) *err = have_theora ? "theora: missing headers" : "ogg: no theora stream";
                return false;
            }
            ogg_packet op;
            std::memset(&op, 0, sizeof(op));
            op.packet = pk.data.data();
            op.bytes = (long)pk.data.size();
            op.b_o_s = (header_packets == 0) ? 1 : 0;
            op.e_o_s = pk.eos ? 1 : 0;
            op.granulepos = pk.granule;
            op.packetno = (ogg_int64_t)header_packets;
            ++header_packets;
            ++packet_counter;
            ret = th_decode_headerin(&info, &comment, &setup, &op);
            if (ret < 0) {
                if (err) *err = "theora: bad header";
                return false;
            }
        }
        return true;
    }

    // 重置流状态并重新读取 3 个头部包、分配解码器（open 与 rewind 共用）
    bool start(std::string* err) {
        if (dec) { th_decode_free(dec); dec = nullptr; }
        if (setup) { th_setup_free(setup); setup = nullptr; }
        th_info_clear(&info);
        th_comment_clear(&comment);
        th_info_init(&info);
        th_comment_init(&comment);
        pos = 0;
        have_theora = false;
        serial = 0;
        cur.clear();
        ready.clear();
        src_eof = false;
        page_idx = 0;
        header_packets = 0;
        packet_counter = 0;
        if (!read_headers(err)) return false;
        if (!setup || info.frame_width == 0 || info.frame_height == 0) {
            if (err) *err = "theora: missing headers";
            return false;
        }
        dec = th_decode_alloc(&info, setup);
        if (!dec) {
            if (err) *err = "theora: decode alloc failed";
            return false;
        }
        return true;
    }
};

OgvVideoFile::OgvVideoFile() = default;
OgvVideoFile::~OgvVideoFile() = default;

bool OgvVideoFile::open(const std::vector<uint8_t>& data, std::string* err) {
    impl_.reset();
    frame_bgra_.clear();
    decoded_ = 0;
    next_packet_ = 0;
    if (data.empty()) {
        if (err) *err = "ogg: empty";
        return false;
    }
    std::unique_ptr<Impl> im(new Impl());
    im->mem = data;
    im->file_size = data.size();
    if (!im->start(err)) return false;
    int total_packets = im->scan_count_packets();
    im->bytes_read = data.size();  // 内存模式已持有整套字节
    width_ = (int)im->info.pic_width > 0 ? (int)im->info.pic_width : (int)im->info.frame_width;
    height_ = (int)im->info.pic_height > 0 ? (int)im->info.pic_height : (int)im->info.frame_height;
    pic_x_ = (int)im->info.pic_x;
    pic_y_ = (int)im->info.pic_y;
    fps_ = (im->info.fps_numerator > 0 && im->info.fps_denominator > 0)
               ? (double)im->info.fps_numerator / (double)im->info.fps_denominator
               : 25.0;
    frame_count_ = total_packets > im->header_packets ? total_packets - im->header_packets : 0;  // 头部阶段实际消费 4 包（与旧实现一致的口径）
    impl_ = std::move(im);
    return true;
}

bool OgvVideoFile::open_file(const std::string& path, std::string* err) {
    impl_.reset();
    frame_bgra_.clear();
    decoded_ = 0;
    next_packet_ = 0;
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
        if (err) *err = "cannot open " + path;
        return false;
    }
    // 64 位：fseeko/ftello（POSIX）或 _fseeki64/_ftelli64（Windows）
    if (fseek64(f, 0, SEEK_END) != 0) { std::fclose(f); if (err) *err = "seek failed"; return false; }
    int64_t sz64 = ftell64(f);
    if (fseek64(f, 0, SEEK_SET) != 0) { std::fclose(f); if (err) *err = "seek failed"; return false; }
    if (sz64 <= 0) {
        std::fclose(f);
        if (err) *err = "empty file";
        return false;
    }
    std::unique_ptr<Impl> im(new Impl());
    im->fp = f;
    im->file_size = (uint64_t)sz64;
    if (!im->start(err)) return false;
    int total_packets = im->scan_count_packets();
    width_ = (int)im->info.pic_width > 0 ? (int)im->info.pic_width : (int)im->info.frame_width;
    height_ = (int)im->info.pic_height > 0 ? (int)im->info.pic_height : (int)im->info.frame_height;
    pic_x_ = (int)im->info.pic_x;
    pic_y_ = (int)im->info.pic_y;
    fps_ = (im->info.fps_numerator > 0 && im->info.fps_denominator > 0)
               ? (double)im->info.fps_numerator / (double)im->info.fps_denominator
               : 25.0;
    frame_count_ = total_packets > im->header_packets ? total_packets - im->header_packets : 0;  // 头部阶段实际消费 4 包（与旧实现一致的口径）
    impl_ = std::move(im);
    return true;
}

bool OgvVideoFile::streaming() const { return impl_ && impl_->fp != nullptr; }
uint64_t OgvVideoFile::file_bytes() const { return impl_ ? impl_->file_size : 0; }
uint64_t OgvVideoFile::bytes_read() const { return impl_ ? impl_->bytes_read : 0; }

int OgvVideoFile::width() const { return width_; }
int OgvVideoFile::height() const { return height_; }
double OgvVideoFile::fps() const { return fps_; }

bool OgvVideoFile::finished() const {
    return impl_ && impl_->src_eof && impl_->ready.empty();
}

void OgvVideoFile::rewind() {
    if (!impl_ || !impl_->dec) return;
    // 重新分配解码器并从头喂 3 个头部包（流式：重新读页，不保留全量包）
    impl_->start(nullptr);
    next_packet_ = 0;
    decoded_ = 0;
}

bool OgvVideoFile::decode_next() {
    if (!impl_ || !impl_->dec) return false;
    while (true) {
        OgvPacket pk;
        if (!impl_->next_packet(pk)) return false;
        ++next_packet_;
        ogg_packet op;
        std::memset(&op, 0, sizeof(op));
        op.packet = pk.data.data();
        op.bytes = (long)pk.data.size();
        op.b_o_s = 0;
        op.e_o_s = pk.eos ? 1 : 0;
        op.granulepos = pk.granule;
        op.packetno = (ogg_int64_t)(impl_->packet_counter++);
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
}

}  // namespace vgemu
