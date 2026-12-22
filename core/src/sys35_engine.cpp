// VGEmu core — AliceSoft System 3.x / System39 ("sys35") engine: runtime infrastructure.
// Archive opening, System39.ain metadata, variable/string store, S380 scenario stack,
// indexed-8bpp graphics + CG loading, message/selection windows, input/threading.
// S380 command dispatch lives in sys35_vm.cpp.
#include "vgemu/sys35.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>

#define DR_MP3_IMPLEMENTATION
#define DR_MP3_NO_STDIO
#include "vgemu/sys35_mp3.h"

#include "vgemu/audio.h"
#include "vgemu/fsutil.h"
#include "vgemu/sys35_audio.h"
#include "vgemu/sys35_fm.h"
#include "vgemu/game_config.h"
#include "vgemu/sys35_impl.h"
#include "vgemu/sys35_sact.h"
#include "vgemu/sys35_s3.h"

namespace vgemu {

using namespace s35;

// ===========================================================================
// Small sfnt font helper for vgemu_config.json text.font_file (original code):
// reads the family name (nameID 1, preferring Windows Unicode UTF-16BE) from TTF/OTF/TTC bytes.
// ===========================================================================
namespace {
static std::string s35_ttf_family_name(const std::vector<uint8_t>& b) {
    auto be16 = [&](size_t p) -> uint32_t { return p + 2 <= b.size() ? ((uint32_t)b[p] << 8) | b[p + 1] : 0; };
    auto be32 = [&](size_t p) -> uint32_t {
        return p + 4 <= b.size() ? ((uint32_t)b[p] << 24) | ((uint32_t)b[p + 1] << 16) | ((uint32_t)b[p + 2] << 8) | b[p + 3] : 0;
    };
    if (b.size() < 12) return std::string();
    size_t base = 0;
    if (memcmp(b.data(), "ttcf", 4) == 0) {
        if (b.size() < 16) return std::string();
        base = be32(12);
        if (base + 12 > b.size()) return std::string();
    }
    uint32_t ver = be32(base);
    if (ver != 0x00010000u && memcmp(b.data() + base, "OTTO", 4) != 0 && memcmp(b.data() + base, "true", 4) != 0 &&
        memcmp(b.data() + base, "typ1", 4) != 0)
        return std::string();
    uint32_t ntables = be16(base + 4);
    std::string best_win, best_mac;
    for (uint32_t i = 0; i < ntables && i < 512; i++) {
        size_t rec = base + 12 + (size_t)i * 16;
        if (rec + 16 > b.size()) break;
        if (memcmp(b.data() + rec, "name", 4) != 0) continue;
        size_t noff = be32(rec + 8), nlen = be32(rec + 12);
        if (noff > b.size() || nlen > b.size() - noff || nlen < 6) break;
        size_t count = be16(noff + 2), soff = noff + be16(noff + 4);
        for (size_t k = 0; k < count; k++) {
            size_t r = noff + 6 + k * 12;
            if (r + 12 > noff + nlen) break;
            uint32_t plat = be16(r), lang = be16(r + 4), nid = be16(r + 6);
            size_t len = be16(r + 8), off = soff + be16(r + 10);
            if (nid != 1 && nid != 16) continue;
            if (off > b.size() || len > b.size() - off) continue;
            std::string name;
            if (plat == 3 || plat == 0) {
                for (size_t q = 0; q + 1 < len; q += 2) {
                    uint32_t cp = ((uint32_t)b[off + q] << 8) | b[off + q + 1];
                    if (cp >= 0xd800 && cp <= 0xdbff && q + 3 < len) {
                        uint32_t lo = ((uint32_t)b[off + q + 2] << 8) | b[off + q + 3];
                        if (lo >= 0xdc00 && lo <= 0xdfff) { cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00); q += 2; }
                    }
                    if (cp < 0x80) name.push_back((char)cp);
                    else if (cp < 0x800) { name.push_back((char)(0xc0 | (cp >> 6))); name.push_back((char)(0x80 | (cp & 0x3f))); }
                    else if (cp < 0x10000) {
                        name.push_back((char)(0xe0 | (cp >> 12))); name.push_back((char)(0x80 | ((cp >> 6) & 0x3f)));
                        name.push_back((char)(0x80 | (cp & 0x3f)));
                    } else {
                        name.push_back((char)(0xf0 | (cp >> 18))); name.push_back((char)(0x80 | ((cp >> 12) & 0x3f)));
                        name.push_back((char)(0x80 | ((cp >> 6) & 0x3f))); name.push_back((char)(0x80 | (cp & 0x3f)));
                    }
                }
                if (!name.empty() && (lang == 0x0409 || best_win.empty())) best_win = name;
            } else if (plat == 1) {
                for (size_t q = 0; q < len; q++) if (b[off + q] >= 0x20 && b[off + q] < 0x7f) name.push_back((char)b[off + q]);
                if (!name.empty() && best_mac.empty()) best_mac = name;
            }
        }
        break;
    }
    return !best_win.empty() ? best_win : best_mac;
}

static std::string s35_ttf_family_name_from_file(const std::string& path) {
    std::vector<uint8_t> b;
    if (!read_file_utf8(path, b)) return std::string();
    return s35_ttf_family_name(b);
}
}  // namespace

// ===========================================================================
// Audio decoding (WAV / MS-ADPCM / IMA-ADPCM / MP3 / Ogg Vorbis) + mixer
// ===========================================================================
namespace {

inline uint16_t aud_rd16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
inline uint32_t aud_rd32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
inline int16_t aud_clamp16(int v) { return (int16_t)(v < -32768 ? -32768 : (v > 32767 ? 32767 : v)); }

bool decode_wav_impl(const uint8_t* data, size_t size, S35Sound& out, std::string* err) {
    auto fail = [&](const char* m) { if (err) *err = m; return false; };
    if (size < 12 || memcmp(data, "RIFF", 4) != 0 || memcmp(data + 8, "WAVE", 4) != 0) return fail("not RIFF/WAVE");
    int tag = 0, ch = 0, rate = 0, block = 0, bits = 0;
    const uint8_t* dptr = nullptr;
    size_t dlen = 0;
    bool have_fmt = false;
    size_t p = 12;
    while (p + 8 <= size) {
        uint32_t clen = aud_rd32(data + p + 4);
        const uint8_t* cdata = data + p + 8;
        size_t avail = size - (p + 8);
        size_t take = clen <= avail ? clen : avail;
        if (memcmp(data + p, "fmt ", 4) == 0 && take >= 16) {
            tag = aud_rd16(cdata);
            ch = aud_rd16(cdata + 2);
            rate = (int)aud_rd32(cdata + 4);
            block = aud_rd16(cdata + 12);
            bits = aud_rd16(cdata + 14);
            if (tag == 0xfffe && take >= 40) {
                tag = aud_rd16(cdata + 24);  // first two bytes of the SubFormat GUID
            }
            have_fmt = true;
        } else if (memcmp(data + p, "data", 4) == 0) {
            dptr = cdata;
            dlen = take;
        }
        p += 8 + (size_t)clen + (clen & 1);
        if (clen > avail) break;
    }
    if (!have_fmt) return fail("WAVE without fmt chunk");
    if (!dptr) return fail("WAVE without data chunk");
    if (ch < 1 || ch > 8 || rate < 1000 || rate > 192000) return fail("WAVE bad channel count / rate");
    out = S35Sound{};
    out.rate = rate;
    out.channels = ch == 1 ? 1 : 2;
    out.kind = "wav";
    std::vector<int16_t> pcm;
    if (tag == 1) {
        if (bits != 8 && bits != 16 && bits != 24 && bits != 32) return fail("WAVE PCM unsupported bit depth");
        size_t bytes = (size_t)bits / 8;
        size_t frame_bytes = bytes * (size_t)ch;
        if (frame_bytes == 0) return fail("WAVE bad block size");
        size_t nframes = dlen / frame_bytes;
        pcm.resize(nframes * (size_t)out.channels);
        for (size_t i = 0; i < nframes; i++) {
            int16_t smp[8];
            const uint8_t* q = dptr + i * frame_bytes;
            for (int c = 0; c < ch; c++) {
                int v = 0;
                if (bits == 8) v = ((int)q[c] - 128) << 8;
                else if (bits == 16) v = (int)(int16_t)(q[c * 2] | (q[c * 2 + 1] << 8));
                else if (bits == 24) {
                    int32_t s = (int32_t)(q[c * 3] | (q[c * 3 + 1] << 8) | (q[c * 3 + 2] << 16));
                    if (s & 0x800000) s |= ~0xFFFFFF;
                    v = s >> 8;
                } else {
                    int32_t s = (int32_t)(q[c * 4] | (q[c * 4 + 1] << 8) | (q[c * 4 + 2] << 16) | ((uint32_t)q[c * 4 + 3] << 24));
                    v = s >> 16;
                }
                smp[c] = aud_clamp16(v);
            }
            if (out.channels == 1) pcm[i] = smp[0];
            else { pcm[i * 2] = smp[0]; pcm[i * 2 + 1] = smp[1]; }
        }
    } else if (tag == 2) {
        // Microsoft ADPCM
        static const int coef1[7] = {256, 512, 0, 192, 240, 460, 392};
        static const int coef2[7] = {0, -256, 0, 64, 0, -208, 232};
        static const int adapt[16] = {230, 230, 230, 230, 307, 409, 512, 614, 768, 614, 512, 409, 307, 230, 230, 230};
        if (ch > 2 || block < 7 * ch || dlen < (size_t)block) return fail("WAVE MS-ADPCM bad header");
        int spb = ((block - 7 * ch) * 8) / (4 * ch) + 2;
        if (spb <= 2) return fail("WAVE MS-ADPCM bad block");
        out.kind = "wav:msadpcm";
        size_t nblocks = dlen / (size_t)block;
        for (size_t b = 0; b < nblocks; b++) {
            const uint8_t* blk = dptr + b * (size_t)block;
            int pred[2] = {0, 0}, delta[2] = {0, 0}, s1[2] = {0, 0}, s2[2] = {0, 0};
            size_t q = 0;
            for (int c = 0; c < ch; c++) {
                pred[c] = blk[q++];
                if (pred[c] > 6) pred[c] = 0;
                delta[c] = (int16_t)aud_rd16(blk + q); q += 2;
                s1[c] = (int16_t)aud_rd16(blk + q); q += 2;
                s2[c] = (int16_t)aud_rd16(blk + q); q += 2;
            }
            auto emit_frame = [&](int c) -> int16_t { return aud_clamp16(c); };
            (void)emit_frame;
            // first two frames: s2 then s1
            for (int c = 0; c < ch; c++) pcm.push_back(aud_clamp16(s2[c]));
            for (int c = 0; c < ch; c++) pcm.push_back(aud_clamp16(s1[c]));
            int nib_idx = 0, c = 0, total_nib = (spb - 2) * ch;
            while (nib_idx < total_nib && q < (size_t)block) {
                uint8_t byte = blk[q++];
                for (int half = 0; half < 2 && nib_idx < total_nib; half++, nib_idx++) {
                    int nib = half == 0 ? (byte >> 4) : (byte & 15);
                    int sn = nib >= 8 ? nib - 16 : nib;
                    int pv = ((s1[c] * coef1[pred[c]] + s2[c] * coef2[pred[c]]) / 256) + sn * delta[c];
                    pv = pv < -32768 ? -32768 : (pv > 32767 ? 32767 : pv);
                    s2[c] = s1[c];
                    s1[c] = pv;
                    delta[c] = (adapt[nib] * delta[c]) / 256;
                    if (delta[c] < 16) delta[c] = 16;
                    pcm.push_back((int16_t)pv);
                    c++;
                    if (c >= ch) c = 0;
                }
            }
        }
    } else if (tag == 0x11) {
        // IMA ADPCM
        static const int index_table[16] = {-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8};
        static const int step_table[89] = {
            7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,66,73,80,88,97,107,118,130,143,
            157,173,190,209,230,253,279,307,337,371,408,449,494,544,598,658,724,796,876,963,1060,1166,1282,1411,
            1552,1707,1878,2066,2272,2499,2749,3024,3327,3660,4026,4428,4871,5358,5894,6484,7132,7845,8630,9493,
            10442,11487,12635,13899,15289,16818,18500,20350,22385,24623,27086,29794,32767};
        if (ch > 2 || block < 4 * ch || dlen < (size_t)block) return fail("WAVE IMA-ADPCM bad header");
        int spb = (block - 4 * ch) * 2 / ch + 1;
        out.kind = "wav:imadpcm";
        size_t nblocks = dlen / (size_t)block;
        for (size_t b = 0; b < nblocks; b++) {
            const uint8_t* blk = dptr + b * (size_t)block;
            int pred[2] = {0, 0}, idx[2] = {0, 0};
            for (int c = 0; c < ch; c++) {
                pred[c] = (int16_t)aud_rd16(blk + c * 4);
                idx[c] = blk[c * 4 + 2];
                if (idx[c] > 88) idx[c] = 88;
            }
            std::vector<int16_t> chbuf[2];
            for (int c = 0; c < ch; c++) chbuf[c].push_back(aud_clamp16(pred[c]));
            size_t q = (size_t)(4 * ch);
            // groups of 4 bytes per channel, interleaved across channels
            bool done = false;
            while (!done) {
                for (int c = 0; c < ch && !done; c++) {
                    for (int k = 0; k < 4; k++) {
                        if (q >= (size_t)block) { done = true; break; }
                        uint8_t byte = blk[q++];
                        for (int half = 0; half < 2; half++) {
                            int nib = half == 0 ? (byte & 15) : (byte >> 4);
                            int step = step_table[idx[c]];
                            int diff = step >> 3;
                            if (nib & 4) diff += step;
                            if (nib & 2) diff += step >> 1;
                            if (nib & 1) diff += step >> 2;
                            if (nib & 8) pred[c] -= diff; else pred[c] += diff;
                            pred[c] = pred[c] < -32768 ? -32768 : (pred[c] > 32767 ? 32767 : pred[c]);
                            idx[c] += index_table[nib];
                            if (idx[c] < 0) idx[c] = 0;
                            if (idx[c] > 88) idx[c] = 88;
                            if ((int)chbuf[c].size() < spb) chbuf[c].push_back((int16_t)pred[c]);
                        }
                    }
                }
            }
            size_t maxn = 0;
            for (int c = 0; c < ch; c++) maxn = std::max(maxn, chbuf[c].size());
            for (size_t i = 0; i < maxn; i++)
                for (int c = 0; c < ch; c++) pcm.push_back(i < chbuf[c].size() ? chbuf[c][i] : 0);
        }
    } else {
        if (err) { char b[64]; snprintf(b, sizeof(b), "WAVE unsupported format tag 0x%04x", tag); *err = b; }
        return false;
    }
    out.pcm = std::move(pcm);
    if (out.pcm.empty()) return fail("WAVE empty");
    return true;
}

bool decode_mp3_impl(const uint8_t* data, size_t size, S35Sound& out, std::string* err) {
    drmp3 mp3;
    if (!drmp3_init_memory(&mp3, data, size, nullptr)) {
        if (err) *err = "drmp3_init_memory failed";
        return false;
    }
    int ch = (int)mp3.channels;
    int rate = (int)mp3.sampleRate;
    if (ch < 1 || ch > 2 || rate <= 0) { drmp3_uninit(&mp3); if (err) *err = "MP3 bad channels/rate"; return false; }
    out = S35Sound{};
    out.rate = rate;
    out.channels = ch;
    out.kind = "mp3";
    std::vector<int16_t> tmp(4096 * (size_t)ch);
    for (;;) {
        drmp3_uint64 got = drmp3_read_pcm_frames_s16(&mp3, 4096, tmp.data());
        if (got == 0) break;
        out.pcm.insert(out.pcm.end(), tmp.begin(), tmp.begin() + (size_t)got * (size_t)ch);
        if (out.pcm.size() > (size_t)44100 * 2 * 60 * 30) break;  // 30 min safety cap
    }
    drmp3_uninit(&mp3);
    if (out.pcm.empty()) { if (err) *err = "MP3 decoded zero frames"; return false; }
    return true;
}

}  // namespace

bool s35_decode_wav(const uint8_t* data, size_t size, S35Sound& out, std::string* err) {
    return decode_wav_impl(data, size, out, err);
}

bool s35_decode_audio(const uint8_t* data, size_t size, S35Sound& out, std::string* err) {
    if (!data || size < 12) { if (err) *err = "too small"; return false; }
    if (memcmp(data, "RIFF", 4) == 0) return decode_wav_impl(data, size, out, err);
    if (memcmp(data, "OggS", 4) == 0) {
        OggPcm op;
        if (!decode_ogg(data, size, op)) { if (err) *err = "ogg decode failed"; return false; }
        out = S35Sound{};
        out.rate = op.sample_rate;
        out.channels = op.channels;
        out.pcm = std::move(op.pcm);
        out.kind = "ogg";
        return !out.pcm.empty();
    }
    if (memcmp(data, "ID3", 3) == 0 || (data[0] == 0xff && (data[1] & 0xe0) == 0xe0)) return decode_mp3_impl(data, size, out, err);
    if (err) *err = "unknown audio magic";
    return false;
}

bool s35_decode_audio_file(const std::string& path, S35Sound& out, std::string* err) {
    std::vector<uint8_t> buf;
    if (!read_file_utf8(path, buf) || buf.empty()) { if (err) *err = "cannot read file"; return false; }
    std::string e;
    if (s35_decode_audio(buf.data(), buf.size(), out, &e)) return true;
    // Extension fallback: some .mp3 files start with junk (APEv2 tags etc.); try MP3 decoder directly.
    if (path.size() > 4) {
        std::string ext = path.substr(path.size() - 4);
        for (char& c : ext) c = (char)tolower((unsigned char)c);
        if (ext == ".mp3" && decode_mp3_impl(buf.data(), buf.size(), out, &e)) return true;
    }
    if (err) *err = e;
    return false;
}

// ---------------------------------------------------------------------------
// Mixer
// ---------------------------------------------------------------------------
static constexpr int AUD_OUT_RATE = 44100;

struct S35Mp3Stream {
    std::vector<uint8_t> comp;     // compressed MP3 data kept alive for dr_mp3 (init_memory)
    drmp3 mp3{};
    bool open = false;
    int ch = 2, rate = 44100;
    std::vector<int16_t> buf;      // decoded frames FIFO
    size_t buf_pos = 0, buf_frames = 0;
    bool eof = false;
    ~S35Mp3Stream() { if (open) drmp3_uninit(&mp3); }
};

struct Sys35Audio::Impl {
    struct Play {
        std::shared_ptr<const S35Sound> snd;
        std::shared_ptr<S35Mp3Stream> mp3s;  // streaming MP3 (BGM); when set, snd is null
        double pos = 0.0;          // source frame position (fractional for resampling)
        int loops_left = 0;        // 0 = infinite, n = remaining plays including current
        bool active = false;
        double vol = 1.0;          // instantaneous volume (0..1)
        double vol_from = 1.0, vol_to = 1.0;
        int fade_total = 0, fade_pos = 0;  // in output frames
        bool stop_after_fade = false;
        int id = 0;
        long long played_frames = 0;  // output frames rendered so far
        std::string tag;
        int kind = 1;              // 1 pcm/wav, 2 mp3, 3 ogg
    };
    mutable std::mutex mu;
    Play bgm;
    std::map<int, Play> ses;
    std::map<int, std::shared_ptr<const S35Sound>> loaded;  // SE channels preloaded via wavLoad
    Stats st;
    double lim_env = 1.0;  // smooth limiter gain envelope (persists across mix() calls)

    void begin_fade(Play& ch, double target, int fade_ms, bool stop_after) {
        double cur = ch.active ? ch.vol : 0.0;
        if (!ch.active) { ch.vol = target; }
        if (fade_ms <= 0) {
            ch.vol = target;
            ch.vol_from = target;
            ch.vol_to = target;
            ch.fade_total = ch.fade_pos = 0;
            ch.stop_after_fade = stop_after;
            if (stop_after && target <= 0.0) ch.active = false;
            return;
        }
        ch.vol_from = cur;
        ch.vol_to = target;
        ch.vol = cur;
        ch.fade_total = (int)((long long)fade_ms * AUD_OUT_RATE / 1000);
        if (ch.fade_total < 1) ch.fade_total = 1;
        ch.fade_pos = 0;
        ch.stop_after_fade = stop_after;
    }

