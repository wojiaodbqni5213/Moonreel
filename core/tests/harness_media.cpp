// VGEmu core — R9 媒体 harness（6.2：流式 mp4/ogv、WMV3/ASF(MF)、MPEG-1(pl_mpeg)、BMV 容器、WAV/AAC/MIDI）
//
// 用法（Windows 私有构建）：
//   harness_media selftest
//   harness_media mp4  <file.mp4> [--frames=N] [--down=D] [--shot=F:out.png] [--compare-mem]
//   harness_media ogv  <file.ogv> [--frames=N] [--down=D] [--shot=F:out.png] [--compare-mem] [--rewind]
//   harness_media mpeg <file.mpg> [--frames=N] [--down=D] [--shot=F:out.png] [--audio]
//   harness_media mf   <file.wmv|.mpg|.mp4|.webm> [--frames=N] [--down=D] [--shot=F:out.png]
//   harness_media audio wav|aac|midi <file> [--max-seconds=N]
//   harness_media bmv  <file.bm>
// 返回码：0 成功 / 1 失败 / 2 blocked（平台不支持或容器可读但解码未实现）
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "vgemu/audio.h"
#include "vgemu/audio_codecs.h"
#include "vgemu/bmv_video.h"
#include "vgemu/mpeg_video.h"
#include "vgemu/mp4_video.h"
#include "vgemu/ogv_video.h"
#include "vgemu/wmv_mf.h"

#ifdef _WIN32
#include <windows.h>
#endif

using namespace vgemu;

namespace {

double now_ms() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

uint64_t fnv1a(const uint8_t* p, size_t n) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

uint64_t hash_bgra(const uint8_t* p, int w, int h) {
    return w > 0 && h > 0 && p ? fnv1a(p, (size_t)w * (size_t)h * 4) : 0;
}

// ------------------------- 极简 PNG 写出（RGBA8，stored deflate） -------------------------
uint32_t crc_table[256];
bool crc_ready = false;
void crc_init() {
    if (crc_ready) return;
    for (uint32_t n = 0; n < 256; ++n) {
        uint32_t c = n;
        for (int k = 0; k < 8; ++k) c = (c & 1) ? (0xedb88320u ^ (c >> 1)) : (c >> 1);
        crc_table[n] = c;
    }
    crc_ready = true;
}
uint32_t crc32_buf(const uint8_t* p, size_t n, uint32_t crc = 0) {
    crc_init();
    uint32_t c = crc ^ 0xffffffffu;
    for (size_t i = 0; i < n; ++i) c = crc_table[(c ^ p[i]) & 0xff] ^ (c >> 8);
    return c ^ 0xffffffffu;
}
uint32_t adler32_buf(const uint8_t* p, size_t n) {
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < n; ++i) {
        a = (a + p[i]) % 65521;
        b = (b + a) % 65521;
    }
    return (b << 16) | a;
}
void put_be32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back((uint8_t)(x >> 24));
    v.push_back((uint8_t)(x >> 16));
    v.push_back((uint8_t)(x >> 8));
    v.push_back((uint8_t)x);
}
void png_chunk(std::vector<uint8_t>& out, const char type[4], const std::vector<uint8_t>& data) {
    put_be32(out, (uint32_t)data.size());
    size_t start = out.size();
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), data.begin(), data.end());
    put_be32(out, crc32_buf(out.data() + start, out.size() - start));
}
FILE* open_wide_f(const std::string& path, const wchar_t* wmode, const char* mode) {
#ifdef _WIN32
    int n = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (n > 0) {
        std::wstring w((size_t)n, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, &w[0], n);
        FILE* f = _wfopen(w.c_str(), wmode);
        if (f) return f;
    }
#else
    (void)wmode;
#endif
    return std::fopen(path.c_str(), mode);
}
bool write_png_rgba(const std::string& path, int w, int h, const std::vector<uint8_t>& rgba) {
    if (w <= 0 || h <= 0 || rgba.size() < (size_t)w * (size_t)h * 4) return false;
    std::vector<uint8_t> raw;
    raw.reserve((size_t)h * ((size_t)w * 4 + 1));
    for (int y = 0; y < h; ++y) {
        raw.push_back(0);
        const uint8_t* row = rgba.data() + (size_t)y * (size_t)w * 4;
        raw.insert(raw.end(), row, row + (size_t)w * 4);
    }
    std::vector<uint8_t> z;
    z.push_back(0x78);
    z.push_back(0x01);
    size_t pos = 0;
    while (pos < raw.size() || raw.empty()) {
        size_t n = std::min<size_t>(65535, raw.size() - pos);
        bool last = pos + n >= raw.size();
        z.push_back(last ? 1 : 0);
        z.push_back((uint8_t)(n & 0xff));
        z.push_back((uint8_t)(n >> 8));
        z.push_back((uint8_t)(~n & 0xff));
        z.push_back((uint8_t)((~n >> 8) & 0xff));
        z.insert(z.end(), raw.begin() + pos, raw.begin() + pos + n);
        pos += n;
        if (raw.empty()) break;
    }
    put_be32(z, adler32_buf(raw.data(), raw.size()));
    std::vector<uint8_t> out = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    std::vector<uint8_t> ihdr;
    put_be32(ihdr, (uint32_t)w);
    put_be32(ihdr, (uint32_t)h);
    ihdr.insert(ihdr.end(), {8, 6, 0, 0, 0});
    png_chunk(out, "IHDR", ihdr);
    png_chunk(out, "IDAT", z);
    png_chunk(out, "IEND", {});
    FILE* f = open_wide_f(path, L"wb", "wb");
    if (!f) return false;
    size_t wr = std::fwrite(out.data(), 1, out.size(), f);
    std::fclose(f);
    return wr == out.size();
}

