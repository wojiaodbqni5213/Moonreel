/* media_bridge.c — C4 media/input/video bridge: capability table + PCM ring (R10) and the R11 software audio /
 * input building blocks: linear resampler, polyphonic voice mixer with pan/gain, DirectSound circular buffer
 * Lock/Unlock/Play model, DirectInput keyboard/axis state, RIFF WAVE parser.
 * Original project code; no third-party code. C99. */
#include "vgemu/compat/media_bridge.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const VgMediaCaps g_m[VG_MEDIA_COUNT] = {
    { "DirectSound", "audio", "DirectSound buffer Lock/Unlock -> VgDsBuffer ring -> VgAudioMixer (R11) -> AudioPCM -> AVAudioEngine/AudioQueue (Moonreel AudioOutput); 48k/44.1k resample", "VgDsBuffer ring + software mixer (R11) -> host audio sink", "self-written; FAudio zlib optional source of behavior", 1 },
    { "DirectMusic (MIDI)", "audio", "MIDI sequence -> software synth (VGEmu sys35_fm/YM2608 or lightweight SF2/TinySoundFont-style) -> PCM ring -> AudioPCM", "software synth -> ring", "self-written FM (existing sys35_fm); TinySoundFont MIT optional", 0 },
    { "XAudio2", "audio", "XAudio2 IXAudio2MasteringVoice/IXAudio2SourceVoice -> PCM ring -> AudioPCM; X3DAudio simplified stereo", "same ring", "FAudio zlib (FAudio implements XAudio2/WASAPI APIs, evaluated)", 0 },
    { "WASAPI", "audio", "IAudioClient/IAudioRenderClient -> PCM ring (pull model -> push via AudioOutput)", "same ring", "FAudio zlib evaluated", 0 },
    { "OpenAL", "audio", "alSource/alBuffer -> PCM ring (OpenAL Soft LGPL not linked; behavior documented)", "same ring", "OpenAL Soft LGPL (reference only, not linked)", 0 },
    { "DirectInput", "input", "DirectInput8 device reads -> VgDiState (R11: 256 DIK keys + 8 axes + buttons, edges) <- Moonreel TouchControls/GCController/keyboard; force feedback ignored", "VgDiState shared + GetAsyncKeyState/GetKeyState shims (R11)", "self-written", 1 },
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

/* ---------------- R11: resampling ---------------- */
uint32_t vg_pcm_resample_count(uint32_t nsrc, uint32_t src_rate, uint32_t dst_rate) {
    if (src_rate == 0 || dst_rate == 0 || nsrc == 0) return 0;
    return (uint32_t)(((uint64_t)nsrc * dst_rate + src_rate - 1) / src_rate);
}
uint32_t vg_pcm_resample_linear(const int16_t *src, uint32_t nsrc, uint32_t src_rate, int16_t *dst, uint32_t ndst, uint32_t dst_rate) {
    if (!src || !dst || nsrc == 0 || ndst == 0 || src_rate == 0 || dst_rate == 0) return 0;
    uint64_t step = ((uint64_t)src_rate << 16) / dst_rate; if (step == 0) step = 1;
    uint64_t out_frames = ((uint64_t)nsrc << 16) / step; /* how many dst frames fit in nsrc source frames */
    uint32_t n = ndst < out_frames ? ndst : (uint32_t)out_frames;
    uint64_t pos = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t idx = (uint32_t)(pos >> 16), frac = (uint32_t)(pos & 0xFFFFu);
        int32_t a = src[idx < nsrc ? idx : nsrc - 1];
        int32_t b = src[(idx + 1) < nsrc ? idx + 1 : nsrc - 1];
        dst[i] = (int16_t)(a + (((int64_t)(b - a) * frac) >> 16));
        pos += step;
    }
    return n;
}

/* ---------------- R11: software mixer ---------------- */
static inline int16_t sat16(int32_t v) { return v > 32767 ? (int16_t)32767 : (v < -32768 ? (int16_t)-32768 : (int16_t)v); }

