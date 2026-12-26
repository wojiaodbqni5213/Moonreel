/* gfx_bridge.h — C3 graphics bridge: GDI/DirectDraw/D3D7/9/10/11(DXGI) capability table → Metal command plan,
 * plus (R11) a real CPU RGBA8888 soft-raster executor for the 2D subset (GDI/DirectDraw/GDI+ style blits):
 * surface/texture store, clear, fill, scissor, colorkey/alpha/additive blit, nearest stretch-blit, present hash.
 * The executor is what the Win32 GDI shims (CreateDIBSection/BitBlt/StretchDIBits) land their pixels in, and what
 * the Metal/CAMetalLayer backend would upload a presented frame from. C99. Original project code; no third-party code.
 */
#ifndef VG_GFX_BRIDGE_H
#define VG_GFX_BRIDGE_H
#include <stdint.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef enum { VG_GFX_GDI = 0, VG_GFX_DDRAW, VG_GFX_D3D7, VG_GFX_D3D8, VG_GFX_D3D9, VG_GFX_D3D10, VG_GFX_D3D11, VG_GFX_OPENGL, VG_GFX_API_COUNT } VgGfxApi;
typedef enum { VG_BACKEND_NONE = 0, VG_BACKEND_METAL_NATIVE, VG_BACKEND_DXVK_MOLTENVK, VG_BACKEND_ANGLE_METAL, VG_BACKEND_SOFT_RASTER } VgGfxBackend;
typedef enum { VG_GFX_CMD_CREATE_SURFACE = 1, VG_GFX_CMD_UPLOAD_TEXTURE, VG_GFX_CMD_DRAW_SPRITE, VG_GFX_CMD_STRETCH_BLIT, VG_GFX_CMD_PRESENT, VG_GFX_CMD_SET_SCISSOR, VG_GFX_CMD_CLEAR, VG_GFX_CMD_FILL_RECT } VgGfxCmdKind;
/* command flags (R11) */
#define VG_GFX_FLAG_COLORKEY 1u  /* skip source pixels equal to cmd.colorkey (DirectDraw/GDI colorkey transparency) */
#define VG_GFX_FLAG_ALPHA    2u  /* alpha-blend source over destination using the source pixel's A byte */
#define VG_GFX_FLAG_ADD      4u  /* additive blend (saturating), e.g. DirectDraw DDBLTFX / GDI+ additive */
typedef struct VgGfxCaps {
    const char *api_name;
    VgGfxBackend primary;      /* recommended backend on iOS */
    const char *primary_how;   /* short strategy */
    VgGfxBackend windows_host; /* what the Windows prototype uses */
    const char *license_note;  /* third-party license note (evaluated, not linked) */
    int emulation_feasible;    /* 0=not planned, 1=partial via CPU/2D, 2=needs heavy translation */
} VgGfxCaps;
typedef struct VgGfxCmd {
    uint32_t kind;             /* VgGfxCmdKind */
    uint32_t dst_x, dst_y, dst_w, dst_h;
    uint32_t src_x, src_y, src_w, src_h;
    uint32_t texture_id;
    uint32_t flags;            /* VG_GFX_FLAG_* */
    uint32_t color;            /* R11: CLEAR / FILL_RECT colour 0xAARRGGBB */
    uint32_t colorkey;         /* R11: colorkey colour for VG_GFX_FLAG_COLORKEY */
} VgGfxCmd;
#define VG_GFX_MAX_CMDS 256
#define VG_GFX_STAT_KINDS 12
typedef struct VgGfxPlan {
    VgGfxApi api; VgGfxBackend backend;
    VgGfxCmd cmds[VG_GFX_MAX_CMDS]; int ncmds; int overflow;
    uint32_t next_surface_id, next_texture_id;
    uint32_t stats[VG_GFX_STAT_KINDS]; /* count per VgGfxCmdKind */
} VgGfxPlan;

