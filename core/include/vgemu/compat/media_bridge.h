/* media_bridge.h — C4 audio/input/video bridge: DirectSound/DirectMusic/XAudio2/WASAPI/OpenAL, DirectInput,
 * DirectShow/WMV/VfW capability table, plus (R11) real PCM building blocks used by the DirectSound/DirectInput
 * shims: PCM ring, software voice mixer with linear resampling and pan/gain, DirectSound circular buffer
 * Lock/Unlock model, DirectInput keyboard/axis state, RIFF WAVE parser. C99. Original project code, no third-party code. */
#ifndef VG_MEDIA_BRIDGE_H
#define VG_MEDIA_BRIDGE_H
#include <stdint.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef enum {
    VG_MEDIA_DSOUND = 0, VG_MEDIA_DMUSIC, VG_MEDIA_XAUDIO2, VG_MEDIA_WASAPI, VG_MEDIA_OPENAL,
    VG_MEDIA_DINPUT, VG_MEDIA_DIRECTSHOW, VG_MEDIA_WMV, VG_MEDIA_VFW, VG_MEDIA_COUNT
} VgMediaApi;
typedef struct VgMediaCaps {
    const char *api_name;
    const char *kind;        /* audio / input / video */
    const char *ios_route;   /* concrete iOS strategy */
    const char *windows_host;/* Windows prototype strategy */
    const char *third_party; /* evaluated library + license */
    int implemented_now;     /* 0=design only, 1=prototype shim exists in this round */
} VgMediaCaps;
const VgMediaCaps *vg_media_caps(VgMediaApi api);
int vg_media_caps_text(char *out, size_t cap);
/* --- tiny PCM ring buffer / mixer prototype (evidence that audio path is not only prose) --- */
#define VG_PCM_RING_CAP 65536
typedef struct VgPcmRing { int16_t buf[VG_PCM_RING_CAP]; uint32_t head, tail; uint32_t dropped; } VgPcmRing;
void vg_pcm_init(VgPcmRing *r);
uint32_t vg_pcm_write(VgPcmRing *r, const int16_t *samples, uint32_t n);
uint32_t vg_pcm_read(VgPcmRing *r, int16_t *out, uint32_t n);
void vg_pcm_mix_into(int16_t *dst, const int16_t *src, uint32_t n, int gain_q8);

/* ---------------- R11: resampling ---------------- */
/* Number of source frames needed to produce ndst frames when resampling src_rate -> dst_rate (ceil). */
uint32_t vg_pcm_resample_count(uint32_t nsrc, uint32_t src_rate, uint32_t dst_rate);
/* Linear-interpolating resampler (mono int16). Writes min(ndst, out_frames) samples; returns frames written. */
uint32_t vg_pcm_resample_linear(const int16_t *src, uint32_t nsrc, uint32_t src_rate, int16_t *dst, uint32_t ndst, uint32_t dst_rate);

