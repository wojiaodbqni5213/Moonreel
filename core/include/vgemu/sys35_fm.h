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

// ---------------------------------------------------------------------------
// MAKO / AMUS.DAT (AliceSoft System 3.0 FM music data) — original decoder.
//
// AMUS.DAT is a DRI-M container (u16 link_sector, u16 data_sector, u16 link pairs
// (disk=1, index) at (link_sector-1)*256, sector table entries u16 ss/es at index*2).
// Every page holds one song:
//   u16 patch_offset ; u16 field ; u32 track_offset[] (0-terminated; low 16 bits used)
//   [patch_offset..]   43-byte FM voice records (indexed by command 0xF5)
//   [track_offset..]   u16 sequence table of block pointers (page offsets), ended by
//                      0xFFxx = "jump back to sequence entry (xx & 0xFF)"
// Each block is a byte stream of commands, decoded here from black-box analysis of the
// data and the local game binaries (no makofm / system3-sdl2 GPL source was used):
//   0x00..0x0C        note (0 = rest, 1..12 = C..B), next byte = duration
//   0x0D..0x19        note (index = b-0x0D), next u16 LE = duration
//   0x80..0x8C        note (index = b-0x80) with default duration (0xF3)
//   0xE0 byte         global byte (ignored)
//   0xE1 byte         volume += byte
//   0xE4 3 bytes      table select (ignored) ; 0xE5 byte flags (ignored)
//   0xE6 8 bytes / 0xE7 8 bytes / 0xE8 10 bytes  pitch-envelope (ignored, notes kept)
//   0xE9 flags ; 0xEA byte gate ; 0xEB byte detune (ignored) ; 0xEC/0xE2/0xE3/0xED/0xFB end
//   0xEE / 0xEF       octave += 1 / -= 1 ; 0xF0 byte octave ; 0xF1/F2 bytes (ignored)
//   0xF3 [1|2 bytes]  default duration (>=0x80: 2-byte with high bits b-0x80)
//   0xF4 byte         tempo ; 0xF5 byte FM patch index ; 0xF6/FA/FD/FC/FE skipped
//   0xF7/F8 flags ; 0xF9 byte volume (0..127)
//   0xFF              end of block (continue with next sequence entry / 0xFFxx jump)
// Note pitch: octave byte o (0xF0) with 12 semitones per octave; MIDI = 12*(o+1)+(idx-1),
// i.e. o=3 is C4..B4. Duration unit ("tick") length follows the tempo formula observed in
// the System3 binary: tick_ms = 545455 / (tempo * 480)  (tempo byte 0xF4).
// ---------------------------------------------------------------------------
struct S35AmusTrackInfo {
    int track = 0;       // source track number in the page header
    int notes = 0;       // sounding note events decoded
    int rests = 0;
    int midi_min = 0, midi_max = 0;
    int unknown = 0;
    int fm_channel = -1; // assigned YM2608 FM channel 0..5, -1 = unused
    int loop_ms = 0;     // ms until the first 0xFFxx loop point
};

struct S35AmusStats {
    bool ok = false;
    int page = 0;        // 1-based music number in AMUS.DAT
    int pages = 0;       // total pages in the container
    int tracks = 0;      // tracks present in the page header
    int tracks_used = 0; // tracks rendered through FM
    int tempo = 0;       // tempo byte (0xF4) of the first track
    int tick_us = 0;     // microseconds per duration unit at that tempo
    int loop_ms = 0;     // ms covered by one intro+loop pass
    int rendered_ms = 0;
    int frames = 0;
    int note_events = 0; // note-ons scheduled
    int note_ons = 0;    // key-on writes issued
    int peak = 0;        // peak |sample| after gain (clipped == 0 by scaling)
    int clipped = 0;
    int nonzero_frames = 0;
    int unknown_cmds = 0;
    double rms = 0.0;
    std::string error;
    std::vector<S35AmusTrackInfo> track_info;
};

// Number of song pages in an AMUS.DAT image (0 = not a valid DRI-M container).
int s35_amus_page_count(const uint8_t* data, size_t size);

// Decode page metadata (no synthesis). page is 1-based.
bool s35_amus_inspect_page(const uint8_t* data, size_t size, int page, S35AmusStats* info);

// Decode AMUS page and render it through YM2608 (ymfm): up to 6 FM channels, 44.1 kHz
// stereo s16. max_ms: 0 = full intro+loop pass (capped at 120 s); >0 = hard cap.
// throttle_ms: when > 0, sleep this many ms after every 0.25 s of rendered audio so background
// rendering does not starve other threads (0 = full speed; standalone tools pass 0).
bool s35_amus_render_page(const uint8_t* data, size_t size, int page, int max_ms, S35Sound& out,
                          S35AmusStats* info = nullptr, int throttle_ms = 0);

}  // namespace vgemu