void vg_mix_init(VgAudioMixer *m, uint32_t out_rate) { memset(m, 0, sizeof(*m)); m->out_rate = out_rate ? out_rate : 48000; vg_pcm_init(&m->ring); }
int vg_mix_play(VgAudioMixer *m, const int16_t *pcm, uint32_t frames, uint32_t rate, int loop, int gain_q8, int pan_q8) {
    if (!m || !pcm || frames == 0 || rate == 0) return -1;
    for (int i = 0; i < VG_MIX_MAX_VOICES; i++) if (!m->voices[i].active) {
        VgMixVoice *v = &m->voices[i]; memset(v, 0, sizeof(*v));
        v->active = 1; v->loop = loop ? 1 : 0; v->pcm = (int16_t *)pcm; v->frames = frames; v->pos16 = 0; v->step16 = (uint32_t)(((uint64_t)rate << 16) / (m->out_rate ? m->out_rate : 48000));
        v->gain_q8 = gain_q8 < 0 ? 0 : (gain_q8 > 256 ? 256 : gain_q8); v->pan_q8 = pan_q8 < -256 ? -256 : (pan_q8 > 256 ? 256 : pan_q8);
        return i;
    }
    return -1;
}
void vg_mix_stop(VgAudioMixer *m, int voice) { if (m && voice >= 0 && voice < VG_MIX_MAX_VOICES) m->voices[voice].active = 0; }
void vg_mix_stop_all(VgAudioMixer *m) { if (m) for (int i = 0; i < VG_MIX_MAX_VOICES; i++) m->voices[i].active = 0; }
int vg_mix_active_voices(const VgAudioMixer *m) { int n = 0; if (m) for (int i = 0; i < VG_MIX_MAX_VOICES; i++) if (m->voices[i].active) n++; return n; }
int vg_mix_stream_open(VgAudioMixer *m, uint32_t rate, int gain_q8, int pan_q8) {
    if (!m || rate == 0) return -1;
    for (int i = 0; i < VG_MIX_MAX_STREAMS; i++) if (!m->streams[i].active) {
        VgMixStream *s = &m->streams[i]; memset(s, 0, sizeof(*s));
        s->active = 1; s->rate = rate; s->gain_q8 = gain_q8 < 0 ? 0 : (gain_q8 > 256 ? 256 : gain_q8); s->pan_q8 = pan_q8 < -256 ? -256 : (pan_q8 > 256 ? 256 : pan_q8);
        return i;
    }
    return -1;
}
uint32_t vg_mix_stream_write(VgAudioMixer *m, const int16_t *samples, uint32_t n) { return m ? vg_pcm_write(&m->ring, samples, n) : 0; }
void vg_mix_stream_close(VgAudioMixer *m, int stream) { if (m && stream >= 0 && stream < VG_MIX_MAX_STREAMS) m->streams[stream].active = 0; }