// BGRA(w*h*4) → RGBA（按 down 做盒式缩小）并写 PNG
bool save_bgra_png(const std::string& path, const uint8_t* bgra, int sw, int sh, int down) {
    down = std::max(1, down);
    int w = sw / down, h = sh / down;
    if (w <= 0 || h <= 0 || !bgra) return false;
    std::vector<uint8_t> rgba((size_t)w * (size_t)h * 4);
    int cnt = down * down;
    for (int yy = 0; yy < h; ++yy) {
        for (int xx = 0; xx < w; ++xx) {
            int r = 0, g = 0, b = 0;
            for (int dy = 0; dy < down; ++dy)
                for (int dx = 0; dx < down; ++dx) {
                    const uint8_t* q = bgra + ((size_t)(yy * down + dy) * (size_t)sw + (xx * down + dx)) * 4;
                    b += q[0];
                    g += q[1];
                    r += q[2];
                }
            size_t o = ((size_t)yy * (size_t)w + xx) * 4;
            rgba[o + 0] = (uint8_t)(r / cnt);
            rgba[o + 1] = (uint8_t)(g / cnt);
            rgba[o + 2] = (uint8_t)(b / cnt);
            rgba[o + 3] = 255;
        }
    }
    return write_png_rgba(path, w, h, rgba);
}

bool read_all(const std::string& path, std::vector<uint8_t>& out) {
    FILE* f = open_wide_f(path, L"rb", "rb");
    if (!f) return false;
    out.clear();
    uint8_t tmp[65536];
    size_t got;
    while ((got = std::fread(tmp, 1, sizeof(tmp), f)) > 0) out.insert(out.end(), tmp, tmp + got);
    std::fclose(f);
    return !out.empty();
}

struct ShotReq { int frame; std::string path; };

int g_pass = 0, g_fail = 0;
void check(bool ok, const std::string& name, const std::string& detail = "") {
    if (ok) ++g_pass; else ++g_fail;
    std::printf("[%s] %s%s%s\n", ok ? "PASS" : "FAIL", name.c_str(), detail.empty() ? "" : " — ", detail.c_str());
}

// ============================ selftest（合成数据，无外部文件） ============================
void put16le(std::vector<uint8_t>& v, uint16_t x) { v.push_back((uint8_t)(x & 0xff)); v.push_back((uint8_t)(x >> 8)); }
void put32le(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back((uint8_t)(x & 0xff)); v.push_back((uint8_t)((x >> 8) & 0xff));
    v.push_back((uint8_t)((x >> 16) & 0xff)); v.push_back((uint8_t)(x >> 24));
}
void put16be(std::vector<uint8_t>& v, uint16_t x) { v.push_back((uint8_t)(x >> 8)); v.push_back((uint8_t)(x & 0xff)); }
void put32be(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back((uint8_t)(x >> 24)); v.push_back((uint8_t)((x >> 16) & 0xff));
    v.push_back((uint8_t)((x >> 8) & 0xff)); v.push_back((uint8_t)(x & 0xff));
}

