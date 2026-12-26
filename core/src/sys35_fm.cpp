// VGEmu core — System35 FM synth adapter over upstream ymfm (BSD-3-Clause).
// Original code: voice/register setup for YM2608 (OPNA) FM channels 0-2, tiny MML subset parser,
// and a 44.1 kHz stereo linear resampler. No code from system3-sdl2/makofm (GPLv2) is used.
#include "vgemu/sys35_fm.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <chrono>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

// Upstream ymfm sources are vendored unmodified under core/third_party/ymfm/ and compiled as
// separate objects (ymfm_opn.cpp, ymfm_ssg.cpp, ymfm_adpcm.cpp — see core/Makefile lines in
// G:/VGEmuTmp/sys35_6/SUMMARY.md). Header-only include here keeps iOS (which compiles all of
// core/third_party/**/*.cpp via XcodeGen) free of duplicate symbols.
#include "../third_party/ymfm/ymfm_opn.h"
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace vgemu {
namespace {

constexpr int OUT_RATE = 44100;
constexpr int OPNA_CLOCK = 3993600 * 2;  // 7.9872 MHz standard OPNA input clock
constexpr long long TICKS_PER_QUARTER = 480;
constexpr long long TICKS_PER_WHOLE = TICKS_PER_QUARTER * 4;
constexpr int MAX_TRACKS = 3;

// ---------------------------------------------------------------- parser ----
struct NoteEvent {
    long long start = 0;   // ticks
    long long dur = 0;     // ticks
    int note = 60;         // MIDI-style note number (C4 = 60)
    int vol = 100;         // 0..127
    int track = 0;
};

struct MmlTrack {
    std::vector<NoteEvent> notes;
    long long length = 0;
};

static int lower_ch(int c) { return std::tolower((unsigned char)c); }

static bool parse_mml(const std::string& mml, std::vector<MmlTrack>& tracks, int& bpm, int& errors) {
    bpm = 120;
    errors = 0;
    tracks.clear();
    std::vector<std::string> parts;
    {
        std::string cur;
        for (char c : mml) {
            if (c == ';') { parts.push_back(cur); cur.clear(); }
            else cur.push_back(c);
        }
        parts.push_back(cur);
    }
    if (parts.empty()) return false;
    if ((int)parts.size() > MAX_TRACKS) { errors += (int)parts.size() - MAX_TRACKS; parts.resize(MAX_TRACKS); }
    tracks.resize(parts.size());
    bool any_note = false;
    for (size_t ti = 0; ti < parts.size(); ti++) {
        const std::string& s = parts[ti];
        MmlTrack& tr = tracks[ti];
        int octave = 4, def_len = 4, vol = 100;
        long long tick = 0;
        size_t i = 0;
        auto skip_ws = [&]() { while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n' || s[i] == '|')) i++; };
        auto read_int = [&](int& out) -> bool {
            size_t st = i;
            int v = 0;
            while (i < s.size() && std::isdigit((unsigned char)s[i])) { v = v * 10 + (s[i] - '0'); i++; if (v > 100000) v = 100000; }
            if (i == st) return false;
            out = v;
            return true;
        };
        while (i < s.size()) {
            skip_ws();
            if (i >= s.size()) break;
            int c = lower_ch(s[i]);
            if (c == 't') {
                i++;
                int v = 0;
                if (read_int(v) && v > 0 && v <= 300) bpm = v; else errors++;
            } else if (c == 'o') {
                i++;
                int v = 0;
                if (read_int(v)) octave = std::max(0, std::min(8, v)); else errors++;
            } else if (c == 'l') {
                i++;
                int v = 0;
                if (read_int(v) && v > 0) def_len = std::max(1, std::min(64, v)); else errors++;
            } else if (c == 'v') {
                i++;
                int v = 0;
                if (read_int(v)) vol = std::max(0, std::min(127, v)); else errors++;
            } else if (s[i] == '<') {
                i++;
                if (octave > 0) octave--;
            } else if (s[i] == '>') {
                i++;
                if (octave < 8) octave++;
            } else if (c == 'r' || c == 'c' || c == 'd' || c == 'e' || c == 'f' || c == 'g' || c == 'a' || c == 'b') {
                bool rest = (c == 'r');
                int semi = 0;
                if (!rest) {
                    switch (c) {
                    case 'c': semi = 0; break; case 'd': semi = 2; break; case 'e': semi = 4; break;
                    case 'f': semi = 5; break; case 'g': semi = 7; break; case 'a': semi = 9; break;
                    case 'b': semi = 11; break;
                    default: break;
                    }
                }
                i++;
                if (!rest && i < s.size() && (s[i] == '#' || s[i] == '+' || s[i] == '-')) {
                    if (s[i] == '-') semi--; else semi++;
                    i++;
                }
                int len = def_len;
                if (i < s.size() && std::isdigit((unsigned char)s[i])) {
                    int v = 0;
                    if (read_int(v) && v > 0) len = std::max(1, std::min(128, v));
                }
                long long dur = TICKS_PER_WHOLE / len;
                if (dur < 1) dur = 1;
                while (i < s.size() && s[i] == '.') { i++; dur = dur * 3 / 2; }
                if (dur < 1) dur = 1;
                if (rest) {
                    tick += dur;
                } else {
                    NoteEvent ev;
                    ev.start = tick;
                    ev.dur = dur;
                    ev.note = (octave + 1) * 12 + semi;
                    ev.vol = vol;
                    ev.track = (int)ti;
                    tr.notes.push_back(ev);
                    any_note = true;
                    tick += dur;
                }
            } else {
                errors++;
                i++;
            }
        }
        tr.length = tick;
    }
    return any_note;
}

// --------------------------------------------------------------- adapter ----
class Ym2608Synth : private ymfm::ymfm_interface {
public:
    Ym2608Synth() : chip_(*this) {
        chip_.set_fidelity(ymfm::OPN_FIDELITY_MIN);
        chip_.reset();
    }
    uint32_t native_rate() const { return chip_.sample_rate(OPNA_CLOCK); }
    void wr(uint8_t reg, uint8_t val) {
        chip_.write(0, reg);  // address port (low bank)
        chip_.write(1, val);  // data port
        writes_++;
    }
    // Upper register bank (OPNA FM channels 3..5: register index 0x100 | reg).
    void wr_hi(uint8_t reg, uint8_t val) {
        chip_.write(2, reg);  // upper address port
        chip_.write(3, val);  // upper data port
        writes_++;
    }
    struct Frame { double l, r; };
    Frame next_native() {
        ymfm::ym2608::output_data o;
        o.clear();
        chip_.generate(&o, 1);
        return {(double)o.data[0], (double)o.data[1]};
    }
    // Batched generation (used by the AMUS renderer): fills n native frames in one call,
    // avoiding per-sample call overhead of the virtual interface.
    void generate_block(ymfm::ym2608::output_data* out, uint32_t n) {
        for (uint32_t i = 0; i < n; i++) out[i].clear();
        chip_.generate(out, n);
    }
    long long writes() const { return writes_; }
private:
    ymfm::ym2608 chip_;
    long long writes_ = 0;
};

static void set_patch(Ym2608Synth& s, int ch) {
    // Algorithm 7: four parallel carriers (additive organ-like timbre), no feedback.
    s.wr((uint8_t)(0xB0 + ch), 0x07);
    s.wr((uint8_t)(0xB4 + ch), 0xC0);  // stereo L+R, no AMS/PMS
    static const uint8_t mul[4] = {1, 2, 3, 4};
    for (int op = 0; op < 4; op++) {
        uint8_t base = (uint8_t)(ch + op * 4);
        s.wr((uint8_t)(0x30 + base), (uint8_t)(mul[op] & 0x0f));  // DT=0, MUL
        s.wr((uint8_t)(0x50 + base), 0x1F);                        // KS=0, AR=31 (fast attack)
        s.wr((uint8_t)(0x60 + base), 0x00);                        // DR=0 (no decay)
        s.wr((uint8_t)(0x70 + base), 0x00);                        // SR=0
        s.wr((uint8_t)(0x80 + base), 0x07);                        // SL=0, RR=7
        s.wr((uint8_t)(0x90 + base), 0x00);                        // SSG-EG off
        s.wr((uint8_t)(0x40 + base), 0x7F);                        // silent until first key-on
    }
}

static void set_note(Ym2608Synth& s, int ch, int note, int vol, int track) {
    // fnum/block for YM2608 at 7.9872 MHz (prescale 6): freq = fnum * clock/(144*2^20) * 2^(block-1)
    double f = 440.0 * std::pow(2.0, (double)(note - 69) / 12.0);
    if (f < 20.0) f = 20.0;
    int block = 7;
    int fnum = 2047;
    for (int b = 1; b <= 7; b++) {
        double d = f * 144.0 * 1048576.0 / ((double)OPNA_CLOCK * std::ldexp(1.0, b - 1));
        int fn = (int)std::lround(d);
        if (fn <= 2047) { block = b; fnum = std::max(0, fn); break; }
    }
    // Per-track loudness balance: melody slightly ahead of bass/harmony.
    static const int track_tl[3] = {0, 8, 4};
    static const int base_tl[4] = {0x1C, 0x22, 0x28, 0x30};
    int vtl = (127 - std::max(0, std::min(127, vol))) / 2;
    for (int op = 0; op < 4; op++) {
        int tl = base_tl[op] + track_tl[track % 3] + vtl;
        if (tl < 0) tl = 0;
        if (tl > 127) tl = 127;
        s.wr((uint8_t)(0x40 + ch + op * 4), (uint8_t)tl);
    }
    s.wr((uint8_t)(0xA4 + ch), (uint8_t)(((block & 7) << 3) | ((fnum >> 8) & 7)));
    s.wr((uint8_t)(0xA0 + ch), (uint8_t)(fnum & 0xff));
    s.wr((uint8_t)0x28, (uint8_t)(0xF0 | (ch & 7)));  // key on: all 4 slots
}

}  // namespace

const char* s35_fm_demo_mml() {
    // Original 8-bar demonstration melody in C major, three tracks (lead / harmony / bass).
    return "t120 o4 l8 "
           "g c e g >c<b a g e f a >c<a g f e d e g >c<b a g e c "
           ";t120 o3 l4 "
           "e g c e g c e c f a c a f c d g "
           ";t120 o2 l2 "
           "c g a f c g c g";
}

bool s35_fm_render_mml(const std::string& mml, int max_ms, S35Sound& out, S35FmStats* info) {
    S35FmStats st;
    out = S35Sound{};
    std::vector<MmlTrack> tracks;
    int bpm = 120, errors = 0;
    if (!parse_mml(mml, tracks, bpm, errors)) {
        st.error = "MML parse: no notes";
        st.errors = errors;
        if (info) *info = st;
        return false;
    }
    st.tempo_bpm = bpm;
    st.tracks = (int)tracks.size();
    st.errors = errors;

    // Convert note events to a sample-accurate on/off schedule.
    struct Sched { long long sample; int type; int ch; int note; int vol; int track; };  // type 0=off,1=on
    std::vector<Sched> sched;
    long long end_tick = 0;
    for (auto& tr : tracks) {
        if (tr.length > end_tick) end_tick = tr.length;
        for (auto& n : tr.notes) {
            st.notes++;
            auto tick_to_sample = [&](long long tk) -> long long {
                double ms = (double)tk * 60000.0 / ((double)bpm * (double)TICKS_PER_QUARTER);
                return (long long)std::llround(ms * OUT_RATE / 1000.0);
            };
            long long s0 = tick_to_sample(n.start);
            long long s1 = tick_to_sample(n.start + n.dur);
            if (s1 <= s0) s1 = s0 + 1;
            sched.push_back({s0, 1, n.track, n.note, n.vol, n.track});
            sched.push_back({s1, 0, n.track, 0, 0, n.track});
        }
    }
    std::sort(sched.begin(), sched.end(), [](const Sched& a, const Sched& b) {
        if (a.sample != b.sample) return a.sample < b.sample;
        return a.type < b.type;  // off before on at identical sample
    });
    double music_ms = (double)end_tick * 60000.0 / ((double)bpm * (double)TICKS_PER_QUARTER);
    int tail_ms = 400;
    int total_ms = (int)std::ceil(music_ms) + tail_ms;
    if (total_ms > 180000) total_ms = 180000;
    if (max_ms > 0 && max_ms < total_ms) total_ms = max_ms;
    if (max_ms > 0 && max_ms <= 0) total_ms = 0;
    long long total_frames = (long long)total_ms * OUT_RATE / 1000;
    if (total_frames <= 0) total_frames = 1;

    Ym2608Synth synth;
    st.chip = "YM2608";
    st.clock = OPNA_CLOCK;
    st.native_rate = (int)synth.native_rate();
    st.rate = OUT_RATE;

    // Initialise OPNA FM channels 0..2 (low bank): LFO/timers off, all voices silent.
    synth.wr(0x22, 0x00);  // LFO off
    synth.wr(0x27, 0x00);  // timer/MultiFreq: normal
    synth.wr(0x28, 0x00);  // key off ch0
    synth.wr(0x28, 0x01);  // key off ch1
    synth.wr(0x28, 0x02);  // key off ch2
    for (int ch = 0; ch < MAX_TRACKS; ch++) set_patch(synth, ch);

    const double step = (double)st.native_rate / (double)OUT_RATE;
    auto fetch = [&]() { return synth.next_native(); };
    Ym2608Synth::Frame prev = fetch(), cur = fetch();
    double pos = 0.0;

    // Master output gain: ymfm OPNA outputs a small-scale FM sum (~400 raw peak for the 4-carrier
    // additive voice at the base TLs above). 24.0 brings the demo to ~10k peak / ~3k RMS while leaving
    // ~10 dB headroom for full-volume (v127) three-track chords, so no sample reaches full scale.
    const double master_gain = 24.0;
    std::vector<int16_t> pcm;
    pcm.reserve((size_t)total_frames * 2);
    size_t si = 0;
    int peak = 0, clipped = 0, nonzero = 0;
    double sumsq = 0.0;
    long long ss_n = 0;
    for (long long f = 0; f < total_frames; f++) {
        while ((long long)si < (long long)sched.size() && sched[si].sample <= f) {
            const Sched& e = sched[si++];
            int ch = e.ch % MAX_TRACKS;
            if (e.type == 1) {
                set_note(synth, ch, e.note, e.vol, e.track);
                st.note_ons++;
            } else {
                synth.wr(0x28, (uint8_t)(ch & 7));  // key off
            }
        }
        while (pos >= 1.0) {
            prev = cur;
            cur = fetch();
            pos -= 1.0;
        }
        double l = (prev.l + (cur.l - prev.l) * pos) * master_gain;
        double r = (prev.r + (cur.r - prev.r) * pos) * master_gain;
        pos += step;
        long il = (long)std::llround(l);
        long ir = (long)std::llround(r);
        if (il < -32767) { il = -32767; clipped++; } else if (il > 32767) { il = 32767; clipped++; }
        if (ir < -32767) { ir = -32767; clipped++; } else if (ir > 32767) { ir = 32767; clipped++; }
        pcm.push_back((int16_t)il);
        pcm.push_back((int16_t)ir);
        int al = il < 0 ? (int)-il : (int)il, ar = ir < 0 ? (int)-ir : (int)ir;
        if (al > peak) peak = al;
        if (ar > peak) peak = ar;
        if (il || ir) nonzero++;
        sumsq += (double)il * il + (double)ir * ir;
        ss_n += 2;
    }
    st.frames = (int)(pcm.size() / 2);
    st.rendered_ms = total_ms;
    st.peak = peak;
    st.clipped = clipped;
    st.nonzero_frames = nonzero;
    st.rms = ss_n > 0 ? std::sqrt(sumsq / (double)ss_n) : 0.0;
    st.ok = st.frames > 0 && st.note_ons > 0 && peak > 0;
    if (!st.ok && st.error.empty()) st.error = st.note_ons == 0 ? "no key-on events" : "silent output";
    out.rate = OUT_RATE;
    out.channels = 2;
    out.kind = "fm-mml-ym2608";
    out.pcm = std::move(pcm);
    if (info) *info = st;
    return st.ok;
}

// ===========================================================================
// AMUS.DAT (MAKO) decoder + renderer — original implementation written from the
// on-disk layout and black-box analysis of the local System3 binaries. No code
// from system3-sdl2 / makofm (GPLv2) is used.
// ===========================================================================
namespace {

struct AmusEv {
    double t0 = 0.0;   // ms from song start
    double dur = 0.0;  // ms (duration units * tick_ms)
    int midi = 60;
    int vel = 100;
};

struct AmusSeq {
    const uint8_t* pg = nullptr;
    size_t n = 0;
    std::vector<uint16_t> seq;   // u16 block-pointer table
    uint16_t sent = 0xFF00;      // 0xFFxx: loop back to sequence entry (xx & 0xFF)
    bool have_sent = false;
    int oct = 0, defdur = 12, vol = 100, tempo = 120;
    double t = 0.0;              // current time in ms
    size_t sci = 0;              // next sequence entry
    bool have_loop = false;
    double loop_ms = 0.0;
    int notes = 0, rests = 0, unknown = 0, mn = 999, mx = 0;
    bool end_track = false;
};

inline int amus_rd16(const uint8_t* p) { return (int)p[0] | ((int)p[1] << 8); }

// Duration unit length in ms. The System3 binary accumulates 545455 / (tempo * 480) per
// sequencer step, where one accumulator unit equals 1 ms (it generates rate/1000 samples).
static double amus_tick_ms(int tempo) {
    int t = tempo > 0 ? tempo : 120;
    return 545455.0 / ((double)t * 480.0);
}

struct AmusHeader {
    int patch_off = 0, field = 0;
    std::vector<int> tracks;
};

static AmusHeader amus_header(const uint8_t* pg, size_t n) {
    AmusHeader h;
    if (n < 8) return h;
    h.patch_off = amus_rd16(pg);
    h.field = amus_rd16(pg + 2);
    size_t limit = (size_t)h.patch_off;
    if (limit > n) limit = n;
    for (size_t o = 4; o + 4 <= limit && h.tracks.size() < 16; o += 4) {
        uint32_t v = (uint32_t)pg[o] | ((uint32_t)pg[o + 1] << 8) | ((uint32_t)pg[o + 2] << 16) | ((uint32_t)pg[o + 3] << 24);
        if (!v) break;
        h.tracks.push_back((int)(v & 0xffff));
    }
    return h;
}

static bool amus_seq_init(const uint8_t* pg, size_t n, int base, AmusSeq& s) {
    s.pg = pg; s.n = n;
    if (base <= 0 || (size_t)base + 2 > n) return false;
    size_t cur = (size_t)base;
    while (cur + 2 <= n && s.seq.size() < 8192) {
        int v = amus_rd16(pg + cur); cur += 2;
        if (v >= 0xFF00) { s.sent = (uint16_t)v; s.have_sent = true; break; }
        if ((size_t)v >= n) break;
        s.seq.push_back((uint16_t)v);
    }
    return !s.seq.empty() && s.have_sent;
}

static bool amus_parse_block(AmusSeq& s, size_t i, std::vector<AmusEv>* evs, double up_to) {
    const uint8_t* pg = s.pg; size_t n = s.n; int steps = 0;
    auto emit = [&](int idx, int dur) {
        double tm = amus_tick_ms(s.tempo);
        double dur_ms = (double)dur * tm;
        if (idx == 0) {
            s.rests++;
        } else {
            int midi = 12 * (s.oct + 1) + (idx - 1);
            if (midi < 0) midi = 0;
            if (midi > 127) midi = 127;
            if (evs) { AmusEv e; e.t0 = s.t; e.dur = dur_ms; e.midi = midi; e.vel = s.vol; evs->push_back(e); }
            s.notes++;
            if (midi < s.mn) s.mn = midi;
            if (midi > s.mx) s.mx = midi;
        }
        s.t += dur_ms;
    };
    while (i < n && ++steps < 20000) {
        uint8_t b = pg[i++];
        if (b < 0x0d) {
            if (i >= n) return false;
            int dur = pg[i++];
            emit(b, dur);
        } else if (b < 0x1a) {
            if (i + 2 > n) return false;
            int dur = amus_rd16(pg + i); i += 2;
            emit(b - 0x0d, dur);
        } else if (b >= 0x80 && b <= 0x8c) {
            emit(b - 0x80, s.defdur);
        } else {
            switch (b) {
            case 0xe0: i += 1; break;
            case 0xe1: {
                if (i >= n) return false;
                int nv = s.vol + pg[i]; if (nv < 0) nv = 0; if (nv > 127) nv = 127;
                s.vol = nv; i += 1; break;
            }
            case 0xe2: case 0xe3: case 0xec: case 0xed: case 0xfb: s.end_track = true; return true;
            case 0xe4: i += 3; break;
            case 0xe5: i += 1; break;
            case 0xe6: case 0xe7: i += 8; break;
            case 0xe8: i += 10; break;
            case 0xe9: break;
            case 0xea: i += 1; break;
            case 0xeb: i += 1; break;
            case 0xee: if (s.oct < 7) s.oct++; break;
            case 0xef: if (s.oct > 0) s.oct--; break;
            case 0xf0: if (i >= n) return false; s.oct = pg[i++] & 7; break;
            case 0xf1: i += 1; break;
            case 0xf2: i += 1; break;
            case 0xf3: {
                if (i >= n) return false;
                int c = pg[i++];
                if (c < 0x80) s.defdur = c;
                else { if (i >= n) return false; s.defdur = ((c - 0x80) << 8) | pg[i++]; }
                break;
            }
            case 0xf4: if (i >= n) return false; s.tempo = pg[i++]; break;
            case 0xf5: i += 1; break;
            case 0xf6: i += 2; break;
            case 0xf7: case 0xf8: break;
            case 0xf9: if (i >= n) return false; { int v = pg[i++]; s.vol = v > 127 ? 127 : v; } break;
            case 0xfa: case 0xfc: case 0xfd: i += 1; break;
            case 0xfe: i += 3; break;
            case 0xff: return true;
            default: s.unknown++; return true;
            }
        }
        if (s.t >= up_to) return true;
    }
    if (i >= n) { s.unknown++; return false; }
    return true;
}

// Walk the sequence table / blocks. stop_first_loop: return right after the first 0xFFxx
// loop point (used to measure the song's intro+loop length).
static bool amus_run(AmusSeq& s, double up_to, bool stop_first_loop, std::vector<AmusEv>* evs) {
    int guard = 0;
    while (!s.end_track && s.t < up_to && ++guard < 400000) {
        if (s.sci >= s.seq.size()) {
            if (!s.have_loop) { s.have_loop = true; s.loop_ms = s.t; }
            if (stop_first_loop) return true;
            size_t target = (size_t)(s.sent & 0xff);
            if (target >= s.seq.size()) target = 0;
            s.sci = target;
            continue;
        }
        size_t p = s.seq[s.sci++];
        if (p >= s.n) { s.unknown++; return false; }
        if (!amus_parse_block(s, p, evs, up_to)) return false;
    }
    return true;
}

// YM2608 channel helper: OPNA FM channels 0..2 live in the low register bank, channels
// 3..5 in the upper bank (address 0x100 | reg) with sub-channel index ch-3.
static void opn_wr_ch(Ym2608Synth& s, int ch, uint8_t reg, uint8_t val) {
    if (ch < 3) s.wr(reg, val); else s.wr_hi(reg, val);
}

static const uint8_t kAmusMul[3][4] = {{1, 2, 4, 6}, {1, 1, 2, 3}, {1, 2, 3, 4}};
static const uint8_t kAmusTl[3][4] = {{0x18, 0x24, 0x2A, 0x32}, {0x14, 0x20, 0x28, 0x30}, {0x24, 0x2C, 0x32, 0x38}};

static void amus_voice_setup(Ym2608Synth& s, int ch, int voice) {
    int sub = ch < 3 ? ch : ch - 3;
    int v = voice % 3;
    opn_wr_ch(s, ch, (uint8_t)(0xB0 + sub), 0x07);  // algorithm 7: four parallel carriers
    opn_wr_ch(s, ch, (uint8_t)(0xB4 + sub), 0xC0);  // stereo L+R
    for (int op = 0; op < 4; op++) {
        uint8_t b = (uint8_t)(sub + op * 4);
        opn_wr_ch(s, ch, (uint8_t)(0x30 + b), (uint8_t)(kAmusMul[v][op] & 0x0f));  // DT=0, MUL
        opn_wr_ch(s, ch, (uint8_t)(0x50 + b), 0x1F);   // AR=31
        opn_wr_ch(s, ch, (uint8_t)(0x60 + b), 0x00);   // DR=0
        opn_wr_ch(s, ch, (uint8_t)(0x70 + b), 0x00);   // SR=0
        opn_wr_ch(s, ch, (uint8_t)(0x80 + b), 0x07);   // SL=0, RR=7
        opn_wr_ch(s, ch, (uint8_t)(0x90 + b), 0x00);   // SSG-EG off
        opn_wr_ch(s, ch, (uint8_t)(0x40 + b), kAmusTl[v][op]);  // silent until key-on
    }
}

static void amus_voice_on(Ym2608Synth& s, int ch, int voice, int midi, int vel) {
    int sub = ch < 3 ? ch : ch - 3;
    int v = voice % 3;
    double f = 440.0 * std::pow(2.0, (double)(midi - 69) / 12.0);
    if (f < 20.0) f = 20.0;
    int block = 7, fnum = 2047;
    for (int b = 1; b <= 7; b++) {
        double d = f * 144.0 * 1048576.0 / ((double)OPNA_CLOCK * std::ldexp(1.0, b - 1));
        int fn = (int)std::lround(d);
        if (fn <= 2047) { block = b; fnum = std::max(0, fn); break; }
    }
    int vtl = (127 - std::max(0, std::min(127, vel))) / 2;
    for (int op = 0; op < 4; op++) {
        int tl = kAmusTl[v][op] + vtl;
        if (tl > 127) tl = 127;
        opn_wr_ch(s, ch, (uint8_t)(0x40 + sub + op * 4), (uint8_t)tl);
    }
    opn_wr_ch(s, ch, (uint8_t)(0xA4 + sub), (uint8_t)(((block & 7) << 3) | ((fnum >> 8) & 7)));
    opn_wr_ch(s, ch, (uint8_t)(0xA0 + sub), (uint8_t)(fnum & 0xff));
    s.wr(0x28, (uint8_t)(0xF0 | (ch < 3 ? ch : (4 | (ch - 3)))));  // key on (all 4 slots)
}

static void amus_voice_off(Ym2608Synth& s, int ch) {
    s.wr(0x28, (uint8_t)(ch < 3 ? ch : (4 | (ch - 3))));  // key off
}

struct AmusTrack {
    AmusSeq seq;
    S35AmusTrackInfo info;
    bool ok = false;
};

static bool amus_impl(const uint8_t* data, size_t size, int page, int max_ms, bool do_synth,
                      S35Sound& out, S35AmusStats* info, int throttle_ms = 0) {
    S35AmusStats st;
    st.page = page;
    auto fail = [&](const std::string& e) {
        st.error = e;
        if (info) *info = st;
        return false;
    };
    if (!data || size < 1024) return fail("AMUS: image too small");
    int ls = amus_rd16(data), ds = amus_rd16(data + 2);
    if (ls <= 0 || ds <= ls) return fail("AMUS: bad DRI-M header");
    std::vector<std::pair<size_t, size_t>> pages;
    {
        size_t lo = (size_t)(ls - 1) * 256, ll = (size_t)(ds - ls) * 256;
        if (lo + ll > size) return fail("AMUS: link table out of range");
        for (size_t i = 0; i + 1 < ll; i += 2) {
            int disk = data[lo + i], li = data[lo + i + 1];
            if (disk == 0) break;
            if (disk != 1) continue;
            size_t o = (size_t)li * 2;
            if (o + 4 > size) continue;
            int ss = amus_rd16(data + o), es = amus_rd16(data + o + 2);
            if (ss <= 0 || es <= ss) continue;
            size_t start = (size_t)(ss - 1) * 256, sz = (size_t)(es - ss) * 256;
            if (start >= size) continue;
            if (start + sz > size) sz = size - start;
            pages.push_back({start, sz});
        }
    }
    st.pages = (int)pages.size();
    if (pages.empty()) return fail("AMUS: no pages");
    if (page < 1 || page > (int)pages.size()) return fail("AMUS: page out of range");
    const uint8_t* pg = data + pages[page - 1].first;
    size_t n = pages[page - 1].second;
    AmusHeader h = amus_header(pg, n);
    st.tracks = (int)h.tracks.size();
    if (h.tracks.empty()) return fail("AMUS: page has no tracks");
    if (h.patch_off < 4 || (size_t)h.patch_off > n) return fail("AMUS: bad header");

    // Pass 1: measure loop length and note counts per track.
    std::vector<AmusTrack> trs;
    int max_loop = 0;
    for (int ti = 0; ti < (int)h.tracks.size(); ti++) {
        AmusTrack t;
        t.info.track = ti;
        if (amus_seq_init(pg, n, h.tracks[ti], t.seq)) {
            t.ok = amus_run(t.seq, 1e18, true, nullptr);
            if (!t.seq.have_loop) t.ok = false;
            t.info.notes = t.seq.notes;
            t.info.rests = t.seq.rests;
            t.info.midi_min = t.seq.mn == 999 ? 0 : t.seq.mn;
            t.info.midi_max = t.seq.mx;
            t.info.unknown = t.seq.unknown;
            t.info.loop_ms = (int)std::lround(t.seq.have_loop ? t.seq.loop_ms : t.seq.t);
            if (t.ok && t.info.loop_ms > max_loop) max_loop = t.info.loop_ms;
        } else {
            t.info.unknown++;
        }
        trs.push_back(std::move(t));
    }
    int unknown_total = 0;
    for (auto& t : trs) unknown_total += t.info.unknown;
    st.unknown_cmds = unknown_total;

    // Track selection: up to 6 tracks with the most note events -> FM channels 0..5.
    std::vector<int> order;
    for (int i = 0; i < (int)trs.size(); i++) if (trs[i].ok && trs[i].info.notes > 0) order.push_back(i);
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return trs[a].info.notes > trs[b].info.notes; });
    if (order.size() > 6) order.resize(6);
    for (int k = 0; k < (int)order.size(); k++) trs[order[k]].info.fm_channel = k;
    st.tracks_used = (int)order.size();

    int loop_ms = max_loop > 0 ? max_loop : 8000;
    int total_ms = loop_ms;
    if (max_ms > 0 && max_ms < total_ms) total_ms = max_ms;
    if (total_ms > 120000) total_ms = 120000;
    st.loop_ms = loop_ms;
    st.rendered_ms = total_ms;
    int tempo0 = 120;
    for (auto& t : trs) if (t.ok) { tempo0 = t.seq.tempo > 0 ? t.seq.tempo : 120; break; }
    st.tempo = tempo0;
    st.tick_us = (int)std::lround(amus_tick_ms(tempo0) * 1000.0);
    for (auto& t : trs) st.track_info.push_back(t.info);

    if (!do_synth) {
        for (int k = 0; k < (int)order.size(); k++) st.note_events += trs[order[k]].info.notes;
        st.ok = !order.empty();
        if (!st.ok) st.error = "AMUS: no playable tracks";
        if (info) *info = st;
        return st.ok;
    }

    // Pass 2: decode the selected tracks into a sample-accurate schedule.
    struct Sched { long long sample; int type; int ch; int voice; int midi; int vel; };  // type 0=off, 1=on
    std::vector<Sched> sched;
    long long total_frames = (long long)std::llround((double)total_ms * OUT_RATE / 1000.0);
    if (total_frames <= 0) total_frames = 1;
    for (int k = 0; k < (int)order.size(); k++) {
        AmusTrack& t = trs[order[k]];
        AmusSeq s2;
        amus_seq_init(pg, n, h.tracks[t.info.track], s2);
        std::vector<AmusEv> evs;
        amus_run(s2, (double)total_ms + 1.0, false, &evs);
        int voice = k % 3;
        for (auto& e : evs) {
            long long s0 = (long long)std::llround(e.t0 * OUT_RATE / 1000.0);
            if (s0 >= total_frames) continue;
            double gdur = e.dur * 0.92;
            if (gdur < 4.0) gdur = e.dur;
            long long s1 = s0 + (long long)std::llround(gdur * OUT_RATE / 1000.0);
            if (s1 <= s0) s1 = s0 + 1;
            if (s1 > total_frames) s1 = total_frames;
            sched.push_back({s0, 1, k, voice, e.midi, e.vel});
            sched.push_back({s1, 0, k, voice, 0, 0});
            st.note_events++;
        }
    }
    std::stable_sort(sched.begin(), sched.end(), [](const Sched& a, const Sched& b) {
        if (a.sample != b.sample) return a.sample < b.sample;
        return a.type < b.type;  // off before on at the same sample
    });

    Ym2608Synth synth;
    synth.wr(0x22, 0x00);  // LFO off
    synth.wr(0x27, 0x00);  // timer/MultiFreq normal
    for (int ch = 0; ch < 6; ch++) {
        synth.wr(0x28, (uint8_t)(ch < 3 ? ch : (4 | (ch - 3))));  // all off
        amus_voice_setup(synth, ch, ch % 3);
    }
    std::vector<float> raw((size_t)total_frames * 2, 0.0f);
    const double step = (double)synth.native_rate() / (double)OUT_RATE;
    const size_t kNatChunk = 512;  // ~3 ms of audio per refill: keeps note-on latency tiny
    std::vector<ymfm::ym2608::output_data> natbuf(kNatChunk);
    size_t nat_avail = 0, nat_pos = 0;
    auto fetch = [&]() -> Ym2608Synth::Frame {
        if (nat_pos >= nat_avail) {
            synth.generate_block(natbuf.data(), (uint32_t)kNatChunk);
            nat_avail = kNatChunk;
            nat_pos = 0;
        }
        const ymfm::ym2608::output_data& o = natbuf[nat_pos++];
        return {(double)o.data[0], (double)o.data[1]};
    };
    // Prime the first two native samples (same 2-sample lead as the MML renderer). Chunk
    // refills happen lazily after the scheduled events of the current output frame are applied.
    Ym2608Synth::Frame prev = synth.next_native(), cur = synth.next_native();
    double pos = 0.0;
    size_t fpos = 0;
    double raw_peak = 0.0;
    int note_ons = 0;
    for (long long f = 0; f < total_frames; f++) {
        if (throttle_ms > 0 && f > 0 && (f % 11025) == 0) {  // every 0.25 s of audio
#ifdef _WIN32
            ::Sleep((DWORD)throttle_ms);
#else
            std::this_thread::sleep_for(std::chrono::milliseconds(throttle_ms));
#endif
        }
        while (fpos < sched.size() && sched[fpos].sample <= f) {
            const Sched& e = sched[fpos++];
            if (e.type == 1) { amus_voice_on(synth, e.ch, e.voice, e.midi, e.vel); note_ons++; }
            else amus_voice_off(synth, e.ch);
        }
        while (pos >= 1.0) { prev = cur; cur = fetch(); pos -= 1.0; }
        double l = prev.l + (cur.l - prev.l) * pos;
        double r = prev.r + (cur.r - prev.r) * pos;
        pos += step;
        raw[(size_t)f * 2] = (float)l;
        raw[(size_t)f * 2 + 1] = (float)r;
        double al = std::fabs(l), ar = std::fabs(r);
        if (al > raw_peak) raw_peak = al;
        if (ar > raw_peak) raw_peak = ar;
    }

    // Master gain: ymfm's OPNA output for the 4-carrier additive voices is small-scale.
    // 22.0 puts a solo voice around 9-10k; if the raw peak would exceed 24000 the gain is
    // reduced so that the rendered page never clips (clipped stays 0).
    double gain = 22.0;
    const double target_peak = 24000.0;
    if (raw_peak > 0.0 && raw_peak * gain > target_peak) gain = target_peak / raw_peak;
    std::vector<int16_t> pcm((size_t)total_frames * 2);
    int peak = 0, clipped = 0, nonzero = 0;
    double sumsq = 0.0;
    long long ss_n = 0;
    for (long long f = 0; f < total_frames; f++) {
        long l = std::lround((double)raw[(size_t)f * 2] * gain);
        long r = std::lround((double)raw[(size_t)f * 2 + 1] * gain);
        if (l < -32767) { l = -32767; clipped++; } else if (l > 32767) { l = 32767; clipped++; }
        if (r < -32767) { r = -32767; clipped++; } else if (r > 32767) { r = 32767; clipped++; }
        pcm[(size_t)f * 2] = (int16_t)l;
        pcm[(size_t)f * 2 + 1] = (int16_t)r;
        if (l || r) nonzero++;
        long al = l < 0 ? -l : l, ar = r < 0 ? -r : r;
        if (al > peak) peak = al;
        if (ar > peak) peak = ar;
        sumsq += (double)l * l + (double)r * r;
        ss_n += 2;
    }
    st.frames = (int)total_frames;
    st.note_ons = note_ons;
    st.peak = peak;
    st.clipped = clipped;
    st.nonzero_frames = nonzero;
    st.rms = ss_n > 0 ? std::sqrt(sumsq / (double)ss_n) : 0.0;
    st.ok = total_frames > 0 && note_ons > 0 && peak > 0;
    if (!st.ok && st.error.empty()) st.error = note_ons == 0 ? "AMUS: no key-on events" : "AMUS: silent output";
    out = S35Sound{};
    out.rate = OUT_RATE;
    out.channels = 2;
    out.kind = "fm-amus-ym2608";
    out.pcm = std::move(pcm);
    if (info) *info = st;
    return st.ok;
}

}  // namespace

