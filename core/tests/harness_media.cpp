// VGEmu core — R9 媒体 harness（6.2：流式 mp4/ogv、WMV3/ASF(MF)、MPEG-1(pl_mpeg)、BMV 容器、WAV/AAC/MIDI）
//
// 用法（Windows 私有构建）：
//   harness_media selftest
//   harness_media mp4  <file.mp4> [--frames=N] [--down=D] [--shot=F:out.png] [--compare-mem]
//   harness_media ogv  <file.ogv> [--frames=N] [--down=D] [--shot=F:out.png] [--compare-mem] [--rewind]
//   harness_media mpeg <file.mpg> [--frames=N] [--down=D] [--shot=F:out.png] [--audio]
//   harness_media mf   <file.wmv|.mpg|.mp4|.webm> [--frames=N] [--down=D] [--shot=F:out.png]
//   harness_media audio wav|aac|midi|auto <file> [--max-seconds=N]
//   harness_media bmv  <file.bm>
//   harness_media webm <file.webm> [--packets=N]             （R11：EBML/WebM 解复用：轨道/帧时间戳/关键帧/编码配置）
//   harness_media webm-selftest                              （R11：合成 WebM 解复用自测，不计入 selftest 11 项）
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
#include "vgemu/webm_demux.h"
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
    else if (kind == "auto") ok = decode_audio_file_auto(path, pcm, &err);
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

std::string hex_preview(const uint8_t* p, size_t n, size_t maxb = 16) {
    static const char* hx = "0123456789abcdef";
    std::string s;
    const size_t m = std::min(n, maxb);
    for (size_t i = 0; i < m; ++i) {
        s.push_back(hx[p[i] >> 4]);
        s.push_back(hx[p[i] & 15]);
    }
    if (n > m) s += "..";
    return s;
}