static void mix_accum(int32_t *accL, int32_t *accR, int32_t v, int gain_q8, int pan_q8) {
    /* left gain = (256 - pan)/256, right gain = (256 + pan)/256, both scaled by gain_q8/256 (pan -256..+256) */
    int64_t base = (int64_t)v * gain_q8;
    *accL += (int32_t)(base * (256 - pan_q8) / (256 * 256));
    *accR += (int32_t)(base * (256 + pan_q8) / (256 * 256));
}
uint32_t vg_mix_render(VgAudioMixer *m, int16_t *out_stereo, uint32_t frames) {
    if (!m || !out_stereo || frames == 0) return 0;
    uint32_t out_rate = m->out_rate ? m->out_rate : 48000;
    uint32_t done = 0;
    while (done < frames) {
        uint32_t chunk = frames - done; if (chunk > 256) chunk = 256;
        int32_t accL[256], accR[256]; memset(accL, 0, chunk * sizeof(int32_t)); memset(accR, 0, chunk * sizeof(int32_t));
        for (int vi = 0; vi < VG_MIX_MAX_VOICES; vi++) {
            VgMixVoice *v = &m->voices[vi]; if (!v->active) continue;
            for (uint32_t k = 0; k < chunk; k++) {
                if ((v->pos16 >> 16) >= v->frames) {
                    if (v->loop) v->pos16 %= (v->frames << 16);
                    else { v->active = 0; break; }
                }
                uint32_t idx = v->pos16 >> 16; uint32_t frac = v->pos16 & 0xFFFFu;
                uint32_t idx2 = idx + 1; if (idx2 >= v->frames) idx2 = v->loop ? 0 : idx;
                int32_t a = v->pcm[idx], b = v->pcm[idx2];
                int32_t s = a + (int32_t)(((int64_t)(b - a) * frac) >> 16);
                mix_accum(&accL[k], &accR[k], s, v->gain_q8, v->pan_q8);
                v->pos16 += v->step16; v->frames_mixed++;
            }
        }
        /* streaming voices: interpolate from the PCM ring (st->last = sample at floor(pos), next sample pulled lazily) */
        for (int si = 0; si < VG_MIX_MAX_STREAMS; si++) {
            VgMixStream *st = &m->streams[si]; if (!st->active) continue;
            uint64_t step = ((uint64_t)st->rate << 16) / out_rate; if (step == 0) step = 1;
            for (uint32_t k = 0; k < chunk; k++) {
                if (!st->have_last) { if (vg_pcm_read(&m->ring, &st->last, 1) != 1) break; st->have_last = 1; st->have_next = 0; st->pos16 = 0; }
                if (!st->have_next) { if (vg_pcm_read(&m->ring, &st->next, 1) != 1) break; st->have_next = 1; }
                int32_t a = st->last, b = st->next, frac = (int32_t)(st->pos16 & 0xFFFFu);
                int32_t s = a + (int32_t)(((int64_t)(b - a) * frac) >> 16);
                mix_accum(&accL[k], &accR[k], s, st->gain_q8, st->pan_q8);
                st->pos16 += (uint32_t)step;
                int starved = 0;
                while (st->pos16 >= 65536u) {
                    st->pos16 -= 65536u;
                    if (!st->have_next) { starved = 1; break; }
                    st->last = st->next; st->have_next = 0;
                    if (vg_pcm_read(&m->ring, &st->next, 1) == 1) st->have_next = 1; else { starved = 1; break; }
                }
                if (starved) break;
            }
        }
        for (uint32_t k = 0; k < chunk; k++) {
            int32_t l = accL[k], r = accR[k];
            if (l > 32767 || l < -32768 || r > 32767 || r < -32768) m->clipped++;
            if (l > m->peak_abs) m->peak_abs = l; if (-l > m->peak_abs) m->peak_abs = -l;
            if (r > m->peak_abs) m->peak_abs = r; if (-r > m->peak_abs) m->peak_abs = -r;
            out_stereo[(done + k) * 2] = sat16(l); out_stereo[(done + k) * 2 + 1] = sat16(r);
        }
        done += chunk;
    }
    m->total_frames += frames;
    return done;
}

