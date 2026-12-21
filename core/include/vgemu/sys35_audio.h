// VGEmu core — System 3.x/35 audio: WAV (PCM / MS-ADPCM / IMA-ADPCM), MP3 (dr_mp3), Ogg Vorbis (stb_vorbis)
// decoding + a small software mixer used by both the System 3.0 (.DAT) VM and the System39 (S380/SACT) VM.
// Real output format: 44100 Hz, stereo, s16 interleaved, 706 frames per engine step (16 ms).
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace vgemu {

// One decoded sound, stored at its native sample rate (mono or stereo, interleaved int16).
struct S35Sound {
    int rate = 0;
    int channels = 0;
    std::vector<int16_t> pcm;
    std::string kind;  // "wav", "wav:adpcm", "mp3", "ogg"
    size_t frames() const { return channels > 0 ? pcm.size() / (size_t)channels : 0; }
    double seconds() const { return rate > 0 ? (double)frames() / (double)rate : 0.0; }
    int ms() const { return rate > 0 ? (int)((long long)frames() * 1000 / rate) : 0; }
};

// Decode RIFF/WAVE from memory. Supports PCM (8/16/24/32 bit), MS ADPCM (0x0002), IMA ADPCM (0x0011),
// WAVE_FORMAT_EXTENSIBLE. Returns false and sets err on unsupported/corrupt data.
bool s35_decode_wav(const uint8_t* data, size_t size, S35Sound& out, std::string* err = nullptr);

// Decode by content sniffing: RIFF/WAVE, ID3/MPEG frame (MP3), "OggS" (Vorbis).
bool s35_decode_audio(const uint8_t* data, size_t size, S35Sound& out, std::string* err = nullptr);

// Decode a whole file (UTF-8 path).
bool s35_decode_audio_file(const std::string& path, S35Sound& out, std::string* err = nullptr);

// Software mixer (thread-safe; the VM thread issues commands, the main thread pulls PCM in step()).
class Sys35Audio {
public:
    Sys35Audio();
    ~Sys35Audio();

    struct Stats {
        long long bgm_plays = 0;
        long long bgm_stops = 0;
        long long se_plays = 0;
        long long se_stops = 0;
        long long decode_ok = 0;
        long long decode_fail = 0;
        long long mixed_frames = 0;     // output frames rendered
        long long nonzero_frames = 0;   // output frames with any non-zero sample
        long long bgm_frames = 0;       // output frames where BGM was audible
        long long se_frames = 0;        // output frames where some SE was audible
        long long peak = 0;             // peak absolute sample value seen (after limiting)
        long long preclip_peak = 0;     // peak absolute value of the raw BGM+SE sum before limiting
        long long limited_blocks = 0;   // mix blocks in which the smooth limiter was active
        long long clipped_samples = 0;  // pre-limiter L/R samples that exceeded [-32768,32767]
        long long limited_frames = 0;   // output frames attenuated by the limiter (gain < 1)
        long long limited_samples = 0;  // alias of limited_frames (per-sample count, kept for clarity)
        long long hard_clips = 0;       // output samples that still had to be clamped (target: 0)
        int limiter_min_gain_permille = 1000;  // lowest limiter gain reached (1000 = unity)
        int bgm_kind = 0;               // 0 none, 1 pcm, 2 mp3, 3 ogg
        int bgm_id = 0;
        int se_active = 0;
        std::string bgm_name;
        std::string last_error;
    };

    void reset();  // stop everything, reset stats
    // Render `frames` stereo frames @44100 Hz into out (resized to frames*2).
    void mix(int frames, std::vector<int16_t>& out);
    Stats stats() const;
    void note_decode(bool ok, const std::string& err = std::string());

    // ---------------- BGM (single stream) ----------------
    // id: game-level music number (used by SACT MusicStop/MusicGetPos/MusicGetLength).
    // loop_count: 0 = infinite, n = play n times total.
    // volume: 0..100; fade_ms: fade-in duration in milliseconds (0 = immediate).
    bool bgm_play(int id, std::shared_ptr<const S35Sound> snd, int fade_ms, int volume, int loop_count, const std::string& name);
    bool bgm_play_file(int id, const std::string& path, int fade_ms, int volume, int loop_count, const std::string& name);
    // Stop the current BGM if its id matches (id <= 0: any), fading out over fade_ms.
    void bgm_stop(int id, int fade_ms);
    void bgm_stop_all(int fade_ms);
    // Fade current BGM (if id matches) to `volume` (0..100) over fade_ms.
    void bgm_fade(int id, int fade_ms, int volume);
    bool bgm_playing() const;
    bool bgm_id_playing(int id) const;
    int bgm_id() const;
    int bgm_pos_cs() const;   // played position in 1/100 s (0 when idle)
    int bgm_len_cs() const;   // length of current BGM in 1/100 s
    int bgm_volume() const;   // current target volume 0..100

    // ---------------- SE / PCM channels (keyed) ----------------
    // Load a sound into a channel without playing it (replaces any previous loaded sound on that key).
    bool se_load(int key, std::shared_ptr<const S35Sound> snd);
    bool se_load_file(int key, const std::string& path);
    bool se_loaded(int key) const;
    // Play a previously loaded sound (if not loaded, returns false).
    bool se_play_loaded(int key, int loop_count, int fade_ms, int volume);
    // Load + play in one go (restarts the channel).
    bool se_play(int key, std::shared_ptr<const S35Sound> snd, int loop_count, int fade_ms, int volume);
    // Stop a channel, optionally fading out over fade_ms.
    void se_stop(int key, int fade_ms);
    void se_stop_all(int fade_ms);
    void se_unload(int key);
    bool se_is_playing(int key) const;
    int se_pos_ms(int key) const;   // 0 when not playing
    int se_len_ms(int key) const;
    int se_count() const;           // number of currently playing channels

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

}  // namespace vgemu