int s35_amus_page_count(const uint8_t* data, size_t size) {
    if (!data || size < 1024) return 0;
    int ls = amus_rd16(data), ds = amus_rd16(data + 2);
    if (ls <= 0 || ds <= ls) return 0;
    size_t lo = (size_t)(ls - 1) * 256, ll = (size_t)(ds - ls) * 256;
    if (lo + ll > size) return 0;
    int cnt = 0;
    for (size_t i = 0; i + 1 < ll; i += 2) {
        int disk = data[lo + i], li = data[lo + i + 1];
        if (disk == 0) break;
        if (disk != 1) continue;
        size_t o = (size_t)li * 2;
        if (o + 4 > size) continue;
        int ss = amus_rd16(data + o), es = amus_rd16(data + o + 2);
        if (ss <= 0 || es <= ss) continue;
        if ((size_t)(ss - 1) * 256 >= size) continue;
        cnt++;
    }
    return cnt;
}

bool s35_amus_inspect_page(const uint8_t* data, size_t size, int page, S35AmusStats* info) {
    S35Sound dummy;
    return amus_impl(data, size, page, 0, false, dummy, info);
}

bool s35_amus_render_page(const uint8_t* data, size_t size, int page, int max_ms, S35Sound& out,
                          S35AmusStats* info, int throttle_ms) {
    return amus_impl(data, size, page, max_ms, true, out, info, throttle_ms);
}

}  // namespace vgemu