/* ---------------- R11: DirectSound buffer model ---------------- */
int vg_ds_init(VgDsBuffer *b, uint32_t frames_cap, uint32_t rate) {
    if (!b || frames_cap == 0) return -1;
    memset(b, 0, sizeof(*b));
    b->data = (int16_t *)calloc(frames_cap, sizeof(int16_t)); if (!b->data) return -1;
    b->frames_cap = frames_cap; b->rate = rate ? rate : 44100; b->gain_q8 = 256;
    return 0;
}
void vg_ds_free(VgDsBuffer *b) { if (!b) return; free(b->data); b->data = NULL; b->frames_cap = 0; }
int vg_ds_lock(VgDsBuffer *b, uint32_t offset, uint32_t frames, int16_t **p1, uint32_t *n1, int16_t **p2, uint32_t *n2) {
    if (!b || !b->data || frames == 0 || frames > b->frames_cap) return -1;
    if (b->locked) return -2; /* previous lock not unlocked yet */
    uint32_t off = offset % b->frames_cap;
    uint32_t first = b->frames_cap - off; if (first > frames) first = frames;
    uint32_t second = frames - first;
    b->locked = frames; b->lock_offset = off; b->lock_calls++;
    if (p1) *p1 = b->data + off; if (n1) *n1 = first;
    if (p2) *p2 = second ? b->data : NULL; if (n2) *n2 = second;
    return 0;
}
int vg_ds_unlock(VgDsBuffer *b, uint32_t frames) {
    if (!b || !b->data) return -1;
    if (frames == 0 || frames > b->locked) frames = b->locked;
    b->write_pos = (b->lock_offset + frames) % b->frames_cap; /* write cursor advances past the committed bytes */
    uint32_t room = b->frames_cap - b->filled;
    if (frames > room) { b->filled = b->frames_cap; } else b->filled += frames;
    b->locked = 0;
    return (int)frames;
}
void vg_ds_play(VgDsBuffer *b, int looping, int gain_q8, int pan_q8, int reset) {
    if (!b || !b->data) return;
    b->looping = looping ? 1 : 0; b->gain_q8 = gain_q8 < 0 ? 0 : (gain_q8 > 256 ? 256 : gain_q8); b->pan_q8 = pan_q8 < -256 ? -256 : (pan_q8 > 256 ? 256 : pan_q8);
    if (reset) { b->play_pos = 0; b->pos16 = 0; b->loop_start = 0; b->loop_end = b->filled; }
    else if (b->loop_end < b->filled) b->loop_end = b->filled;
    b->playing = 1;
}
void vg_ds_stop(VgDsBuffer *b) { if (b) { b->playing = 0; b->pos16 = 0; } }
static void ds_next_frame(VgDsBuffer *b) {
    if (b->filled == 0) {
        if (b->looping && b->loop_end > b->loop_start && b->loop_end <= b->frames_cap) { b->play_pos = b->loop_start; b->filled = b->loop_end - b->loop_start; b->pos16 = 0; }
        else { b->playing = 0; b->underruns++; }
        return;
    }
    b->play_pos = (b->play_pos + 1) % b->frames_cap;
    b->filled--; b->frames_played++;
}
uint32_t vg_ds_mix(VgDsBuffer **bufs, int nbufs, int16_t *out_stereo, uint32_t frames, uint32_t out_rate) {
    if (!bufs || nbufs <= 0 || !out_stereo || frames == 0 || out_rate == 0) return 0;
    for (uint32_t i = 0; i < frames; i++) {
        int32_t L = 0, R = 0;
        for (int bi = 0; bi < nbufs; bi++) {
            VgDsBuffer *b = bufs[bi]; if (!b || !b->data || !b->playing) continue;
            if (b->filled == 0) { ds_next_frame(b); if (!b->playing) continue; }
            uint64_t step = ((uint64_t)b->rate << 16) / out_rate; if (step == 0) step = 1;
            uint32_t idx = b->play_pos;
            uint32_t idx2 = (idx + 1) % b->frames_cap; if (b->filled <= 1) idx2 = idx;
            int32_t a = b->data[idx], c = b->data[idx2];
            int32_t frac = (int32_t)(b->pos16 & 0xFFFFu);
            int32_t s = a + (int32_t)(((int64_t)(c - a) * frac) >> 16);
            mix_accum(&L, &R, s, b->gain_q8, b->pan_q8);
            uint64_t np = (uint64_t)b->pos16 + step;
            while (np >= 65536u && b->playing) { np -= 65536u; ds_next_frame(b); }
            b->pos16 = (uint32_t)np;
        }
        out_stereo[i * 2] = sat16(L); out_stereo[i * 2 + 1] = sat16(R);
    }
    return frames;
}

