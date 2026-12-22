// VGEmu core — WMV3/ASF（及其它 MF 可解格式）视频 / AAC-LC 等音频：Windows Media Foundation 动态加载
//   - 仅 Windows：LoadLibrary("mfplat.dll"/"mfreadwrite.dll") + GetProcAddress，不静态链接 MF。
//   - 视频：IMFSourceReader 同步模式，输出 RGB32(BGRA)；不支持 RGB32 时回退 NV12 自行转 BGRA。
//   - 音频：IMFSourceReader 输出 PCM16 交错采样（用于 AAC-LC .m4a / WMA 等）。
//   - 非 Windows（iOS 等）：返回 false（"MF unavailable"）。
// 许可说明：只调用系统公开 COM 接口（动态解析），无第三方源码。
#include "vgemu/wmv_mf.h"

#include <cstdio>
#include <cstring>

#ifdef _WIN32

// INITGUID：在本 TU 本地定义所需的 MF GUID（避免链接 mfplat.lib / libuuid.a）
#define INITGUID
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>

namespace vgemu {

namespace {

typedef HRESULT(WINAPI* PFN_MFStartup)(ULONG, DWORD);
typedef HRESULT(WINAPI* PFN_MFShutdown)(void);
typedef HRESULT(WINAPI* PFN_MFCreateFile)(MF_FILE_ACCESSMODE, MF_FILE_OPENMODE, MF_FILE_FLAGS, LPCWSTR,
                                          IMFByteStream**);
typedef HRESULT(WINAPI* PFN_MFCreateAttributes)(IMFAttributes**, UINT32);
typedef HRESULT(WINAPI* PFN_MFCreateMediaType)(IMFMediaType**);
typedef HRESULT(WINAPI* PFN_MFCreateSourceReaderFromByteStream)(IMFByteStream*, IMFAttributes*,
                                                                 IMFSourceReader**);

struct MfApi {
    HMODULE plat = nullptr, rw = nullptr, ole = nullptr;
    typedef HRESULT(STDAPICALLTYPE* PFN_CoInitializeEx)(LPVOID, DWORD);
    PFN_CoInitializeEx CoInitializeExFn = nullptr;
    PFN_MFStartup MFStartup = nullptr;
    PFN_MFShutdown MFShutdown = nullptr;
    PFN_MFCreateFile MFCreateFile = nullptr;
    PFN_MFCreateAttributes MFCreateAttributes = nullptr;
    PFN_MFCreateMediaType MFCreateMediaType = nullptr;
    PFN_MFCreateSourceReaderFromByteStream MFCreateSourceReaderFromByteStream = nullptr;
    bool ok = false;
    int startup_ref = 0;