/* ---------------- R11: software mixer (voices + streaming ring) ---------------- */
#define VG_MIX_MAX_VOICES 16
#define VG_MIX_MAX_STREAMS 8
typedef struct VgMixVoice {
    int active, loop;
    int16_t *pcm;            /* caller/host-owned sample memory (mono) */
    uint32_t frames, pos16;  /* pos16 = 16.16 fixed-point frame position */
    uint32_t step16;         /* src_rate/out_rate in 16.16 for the current render rate (refreshed on render) */
    int gain_q8, pan_q8;     /* gain 0..256 (q8), pan -256..+256 */
    uint64_t frames_mixed;
} VgMixVoice;
typedef struct VgMixStream { int active; uint32_t rate; int gain_q8, pan_q8; uint32_t pos16; int16_t last, next; int have_last, have_next; } VgMixStream;
typedef struct VgAudioMixer {
    VgMixVoice voices[VG_MIX_MAX_VOICES];
    VgPcmRing ring; VgMixStream streams[VG_MIX_MAX_STREAMS];
    uint32_t out_rate;
    uint64_t total_frames;
    int32_t peak_abs;
    uint32_t clipped;
} VgAudioMixer;
void vg_mix_init(VgAudioMixer *m, uint32_t out_rate);
/* Play a PCM clip (mono). Returns voice index >= 0, or -1 when full. pcm must stay valid while playing. */
int  vg_mix_play(VgAudioMixer *m, const int16_t *pcm, uint32_t frames, uint32_t rate, int loop, int gain_q8, int pan_q8);
void vg_mix_stop(VgAudioMixer *m, int voice);
void vg_mix_stop_all(VgAudioMixer *m);
int  vg_mix_active_voices(const VgAudioMixer *m);
/* Streaming voice backed by the mixer's PCM ring: write PCM at `rate`; the ring is mixed into the output. */
int  vg_mix_stream_open(VgAudioMixer *m, uint32_t rate, int gain_q8, int pan_q8);
uint32_t vg_mix_stream_write(VgAudioMixer *m, const int16_t *samples, uint32_t n);
void vg_mix_stream_close(VgAudioMixer *m, int stream);
/* Render `frames` stereo interleaved int16 frames (L,R). Resamples every voice/stream from its own rate to out_rate,
 * applies gain and constant-power-ish pan, sums with saturation, tracks peak/clipped. Returns frames rendered. */
uint32_t vg_mix_render(VgAudioMixer *m, int16_t *out_stereo, uint32_t frames);

/* ---------------- R11: DirectSound buffer model (IDirectSoundBuffer Lock/Unlock/Play) ---------------- */
typedef struct VgDsBuffer {
    int16_t *data;           /* circular sample buffer (mono), capacity `frames_cap` */
    uint32_t frames_cap;
    uint32_t write_pos;      /* next frame the guest will Lock (frames) */
    uint32_t play_pos;       /* next frame the mixer will read (frames) */
    uint32_t filled;         /* committed frames not yet played */
    uint32_t loop_start, loop_end, lock_offset; /* looping bounds captured at Play(reset) + Lock cursor */
    uint32_t locked;         /* frames currently locked by Lock() awaiting Unlock() */
    uint32_t rate;
    int playing, looping, gain_q8, pan_q8;
    uint32_t pos16;
    uint64_t frames_played, underruns, lock_calls;
} VgDsBuffer;
int  vg_ds_init(VgDsBuffer *b, uint32_t frames_cap, uint32_t rate);
void vg_ds_free(VgDsBuffer *b);
/* Lock(offset, frames): returns two contiguous spans wrapping the ring (n2 == 0 when it does not wrap). */
int  vg_ds_lock(VgDsBuffer *b, uint32_t offset, uint32_t frames, int16_t **p1, uint32_t *n1, int16_t **p2, uint32_t *n2);
/* Unlock(frames written): commits the locked span(s) so the mixer can play them. */
int  vg_ds_unlock(VgDsBuffer *b, uint32_t frames);
void vg_ds_play(VgDsBuffer *b, int looping, int gain_q8, int pan_q8, int reset);
void vg_ds_stop(VgDsBuffer *b);
/* Mix one or more DirectSound buffers into stereo output. Returns frames rendered. */
uint32_t vg_ds_mix(VgDsBuffer **bufs, int nbufs, int16_t *out_stereo, uint32_t frames, uint32_t out_rate);

