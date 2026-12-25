/* media_bridge.c — C4 media/input/video bridge capability table + PCM ring prototype. C99. */
#include "vgemu/compat/media_bridge.h"
#include <stdio.h>
#include <string.h>

static const VgMediaCaps g_m[VG_MEDIA_COUNT] = {
    { "DirectSound", "audio", "DirectSound buffer lock/unlock -> VGEmu AudioPCM mixer -> AVAudioEngine/AudioQueue (Moonreel AudioOutput); 48k/44.1k resample", "host audio sink (future) / ring buffer prototype", "self-written; FAudio zlib optional source of behavior", 1 },
    { "DirectMusic (MIDI)", "audio", "MIDI sequence -> software synth (VGEmu sys35_fm/YM2608 or lightweight SF2/TinySoundFont-style) -> PCM ring -> AudioPCM", "software synth -> ring", "self-written FM (existing sys35_fm); TinySoundFont MIT optional", 0 },
    { "XAudio2", "audio", "XAudio2 IXAudio2MasteringVoice/IXAudio2SourceVoice -> PCM ring -> AudioPCM; X3DAudio simplified stereo", "same ring", "FAudio zlib (FAudio implements XAudio2/WASAPI APIs, evaluated)", 0 },
    { "WASAPI", "audio", "IAudioClient/IAudioRenderClient -> PCM ring (pull model -> push via AudioOutput)", "same ring", "FAudio zlib evaluated", 0 },
    { "OpenAL", "audio", "alSource/alBuffer -> PCM ring (OpenAL Soft LGPL not linked; behavior documented)", "same ring", "OpenAL Soft LGPL (reference only, not linked)", 0 },
    { "DirectInput", "input", "DirectInput8 device reads -> Moonreel TouchControls/GCController/keyboard state; force feedback ignored", "host keyboard state stub", "self-written", 0 },
    { "DirectShow", "video", "DirectShow filters -> built-in core video decoders (mp4_video/ogv_video/wmv_mf) -> video frame queue -> Metal VideoOutput", "core video decode to RGBA frames", "self-written; FFmpeg LGPL not linked", 0 },
    { "WMV/ASF", "video", "ASF parser + WMV3 via Windows Media Foundation (existing wmv_mf dynamic load on Windows host); iOS: document blocked unless decoder added", "MF dynamic load (Windows)", "Windows Media Foundation (OS API), FFmpeg not linked", 0 },
    { "VfW (AVI)", "video", "VfW AVI RIFF parser -> MJPEG/raw frames via existing jpeg decoder; compressed codecs documented blocked", "AVI MJPEG -> jpeg -> RGBA", "self-written (existing core jpeg)", 0 },
};
const VgMediaCaps *vg_media_caps(VgMediaApi api) { return (int)api >= 0 && api < VG_MEDIA_COUNT ? &g_m[api] : NULL; }
int vg_media_caps_text(char *out, size_t cap) { int n = 0; for (int i = 0; i < VG_MEDIA_COUNT; i++) { int k = snprintf(out + n, cap > (size_t)n ? cap - (size_t)n : 0, "%s [%s]: %s\n", g_m[i].api_name, g_m[i].kind, g_m[i].ios_route); if (k < 0) break; n += k; } return n; }
void vg_pcm_init(VgPcmRing *r) { memset(r, 0, sizeof(*r)); }
uint32_t vg_pcm_write(VgPcmRing *r, const int16_t *samples, uint32_t n) {
    uint32_t cap = VG_PCM_RING_CAP, used = (r->tail - r->head + cap) % cap, free_ = cap - 1 - used, w = n < free_ ? n : free_;
    for (uint32_t i = 0; i < w; i++) { r->buf[r->tail] = samples[i]; r->tail = (r->tail + 1) % cap; }
    r->dropped += n - w; return w;
}
uint32_t vg_pcm_read(VgPcmRing *r, int16_t *out, uint32_t n) {
    uint32_t cap = VG_PCM_RING_CAP, avail = (r->tail - r->head + cap) % cap, c = n < avail ? n : avail;
    for (uint32_t i = 0; i < c; i++) { out[i] = r->buf[r->head]; r->head = (r->head + 1) % cap; }
    return c;
}
void vg_pcm_mix_into(int16_t *dst, const int16_t *src, uint32_t n, int gain_q8) {
    for (uint32_t i = 0; i < n; i++) { int32_t v = (int32_t)dst[i] + ((int32_t)src[i] * gain_q8) / 256; if (v > 32767) v = 32767; if (v < -32768) v = -32768; dst[i] = (int16_t)v; }
}