    MfApi() {
        plat = LoadLibraryW(L"mfplat.dll");
        rw = LoadLibraryW(L"mfreadwrite.dll");
        if (!plat || !rw) return;
        // ole32.dll 也动态解析（不新增链接依赖 -lole32；iOS 分支不编译这段）
        ole = LoadLibraryW(L"ole32.dll");
        if (ole) CoInitializeExFn = (PFN_CoInitializeEx)(void*)GetProcAddress(ole, "CoInitializeEx");
        MFStartup = (PFN_MFStartup)(void*)GetProcAddress(plat, "MFStartup");
        MFShutdown = (PFN_MFShutdown)(void*)GetProcAddress(plat, "MFShutdown");
        MFCreateFile = (PFN_MFCreateFile)(void*)GetProcAddress(plat, "MFCreateFile");
        MFCreateAttributes = (PFN_MFCreateAttributes)(void*)GetProcAddress(plat, "MFCreateAttributes");
        MFCreateMediaType = (PFN_MFCreateMediaType)(void*)GetProcAddress(plat, "MFCreateMediaType");
        MFCreateSourceReaderFromByteStream = (PFN_MFCreateSourceReaderFromByteStream)(void*)GetProcAddress(
            rw, "MFCreateSourceReaderFromByteStream");
        ok = MFStartup && MFShutdown && MFCreateFile && MFCreateAttributes && MFCreateMediaType &&
             MFCreateSourceReaderFromByteStream;
    }
    // 每对象成对调用 start()/stop()；启动失败返回 HRESULT
    HRESULT start() {
        if (!ok) return E_FAIL;
        static bool com_inited = false;
        if (!com_inited && CoInitializeExFn) {
            HRESULT hr = CoInitializeExFn(nullptr, COINIT_MULTITHREADED);
            if (SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE) com_inited = true;
        }
        HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
        if (FAILED(hr)) hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
        if (SUCCEEDED(hr)) ++startup_ref;
        return hr;
    }
    void stop() {
        if (!ok) return;
        if (startup_ref > 0) {
            --startup_ref;
            MFShutdown();
        }
    }
};

MfApi& mfapi() {
    static MfApi a;
    return a;
}

const GUID kNullGuid = {0, 0, 0, {0, 0, 0, 0, 0, 0, 0, 0}};

std::wstring widen_path(const std::string& path) {
    int n = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, &w[0], n);
    if (!w.empty() && w.back() == L'\0') w.pop_back();
    return w;
}

std::string hresult_str(const char* what, HRESULT hr) {
    char b[96];
    std::snprintf(b, sizeof(b), "%s (hr=0x%08lX)", what, (unsigned long)hr);
    return b;
}

// GUID（MFVideoFormat_* 的 Data1 按 little-endian 存 fourcc，FCC('WMV3')=0x33564D57）→ 四字符串
std::string guid_fourcc(const GUID& g) {
    char c[4] = {(char)(g.Data1 & 0xFF), (char)((g.Data1 >> 8) & 0xFF),
                 (char)((g.Data1 >> 16) & 0xFF), (char)((g.Data1 >> 24) & 0xFF)};
    bool printable = true;
    for (int i = 0; i < 4; ++i) {
        unsigned char u = (unsigned char)c[i];
        if (u < 0x20 || u > 0x7E) printable = false;
    }
    if (printable) return std::string(c, 4);
    char b[40];
    std::snprintf(b, sizeof(b), "{%08lX-%04X-%04X}", (unsigned long)g.Data1, g.Data2, g.Data3);
    return b;
}

void get_frame_size(IMFAttributes* a, UINT32* w, UINT32* h) {
    UINT64 v = 0;
    if (SUCCEEDED(a->GetUINT64(MF_MT_FRAME_SIZE, &v))) {
        *w = (UINT32)(v >> 32);
        *h = (UINT32)(v & 0xFFFFFFFFull);
    }
}

void get_frame_rate(IMFAttributes* a, double* fps) {
    UINT64 v = 0;
    if (SUCCEEDED(a->GetUINT64(MF_MT_FRAME_RATE, &v))) {
        UINT32 num = (UINT32)(v >> 32), den = (UINT32)(v & 0xFFFFFFFFull);
        if (num > 0 && den > 0) *fps = (double)num / (double)den;
    }
}

}  // namespace

struct WmvMfVideoFile::Impl {
    IMFSourceReader* reader = nullptr;
    IMFMediaType* cur_type = nullptr;
    bool started = false;
    bool use_rgb32 = true;
    UINT32 out_w = 0, out_h = 0;
    LONG stride = 0;
    int frame_w = 0, frame_h = 0;
    std::vector<uint8_t> bgra;
    bool eof = false;
    int read_calls = 0;

    ~Impl() { close(); }
    void close() {
        if (cur_type) { cur_type->Release(); cur_type = nullptr; }
        if (reader) { reader->Release(); reader = nullptr; }
        if (started) { mfapi().stop(); started = false; }
    }
};

WmvMfVideoFile::WmvMfVideoFile() : impl_(new Impl()) {}
WmvMfVideoFile::~WmvMfVideoFile() = default;
bool WmvMfVideoFile::valid() const { return impl_ && impl_->reader != nullptr; }
int WmvMfVideoFile::width() const { return width_; }
int WmvMfVideoFile::height() const { return height_; }
double WmvMfVideoFile::fps() const { return fps_; }
double WmvMfVideoFile::duration_ms() const { return duration_ms_; }
const std::string& WmvMfVideoFile::codec() const { return codec_; }
const std::string& WmvMfVideoFile::pixel_format() const { return pixel_format_; }
const std::string& WmvMfVideoFile::format() const { return format_; }
size_t WmvMfVideoFile::decoded_count() const { return decoded_; }
const uint8_t* WmvMfVideoFile::frame_bgra() const {
    if (!impl_ || impl_->bgra.empty()) return nullptr;
    return impl_->bgra.data();
}
int WmvMfVideoFile::frame_w() const { return impl_ ? impl_->frame_w : 0; }
int WmvMfVideoFile::frame_h() const { return impl_ ? impl_->frame_h : 0; }

