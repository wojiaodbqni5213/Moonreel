// VGEmu core — System35 FM synth adapter over upstream ymfm (BSD-3-Clause).
// Original code: voice/register setup for YM2608 (OPNA) FM channels 0-2, tiny MML subset parser,
// and a 44.1 kHz stereo linear resampler. No code from system3-sdl2/makofm (GPLv2) is used.
#include "vgemu/sys35_fm.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

// Upstream ymfm sources are vendored unmodified under core/third_party/ymfm/ and compiled as
// separate objects (ymfm_opn.cpp, ymfm_ssg.cpp, ymfm_adpcm.cpp — see core/Makefile lines in
// G:/VGEmuTmp/sys35_6/SUMMARY.md). Header-only include here keeps iOS (which compiles all of
// core/third_party/**/*.cpp via XcodeGen) free of duplicate symbols.
#include "../third_party/ymfm/ymfm_opn.h"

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
    struct Frame { double l, r; };
    Frame next_native() {
        ymfm::ym2608::output_data o;
        o.clear();
        chip_.generate(&o, 1);
        return {(double)o.data[0], (double)o.data[1]};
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

}  // namespace vgemu