    // Streaming MP3 renderer: decodes on demand in small chunks so mp3_play never blocks the VM.
    int render_mp3(Play& ch, int frames, int32_t* accL, int32_t* accR) {
        S35Mp3Stream& st = *ch.mp3s;
        const int sch = st.ch;
        const double step = (double)st.rate / (double)AUD_OUT_RATE;
        int audible = 0;
        auto ensure = [&]() -> bool {
            int guard = 0;
            while (st.buf_frames - st.buf_pos < 2 && ++guard < 16) {
                // compact leftover frames to the front
                size_t rem = st.buf_frames - st.buf_pos;
                if (rem && st.buf_pos) {
                    memmove(st.buf.data(), st.buf.data() + st.buf_pos * (size_t)sch, rem * (size_t)sch * sizeof(int16_t));
                }
                st.buf_pos = 0;
                st.buf_frames = rem;
                size_t want = 4096;
                st.buf.resize((rem + want) * (size_t)sch);
                if (st.eof) {
                    if (ch.loops_left == 0) {
                        // infinite loop: rewind the decoder
                        drmp3_seek_to_pcm_frame(&st.mp3, 0);
                        st.eof = false;
                    } else {
                        ch.loops_left--;
                        if (ch.loops_left <= 0) return false;
                        drmp3_seek_to_pcm_frame(&st.mp3, 0);
                        st.eof = false;
                    }
                }
                drmp3_uint64 got = drmp3_read_pcm_frames_s16(&st.mp3, want, st.buf.data() + rem * (size_t)sch);
                st.buf_frames = rem + (size_t)got;
                if (got == 0) {
                    st.eof = true;
                    if (st.buf_frames < 1) continue;
                    if (st.buf_frames < 2) continue;  // loop rewind and try again
                }
            }
            return st.buf_frames - st.buf_pos >= 2;
        };
        for (int i = 0; i < frames && ch.active; i++) {
            if (ch.pos >= 1.0) {
                size_t adv = (size_t)ch.pos;
                st.buf_pos += adv;
                ch.pos -= (double)adv;
            }
            if (!ensure()) { ch.active = false; break; }
            double vol = ch.vol_to;
            if (ch.fade_pos < ch.fade_total) {
                vol = ch.vol_from + (ch.vol_to - ch.vol_from) * (double)ch.fade_pos / (double)ch.fade_total;
                ch.fade_pos++;
            }
            ch.vol = vol;
            if (ch.fade_pos >= ch.fade_total && ch.stop_after_fade && ch.vol_to <= 0.0) { ch.active = false; break; }
            const int16_t* sp = st.buf.data();
            size_t i0 = st.buf_pos, i1 = st.buf_pos + 1;
            double fr = ch.pos;
            double l0, r0, l1, r1;
            if (sch == 1) {
                l0 = r0 = (double)sp[i0]; l1 = r1 = (double)sp[i1];
            } else {
                l0 = (double)sp[i0 * 2]; r0 = (double)sp[i0 * 2 + 1];
                l1 = (double)sp[i1 * 2]; r1 = (double)sp[i1 * 2 + 1];
            }
            accL[i] += (int32_t)lrint((l0 + (l1 - l0) * fr) * vol);
            accR[i] += (int32_t)lrint((r0 + (r1 - r0) * fr) * vol);
            ch.pos += step;
            ch.played_frames++;
            audible++;
        }
        return audible;
    }

    // Render one Play into the accumulation buffers. Returns number of frames audible.
    int render(Play& ch, int frames, int32_t* accL, int32_t* accR) {
        if (!ch.active) return 0;
        if (ch.mp3s) return render_mp3(ch, frames, accL, accR);
        if (!ch.snd) return 0;
        const S35Sound& s = *ch.snd;
        const size_t n = s.frames();
        if (n == 0 || s.rate <= 0) { ch.active = false; return 0; }
        const int sch = s.channels;
        const double step = (double)s.rate / (double)AUD_OUT_RATE;
        const int16_t* sp = s.pcm.data();
        int audible = 0;
        for (int i = 0; i < frames && ch.active; i++) {
            if (ch.pos >= (double)n) {
                if (ch.loops_left == 0) {
                    ch.pos -= (double)n;
                } else {
                    ch.loops_left--;
                    if (ch.loops_left <= 0 && ch.pos >= (double)n) { ch.active = false; break; }
                    ch.pos -= (double)n;
                }
            }
            double vol = ch.vol_to;
            if (ch.fade_pos < ch.fade_total) {
                vol = ch.vol_from + (ch.vol_to - ch.vol_from) * (double)ch.fade_pos / (double)ch.fade_total;
                ch.fade_pos++;
            }
            ch.vol = vol;
            if (ch.fade_pos >= ch.fade_total && ch.stop_after_fade && ch.vol_to <= 0.0) { ch.active = false; break; }
            size_t i0 = (size_t)ch.pos;
            if (i0 >= n) i0 = n - 1;
            size_t i1 = i0 + 1;
            if (i1 >= n) i1 = (ch.loops_left == 0) ? 0 : n - 1;
            double fr = ch.pos - (double)i0;
            double l0, r0, l1, r1;
            if (sch == 1) {
                l0 = r0 = (double)sp[i0 * 1];
                l1 = r1 = (double)sp[i1 * 1];
            } else {
                l0 = (double)sp[i0 * 2]; r0 = (double)sp[i0 * 2 + 1];
                l1 = (double)sp[i1 * 2]; r1 = (double)sp[i1 * 2 + 1];
            }
            double l = (l0 + (l1 - l0) * fr) * vol;
            double r = (r0 + (r1 - r0) * fr) * vol;
            accL[i] += (int32_t)lrint(l);
            accR[i] += (int32_t)lrint(r);
            ch.pos += step;
            ch.played_frames++;
            audible++;
        }
        if (ch.pos >= (double)n) {
            // The stream ended exactly at the block boundary: handle the loop/finish transition now
            // so that bgm_playing()/se_is_playing() are accurate between blocks.
            if (ch.loops_left == 0) {
                ch.pos -= (double)n;
            } else {
                ch.loops_left--;
                if (ch.loops_left <= 0) ch.active = false;
                else ch.pos -= (double)n;
            }
        }
        return audible;
    }
};

Sys35Audio::Sys35Audio() : p_(new Impl()) {}
Sys35Audio::~Sys35Audio() = default;

void Sys35Audio::reset() {
    std::lock_guard<std::mutex> lk(p_->mu);
    p_->bgm = Impl::Play{};
    p_->ses.clear();
    p_->loaded.clear();
    p_->st = Stats{};
    p_->lim_env = 1.0;
}

void Sys35Audio::note_decode(bool ok, const std::string& err) {
    std::lock_guard<std::mutex> lk(p_->mu);
    if (ok) p_->st.decode_ok++;
    else { p_->st.decode_fail++; if (!err.empty()) p_->st.last_error = err; }
}

void Sys35Audio::mix(int frames, std::vector<int16_t>& out) {
    out.assign((size_t)(frames > 0 ? frames : 0) * 2, 0);
    if (frames <= 0) return;
    std::lock_guard<std::mutex> lk(p_->mu);
    std::vector<int32_t> accL((size_t)frames, 0), accR((size_t)frames, 0);
    int bgm_aud = p_->render(p_->bgm, frames, accL.data(), accR.data());
    int se_aud = 0;
    for (auto it = p_->ses.begin(); it != p_->ses.end();) {
        if (!it->second.active) { it = p_->ses.erase(it); continue; }
        int a = p_->render(it->second, frames, accL.data(), accR.data());
        if (a > se_aud) se_aud = a;
        if (!it->second.active) it = p_->ses.erase(it);
        else ++it;
    }
    long long nonzero = 0;
    int peak = 0;
    int pre_peak = 0;
    long long clipped = 0;
    int16_t* dst = out.data();
    // Smooth headroom limiter (Rance5D BGM+SE overload). The earlier version scaled a whole
    // 16 ms block to 32767/max whenever its raw peak exceeded full scale; that left output
    // samples pinned at +/-32767 (saturation plateaus) and stepped the gain at block
    // boundaries. The limiter now uses a per-sample stereo-linked gain envelope:
    //   attack  : instantaneous pull-down to threshold/|x| whenever a frame exceeds the
    //             threshold (32000, ~0.7 dB headroom below full scale);
    //   release : first-order recovery (~8 ms time constant) carried across blocks;
    //   bypass  : when the envelope is at unity and the block fits, samples pass bit-exact
    //             (normal mixes are unchanged).
    // No output sample reaches +/-32767; hard_clips stays 0.
    const int kLimThreshold = 32000;
    double env = p_->lim_env;
    if (env > 1.0) env = 1.0;
    if (env < 0.0) env = 0.0;
    const double env_alpha = 1.0 - std::exp(-1.0 / (0.008 * (double)AUD_OUT_RATE));
    int block_max = 0;
    for (int i = 0; i < frames; i++) {
        int l = accL[(size_t)i], r = accR[(size_t)i];
        int al = l < 0 ? -l : l, ar = r < 0 ? -r : r;
        if (al > block_max) block_max = al;
        if (ar > block_max) block_max = ar;
        if (al > 32767) clipped++;
        if (ar > 32767) clipped++;
    }
    if (block_max > pre_peak) pre_peak = block_max;
    const bool over = block_max > kLimThreshold;
    if (over || env < 1.0) {
        p_->st.limited_blocks++;
        long long lim_frames = 0;
        for (int i = 0; i < frames; i++) {
            int l = accL[(size_t)i], r = accR[(size_t)i];
            int al = l < 0 ? -l : l, ar = r < 0 ? -r : r;
            int m = al > ar ? al : ar;
            if (m > kLimThreshold) {
                double need = (double)kLimThreshold / (double)m;
                if (need < env) env = need;
            } else if (env < 1.0) {
                env += (1.0 - env) * env_alpha;
                if (env > 0.99999) env = 1.0;
            }
            if (env < 1.0) {
                l = (int)lrint((double)l * env);
                r = (int)lrint((double)r * env);
                lim_frames++;
                int permille = (int)lrint(env * 1000.0);
                if (permille < p_->st.limiter_min_gain_permille) p_->st.limiter_min_gain_permille = permille;
            }
            if (l < -32767) { l = -32767; p_->st.hard_clips++; }
            else if (l > 32767) { l = 32767; p_->st.hard_clips++; }
            if (r < -32767) { r = -32767; p_->st.hard_clips++; }
            else if (r > 32767) { r = 32767; p_->st.hard_clips++; }
            dst[i * 2] = (int16_t)l;
            dst[i * 2 + 1] = (int16_t)r;
            if (l || r) {
                nonzero++;
                int al2 = l < 0 ? -l : l, ar2 = r < 0 ? -r : r;
                if (al2 > peak) peak = al2;
                if (ar2 > peak) peak = ar2;
            }
        }
        p_->st.limited_frames += lim_frames;
        p_->st.limited_samples += lim_frames;
    } else {
        for (int i = 0; i < frames; i++) {
            int l = accL[(size_t)i], r = accR[(size_t)i];
            dst[i * 2] = (int16_t)l;
            dst[i * 2 + 1] = (int16_t)r;
            if (l || r) {
                nonzero++;
                int al = l < 0 ? -l : l, ar = r < 0 ? -r : r;
                if (al > peak) peak = al;
                if (ar > peak) peak = ar;
            }
        }
    }
    p_->lim_env = env;
    p_->st.mixed_frames += frames;
    p_->st.nonzero_frames += nonzero;
    if (bgm_aud > 0) p_->st.bgm_frames += bgm_aud;
    if (se_aud > 0) p_->st.se_frames += se_aud;
    if (peak > p_->st.peak) p_->st.peak = peak;
    if (pre_peak > p_->st.preclip_peak) p_->st.preclip_peak = pre_peak;
    p_->st.clipped_samples += clipped;
}

Sys35Audio::Stats Sys35Audio::stats() const {
    std::lock_guard<std::mutex> lk(p_->mu);
    Stats s = p_->st;
    s.bgm_kind = p_->bgm.active ? p_->bgm.kind : 0;
    s.bgm_id = p_->bgm.active ? p_->bgm.id : 0;
    s.bgm_name = p_->bgm.active ? p_->bgm.tag : std::string();
    int act = 0;
    for (auto& kv : p_->ses) if (kv.second.active) act++;
    s.se_active = act;
    return s;
}

bool Sys35Audio::bgm_play(int id, std::shared_ptr<const S35Sound> snd, int fade_ms, int volume, int loop_count, const std::string& name) {
    if (!snd || snd->frames() == 0) return false;
    std::lock_guard<std::mutex> lk(p_->mu);
    Impl::Play& ch = p_->bgm;
    ch = Impl::Play{};
    ch.snd = std::move(snd);
    ch.pos = 0.0;
    ch.loops_left = loop_count < 0 ? 0 : loop_count;
    ch.active = true;
    ch.id = id;
    ch.tag = name;
    ch.kind = ch.snd->kind == "mp3" ? 2 : (ch.snd->kind == "ogg" ? 3 : 1);
    double target = (double)std::max(0, std::min(100, volume)) / 100.0;
    if (fade_ms > 0) {
        ch.vol_from = 0.0; ch.vol_to = target; ch.vol = 0.0;
        ch.fade_total = (int)((long long)fade_ms * AUD_OUT_RATE / 1000);
        if (ch.fade_total < 1) ch.fade_total = 1;
        ch.fade_pos = 0;
    } else {
        ch.vol = ch.vol_from = ch.vol_to = target;
        ch.fade_total = ch.fade_pos = 0;
    }
    ch.stop_after_fade = false;
    ch.played_frames = 0;
    p_->st.bgm_plays++;
    p_->st.bgm_kind = ch.kind;
    p_->st.bgm_id = id;
    p_->st.bgm_name = name;
    return true;
}

bool Sys35Audio::bgm_play_file(int id, const std::string& path, int fade_ms, int volume, int loop_count, const std::string& name) {
    std::vector<uint8_t> buf;
    if (!read_file_utf8(path, buf) || buf.size() < 12) { note_decode(false, "bgm " + path + ": cannot read"); return false; }
    bool is_mp3 = (memcmp(buf.data(), "ID3", 3) == 0) || (buf[0] == 0xff && (buf[1] & 0xe0) == 0xe0);
    if (!is_mp3 && path.size() > 4) {
        std::string ext = path.substr(path.size() - 4);
        for (char& c : ext) c = (char)tolower((unsigned char)c);
        if (ext == ".mp3") is_mp3 = true;
    }
    if (is_mp3) {
        auto st = std::make_shared<S35Mp3Stream>();
        st->comp = std::move(buf);
        if (drmp3_init_memory(&st->mp3, st->comp.data(), st->comp.size(), nullptr)) {
            st->open = true;
            st->ch = (int)st->mp3.channels;
            st->rate = (int)st->mp3.sampleRate;
            if (st->ch >= 1 && st->ch <= 2 && st->rate > 0) {
                std::lock_guard<std::mutex> lk(p_->mu);
                Impl::Play& ch = p_->bgm;
                ch = Impl::Play{};
                ch.mp3s = st;
                ch.loops_left = loop_count < 0 ? 0 : loop_count;
                ch.active = true;
                ch.id = id;
                ch.tag = name.empty() ? path : name;
                ch.kind = 2;
                double target = (double)std::max(0, std::min(100, volume)) / 100.0;
                if (fade_ms > 0) {
                    ch.vol_from = 0.0; ch.vol_to = target; ch.vol = 0.0;
                    ch.fade_total = (int)((long long)fade_ms * AUD_OUT_RATE / 1000);
                    if (ch.fade_total < 1) ch.fade_total = 1;
                } else {
                    ch.vol = ch.vol_from = ch.vol_to = target;
                }
                p_->st.bgm_plays++;
                p_->st.bgm_kind = 2;
                p_->st.bgm_id = id;
                p_->st.bgm_name = ch.tag;
                p_->st.decode_ok++;
                return true;
            }
            drmp3_uninit(&st->mp3);
            st->open = false;
        }
        note_decode(false, "bgm " + path + ": drmp3_init_memory failed");
        return false;
    }
    S35Sound snd;
    std::string err;
    if (!s35_decode_audio(buf.data(), buf.size(), snd, &err)) {
        note_decode(false, "bgm " + path + ": " + err);
        return false;
    }
    note_decode(true);
    auto sp = std::make_shared<S35Sound>(std::move(snd));
    return bgm_play(id, sp, fade_ms, volume, loop_count, name.empty() ? path : name);
}

void Sys35Audio::bgm_stop(int id, int fade_ms) {
    std::lock_guard<std::mutex> lk(p_->mu);
    Impl::Play& ch = p_->bgm;
    if (!ch.active) return;
    if (id > 0 && ch.id != id) return;
    p_->st.bgm_stops++;
    if (fade_ms <= 0) { ch.active = false; p_->st.bgm_kind = 0; p_->st.bgm_id = 0; return; }
    p_->begin_fade(ch, 0.0, fade_ms, true);
}

void Sys35Audio::bgm_stop_all(int fade_ms) { bgm_stop(0, fade_ms); }

void Sys35Audio::bgm_fade(int id, int fade_ms, int volume) {
    std::lock_guard<std::mutex> lk(p_->mu);
    Impl::Play& ch = p_->bgm;
    if (!ch.active) return;
    if (id > 0 && ch.id != id) return;
    double target = (double)std::max(0, std::min(100, volume)) / 100.0;
    p_->begin_fade(ch, target, fade_ms, false);
}

bool Sys35Audio::bgm_playing() const {
    std::lock_guard<std::mutex> lk(p_->mu);
    return p_->bgm.active;
}

bool Sys35Audio::bgm_id_playing(int id) const {
    std::lock_guard<std::mutex> lk(p_->mu);
    return p_->bgm.active && p_->bgm.id == id;
}

int Sys35Audio::bgm_id() const {
    std::lock_guard<std::mutex> lk(p_->mu);
    return p_->bgm.active ? p_->bgm.id : 0;
}

int Sys35Audio::bgm_pos_cs() const {
    std::lock_guard<std::mutex> lk(p_->mu);
    const Impl::Play& ch = p_->bgm;
    if (!ch.active) return 0;
    return (int)(ch.played_frames * 100 / AUD_OUT_RATE);
}

int Sys35Audio::bgm_len_cs() const {
    std::lock_guard<std::mutex> lk(p_->mu);
    const Impl::Play& ch = p_->bgm;
    if (!ch.snd) return 0;
    return (int)((long long)ch.snd->frames() * 100 / (ch.snd->rate > 0 ? ch.snd->rate : AUD_OUT_RATE));
}

int Sys35Audio::bgm_volume() const {
    std::lock_guard<std::mutex> lk(p_->mu);
    return (int)lrint(p_->bgm.vol_to * 100.0);
}

bool Sys35Audio::se_load(int key, std::shared_ptr<const S35Sound> snd) {
    if (!snd || snd->frames() == 0) return false;
    std::lock_guard<std::mutex> lk(p_->mu);
    p_->loaded[key] = std::move(snd);
    return true;
}

bool Sys35Audio::se_load_file(int key, const std::string& path) {
    auto snd = std::make_shared<S35Sound>();
    std::string err;
    if (!s35_decode_audio_file(path, *snd, &err)) { note_decode(false, "se " + path + ": " + err); return false; }
    note_decode(true);
    return se_load(key, snd);
}

bool Sys35Audio::se_loaded(int key) const {
    std::lock_guard<std::mutex> lk(p_->mu);
    return p_->loaded.count(key) != 0;
}

bool Sys35Audio::se_play(int key, std::shared_ptr<const S35Sound> snd, int loop_count, int fade_ms, int volume) {
    if (!snd || snd->frames() == 0) return false;
    std::lock_guard<std::mutex> lk(p_->mu);
    Impl::Play ch;
    ch.snd = std::move(snd);
    ch.loops_left = loop_count < 0 ? 0 : loop_count;  // 0 = infinite, n = play n times (Mix_PlayChannel convention)
    ch.active = true;
    ch.id = key;
    ch.tag = "se";
    ch.kind = ch.snd->kind == "mp3" ? 2 : (ch.snd->kind == "ogg" ? 3 : 1);
    double target = (double)std::max(0, std::min(100, volume)) / 100.0;
    if (fade_ms > 0) {
        ch.vol_from = 0.0; ch.vol_to = target; ch.vol = 0.0;
        ch.fade_total = (int)((long long)fade_ms * AUD_OUT_RATE / 1000);
        if (ch.fade_total < 1) ch.fade_total = 1;
        ch.fade_pos = 0;
    } else {
        ch.vol = ch.vol_from = ch.vol_to = target;
    }
    p_->ses[key] = ch;
    p_->st.se_plays++;
    return true;
}

bool Sys35Audio::se_play_loaded(int key, int loop_count, int fade_ms, int volume) {
    std::shared_ptr<const S35Sound> snd;
    {
        std::lock_guard<std::mutex> lk(p_->mu);
        auto it = p_->loaded.find(key);
        if (it == p_->loaded.end()) return false;
        snd = it->second;
    }
    return se_play(key, std::move(snd), loop_count, fade_ms, volume);
}

void Sys35Audio::se_stop(int key, int fade_ms) {
    std::lock_guard<std::mutex> lk(p_->mu);
    auto it = p_->ses.find(key);
    if (it == p_->ses.end() || !it->second.active) return;
    p_->st.se_stops++;
    if (fade_ms <= 0) { p_->ses.erase(it); return; }
    p_->begin_fade(it->second, 0.0, fade_ms, true);
}

void Sys35Audio::se_stop_all(int fade_ms) {
    std::lock_guard<std::mutex> lk(p_->mu);
    if (fade_ms <= 0) { p_->ses.clear(); return; }
    for (auto& kv : p_->ses) {
        if (kv.second.active) {
            p_->st.se_stops++;
            p_->begin_fade(kv.second, 0.0, fade_ms, true);
        }
    }
}

void Sys35Audio::se_unload(int key) {
    std::lock_guard<std::mutex> lk(p_->mu);
    p_->loaded.erase(key);
    p_->ses.erase(key);
}

bool Sys35Audio::se_is_playing(int key) const {
    std::lock_guard<std::mutex> lk(p_->mu);
    auto it = p_->ses.find(key);
    return it != p_->ses.end() && it->second.active;
}