void WmvMfVideoFile::close() {
    if (impl_) impl_->close();
    bgra_.clear();
    decoded_ = 0;
    width_ = height_ = 0;
    fps_ = duration_ms_ = 0.0;
    codec_.clear();
    pixel_format_.clear();
    format_.clear();
}

bool WmvMfVideoFile::open_file(const std::string& path, std::string* err) {
    close();
    MfApi& api = mfapi();
    if (!api.ok) {
        if (err) *err = "wmv: MF unavailable (mfplat/mfreadwrite not loadable)";
        return false;
    }
    HRESULT hr = api.start();
    if (FAILED(hr)) {
        if (err) *err = hresult_str("wmv: MFStartup failed", hr);
        return false;
    }
    impl_->started = true;
    std::wstring w = widen_path(path);
    IMFByteStream* bs = nullptr;
    hr = api.MFCreateFile(MF_ACCESSMODE_READ, MF_OPENMODE_FAIL_IF_NOT_EXIST, MF_FILEFLAGS_NONE, w.c_str(), &bs);
    if (FAILED(hr) || !bs) {
        if (err) *err = hresult_str("wmv: MFCreateFile failed", hr);
        impl_->close();
        return false;
    }
    IMFAttributes* attrs = nullptr;
    if (SUCCEEDED(api.MFCreateAttributes(&attrs, 2)) && attrs) {
        attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    }
    hr = api.MFCreateSourceReaderFromByteStream(bs, attrs, &impl_->reader);
    if (FAILED(hr) || !impl_->reader) {
        // 回退：不带任何属性再试（少数环境属性组合会 E_INVALIDARG）
        if (impl_->reader) { impl_->reader->Release(); impl_->reader = nullptr; }
        hr = api.MFCreateSourceReaderFromByteStream(bs, nullptr, &impl_->reader);
    }
    bs->Release();
    if (attrs) attrs->Release();
    if (FAILED(hr) || !impl_->reader) {
        if (err) *err = hresult_str("wmv: MFCreateSourceReaderFromByteStream failed", hr);
        impl_->close();
        return false;
    }
    // 只选视频流
    impl_->reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
    hr = impl_->reader->SetStreamSelection(MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
    if (FAILED(hr)) {
        if (err) *err = hresult_str("wmv: no video stream", hr);
        impl_->close();
        return false;
    }
    // 原生媒体类型：编码 fourcc / 分辨率 / 帧率
    IMFMediaType* native = nullptr;
    hr = impl_->reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &native);
    if (FAILED(hr) || !native) {
        if (err) *err = hresult_str("wmv: GetNativeMediaType failed", hr);
        impl_->close();
        return false;
    }
    GUID sub = kNullGuid;
    if (SUCCEEDED(native->GetGUID(MF_MT_SUBTYPE, &sub))) codec_ = guid_fourcc(sub);
    UINT32 nw = 0, nh = 0;
    get_frame_size(native, &nw, &nh);
    double nfps = 0.0;
    get_frame_rate(native, &nfps);
    native->Release();
    width_ = (int)nw;
    height_ = (int)nh;
    fps_ = nfps > 0 ? nfps : 30.0;

    // 时长（100ns）
    {
        PROPVARIANT var;
        std::memset(&var, 0, sizeof(var));
        if (SUCCEEDED(impl_->reader->GetPresentationAttribute(MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &var))) {
            if (var.vt == VT_UI8) duration_ms_ = (double)var.uhVal.QuadPart / 10000.0;
            else if (var.vt == VT_I8) duration_ms_ = (double)var.hVal.QuadPart / 10000.0;
        }
    }

    // 请求输出 RGB32；失败回退 NV12
    auto try_set = [&](const GUID& fmt) -> bool {
        IMFMediaType* out = nullptr;
        if (FAILED(api.MFCreateMediaType(&out)) || !out) return false;
        out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        out->SetGUID(MF_MT_SUBTYPE, fmt);
        hr = impl_->reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, out);
        out->Release();
        return SUCCEEDED(hr);
    };
    bool rgb_ok = try_set(MFVideoFormat_RGB32);
    if (!rgb_ok) rgb_ok = try_set(MFVideoFormat_NV12);
    if (!rgb_ok) {
        if (err) *err = hresult_str("wmv: SetCurrentMediaType RGB32/NV12 failed", hr);
        impl_->close();
        return false;
    }
    hr = impl_->reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &impl_->cur_type);
    if (FAILED(hr) || !impl_->cur_type) {
        if (err) *err = hresult_str("wmv: GetCurrentMediaType failed", hr);
        impl_->close();
        return false;
    }
    GUID cur_fmt = kNullGuid;
    impl_->cur_type->GetGUID(MF_MT_SUBTYPE, &cur_fmt);
    impl_->use_rgb32 = (cur_fmt == MFVideoFormat_RGB32);
    pixel_format_ = impl_->use_rgb32 ? "RGB32" : "NV12";
    get_frame_size(impl_->cur_type, &impl_->out_w, &impl_->out_h);
    if (impl_->out_w == 0 || impl_->out_h == 0) {
        impl_->out_w = nw;
        impl_->out_h = nh;
    }
    if (impl_->use_rgb32) {
        UINT32 st = 0;
        if (SUCCEEDED(impl_->cur_type->GetUINT32(MF_MT_DEFAULT_STRIDE, &st))) impl_->stride = (LONG)st;
        if (impl_->stride == 0) impl_->stride = (LONG)(impl_->out_w * 4);
    }
    format_ = (codec_.empty() ? std::string("mf") : codec_) + "/mf";
    impl_->frame_w = (int)impl_->out_w;
    impl_->frame_h = (int)impl_->out_h;
    return true;
}