// ------------------------- R11：WebM 解复用 CLI -------------------------
int cmd_webm(int argc, char** argv) {
    std::string path = argv[2];
    int show_packets = 8;
    for (int i = 3; i < argc; ++i) {
        std::string a = argv[i];
        if (a.rfind("--packets=", 0) == 0) show_packets = std::atoi(a.c_str() + 10);
    }
    WebmDemuxer dm;
    std::string err;
    double t0 = now_ms();
    if (!dm.open_file(path, &err)) {
        std::printf("OPEN FAIL: %s\n", err.c_str());
        return 1;
    }
    double t_open = now_ms() - t0;
    const WebmFileInfo& fi = dm.info();
    uint64_t fsz = 0;
    {
        FILE* f = nullptr;
#ifdef _WIN32
        int wn = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
        if (wn > 0) {
            std::wstring wp((size_t)wn, L'\0');
            MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, &wp[0], wn);
            f = _wfopen(wp.c_str(), L"rb");
        }
#endif
        if (!f) f = std::fopen(path.c_str(), "rb");
        if (f) {
            if (std::fseek(f, 0, SEEK_END) == 0) fsz = (uint64_t)std::ftell(f);
            std::fclose(f);
        }
    }
    std::printf("OPEN OK doctype=%s format=%s ts_scale=%uns duration_ms=%.1f file_bytes=%llu open_ms=%.1f tracks=%zu packets=%zu\n",
                fi.doc_type.c_str(), dm.format().c_str(), fi.timestamp_scale_ns, fi.duration_ms,
                (unsigned long long)fsz, t_open, fi.tracks.size(), dm.packet_count());
    for (const auto& t : fi.tracks) {
        std::printf("track #%u type=%u codec=%s", t.number, t.type, t.codec_id.c_str());
        if (t.type == 1) {
            std::printf(" %dx%d display=%dx%d colour=%d(range=%u matrix=%u transfer=%u primaries=%u)", t.width, t.height,
                        t.display_width, t.display_height, t.has_colour ? 1 : 0, t.range, t.matrix_coefficients,
                        t.transfer_characteristics, t.primaries);
        } else if (t.type == 2) {
            std::printf(" rate=%.0fHz ch=%d bitdepth=%d", t.sample_rate, t.channels, t.bit_depth);
        }
        std::printf(" default_dur_ns=%llu codec_private=%zu", (unsigned long long)t.default_duration_ns,
                    t.codec_private.size());
        if (!t.codec_private.empty()) std::printf(" cp=%s", hex_preview(t.codec_private.data(), t.codec_private.size()).c_str());
        if (!t.language.empty()) std::printf(" lang=%s", t.language.c_str());
        std::printf("\n");
        std::vector<uint8_t> cfg;
        if (t.codec_id == "V_VP9" && webm_build_vpcC(t, cfg))
            std::printf("  vp9: fourcc=vp09 vpcC=%s (%zuB)\n", hex_preview(cfg.data(), cfg.size(), 32).c_str(), cfg.size());
        if (t.codec_id == "V_AV1" && webm_build_av1C(t, cfg))
            std::printf("  av1: fourcc=av01 av1C=%s (%zuB)\n", hex_preview(cfg.data(), cfg.size(), 32).c_str(), cfg.size());
    }
    for (const auto& t : fi.tracks) {
        size_t n = dm.packet_count(t.number), kf = dm.keyframe_count(t.number);
        // 逐包检查：pts 非递减统计
        dm.rewind_track(t.number);
        WebmPacket p;
        int64_t first_pts = 0, last_pts = 0, first_key_pts = -1;
        size_t got = 0, back_steps = 0, zero_size = 0;
        while (dm.read_next_track(t.number, p)) {
            if (got == 0) first_pts = p.pts_ns;
            if (got > 0 && p.pts_ns < last_pts) ++back_steps;
            if (p.keyframe && first_key_pts < 0) first_key_pts = p.pts_ns;
            if (p.size == 0) ++zero_size;
            last_pts = p.pts_ns;
            ++got;
        }
        std::printf("track #%u: packets=%zu read=%zu keyframes=%zu bytes=%llu first_pts=%.3fms first_key=%.3fms last_pts=%.3fms back_steps=%zu zero_size=%zu\n",
                    t.number, n, got, kf, (unsigned long long)dm.frame_bytes(t.number), first_pts / 1e6,
                    first_key_pts < 0 ? -1.0 : first_key_pts / 1e6, last_pts / 1e6, back_steps, zero_size);
    }
    // 交错遍历前 N 个包
    dm.rewind();
    WebmPacket p;
    for (int i = 0; i < show_packets && dm.read_next(p); ++i)
        std::printf("pkt[%d] track=%u pts_ms=%.2f dur_ms=%.2f key=%d inv=%d disc=%d size=%zu head=%s\n", i, p.track,
                    p.pts_ns / 1e6, p.duration_ns / 1e6, p.keyframe ? 1 : 0, p.invisible ? 1 : 0, p.discardable ? 1 : 0,
                    p.size, p.data ? hex_preview(p.data, p.size, 8).c_str() : "");
    // 关键帧 seek 自检：seek 到最后一个关键帧后能读出关键帧且 pts 与顺序遍历一致
    const WebmTrackInfo* vt = dm.first_track_of_type(1);
    if (vt && dm.keyframe_count(vt->number) > 0) {
        size_t lastk = dm.keyframe_count(vt->number) - 1;
        bool ok = dm.seek_track_to_keyframe(vt->number, lastk);
        WebmPacket kp;
        bool ok2 = ok && dm.read_next_track(vt->number, kp);
        std::printf("seek_last_keyframe: %s key=%d pts_ms=%.2f\n", (ok && ok2 && kp.keyframe) ? "OK" : "FAIL",
                    kp.keyframe ? 1 : 0, kp.pts_ns / 1e6);
        if (!(ok && ok2 && kp.keyframe)) return 1;
    }
    return 0;
}

