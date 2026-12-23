// VGEmu core — MPEG-1 Program Stream 解码（pl_mpeg MIT 封装）
//   - 视频：MPEG-1 video → BGRA（plm_frame_to_bgra：BT.601 YCbCr→RGB）
//   - 音频：MPEG-1 Layer II（MP2）→ 交错 int16 立体声
//   - 文件模式：plm_buffer_create_with_file（内部已改 64 位 seek/ftell，支持 >2GiB）
//   - 内存模式：plm_buffer_create_with_memory（拷贝一份字节）
#include "vgemu/mpeg_video.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "vgemu/io64.h"

#ifdef _WIN32
#include <windows.h>
#endif
#ifndef TRUE
#define TRUE 1
#endif
#ifndef FALSE
#define FALSE 0
#endif

extern "C" {
#include "../third_party/pl_mpeg/pl_mpeg.h"
}

namespace vgemu {

struct MpegVideoFile::Impl {
    plm_t* plm = nullptr;
    std::vector<uint8_t> mem;       // 内存模式持有
    std::vector<uint8_t> bgra;      // 当前帧 BGRA
    bool file_mode = false;
    std::string path;               // 文件模式：decode_all_audio 另开实例时复用
    bool ended = false;

    ~Impl() { destroy(); }
    void destroy() {
        if (plm) {
            plm_destroy(plm);
            plm = nullptr;
        }
    }
    void reset_common() {
        destroy();
        mem.clear();
        bgra.clear();
        file_mode = false;
        path.clear();
        ended = false;
    }
};

namespace {

FILE* open_wide(const std::string& path) {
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

}  // namespace

MpegVideoFile::MpegVideoFile() : impl_(new Impl()) {}
MpegVideoFile::~MpegVideoFile() = default;

void MpegVideoFile::close() {
    if (impl_) impl_->reset_common();
    width_ = height_ = 0;
    fps_ = duration_ms_ = 0.0;
    format_.clear();
    decoded_ = 0;
}

bool MpegVideoFile::valid() const { return impl_ && impl_->plm != nullptr; }
int MpegVideoFile::width() const { return width_; }
int MpegVideoFile::height() const { return height_; }
double MpegVideoFile::fps() const { return fps_; }
double MpegVideoFile::duration_ms() const { return duration_ms_; }
const std::string& MpegVideoFile::format() const { return format_; }
int MpegVideoFile::decoded_count() const { return decoded_; }
bool MpegVideoFile::finished() const {
    return !impl_ || !impl_->plm || impl_->ended || plm_has_ended(impl_->plm);
}
const uint8_t* MpegVideoFile::frame_bgra() const {
    if (!impl_ || impl_->bgra.empty()) return nullptr;
    return impl_->bgra.data();
}

bool MpegVideoFile::open_file(const std::string& path, std::string* err) {
    close();
    FILE* f = open_wide(path);
    if (!f) {
        if (err) *err = "mpeg: cannot open " + path;
        return false;
    }
    // plm_buffer_create_with_file(fh, TRUE)：close_when_done=TRUE → plm_destroy 时关闭 f
    plm_buffer_t* buf = plm_buffer_create_with_file(f, TRUE);
    if (!buf) {
        std::fclose(f);
        if (err) *err = "mpeg: buffer alloc failed";
        return false;
    }
    impl_->plm = plm_create_with_buffer(buf, TRUE);
    if (!impl_->plm) {
        plm_buffer_destroy(buf);
        if (err) *err = "mpeg: plm_create_with_buffer failed";
        return false;
    }
    impl_->file_mode = true;
    impl_->path = path;
    // 视频流先关音频（decode_all_audio 会另开实例）
    plm_set_video_enabled(impl_->plm, TRUE);
    plm_set_audio_enabled(impl_->plm, FALSE);
    int w = plm_get_width(impl_->plm);
    int h = plm_get_height(impl_->plm);
    if (w <= 0 || h <= 0) {
        close();
        if (err) *err = "mpeg: no MPEG-1 video stream (or unsupported variant)";
        return false;
    }
    width_ = w;
    height_ = h;
    double fr = plm_get_framerate(impl_->plm);
    fps_ = fr > 0 ? fr : 25.0;
    duration_ms_ = plm_get_duration(impl_->plm) * 1000.0;
    format_ = "mpeg1/plmpeg";
    return true;
}

bool MpegVideoFile::open(const std::vector<uint8_t>& bytes, std::string* err) {
    close();
    if (bytes.empty()) {
        if (err) *err = "mpeg: empty";
        return false;
    }
    impl_->mem = bytes;
    plm_buffer_t* buf = plm_buffer_create_with_memory(impl_->mem.data(), impl_->mem.size(), FALSE);
    if (!buf) {
        if (err) *err = "mpeg: buffer alloc failed";
        return false;
    }
    impl_->plm = plm_create_with_buffer(buf, TRUE);
    if (!impl_->plm) {
        plm_buffer_destroy(buf);
        if (err) *err = "mpeg: plm_create_with_buffer failed";
        return false;
    }
    impl_->file_mode = false;
    plm_set_video_enabled(impl_->plm, TRUE);
    plm_set_audio_enabled(impl_->plm, FALSE);
    int w = plm_get_width(impl_->plm);
    int h = plm_get_height(impl_->plm);
    if (w <= 0 || h <= 0) {
        close();
        if (err) *err = "mpeg: no MPEG-1 video stream (or unsupported variant)";
        return false;
    }
    width_ = w;
    height_ = h;
    double fr = plm_get_framerate(impl_->plm);
    fps_ = fr > 0 ? fr : 25.0;
    duration_ms_ = plm_get_duration(impl_->plm) * 1000.0;
    format_ = "mpeg1/plmpeg";
    return true;
}

void MpegVideoFile::rewind() {
    if (!impl_ || !impl_->plm) return;
    plm_rewind(impl_->plm);
    impl_->ended = false;
    decoded_ = 0;
}

bool MpegVideoFile::decode_next(std::string* err) {
    if (!impl_ || !impl_->plm) {
        if (err) *err = "mpeg: not open";
        return false;
    }
    plm_frame_t* f = plm_decode_video(impl_->plm);
    if (!f || f->width <= 0 || f->height <= 0) {
        impl_->ended = true;
        if (err) *err = "mpeg: end of stream or decode error";
        return false;
    }
    const int w = f->width, h = f->height;
    impl_->bgra.resize((size_t)w * (size_t)h * 4);
    plm_frame_to_bgra(f, impl_->bgra.data(), w * 4);
    width_ = w;
    height_ = h;
    ++decoded_;
    return true;
}

int MpegVideoFile::audio_sample_rate() const {
    if (!impl_ || !impl_->path.size()) return 0;
    // 另开只读音频实例探测采样率（无音频流返回 0）
    FILE* f = open_wide(impl_->path);
    if (!f) return 0;
    plm_buffer_t* buf = plm_buffer_create_with_file(f, TRUE);
    if (!buf) {
        std::fclose(f);
        return 0;
    }
    plm_t* a = plm_create_with_buffer(buf, TRUE);
    if (!a) {
        plm_buffer_destroy(buf);
        return 0;
    }
    plm_set_video_enabled(a, FALSE);
    plm_set_audio_enabled(a, TRUE);
    int rate = plm_get_samplerate(a);
    plm_destroy(a);
    return rate > 0 ? rate : 0;
}

bool MpegVideoFile::decode_all_audio(OggPcm& out, std::string* err) {
    out = OggPcm{};
    if (!impl_ || (!impl_->path.size() && impl_->mem.empty())) {
        if (err) *err = "mpeg: not open";
        return false;
    }
    plm_t* a = nullptr;
    if (impl_->file_mode) {
        FILE* f = open_wide(impl_->path);
        if (!f) {
            if (err) *err = "mpeg: cannot reopen for audio";
            return false;
        }
        plm_buffer_t* buf = plm_buffer_create_with_file(f, TRUE);
        if (!buf) {
            std::fclose(f);
            if (err) *err = "mpeg: audio buffer alloc failed";
            return false;
        }
        a = plm_create_with_buffer(buf, TRUE);
        if (!a) plm_buffer_destroy(buf);
    } else {
        plm_buffer_t* buf = plm_buffer_create_with_memory(impl_->mem.data(), impl_->mem.size(), FALSE);
        if (buf) {
            a = plm_create_with_buffer(buf, TRUE);
            if (!a) plm_buffer_destroy(buf);
        }
    }
    if (!a) {
        if (err) *err = "mpeg: audio instance failed";
        return false;
    }
    plm_set_video_enabled(a, FALSE);
    plm_set_audio_enabled(a, TRUE);
    int rate = plm_get_samplerate(a);
    if (rate <= 0) {
        plm_destroy(a);
        if (err) *err = "mpeg: no MP2 audio stream";
        return false;
    }
    out.sample_rate = rate;
    out.channels = 2;  // pl_mpeg 输出交错立体声
    bool any = false;
    for (int guard = 0; guard < 2000000; ++guard) {
        plm_samples_t* s = plm_decode_audio(a);
        if (!s) {
            if (plm_has_ended(a)) break;
            // 没有更多数据
            break;
        }
        size_t n = (size_t)s->count * 2;
        if (!n) continue;
        any = true;
        size_t old = out.pcm.size();
        out.pcm.resize(old + n);
        for (size_t i = 0; i < n; ++i) {
            float v = s->interleaved[i];
            int iv = (int)(v * 32767.0f + (v >= 0 ? 0.5f : -0.5f));
            if (iv > 32767) iv = 32767;
            if (iv < -32768) iv = -32768;
            out.pcm[old + i] = (int16_t)iv;
        }
    }
    plm_destroy(a);
    if (!any) {
        out = OggPcm{};
        if (err) *err = "mpeg: audio decode produced no samples";
        return false;
    }
    return true;
}

}  // namespace vgemu