bool WmvMfVideoFile::decode_next(std::string* err) {
    if (!impl_ || !impl_->reader) {
        if (err) *err = "wmv: not open";
        return false;
    }
    for (int guard = 0; guard < 2000; ++guard) {
        DWORD streamIndex = 0, flags = 0;
        LONGLONG ts = 0;
        IMFSample* sample = nullptr;
        HRESULT hr = impl_->reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &streamIndex, &flags, &ts,
                                               &sample);
        impl_->read_calls++;
        if (FAILED(hr)) {
            if (err) *err = hresult_str("wmv: ReadSample failed", hr);
            return false;
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
            if (sample) sample->Release();
            impl_->eof = true;
            return false;
        }
        if (!sample) continue;  // STREAMTICK / 类型变化通知等：继续读
        if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
            // 类型中途变化：刷新当前类型（分辨率/步幅）
            if (impl_->cur_type) { impl_->cur_type->Release(); impl_->cur_type = nullptr; }
            impl_->reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &impl_->cur_type);
            if (impl_->cur_type) {
                get_frame_size(impl_->cur_type, &impl_->out_w, &impl_->out_h);
                if (impl_->use_rgb32) {
                    UINT32 st = 0;
                    if (SUCCEEDED(impl_->cur_type->GetUINT32(MF_MT_DEFAULT_STRIDE, &st))) impl_->stride = (LONG)st;
                    if (impl_->stride == 0) impl_->stride = (LONG)(impl_->out_w * 4);
                }
                impl_->frame_w = (int)impl_->out_w;
                impl_->frame_h = (int)impl_->out_h;
            }
        }
        IMFMediaBuffer* buf = nullptr;
        hr = sample->ConvertToContiguousBuffer(&buf);
        if (FAILED(hr) || !buf) {
            sample->Release();
            continue;
        }
        BYTE* data = nullptr;
        DWORD cb = 0;
        hr = buf->Lock(&data, nullptr, &cb);
        if (FAILED(hr) || !data) {
            buf->Release();
            sample->Release();
            continue;
        }
        const int w = (int)impl_->out_w, h = (int)impl_->out_h;
        bool ok = false;
        if (impl_->use_rgb32 && w > 0 && h > 0) {
            LONG st = impl_->stride;
            if (st == 0) st = (LONG)(w * 4);
            size_t pitch = (size_t)(st < 0 ? -st : st);
            if (pitch < (size_t)w * 4) pitch = (size_t)w * 4;
            if (cb >= (DWORD)(pitch * (size_t)(h - 1) + (size_t)w * 4)) {
                impl_->bgra.resize((size_t)w * (size_t)h * 4);
                const BYTE* base = data;
                if (st < 0) base = data + (size_t)(h - 1) * pitch;  // bottom-up：第一行在缓冲末尾
                for (int y = 0; y < h; ++y) {
                    const BYTE* src = (st < 0) ? (base - (size_t)y * pitch) : (base + (size_t)y * pitch);
                    uint8_t* dst = impl_->bgra.data() + (size_t)y * w * 4;
                    for (int x = 0; x < w; ++x) {
                        dst[x * 4 + 0] = src[x * 4 + 0];
                        dst[x * 4 + 1] = src[x * 4 + 1];
                        dst[x * 4 + 2] = src[x * 4 + 2];
                        dst[x * 4 + 3] = 255;
                    }
                }
                ok = true;
            }
        } else if (!impl_->use_rgb32 && w > 0 && h > 0 && cb >= (DWORD)((size_t)w * (size_t)h * 3 / 2)) {
            // NV12：Y 平面 h 行（步幅 w），UV 交错平面在其后
            const uint8_t* yp = data;
            const uint8_t* uvp = data + (size_t)w * (size_t)h;
            impl_->bgra.resize((size_t)w * (size_t)h * 4);
            for (int y = 0; y < h; ++y) {
                for (int x = 0; x < w; ++x) {
                    int Yv = (int)yp[(size_t)y * w + x] - 16;
                    if (Yv < 0) Yv = 0;
                    size_t uv = ((size_t)(y / 2) * (size_t)w) + (size_t)((x / 2) * 2);
                    int cbv = (int)uvp[uv] - 128;
                    int crv = (int)uvp[uv + 1] - 128;
                    int r = (298 * Yv + 409 * crv + 128) >> 8;
                    int g = (298 * Yv - 100 * cbv - 208 * crv + 128) >> 8;
                    int b = (298 * Yv + 516 * cbv + 128) >> 8;
                    uint8_t* q = impl_->bgra.data() + ((size_t)y * w + x) * 4;
                    q[0] = (uint8_t)(b < 0 ? 0 : b > 255 ? 255 : b);
                    q[1] = (uint8_t)(g < 0 ? 0 : g > 255 ? 255 : g);
                    q[2] = (uint8_t)(r < 0 ? 0 : r > 255 ? 255 : r);
                    q[3] = 255;
                }
            }
            ok = true;
        }
        buf->Unlock();
        buf->Release();
        sample->Release();
        if (!ok) continue;
        ++decoded_;
        return true;
    }
    if (err) *err = "wmv: too many empty reads";
    return false;
}