std::vector<uint8_t> make_wav(uint16_t fmt_tag, uint16_t ch, uint32_t rate, uint16_t bits, uint16_t block_align,
                              const std::vector<uint8_t>& data) {
    std::vector<uint8_t> v;
    v.insert(v.end(), {'R', 'I', 'F', 'F'});
    put32le(v, (uint32_t)(36 + data.size()));
    v.insert(v.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
    uint32_t fmt_sz = fmt_tag == 0xFFFE ? 40 : 16;
    put32le(v, fmt_sz);
    put16le(v, fmt_tag);
    put16le(v, ch);
    put32le(v, rate);
    put32le(v, rate * block_align);
    put16le(v, block_align);
    put16le(v, bits);
    if (fmt_tag == 0xFFFE) {
        put16le(v, 22);
        put16le(v, bits);
        put32le(v, 3);
        put32le(v, 1);           // SubFormat Data1 = 1（PCM）
        put16le(v, 0x0000);      // Data2
        put16le(v, 0x0010);      // Data3
        v.insert(v.end(), {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71});  // Data4
    }
    v.insert(v.end(), {'d', 'a', 't', 'a'});
    put32le(v, (uint32_t)data.size());
    v.insert(v.end(), data.begin(), data.end());
    return v;
}

void run_selftest() {
    std::printf("== harness_media selftest ==\n");
    // 1) WAV PCM16 stereo 48k
    {
        const int frames = 480, ch = 2, rate = 48000;
        std::vector<uint8_t> data;
        std::vector<int16_t> expect;
        for (int i = 0; i < frames; ++i) {
            for (int c = 0; c < ch; ++c) {
                double s = std::sin(2 * 3.14159265358979 * 440.0 * i / rate + c * 0.5);
                int16_t v = (int16_t)(s * 16000.0);
                expect.push_back(v);
                put16le(data, (uint16_t)v);
            }
        }
        auto wav = make_wav(1, ch, rate, 16, 4, data);
        OggPcm pcm;
        bool ok = decode_wav(wav.data(), wav.size(), pcm);
        check(ok && pcm.sample_rate == rate && pcm.channels == ch && pcm.frames() == (size_t)frames,
              "wav pcm16 48k stereo", ok ? ("frames=" + std::to_string(pcm.frames())) : "decode failed");
        bool same = ok && pcm.pcm.size() == expect.size();
        if (same)
            for (size_t i = 0; i < expect.size(); ++i)
                if (pcm.pcm[i] != expect[i]) { same = false; break; }
        PcmStats st = pcm_stats(pcm);
        check(same && st.peak <= 16000.0 && st.clipped == 0, "wav pcm16 sample-exact",
              "peak=" + std::to_string((int)st.peak) + " clipped=" + std::to_string(st.clipped));
    }
    // 2) WAV PCM 8-bit mono
    {
        std::vector<uint8_t> data(100, 128);
        data[0] = 255;
        data[1] = 0;
        auto wav = make_wav(1, 1, 22050, 8, 1, data);
        OggPcm pcm;
        bool ok = decode_wav(wav.data(), wav.size(), pcm);
        check(ok && pcm.channels == 1 && pcm.frames() == 100 && pcm.pcm[0] == 32512 && pcm.pcm[1] == -32768 &&
                  pcm.pcm[2] == 0,
              "wav pcm8 mono", ok ? ("pcm[0]=" + std::to_string(pcm.pcm[0]) + " pcm[1]=" + std::to_string(pcm.pcm[1])) : "fail");
    }
    // 3) WAV PCM24 stereo
    {
        std::vector<uint8_t> data;
        const int frames = 64;
        for (int i = 0; i < frames; ++i) {
            for (int c = 0; c < 2; ++c) {
                int32_t v = (c == 0) ? 0x400000 : -0x400000;  // ±0.5（24-bit）
                data.push_back((uint8_t)(v & 0xff));
                data.push_back((uint8_t)((v >> 8) & 0xff));
                data.push_back((uint8_t)((v >> 16) & 0xff));
            }
        }
        auto wav = make_wav(1, 2, 44100, 24, 6, data);
        OggPcm pcm;
        bool ok = decode_wav(wav.data(), wav.size(), pcm);
        check(ok && pcm.frames() == frames && std::abs(pcm.pcm[0] - 16384) <= 1 && std::abs(pcm.pcm[1] + 16384) <= 1,
              "wav pcm24 stereo", ok ? ("L=" + std::to_string(pcm.pcm[0]) + " R=" + std::to_string(pcm.pcm[1])) : "fail");
    }
    // 4) WAV IEEE float32 + WAVE_FORMAT_EXTENSIBLE(PCM16)
    {
        std::vector<uint8_t> data;
        for (int i = 0; i < 32; ++i) {
            float f = (i % 2 == 0) ? 0.5f : -0.25f;
            uint8_t b[4];
            std::memcpy(b, &f, 4);
            data.insert(data.end(), b, b + 4);
        }
        auto wav = make_wav(3, 1, 48000, 32, 4, data);
        OggPcm pcm;
        bool ok = decode_wav(wav.data(), wav.size(), pcm);
        check(ok && pcm.frames() == 32 && pcm.pcm[0] == 16384 && pcm.pcm[1] == -8192, "wav float32",
              ok ? ("s0=" + std::to_string(pcm.pcm[0]) + " s1=" + std::to_string(pcm.pcm[1])) : "fail");
        std::vector<uint8_t> d16;
        put16le(d16, 1000);
        put16le(d16, (uint16_t)-1000);
        auto ext = make_wav(0xFFFE, 2, 48000, 16, 4, d16);
        OggPcm p2;
        bool ok2 = decode_wav(ext.data(), ext.size(), p2);
        check(ok2 && p2.frames() == 1 && p2.channels == 2 && p2.pcm[0] == 1000 && p2.pcm[1] == -1000,
              "wav WAVE_FORMAT_EXTENSIBLE PCM16", ok2 ? "ok" : "fail");
    }
    // 5) MIDI 合成（最小 SMF：C4 四分音符 0.5s + 0.12s release）
    {
        std::vector<uint8_t> trk;
        trk.push_back(0x00); trk.insert(trk.end(), {0xFF, 0x51, 0x03, 0x07, 0xA1, 0x20});  // tempo 500000
        trk.push_back(0x00); trk.insert(trk.end(), {0x90, 0x3C, 0x64});                   // C4 on vel100
        trk.push_back(0x60); trk.insert(trk.end(), {0x80, 0x3C, 0x40});                   // delta 96 = 1 qn → off
        trk.push_back(0x00); trk.insert(trk.end(), {0xFF, 0x2F, 0x00});                   // end of track
        std::vector<uint8_t> smf;
        smf.insert(smf.end(), {'M', 'T', 'h', 'd'});
        put32be(smf, 6);
        put16be(smf, 0);
        put16be(smf, 1);
        put16be(smf, 96);
        smf.insert(smf.end(), {'M', 'T', 'r', 'k'});
        put32be(smf, (uint32_t)trk.size());
        smf.insert(smf.end(), trk.begin(), trk.end());
        OggPcm pcm;
        bool ok = decode_midi(smf.data(), smf.size(), pcm);
        PcmStats st = pcm_stats(pcm);
        bool dur_ok = ok && st.seconds > 0.58 && st.seconds < 0.66;
        check(ok && pcm.sample_rate == 44100 && pcm.channels == 2 && dur_ok && st.peak > 4000.0 && st.clipped == 0,
              "midi SMF minimal synth",
              ok ? ("seconds=" + std::to_string(st.seconds).substr(0, 5) + " peak=" + std::to_string((int)st.peak) +
                    " clipped=" + std::to_string(st.clipped))
                 : "decode failed");
    }
    // 6) BMV（BF_Movie）容器探测合成样本
    {
        const uint64_t total = 100000;
        std::vector<uint8_t> buf(0xC0 + 3 * 4);
        std::memcpy(buf.data(), "BF_Movie_______\0", 16);
        auto put32at = [&](size_t off, uint32_t v) {
            buf[off] = (uint8_t)v; buf[off + 1] = (uint8_t)(v >> 8); buf[off + 2] = (uint8_t)(v >> 16); buf[off + 3] = (uint8_t)(v >> 24);
        };
        put32at(16, 0x00010001);
        put32at(20, 640);
        put32at(24, 480);
        put32at(28, 32);
        put32at(32, 2);
        put32at(36, 25);
        put32at(40, 3);
        put32at(44, 5);
        put32at(0xC0 + 0, 0xC0 + 12 + 4);
        put32at(0xC0 + 4, 50000);
        put32at(0xC0 + 8, 90000);
        BmvHeaderInfo info;
        std::string err;
        bool ok = probe_bmv(buf.data(), buf.size(), info, &err, total);
        check(ok && info.width == 640 && info.height == 480 && info.bpp == 32 && info.fps == 25 && info.frame_count == 3 &&
                  info.has_offset_table && info.frame_offsets.size() == 3 && info.frame_offsets[2] == 90000,
              "bmv container probe (synthetic)",
              ok ? ("offsets=" + std::to_string(info.frame_offsets.size()) + " first=" + std::to_string(info.frame_offsets[0]))
                 : err);
        buf[0] = 'X';
        BmvHeaderInfo info2;
        bool bad = probe_bmv(buf.data(), buf.size(), info2, nullptr, total);
        check(!bad, "bmv bad magic rejected", bad ? "unexpected accept" : "ok");
        check(!BmvVideoFile::codec_available(), "bmv decode honestly blocked", "codec_available()==false");
    }
    // 7) PcmStats
    {
        OggPcm pcm;
        pcm.sample_rate = 44100;
        pcm.channels = 2;
        pcm.pcm = {0, 32767, -32768, 100};
        PcmStats st = pcm_stats(pcm);
        check(st.frames == 2 && st.peak == 32768.0 && st.clipped == 2, "pcm_stats",
              "frames=" + std::to_string(st.frames) + " peak=" + std::to_string((int)st.peak) + " clipped=" + std::to_string(st.clipped));
    }
    std::printf("SELFTEST SUMMARY pass=%d fail=%d\n", g_pass, g_fail);
}

// ============================ CLI 子命令 ============================

int cmd_mp4(int argc, char** argv) {
    std::string path = argv[2];
    int frames = 30, down = 2;
    std::vector<ShotReq> shots;
    bool compare_mem = false;
    for (int i = 3; i < argc; ++i) {
        std::string a = argv[i];
        if (a.rfind("--frames=", 0) == 0) frames = std::atoi(a.c_str() + 9);
        else if (a.rfind("--down=", 0) == 0) down = std::max(1, std::atoi(a.c_str() + 7));
        else if (a.rfind("--shot=", 0) == 0) {
            std::string r = a.substr(7);
            size_t c = r.find(':');
            if (c != std::string::npos) shots.push_back({std::atoi(r.substr(0, c).c_str()), r.substr(c + 1)});
        } else if (a == "--compare-mem") compare_mem = true;
    }
    Mp4VideoFile vf;
    std::string err;
    double t0 = now_ms();
    if (!vf.open_file(path, &err)) {
        std::printf("OPEN FAIL: %s\n", err.c_str());
        return 1;
    }
    double t_open = now_ms() - t0;
    std::printf("OPEN OK format=%s %dx%d fps=%.2f samples=%zu sync=%zu dur=%.0fms open_ms=%.1f streaming=%d\n",
                vf.format().c_str(), vf.width(), vf.height(), vf.fps(), vf.sample_count(), vf.sync_samples_hint(),
                vf.duration_ms(), t_open, (int)vf.streaming());
    std::printf("stream_open: bytes_read=%llu / file_bytes=%llu (%.3f%%)\n", (unsigned long long)vf.bytes_read(),
                (unsigned long long)vf.file_bytes(), vf.file_bytes() ? 100.0 * vf.bytes_read() / vf.file_bytes() : 0.0);
    std::vector<uint64_t> hashes;
    int got = 0;
    double td = 0;
    for (int tries = 0; got < frames && tries < frames * 8; ++tries) {
        double a = now_ms();
        bool ok = vf.decode_next(&err);
        td += now_ms() - a;
        if (!ok) {
            if (tries == 0 || got > 0) continue;
            break;
        }
        uint64_t h = hash_bgra(vf.frame_bgra(), vf.width(), vf.height());
        hashes.push_back(h);
        for (const auto& s : shots)
            if (s.frame == got && save_bgra_png(s.path, vf.frame_bgra(), vf.width(), vf.height(), down))
                std::printf("shot %d -> %s (%dx%d)\n", got, s.path.c_str(), vf.width() / down, vf.height() / down);
        ++got;
    }
    std::printf("decoded=%d decode_ms=%.1f per_frame_ms=%.2f first_hash=%016llx\n", got, td, got ? td / got : 0.0,
                (unsigned long long)(hashes.empty() ? 0 : hashes[0]));
    std::printf("stream_end: bytes_read=%llu / file_bytes=%llu (%.3f%%)\n", (unsigned long long)vf.bytes_read(),
                (unsigned long long)vf.file_bytes(), vf.file_bytes() ? 100.0 * vf.bytes_read() / vf.file_bytes() : 0.0);
    if (got == 0) return 1;
    if (compare_mem) {
        std::vector<uint8_t> bytes;
        if (!read_all(path, bytes)) {
            std::printf("compare-mem: read_all failed\n");
            return 1;
        }
        Mp4VideoFile mf;
        if (!mf.open(bytes, &err)) {
            std::printf("compare-mem: open(bytes) failed: %s\n", err.c_str());
            return 1;
        }
        int same = 0, n = 0;
        for (int g = 0; g < got; ++g) {
            if (!mf.decode_next(&err)) break;
            uint64_t h = hash_bgra(mf.frame_bgra(), mf.width(), mf.height());
            if (g < (int)hashes.size() && h == hashes[g]) ++same;
            ++n;
        }
        bool ok = (same == got && n == got && mf.width() == vf.width() && mf.height() == vf.height());
        std::printf("compare-mem: %s (decoded=%d match=%d dims %dx%d)\n", ok ? "EQUAL" : "MISMATCH", n, same, mf.width(),
                    mf.height());
        if (!ok) return 1;
    }
    return 0;
}

int cmd_ogv(int argc, char** argv) {
    std::string path = argv[2];
    int frames = 20, down = 2;
    std::vector<ShotReq> shots;
    bool compare_mem = false, rewind_test = false;
    for (int i = 3; i < argc; ++i) {
        std::string a = argv[i];
        if (a.rfind("--frames=", 0) == 0) frames = std::atoi(a.c_str() + 9);
        else if (a.rfind("--down=", 0) == 0) down = std::max(1, std::atoi(a.c_str() + 7));
        else if (a.rfind("--shot=", 0) == 0) {
            std::string r = a.substr(7);
            size_t c = r.find(':');
            if (c != std::string::npos) shots.push_back({std::atoi(r.substr(0, c).c_str()), r.substr(c + 1)});
        } else if (a == "--compare-mem") compare_mem = true;
        else if (a == "--rewind") rewind_test = true;
    }
    OgvVideoFile vf;
    std::string err;
    double t0 = now_ms();
    if (!vf.open_file(path, &err)) {
        std::printf("OPEN FAIL: %s\n", err.c_str());
        return 1;
    }
    double t_open = now_ms() - t0;
    std::printf("OPEN OK format=ogv/theora %dx%d fps=%.2f frames=%d open_ms=%.1f streaming=%d\n", vf.width(), vf.height(),
                vf.fps(), vf.frame_count(), t_open, (int)vf.streaming());
    std::printf("stream_open: bytes_read=%llu / file_bytes=%llu (%.3f%%)\n", (unsigned long long)vf.bytes_read(),
                (unsigned long long)vf.file_bytes(), vf.file_bytes() ? 100.0 * vf.bytes_read() / vf.file_bytes() : 0.0);
    std::vector<uint64_t> hashes;
    int got = 0;
    double td = 0;
    for (int tries = 0; got < frames && tries < frames * 8; ++tries) {
        double a = now_ms();
        bool ok = vf.decode_next();
        td += now_ms() - a;
        if (!ok) continue;
        uint64_t h = hash_bgra(vf.frame_bgra(), vf.width(), vf.height());
        hashes.push_back(h);
        for (const auto& s : shots)
            if (s.frame == got && save_bgra_png(s.path, vf.frame_bgra(), vf.width(), vf.height(), down))
                std::printf("shot %d -> %s (%dx%d)\n", got, s.path.c_str(), vf.width() / down, vf.height() / down);
        ++got;
    }
    std::printf("decoded=%d decode_ms=%.1f per_frame_ms=%.2f first_hash=%016llx\n", got, td, got ? td / got : 0.0,
                (unsigned long long)(hashes.empty() ? 0 : hashes[0]));
    std::printf("stream_end: bytes_read=%llu / file_bytes=%llu (%.3f%%)\n", (unsigned long long)vf.bytes_read(),
                (unsigned long long)vf.file_bytes(), vf.file_bytes() ? 100.0 * vf.bytes_read() / vf.file_bytes() : 0.0);
    if (got == 0) return 1;
    if (rewind_test) {
        vf.rewind();
        int same = 0;
        for (int g = 0; g < std::min(got, 5); ++g) {
            if (!vf.decode_next()) break;
            uint64_t h = hash_bgra(vf.frame_bgra(), vf.width(), vf.height());
            if (g < (int)hashes.size() && h == hashes[g]) ++same;
        }
        std::printf("rewind: %s\n", same == std::min(got, 5) ? "EQUAL" : "MISMATCH");
        if (same != std::min(got, 5)) return 1;
    }
    if (compare_mem) {
        std::vector<uint8_t> bytes;
        if (!read_all(path, bytes)) {
            std::printf("compare-mem: read_all failed\n");
            return 1;
        }
        OgvVideoFile mo;
        if (!mo.open(bytes, &err)) {
            std::printf("compare-mem: open(bytes) failed: %s\n", err.c_str());
            return 1;
        }
        int same = 0, n = 0;
        for (int g = 0; g < got; ++g) {
            if (!mo.decode_next()) break;
            uint64_t h = hash_bgra(mo.frame_bgra(), mo.width(), mo.height());
            if (g < (int)hashes.size() && h == hashes[g]) ++same;
            ++n;
        }
        bool ok = (same == got && n == got && mo.frame_count() == vf.frame_count());
        std::printf("compare-mem: %s (decoded=%d match=%d frame_count %d/%d)\n", ok ? "EQUAL" : "MISMATCH", n, same,
                    mo.frame_count(), vf.frame_count());
        if (!ok) return 1;
    }
    return 0;
}

int cmd_mpeg(int argc, char** argv) {
    std::string path = argv[2];
    int frames = 10, down = 2;
    std::vector<ShotReq> shots;
    bool audio = false;
    for (int i = 3; i < argc; ++i) {
        std::string a = argv[i];
        if (a.rfind("--frames=", 0) == 0) frames = std::atoi(a.c_str() + 9);
        else if (a.rfind("--down=", 0) == 0) down = std::max(1, std::atoi(a.c_str() + 7));
        else if (a.rfind("--shot=", 0) == 0) {
            std::string r = a.substr(7);
            size_t c = r.find(':');
            if (c != std::string::npos) shots.push_back({std::atoi(r.substr(0, c).c_str()), r.substr(c + 1)});
        } else if (a == "--audio") audio = true;
    }
    MpegVideoFile vf;
    std::string err;
    double t0 = now_ms();
    if (!vf.open_file(path, &err)) {
        std::printf("OPEN FAIL: %s\n", err.c_str());
        return 1;
    }
    double t_open = now_ms() - t0;
    std::printf("OPEN OK format=%s %dx%d fps=%.2f dur=%.0fms open_ms=%.1f audio_rate=%d\n", vf.format().c_str(),
                vf.width(), vf.height(), vf.fps(), vf.duration_ms(), t_open, vf.audio_sample_rate());
    int got = 0;
    double td = 0;
    uint64_t first_h = 0;
    for (int tries = 0; got < frames && tries < frames * 4; ++tries) {
        double a = now_ms();
        bool ok = vf.decode_next(&err);
        td += now_ms() - a;
        if (!ok) {
            std::printf("decode_next false at %d: %s\n", got, err.c_str());
            break;
        }
        if (got == 0) first_h = hash_bgra(vf.frame_bgra(), vf.width(), vf.height());
        for (const auto& s : shots)
            if (s.frame == got && save_bgra_png(s.path, vf.frame_bgra(), vf.width(), vf.height(), down))
                std::printf("shot %d -> %s (%dx%d)\n", got, s.path.c_str(), vf.width() / down, vf.height() / down);
        ++got;
    }
    std::printf("decoded=%d decode_ms=%.1f per_frame_ms=%.2f first_hash=%016llx\n", got, td, got ? td / got : 0.0,
                (unsigned long long)first_h);
    int rc = got > 0 ? 0 : 1;
    if (audio) {
        OggPcm pcm;
        double a0 = now_ms();
        bool aok = vf.decode_all_audio(pcm, &err);
        if (aok) {
            PcmStats st = pcm_stats(pcm);
            std::printf("AUDIO OK mp2 rate=%d ch=%d frames=%zu sec=%.2f peak=%.1f clipped=%ld time_ms=%.0f\n",
                        pcm.sample_rate, pcm.channels, st.frames, st.seconds, st.peak, st.clipped, now_ms() - a0);
        } else {
            std::printf("AUDIO FAIL: %s\n", err.c_str());
        }
    }
    return rc;
}

int cmd_mf(int argc, char** argv) {
    std::string path = argv[2];
    int frames = 10, down = 2;
    std::vector<ShotReq> shots;
    for (int i = 3; i < argc; ++i) {
        std::string a = argv[i];
        if (a.rfind("--frames=", 0) == 0) frames = std::atoi(a.c_str() + 9);
        else if (a.rfind("--down=", 0) == 0) down = std::max(1, std::atoi(a.c_str() + 7));
        else if (a.rfind("--shot=", 0) == 0) {
            std::string r = a.substr(7);
            size_t c = r.find(':');
            if (c != std::string::npos) shots.push_back({std::atoi(r.substr(0, c).c_str()), r.substr(c + 1)});
        }
    }
    if (!mf_available()) {
        std::printf("BLOCKED: Media Foundation unavailable on this platform\n");
        return 2;
    }
    WmvMfVideoFile vf;
    std::string err;
    double t0 = now_ms();
    if (!vf.open_file(path, &err)) {
        std::printf("OPEN FAIL: %s\n", err.c_str());
        return 1;
    }
    double t_open = now_ms() - t0;
    std::printf("OPEN OK format=%s codec=%s pix=%s %dx%d fps=%.2f dur=%.0fms open_ms=%.1f\n", vf.format().c_str(),
                vf.codec().c_str(), vf.pixel_format().c_str(), vf.width(), vf.height(), vf.fps(), vf.duration_ms(), t_open);
    int got = 0;
    double td = 0;
    uint64_t first_h = 0;
    for (int tries = 0; got < frames && tries < frames * 8; ++tries) {
        double a = now_ms();
        bool ok = vf.decode_next(&err);
        td += now_ms() - a;
        if (!ok) {
            std::printf("decode_next false at %d: %s\n", got, err.c_str());
            break;
        }
        if (got == 0) first_h = hash_bgra(vf.frame_bgra(), vf.frame_w(), vf.frame_h());
        for (const auto& s : shots)
            if (s.frame == got && save_bgra_png(s.path, vf.frame_bgra(), vf.frame_w(), vf.frame_h(), down))
                std::printf("shot %d -> %s (%dx%d)\n", got, s.path.c_str(), vf.frame_w() / down, vf.frame_h() / down);
        ++got;
    }
    std::printf("decoded=%d decode_ms=%.1f per_frame_ms=%.2f first_hash=%016llx\n", got, td, got ? td / got : 0.0,
                (unsigned long long)first_h);
    return got > 0 ? 0 : 1;
}

int cmd_audio(int argc, char** argv) {
    if (argc < 4) return 2;
    std::string kind = argv[2], path = argv[3];
    double max_sec = 0.0;
    for (int i = 4; i < argc; ++i) {
        std::string a = argv[i];
        if (a.rfind("--max-seconds=", 0) == 0) max_sec = std::atof(a.c_str() + 14);
    }
    OggPcm pcm;
    std::string err;
    double t0 = now_ms();
    bool ok = false;
    if (kind == "wav") ok = decode_wav_file(path, pcm);
    else if (kind == "aac" || kind == "m4a" || kind == "wma") ok = decode_aac_file(path, pcm, &err);
    else if (kind == "midi" || kind == "mid") ok = decode_midi_file(path, pcm, max_sec);
    else {
        std::printf("unknown audio kind: %s\n", kind.c_str());
        return 2;
    }
    double dt = now_ms() - t0;
    if (!ok) {
        std::printf("AUDIO FAIL %s: %s\n", kind.c_str(), err.empty() ? "(decoder returned false)" : err.c_str());
        return 2;  // 解码器不可用/不适用 → blocked
    }
    PcmStats st = pcm_stats(pcm);
    std::printf("AUDIO OK %s rate=%d ch=%d frames=%zu sec=%.2f peak=%.1f/32768 clipped=%ld time_ms=%.0f\n", kind.c_str(),
                pcm.sample_rate, pcm.channels, st.frames, st.seconds, st.peak, st.clipped, dt);
    return 0;
}

int cmd_bmv(int argc, char** argv) {
    if (argc < 3) return 2;
    BmvHeaderInfo info;
    std::string err;
    if (!probe_bmv_file(argv[2], info, &err)) {
        std::printf("PROBE FAIL: %s\n", err.c_str());
        return 1;
    }
    std::printf("PROBE OK magic='%s' dword1=0x%08X %dx%d bpp=%d dword5=%d fps=%d frames=%d dword8=%d file_size=%llu "
                "offset_table=%s",
                info.magic.c_str(), info.dword1, info.width, info.height, info.bpp, info.dword5, info.fps, info.frame_count,
                info.dword8, (unsigned long long)info.file_size, info.has_offset_table ? "yes" : "no");
    if (info.has_offset_table && !info.frame_offsets.empty())
        std::printf(" first_off=%llu last_off=%llu", (unsigned long long)info.frame_offsets.front(),
                    (unsigned long long)info.frame_offsets.back());
    std::printf("\n");
    std::printf("quant_tables=%s jpeg_annex_k_div5=%s key_interval=%d\n", info.has_quant_tables ? "present" : "absent",
                info.quant_tables_jpeg_div5 ? "yes" : "no", info.key_interval);
    // R10 帧结构取证（只读统计，不声称解码）：关键帧/预测帧字节特征+尾部零填充
    if (info.has_offset_table && !info.frame_offsets.empty()) {
        FILE* f = nullptr;
#ifdef _WIN32
        int wn = MultiByteToWideChar(CP_UTF8, 0, argv[2], -1, nullptr, 0);
        if (wn > 0) {
            std::wstring wp((size_t)wn, L'\0');
            MultiByteToWideChar(CP_UTF8, 0, argv[2], -1, &wp[0], wn);
            f = _wfopen(wp.c_str(), L"rb");
        }
#endif
        if (!f) f = std::fopen(argv[2], "rb");
        if (f && std::fseek(f, 0, SEEK_END) == 0) {
            long sz = std::ftell(f);
            std::vector<uint8_t> all(sz > 0 ? (size_t)sz : 0);
            if (sz > 0 && std::fseek(f, 0, SEEK_SET) == 0 && std::fread(all.data(), 1, all.size(), f) == all.size()) {
                const size_t n = info.frame_offsets.size();
                int key_like = 0, ztail = 0, inter_byte18_min = 999, inter_byte18_max = -1;
                uint64_t kmin = ~0ull, kmax = 0, imin = ~0ull, imax = 0;
                for (size_t k = 0; k < n; ++k) {
                    uint64_t a = info.frame_offsets[k];
                    uint64_t b = (k + 1 < n) ? info.frame_offsets[k + 1] : (uint64_t)all.size();
                    if (a >= b || b > all.size() || b - a < 64) continue;
                    size_t len = (size_t)(b - a);
                    const uint8_t* p = all.data() + a;
                    if (p[18] == 1) {
                        ++key_like;
                        kmin = std::min<uint64_t>(kmin, len);
                        kmax = std::max<uint64_t>(kmax, len);
                    } else {
                        imin = std::min<uint64_t>(imin, len);
                        imax = std::max<uint64_t>(imax, len);
                        inter_byte18_min = std::min(inter_byte18_min, (int)p[18]);
                        inter_byte18_max = std::max(inter_byte18_max, (int)p[18]);
                    }
                    if (len >= 762) {
                        bool z = true;
                        for (size_t i = len - 762; i < len; ++i)
                            if (p[i]) { z = false; break; }
                        if (z) ++ztail;
                    }
                }
                std::printf("frame_evidence: key_like(byte18==1)=%d/%zu key_size=%llu..%llu inter_size=%llu..%llu "
                            "inter_byte18=%d..%d zero_tail_762=%d/%zu\n",
                            key_like, n, (unsigned long long)kmin, (unsigned long long)kmax, (unsigned long long)imin,
                            (unsigned long long)imax, inter_byte18_min, inter_byte18_max, ztail, n);
            }
        }
        if (f) std::fclose(f);
    }
    BmvVideoFile vf;
    if (!vf.open_file(argv[2], &err)) {
        std::printf("OPEN FAIL: %s\n", err.c_str());
        return 1;
    }
    std::string derr;
    bool decoded = vf.decode_next(&derr);
    std::printf("decode: %s%s\n", decoded ? "OK" : "BLOCKED", decoded ? "" : (" — " + derr).c_str());
    return 2;  // 容器 PASS，帧解码 blocked
}

int run_cli(int argc, char** argv) {
    if (argc < 2) {
        std::printf("usage: harness_media <selftest|mp4|ogv|mpeg|mf|audio|bmv> ...\n");
        return 2;
    }
    std::string cmd = argv[1];
    if (cmd == "selftest") {
        run_selftest();
        return g_fail == 0 ? 0 : 1;
    }
    if (argc < 3) return 2;
    if (cmd == "mp4") return cmd_mp4(argc, argv);
    if (cmd == "ogv") return cmd_ogv(argc, argv);
    if (cmd == "mpeg") return cmd_mpeg(argc, argv);
    if (cmd == "mf") return cmd_mf(argc, argv);
    if (cmd == "audio") return cmd_audio(argc, argv);
    if (cmd == "bmv") return cmd_bmv(argc, argv);
    std::printf("unknown command: %s\n", cmd.c_str());
    return 2;
}

}  // namespace

#ifdef _WIN32
std::string wide_to_utf8(const wchar_t* w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string s((size_t)n - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
    if (!s.empty() && s.back() == '\0') s.pop_back();
    return s;
}
int wmain(int argc, wchar_t** wargv) {
    SetConsoleOutputCP(65001);
    std::vector<std::string> store;
    store.reserve((size_t)argc);
    for (int i = 0; i < argc; ++i) store.push_back(wide_to_utf8(wargv[i]));
    std::vector<char*> argv;
    argv.reserve((size_t)argc);
    for (int i = 0; i < argc; ++i) argv.push_back(&store[(size_t)i][0]);
    return run_cli(argc, argv.data());
}
#else
int main(int argc, char** argv) { return run_cli(argc, argv); }
#endif