const VgGfxCaps *vg_gfx_caps(VgGfxApi api);
void vg_gfx_plan_init(VgGfxPlan *p, VgGfxApi api, VgGfxBackend backend);
int vg_gfx_plan_push(VgGfxPlan *p, const VgGfxCmd *c);
/* Synthetic translations of common beats into a Metal-friendly ordered command list. */
int vg_gfx_emit_create_surface(VgGfxPlan *p, uint32_t w, uint32_t h);
int vg_gfx_emit_upload_texture(VgGfxPlan *p, uint32_t w, uint32_t h);
int vg_gfx_emit_blit(VgGfxPlan *p, uint32_t tex, uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh);
int vg_gfx_emit_stretch_dibits(VgGfxPlan *p, uint32_t tex, uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh, uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh);
int vg_gfx_emit_present(VgGfxPlan *p);
/* R11 emitters: explicit clear/fill/scissor + coloured-key blit. */
int vg_gfx_emit_clear(VgGfxPlan *p, uint32_t argb);
int vg_gfx_emit_fill_rect(VgGfxPlan *p, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t argb);
int vg_gfx_emit_set_scissor(VgGfxPlan *p, uint32_t x, uint32_t y, uint32_t w, uint32_t h);
int vg_gfx_emit_blit_keyed(VgGfxPlan *p, uint32_t tex, uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh, uint32_t colorkey);
/* Text summary of plan execution (what a Metal/CAMetalLayer backend would do). */
int vg_gfx_plan_describe(const VgGfxPlan *p, char *out, size_t cap);
/* Capability summary text for diagnostics page. */
int vg_gfx_caps_text(char *out, size_t cap);

/* ---------------- R11: CPU RGBA8888 surface + soft-raster executor ---------------- */
typedef struct VgGfxSurface { uint32_t w, h; uint32_t *px; } VgGfxSurface; /* pixel = 0xAARRGGBB, row-major */
int  vg_gfx_surface_init(VgGfxSurface *s, uint32_t w, uint32_t h);
void vg_gfx_surface_free(VgGfxSurface *s);
void vg_gfx_surface_clear(VgGfxSurface *s, uint32_t argb);
void vg_gfx_surface_fill_rect(VgGfxSurface *s, int x, int y, int w, int h, uint32_t argb);
uint32_t vg_gfx_surface_get(const VgGfxSurface *s, int x, int y);   /* 0 when out of bounds */
void vg_gfx_surface_put(VgGfxSurface *s, int x, int y, uint32_t argb);
uint32_t vg_gfx_surface_hash(const VgGfxSurface *s);                /* FNV-1a 32 over width, height and pixels */
/* Scaled blit with optional colorkey/alpha/additive blending. Returns pixels written. */
uint32_t vg_gfx_surface_blit(VgGfxSurface *dst, int dx, int dy, int dw, int dh,
                             const VgGfxSurface *src, int sx, int sy, int sw, int sh,
                             uint32_t flags, uint32_t colorkey);
/* ROP-style copy between two surfaces (GDI BitBlt subset): rop = 0x00CC0020 SRCCOPY, 0x00660046 SRCINVERT,
 * 0x00330008 NOTSRCCOPY, 0x00000042 BLACKNESS, 0x00FF0062 WHITENESS, 0x00F00021 PATCOPY (uses pat argb).
 * Returns pixels written, or -1 for unsupported rop. */
int vg_gfx_surface_rop(VgGfxSurface *dst, int dx, int dy, int w, int h, const VgGfxSurface *src, int sx, int sy, uint32_t rop, uint32_t pat);

#define VG_GFX_MAX_TEXTURES 16
typedef struct VgGfxTex { uint32_t w, h; uint32_t *px; int present; } VgGfxTex;
typedef struct VgGfxExecStats {
    uint32_t cmds_run, draws, stretch_draws, clears, fills, scissor_sets, skipped_cmds;
    uint64_t pixel_writes, blend_writes, key_skips;
    uint32_t presents, first_hash, last_hash, hash_chain;
} VgGfxExecStats;
typedef struct VgGfxExecutor {
    VgGfxSurface surf;                  /* primary surface / back buffer (created by CREATE_SURFACE) */
    VgGfxTex tex[VG_GFX_MAX_TEXTURES];  /* texture slots: uploaded by UPLOAD_TEXTURE from staged source pixels */
    int has_surface, has_scissor;
    uint32_t scissor_x, scissor_y, scissor_w, scissor_h;
    VgGfxExecStats stats;
    /* R12: snapshot of the last PRESENTed frame (BGRA) - this is the buffer a CAMetalLayer texture.replace upload reads */
    uint32_t *last_frame; uint32_t last_frame_w, last_frame_h, last_frame_hash, last_frame_seq;
} VgGfxExecutor;
void vg_gfx_exec_init(VgGfxExecutor *ex);
void vg_gfx_exec_free(VgGfxExecutor *ex);
/* Stage source pixels for texture id (slot = id % VG_GFX_MAX_TEXTURES); copied into the slot. */
int  vg_gfx_exec_stage_texture(VgGfxExecutor *ex, uint32_t tex_id, const uint32_t *px, uint32_t w, uint32_t h);
/* Execute every command in the plan on the executor. Returns number of commands run, or negative on bad args. */
int  vg_gfx_exec_run(VgGfxExecutor *ex, const VgGfxPlan *plan);
/* One-line ASCII state summary (stats, hashes) for diagnostics/logs. */
int  vg_gfx_exec_describe(const VgGfxExecutor *ex, char *out, size_t cap);