// ---------------- 音频（AAC-LC / WMA / MP3 → PCM16） ----------------
bool mf_decode_audio_file(const std::string& path, OggPcm& out, std::string* err) {
    out = OggPcm{};
    MfApi& api = mfapi();
    if (!api.ok) {
        if (err) *err = "mf-audio: MF unavailable";
        return false;
    }
    HRESULT hr = api.start();
    if (FAILED(hr)) {
        if (err) *err = hresult_str("mf-audio: MFStartup failed", hr);
        return false;
    }
    struct Guard {
        bool started;
        ~Guard() { if (started) mfapi().stop(); }
    } guard{true};
    std::wstring w = widen_path(path);
    IMFByteStream* bs = nullptr;
    hr = api.MFCreateFile(MF_ACCESSMODE_READ, MF_OPENMODE_FAIL_IF_NOT_EXIST, MF_FILEFLAGS_NONE, w.c_str(), &bs);
    if (FAILED(hr) || !bs) {
        if (err) *err = hresult_str("mf-audio: MFCreateFile failed", hr);
        return false;
    }
    IMFSourceReader* reader = nullptr;
    hr = api.MFCreateSourceReaderFromByteStream(bs, nullptr, &reader);
    bs->Release();
    if (FAILED(hr) || !reader) {
        if (err) *err = hresult_str("mf-audio: CreateSourceReader failed", hr);
        return false;
    }
    struct Rel {
        IMFSourceReader* r;
        ~Rel() { if (r) r->Release(); }
    } rel{reader};
    reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
    hr = reader->SetStreamSelection(MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE);
    if (FAILED(hr)) {
        if (err) *err = hresult_str("mf-audio: no audio stream", hr);
        return false;
    }
    // 原生参数
    IMFMediaType* native = nullptr;
    UINT32 nch = 2, nrate = 44100;
    if (SUCCEEDED(reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &native)) && native) {
        native->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &nch);
        native->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &nrate);
        native->Release();
    }
    if (nch > 2) nch = 2;  // OggPcm 仅支持 1-2 声道
    // 目标 PCM16（保持源采样率/声道）
    IMFMediaType* outt = nullptr;
    hr = api.MFCreateMediaType(&outt);
    if (FAILED(hr) || !outt) {
        if (err) *err = hresult_str("mf-audio: MFCreateMediaType failed", hr);
        return false;
    }
    outt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    outt->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    outt->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    outt->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, nch);
    outt->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, nrate);
    hr = reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, outt);
    if (FAILED(hr)) {
        // 回退：只指定 MAJOR/SUBTYPE/BITS，让 MF 决定采样率与声道
        outt->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        hr = reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, outt);
    }
    outt->Release();
    if (FAILED(hr)) {
        if (err) *err = hresult_str("mf-audio: SetCurrentMediaType PCM failed", hr);
        return false;
    }
    IMFMediaType* cur = nullptr;
    UINT32 rate = nrate, ch = nch, bits = 16;
    if (SUCCEEDED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, &cur)) && cur) {
        cur->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate);
        cur->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch);
        cur->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &bits);
        cur->Release();
    }
    if (ch == 0 || ch > 2 || rate == 0 || bits != 16) {
        if (err) *err = "mf-audio: unexpected PCM format (ch=" + std::to_string(ch) + " rate=" + std::to_string(rate) +
                        " bits=" + std::to_string(bits) + ")";
        return false;
    }
    out.sample_rate = (int)rate;
    out.channels = (int)ch;
    for (int guard2 = 0; guard2 < 1000000; ++guard2) {
        DWORD idx = 0, flags = 0;
        LONGLONG ts = 0;
        IMFSample* sample = nullptr;
        hr = reader->ReadSample(MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &idx, &flags, &ts, &sample);
        if (FAILED(hr)) {
            if (err) *err = hresult_str("mf-audio: ReadSample failed", hr);
            return false;
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
            if (sample) sample->Release();
            break;
        }
        if (!sample) continue;
        IMFMediaBuffer* buf = nullptr;
        if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && buf) {
            BYTE* data = nullptr;
            DWORD cb = 0;
            if (SUCCEEDED(buf->Lock(&data, nullptr, &cb)) && data) {
                size_t nsamp = (size_t)cb / 2;
                size_t old = out.pcm.size();
                out.pcm.resize(old + nsamp);
                std::memcpy(out.pcm.data() + old, data, nsamp * 2);
                buf->Unlock();
            }
            buf->Release();
        }
        sample->Release();
    }
    return !out.pcm.empty();
}