/* ---------------- R11: DirectInput state model ---------------- */
static VgDiState g_di_shared;
VgDiState *vg_di_shared(void) { return &g_di_shared; }
void vg_di_init(VgDiState *s) { if (s) memset(s, 0, sizeof(*s)); }
void vg_di_set_key(VgDiState *s, uint32_t dik, int down) {
    if (!s || dik >= VG_DI_KEY_COUNT) return;
    uint8_t nd = down ? 1 : 0;
    if (s->cur[dik] != nd) s->pending[dik] = 1;
    s->cur[dik] = nd;
}
int vg_di_key_down(const VgDiState *s, uint32_t dik) { return s && dik < VG_DI_KEY_COUNT && s->cur[dik]; }
int vg_di_key_pressed(const VgDiState *s, uint32_t dik) { return s && dik < VG_DI_KEY_COUNT && s->pending[dik] && s->cur[dik]; }
int vg_di_key_released(const VgDiState *s, uint32_t dik) { return s && dik < VG_DI_KEY_COUNT && s->pending[dik] && !s->cur[dik]; }
void vg_di_set_vk(VgDiState *s, uint32_t vk, int down) {
    if (!s || vk >= VG_DI_KEY_COUNT) return;
    uint8_t nd = down ? 1 : 0;
    if (nd && !s->vk[vk]) s->vk_pressed[vk] = 1;
    s->vk[vk] = nd;
}
int vg_di_vk_down(const VgDiState *s, uint32_t vk) { return s && vk < VG_DI_KEY_COUNT && s->vk[vk]; }
int vg_di_vk_pressed(VgDiState *s, uint32_t vk) { if (!s || vk >= VG_DI_KEY_COUNT || !s->vk_pressed[vk]) return 0; s->vk_pressed[vk] = 0; return 1; }
void vg_di_set_axis(VgDiState *s, int index, int32_t value) { if (s && index >= 0 && index < VG_DI_AXIS_COUNT) s->axis[index] = value < -1000 ? -1000 : (value > 1000 ? 1000 : value); }
void vg_di_set_buttons(VgDiState *s, uint32_t mask) { if (s) s->buttons = mask; }
void vg_di_poll(VgDiState *s) {
    if (!s) return;
    memcpy(s->prev, s->cur, sizeof(s->prev)); memset(s->pending, 0, sizeof(s->pending));
    s->buttons_prev = s->buttons; s->poll_count++;
}
int vg_di_read_keyboard(const VgDiState *s, uint8_t out[VG_DI_KEY_COUNT]) {
    if (!s || !out) return 0;
    int down = 0; for (int i = 0; i < VG_DI_KEY_COUNT; i++) { out[i] = s->cur[i] ? 0x80 : 0; if (s->cur[i]) down++; }
    return down;
}

/* ---------------- R11: RIFF WAVE parser ---------------- */
static uint32_t rd32le(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint16_t rd16le(const uint8_t *p) { return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8)); }
int vg_wav_parse(const uint8_t *data, size_t len, VgWavInfo *out) {
    if (!data || !out) return -1;
    memset(out, 0, sizeof(*out));
    if (len < 12 || memcmp(data, "RIFF", 4) != 0 || memcmp(data + 8, "WAVE", 4) != 0) return -2;
    size_t p = 12; int have_fmt = 0;
    while (p + 8 <= len) {
        const uint8_t *ck = data + p; uint32_t sz = rd32le(ck + 4); size_t body = p + 8;
        if (body + sz > len) sz = (uint32_t)(len - body); /* tolerate truncated final chunk */
        if (memcmp(ck, "fmt ", 4) == 0 && sz >= 16) {
            out->format_tag = rd16le(data + body); out->channels = rd16le(data + body + 2); out->rate = rd32le(data + body + 4);
            out->block_align = rd16le(data + body + 12); out->bits = rd16le(data + body + 14); have_fmt = 1;
        } else if (memcmp(ck, "data", 4) == 0) {
            out->data_offset = (uint32_t)body; out->data_bytes = sz;
        }
        size_t adv = (size_t)sz + (sz & 1u);
        if (body + adv <= p) break;
        p = body + adv;
    }
    if (!have_fmt || out->channels == 0 || out->rate == 0 || out->block_align == 0) return -3;
    if (out->data_bytes == 0) return -4;
    out->frames = out->data_bytes / out->block_align;
    return 0;
}

