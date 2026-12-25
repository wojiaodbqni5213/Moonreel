/* media_bridge.h — C4 audio/input/video bridge skeleton: DirectSound/DirectMusic/XAudio2/WASAPI/OpenAL, DirectInput, DirectShow/WMV/VfW. C99. */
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
#ifdef __cplusplus
}
#endif
#endif