int Sys35Audio::se_pos_ms(int key) const {
    std::lock_guard<std::mutex> lk(p_->mu);
    auto it = p_->ses.find(key);
    if (it == p_->ses.end() || !it->second.active) return 0;
    return (int)(it->second.played_frames * 1000 / AUD_OUT_RATE);
}

int Sys35Audio::se_len_ms(int key) const {
    std::lock_guard<std::mutex> lk(p_->mu);
    auto it = p_->ses.find(key);
    std::shared_ptr<const S35Sound> snd;
    if (it != p_->ses.end() && it->second.snd) snd = it->second.snd;
    else {
        auto lit = p_->loaded.find(key);
        if (lit != p_->loaded.end()) snd = lit->second;
    }
    return snd ? snd->ms() : 0;
}

int Sys35Audio::se_count() const {
    std::lock_guard<std::mutex> lk(p_->mu);
    int n = 0;
    for (auto& kv : p_->ses) if (kv.second.active) n++;
    return n;
}


bool Sys35Engine::Impl::sact_glyph(uint32_t cp, int size, SoftGlyph& g) const {
    if (!o->glyph_raster_) return false;
    return o->glyph_raster_(cp, size, g) && g.width > 0 && g.height > 0;
}

void Sys35Engine::Impl::sact_on_input(int key, bool down) {
    if (!sact || !sact->active) return;
    int mx = 0, my = 0;
    {
        std::lock_guard<std::mutex> lk(in_mu);
        mx = mouse_x; my = mouse_y;
    }
    SactEvent e;
    if (key == 0) {
        if (down) {
            SactEvent mv; mv.type = SactEvent::MOTION; mv.x = mx; mv.y = my;
            sact->push_event(mv);
            e.type = SactEvent::PRESS;
        } else {
            e.type = SactEvent::RELEASE;
        }
        e.x = mx; e.y = my;
        sact->push_event(e);
    } else {
        e.type = down ? SactEvent::KEYDOWN : SactEvent::KEYUP;
        switch (key) {
        case 1: e.code = SYS35KEY_ESC; break;
        case 2: e.code = SYS35KEY_UP; break;
        case 3: e.code = SYS35KEY_DOWN; break;
        case 4: e.code = SYS35KEY_LEFT; break;
        case 5: e.code = SYS35KEY_RIGHT; break;
        default: e.code = SYS35KEY_RET; break;
        }
        sact->push_event(e);
    }
    in_cv.notify_all();
}

// ===========================================================================
// Logging / diagnostics
// ===========================================================================
void Sys35Engine::Impl::logf(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lk(log_mu);
    if (std::getenv("VG_SYS35_STDERR")) fputs(buf, stderr);
    if (log_enabled || o->log_enabled_) {
        o->logbuf_ += buf;
        if (o->logbuf_.size() > (1u << 20)) o->logbuf_.erase(0, o->logbuf_.size() - (1u << 19));
    }
    if (log_pending) {
        std::lock_guard<std::mutex> pl(log_pending->mu);
        if (!log_pending->pending.empty()) {
            if (log_enabled || o->log_enabled_) o->logbuf_ += log_pending->pending;
            log_pending->pending.clear();
        }
    }
}

void Sys35Engine::Impl::flush_pending_log() {
    if (!log_pending) return;
    std::lock_guard<std::mutex> pl(log_pending->mu);
    if (!log_pending->pending.empty()) {
        if (log_enabled || o->log_enabled_) o->logbuf_ += log_pending->pending;
        log_pending->pending.clear();
    }
}

void Sys35Engine::Impl::fatal(const std::string& m) {
    errmsg = m;
    o->error_ = m;
    logf("[sys35] fatal: %s\n", m.c_str());
    {
        std::string h = "[sys35] history (page:idx cmd):";
        char b[48];
        int n = std::min(hist_n, 80);
        for (int i = hist_n - n; i < hist_n; i++) {
            if (i < 0) continue;
            snprintf(b, sizeof(b), " %d:%x:%02x", hist[i & 16383].page, hist[i & 16383].idx, hist[i & 16383].c);
            h += b;
        }
        h += "\n";
        logf("%s", h.c_str());
    }
    quit = true;
    in_cv.notify_all();
}

void Sys35Engine::Impl::sync_stats() {
    Sys35Stats& st = o->st_;
    st.variant = variant;
    st.page = sl_page;
    st.index = sl_index;
    st.cmds = o->exec_count_;
    st.texts = texts;
    st.cg_loads = cg_loads;
    st.cg_fail = cg_fail;
    st.unknown = unknown;
    st.waits = waits;
    st.width = world_w;
    st.height = world_h;
    st.last_text = last_text;
    st.last_cmd = last_cmd;
    st.last_cg_w = last_cg_w;
    st.last_cg_h = last_cg_h;
    st.sco_pages = ald_open[DR_SCO] ? ald[DR_SCO].nr_files : 0;
    st.cg_entries = ald_open[DR_CG] ? ald[DR_CG].nr_files : 0;
    st.wav_entries = ald_open[DR_WAVE] ? ald[DR_WAVE].nr_files : 0;
    st.bgm_entries = ald_open[DR_BGM] ? ald[DR_BGM].nr_files : 0;
    st.data_entries = ald_open[DR_DATA] ? ald[DR_DATA].nr_files : 0;
    st.ain_vars = (int)ain.vars.size();
    st.ain_msgs = (int)ain.msgs.size();
    st.ain_dlls = (int)ain.dlls.size();
    st.ain_fnc = (int)ain.fnc.size();
    if (s3) {
        st.page = s3->page;
        st.index = s3->addr;
        st.cmds = s3->cmds;
        st.texts = s3->texts;
        st.cg_loads = s3->cg_loads;
        st.cg_fail = s3->cg_fail;
        st.unknown = s3->unknown;
        st.width = s3->screen_w;
        st.height = s3->screen_h;
        st.last_text = s3->last_text;
        st.last_cg_w = s3->last_cg_w;
        st.last_cg_h = s3->last_cg_h;
    }
    o->sl_page_ = s3 ? s3->page : sl_page;
    o->sl_index_ = s3 ? s3->addr : sl_index;
    
    o->quit_ = quit.load();
    o->restart_ = restart.load();
    o->title_ = game_title_utf8;
}

// ===========================================================================
// Variables
// ===========================================================================
void Sys35Engine::Impl::init_vars() {
    sysVar.reset(new uint16_t[SYSVAR_MAX]());
    attrs.reset(new VarAttr[SYSVAR_MAX]());
    for (int i = 0; i < PAGE_MAX; i++) {
        varPage[i].size = 0;
        varPage[i].saveflag = false;
        varPage[i].value.reset();
    }
    for (int i = 0; i < SYSVARLONG_MAX; i++) longVar[i] = 0;
    varPage[0].size = SYSVAR_MAX;
    varPage[0].saveflag = true;
    strVar.clear();
    svar_init(STRVAR_MAX - 1);
}

void Sys35Engine::Impl::reset_vars() {
    if (sysVar) memset(sysVar.get(), 0, sizeof(uint16_t) * SYSVAR_MAX);
    if (attrs) for (int i = 0; i < SYSVAR_MAX; i++) attrs[i] = VarAttr();
    for (int i = 0; i < SYSVARLONG_MAX; i++) longVar[i] = 0;
    for (int i = 1; i < PAGE_MAX; i++) {
        varPage[i].value.reset();
        varPage[i].size = 0;
    }
    for (auto& s : strVar) s.clear();
}

void Sys35Engine::Impl::svar_init(int max_index) {
    if (max_index < 0) max_index = 0;
    if ((int)strVar.size() > max_index + 1) strVar.resize(max_index + 1);
    else strVar.resize(max_index + 1);
}

std::string& Sys35Engine::Impl::svar(int no) {
    static std::string dummy;
    if (no < 0 || no >= 65536) { dummy.clear(); return dummy; }
    if (no >= (int)strVar.size()) strVar.resize(no + 1);
    return strVar[no];
}

const std::string& Sys35Engine::Impl::svar_c(int no) const {
    static const std::string empty;
    if (no < 0 || no >= (int)strVar.size()) return empty;
    return strVar[no];
}

void Sys35Engine::Impl::svar_set(int no, const std::string& s) {
    if (no < 0 || no >= 65536) { logf("[sys35] svar_set out of range %d\n", no); return; }
    if (no >= (int)strVar.size()) strVar.resize(no + 1);
    strVar[no] = s;
}

void Sys35Engine::Impl::svar_append(int no, const std::string& s) {
    if (no < 0 || no >= 65536) { logf("[sys35] svar_append out of range %d\n", no); return; }
    if (no >= (int)strVar.size()) strVar.resize(no + 1);
    strVar[no] += s;
}

int Sys35Engine::Impl::svar_length(int no) {
    const std::string& s = svar_c(no);
    // count UTF-8 codepoints
    int n = 0;
    for (unsigned char c : s) if ((c & 0xC0) != 0x80) n++;
    return n;
}

int Sys35Engine::Impl::svar_width(int no) {
    const std::string& s = svar_c(no);
    return (int)s.size();
}

int Sys35Engine::Impl::svar_chartype(int no, int pos) {
    const std::string& s = svar_c(no);
    if (pos < 0 || pos >= (int)s.size()) return 0;
    unsigned char c = (unsigned char)s[pos];
    if (c < 0x80) return 0;
    return 1;
}

// convert UTF-8 string to codepoint offset -> byte offset helper
static size_t utf8_advance(const std::string& s, int chars) {
    size_t i = 0;
    while (i < s.size() && chars > 0) {
        unsigned char c = (unsigned char)s[i];
        int len = 1;
        if ((c & 0xE0) == 0xC0) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) len = 4;
        i += (size_t)len;
        chars--;
    }
    return std::min(i, s.size());
}

void Sys35Engine::Impl::svar_copy(int dstno, int dstpos, int srcno, int srcpos, int len) {
    if (dstno < 0 || dstno >= 65536 || srcno < 0 || srcno >= 65536) return;
    std::string& dst = svar(dstno);
    std::string src = svar_c(srcno);
    size_t dpos = utf8_advance(dst, dstpos);
    size_t spos = utf8_advance(src, srcpos);
    size_t slen = utf8_advance(src.substr(spos), len);
    dst = dst.substr(0, dpos) + src.substr(spos, slen) + dst.substr(dpos);
}

int Sys35Engine::Impl::svar_find(int no, int start, const std::string& pat) {
    const std::string& s = svar_c(no);
    size_t sp = utf8_advance(s, start);
    size_t p = s.find(pat, sp);
    if (p == std::string::npos) return -1;
    // byte offset -> char index
    int idx = 0;
    for (size_t i = 0; i < p; i++) if (((unsigned char)s[i] & 0xC0) != 0x80) idx++;
    return idx;
}

int Sys35Engine::Impl::svar_to_vars(int no, uint16_t* vars) {
    const std::string& s = svar_c(no);
    int n = 0;
    for (size_t i = 0; i < s.size() && n < 1024; i++) vars[n++] = (unsigned char)s[i];
    return n;
}

void Sys35Engine::Impl::svar_from_vars(int no, uint16_t* vars) {
    std::string s;
    for (int i = 0; i < 1024 && vars[i]; i++) s.push_back((char)(vars[i] & 0xff));
    svar_set(no, s);
}

int Sys35Engine::Impl::slice_size(VarRef* ref) {
    if (ref->page == 0) return SYSVAR_MAX - ref->index;
    if (ref->page < 0 || ref->page >= PAGE_MAX) return 0;
    return std::max(0, varPage[ref->page].size - ref->index);
}

uint16_t* Sys35Engine::Impl::resolve_ref(VarRef* ref) {
    if (ref->page == 0) {
        if (ref->index < 0 || ref->index >= SYSVAR_MAX) return nullptr;
        return sysVar.get() + ref->index;
    }
    if (ref->page < 0 || ref->page >= PAGE_MAX) return nullptr;
    if (!varPage[ref->page].value || ref->index < 0 || ref->index >= varPage[ref->page].size) return nullptr;
    return varPage[ref->page].value.get() + ref->index;
}

uint16_t* Sys35Engine::Impl::var_ref_indexed(int var, int index, VarRef* ref) {
    if (var < 0 || var >= SYSVAR_MAX) return nullptr;
    VarAttr& attr = attrs[var];
    int page = attr.page;
    if (page == 0) {
        if (index < 0) index = 0;
        index += var;
        if (ref) { ref->var = var; ref->page = page; ref->index = index; }
        if (index >= SYSVAR_MAX) return nullptr;
        return sysVar.get() + index;
    }
    if (index < 0) index = attr.pointvar ? (int)*attr.pointvar : 0;
    index += attr.offset;
    if (ref) { ref->var = var; ref->page = page; ref->index = index; }
    if (page < 0 || page >= PAGE_MAX || !varPage[page].value) return nullptr;
    if (index < 0 || index >= varPage[page].size) return nullptr;
    return varPage[page].value.get() + index;
}

uint16_t* Sys35Engine::Impl::get_var(int c0, VarRef* ref) {
    int addr = sl_index;
    int var;
    if ((c0 & 0x40) == 0) {
        var = c0 & 0x3f;
    } else {
        int c1 = sl_getc();
        if (c0 != 0xc0) {
            var = ((c0 & 0x3f) << 8) | c1;
        } else if (c1 == 1) {
            int hi = sl_getc();
            int lo = sl_getc();
            var = (hi << 8) | lo;
            int index = get_cali_value();
            uint16_t* p = var_ref_indexed(var, index, ref);
            if (!p) logf("[sys35] %03d:%05x array var %d[%d] out of bounds\n", sl_page, addr, var, index);
            return p;
        } else if (c1 >= 0x40) {
            var = c1;
        } else {
            logf("[sys35] %03d:%05x invalid variable reference c0=%02x c1=%02x\n", sl_page, addr, c0, c1);
            return nullptr;
        }
    }
    uint16_t* p = var_ref(var, ref);
    if (!p) logf("[sys35] %03d:%05x var %d out of bounds\n", sl_page, addr, var);
    return p;
}

uint16_t* Sys35Engine::Impl::cali_var() {
    uint16_t* p = get_var(sl_getc(), nullptr);
    if (sl_getc() != 0x7f) logf("[sys35] %03d:%05x cali_var: missing terminator\n", sl_page, sl_index);
    return p;
}

bool Sys35Engine::Impl::cali_array(VarRef* ref) {
    bool ok = get_var(sl_getc(), ref) != nullptr;
    if (sl_getc() != 0x7f) logf("[sys35] %03d:%05x cali_array: missing terminator\n", sl_page, sl_index);
    return ok;
}

int Sys35Engine::Impl::get_cali_value() {
    uint16_t st[256];
    uint16_t* sp = st;
    int rhs, lhs, result;
    int c0;
    for (int guard = 0; guard < 4096; guard++) {
        c0 = sl_getc();
        if (c0 == 0x7f || c0 < 0) break;
        if (c0 & 0x80) {
            int c1 = sl_getc_at(sl_index);
            uint16_t* t;
            if (c0 == 0xc0) {
                if (c1 == 1 || c1 >= 0x34) goto l_var;
                c1 = sl_getc();
                if (c1 == 2) {  // mod
                    rhs = *--sp; lhs = *--sp; *sp++ = (uint16_t)(rhs ? lhs % rhs : 0);
                    continue;
                } else if (c1 == 3) {  // <=
                    rhs = *--sp; lhs = *--sp; *sp++ = (uint16_t)(lhs <= rhs);
                    continue;
                } else if (c1 == 4) {  // >=
                    rhs = *--sp; lhs = *--sp; *sp++ = (uint16_t)(lhs >= rhs);
                    continue;
                } else if (c1 < 0x34) {
                    logf("[sys35] %03d:%05x unknown operator c0=0xc0 c1=%02x\n", sl_page, sl_index, c1);
                    continue;
                }
            }
        l_var:
            t = get_var(c0, nullptr);
            *sp++ = t ? *t : 0;
        } else {
            switch (c0) {
            case 0x7e: rhs = *--sp; lhs = *--sp; *sp++ = (uint16_t)(lhs != rhs); break;
            case 0x7d: rhs = *--sp; lhs = *--sp; *sp++ = (uint16_t)(lhs > rhs); break;
            case 0x7c: rhs = *--sp; lhs = *--sp; *sp++ = (uint16_t)(lhs < rhs); break;
            case 0x7b: rhs = *--sp; lhs = *--sp; *sp++ = (uint16_t)(lhs == rhs); break;
            case 0x7a: rhs = *--sp; lhs = *--sp; result = lhs - rhs; *sp++ = (uint16_t)(result < 0 ? 0 : result); break;
            case 0x79: rhs = *--sp; lhs = *--sp; result = lhs + rhs; *sp++ = (uint16_t)(result > 0xffff ? 0xffff : result); break;
            case 0x78: rhs = *--sp; lhs = *--sp; *sp++ = (uint16_t)(rhs ? lhs / rhs : 0); break;
            case 0x77: rhs = *--sp; lhs = *--sp; result = lhs * rhs; *sp++ = (uint16_t)(result > 0xffff ? 0xffff : result); break;
            case 0x76: rhs = *--sp; lhs = *--sp; *sp++ = (uint16_t)(lhs ^ rhs); break;
            case 0x75: rhs = *--sp; lhs = *--sp; *sp++ = (uint16_t)(lhs | rhs); break;
            case 0x74: rhs = *--sp; lhs = *--sp; *sp++ = (uint16_t)(lhs & rhs); break;
            default:
                if (c0 & 0x40) {
                    *sp++ = (uint16_t)(c0 & 0x3f);
                } else {
                    int c1 = sl_getc();
                    if (c0 == 0 && c1 <= 0x33) logf("[sys35] %03d:%05x invalid cali immediate %02x %02x\n", sl_page, sl_index, c0, c1);
                    *sp++ = (uint16_t)(((c0 & 0x3f) << 8) | (c1 & 0xff));
                }
            }
        }
        if (sp - st >= 250) { logf("[sys35] cali stack overflow\n"); break; }
    }
    if (sp != st + 1) {
        logf("[sys35] %03d:%05x unexpected end of expression (depth=%d)\n", sl_page, sl_index, (int)(sp - st));
        if (sp < st + 1) return 0;
    }
    return *--sp;
}

bool Sys35Engine::Impl::allocate_page(int page, int size, bool saveflag) {
    if (page <= 0 || page >= PAGE_MAX) return false;
    if (size <= 0 || size > 65536) return false;
    std::unique_ptr<uint16_t[]> buf(new uint16_t[size]());
    if (varPage[page].value && varPage[page].size > 0) {
        int n = std::min(size, varPage[page].size);
        memcpy(buf.get(), varPage[page].value.get(), sizeof(uint16_t) * n);
    }
    varPage[page].value = std::move(buf);
    varPage[page].size = size;
    varPage[page].saveflag = saveflag;
    return true;
}

bool Sys35Engine::Impl::bind_array(int datavar, uint16_t* pointvar, int offset, int page) {
    if (datavar < 0 || datavar >= SYSVAR_MAX) return false;
    if (page <= 0 || page >= PAGE_MAX) return false;
    if (!varPage[page].value || offset < 0 || offset >= varPage[page].size) return false;
    attrs[datavar].pointvar = pointvar;
    attrs[datavar].page = page;
    attrs[datavar].offset = offset;
    return true;
}

void Sys35Engine::Impl::get_page_status(int page, uint16_t* in_use, uint16_t* size) {
    if (page == 0) { *in_use = 0; *size = 1; }
    else if (page < 0 || page >= PAGE_MAX) { *in_use = 0; *size = 0; }
    else { *in_use = varPage[page].value ? 1 : 0; *size = (uint16_t)(varPage[page].size & 0xffff); }
}

// ===========================================================================
// Scenario stack + pages
// ===========================================================================
void Sys35Engine::Impl::sl_load_page(int page) {
    if (page < 0 || !ald_open[DR_SCO] || !ald[DR_SCO].exists(page)) {
        sco.clear();
        return;
    }
    uint32_t sz = 0;
    const uint8_t* p = ald[DR_SCO].data(page, &sz);
    if (!p) { sco.clear(); return; }
    sco.assign(p, p + sz);
    sl_page = page;
}

bool Sys35Engine::Impl::sl_jmp_far(int page) {
    sl_load_page(page);
    if (sco.size() < 8) {
        logf("[sys35] scenario page %d missing or too small\n", page);
        return false;
    }
    sl_index = (int)rd32le(sco.data() + 4);
    return true;
}

bool Sys35Engine::Impl::sl_jmp_far2(int page, int addr) {
    sl_load_page(page);
    if (sco.size() < 8) {
        logf("[sys35] scenario page %d missing (jmpFar2)\n", page);
        return false;
    }
    sl_index = addr;
    return true;
}

int Sys35Engine::Impl::sl_getc() {
    if (sl_index < 0 || sl_index >= (int)sco.size()) {
        fatal("scenario overrun at page " + std::to_string(sl_page) + " index " + std::to_string(sl_index));
        return 0;
    }
    return sco[(size_t)sl_index++];
}

std::string Sys35Engine::Impl::sl_getstring(char term) {
    std::string s;
    for (int guard = 0; guard < 65536; guard++) {
        int c = sl_getc();
        if (c == (int)(unsigned char)term || quit) break;
        s.push_back((char)c);
    }
    return s;
}