/* ---------------- R12: VgAudioHost (C4 ring/mixer -> AVAudioEngine pull source) ---------------- */
VgAudioHost *vg_audio_host_create(uint32_t out_rate) {
    VgAudioHost *h = (VgAudioHost *)calloc(1, sizeof(VgAudioHost)); if (!h) return NULL;
    h->out_rate = out_rate ? out_rate : 48000u; h->stream = -1; h->stream_open = 0;
    vg_mix_init(&h->mixer, h->out_rate);
    return h;
}
void vg_audio_host_destroy(VgAudioHost *h) {
    if (!h) return;
    for (int i = 0; i < VG_MIX_MAX_VOICES; i++) { free(h->clip[i]); h->clip[i] = NULL; }
    free(h);
}
int vg_audio_host_play_pcm(VgAudioHost *h, const int16_t *mono, uint32_t frames, uint32_t src_rate, int loop, int gain_q8, int pan_q8) {
    if (!h || !mono || frames == 0) return -1;
    int16_t *copy = (int16_t *)malloc((size_t)frames * sizeof(int16_t)); if (!copy) return -1;
    memcpy(copy, mono, (size_t)frames * sizeof(int16_t));
    int v = vg_mix_play(&h->mixer, copy, frames, src_rate ? src_rate : h->out_rate, loop, gain_q8, pan_q8);
    if (v < 0 || v >= VG_MIX_MAX_VOICES) { free(copy); return -1; }
    if (h->clip[v]) free(h->clip[v]);
    h->clip[v] = copy;
    return v;
}
uint32_t vg_audio_host_ring_write(VgAudioHost *h, const int16_t *mono, uint32_t n) {
    if (!h || !mono || n == 0) return 0;
    if (!h->stream_open) { h->stream = vg_mix_stream_open(&h->mixer, h->out_rate, 256, 0); h->stream_open = h->stream >= 0; if (!h->stream_open) return 0; }
    return vg_mix_stream_write(&h->mixer, mono, n);
}
uint32_t vg_audio_host_pull_s16(VgAudioHost *h, int16_t *out_stereo, uint32_t frames) {
    if (!h || !out_stereo || frames == 0) return 0;
    uint32_t n = vg_mix_render(&h->mixer, out_stereo, frames);
    h->pulls++; h->frames_pulled += n;
    if (h->mixer.peak_abs > (int32_t)h->peak_abs) h->peak_abs = (uint32_t)h->mixer.peak_abs;
    return n;
}
uint32_t vg_audio_host_pull_f32(VgAudioHost *h, float *out_interleaved, uint32_t frames) {
    if (!h || !out_interleaved || frames == 0) return 0;
    if (frames > 2048u) frames = 2048u; /* AVAudioSourceNode render quantum is 512 frames; 2048 covers larger buffers */
    int16_t tmp[4096];
    uint32_t n = vg_mix_render(&h->mixer, tmp, frames);
    for (uint32_t i = 0; i < n * 2u; i++) out_interleaved[i] = (float)tmp[i] * (1.0f / 32768.0f);
    h->pulls++; h->frames_pulled += n;
    if (h->mixer.peak_abs > (int32_t)h->peak_abs) h->peak_abs = (uint32_t)h->mixer.peak_abs;
    return n;
}
void vg_audio_host_stats(const VgAudioHost *h, uint64_t *pulls, uint64_t *frames, uint32_t *active_voices, uint32_t *peak_abs) {
    if (!h) { if (pulls) *pulls = 0; if (frames) *frames = 0; if (active_voices) *active_voices = 0; if (peak_abs) *peak_abs = 0; return; }
    if (pulls) *pulls = h->pulls; if (frames) *frames = h->frames_pulled;
    if (active_voices) *active_voices = (uint32_t)vg_mix_active_voices(&h->mixer);
    if (peak_abs) *peak_abs = h->peak_abs;
}
