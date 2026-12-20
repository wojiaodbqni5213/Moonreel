// VGEmu core — System35 FM synth (independent thin adapter over the upstream ymfm library).
// ymfm is vendored UNMODIFIED under core/third_party/ymfm/ (BSD-3-Clause, (c) 2021 Aaron Giles,
// see third_party/ymfm/LICENSE and UPSTREAM.txt). This adapter contains only original VGEmu code:
// register-level voice setup for YM2608 (OPNA) FM channels 0-2, a tiny MML-subset note parser and
// a 44.1 kHz stereo resampler. It is NOT derived from system3-sdl2/makofm (GPLv2) or any other
// GPL sequencer. The Chinese Rance 4 / 4.1 / 4.2 / 5D releases ship MP3/WAV music and no MML note
// stream; this synth is exposed as an engine helper/self-test (and can be used by callers that
// have MML notes).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "vgemu/sys35_audio.h"

namespace vgemu {

struct S35FmStats {
    bool ok = false;
    std::string chip = "YM2608";
    int clock = 0;
    int native_rate = 0;
    int rate = 44100;
    int frames = 0;
    int rendered_ms = 0;     // musical duration + release tail (capped by max_ms)
    int peak = 0;            // peak |sample| after master gain (should be < 32767)
    int clipped = 0;         // samples that had to be clamped (target: 0)
    int nonzero_frames = 0;
    double rms = 0.0;        // RMS over all L/R samples, 16-bit scale
    int notes = 0;           // note events parsed
    int note_ons = 0;        // key-on writes issued
    int errors = 0;          // MML parse errors
    int tracks = 0;
    int tempo_bpm = 0;
    std::string error;
};

// Built-in demonstration tune (3 tracks: lead / harmony / bass). Independent original melody.
const char* s35_fm_demo_mml();

// Render an MML string to 44.1 kHz stereo s16 PCM through YM2608 (ymfm).
// MML subset: tracks separated by ';' (<=3 notes in parallel, FM ch0..2);
// directives t<BPM> o<0..8> l<1|2|4|8|16|32> v<0..127> and '<' '>' octave shifts;
// notes c d e f g a b with optional '#'/'+'/'-' accidental, optional length digits and '.';
// rest 'r'. Whitespace and '|' are ignored.
// max_ms: 0 = render musical length + 400 ms release tail (capped at 180 s); >0 = hard cap.
bool s35_fm_render_mml(const std::string& mml, int max_ms, S35Sound& out, S35FmStats* info = nullptr);

}  // namespace vgemu