std::string Sys35Engine::Impl::sl_getconststring() {
    std::string s;
    sl_getc();  // leading length byte (ignored)
    for (int guard = 0; guard < 65536; guard++) {
        int c = sl_getc();
        if (c == 0 || quit) break;
        s.push_back((char)(((c & 0xf0) >> 4) | ((c & 0x0f) << 4)));
    }
    return s;
}

void Sys35Engine::Impl::stack_drop(int n) {
    if (n < 0 || (int)stack.size() < n) {
        logf("[sys35] stack underflow (size=%d drop=%d)\n", (int)stack.size(), n);
        stack.clear();
        return;
    }
    stack.resize(stack.size() - (size_t)n);
}

uint8_t Sys35Engine::Impl::stack_pop_b() {
    if (stack.empty()) { logf("[sys35] stack_pop_b underflow\n"); return 0; }
    uint8_t v = stack.back();
    stack.pop_back();
    return v;
}

int Sys35Engine::Impl::stack_pop_w() {
    if (stack.size() < 2) { logf("[sys35] stack_pop_w underflow\n"); stack.clear(); return 0; }
    size_t n = stack.size() - 2;
    int v = stack[n] | (stack[n + 1] << 8);
    stack.resize(n);
    return v;
}

uint32_t Sys35Engine::Impl::stack_pop_d() {
    if (stack.size() < 4) { logf("[sys35] stack_pop_d underflow\n"); stack.clear(); return 0; }
    size_t n = stack.size() - 4;
    uint32_t v = (uint32_t)stack[n] | ((uint32_t)stack[n + 1] << 8) | ((uint32_t)stack[n + 2] << 16) | ((uint32_t)stack[n + 3] << 24);
    stack.resize(n);
    return v;
}

void Sys35Engine::Impl::sl_call_near(int addr) {
    stack_push_d((uint32_t)sl_index);
    stack_push_b(STACK_NEARCALL);
    sl_jmp_near(addr);
}

void Sys35Engine::Impl::sl_ret_near() {
    for (int guard = 0; guard < 100000; guard++) {
        uint8_t tag = stack_pop_b();
        if (quit) return;
        if (tag == STACK_NEARCALL) {
            int addr = (int)stack_pop_d();
            sl_jmp_near(addr);
            return;
        }
        if (tag == STACK_FARCALL) { logf("[sys35] label return from page call\n"); return; }
        pop_state(tag);
    }
}

void Sys35Engine::Impl::sl_call_far(int page) {
    stack_push_w((uint16_t)(sl_page + 1));
    stack_push_d((uint32_t)sl_index);
    stack_push_b(STACK_FARCALL);
    if (!sl_jmp_far(page)) sl_ret_far();
}

void Sys35Engine::Impl::sl_call_far2(int page, int addr) {
    stack_push_w((uint16_t)(sl_page + 1));
    stack_push_d((uint32_t)sl_index);
    stack_push_b(STACK_FARCALL);
    if (!sl_jmp_far2(page, addr)) sl_ret_far();
}

void Sys35Engine::Impl::sl_ret_far() {
    for (int guard = 0; guard < 100000; guard++) {
        uint8_t tag = stack_pop_b();
        if (quit) return;
        if (tag == STACK_FARCALL) {
            int addr = (int)stack_pop_d();
            int page = stack_pop_w() - 1;
            if (page < 0) { fatal("retFar with empty page stack"); return; }
            sl_jmp_far2(page, addr);
            return;
        }
        if (tag == STACK_NEARCALL) { stack_drop(4); continue; }
        pop_state(tag);
    }
}

void Sys35Engine::Impl::sl_clear_stack(bool restore) {
    if (!restore) { stack.clear(); return; }
    while (!stack.empty()) {
        uint8_t tag = stack_pop_b();
        if (tag == STACK_NEARCALL) stack_drop(4);
        else if (tag == STACK_FARCALL) stack_drop(6);
        else pop_state(tag);
    }
}

void Sys35Engine::Impl::sl_drop_page_calls(int cnt) {
    while (cnt > 0 && !stack.empty()) {
        uint8_t tag = stack_pop_b();
        if (tag == STACK_NEARCALL) stack_drop(4);
        else if (tag == STACK_FARCALL) { stack_drop(6); cnt--; }
        else pop_state(tag);
    }
}

void Sys35Engine::Impl::sl_drop_label_calls(int cnt) {
    while (cnt > 0 && !stack.empty()) {
        uint8_t tag = stack_pop_b();
        if (tag == STACK_NEARCALL) { stack_drop(4); cnt--; }
        else if (tag == STACK_FARCALL) { stack.push_back(tag); return; }
        else pop_state(tag);
    }
}

void Sys35Engine::Impl::sl_push_var(VarRef* ref, int cnt) {
    uint16_t* val = resolve_ref(ref);
    uint16_t* base = nullptr;
    if (ref->page == 0) base = sysVar.get() + ref->index;
    else base = varPage[ref->page].value.get() + ref->index;
    (void)val;
    for (int i = 0; i < cnt; i++) {
        stack_push_w((uint16_t)(ref->index + i));
        stack_push_w((uint16_t)ref->page);
        stack_push_w(base[i]);
        stack_push_b(STACK_VARIABLE);
    }
}

void Sys35Engine::Impl::sl_pop_var(VarRef* ref, int cnt) {
    uint16_t* base = nullptr;
    if (ref->page == 0) base = sysVar.get() + ref->index;
    else if (ref->page > 0 && ref->page < PAGE_MAX && varPage[ref->page].value) base = varPage[ref->page].value.get() + ref->index;
    else return;
    while (cnt-- > 0) {
        if (stack_pop_b() != STACK_VARIABLE) { logf("[sys35] stack top is not a variable push\n"); return; }
        base[cnt] = (uint16_t)stack_pop_w();
        stack_pop_w();
        stack_pop_w();
    }
}

void Sys35Engine::Impl::sl_push_textcolor(uint8_t type, uint8_t color) {
    stack_push_b(type);
    stack_push_b(color);
    stack_push_b(STACK_TEXTCOLOR);
}

void Sys35Engine::Impl::sl_push_textsize(uint8_t type, int size) {
    stack_push_b(type);
    stack_push_d((uint32_t)size);
    stack_push_b(STACK_TEXTSIZE);
}

void Sys35Engine::Impl::sl_push_textloc(int x, int y) {
    stack_push_d((uint32_t)x);
    stack_push_d((uint32_t)y);
    stack_push_b(STACK_TEXTLOC);
}

void Sys35Engine::Impl::sl_pop_state(uint8_t expected) {
    uint8_t tag = stack_pop_b();
    if (tag != expected) {
        stack.push_back(tag);
        logf("[sys35] pop_state: unexpected stack top type %02x (want %02x)\n", tag, expected);
        return;
    }
    pop_state(tag);
}

void Sys35Engine::Impl::restore_text_color(uint8_t type, uint8_t color) {
    if (type) sel.font_color = color;
    else msg.font_color = color;
}

void Sys35Engine::Impl::restore_text_size(uint8_t type, int size) {
    if (type) sel.font_size = size;
    else msg.font_size = size;
}

void Sys35Engine::Impl::pop_state(uint8_t tag) {
    switch (tag) {
    case STACK_VARIABLE: {
        int value = stack_pop_w();
        int page = stack_pop_w();
        int index = stack_pop_w();
        if (page == 0) {
            if (index >= 0 && index < SYSVAR_MAX) sysVar[index] = (uint16_t)value;
        } else if (page > 0 && page < PAGE_MAX && varPage[page].value && index >= 0 && index < varPage[page].size) {
            varPage[page].value[index] = (uint16_t)value;
        }
        break;
    }
    case STACK_TEXTCOLOR: {
        uint8_t color = stack_pop_b();
        uint8_t type = stack_pop_b();
        restore_text_color(type, color);
        break;
    }
    case STACK_TEXTSIZE: {
        int size = (int)stack_pop_d();
        uint8_t type = stack_pop_b();
        restore_text_size(type, size);
        break;
    }
    case STACK_TEXTLOC: {
        int x = (int)stack_pop_d();
        int y = (int)stack_pop_d();
        msg_set_location(x, y);
        break;
    }
    default:
        logf("[sys35] broken stack tag %02x\n", tag);
    }
}

void Sys35Engine::Impl::sl_get_stack_info(uint16_t* out6) {
    for (int i = 0; i < 6; i++) out6[i] = 0;
    int page_calls = 0, label_calls = 0, var_pushes = 0, label_after = 0, var_after = 0;
    size_t i = 0;
    while (i < stack.size()) {
        // frames from bottom: walk from top backwards
        break;
    }
    size_t p = stack.size();
    while (p > 0) {
        uint8_t tag = stack[p - 1];
        if (tag == STACK_NEARCALL) {
            label_calls++;
            if (!page_calls) label_after++;
            p -= 5;
        } else if (tag == STACK_FARCALL) {
            page_calls++;
            p -= 7;
        } else if (tag == STACK_VARIABLE) {
            var_pushes++;
            if (page_calls + label_calls == 0) var_after++;
            p -= 7;
        } else if (tag == STACK_TEXTCOLOR) {
            p -= 3;
        } else if (tag == STACK_TEXTSIZE) {
            p -= 6;
        } else if (tag == STACK_TEXTLOC) {
            p -= 9;
        } else {
            break;
        }
    }
    out6[0] = (uint16_t)(stack.empty() ? 0 : stack.back());
    out6[1] = (uint16_t)page_calls;
    out6[2] = (uint16_t)label_calls;
    out6[3] = (uint16_t)var_pushes;
    out6[4] = (uint16_t)label_after;
    out6[5] = (uint16_t)var_after;
}

uint8_t* Sys35Engine::Impl::sl_set_data_table(int page, int index) {
    datatbl.clear();
    datatbl_pos = 0;
    if (page < 0 || !ald_open[DR_SCO] || !ald[DR_SCO].exists(page)) return nullptr;
    uint32_t sz = 0;
    const uint8_t* p = ald[DR_SCO].data(page, &sz);
    if (!p) return nullptr;
    datatbl.assign(p, p + sz);
    if (index < 0) index = 0;
    datatbl_pos = (size_t)index;
    if (datatbl_pos > datatbl.size()) return nullptr;
    return datatbl.data() + datatbl_pos;
}

void Sys35Engine::Impl::sl_return_goto(int addr) {
    for (int guard = 0; guard < 100000; guard++) {
        uint8_t tag = stack_pop_b();
        if (quit) return;
        if (tag == STACK_FARCALL) {
            stack_drop(4);
            int page = stack_pop_w() - 1;
            sl_jmp_far2(page, addr);
            return;
        }
        if (tag == STACK_NEARCALL) {
            stack_drop(4);
            sl_jmp_near(addr);
            return;
        }
        pop_state(tag);
    }
}

// ===========================================================================
// Graphics core (8-bit indexed world)
// ===========================================================================
void Sys35Engine::Impl::init_palette() {
    static const uint32_t init_pal[256] = {
        0x000000, 0x800000, 0x008000, 0x808000, 0x000080, 0x800080, 0x008080, 0xC0C0C0,
        0xC0DCC0, 0xA6CAF0,
    };
    std::lock_guard<std::mutex> lk(gfx_mu);
    for (int i = 0; i < 256; i++) pal[i] = 0;
    for (int i = 0; i < 10; i++) pal[i] = init_pal[i];
    pal[15] = 0xFFFFFF; pal[246] = 0xFFFBF0; pal[247] = 0xA0A0A4; pal[248] = 0x808080;
    pal[249] = 0xFF0000; pal[250] = 0x00FF00; pal[251] = 0xFFFF00; pal[252] = 0x0000FF;
    pal[253] = 0xFF00FF; pal[254] = 0x00FFFF; pal[255] = 0xFFFFFF;
    pal_changed = true;
}

void Sys35Engine::Impl::reset_gfx() {
    std::lock_guard<std::mutex> lk(gfx_mu);
    world_w = 640;
    world_h = 480;
    world_depth = 8;
    view_x = view_y = 0;
    view_w = 640;
    view_h = 480;
    dib.assign((size_t)world_w * world_h, 0);
    alpha.clear();
    need_update = true;
    fade_outed = false;
    pal_changed = true;
    font_weight_bold = 1;
    font_type = 0;
    text_deco_type = 0;
    text_deco_color = 0;
    antialias = true;
    cursor_move_time = 50;
    cg_vsp_pb = -1;
    cg_fflg = 7;
    cg_brightness = 255;
    cg_cache.clear();
    cg_loaded.clear();
    regions.clear();
    region_used.clear();
}

void Sys35Engine::Impl::set_world_size(int w, int h, int depth) {
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096) return;
    std::lock_guard<std::mutex> lk(gfx_mu);
    world_w = w;
    world_h = h;
    world_depth = depth;
    dib.assign((size_t)w * h, 0);
    if (depth > 8) alpha.assign((size_t)w * h, 255);
    else alpha.clear();
    view_w = w;
    view_h = h;
    view_x = view_y = 0;
    fade_outed = false;
    pal_changed = true;
}

void Sys35Engine::Impl::set_view_area(int x, int y, int w, int h) {
    std::lock_guard<std::mutex> lk(gfx_mu);
    view_x = x; view_y = y;
    if (w > 0) view_w = w;
    if (h > 0) view_h = h;
}

bool Sys35Engine::Impl::check_param(int* x, int* y, int* w, int* h) {
    if (*x >= world_w || *y >= world_h) return false;
    if (*x < 0) { *w += *x; *x = 0; }
    if (*y < 0) { *h += *y; *y = 0; }
    if (*x + *w > world_w) *w = world_w - *x;
    if (*y + *h > world_h) *h = world_h - *y;
    if (*w <= 0 || *h <= 0) return false;
    return true;
}

bool Sys35Engine::Impl::check_param_xy(int* x, int* y) {
    if (*x >= world_w || *y >= world_h) return false;
    if (*x < 0) *x = 0;
    if (*y < 0) *y = 0;
    return true;
}

uint8_t Sys35Engine::Impl::get_pixel(int x, int y) const {
    if (x < 0 || y < 0 || x >= world_w || y >= world_h || dib.empty()) return 0;
    return dib[(size_t)y * world_w + x];
}

void Sys35Engine::Impl::put_pixel(int x, int y, uint8_t c) {
    if (x < 0 || y < 0 || x >= world_w || y >= world_h || dib.empty()) return;
    dib[(size_t)y * world_w + x] = c;
}

uint32_t Sys35Engine::Impl::get_pixel_rgb(int x, int y) {
    std::lock_guard<std::mutex> lk(gfx_mu);
    if (x < 0 || y < 0 || x >= world_w || y >= world_h || dib.empty()) return 0;
    return pal[dib[(size_t)y * world_w + x] & 255];
}

void Sys35Engine::Impl::set_palette(int no, int r, int g, int b) {
    if (no < 0 || no > 255) return;
    std::lock_guard<std::mutex> lk(gfx_mu);
    pal[no] = ((uint32_t)(r & 255) << 16) | ((uint32_t)(g & 255) << 8) | (uint32_t)(b & 255);
    pal_changed = true;
}

void Sys35Engine::Impl::set_palettes(const uint32_t* src, int dst, int cnt) {
    std::lock_guard<std::mutex> lk(gfx_mu);
    for (int i = 0; i < cnt; i++) {
        int d = dst + i;
        if (d >= 0 && d < 256) pal[d] = src[i] & 0xffffff;
    }
    pal_changed = true;
}

void Sys35Engine::Impl::gfx_fill_rect(int x, int y, int w, int h, uint8_t c) {
    if (!check_param(&x, &y, &w, &h)) return;
    for (int yy = y; yy < y + h; yy++) {
        if (yy < 0 || yy >= world_h) continue;
        uint8_t* row = dib.data() + (size_t)yy * world_w;
        memset(row + x, c, (size_t)w);
    }
}

void Sys35Engine::Impl::gfx_draw_rect(int x, int y, int w, int h, uint8_t c) {
    if (!check_param(&x, &y, &w, &h)) return;
    for (int xx = x; xx < x + w; xx++) { put_pixel(xx, y, c); put_pixel(xx, y + h - 1, c); }
    for (int yy = y; yy < y + h; yy++) { put_pixel(x, yy, c); put_pixel(x + w - 1, yy, c); }
}