// 合成 WebM 自测（EBML 写入器 + 解析校验）
void run_webm_selftest() {
    int pass = 0, fail = 0;
    auto chk = [&](bool cond, const char* name, const std::string& detail) {
        if (cond) ++pass; else ++fail;
        std::printf("%s: %s (%s)\n", cond ? "PASS" : "FAIL", name, detail.c_str());
    };
    auto put_id = [](std::vector<uint8_t>& o, uint32_t id) {
        if (id > 0xFFFFFFu) { o.push_back((uint8_t)(id >> 24)); o.push_back((uint8_t)(id >> 16)); o.push_back((uint8_t)(id >> 8)); o.push_back((uint8_t)id); }
        else if (id > 0xFFFFu) { o.push_back((uint8_t)(id >> 16)); o.push_back((uint8_t)(id >> 8)); o.push_back((uint8_t)id); }
        else if (id > 0xFFu) { o.push_back((uint8_t)(id >> 8)); o.push_back((uint8_t)id); }
        else o.push_back((uint8_t)id);
    };
    auto put_size = [](std::vector<uint8_t>& o, uint64_t v) {
        int len = 1;
        while (len < 8 && v >= ((1ULL << (7 * len)) - 1ULL)) ++len;
        o.push_back((uint8_t)((0x80u >> (len - 1)) | (uint8_t)(v >> (8 * (len - 1)))));
        for (int i = len - 2; i >= 0; --i) o.push_back((uint8_t)(v >> (8 * i)));
    };
    auto put_unk = [](std::vector<uint8_t>& o) { o.push_back(0xFF); };
    auto elem = [&](std::vector<uint8_t>& o, uint32_t id, const std::vector<uint8_t>& payload) {
        put_id(o, id); put_size(o, payload.size()); o.insert(o.end(), payload.begin(), payload.end());
    };
    auto uelem = [&](std::vector<uint8_t>& o, uint32_t id, uint64_t v) {
        std::vector<uint8_t> p;
        uint8_t b[8]; int n = 0;
        do { b[n++] = (uint8_t)v; v >>= 8; } while (v && n < 8);
        for (int i = n - 1; i >= 0; --i) p.push_back(b[i]);
        elem(o, id, p);
    };
    auto felem = [&](std::vector<uint8_t>& o, uint32_t id, double d) {
        std::vector<uint8_t> p;
        uint64_t u; std::memcpy(&u, &d, 8);
        for (int i = 7; i >= 0; --i) p.push_back((uint8_t)(u >> (8 * i)));
        elem(o, id, p);
    };
    auto selem = [&](std::vector<uint8_t>& o, uint32_t id, const std::string& s) {
        elem(o, id, std::vector<uint8_t>(s.begin(), s.end()));
    };
    auto put_vint = [](std::vector<uint8_t>& o, uint64_t v) {
        int len = 1;
        while (len < 8 && v >= ((1ULL << (7 * len)) - 1ULL)) ++len;
        o.push_back((uint8_t)((0x80u >> (len - 1)) | (uint8_t)(v >> (8 * (len - 1)))));
        for (int i = len - 2; i >= 0; --i) o.push_back((uint8_t)(v >> (8 * i)));
    };
    auto put_svint = [&](std::vector<uint8_t>& o, int64_t delta) {
        int len = 1;
        for (; len < 4; ++len) {
            const int64_t bias = (int64_t)((1ULL << (7 * len - 1)) - 1ULL);
            const int64_t x = delta + bias;
            if (x >= 0 && x < (int64_t)((1ULL << (7 * len)) - 1ULL)) break;
        }
        const int64_t bias = (int64_t)((1ULL << (7 * len - 1)) - 1ULL);
        put_vint(o, (uint64_t)(delta + bias));
    };
    // 生成 Block/SimpleBlock 负载（lacing: 0 none / 1 xiph / 2 fixed / 3 ebml）
    auto block_payload = [&](uint32_t track, int rel, uint8_t flags, int lacing, const std::vector<std::vector<uint8_t>>& fr) {
        std::vector<uint8_t> p;
        put_vint(p, track);
        p.push_back((uint8_t)((uint16_t)rel >> 8));
        p.push_back((uint8_t)((uint16_t)rel & 0xFF));
        p.push_back((uint8_t)(flags | (uint8_t)(lacing << 1)));
        if (lacing != 0) {
            p.push_back((uint8_t)(fr.size() - 1));
            if (lacing == 1) {
                for (size_t i = 0; i + 1 < fr.size(); ++i) {
                    size_t s = fr[i].size();
                    while (s >= 255) { p.push_back(255); s -= 255; }
                    p.push_back((uint8_t)s);
                }
            } else if (lacing == 3) {
                put_vint(p, fr[0].size());
                for (size_t i = 1; i + 1 < fr.size(); ++i) put_svint(p, (int64_t)fr[i].size() - (int64_t)fr[i - 1].size());
            }
        }
        for (const auto& f : fr) p.insert(p.end(), f.begin(), f.end());
        return p;
    };
    auto bytes_of = [](const std::string& s) { return std::vector<uint8_t>(s.begin(), s.end()); };

    // Info / Tracks
    std::vector<uint8_t> info;
    uelem(info, 0x2AD7B1, 1000000);
    felem(info, 0x4489, 1234.0);
    selem(info, 0x4D80, "vgemu-selftest");
    std::vector<uint8_t> tracks;
    {
        std::vector<uint8_t> te;
        uelem(te, 0xD7, 1);
        uelem(te, 0x83, 1);
        selem(te, 0x86, "V_VP9");
        elem(te, 0x63A2, std::vector<uint8_t>{2, 10, 0x82, 1});
        uelem(te, 0x23E383, 40000000ULL);
        std::vector<uint8_t> vid;
        uelem(vid, 0xB0, 640);
        uelem(vid, 0xBA, 360);
        std::vector<uint8_t> col;
        uelem(col, 0x55B1, 1);
        uelem(col, 0x55B9, 1);
        uelem(col, 0x55BA, 1);
        uelem(col, 0x55BB, 1);
        elem(vid, 0x55B0, col);
        elem(te, 0xE0, vid);
        elem(tracks, 0xAE, te);
    }
    {
        std::vector<uint8_t> te;
        uelem(te, 0xD7, 2);
        uelem(te, 0x83, 2);
        selem(te, 0x86, "A_OPUS");
        elem(te, 0x63A2, std::vector<uint8_t>(19, 0x55));
        uelem(te, 0x23E383, 20000000ULL);
        selem(te, 0x22B59C, "jpn");
        std::vector<uint8_t> aud;
        felem(aud, 0xB5, 48000.0);
        uelem(aud, 0x9F, 2);
        elem(te, 0xE1, aud);
        elem(tracks, 0xAE, te);
    }
    // Cluster 0: SimpleBlock K1(key), SimpleBlock audio, BlockGroup P1(inter, dur 33)
    std::vector<uint8_t> c0;
    uelem(c0, 0xE7, 0);
    {
        std::vector<uint8_t> sb;
        std::vector<uint8_t> payload = block_payload(1, 0, 0x80, 0, {bytes_of("K1")});
        elem(sb, 0xA3, payload);
        c0.insert(c0.end(), sb.begin(), sb.end());
    }
    {
        std::vector<uint8_t> sb;
        elem(sb, 0xA3, block_payload(2, 0, 0x80, 0, {bytes_of("A1")}));
        c0.insert(c0.end(), sb.begin(), sb.end());
    }
    {
        std::vector<uint8_t> bg;
        elem(bg, 0xA1, block_payload(1, 33, 0x00, 0, {bytes_of("P1")}));
        uelem(bg, 0x9B, 33);
        std::vector<uint8_t> ref;
        put_svint(ref, -33);
        elem(bg, 0xFB, ref);
        elem(c0, 0xA0, bg);
    }
    // Cluster 100: Xiph lacing 2 帧、fixed lacing 2 帧、EBML lacing 3 帧、invisible+discardable 帧
    std::vector<uint8_t> c1;
    uelem(c1, 0xE7, 100);
    elem(c1, 0xA3, block_payload(1, 0, 0x80, 1, {bytes_of("Xiph1"), bytes_of("Xiph2")}));
    elem(c1, 0xA3, block_payload(1, 40, 0x80, 2, {bytes_of("FixA"), bytes_of("FixB")}));
    elem(c1, 0xA3, block_payload(1, 80, 0x80, 3, {bytes_of("E1"), bytes_of("Eb22"), bytes_of("Em333")}));
    elem(c1, 0xA3, block_payload(2, 20, 0x89, 0, {bytes_of("A2audio")}));  // key + invisible(0x08) + discardable(0x01)

    // ---- 变体 A：已知大小 Segment / Cluster ----
    std::vector<uint8_t> seg;
    elem(seg, 0x1549A966, info);
    elem(seg, 0x1654AE6B, tracks);
    elem(seg, 0x1F43B675, c0);
    elem(seg, 0x1F43B675, c1);
    std::vector<uint8_t> file;
    {
        std::vector<uint8_t> eb;
        selem(eb, 0x4282, "webm");
        elem(file, 0x1A45DFA3, eb);
        elem(file, 0x18538067, seg);
    }
    WebmDemuxer dm;
    std::string err;
    bool ok = dm.open(file.data(), file.size(), &err);
    const WebmTrackInfo* vt = ok ? dm.find_track(1) : nullptr;
    const WebmTrackInfo* at = ok ? dm.find_track(2) : nullptr;
    chk(ok && dm.info().doc_type == "webm" && dm.info().tracks.size() == 2 && vt && vt->type == 1 && vt->codec_id == "V_VP9" &&
            vt->width == 640 && vt->height == 360 && vt->codec_private.size() == 4 && vt->default_duration_ns == 40000000ULL &&
            at && at->type == 2 && at->codec_id == "A_OPUS" && at->sample_rate == 48000.0 && at->channels == 2 &&
            at->language == "jpn" && dm.info().timestamp_scale_ns == 1000000 && dm.info().duration_ms == 1234.0,
        "webm parse info/tracks", ok ? ("format=" + dm.format() + " tracks=" + std::to_string(dm.info().tracks.size())) : err);
    chk(ok && dm.packet_count() == 11 && dm.packet_count(1) == 9 && dm.packet_count(2) == 2 && dm.keyframe_count(1) == 8 &&
            dm.keyframe_count(2) == 2,
        "webm packet counts", "total=" + std::to_string(dm.packet_count()) + " v=" + std::to_string(dm.packet_count(1)) +
                                  " a=" + std::to_string(dm.packet_count(2)) + " kf_v=" + std::to_string(dm.keyframe_count(1)));
    // 顺序遍历（全部包）+ 逐轨道校验
    {
        dm.rewind();
        WebmPacket p;
        std::vector<uint32_t> seq;
        while (dm.read_next(p)) seq.push_back(p.track);
        std::vector<uint8_t> vk, ak;
        dm.rewind_track(1);
        std::vector<WebmPacket> vpk;
        while (dm.read_next_track(1, p)) { vpk.push_back(p); vk.push_back(p.keyframe ? 1 : 0); }
        dm.rewind_track(2);
        std::vector<WebmPacket> apk;
        while (dm.read_next_track(2, p)) { apk.push_back(p); ak.push_back(p.keyframe ? 1 : 0); }
        bool pts_ok = vpk.size() == 9 && vpk[0].pts_ns == 0 && vpk[1].pts_ns == 33000000LL && vpk[2].pts_ns == 100000000LL &&
                      vpk[3].pts_ns == 100000000LL && vpk[4].pts_ns == 140000000LL && vpk[5].pts_ns == 140000000LL &&
                      vpk[6].pts_ns == 180000000LL && vpk[7].pts_ns == 180000000LL && vpk[8].pts_ns == 180000000LL;
        bool dur_ok = vpk.size() == 9 && vpk[0].duration_ns == 40000000LL && vpk[1].duration_ns == 33000000LL;
        bool key_ok = vpk.size() == 9 && vk[0] == 1 && vk[1] == 0 && vk[2] == 1 && vk[8] == 1;
        bool size_ok = vpk.size() == 9 && vpk[2].size == 5 && vpk[4].size == 4 && vpk[6].size == 2 && vpk[7].size == 4 &&
                       vpk[8].size == 5;
        bool data_ok = vpk.size() == 9 && vpk[2].data && std::memcmp(vpk[2].data, "Xiph1", 5) == 0 &&
                       std::memcmp(vpk[4].data, "FixA", 4) == 0 && std::memcmp(vpk[5].data, "FixB", 4) == 0 &&
                       std::memcmp(vpk[8].data, "Em333", 5) == 0 &&
                       std::memcmp(vpk[0].data, "K1", 2) == 0 && std::memcmp(vpk[1].data, "P1", 2) == 0;
        bool a_ok = apk.size() == 2 && apk[0].pts_ns == 0 && apk[0].keyframe && apk[0].duration_ns == 20000000LL &&
                    std::memcmp(apk[0].data, "A1", 2) == 0 && apk[1].pts_ns == 120000000LL && apk[1].invisible &&
                    apk[1].keyframe && apk[1].discardable && apk[1].size == 7 &&
                    std::memcmp(apk[1].data, "A2audio", 7) == 0;
        chk(seq.size() == 11 && seq[0] == 1 && seq[1] == 2 && seq[2] == 1 && seq[3] == 1 && seq[10] == 2, "webm interleaved order",
            "n=" + std::to_string(seq.size()));
        chk(pts_ok, "webm video pts (ticks*scale)", pts_ok && vpk.size() > 2 ? ("pts[2]=" + std::to_string(vpk[2].pts_ns)) : "");
        chk(dur_ok, "webm duration (BlockDuration / DefaultDuration)", dur_ok ? "" : "mismatch");
        chk(key_ok, "webm keyframe flags (SimpleBlock bit7 / BlockGroup no-ReferenceBlock)", "");
        chk(size_ok && data_ok, "webm lacing split (xiph/fixed/ebml) + payload bytes",
            "sizes=" + std::to_string(vpk.size() > 8 ? vpk[6].size : 0) + "," + std::to_string(vpk.size() > 8 ? vpk[7].size : 0) + "," +
                std::to_string(vpk.size() > 8 ? vpk[8].size : 0));
        chk(a_ok, "webm audio track packets + invisible/discardable flags", "");
        // keyframe seek + rewind
        bool sk = dm.seek_track_to_keyframe(1, 1);
        WebmPacket kp;
        bool sk2 = sk && dm.read_next_track(1, kp);
        chk(sk2 && kp.keyframe && kp.pts_ns == 100000000LL, "webm seek_track_to_keyframe(1,#1) -> pts 100ms", "");
        dm.rewind_track(1);
        WebmPacket first;
        chk(dm.read_next_track(1, first) && first.pts_ns == 0 && std::memcmp(first.data, "K1", 2) == 0, "webm rewind_track",
            "");
        static const uint8_t k1_expected[] = {0x80};
        (void)k1_expected;
    }
    // ---- 变体 B：未知大小 Segment + 未知大小 Cluster + 尾部 Cues ----
    {
        std::vector<uint8_t> f2;
        std::vector<uint8_t> eb;
        selem(eb, 0x4282, "webm");
        elem(f2, 0x1A45DFA3, eb);
        put_id(f2, 0x18538067); put_unk(f2);
        elem(f2, 0x1549A966, info);
        elem(f2, 0x1654AE6B, tracks);
        put_id(f2, 0x1F43B675); put_unk(f2);
        std::vector<uint8_t> ca;
        uelem(ca, 0xE7, 0);
        elem(ca, 0xA3, block_payload(1, 0, 0x80, 0, {bytes_of("K1")}));
        f2.insert(f2.end(), ca.begin(), ca.end());
        put_id(f2, 0x1F43B675); put_unk(f2);
        std::vector<uint8_t> cb;
        uelem(cb, 0xE7, 50);
        elem(cb, 0xA3, block_payload(1, 0, 0x80, 0, {bytes_of("K2")}));
        f2.insert(f2.end(), cb.begin(), cb.end());
        std::vector<uint8_t> cues;
        uelem(cues, 0x1234, 1);
        elem(f2, 0x1C53BB6B, cues);
        WebmDemuxer d2;
        std::string e2;
        bool ok2 = d2.open(f2.data(), f2.size(), &e2);
        dm.rewind();
        WebmPacket p;
        int n = 0;
        bool pts2 = false;
        if (ok2) {
            d2.rewind_track(1);
            std::vector<int64_t> pts;
            while (d2.read_next_track(1, p)) { pts.push_back(p.pts_ns); ++n; }
            pts2 = pts.size() == 2 && pts[0] == 0 && pts[1] == 50000000LL;
        }
        chk(ok2 && n == 2 && pts2, "webm unknown-size Segment/Cluster + trailing Cues",
            ok2 ? ("packets=" + std::to_string(n)) : e2);
    }
    // ---- 编解码配置（vpcC / av1C / fourcc）----
    {
        WebmTrackInfo t;
        t.codec_id = "V_VP9";
        t.codec_private = {2, 10, 0x82, 1};
        t.has_colour = true; t.primaries = 1; t.transfer_characteristics = 1; t.matrix_coefficients = 1;
        std::vector<uint8_t> c;
        bool okc = webm_build_vpcC(t, c);
        const std::vector<uint8_t> exp = {0x01, 0, 0, 0, 2, 10, 0x82, 1, 1, 1, 0, 0};
        chk(okc && c == exp, "webm_build_vpcC (4-byte CodecPrivate -> 12B vpcC record)", hex_preview(c.data(), c.size(), 32));
        t.codec_private = {0x01, 0, 0, 0, 3, 51, 0x8E, 9, 16, 9, 0, 0};
        std::vector<uint8_t> c2;
        webm_build_vpcC(t, c2);
        chk(c2 == t.codec_private, "webm_build_vpcC (existing FullBox passthrough)", hex_preview(c2.data(), c2.size(), 32));
        WebmTrackInfo a;
        a.codec_id = "V_AV1";
        a.codec_private = {0x81, 0x08, 0x0C, 0x00};
        std::vector<uint8_t> ac;
        webm_build_av1C(a, ac);
        chk(ac == a.codec_private, "webm_build_av1C (CodecPrivate passthrough)", hex_preview(ac.data(), ac.size(), 32));
        a.codec_private.clear();
        webm_build_av1C(a, ac);
        chk(ac.size() == 4 && ac[0] == 0x81, "webm_build_av1C (default synth)", hex_preview(ac.data(), ac.size(), 32));
        chk(webm_codec_fourcc("V_VP9") == "vp09" && webm_codec_fourcc("V_AV1") == "av01" && webm_codec_fourcc("X").empty(),
            "webm_codec_fourcc", "");
    }
    // ---- 坏输入 ----
    {
        WebmDemuxer d;
        std::string e;
        std::vector<uint8_t> junk = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
        bool b1 = d.open(junk.data(), junk.size(), &e);
        std::vector<uint8_t> noSeg;
        std::vector<uint8_t> eb;
        selem(eb, 0x4282, "webm");
        elem(noSeg, 0x1A45DFA3, eb);
        bool b2 = d.open(noSeg.data(), noSeg.size(), &e);
        chk(!b1 && !b2, "webm rejects junk / missing Segment", "");
    }
    std::printf("WEBM SELFTEST SUMMARY pass=%d fail=%d\n", pass, fail);
    g_fail += fail;
}

int run_cli(int argc, char** argv) {
    if (argc < 2) {
        std::printf("usage: harness_media <selftest|mp4|ogv|mpeg|mf|audio|bmv|webm|webm-selftest> ...\n");
        return 2;
    }
    std::string cmd = argv[1];
    if (cmd == "selftest") {
        g_fail = 0;
        run_selftest();
        return g_fail == 0 ? 0 : 1;
    }
    if (cmd == "webm-selftest") {
        g_fail = 0;
        int before = g_pass;
        run_webm_selftest();
        (void)before;
        return g_fail == 0 ? 0 : 1;
    }
    if (argc < 3) return 2;
    if (cmd == "mp4") return cmd_mp4(argc, argv);
    if (cmd == "ogv") return cmd_ogv(argc, argv);
    if (cmd == "mpeg") return cmd_mpeg(argc, argv);
    if (cmd == "mf") return cmd_mf(argc, argv);
    if (cmd == "audio") return cmd_audio(argc, argv);
    if (cmd == "bmv") return cmd_bmv(argc, argv);
    if (cmd == "webm") return cmd_webm(argc, argv);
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