bool mf_available() { return mfapi().ok; }

}  // namespace vgemu

#else  // !_WIN32 — iOS 等平台：无 Media Foundation

namespace vgemu {

struct WmvMfVideoFile::Impl {};

WmvMfVideoFile::WmvMfVideoFile() : impl_(new Impl()) {}
WmvMfVideoFile::~WmvMfVideoFile() = default;
bool WmvMfVideoFile::valid() const { return false; }
int WmvMfVideoFile::width() const { return 0; }
int WmvMfVideoFile::height() const { return 0; }
double WmvMfVideoFile::fps() const { return 0.0; }
double WmvMfVideoFile::duration_ms() const { return 0.0; }
const std::string& WmvMfVideoFile::codec() const { return codec_; }
const std::string& WmvMfVideoFile::pixel_format() const { return pixel_format_; }
const std::string& WmvMfVideoFile::format() const { return format_; }
size_t WmvMfVideoFile::decoded_count() const { return 0; }
bool WmvMfVideoFile::open_file(const std::string&, std::string* err) {
    if (err) *err = "wmv: Media Foundation unavailable on this platform";
    return false;
}
void WmvMfVideoFile::close() {}
bool WmvMfVideoFile::decode_next(std::string* err) {
    if (err) *err = "wmv: Media Foundation unavailable on this platform";
    return false;
}
const uint8_t* WmvMfVideoFile::frame_bgra() const { return nullptr; }
int WmvMfVideoFile::frame_w() const { return 0; }
int WmvMfVideoFile::frame_h() const { return 0; }

bool mf_decode_audio_file(const std::string&, OggPcm& out, std::string* err) {
    out = OggPcm{};
    if (err) *err = "mf-audio: Media Foundation unavailable on this platform";
    return false;
}
bool mf_available() { return false; }

}  // namespace vgemu

#endif