/* ---------------- R12: present -> Metal texture upload hook ---------------- */
/* Upload callback invoked for every PRESENT command that produced a frame: bg, w*h BGRA words (0xAARRGGBB),
 * hash = FNV-1a over the frame. On iOS the Swift hook (VGCompatMetalFrameUploader) copies this into an
 * MTLTexture (bgra8Unorm) / CAMetalLayer drawable; on Windows tests use it to assert the uploaded bytes. */
typedef void (*VgGfxMetalUploadFn)(void *user, const uint32_t *bg, uint32_t w, uint32_t h, uint32_t hash);
typedef struct VgGfxPresentSink {
    VgGfxMetalUploadFn upload; void *user;
    uint32_t uploads;            /* PRESENT frames delivered to the upload hook */
    uint64_t upload_bytes;       /* total bg bytes handed to the hook */
    uint32_t frames_seen;        /* PRESENT commands observed (with or without hook) */
    uint32_t last_w, last_h, last_hash, last_seq;
} VgGfxPresentSink;
void vg_gfx_sink_init(VgGfxPresentSink *s, VgGfxMetalUploadFn fn, void *user);
/* vg_gfx_exec_run + present sink: on PRESENT the frame hash is recorded (fingerprint, unchanged) AND, when a sink
 * with an upload hook is attached, the presented BGRA frame is handed to the hook (Metal texture upload path). */
int  vg_gfx_exec_run_sink(VgGfxExecutor *ex, const VgGfxPlan *plan, VgGfxPresentSink *sink);
/* Copy of the most recently presented BGRA frame (capacity max_px pixels). Returns pixels copied (0 if none). */
uint32_t vg_gfx_exec_last_frame(const VgGfxExecutor *ex, uint32_t *dst, uint32_t max_px);
/* R12 host-hook self-test driver (used by the Swift VGCompatMetalFrameUploader): runs a small 2D plan
 * (8x8 surface: clear, fill, 2x2->4x4 stretch-blit, PRESENT) through an internal executor and upload sink with
 * the supplied upload hook, then reports the presented frame + upload accounting so the host can compare its
 * uploaded texture read-back against the exact pixels (out_px, up to out_cap BGRA words). Returns commands run. */
int  vg_gfx_metal_sink_selftest(VgGfxMetalUploadFn fn, void *user, uint32_t *out_px, uint32_t out_cap,
                                uint32_t *out_w, uint32_t *out_h, uint32_t *out_hash, uint32_t *out_uploads, uint64_t *out_bytes);

/* ---------------- R12: SoftGlyphRaster-compatible C glyph raster + text on C3 surfaces ---------------- */
/* Mirrors core's vgemu::SoftGlyphRaster contract (codepoint, size -> coverage alpha bitmap) for the C99 compat
 * runtime: built-in 5x7 ASCII bitmap font (lowercase maps to uppercase) scaled by nearest-neighbour to `size`. */
#define VG_SOFTGLYPH_MAX 32
typedef struct VgSoftGlyph { int width, height; uint8_t alpha[VG_SOFTGLYPH_MAX * VG_SOFTGLYPH_MAX]; } VgSoftGlyph;
typedef int (*VgSoftGlyphRasterFn)(uint32_t codepoint, int size, VgSoftGlyph *out);
/* C SoftGlyphRaster implementation: fills `out` (coverage 0/255); returns 1 when a glyph was produced. */
int  vg_gfx_softglyph_raster(uint32_t codepoint, int size, VgSoftGlyph *out);
/* Alpha-blend one coverage glyph onto an RGBA8888 surface at (x,y) with colour argb (0xAARRGGBB); returns
 * the number of covered pixels written. */
int  vg_gfx_draw_softglyph(VgGfxSurface *s, const VgSoftGlyph *g, int x, int y, uint32_t argb);
/* Draw ANSI/Latin-1 text through a SoftGlyphRasterFn at (x,y). n>0: exactly n bytes; n<=0: up to NUL.
 * Returns the horizontal advance in pixels (negative on bad args). */
int  vg_gfx_draw_text_raster(VgGfxSurface *s, const char *text, int n, int x, int y, int size, uint32_t argb, VgSoftGlyphRasterFn raster);
/* Text width in pixels for the same arguments (no drawing). */
int  vg_gfx_text_measure(const char *text, int n, int size, VgSoftGlyphRasterFn raster);
#ifdef __cplusplus
}
#endif
#endif