void Sys35Engine::Impl::gfx_draw_line(int x0, int y0, int x1, int y1, uint8_t c) {
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (int guard = 0; guard < 100000; guard++) {
        put_pixel(x0, y0, c);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

void Sys35Engine::Impl::gfx_copy_area(int sx, int sy, int w, int h, int dx, int dy) {
    if (sx == dx && sy == dy) return;
    int sw = w, sh = h;
    if (!check_param(&sx, &sy, &w, &h)) return;
    (void)sw; (void)sh;
    int dw = w, dh = h;
    // note: reference clips source and destination with same w/h (ags_check_param twice)
    if (!check_param(&dx, &dy, &dw, &dh)) return;
    int cw = std::min(w, dw), ch = std::min(h, dh);
    std::vector<uint8_t> tmp((size_t)cw * ch);
    for (int yy = 0; yy < ch; yy++) memcpy(&tmp[(size_t)yy * cw], dib.data() + (size_t)(sy + yy) * world_w + sx, (size_t)cw);
    for (int yy = 0; yy < ch; yy++) memcpy(dib.data() + (size_t)(dy + yy) * world_w + dx, &tmp[(size_t)yy * cw], (size_t)cw);
}

void Sys35Engine::Impl::gfx_copy_area_sp(int sx, int sy, int w, int h, int dx, int dy, int sp) {
    int sw = w, sh = h;
    if (!check_param(&sx, &sy, &w, &h)) return;
    (void)sw; (void)sh;
    int dw = w, dh = h;
    if (!check_param(&dx, &dy, &dw, &dh)) return;
    int cw = std::min(w, dw), ch = std::min(h, dh);
    uint8_t spb = (uint8_t)sp;
    std::vector<uint8_t> tmp((size_t)cw * ch);
    for (int yy = 0; yy < ch; yy++) memcpy(&tmp[(size_t)yy * cw], dib.data() + (size_t)(sy + yy) * world_w + sx, (size_t)cw);
    for (int yy = 0; yy < ch; yy++)
        for (int xx = 0; xx < cw; xx++)
            if (tmp[(size_t)yy * cw + xx] != spb) dib[(size_t)(dy + yy) * world_w + dx + xx] = tmp[(size_t)yy * cw + xx];
}

void Sys35Engine::Impl::gfx_scaled_copy(int sx, int sy, int sw, int sh, int dx, int dy, int dw, int dh, int mirror) {
    if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
    // clip destination
    int ddx = dx, ddy = dy, ddw = dw, ddh = dh;
    if (!check_param(&ddx, &ddy, &ddw, &ddh)) return;
    std::vector<uint8_t> tmp((size_t)ddw * ddh);
    for (int yy = 0; yy < ddh; yy++) {
        int syy = sy + (int)((long long)(ddy - dy + yy) * sh / dh);
        for (int xx = 0; xx < ddw; xx++) {
            int sxx = sx + (int)((long long)(ddx - dx + xx) * sw / dw);
            tmp[(size_t)yy * ddw + xx] = get_pixel(sxx, syy);
        }
    }
    for (int yy = 0; yy < ddh; yy++) memcpy(dib.data() + (size_t)(ddy + yy) * world_w + ddx, &tmp[(size_t)yy * ddw], (size_t)ddw);
    if (mirror) {
        // flip within destination rect
        if (mirror & 1) {
            for (int yy = 0; yy < ddh / 2; yy++)
                for (int xx = 0; xx < ddw; xx++) std::swap(dib[(size_t)(ddy + yy) * world_w + ddx + xx], dib[(size_t)(ddy + ddh - 1 - yy) * world_w + ddx + xx]);
        }
        if (mirror & 2) {
            for (int yy = 0; yy < ddh; yy++)
                for (int xx = 0; xx < ddw / 2; xx++) std::swap(dib[(size_t)(ddy + yy) * world_w + ddx + xx], dib[(size_t)(ddy + yy) * world_w + ddx + ddw - 1 - xx]);
        }
    }
}

void Sys35Engine::Impl::gfx_wrap_color(int x, int y, int w, int h, uint8_t c, int rate) {
    if (world_depth == 8 || rate <= 0) return;
    if (!check_param(&x, &y, &w, &h)) return;
    // approximate: blend palette index toward c proportionally (only meaningful for 16/24 bit worlds)
    uint8_t r = (uint8_t)((pal[c] >> 16) & 255), g = (uint8_t)((pal[c] >> 8) & 255), b = (uint8_t)(pal[c] & 255);
    int lr = (r * rate) / 255, lg = (g * rate) / 255, lb = (b * rate) / 255;
    for (int yy = y; yy < y + h; yy++) {
        for (int xx = x; xx < x + w; xx++) {
            uint8_t old = dib[(size_t)yy * world_w + xx];
            int orr = (pal[old] >> 16) & 255, og = (pal[old] >> 8) & 255, ob = pal[old] & 255;
            int nr = (orr * (255 - rate) + lr * 255) / 255, ng = (og * (255 - rate) + lg * 255) / 255, nb = (ob * (255 - rate) + lb * 255) / 255;
            int best = 0, bd = 1 << 30;
            for (int i = 0; i < 256; i++) {
                int dr = nr - (int)((pal[i] >> 16) & 255), dg = ng - (int)((pal[i] >> 8) & 255), db = nb - (int)(pal[i] & 255);
                int d = dr * dr * 30 + dg * dg * 59 + db * db * 11;
                if (d < bd) { bd = d; best = i; }
            }
            dib[(size_t)yy * world_w + xx] = (uint8_t)best;
        }
    }
}

void Sys35Engine::Impl::gfx_change_color_area(int sx, int sy, int w, int h, int dst, int src, int cnt) {
    if (world_depth != 8) return;
    if (!check_param(&sx, &sy, &w, &h)) return;
    int src_last = src + cnt, dif = dst - src;
    for (int yy = sy; yy < sy + h; yy++) {
        uint8_t* p = dib.data() + (size_t)yy * world_w + sx;
        for (int xx = 0; xx < w; xx++, p++)
            if (*p >= src && *p < src_last) *p = (uint8_t)(*p + dif);
    }
}

int Sys35Engine::Impl::gfx_flood_fill(int x, int y, uint8_t c) {
    if (!check_param_xy(&x, &y)) return -1;
    uint8_t old = get_pixel(x, y);
    if (old == c) return -1;
    std::vector<std::pair<int, int>> stk;
    stk.emplace_back(x, y);
    int minx = x, maxx = x, miny = y, maxy = y;
    while (!stk.empty()) {
        auto [px, py] = stk.back();
        stk.pop_back();
        if (px < 0 || py < 0 || px >= world_w || py >= world_h) continue;
        if (dib[(size_t)py * world_w + px] != old) continue;
        dib[(size_t)py * world_w + px] = c;
        minx = std::min(minx, px); maxx = std::max(maxx, px);
        miny = std::min(miny, py); maxy = std::max(maxy, py);
        stk.emplace_back(px + 1, py); stk.emplace_back(px - 1, py);
        stk.emplace_back(px, py + 1); stk.emplace_back(px, py - 1);
        if (stk.size() > 4000000) break;
    }
    return ((maxy - miny) * world_w + (maxx - minx));
}

int Sys35Engine::Impl::save_region(int x, int y, int w, int h) {
    if (!check_param(&x, &y, &w, &h)) return -1;
    Region r;
    r.w = w; r.h = h;
    r.data.resize((size_t)w * h);
    for (int yy = 0; yy < h; yy++) memcpy(&r.data[(size_t)yy * w], dib.data() + (size_t)(y + yy) * world_w + x, (size_t)w);
    int id = -1;
    for (int i = 0; i < (int)region_used.size(); i++) if (!region_used[i]) { id = i; break; }
    if (id < 0) { id = (int)regions.size(); regions.push_back({}); region_used.push_back(1); }
    regions[id] = std::move(r);
    region_used[id] = 1;
    return id;
}

void Sys35Engine::Impl::put_region(int id, int x, int y) {
    if (id < 0 || id >= (int)regions.size() || !region_used[id]) return;
    if (!check_param_xy(&x, &y)) return;
    Region& r = regions[id];
    for (int yy = 0; yy < r.h; yy++) {
        int dy = y + yy;
        if (dy < 0 || dy >= world_h) continue;
        for (int xx = 0; xx < r.w; xx++) {
            int dx = x + xx;
            if (dx < 0 || dx >= world_w) continue;
            dib[(size_t)dy * world_w + dx] = r.data[(size_t)yy * r.w + xx];
        }
    }
}

void Sys35Engine::Impl::restore_region(int id, int x, int y, bool destroy) {
    put_region(id, x, y);
    if (destroy) del_region(id);
}

void Sys35Engine::Impl::del_region(int id) {
    if (id < 0 || id >= (int)region_used.size()) return;
    region_used[id] = 0;
    regions[id].data.clear();
}

// ===========================================================================
// Text rendering
// ===========================================================================
std::string Sys35Engine::Impl::to_utf8_text(const std::string& raw) const {
    if (raw.empty()) return raw;
    bool ok = false;
    // Explicit user setting (vgemu_config.json text.encoding > env VGEMU_TEXT_ENCODING) takes
    // priority over every auto-detection heuristic; decoding is strict (no replacement chars,
    // no silent fallback to another encoding on success).
    if (game_cfg.text.has_encoding) {
        std::string out, derr;
        vgemu::TextEncoding used = vgemu::TextEncoding::Unknown;
        if (vgemu::game_config_decode_text(game_cfg, (const uint8_t*)raw.data(), raw.size(), out, &used, &derr)) {
            const_cast<Impl*>(this)->cfg_text_decodes++;
            return out;
        }
        // 显式编码严格失败：不回退 UTF-8/CP932/GBK 启发式或原文，返回空串（该条不显示），计数诊断。
        const_cast<Impl*>(this)->cfg_text_fallbacks++;
        return std::string();
    }
    if (is_valid_utf8(raw)) return raw;
    std::string u = cp932_to_utf8(raw, &ok);
    if (ok) return u;
    u = gbk_to_utf8(raw, &ok);
    if (ok) return u;
    // last resort: keep as-is
    return raw;
}

int Sys35Engine::Impl::text_width(const std::string& utf8, int size) const {
    int w = 0;
    for (uint32_t cp : utf8_codepoints(utf8)) {
        if (cp == '\n' || cp == '\r') continue;
        w += (cp < 0x80) ? std::max(1, size / 2) : size;
    }
    return w;
}

// Draw UTF-8 text using the platform glyph rasterizer at palette index `col`.
int Sys35Engine::Impl::draw_string(int x, int y, const std::string& in_text, int col, int size,
                                   int* out_x, int* out_y, int* out_w, int* out_h) {
    int cx = x, cy = y;
    int start_x = x, start_y = y;
    int max_h = 0;
    if (size <= 0) size = 16;
    std::string text = to_utf8_text(in_text);
    uint8_t color = (uint8_t)col;
    bool aa = antialias;
    for (uint32_t cp : utf8_codepoints(text)) {
        if (cp == '\r') continue;
        int adv = (cp < 0x80) ? std::max(1, size / 2) : size;
        if (cp == '\t') { cx += adv * 4; continue; }
        SoftGlyph gl;
        bool have = false;
        if (o->glyph_raster_) have = o->glyph_raster_(cp, size, gl) && gl.width > 0 && gl.height > 0;
        if (have) {
            int gx = cx;
            for (int yy = 0; yy < gl.height; yy++) {
                int dy = cy + yy;
                if (dy < 0 || dy >= world_h) continue;
                for (int xx = 0; xx < gl.width; xx++) {
                    uint8_t a = gl.alpha[(size_t)yy * gl.width + xx];
                    if (a == 0) continue;
                    int dx = gx + xx;
                    if (dx < 0 || dx >= world_w) continue;
                    if (!aa || a >= 128) dib[(size_t)dy * world_w + dx] = color;
                    else if (a >= 48) {
                        // crude 8bpp blend: replace only where background is darker palette? keep simple: draw mid-alpha too
                        dib[(size_t)dy * world_w + dx] = color;
                    }
                }
            }
            if (gl.height > max_h) max_h = gl.height;
        } else {
            max_h = std::max(max_h, size);
        }
        cx += adv;
    }
    int tw = cx - start_x;
    int th = max_h > 0 ? max_h : size;
    if (out_x) *out_x = start_x;
    if (out_y) *out_y = start_y;
    if (out_w) *out_w = tw;
    if (out_h) *out_h = th;
    return tw;
}

// ===========================================================================
// CG loading / display
// ===========================================================================
int Sys35Engine::Impl::set_display_loc(const Sys35Cg& cg, int* px, int* py) {
    enum { POLICY_NOMOVE = 0, ABS_GC = 1, ABS_JC = 2, REL_GC = 3, REL_JC = 4 };
    switch (loc_policy) {
    case ABS_GC: case ABS_JC: *px = loc_x; *py = loc_y; break;
    case REL_GC: case REL_JC: *px = cg.x + loc_x; *py = cg.y + loc_y; break;
    default: *px = cg.x; *py = cg.y; break;
    }
    return 0;
}

void Sys35Engine::Impl::cg_clear_display_loc() {
    if ((loc_policy == 1 || loc_policy == 3) && (loc_policy0 == 2 || loc_policy0 == 4)) {
        loc_policy = loc_policy0;
        loc_x = loc_x0; loc_y = loc_y0;
        loc_policy0 = 0;
    } else if (loc_policy == 1 || loc_policy == 3) {
        loc_policy = 0;
    }
}

Sys35Cg* Sys35Engine::Impl::cg_loader(int no) {
    if (no < 0 || no > 65535) return nullptr;
    if (no >= (int)cg_loaded.size()) { cg_loaded.resize((size_t)no + 1, 0); cg_cache.resize((size_t)no + 1); }
    if (cg_loaded[no]) return cg_cache[no].get();
    if (!ald_open[DR_CG] || !ald[DR_CG].exists(no)) { cg_fail++; return nullptr; }
    uint32_t sz = 0;
    const uint8_t* p = ald[DR_CG].data(no, &sz);
    if (!p) { cg_fail++; return nullptr; }
    auto cg = std::make_unique<Sys35Cg>();
    if (!sys35_decode_cg(p, sz, *cg)) {
        cg_fail++;
        logf("[sys35] CG #%d decode failed (%u bytes, fmt=%d)\n", no, sz, cg->fmt);
        return nullptr;
    }
    cg_loaded[no] = 1;
    cg_cache[no] = std::move(cg);
    return cg_cache[no].get();
}

void Sys35Engine::Impl::draw_cg(Sys35Cg& cg, int dx, int dy, int sprite_color, bool alpha_blend) {
    std::lock_guard<std::mutex> lk(gfx_mu);
    if (cg.kind == Sys35Cg::Indexed) {
        for (int yy = 0; yy < cg.h; yy++) {
            int dyy = dy + yy;
            if (dyy < 0 || dyy >= world_h) continue;
            for (int xx = 0; xx < cg.w; xx++) {
                uint8_t px = cg.pic[(size_t)yy * cg.w + xx];
                if (sprite_color != -1 && (int)px == (sprite_color & 0xff)) continue;
                if (cg.has_alpha() && alpha_blend) {
                    uint8_t a = cg.alpha[(size_t)yy * cg.w + xx];
                    if (a < 128) continue;
                }
                int dxx = dx + xx;
                if (dxx < 0 || dxx >= world_w) continue;
                dib[(size_t)dyy * world_w + dxx] = px;
            }
        }
    } else {
        // true-color CG onto indexed world: nearest palette color
        for (int yy = 0; yy < cg.h; yy++) {
            int dyy = dy + yy;
            if (dyy < 0 || dyy >= world_h) continue;
            for (int xx = 0; xx < cg.w; xx++) {
                int dxx = dx + xx;
                if (dxx < 0 || dxx >= world_w) continue;
                int r, g, b;
                if (cg.kind == Sys35Cg::RGB565) {
                    uint16_t v = (uint16_t)(cg.pic[((size_t)yy * cg.w + xx) * 2] | (cg.pic[((size_t)yy * cg.w + xx) * 2 + 1] << 8));
                    r = ((v >> 11) & 31) * 255 / 31; g = ((v >> 5) & 63) * 255 / 63; b = (v & 31) * 255 / 31;
                } else {
                    r = cg.pic[((size_t)yy * cg.w + xx) * 3 + 0];
                    g = cg.pic[((size_t)yy * cg.w + xx) * 3 + 1];
                    b = cg.pic[((size_t)yy * cg.w + xx) * 3 + 2];
                }
                int best = 0, bd = 1 << 30;
                for (int i = 0; i < 256; i++) {
                    int dr = r - (int)((pal[i] >> 16) & 255), dg = g - (int)((pal[i] >> 8) & 255), db = b - (int)(pal[i] & 255);
                    int d = dr * dr * 30 + dg * dg * 59 + db * db * 11;
                    if (d < bd) { bd = d; best = i; }
                }
                dib[(size_t)dyy * world_w + dxx] = (uint8_t)best;
            }
        }
    }
}

void Sys35Engine::Impl::cg_load(int no, int flg) {
    Sys35Cg* cgp = cg_loader(no);
    if (!cgp) { logf("[sys35] cg_load(%d) failed\n", no); return; }
    Sys35Cg& cg = *cgp;
    cg_loads++;
    last_cg_w = cg.w; last_cg_h = cg.h;
    int bank = cg_vsp_pb;
    if ((cg_fflg & 1) && cg.fmt == 1) {  // VSP
        bank = (cg_vsp_pb == -1) ? cg.vsp_bank : cg_vsp_pb;
        for (size_t i = 0; i < cg.pic.size(); i++) cg.pic[i] = (uint8_t)((cg.pic[i] & 0x0f) | (bank << 4));
        if (bank != 0) {
            for (int i = 0; i < 16; i++) {
                int di = bank * 16 + i;
                if (di < 256) cg.pal[di] = cg.pal[i];
            }
        }
        if (flg != -1) flg |= (bank << 4);
    }
    if (cg_fflg & 4) {  // LOAD_PALETTE
        if (cg.fmt == 1) {
            if (bank >= 0 && bank < 16) set_palettes(cg.pal.data(), bank << 4, 16);
        } else if (cg.fmt == 2) {
            // PMS8 bank flags
            if (cg.pms_bank & 1) set_palettes(cg.pal.data() + 10, 10, 6);
            if (cg.pms_bank & (1 << 15)) set_palettes(cg.pal.data() + 240, 240, 6);
            for (int i = 1; i < 15; i++) if (cg.pms_bank & (1 << i)) set_palettes(cg.pal.data() + i * 16, i * 16, 16);
        } else if (cg.fmt == 4) {  // BMP8
            set_palettes(cg.pal.data() + 10, 10, 236);
        }
    }
    if (cg_fflg & 1) {
        int px = cg.x, py = cg.y;
        set_display_loc(cg, &px, &py);
        draw_cg(cg, px, py, flg, flg != -1);
    }
    cg_clear_display_loc();
}

void Sys35Engine::Impl::cg_get_info(int no, int* x, int* y, int* w, int* h) {
    Sys35Cg* cgp = cg_loader(no);
    if (!cgp) { *x = *y = *w = *h = 0; return; }
    int px = cgp->x, py = cgp->y;
    set_display_loc(*cgp, &px, &py);
    *x = px; *y = py; *w = cgp->w; *h = cgp->h;
}

// ===========================================================================
// Message window
// ===========================================================================
void Sys35Engine::Impl::init_msg() {
    msg = MsgState();
    for (int i = 0; i < 8; i++) {
        msg.wininfo[i].x = 100; msg.wininfo[i].y = 300; msg.wininfo[i].width = 400; msg.wininfo[i].height = 90;
        msg.wininfo[i].save = false; msg.wininfo[i].savedimg = -1;
    }
    msg.winno = 1;
    msg.wininfo[1].save = true;
    msg_cur_x = 0; msg_cur_y = 0;
    nextline_after_break = false;
    msg_frame_type = 0; msg_frame_dot = 0;
}

void Sys35Engine::Impl::draw_line_frame_msg(WinInfo& i) {
    uint8_t fc = (uint8_t)msg.frame_color, bc = (uint8_t)msg.bg_color;
    gfx_draw_rect(i.x - 8, i.y - 8, i.width + 16, i.height + 16, fc);
    gfx_draw_rect(i.x - 7, i.y - 7, i.width + 14, i.height + 14, fc);
    gfx_draw_rect(i.x - 6, i.y - 6, i.width + 12, i.height + 12, fc);
    gfx_draw_rect(i.x - 5, i.y - 5, i.width + 10, i.height + 10, bc);
    gfx_draw_rect(i.x - 4, i.y - 4, i.width + 8, i.height + 8, bc);
    gfx_draw_rect(i.x - 3, i.y - 3, i.width + 6, i.height + 6, fc);
    gfx_draw_rect(i.x - 2, i.y - 2, i.width + 4, i.height + 4, bc);
    gfx_draw_rect(i.x - 1, i.y - 1, i.width + 2, i.height + 2, bc);
}

void Sys35Engine::Impl::msg_set_location(int x, int y) {
    msg_cur_x = x; msg_cur_y = y;
    nextline_after_break = false;
}

void Sys35Engine::Impl::msg_get_location(int* x, int* y) { *x = msg_cur_x; *y = msg_cur_y; }

void Sys35Engine::Impl::msg_hit_any_key_prompt() {
    WinInfo& w = msg.wininfo[msg.winno & 7];
    int x = w.x + w.width - msg.font_size;
    int y = w.y + w.height - msg.font_size;
    draw_string(x, y, "\xE2\x96\xBC", msg.hitany_color, msg.font_size);
}

void Sys35Engine::Impl::msg_put_message(const std::string& m) {
    if (nextline_after_break) {
        hit_any_key();
        msg_next_page(true);
    }
    std::string disp = m;
    if (encoding == 0) disp = to_utf8_text(m);
    if (msg.mg_getstring) {
        if (svar_length(msg.mg_cur) == 0) svar_set(msg.mg_cur, m);
        else svar_append(msg.mg_cur, m);
    }
    texts++;
    last_text = disp;
    logf("[sys35] msg %03d:%05x %s\n", sl_page, sl_index, disp.c_str());
    if (!msg.mg_dspmsg) return;
    int drawn_w = 0;
    int w = draw_string(msg_cur_x, msg_cur_y, disp, msg.font_color, msg.font_size, nullptr, nullptr, &drawn_w, nullptr);
    msg_cur_x += w;
}

void Sys35Engine::Impl::msg_next_line() {
    if (msg.mg_getstring) {
        if (msg.mg_policyR != 1) msg.mg_cur++;
        return;
    }
    WinInfo& w = msg.wininfo[msg.winno & 7];
    msg_cur_x = w.x;
    msg_cur_y += msg.font_size + msg.line_increment;
    if (msg_cur_y + msg.font_size > w.y + w.height) nextline_after_break = true;
}

void Sys35Engine::Impl::msg_next_page(bool innerclear) {
    WinInfo& w = msg.wininfo[msg.winno & 7];
    if (innerclear) {
        if (msg.bg_transparent == 255) {
            gfx_fill_rect(w.x, w.y, w.width, w.height, (uint8_t)msg.bg_color);
        } else {
            if (w.savedimg >= 0) {
                if (msg_frame_type != 1) put_region(w.savedimg, w.x, w.y);
                else put_region(w.savedimg, w.x - 8, w.y - 8);
            }
            gfx_wrap_color(w.x, w.y, w.width, w.height, (uint8_t)msg.bg_color, msg.bg_transparent);
        }
    }
    if (msg_frame_type == 1) draw_line_frame_msg(w);
    msg_cur_x = w.x;
    msg_cur_y = w.y + msg.line_increment;
    if (nextline_after_break && msg.mg_getstring) {
        if (msg.mg_policyA == 0) msg.mg_cur = msg.mg_start;
        else if (msg.mg_policyA == 1) { msg.mg_cur++; svar_set(msg.mg_cur, ""); }
        else if (msg.mg_policyA == 2) { svar_set(msg.mg_cur, ""); msg.mg_cur++; }
    }
    nextline_after_break = false;
}

void Sys35Engine::Impl::msg_open_window(int W, int C1, int C2, int N, int M) {
    (void)C1; (void)C2;
    WinInfo& w = msg.wininfo[msg.winno & 7];
    msg_frame_type = W;
    switch (W) {
    case 0:  // EMPTY
        if (M == 0) {
            if (w.savedimg >= 0) del_region(w.savedimg);
            w.savedimg = w.save ? save_region(w.x, w.y, w.width, w.height) : -1;
        } else if (w.savedimg >= 0) put_region(w.savedimg, w.x, w.y);
        msg_frame_dot = 0;
        break;
    case 1:  // LINE
        if (M == 0) {
            if (w.savedimg >= 0) del_region(w.savedimg);
            w.savedimg = w.save ? save_region(w.x - 8, w.y - 8, w.width + 16, w.height + 16) : -1;
        } else if (w.savedimg >= 0) put_region(w.savedimg, w.x - 8, w.y - 8);
        msg_frame_dot = 8;
        break;
    case 2:  // CG
        msg_frame_dot = M;
        break;
    default:
        break;
    }
    if (M == 0) msg_next_page(N == 0);
}

void Sys35Engine::Impl::sys_add_msg(const std::string& s) {
    if (sel.in_setting) {
        if (!sel.elm.empty()) sel.elm.back() += s;
        return;
    }
    if (sact && sact->active) {
        sact->msgbuf_add(s);
        return;
    }
    if (!is_msg_out) { logf("[sys35] msg(suppressed) %s\n", s.c_str()); return; }
    msg_put_message(s);
}

std::string Sys35Engine::Impl::format_number_str(int n, int width, bool zenkaku) const {
    char buf[256];
    if (width > 0) snprintf(buf, sizeof(buf), "%*d", width, n);
    else snprintf(buf, sizeof(buf), "%d", n);
    std::string s = buf;
    if (!zenkaku) return s;
    // full-width digits (UTF-8)
    std::string out;
    for (char c : s) {
        if (c >= '0' && c <= '9') { out += (char)(0xEF); out += (char)(0xBC); out += (char)(0x90 + (c - '0')); }
        else if (c == ' ') out += "\xE3\x80\x80";
        else out.push_back(c);
    }
    return out;
}

// ===========================================================================
// Selection
// ===========================================================================
void Sys35Engine::Impl::init_sel() {
    sel = SelState();
    for (int i = 0; i < 8; i++) {
        sel.wininfo[i].x = 450; sel.wininfo[i].y = 100; sel.wininfo[i].width = 150; sel.wininfo[i].height = 100;
        sel.wininfo[i].save = false; sel.wininfo[i].savedimg = -1;
    }
    sel.winno = 1;
    sel.wininfo[1].save = true;
}

void Sys35Engine::Impl::sel_add_element(const std::string& s) {
    if (!sel.elm.empty()) sel.elm.back() += s;
}

void Sys35Engine::Impl::sel_add_ret_value(int val) {
    sel.elm.push_back(std::string());
    sel.elmv.push_back(val);
}

void Sys35Engine::Impl::sel_fix_element() {
    if (sel.elm.empty()) return;
    int len = svar_length(0);
    (void)len;
    // approximate display width in full-width units
    int w = text_width(sel.elm.back(), sel.font_size) / std::max(1, sel.font_size);
    sel.max_elem_len = std::max(sel.max_elem_len, std::max(1, w / 2));
    (void)msg_cur_x;
}

void Sys35Engine::Impl::sel_reduce(int no) {
    if ((int)sel.elm.size() > no && no >= 0) {
        sel.elm.resize(no);
        sel.elmv.resize(no);
    }
}

void Sys35Engine::Impl::sel_set_callback(int type, int page, int addr) {
    if (type == 1) { sel.cb_select_page = page; sel.cb_select_addr = addr; }
    else { sel.cb_cancel_page = page; sel.cb_cancel_addr = addr; }
}

void Sys35Engine::Impl::sel_goto(int no, int flag) {
    if (no < 1 || no > (int)sel.elmv.size()) return;
    sl_jmp_near(sel.elmv[no - 1]);
    if (flag) { sel.in_setting = false; sel.elm.clear(); sel.elmv.clear(); sel.max_elem_len = 0; }
}

void Sys35Engine::Impl::sel_returengoto(int no, int flag) {
    if (no < 1 || no > (int)sel.elmv.size()) return;
    sl_return_goto(sel.elmv[no - 1]);
    if (flag) { sel.in_setting = false; sel.elm.clear(); sel.elmv.clear(); sel.max_elem_len = 0; }
}

// selection window drawing helpers
struct SelGeom { int x, y, w, h, elem_w, elem_h, n; };

void Sys35Engine::Impl::sel_draw_element(int idx, bool enclosed) {
    // handled inline in sel_select via saved snapshot
    (void)idx; (void)enclosed;
}

void Sys35Engine::Impl::sel_select() {
    int n = (int)sel.elm.size();
    WinInfo& wi = sel.wininfo[sel.winno & 7];
    int elem_h = sel.font_size + 2;
    int rw = 4 + (sel.resize_w ? sel.font_size * sel.max_elem_len : wi.width);
    int rw_elems = 2 + (sel.resize_w ? sel.font_size * sel.max_elem_len : wi.width);
    int rh = 2 + (sel.resize_h ? elem_h * n : std::max(elem_h * n, wi.height));
    int rx = wi.x, ry = wi.y;
    // draw window
    if (sel.bg_transparent == 255) gfx_fill_rect(rx, ry, rw, rh, (uint8_t)sel.bg_color);
    else gfx_wrap_color(rx, ry, rw, rh, (uint8_t)sel.bg_color, sel.bg_transparent);
    if (sel.frame_type == 1) {
        uint8_t fc = (uint8_t)sel.frame_color, bc = (uint8_t)sel.bg_color;
        gfx_draw_rect(rx - 8, ry - 8, rw + 16, rh + 16, fc);
        gfx_draw_rect(rx - 7, ry - 7, rw + 14, rh + 14, fc);
        gfx_draw_rect(rx - 6, ry - 6, rw + 12, rh + 12, fc);
        gfx_draw_rect(rx - 5, ry - 5, rw + 10, rh + 10, bc);
        gfx_draw_rect(rx - 4, ry - 4, rw + 8, rh + 8, bc);
        gfx_draw_rect(rx - 3, ry - 3, rw + 6, rh + 6, fc);
        gfx_draw_rect(rx - 2, ry - 2, rw + 4, rh + 4, bc);
        gfx_draw_rect(rx - 1, ry - 1, rw + 2, rh + 2, bc);
    }
    for (int i = 0; i < n; i++) {
        logf("[sys35] sel[%d] %s\n", i + 1, sel.elm[i].c_str());
        draw_string(rx + 2, ry + i * elem_h + 2, sel.elm[i], sel.font_color, sel.font_size);
    }
    waits++;
    int chosen = -1;
    if (auto_click_on()) {
        sleep_ms(20);
        chosen = (sel.default_element >= 1 && sel.default_element <= n) ? sel.default_element - 1 : 0;
    } else {
        // interactive loop: keyboard or pointer
        int cur = -1, prev_key = 0;
        while (!quit) {
            int key = keywait(25, KEYWAIT_CANCELABLE);
            if (key & SYS35KEY_SPC) { cur = -1; break; }
            if (!key && prev_key == SYS35KEY_RET && cur != -1) break;
            prev_key = key;
            if (key & 0xF) {
#if 0
                if (key & 1) ...
#endif
                // use up/down only for simplicity
                if (key & SYS35KEY_DOWN) cur = (cur < 0) ? 0 : std::min(n - 1, cur + 1);
                else if (key & SYS35KEY_UP) cur = (cur < 0) ? 0 : std::max(0, cur - 1);
                if (cur >= 0) {
                    // enclose highlight
                    if (sel.enclose_type == 0) {
                        gfx_draw_rect(rx, ry + cur * elem_h, rw_elems, elem_h, (uint8_t)sel.frame_color);
                        gfx_draw_rect(rx + 1, ry + cur * elem_h + 1, rw_elems, elem_h, (uint8_t)sel.frame_color);
                    } else if (sel.enclose_type == 1) {
                        gfx_draw_rect(rx, ry + cur * elem_h, rw_elems, elem_h, 255);
                    } else if (sel.enclose_type == 2) {
                        gfx_fill_rect(rx, ry + cur * elem_h, rw_elems, elem_h, (uint8_t)sel.font_color);
                        draw_string(rx + 2, ry + cur * elem_h + 2, sel.elm[cur], sel.bg_color, sel.font_size);
                    }
                }
            } else {
                int mx = mouse_x, my = mouse_y;
                if (my >= ry && my < ry + n * elem_h && mx >= rx && mx < rx + rw_elems) {
                    cur = (my - ry) / elem_h;
                    if (cur >= 0 && cur < n) {
                        if (sel.enclose_type == 0) {
                            gfx_draw_rect(rx, ry + cur * elem_h, rw_elems, elem_h, (uint8_t)sel.frame_color);
                            gfx_draw_rect(rx + 1, ry + cur * elem_h + 1, rw_elems, elem_h, (uint8_t)sel.frame_color);
                        } else if (sel.enclose_type == 1) {
                            gfx_draw_rect(rx, ry + cur * elem_h, rw_elems, elem_h, 255);
                        } else if (sel.enclose_type == 2) {
                            gfx_fill_rect(rx, ry + cur * elem_h, rw_elems, elem_h, (uint8_t)sel.font_color);
                            draw_string(rx + 2, ry + cur * elem_h + 2, sel.elm[cur], sel.bg_color, sel.font_size);
                        }
                    }
                }
            }
            sleep_ms(10);
        }
        chosen = cur;
    }
    int target = (chosen >= 0 && chosen < n) ? sel.elmv[chosen] : -1;
    int cb_sel_page = sel.cb_select_page, cb_sel_addr = sel.cb_select_addr;
    int cb_can_page = sel.cb_cancel_page, cb_can_addr = sel.cb_cancel_addr;
    sel.elm.clear();
    sel.elmv.clear();
    sel.max_elem_len = 0;
    sel.in_setting = false;
    if (sel.clear_msg) msg_next_page(true);
    if (target >= 0) {
        sl_jmp_near(target);
        if (cb_sel_page != 0) sl_call_far2(cb_sel_page - 1, cb_sel_addr);
        sel.last_selected = chosen + 1;
    } else {
        sl_jmp_near(sl_index);
        if (cb_can_page != 0) sl_call_far2(cb_can_page - 1, cb_can_addr);
        sel.last_selected = 0;
    }
    logf("[sys35] select done -> %d\n", chosen >= 0 ? chosen + 1 : 0);
}

// ===========================================================================
// Input helpers (called from VM thread)
// ===========================================================================
void Sys35Engine::Impl::sleep_ms(int ms) {
    if (ms < 0) ms = 0;
    if (ms == 0) { std::this_thread::yield(); return; }
    std::unique_lock<std::mutex> lk(in_mu);
    in_cv.wait_for(lk, std::chrono::milliseconds(ms), [&] { return quit.load(); });
}

void Sys35Engine::Impl::push_key_bits(int bits) {
    std::lock_guard<std::mutex> lk(in_mu);
    key_latch |= bits;
    in_cv.notify_all();
}

void Sys35Engine::Impl::set_key_bits(int bits, bool down) {
    std::lock_guard<std::mutex> lk(in_mu);
    if (down) { key_down |= bits; key_latch |= bits; }
    else key_down &= ~bits;
    in_cv.notify_all();
}

int Sys35Engine::Impl::get_input_info() {
    std::lock_guard<std::mutex> lk(in_mu);
    return key_down & 0xff;
}

int Sys35Engine::Impl::get_key_info() {
    std::lock_guard<std::mutex> lk(in_mu);
    return key_down & 0xff;
}

int Sys35Engine::Impl::get_mouse_info(int* x, int* y, bool dibgeo) {
    std::lock_guard<std::mutex> lk(in_mu);
    if (x) *x = mouse_x + (dibgeo ? view_x : 0);
    if (y) *y = mouse_y + (dibgeo ? view_y : 0);
    int m = 0;
    if (key_down & SYS35KEY_RET) m |= SYS35KEY_RET;
    if (key_down & SYS35KEY_SPC) m |= SYS35KEY_SPC;
    return m;
}

int Sys35Engine::Impl::keywait(int msec, unsigned flags) {
    if (quit) return 0;
    if (auto_click_on()) {
        // Autoplay emulates a periodic click: alternate press/release so that polling
        // loops ("wait for press", "wait for release", "wait until timeout") all make progress.
        long long n = auto_tick++;
        if (msec < 2000) sleep_ms(std::min(std::max(msec, 4), 12));
        else sleep_ms(6);
        if (n & 1) return 0;
        if (flags & KEYWAIT_CANCELABLE) return SYS35KEY_RET;
        if (msec >= 600000 || msec < 0) return SYS35KEY_RET;
        return 0;
    }
    std::unique_lock<std::mutex> lk(in_mu);
    auto ready = [&] { return quit.load() || key_down != 0 || key_latch != 0; };
    if (msec >= 600000 || msec < 0) in_cv.wait(lk, ready);
    else in_cv.wait_for(lk, std::chrono::milliseconds(msec), ready);
    if (quit) return 0;
    int k = (key_down | key_latch) & 0xff;
    key_latch = 0;
    return k;
}

void Sys35Engine::Impl::hit_any_key() {
    msg_hit_any_key_prompt();
    if (auto_click_on()) { sleep_ms(8); return; }
    int key = 0;
    const int ignore_mask = 0xffffffff;
    const int release_mask = SYS35KEY_RET;
    while (!quit && !(key & ignore_mask)) key = keywait(100, KEYWAIT_CANCELABLE | KEYWAIT_SKIPPABLE);
    while (!quit && (key & release_mask)) key = keywait(100, KEYWAIT_CANCELABLE | KEYWAIT_SKIPPABLE);
}

void Sys35Engine::Impl::key_releasewait(int key, bool zi) {
    if (auto_click_on()) return;
    int mask = zi ? SYS35KEY_RET : 0xffffffff;
    while (!quit && (key & mask)) key = keywait(50, KEYWAIT_NONCANCELABLE);
}

// ===========================================================================
// VM thread
// ===========================================================================
void Sys35Engine::Impl::vm_main() {
    t0 = std::chrono::steady_clock::now();
    logf("[sys35] VM start: variant=%s page=%d index=%x s380=%d\n", variant.c_str(), sl_page, sl_index, (int)is_s380);
    try {
        while (!quit.load()) {
            exec_command();
            if ((o->exec_count_ & 0x3ff) == 0) sync_stats();
        }
    } catch (const std::exception& e) {
        fatal(std::string("VM exception: ") + e.what());
    } catch (...) {
        fatal("VM unknown exception");
    }
    sync_stats();
    o->quit_ = true;
    quit = true;
    in_cv.notify_all();
}

// ===========================================================================
// File discovery helpers
// ===========================================================================
struct DirFiles {
    std::vector<std::string> names;  // actual names
    std::string find_ci(const std::string& lower_wanted) const {
        for (const auto& n : names) {
            std::string l = n;
            for (char& c : l) c = (char)tolower((unsigned char)c);
            if (l == lower_wanted) return n;
        }
        return std::string();
    }
    bool any_ci(const std::string& suffix, std::string* out = nullptr) const {
        for (const auto& n : names) {
            std::string l = n;
            for (char& c : l) c = (char)tolower((unsigned char)c);
            if (l.size() >= suffix.size() && l.compare(l.size() - suffix.size(), suffix.size(), suffix) == 0) {
                if (out) *out = n;
                return true;
            }
        }
        return false;
    }
};

static void scan_dir_files(const std::string& root, DirFiles& out) {
    std::vector<DirEntry> ents;
    if (!list_dir_utf8(root, ents)) return;
    for (const auto& e : ents) if (!e.is_dir) out.names.push_back(e.name);
}

int Sys35Engine::probe(const GameSource& src) const {
    DirFiles df;
    scan_dir_files(src.root, df);
    if (df.names.empty()) return 0;
    std::string dummy;
    // System 3.0 ".dat" flavor (Rance 4.1 / 4.2): ACG.DAT + ADISK.DAT + BCG/CCG.DAT
    bool acg = !df.find_ci("acg.dat").empty();
    bool adisk = !df.find_ci("adisk.dat").empty();
    bool bcg = !df.find_ci("bcg.dat").empty();
    bool ccg = !df.find_ci("ccg.dat").empty();
    if (acg && adisk && (bcg || ccg)) {
        int score = 80;
        if (!df.find_ci("amus.dat").empty()) score += 5;
        if (!df.find_ci("gaiji.dat").empty()) score += 5;
        if (!df.find_ci("msgskip.dat").empty()) score += 3;
        return std::min(score, 95);
    }
    // System 3.9 ALD flavor (Rance 4 / 5D): System39.ain + *SA.ALD (or ADISK.ALD).
    // System4 (AI2) titles also ship .ain/.ald/.asd but have no System39.ain, so requiring it
    // keeps this engine from claiming them.
    bool has_sys39 = !df.find_ci("system39.ain").empty();
    bool sa_ald = df.any_ci("sa.ald") || !df.find_ci("adisk.ald").empty();
    if (has_sys39 && (sa_ald || df.any_ci(".ald"))) {
        int score = sa_ald ? 70 : 55;
        score += 15;
        if (df.any_ci("ga.ald")) score += 5;
        if (df.any_ci("wa.ald")) score += 2;
        if (!df.find_ci(".xsys35rc").empty()) score += 3;
        if (df.any_ci("sleep.asd")) score += 2;
        return std::min(score, 97);
    }
    return 0;
}

// Load the static resources of the s39 variant. Returns false with err on failure.
bool Sys35Engine::load_resources(const std::string& dir, std::string* err) {
    return start(GameSource{dir, nullptr, nullptr}, err) || (err && !err->empty());
}

bool Sys35Engine::start(const GameSource& src, std::string* err) {
    Impl& I = *impl_;
    I.root = src.root;
    root_ = src.root;
    I.errmsg.clear();
    error_.clear();
    logbuf_.clear();
    // External per-game config: vgemu_config.json (explicit) > env VGEMU_TEXT_ENCODING /
    // VGEMU_FONT_FILE (lowest-priority assist) > engine auto detection. Game-internal text and
    // fonts stay the default; no game file is written. Invalid config stops startup with diagnostics.
    I.game_cfg = vgemu::VgemuConfig{};
    I.cfg_text_decodes = 0;
    I.cfg_text_fallbacks = 0;
    I.cfg_font_path.clear();
    I.cfg_font_family.clear();
    if (!vgemu::load_vgemu_config(src.root, I.game_cfg)) {
        error_ = "sys35: vgemu_config: " + I.game_cfg.error;
        if (err) *err = error_;
        return false;
    }
    for (const auto& n : I.game_cfg.notes) I.logf("[vgemu_config] %s\n", n.c_str());
    SactState::s_cfg = &I.game_cfg;  // SactState::decode_best (S3 .dat + SACT text paths) consumes the same config
    SactState::s_cfg_decodes = 0;
    SactState::s_cfg_fallbacks = 0;
    if (I.game_cfg.text.has_encoding)
        I.logf("[vgemu_config] text encoding=%s source=%s\n", I.game_cfg.text.encoding_name.c_str(), I.game_cfg.text.encoding_source.c_str());
    if (I.game_cfg.text.has_font_file) {
        std::string ferr;
        if (vgemu::game_config_resolve_font(I.game_cfg, src.root, I.cfg_font_path, &ferr)) {
            I.cfg_font_family = s35_ttf_family_name_from_file(I.cfg_font_path);
            I.logf("[vgemu_config] font_file=%s family=%s\n", I.cfg_font_path.c_str(), I.cfg_font_family.c_str());
        } else {
            I.cfg_font_path.clear();
            I.logf("[vgemu_config] font_file ignored: %s\n", ferr.c_str());
        }
    }
    I.quit = false;
    I.restart = false;
    I.started = false;
    if (I.s3_thread.joinable()) {
        I.quit = true;
        I.s3_thread.join();
        I.quit = false;
    }
    I.s3.reset();
    I.sact.reset();
    if (!I.audio) I.audio = std::make_shared<Sys35Audio>();
    else I.audio->reset();
    I.sl_page = -1;
    I.sl_index = 0;
    I.sco.clear();
    I.stack.clear();
    exec_count_ = 0;
    I.texts = I.cg_loads = I.cg_fail = I.unknown = I.waits = 0;
    I.last_text.clear();

    DirFiles df;
    scan_dir_files(root_, df);
    if (df.names.empty()) {
        error_ = "sys35: empty or unreadable directory";
        if (err) *err = error_;
        return false;
    }
    bool acg = !df.find_ci("acg.dat").empty();
    bool adisk = !df.find_ci("adisk.dat").empty();
    bool bcg = !df.find_ci("bcg.dat").empty();
    bool ccg = !df.find_ci("ccg.dat").empty();

    if (acg && adisk && (bcg || ccg)) {
        // ---- System 3.0 ".dat" flavor (Rance 4.1 / 4.2) ----
        I.variant = "dat";
        I.has_ain = false;
        // Load the flat archives into memory for inspection (no VM for this flavor yet).
        I.ald_open[DR_SCO] = false;
        std::string acgname = df.find_ci("acg.dat"), bcgname = df.find_ci("bcg.dat"), ccgname = df.find_ci("ccg.dat");
        std::string adiskname = df.find_ci("adisk.dat");
        std::vector<uint8_t> raw;
        int acg_entries = 0, bcg_entries = 0, ccg_entries = 0, adisk_entries = 0;
        auto count_offsets = [](const std::string& name, int skip0) -> int {
            // old ACG/ADISK format: u16 offset table terminated by 0 entry
            (void)name; (void)skip0; return 0;
        };
        (void)count_offsets;
        // ACG/BCG/CCG: uint16 LE offset table (byte offset / 2?), terminated by 0000
        auto count_dat = [&](const std::string& nm) -> int {
            if (nm.empty()) return 0;
            std::vector<uint8_t> d;
            if (!read_file_utf8(root_ + "/" + nm, d) || d.size() < 4) return 0;
            int n = 0;
            for (size_t p = 0; p + 1 < d.size() && p < 0x10000; p += 2) {
                if (d[p] == 0 && d[p + 1] == 0) break;
                if ((d[p] | (d[p + 1] << 8)) == 0) break;
                n++;
            }
            return n;
        };
        acg_entries = count_dat(acgname);
        bcg_entries = count_dat(bcgname);
        ccg_entries = count_dat(ccgname);
        if (!adiskname.empty()) {
            std::vector<uint8_t> d;
            if (read_file_utf8(root_ + "/" + adiskname, d)) adisk_entries = (int)std::min<size_t>(d.size(), 9999);
        }
        I.logf("[sys35] dat-flavor (System3.0 .DAT): ACG=%s entries=%d BCG=%d(%d) CCG=%d(%d) ADISK=%d(%d bytes)\n",
             acgname.c_str(), acg_entries, bcg ? 1 : 0, bcg_entries, ccg ? 1 : 0, ccg_entries, !adiskname.empty(), adisk_entries);
        // System 3.0 VM + graphics (Rance 4.1 / 4.2)
        std::string ininame = df.find_ci("system3.ini");
        if (!ininame.empty()) {
            std::vector<uint8_t> raw;
            if (read_file_utf8(root_ + "/" + ininame, raw)) {
                std::string s((const char*)raw.data(), raw.size());
                size_t tp = s.find("title");
                if (tp != std::string::npos) {
                    size_t eq = s.find('=', tp);
                    if (eq != std::string::npos) {
                        size_t e = s.find_first_of("\r\n", eq);
                        std::string t = s.substr(eq + 1, e == std::string::npos ? std::string::npos : e - eq - 1);
                        size_t a = t.find_first_not_of(" \t");
                        if (a != std::string::npos) t.erase(0, a);
                        while (!t.empty() && (t.back() == ' ' || t.back() == '\t')) t.pop_back();
                        I.game_title_utf8 = t;
                    }
                }
            }
        }
        st_.sco_pages = adisk_entries;
        st_.cg_entries = acg_entries + bcg_entries + ccg_entries;
        I.s3 = std::make_shared<Sys35S3>(&I, root_);
        if (!I.s3->init()) {
            error_ = "sys35: System 3.0 ADISK.DAT initialization failed";
            if (err) *err = error_;
            I.s3.reset();
            return false;
        }
        I.sync_stats();
        started_ = true;
        if (err) err->clear();
        I.s3_thread = std::thread([&I]() { I.s3->vm_main(); });
        return true;
    }

    // ---- System 3.9 ALD flavor (S380 scenario + System39.ain) ----
    I.variant = "s39";
    std::vector<std::string> by_type[DR_MAX];
    for (const auto& n : df.names) {
        std::string l = n;
        for (char& c : l) c = (char)tolower((unsigned char)c);
        if (l.size() < 6 || l.compare(l.size() - 4, 4, ".ald") != 0) continue;
        char ct = (char)toupper((unsigned char)l[l.size() - 6]);
        char cv = (char)toupper((unsigned char)l[l.size() - 5]);
        int t = -1;
        switch (ct) {
        case 'S': t = DR_SCO; break;
        case 'G': t = DR_CG; break;
        case 'W': t = DR_WAVE; break;
        case 'M': t = DR_MIDI; break;
        case 'D': t = DR_DATA; break;
        case 'R': t = DR_RSC; break;
        case 'B': t = DR_BGM; break;
        default: break;
        }
        if (t < 0 || cv < 'A' || cv > 'G') continue;
        by_type[t].push_back(root_ + "/" + n);
    }
    // volumes are already sorted by directory listing; sort by name to be safe (vol letters)
    for (int t = 0; t < DR_MAX; t++) {
        std::sort(by_type[t].begin(), by_type[t].end());
        I.ald_open[t] = false;
        if (!by_type[t].empty()) {
            I.ald[t].open(by_type[t]);
            I.ald_open[t] = I.ald[t].nr_files > 0;
        }
    }
    if (!I.ald_open[DR_SCO]) {
        error_ = "sys35: no scenario ALD (*SA.ALD) found";
        if (err) *err = error_;
        return false;
    }
    // System39.ain
    I.has_ain = false;
    std::string ainname = df.find_ci("system39.ain");
    if (ainname.empty()) ainname = df.find_ci("system39.ain");
    if (!ainname.empty()) {
        std::string aerr;
        I.has_ain = I.ain.parse_file(root_ + "/" + ainname, &aerr);
        if (!I.has_ain) I.logf("[sys35] System39.ain parse failed: %s\n", aerr.c_str());
    }
    I.init_vars();
    I.reset_gfx();
    I.init_palette();
    I.init_msg();
    I.init_sel();
    I.s39_audio_init();
    I.is_s380 = false;
    I.patch_ec = true;
    I.fnctbl_page.assign(1024, 0);
    I.fnctbl_index.assign(1024, 0);
    for (int i = 0; i < 257; i++) I.counters[i] = Counter();
    I.encoding = 0;
    I.hankaku_mode = 0;
    I.is_msg_out = true;
    I.game_title_utf8.clear();
    I.datatbl.clear();
    I.datatbl_pos = 0;
    I.fnc_return_value = 0;
    I.scenario_version = 0;
    I.rng_state = 0x12345678u;
    I.loc_policy = I.loc_policy0 = 0;
    I.loc_x = I.loc_y = I.loc_x0 = I.loc_y0 = 0;
    I.key_down = 0;
    I.key_latch = 0;
    {
        std::lock_guard<std::mutex> lk(I.in_mu);
        I.key_down = 0;
        I.key_latch = 0;
        I.mouse_x = 320;
        I.mouse_y = 240;
    }
    I.waitcancel_key = 0;

    if (!I.sl_jmp_far(0)) {
        error_ = "sys35: cannot load scenario page 0";
        if (err) *err = error_;
        return false;
    }
    I.is_s380 = I.sco.size() >= 4 && memcmp(I.sco.data(), "S380", 4) == 0;
    I.logf("[sys35] s39 variant: novas=%d pages=%d cg=%d wav=%d bgm=%d ain=%d (vars=%d msgs=%d dlls=%d fnc=%d) magic=%.4s s380=%d entry=%x\n",
         I.ald_open[DR_SCO] ? I.ald[DR_SCO].nr_files : 0, I.ald_open[DR_SCO] ? I.ald[DR_SCO].nr_files : 0,
         I.ald_open[DR_CG] ? I.ald[DR_CG].nr_files : 0, I.ald_open[DR_WAVE] ? I.ald[DR_WAVE].nr_files : 0,
         I.ald_open[DR_BGM] ? I.ald[DR_BGM].nr_files : 0, (int)I.has_ain, (int)I.ain.vars.size(), (int)I.ain.msgs.size(),
         (int)I.ain.dlls.size(), (int)I.ain.fnc.size(), I.sco.size() >= 4 ? (const char*)I.sco.data() : "????", (int)I.is_s380,
         I.sl_index);
    I.sync_stats();
    I.started = true;
    started_ = true;
    if (err) err->clear();
    I.vm_thread = std::thread([&I]() { I.vm_main(); });
    return true;
}

void Sys35Engine::set_auto_click(bool v) {
    auto_click_ = v;
    if (impl_) impl_->auto_click_ext = v;
}

bool Sys35Engine::step(Frame& frame, AudioChunk& audio) {
    Impl& I = *impl_;
    if (!started_) return false;
    if (I.variant == "dat") {
        if (I.s3 && I.s3->capture(frame.rgba, &frame.width, &frame.height, nullptr, nullptr)) {
            I.audio->mix(706, audio.pcm);
            audio.sample_rate = 44100;
            audio.channels = 2;
            I.sync_stats();
            return true;
        }
        return false;
    }
    if (I.sact && I.sact->active) {
        int vw = I.view_w > 0 ? I.view_w : I.world_w;
        int vh = I.view_h > 0 ? I.view_h : I.world_h;
        if (vw > 0 && vh > 0 && I.sact->capture(I.view_x, I.view_y, vw, vh, frame.rgba)) {
            frame.width = vw;
            frame.height = vh;
            I.audio->mix(706, audio.pcm);
            audio.sample_rate = 44100;
            audio.channels = 2;
            I.sync_stats();
            return true;
        }
    }
    std::lock_guard<std::mutex> lk(I.gfx_mu);
    int vw = I.view_w > 0 ? I.view_w : I.world_w;
    int vh = I.view_h > 0 ? I.view_h : I.world_h;
    if (vw <= 0 || vh <= 0) return false;
    frame.width = vw;
    frame.height = vh;
    frame.rgba.assign((size_t)vw * vh * 4, 0);
    for (int y = 0; y < vh; y++) {
        int sy = I.view_y + y;
        if (sy < 0 || sy >= I.world_h) continue;
        uint8_t* dst = frame.rgba.data() + (size_t)y * vw * 4;
        const uint8_t* row = I.dib.data() + (size_t)sy * I.world_w;
        for (int x = 0; x < vw; x++) {
            int sx = I.view_x + x;
            uint8_t idx = (sx >= 0 && sx < I.world_w) ? row[sx] : 0;
            uint32_t c = I.pal[idx];
            dst[x * 4 + 0] = (uint8_t)((c >> 16) & 255);
            dst[x * 4 + 1] = (uint8_t)((c >> 8) & 255);
            dst[x * 4 + 2] = (uint8_t)(c & 255);
            dst[x * 4 + 3] = 255;
        }
    }
    I.audio->mix(706, audio.pcm);
    audio.sample_rate = 44100;
    audio.channels = 2;
    I.sync_stats();
    return true;
}

bool Sys35Engine::snapshot_rgba(std::vector<uint8_t>& rgba, int* w, int* h) const {
    Impl& I = *impl_;
    if (!started_) return false;
    if (I.variant == "dat" && I.s3) {
        int vw = 0, vh = 0;
        if (I.s3->capture(rgba, &vw, &vh, nullptr, nullptr)) {
            if (w) *w = vw;
            if (h) *h = vh;
            return true;
        }
    }
    if (I.sact && I.sact->active) {
        int vw = I.view_w > 0 ? I.view_w : I.world_w;
        int vh = I.view_h > 0 ? I.view_h : I.world_h;
        if (vw > 0 && vh > 0 && I.sact->capture(I.view_x, I.view_y, vw, vh, rgba)) {
            if (w) *w = vw;
            if (h) *h = vh;
            return true;
        }
    }
    std::lock_guard<std::mutex> lk(const_cast<Impl&>(I).gfx_mu);
    int vw = I.view_w > 0 ? I.view_w : I.world_w;
    int vh = I.view_h > 0 ? I.view_h : I.world_h;
    rgba.assign((size_t)vw * vh * 4, 0);
    for (int y = 0; y < vh; y++) {
        int sy = I.view_y + y;
        if (sy < 0 || sy >= I.world_h) continue;
        uint8_t* dst = rgba.data() + (size_t)y * vw * 4;
        const uint8_t* row = I.dib.data() + (size_t)sy * I.world_w;
        for (int x = 0; x < vw; x++) {
            int sx = I.view_x + x;
            uint8_t idx = (sx >= 0 && sx < I.world_w) ? row[sx] : 0;
            uint32_t c = I.pal[idx];
            dst[x * 4 + 0] = (uint8_t)((c >> 16) & 255);
            dst[x * 4 + 1] = (uint8_t)((c >> 8) & 255);
            dst[x * 4 + 2] = (uint8_t)(c & 255);
            dst[x * 4 + 3] = 255;
        }
    }
    if (w) *w = vw;
    if (h) *h = vh;
    return true;
}

void Sys35Engine::input(int key, bool down) {
    Impl& I = *impl_;
    I.sact_on_input(key, down);
    if (I.s3) I.s3->on_input(key, down);
    if (!down) {
        int bit = 0;
        switch (key) {
        case 0: bit = SYS35KEY_RET; break;
        case 1: bit = SYS35KEY_ESC | SYS35KEY_SPC; break;
        case 2: bit = SYS35KEY_UP; break;
        case 3: bit = SYS35KEY_DOWN; break;
        case 4: bit = SYS35KEY_LEFT; break;
        case 5: bit = SYS35KEY_RIGHT; break;
        case 6: bit = SYS35KEY_TAB; break;
        case 8: I.auto_click_ext = false; return;
        default: return;
        }
        I.set_key_bits(bit, false);
        return;
    }
    switch (key) {
    case 0: I.set_key_bits(SYS35KEY_RET, true); break;
    case 1: I.set_key_bits(SYS35KEY_ESC | SYS35KEY_SPC, true); break;
    case 2: I.set_key_bits(SYS35KEY_UP, true); break;
    case 3: I.set_key_bits(SYS35KEY_DOWN, true); break;
    case 4: I.set_key_bits(SYS35KEY_LEFT, true); break;
    case 5: I.set_key_bits(SYS35KEY_RIGHT, true); break;
    case 6: I.set_key_bits(SYS35KEY_TAB, true); break;
    case 8: I.auto_click_ext = true; I.in_cv.notify_all(); break;
    default: break;
    }
}

void Sys35Engine::set_pointer(int x, int y) {
    Impl& I = *impl_;
    {
        std::lock_guard<std::mutex> lk(I.in_mu);
        I.mouse_x = x;
        I.mouse_y = y;
    }
    if (I.s3) { I.s3->mouse_x = x; I.s3->mouse_y = y; }
    if (I.sact && I.sact->active) {
        SactEvent e;
        e.type = SactEvent::MOTION;
        e.x = x; e.y = y;
        I.sact->push_event(e);
        I.in_cv.notify_all();
    }
}

void Sys35Engine::run_slice(int max_cmds) {
    (void)max_cmds;
}

std::string Sys35Engine::debug_history(int n) const {
    const Impl& I = *impl_;
    std::string h;
    char b[48];
    if (n > 16384) n = 16384;
    int cnt = std::min(I.hist_n, n);
    for (int i = I.hist_n - cnt; i < I.hist_n; i++) {
        if (i < 0) continue;
        snprintf(b, sizeof(b), "%d:%x:%02x ", I.hist[i & 16383].page, I.hist[i & 16383].idx, I.hist[i & 16383].c);
        h += b;
    }
    return h;
}


// ===========================================================================
// s39 audio helpers: CD tracks from _inmm.ini, WAV effects from *WA.ALD
// ===========================================================================
void Sys35Engine::Impl::s39_audio_init() {
    s39_cd_tracks.clear();
    s39_cd_cur = 0;
    s39_next_loop = 0;
    s39_waves.clear();
    s39_cd_plays = s39_cd_fails = s39_wav_plays = s39_wav_decodes = s39_wav_fails = 0;
    std::vector<uint8_t> raw;
    if (read_file_utf8(root + "/_inmm.ini", raw)) {
        std::string t((const char*)raw.data(), raw.size());
        if (t.size() >= 3 && (uint8_t)t[0] == 0xEF && (uint8_t)t[1] == 0xBB && (uint8_t)t[2] == 0xBF) t.erase(0, 3);
        size_t pos = 0;
        while (pos <= t.size()) {
            size_t e = t.find('\n', pos);
            if (e == std::string::npos) e = t.size();
            std::string line = t.substr(pos, e - pos);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            for (char& c : line) if (c == '\\') c = '/';
            size_t a = line.find_first_not_of(" \t");
            if (a != std::string::npos) {
                size_t b = line.find_last_not_of(" \t");
                line = line.substr(a, b - a + 1);
            } else line.clear();
            if (!line.empty()) s39_cd_tracks.push_back(line);
            if (e >= t.size()) break;
            pos = e + 1;
        }
    }
    logf("[sys35] s39 audio: _inmm.ini tracks=%d first='%s' last='%s' DR_WAVE=%s(%d entries) DR_BGM=%s\n",
         (int)s39_cd_tracks.size(), s39_cd_tracks.empty() ? "" : s39_cd_tracks.front().c_str(),
         s39_cd_tracks.empty() ? "" : s39_cd_tracks.back().c_str(), ald_open[DR_WAVE] ? "yes" : "no",
         ald_open[DR_WAVE] ? ald[DR_WAVE].nr_files : 0, ald_open[DR_BGM] ? "yes" : "no");
}

void Sys35Engine::Impl::s39_cd_play(int track1, int loop) {
    if (!audio || track1 <= 0 || track1 > (int)s39_cd_tracks.size()) {
        s39_cd_fails++;
        logf("[sys35] SS cd track=%d loop=%d -> FAILED (tracks=%d)\n", track1, loop, (int)s39_cd_tracks.size());
        return;
    }
    const std::string& rel = s39_cd_tracks[track1 - 1];
    bool ok = audio->bgm_play_file(track1, root + "/" + rel, 0, 100, loop, rel);
    if (ok) { s39_cd_cur = track1; s39_cd_plays++; }
    else { s39_cd_fails++; s39_cd_cur = 0; }
    if (s39_cd_plays <= 40 || !ok)
        logf("[sys35] SS cd track=%d loop=%d file='%s' -> %s\n", track1, loop, rel.c_str(), ok ? "playing" : "FAILED");
}

void Sys35Engine::Impl::s39_cd_stop() {
    if (audio) audio->bgm_stop_all(0);
    s39_cd_cur = 0;
}

std::shared_ptr<const S35Sound> Sys35Engine::Impl::s39_wave_get(int no) {
    if (no <= 0) return nullptr;
    auto it = s39_waves.find(no);
    if (it != s39_waves.end()) return it->second;
    int idx = no - 1;
    if (!ald_open[DR_WAVE] || !ald[DR_WAVE].exists(idx)) return nullptr;
    uint32_t sz = 0;
    const uint8_t* p = ald[DR_WAVE].data(idx, &sz);
    if (!p || sz < 12) return nullptr;
    auto snd = std::make_shared<S35Sound>();
    std::string err;
    if (!s35_decode_audio(p, sz, *snd, &err)) {
        s39_wav_fails++;
        s39_waves[no] = nullptr;
        if (audio) audio->note_decode(false, "s39 wave " + std::to_string(no) + ": " + err);
        logf("[sys35] s39 wave decode failed no=%d: %s\n", no, err.c_str());
        return nullptr;
    }
    s39_wav_decodes++;
    if (audio) audio->note_decode(true);
    s39_waves[no] = snd;
    return snd;
}

void Sys35Engine::Impl::s39_pcm_play(int no, int loop) {
    if (!audio) return;
    auto snd = s39_wave_get(no);
    if (!snd) { logf("[sys35] SP/SQ PCM no=%d loop=%d -> missing wave\n", no, loop); return; }
    audio->se_play(20000, snd, loop, 0, 100);
    s39_wav_plays++;
    if (s39_wav_plays <= 60 || (s39_wav_plays % 100) == 0)
        logf("[sys35] SP/PCM play wave=%d loop=%d (%d ms, %d Hz %dch) total=%lld\n", no, loop, snd->ms(), snd->rate, snd->channels, s39_wav_plays);
}

void Sys35Engine::Impl::s39_pcm_stop(int ms) {
    if (!audio) return;
    audio->se_stop(20000, ms > 0 ? ms : 0);
}

int Sys35Engine::Impl::s39_pcm_pos() {
    if (!audio) return 0;
    int pos = audio->se_pos_ms(20000);
    if (pos > 65535) pos = 65535;
    return pos;
}

void Sys35Engine::Impl::s39_wav_ch_play(int ch, int loop) {
    if (!audio || ch < 0 || ch > 128) return;
    if (!audio->se_play_loaded(20000 + ch, loop, 0, 100)) {
        logf("[sys35] wavPlay ch=%d loop=%d -> not loaded\n", ch, loop);
    }
}

void Sys35Engine::Impl::s39_wav_ch_stop(int ch) {
    if (!audio || ch < 0 || ch > 128) return;
    audio->se_stop(20000 + ch, 0);
}

// ===========================================================================
// Diagnostics / self-test hooks (audio stats, S3 feature self-tests)
// ===========================================================================
void Sys35Engine::set_text_input(const std::string& s) {
    if (!impl_) return;
    std::lock_guard<std::mutex> lk(impl_->in_mu);
    impl_->text_input = s;
    impl_->text_input_ready = true;
    impl_->in_cv.notify_all();
}

std::string Sys35Engine::audio_stats_text() const {
    const Impl& I = *impl_;
    const_cast<Impl&>(I).flush_pending_log();
    std::string o;
        char b[900];
    if (I.audio) {
        Sys35Audio::Stats a = I.audio->stats();
        snprintf(b, sizeof(b),
                 "audio.bgm_plays=%lld\naudio.bgm_stops=%lld\naudio.se_plays=%lld\naudio.se_stops=%lld\n"
                 "audio.decode_ok=%lld\naudio.decode_fail=%lld\naudio.mixed_frames=%lld\naudio.nonzero_frames=%lld\n"
                 "audio.bgm_frames=%lld\naudio.se_frames=%lld\naudio.peak=%lld\naudio.bgm_kind=%d\naudio.bgm_id=%d\n"
                 "audio.preclip_peak=%lld\naudio.limited_blocks=%lld\naudio.clipped_samples=%lld\naudio.limited_frames=%lld\n"
                 "audio.limited_samples=%lld\naudio.hard_clips=%lld\naudio.limiter_min_gain_permille=%d\n"
                 "audio.bgm_name=%s\naudio.se_active=%d\naudio.last_error=%s\n",
                 a.bgm_plays, a.bgm_stops, a.se_plays, a.se_stops, a.decode_ok, a.decode_fail, a.mixed_frames,
                 a.nonzero_frames, a.bgm_frames, a.se_frames, a.peak, a.bgm_kind, a.bgm_id,
                 a.preclip_peak, a.limited_blocks, a.clipped_samples, a.limited_frames,
                 a.limited_samples, a.hard_clips, a.limiter_min_gain_permille, a.bgm_name.c_str(),
                 a.se_active, a.last_error.c_str());
        o += b;
    } else {
        o += "audio.bgm_plays=0\naudio.mixed_frames=0\naudio.nonzero_frames=0\n";
    }
    {
        snprintf(b, sizeof(b),
                 "s39.cd_tracks=%d\ns39.cd_cur=%d\ns39.cd_plays=%lld\ns39.cd_fails=%lld\n"
                 "s39.wav_plays=%lld\ns39.wav_decodes=%lld\ns39.wav_fails=%lld\n",
                 (int)I.s39_cd_tracks.size(), I.s39_cd_cur, I.s39_cd_plays, I.s39_cd_fails, I.s39_wav_plays,
                 I.s39_wav_decodes, I.s39_wav_fails);
        o += b;
    }
    if (I.s3) {
        const Sys35S3& S = *I.s3;
        snprintf(b, sizeof(b),
                 "s3.music_plays=%lld\ns3.music_fails=%lld\ns3.music_stops=%lld\ns3.last_music_file=%s\ns3.last_music_ok=%d\n"
                 "s3.pcm_plays=%lld\ns3.pcm_fails=%lld\ns3.decode_ok=%lld\ns3.decode_fail=%lld\n"
                 "s3.fade_outs=%lld\ns3.fade_ins=%lld\ns3.fade_frames=%lld\ns3.fade_level=%d\n"
                 "s3.cursor_loads=%lld\ns3.cursor_selects=%lld\ns3.cursor_drawn=%lld\n"
                 "s3.dialogs=%lld\ns3.type_chars=%lld\ns3.type_waits=%lld\n"
                 "s3.verb_menus=%lld\ns3.obj_menus=%lld\ns3.menus_shown=%lld\ns3.sel_count=%lld\n",
                 S.music_plays, S.music_fails, S.music_stops, S.last_music_file.c_str(), S.last_music_ok ? 1 : 0,
                 S.pcm_plays, S.pcm_fails, S.decode_ok, S.decode_fail, S.fade_outs, S.fade_ins, S.fade_frames, S.fade_level,
                 S.cursor_loads, S.cursor_selects, S.cursor_drawn, S.dialogs, S.type_chars, S.type_waits,
                 S.verb_menus, S.obj_menus, S.menus_shown, S.sel_count);
        o += b;
        {
            AmusShared& A = *S.amus_sh;
            std::lock_guard<std::mutex> amus_lk(A.mu);
            snprintf(b, sizeof(b),
                     "s3.amus_fm=%d\ns3.amus_pages=%d\ns3.amus_plays=%lld\ns3.amus_fails=%lld\ns3.amus_last_page=%d\n"
                     "s3.amus_last_tempo=%d\ns3.amus_last_peak=%d\ns3.amus_last_clipped=%d\ns3.amus_last_ms=%d\n"
                     "s3.amus_last_notes=%d\ns3.amus_last_rms=%.1f\ns3.amus_last_error=%s\n",
                     S.amus_fm_enabled ? 1 : 0, S.amus_pages, A.plays, A.fails, A.last_page,
                     A.last_tempo, A.last_peak, A.last_clipped, A.last_ms,
                     A.last_notes, A.last_rms, A.last_error.c_str());
            o += b;
        }
        std::string sd = "s3.s_used=";
        for (auto& kv : S.s_used) { char t[32]; snprintf(t, sizeof(t), "%d:%d,", kv.first, kv.second); sd += t; }
        o += sd + "\n";
        sd = "s3.y_used=";
        for (auto& kv : S.y_used) { char t[32]; snprintf(t, sizeof(t), "%d:%d,", kv.first, kv.second); sd += t; }
        o += sd + "\n";
        sd = "s3.z_used=";
        for (auto& kv : S.z_used) { char t[32]; snprintf(t, sizeof(t), "%d:%d,", kv.first, kv.second); sd += t; }
        o += sd + "\n";
    }
    return o;
}

std::string Sys35Engine::sact_stats_text() const {
    const Impl& I = *impl_;
    std::string o;
    char b[512];
    if (I.sact && I.sact->active) {
        snprintf(b, sizeof(b),
                 "sact.version=%d\nsact.wave_decodes=%lld\nsact.wave_fails=%lld\nsact.wave_cached=%d\n"
                 "sact.music_plays=%lld\nsact.bgi_entries=%d\nsact.draws=%lld\nsact.msgs=%lld\nsact.selections=%lld\n",
                 I.sact->version, I.sact->wave_decodes, I.sact->wave_fails, (int)I.sact->wave_cache.size(),
                 I.sact->music_plays, (int)I.sact->bgi_len.size(), I.sact->draws, I.sact->msgs, I.sact->selections);
        o += b;
    } else {
        o += "sact.version=0\n";
    }
    return o;
}

std::string Sys35Engine::config_stats_text() const {
    const Impl& I = *impl_;
    char b[1024];
    snprintf(b, sizeof(b),
             "cfg.present=%d\ncfg.valid=%d\ncfg.encoding=%s\ncfg.encoding_source=%s\n"
             "cfg.font=%s\ncfg.font_family=%s\ncfg.text_decodes=%lld\ncfg.text_fallbacks=%lld\n"
             "cfg.sact_text_decodes=%lld\ncfg.sact_text_fallbacks=%lld\n",
             I.game_cfg.present ? 1 : 0, I.game_cfg.valid ? 1 : 0, I.game_cfg.text.encoding_name.c_str(),
             I.game_cfg.text.encoding_source.c_str(), I.cfg_font_path.c_str(), I.cfg_font_family.c_str(),
             I.cfg_text_decodes, I.cfg_text_fallbacks, SactState::s_cfg_decodes, SactState::s_cfg_fallbacks);
    return std::string(b);
}

std::string Sys35Engine::config_font_path() const { return impl_ ? impl_->cfg_font_path : std::string(); }
std::string Sys35Engine::config_font_family() const { return impl_ ? impl_->cfg_font_family : std::string(); }

std::string Sys35Engine::s3_selftest(const std::string& which) {
    Impl& I = *impl_;
    if (!I.s3) return "NO_S3";
    Sys35S3& S = *I.s3;
    std::string out;
    char b[512];
    bool need_pause = !(which == "status" || which == "savedir" || which == "stats");
    if (need_pause) {
        S.pause_req = true;
        for (int i = 0; i < 6000 && !S.pause_ack && !I.quit; i++) I.sleep_ms(1);
        if (!S.pause_ack) return "PAUSE_TIMEOUT";
    }
    auto resume = [&]() {
        if (!need_pause) return;
        S.pause_req = false;
        for (int i = 0; i < 6000 && S.pause_ack && !I.quit; i++) I.sleep_ms(1);
    };
    if (which == "fade_black") {
        S.fade_out(250, false);
        snprintf(b, sizeof(b), "OK fade=black level=%d fade_outs=%lld fade_frames=%lld", S.fade_level, S.fade_outs, S.fade_frames);
        out = b;
    } else if (which == "fade_white") {
        S.fade_out(250, true);
        snprintf(b, sizeof(b), "OK fade=white level=%d color=%d fade_outs=%lld fade_frames=%lld", S.fade_level, S.fade_color, S.fade_outs, S.fade_frames);
        out = b;
    } else if (which == "fade_in") {
        S.fade_in(250);
        snprintf(b, sizeof(b), "OK fade_in level=%d fade_ins=%lld fade_frames=%lld", S.fade_level, S.fade_ins, S.fade_frames);
        out = b;
    } else if (which == "cursor") {
        S.mouse_x = 320; S.mouse_y = 240;
        S.load_cursor(1);
        S.select_cursor(1);
        int pat1 = 0, pat2 = 0;
        for (int y = 1; y <= 32; y++) for (int x = 1; x <= 32; x++) { if (S.cursor_pat[0][y][x] == 1) pat1++; else if (S.cursor_pat[0][y][x] == 2) pat2++; }
        snprintf(b, sizeof(b), "OK cursor_index=%d shape_px=%d outline_px=%d loads=%lld selects=%lld drawn=%lld",
                 S.cursor_index, pat1, pat2, S.cursor_loads, S.cursor_selects, S.cursor_drawn);
        out = b;
    } else if (which == "cursor_off") {
        S.select_cursor(0);
        snprintf(b, sizeof(b), "OK cursor_index=%d", S.cursor_index);
        out = b;
    } else if (which == "dialog") {
        int sv_idx = S.tvar_index, sv_max = S.tvar_maxlen;
        S.tvar_index = 1; S.tvar_maxlen = 8;
        S.text_dialog();
        snprintf(b, sizeof(b), "OK dialog tvar[1]='%s' dialogs=%lld", S.tvar[0].c_str(), S.dialogs);
        S.tvar_index = sv_idx; S.tvar_maxlen = sv_max;
        out = b;
    } else if (which == "dialog_manual") {
        // Manual-mode dialog path: draw the modal box and consume pending text (no keyboard needed).
        int sv_idx = S.tvar_index, sv_max = S.tvar_maxlen;
        S.tvar_index = 1; S.tvar_maxlen = 8;
        {
            std::lock_guard<std::mutex> lk(I.in_mu);
            I.text_input = "手动输入XYZ"; I.text_input_ready = true;
        }
        I.suppress_auto = true;
        S.text_dialog();
        I.suppress_auto = false;
        snprintf(b, sizeof(b), "OK dialog_manual tvar[1]='%s' dialogs=%lld", S.tvar[0].c_str(), S.dialogs);
        S.tvar_index = sv_idx; S.tvar_maxlen = sv_max;
        out = b;
    } else if (which == "typewriter") {
        S.text_wait_enb = true; S.text_wait_time = 0;
        int x0 = S.text_pos_x, y0 = S.text_pos_y;
        long long c0 = S.type_chars, w0 = S.type_waits;
        I.suppress_auto = true;  // exercise the wait-per-character path even in --auto runs
        S.draw_text("逐字打字机测试Typewriter", true);
        I.suppress_auto = false;
        snprintf(b, sizeof(b), "OK typewriter chars=%lld waits=%lld x=%d->%d y=%d", S.type_chars - c0, S.type_waits - w0, x0, S.text_pos_x, y0);
        S.text_wait_enb = false;
        out = b;
    } else if (which == "verb") {
        S.caption_verb = {"", "查看", "拿取", "使用"};
        S.caption_obj = {"", "", "门", "钥匙", "宝箱"};
        S.menu_items.clear();
        S.menu_items.push_back(Sys35S3::MenuItem{0x1234, 1, 2});
        S.menu_items.push_back(Sys35S3::MenuItem{0x1235, 1, 3});
        S.menu_items.push_back(Sys35S3::MenuItem{0x1236, 2, 4});
        S.menu_items.push_back(Sys35S3::MenuItem{0x1237, 3, 0});
        S.verb_obj = true;
        int sv_page = S.page, sv_addr = S.addr;
        S.cmd_open_verb();
        snprintf(b, sizeof(b), "OK verb_menu target=0x%x verb_menus=%lld obj_menus=%lld menus_shown=%lld items_left=%d",
                 (unsigned)S.addr, S.verb_menus, S.obj_menus, S.menus_shown, (int)S.menu_items.size());
        out = b;
        S.page_jump(sv_page, sv_addr);
    } else if (which == "verb0") {
        S.caption_verb = {"", "查看"};
        S.caption_obj = {"", "", "门"};
        S.menu_items.clear();
        S.menu_items.push_back(Sys35S3::MenuItem{0x2345, 1, 0});
        S.verb_obj = true;
        int sv_page = S.page, sv_addr = S.addr;
        S.cmd_open_verb();
        snprintf(b, sizeof(b), "OK verb0 direct target=0x%x verb_menus=%lld obj_menus=%lld", (unsigned)S.addr, S.verb_menus, S.obj_menus);
        out = b;
        S.page_jump(sv_page, sv_addr);
    } else if (which == "saveload") {
        uint16_t snapVar[Sys35S3::MAX_VAR], snapVStack[30][20];
        memcpy(snapVar, S.var, sizeof(snapVar));
        memcpy(snapVStack, S.var_stack, sizeof(snapVStack));
        std::string snapT[Sys35S3::MAX_STRVAR], snapTS[30][Sys35S3::MAX_STRVAR];
        for (int i = 0; i < Sys35S3::MAX_STRVAR; i++) snapT[i] = S.tvar[i];
        for (int i = 0; i < 30; i++) for (int j = 0; j < Sys35S3::MAX_STRVAR; j++) snapTS[i][j] = S.tvar_stack[i][j];
        int spage = S.page, saddr = S.addr, smusic = S.current_music, spb = S.palette_bank;
        Sys35S3::TextStyle st0 = S.text_style, sm0 = S.menu_style;
        int tsx = S.text_w[2].sx, msx = S.menu_w[1].sx; bool tfr = S.text_w[3].frame; bool msv = S.menu_w[4].save;
        bool ok_save = S.save_slot(1);
        // file size check
        long long fsz = -1;
        {
            std::vector<uint8_t> fb;
            if (read_file_utf8(S.save_dir() + "ASLEEP_A.DAT", fb)) fsz = (long long)fb.size();
        }
        // mutate everything the save contains
        S.var[0] ^= 0xA5A5; S.var[77] = (uint16_t)(S.var[77] + 123);
        S.tvar[0] += "#MUT"; S.tvar[9] = "changed";
        S.tvar_stack[2][1] = "mut"; S.var_stack[4][7] = 0xBEEF;
        S.menu_style.font_size = 24; S.text_style.font_size = 32; S.text_style.font_color = 7; S.menu_style.back_color = 3;
        S.palette_bank = 5; S.text_w[2].sx = 100; S.menu_w[1].sx = 50; S.text_w[3].frame = !tfr; S.menu_w[4].save = !msv;
        uint16_t r = 1;
        bool ok_load = S.load_slot(1, false, &r);
        int vdiff = 0, tdiff = 0, tsdiff = 0, vsdiff = 0;
        for (int i = 0; i < Sys35S3::MAX_VAR; i++) if (S.var[i] != snapVar[i]) vdiff++;
        for (int i = 0; i < Sys35S3::MAX_STRVAR; i++) if (S.tvar[i] != snapT[i]) tdiff++;
        for (int i = 0; i < 30; i++) for (int j = 0; j < Sys35S3::MAX_STRVAR; j++) if (S.tvar_stack[i][j] != snapTS[i][j]) tsdiff++;
        for (int i = 0; i < 30; i++) for (int j = 0; j < 20; j++) if (S.var_stack[i][j] != snapVStack[i][j]) vsdiff++;
        bool style_ok = S.text_style.font_size == st0.font_size && S.menu_style.font_size == sm0.font_size &&
                        S.text_style.font_color == st0.font_color && S.menu_style.back_color == sm0.back_color &&
                        S.palette_bank == spb && S.text_w[2].sx == tsx && S.menu_w[1].sx == msx &&
                        S.text_w[3].frame == tfr && S.menu_w[4].save == msv;
        bool pc_ok = S.page == spage && S.addr == saddr && S.current_music == smusic;
        uint16_t meta = 0;
        bool ok_meta = S.load_slot(1, true, &meta);
        // read meta again after mutation to prove it comes from the file
        S.menu_style.font_size = 48;
        uint16_t meta2 = 0;
        S.load_slot(1, true, &meta2);
        snprintf(b, sizeof(b),
                 "save_ok=%d load_ok=%d file_bytes=%lld var_diff=%d tvar_diff=%d tvar_stack_diff=%d var_stack_diff=%d "
                 "style_match=%d pc_match=%d page=%d addr=0x%x music=%d meta_ok=%d meta=%d meta2=%d",
                 ok_save ? 1 : 0, ok_load ? 1 : 0, fsz, vdiff, tdiff, tsdiff, vsdiff, style_ok ? 1 : 0, pc_ok ? 1 : 0,
                 S.page, (unsigned)S.addr, S.current_music, ok_meta ? 1 : 0, meta, meta2);
        out = b;
        // (menu_style.font_size stays as restored by load_slot; meta is only the RND/var[0] metadata word)
    } else if (which == "loadslot") {
        // Cross-process persistence check: load slot A written by an earlier run.
        uint16_t r = 1;
        bool ok = S.load_slot(1, false, &r);
        unsigned sum = 0;
        for (int i = 0; i < Sys35S3::MAX_VAR; i++) sum = sum * 131u + S.var[i];
        snprintf(b, sizeof(b), "load_ok=%d page=%d addr=0x%x music=%d var_sum=%08x var5=%u var6=%u tvar1='%s' tvar3='%s'", ok ? 1 : 0,
                 S.page, (unsigned)S.addr, S.current_music, sum, S.var[5], S.var[6], S.tvar[0].c_str(), S.tvar[2].c_str());
        out = b;
        // return to the title entry so the VM keeps running normally after the probe
        if (ok) S.page_jump(0, 2);
    } else if (which == "setvar") {
        // deterministic state marker used by the cross-process save/load test
        S.var[5] = 0x1234; S.var[6] = 0x5678; S.tvar[2] = "跨进程存档";
        unsigned sum = 0;
        for (int i = 0; i < Sys35S3::MAX_VAR; i++) sum = sum * 131u + S.var[i];
        snprintf(b, sizeof(b), "OK setvar var5=%u var6=%u var_sum=%08x tvar3='%s' page=%d addr=0x%x", S.var[5], S.var[6], sum, S.tvar[2].c_str(), S.page, (unsigned)S.addr);
        out = b;
    } else if (which == "gaiji") {
        S.load_gaiji();
        snprintf(b, sizeof(b), "OK gaiji entries=%d loaded=%d", S.gaiji_count, S.gaiji_loaded ? 1 : 0);
        out = b;
    } else if (which == "save239") {
        // Y239 metadata probe: mtime of save slots into var[1..6] (D01..D06), as the load list does.
        uint16_t sv[8];
        memcpy(sv, S.var, sizeof(sv));
        std::string res;
        for (int slot = 1; slot <= 2; slot++) {
            S.exec_y(239, slot);
            char t[160];
            snprintf(t, sizeof(t), "slot%d: %04d-%02d-%02d %02d:%02d:%02d%s", slot, S.var[1], S.var[2], S.var[3], S.var[4], S.var[5], S.var[6],
                     S.var[2] ? "" : " (no record)");
            if (!res.empty()) res += " | ";
            res += t;
        }
        memcpy(S.var, sv, sizeof(sv));
        out = "OK save239 " + res;
    } else if (which == "savedir") {
        out = S.save_dir();
    } else if (which == "stats" || which == "status") {
        snprintf(b, sizeof(b), "page=%d addr=0x%x cmds=%lld texts=%lld cg=%lld sel=%lld fade_level=%d cursor_index=%d current_music=%d",
                 S.page, (unsigned)S.addr, S.cmds, S.texts, S.cg_loads, S.sel_count, S.fade_level, S.cursor_index, S.current_music);
        out = b;
    } else if (which == "reset_fade") {
        S.fade_level = 0;
        out = "OK fade_level=0";
    } else {
        out = "UNKNOWN_TEST";
    }
    resume();
    return out;
}

// FM synth self-test: original MML demo -> YM2608 (ymfm, BSD-3) -> S35Sound. "fmplay" additionally
// feeds the result into the live Sys35Audio mixer as BGM (id 777) so the normal step()/mix path and
// the limiter stats cover it (non-zero, peak, RMS evidence).
std::string Sys35Engine::fm_selftest(const std::string& which) {
    Impl& I = *impl_;
    if (which != "fmrender" && which != "fmplay") return "UNKNOWN_TEST";
    S35Sound snd;
    S35FmStats st;
    bool ok = s35_fm_render_mml(s35_fm_demo_mml(), 0, snd, &st);
    char b[900];
    std::snprintf(b, sizeof(b),
                  "OK %s ok=%d chip=%s clock=%d native=%d rate=%d frames=%d ms=%d peak=%d rms=%.1f nonzero=%d "
                  "notes=%d ons=%d errors=%d tracks=%d bpm=%d clipped=%d err=%s",
                  which.c_str(), ok ? 1 : 0, st.chip.c_str(), st.clock, st.native_rate, st.rate, st.frames, st.rendered_ms,
                  st.peak, st.rms, st.nonzero_frames, st.notes, st.note_ons, st.errors, st.tracks, st.tempo_bpm,
                  st.clipped, st.error.c_str());
    std::string out = b;
    if (which == "fmplay") {
        int okp = 0;
        if (ok && I.audio) {
            // Isolate the FM BGM in the mixer stats: stop any current BGM/SE and zero counters,
            // then start the synthesized stream as BGM id 777. Later VM commands may override it,
            // so run this in a quiet window (or --fm-demo for a pure offline render).
            I.audio->reset();
            auto sp = std::make_shared<S35Sound>(std::move(snd));
            okp = I.audio->bgm_play(777, sp, 0, 100, 0, "MML:demo") ? 1 : 0;
        }
        char t[96];
        std::snprintf(t, sizeof(t), " bgm_play=%d bgm_id=%d", okp, I.audio ? I.audio->bgm_id() : -1);
        out += t;
        if (okp) I.logf("[fm] selftest fmplay -> Sys35Audio::bgm_play id=777 %d ms, %d Hz stereo (YM2608 via ymfm)\n", st.rendered_ms, st.rate);
    }
    return out;
}

Sys35Engine::Sys35Engine() : impl_(new Impl()) {
    impl_->o = this;
    impl_->t0 = std::chrono::steady_clock::now();
    impl_->sysVar.reset(new uint16_t[SYSVAR_MAX]());
    impl_->attrs.reset(new VarAttr[SYSVAR_MAX]());
    impl_->svar_init(STRVAR_MAX - 1);
}

Sys35Engine::~Sys35Engine() {
    if (impl_) {
        impl_->quit = true;
        impl_->in_cv.notify_all();
        if (impl_->s3_thread.joinable()) impl_->s3_thread.join();
        if (impl_->vm_thread.joinable()) impl_->vm_thread.join();
    }
}

// Static registration (id "sys35")
REGISTER_ENGINE(Sys35Engine, "sys35", "AliceSoft System35/39");

}  // namespace vgemu