/* ---------------- R11: DirectInput state model ---------------- */
#define VG_DI_KEY_COUNT 256
#define VG_DI_AXIS_COUNT 8
typedef struct VgDiState {
    uint8_t cur[VG_DI_KEY_COUNT];    /* DIK_* scan-code indexed (0x01 ESC .. 0xCB) */
    uint8_t prev[VG_DI_KEY_COUNT];
    uint8_t pending[VG_DI_KEY_COUNT];/* keys pressed since last poll (edge latch for pressed/released) */
    uint8_t vk[VG_DI_KEY_COUNT];     /* VK_* indexed (for GetAsyncKeyState / GetKeyState) */
    uint8_t vk_pressed[VG_DI_KEY_COUNT];
    int32_t axis[VG_DI_AXIS_COUNT];  /* -1000..1000 */
    uint32_t buttons, buttons_prev;
    uint32_t poll_count;
} VgDiState;
void vg_di_init(VgDiState *s);
/* Process-wide shared device state: Moonreel TouchControls/keyboard writes here, Win32 shims read here. */
VgDiState *vg_di_shared(void);
void vg_di_set_key(VgDiState *s, uint32_t dik, int down);
int  vg_di_key_down(const VgDiState *s, uint32_t dik);
int  vg_di_key_pressed(const VgDiState *s, uint32_t dik);   /* went down since the previous poll */
int  vg_di_key_released(const VgDiState *s, uint32_t dik);  /* went up since the previous poll */
void vg_di_set_vk(VgDiState *s, uint32_t vk, int down);
int  vg_di_vk_down(const VgDiState *s, uint32_t vk);
int  vg_di_vk_pressed(VgDiState *s, uint32_t vk);           /* consume-on-read (GetAsyncKeyState low bit) */
void vg_di_set_axis(VgDiState *s, int index, int32_t value);
void vg_di_set_buttons(VgDiState *s, uint32_t mask);
void vg_di_poll(VgDiState *s);                              /* latch prev <- cur, clear pending edges */
/* Fill the 256-byte DIK keyboard table (GetDeviceState(DIKDATAFORMAT_KEYBOARD)); returns keys currently down. */
int  vg_di_read_keyboard(const VgDiState *s, uint8_t out[VG_DI_KEY_COUNT]);

/* ---------------- R11: RIFF WAVE parser (used for BGM/SE buffers) ---------------- */
typedef struct VgWavInfo {
    uint16_t format_tag, channels, block_align, bits;
    uint32_t rate, data_offset, data_bytes, frames;
} VgWavInfo;
/* Parses RIFF/WAVE with PCM(1) or IEEE float(3) fmt and a `data` chunk. Returns 0 ok, negative on malformed input. */
int vg_wav_parse(const uint8_t *data, size_t len, VgWavInfo *out);

/* ---------------- R12: C4 ring -> AVAudioEngine pull source ---------------- */
/* Pull facade for host audio engines (iOS: AVAudioEngine + AVAudioSourceNode; Windows: offline tests / WAV dump).
 * Every pull renders the C4 software mixer (active sample voices + the streaming PCM ring fed by
 * vg_audio_host_ring_write) as interleaved stereo frames at the host output rate. */
typedef struct VgAudioHost {
    VgAudioMixer mixer;
    int stream, stream_open;
    uint32_t out_rate;
    int16_t *clip[VG_MIX_MAX_VOICES]; /* heap copies of clips queued through vg_audio_host_play_pcm */
    uint64_t pulls, frames_pulled;
    uint32_t peak_abs;
} VgAudioHost;
VgAudioHost *vg_audio_host_create(uint32_t out_rate);
void vg_audio_host_destroy(VgAudioHost *h);
/* Queue a mono int16 clip (copied); returns the mixer voice index (>=0) or -1. */
int  vg_audio_host_play_pcm(VgAudioHost *h, const int16_t *mono, uint32_t frames, uint32_t src_rate, int loop, int gain_q8, int pan_q8);
/* Write PCM into the C4 ring stream (opens one on first use); returns samples accepted. */
uint32_t vg_audio_host_ring_write(VgAudioHost *h, const int16_t *mono, uint32_t n);
/* Pull `frames` stereo interleaved frames: int16 (offline / export) or float [-1,1] (AVAudioSourceNode render block). */
uint32_t vg_audio_host_pull_s16(VgAudioHost *h, int16_t *out_stereo, uint32_t frames);
uint32_t vg_audio_host_pull_f32(VgAudioHost *h, float *out_interleaved, uint32_t frames);
void vg_audio_host_stats(const VgAudioHost *h, uint64_t *pulls, uint64_t *frames, uint32_t *active_voices, uint32_t *peak_abs);
#ifdef __cplusplus
}
#endif
#endif
