// VGEmu core — WAV / AAC(MF/Apple AudioToolbox) / MIDI 解码补充实现
#include "vgemu/audio_codecs.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "vgemu/webm_demux.h"
#include "vgemu/wmv_mf.h"

#ifdef _WIN32
#include <windows.h>
#endif

// R10：Apple 平台（iOS/macOS）AAC 走系统 AudioToolbox（ExtAudioFile），无 GPL、无第三方。
// 只在系统 SDK 头可用时启用；其它非 Windows 平台沿用 MF stub（返回 false）。
#if defined(__APPLE__) && defined(__has_include)
#if __has_include(<AudioToolbox/AudioToolbox.h>)
#define VGEMU_HAVE_AUDIOTOOLBOX 1
#include <AudioToolbox/AudioToolbox.h>
#include <CoreFoundation/CoreFoundation.h>
#endif
#endif

namespace vgemu {

namespace {

inline uint16_t rd16le(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
inline uint32_t rd32le(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
inline float rdf32le(const uint8_t* p) {
    float f;
    std::memcpy(&f, p, 4);
    return f;
}
inline double rdf64le(const uint8_t* p) {
    double d;
    std::memcpy(&d, p, 8);
    return d;
}
inline int16_t clamp16(double v) {
    if (v > 32767.0) return 32767;
    if (v < -32768.0) return -32768;
    return (int16_t)(v >= 0 ? v + 0.5 : v - 0.5);
}

}  // namespace

PcmStats pcm_stats(const OggPcm& pcm) {
    PcmStats st;
    st.frames = pcm.frames();
    st.seconds = pcm.sample_rate > 0 ? (double)st.frames / (double)pcm.sample_rate : 0.0;
    double peak = 0;
    long clipped = 0;
    for (int16_t s : pcm.pcm) {
        double a = s < 0 ? -(double)s : (double)s;
        if (a > peak) peak = a;
        if (s == 32767 || s == -32768) ++clipped;
    }
    st.peak = peak;
    st.clipped = clipped;
    return st;
}

// ------------------------------- WAV -------------------------------
bool decode_wav(const uint8_t* data, size_t size, OggPcm& out) {
    out = OggPcm{};
    if (!data || size < 44) return false;
    if (std::memcmp(data, "RIFF", 4) != 0 || std::memcmp(data + 8, "WAVE", 4) != 0) return false;
    uint16_t fmt_tag = 0, channels = 0, block_align = 0, bits = 0;
    uint32_t rate = 0;
    bool have_fmt = false;
    const uint8_t* pcm_bytes = nullptr;
    size_t pcm_len = 0;
    size_t pos = 12;
    while (pos + 8 <= size) {
        const uint8_t* id = data + pos;
        uint32_t csz = rd32le(data + pos + 4);
        size_t body = pos + 8;
        size_t avail = size - body;
        size_t clen = csz == 0xFFFFFFFFu ? avail : std::min<size_t>(csz, avail);
        if (std::memcmp(id, "fmt ", 4) == 0 && clen >= 16) {
            fmt_tag = rd16le(data + body);
            channels = rd16le(data + body + 2);
            rate = rd32le(data + body + 4);
            block_align = rd16le(data + body + 12);
            bits = rd16le(data + body + 14);
            if (fmt_tag == 0xFFFE && clen >= 40) {
                fmt_tag = rd16le(data + body + 24);  // SubFormat GUID 前两字节 = 实际 wFormatTag
            }
            have_fmt = true;
        } else if (std::memcmp(id, "data", 4) == 0) {
            pcm_bytes = data + body;
            pcm_len = clen;
        }
        if (csz == 0) break;
        size_t next = body + (size_t)csz + (csz & 1u);
        if (next <= pos) break;
        pos = next;
    }
    if (!have_fmt || !pcm_bytes || !rate || channels == 0 || bits == 0) return false;
    if (block_align == 0) block_align = (uint16_t)(channels * (bits / 8));
    if ((fmt_tag != 1 && fmt_tag != 3) || block_align == 0) return false;
    const size_t bytes_per_sample = bits / 8;
    if (bytes_per_sample == 0 || bytes_per_sample > 8) return false;
    if ((size_t)block_align < (size_t)channels * bytes_per_sample) return false;
    const size_t frames = pcm_len / block_align;
    if (frames == 0) return false;
    const int out_ch = channels >= 2 ? 2 : 1;
    out.sample_rate = (int)rate;
    out.channels = out_ch;
    out.pcm.reserve(frames * (size_t)out_ch);
    for (size_t f = 0; f < frames; ++f) {
        const uint8_t* fr = pcm_bytes + f * block_align;
        for (int c = 0; c < out_ch; ++c) {
            const uint8_t* s = fr + (size_t)c * bytes_per_sample;
            double v = 0.0;
            if (fmt_tag == 1) {
                switch (bits) {
                    case 8: v = ((int)s[0] - 128) * 256.0; break;
                    case 16: v = (double)(int16_t)(s[0] | (s[1] << 8)); break;
                    case 24: {
                        int32_t x = (int32_t)s[0] | ((int32_t)s[1] << 8) | ((int32_t)(int8_t)s[2] << 16);
                        v = (double)x / 256.0;
                        break;
                    }
                    case 32: {
                        int32_t x = (int32_t)rd32le(s);
                        v = (double)x / 65536.0;
                        break;
                    }
                    default: return false;
                }
            } else {  // IEEE float
                if (bits == 32) v = (double)rdf32le(s) * 32767.0;
                else if (bits == 64) v = rdf64le(s) * 32767.0;
                else return false;
                if (!(v == v)) v = 0.0;  // NaN → 0
            }
            out.pcm.push_back(clamp16(v));
        }
    }
    return !out.pcm.empty();
}

bool decode_wav_file(const std::string& path, OggPcm& out) {
    out = OggPcm{};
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
    if (!f) return false;
    std::vector<uint8_t> buf;
    uint8_t tmp[65536];
    size_t got;
    while ((got = std::fread(tmp, 1, sizeof(tmp), f)) > 0) {
        buf.insert(buf.end(), tmp, tmp + got);
        if (buf.size() > (512ull << 20)) break;  // 50MB+ 以上不整读（wav 特典文件最大 420MB，超出保护）
    }
    std::fclose(f);
    return decode_wav(buf.data(), buf.size(), out);
}

// ------------------------------- AAC / WMA (MF / Apple AudioToolbox) -------------------------------
#if defined(VGEMU_HAVE_AUDIOTOOLBOX)
// R10 Apple 路径：ExtAudioFile 打开 .m4a/.aac/.alac（AAC-LC/HE-AAC/ALAC 由系统解码），输出交错 int16 PCM。
// 采样率保持源采样率（不重采样）；>2 声道由系统 AudioConverter 下混到立体声。静态审查通过，未在真机实测。
bool decode_aac_file(const std::string& path, OggPcm& out, std::string* err) {
    out = OggPcm{};
    if (path.empty()) {
        if (err) *err = "aac(apple): empty path";
        return false;
    }
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(kCFAllocatorDefault, (const UInt8*)path.data(),
                                                           (CFIndex)path.size(), false);
    if (!url) {
        if (err) *err = "aac(apple): CFURL create failed";
        return false;
    }
    ExtAudioFileRef ef = nullptr;
    OSStatus st = ExtAudioFileOpenURL(url, &ef);
    CFRelease(url);
    if (st != noErr || !ef) {
        if (err) *err = "aac(apple): ExtAudioFileOpenURL failed code=" + std::to_string((int)st);
        return false;
    }
    AudioStreamBasicDescription src{};
    UInt32 sz = (UInt32)sizeof(src);
    st = ExtAudioFileGetProperty(ef, kExtAudioFileProperty_FileDataFormat, &sz, &src);
    if (st != noErr || src.mSampleRate <= 0 || src.mChannelsPerFrame == 0) {
        ExtAudioFileDispose(ef);
        if (err) *err = "aac(apple): file format unavailable code=" + std::to_string((int)st);
        return false;
    }
    const int out_ch = src.mChannelsPerFrame >= 2 ? 2 : 1;
    AudioStreamBasicDescription client{};
    client.mSampleRate = src.mSampleRate;
    client.mFormatID = kAudioFormatLinearPCM;
    client.mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked;
    client.mChannelsPerFrame = (UInt32)out_ch;
    client.mBitsPerChannel = 16;
    client.mFramesPerPacket = 1;
    client.mBytesPerFrame = (UInt32)(2 * out_ch);
    client.mBytesPerPacket = client.mBytesPerFrame;
    st = ExtAudioFileSetProperty(ef, kExtAudioFileProperty_ClientDataFormat, (UInt32)sizeof(client), &client);
    if (st != noErr) {
        ExtAudioFileDispose(ef);
        if (err) *err = "aac(apple): set client format failed code=" + std::to_string((int)st);
        return false;
    }
    out.sample_rate = (int)(src.mSampleRate + 0.5);
    out.channels = out_ch;
    const UInt32 kChunk = 8192;
    int16_t* buf = (int16_t*)std::malloc((size_t)kChunk * (size_t)out_ch * sizeof(int16_t));
    if (!buf) {
        ExtAudioFileDispose(ef);
        if (err) *err = "aac(apple): out of memory";
        return false;
    }
    st = noErr;
    for (;;) {
        UInt32 frames = kChunk;
        AudioBufferList abl;
        abl.mNumberBuffers = 1;
        abl.mBuffers[0].mNumberChannels = (UInt32)out_ch;
        abl.mBuffers[0].mDataByteSize = kChunk * (UInt32)out_ch * 2;
        abl.mBuffers[0].mData = buf;
        st = ExtAudioFileRead(ef, &frames, &abl);
        if (st != noErr || frames == 0) break;
        out.pcm.insert(out.pcm.end(), buf, buf + (size_t)frames * (size_t)out_ch);
    }
    std::free(buf);
    ExtAudioFileDispose(ef);
    if (st != noErr) {
        out = OggPcm{};
        if (err) *err = "aac(apple): read failed code=" + std::to_string((int)st);
        return false;
    }
    if (out.pcm.empty()) {
        if (err) *err = "aac(apple): no audio frames";
        return false;
    }
    return true;
}
#else
bool decode_aac_file(const std::string& path, OggPcm& out, std::string* err) {
    return mf_decode_audio_file(path, out, err);
}
#endif

// ------------------------------- MIDI (SMF + 最小合成器) -------------------------------
namespace {

struct MidiNoteEv {
    uint64_t tick = 0;
    int order = 0;
    int ch = 0;
    int note = 0;
    int vel = 0;
    bool on = false;
};

struct MidiTempoEv {
    uint64_t tick = 0;
    uint32_t us_per_qn = 500000;
};

void parse_track(const uint8_t* d, size_t n, uint64_t* abs_tick, int track_index, std::vector<MidiNoteEv>& notes,
                 std::vector<MidiTempoEv>& tempos) {
    size_t pos = 0;
    uint64_t tick = 0;
    uint8_t running = 0;
    int order = 0;
    while (pos < n) {
        // 变长 delta time
        uint64_t delta = 0;
        for (int i = 0; i < 4 && pos < n; ++i) {
            uint8_t b = d[pos++];
            delta = (delta << 7) | (b & 0x7F);
            if (!(b & 0x80)) break;
        }
        tick += delta;
        if (pos >= n) break;
        uint8_t st = d[pos];
        if (st < 0x80) {
            if (running == 0) break;
            st = running;  // running status：不回退 pos
        } else {
            ++pos;
            if (st < 0xF0) running = st;
        }
        if (st == 0xFF) {
            if (pos >= n) break;
            uint8_t type = d[pos++];
            uint64_t len = 0;
            for (int i = 0; i < 4 && pos < n; ++i) {
                uint8_t b = d[pos++];
                len = (len << 7) | (b & 0x7F);
                if (!(b & 0x80)) break;
            }
            if (type == 0x51 && len >= 3 && pos + 3 <= n) {
                uint32_t us = ((uint32_t)d[pos] << 16) | ((uint32_t)d[pos + 1] << 8) | d[pos + 2];
                if (us > 0) tempos.push_back({*abs_tick + tick, us});
            } else if (type == 0x2F) {
                break;  // End of Track
            }
            pos += (size_t)std::min<uint64_t>(len, n - pos);
            continue;
        }
        if (st == 0xF0 || st == 0xF7) {
            uint64_t len = 0;
            for (int i = 0; i < 4 && pos < n; ++i) {
                uint8_t b = d[pos++];
                len = (len << 7) | (b & 0x7F);
                if (!(b & 0x80)) break;
            }
            pos += (size_t)std::min<uint64_t>(len, n - pos);
            continue;
        }
        const int type = st & 0xF0;
        const int ch = st & 0x0F;
        auto need = [&](size_t k) { return pos + k <= n; };
        switch (type) {
            case 0x80:  // note off
            case 0x90: {  // note on (vel 0 = off)
                if (!need(2)) { pos = n; break; }
                int note = d[pos++], vel = d[pos++];
                if (ch != 9) {  // 打击乐通道跳过
                    bool on = (type == 0x90 && vel > 0);
                    notes.push_back({*abs_tick + tick, track_index * 1000000 + order++, ch, note, vel, on});
                }
                break;
            }
            case 0xA0:
            case 0xB0:
            case 0xE0:
                if (!need(2)) { pos = n; break; }
                pos += 2;
                break;
            case 0xC0:
            case 0xD0:
                if (!need(1)) { pos = n; break; }
                pos += 1;
                break;
            default:
                pos = n;
                break;
        }
    }
    *abs_tick += tick;
}

}  // namespace

bool decode_midi(const uint8_t* data, size_t size, OggPcm& out, double max_seconds) {
    out = OggPcm{};
    if (!data || size < 14 || std::memcmp(data, "MThd", 4) != 0) return false;
    uint32_t hlen = ((uint32_t)data[4] << 24) | ((uint32_t)data[5] << 16) | ((uint32_t)data[6] << 8) | data[7];
    if (hlen < 6 || 8 + (size_t)hlen > size) return false;
    uint16_t format = (uint16_t)((data[8] << 8) | data[9]);
    uint16_t ntrks = (uint16_t)((data[10] << 8) | data[11]);
    uint16_t division = (uint16_t)((data[12] << 8) | data[13]);
    if (format > 1 || (division & 0x8000) != 0 || division == 0) return false;
    std::vector<MidiNoteEv> notes;
    std::vector<MidiTempoEv> tempos;
    tempos.push_back({0, 500000});
    size_t pos = 8 + hlen;
    for (uint16_t t = 0; t < ntrks && pos + 8 <= size; ++t) {
        // SMF format 1：各轨道并行、时间原点相同 → 每条轨道独立从 tick 0 计（不跨轨累加）
        uint64_t track_tick = 0;
        if (std::memcmp(data + pos, "MTrk", 4) != 0) break;
        uint32_t tlen = ((uint32_t)data[pos + 4] << 24) | ((uint32_t)data[pos + 5] << 16) |
                        ((uint32_t)data[pos + 6] << 8) | data[pos + 7];
        size_t body = pos + 8;
        if (body + tlen > size) tlen = (uint32_t)(size - body);
        parse_track(data + body, tlen, &track_tick, t, notes, tempos);
        pos = body + tlen;
    }
    if (notes.empty()) return false;
    std::stable_sort(tempos.begin(), tempos.end(), [](const MidiTempoEv& a, const MidiTempoEv& b) { return a.tick < b.tick; });
    std::stable_sort(notes.begin(), notes.end(), [](const MidiNoteEv& a, const MidiNoteEv& b) {
        if (a.tick != b.tick) return a.tick < b.tick;
        return a.order < b.order;
    });

    // tick → 秒（按 tempo 分段累加）
    auto tick_to_sec = [&](uint64_t tick) -> double {
        double sec = 0.0;
        uint64_t cur_tick = 0;
        uint32_t us = 500000;
        size_t ti = 0;
        // 找到 tick 之前的 tempo 变化（tempos 已按 tick 升序，首项 tick=0）
        for (size_t i = 0; i < tempos.size(); ++i) {
            if (tempos[i].tick > tick) break;
            sec += (double)(tempos[i].tick - cur_tick) * (double)us / ((double)division * 1e6);
            cur_tick = tempos[i].tick;
            us = tempos[i].us_per_qn;
            ti = i;
        }
        (void)ti;
        sec += (double)(tick - cur_tick) * (double)us / ((double)division * 1e6);
        return sec;
    };

    struct Voice {
        double t0, t1, freq, amp;
    };
    std::vector<Voice> voices;
    std::vector<std::vector<int>> active(16);  // 每通道正在发声的 notes 索引（note → voice index）
    std::vector<int> open_note(128, -1);
    for (const auto& n : notes) {
        double t = tick_to_sec(n.tick);
        if (n.on) {
            open_note[n.note] = (int)voices.size();
            voices.push_back({t, t + 0.05, 440.0 * std::pow(2.0, (n.note - 69) / 12.0), n.vel / 127.0 * 0.30});
        } else if (open_note[n.note] >= 0) {
            Voice& v = voices[open_note[n.note]];
            v.t1 = std::max(t, v.t0 + 0.05);
            open_note[n.note] = -1;
        }
    }
    if (max_seconds <= 0.0 || max_seconds > 300.0) max_seconds = 300.0;
    const int kRate = 44100;
    double end_t = 0.0;
    for (auto& v : voices) {
        v.t1 += 0.12;  // release
        if (v.t1 > end_t) end_t = v.t1;
    }
    end_t = std::min(end_t, max_seconds);
    if (end_t < 0.05) return false;
    const size_t total_frames = (size_t)(end_t * kRate);
    std::vector<float> mix(total_frames, 0.0f);
    const double two_pi = 6.28318530717958647692;
    for (const auto& v : voices) {
        if (v.t0 >= end_t) continue;
        size_t s0 = (size_t)(v.t0 * kRate);
        size_t s1 = std::min(total_frames, (size_t)(v.t1 * kRate));
        if (s0 >= s1) continue;
        const double dur = v.t1 - v.t0;
        const double attack = 0.008, decay = 0.08, sustain = 0.55, release = 0.10;
        const double w = two_pi * v.freq / kRate;
        for (size_t s = s0; s < s1; ++s) {
            double t = (double)(s - s0) / kRate;
            double env;
            if (t < attack) env = t / attack;
            else if (t < attack + decay) env = 1.0 - (1.0 - sustain) * (t - attack) / decay;
            else env = sustain;
            double rem = dur - t;
            if (rem < release) env *= std::max(0.0, rem / release);
            double ph = w * (double)(s - s0);
            // 简单音色：基频 + 2/3 泛音（略偏弦乐/簧片混合），高频按 1/n 衰减
            double sig = std::sin(ph) + 0.35 * std::sin(2.0 * ph) + 0.18 * std::sin(3.0 * ph) + 0.08 * std::sin(4.0 * ph);
            mix[s] += (float)(sig * env * v.amp);
        }
    }
    // 归一化到峰值 0.85（避免叠加削波），再转 int16 立体声
    float peak = 0.0f;
    for (float x : mix)
        if (std::fabs(x) > peak) peak = std::fabs(x);
    double gain = peak > 0.0001f ? 0.85 / peak : 0.0;
    out.sample_rate = kRate;
    out.channels = 2;
    out.pcm.resize(total_frames * 2);
    for (size_t i = 0; i < total_frames; ++i) {
        double v = (double)mix[i] * gain * 32767.0;
        int16_t s = clamp16(v);
        out.pcm[i * 2 + 0] = s;
        out.pcm[i * 2 + 1] = s;
    }
    return total_frames > 0;
}

bool decode_midi_file(const std::string& path, OggPcm& out, double max_seconds) {
    out = OggPcm{};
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
    if (!f) return false;
    std::vector<uint8_t> buf;
    uint8_t tmp[65536];
    size_t got;
    while ((got = std::fread(tmp, 1, sizeof(tmp), f)) > 0) {
        buf.insert(buf.end(), tmp, tmp + got);
        if (buf.size() > (32ull << 20)) break;
    }
    std::fclose(f);
    return decode_midi(buf.data(), buf.size(), out, max_seconds);
}

// ------------------------------- R11：按路径自动选解码器 -------------------------------
namespace {

std::string lower_ext_of(const std::string& path) {
    size_t slash = path.find_last_of("/\\");
    size_t dot = path.find_last_of('.');
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) return std::string();
    std::string e = path.substr(dot + 1);
    for (char& c : e)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return e;
}

size_t read_head_bytes(const std::string& path, uint8_t* out, size_t maxn) {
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
    if (!f) return 0;
    size_t got = std::fread(out, 1, maxn, f);
    std::fclose(f);
    return got;
}

}  // namespace

bool decode_audio_file_auto(const std::string& path, OggPcm& out, std::string* err) {
    out = OggPcm{};
    if (path.empty()) {
        if (err) *err = "auto: empty path";
        return false;
    }
    const std::string e = lower_ext_of(path);
    if (e == "wav" || e == "wave") return decode_wav_file(path, out);
    if (e == "ogg" || e == "oga") return decode_ogg_file(path, out);
    if (e == "mid" || e == "midi" || e == "rmi") return decode_midi_file(path, out);
    if (e == "m4a" || e == "aac" || e == "alac" || e == "mp4" || e == "wma" || e == "caf" || e == "mp3")
        return decode_aac_file(path, out, err);
    if (e == "webm" || e == "mkv") {
        // R12：WebM/Matroska → 只取 A_OPUS 音轨（libopus 解码，48000Hz 交错 int16）
        WebmDemuxer dm;
        std::string werr;
        if (!dm.open_file(path, &werr)) {
            if (err) *err = "webm audio: " + werr;
            return false;
        }
        if (!webm_decode_opus(dm, 0, out, 0.0, &werr)) {
            if (err) *err = werr;
            return false;
        }
        return true;
    }
    // 扩展名未知/缺失：按文件头魔数判断
    uint8_t h[16] = {0};
    const size_t hn = read_head_bytes(path, h, sizeof(h));
    if (hn >= 12 && std::memcmp(h, "RIFF", 4) == 0 && std::memcmp(h + 8, "WAVE", 4) == 0) return decode_wav_file(path, out);
    if (hn >= 4 && std::memcmp(h, "OggS", 4) == 0) return decode_ogg_file(path, out);
    if (hn >= 4 && std::memcmp(h, "MThd", 4) == 0) return decode_midi_file(path, out);
    if (hn >= 12 && std::memcmp(h + 4, "ftyp", 4) == 0) return decode_aac_file(path, out, err);
    if (hn >= 4 && h[0] == 0x1A && h[1] == 0x45 && h[2] == 0xDF && h[3] == 0xA3) {
        WebmDemuxer dm;
        std::string werr;
        if (!dm.open_file(path, &werr) || !webm_decode_opus(dm, 0, out, 0.0, &werr)) {
            if (err) *err = werr.empty() ? "webm audio: unrecognized" : werr;
            return false;
        }
        return true;
    }
    if (err) *err = "auto: unrecognized audio file: " + path;
    return false;
}

}  // namespace vgemu
