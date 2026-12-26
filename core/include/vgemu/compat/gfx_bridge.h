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
} VgGfxExecutor;
void vg_gfx_exec_init(VgGfxExecutor *ex);
void vg_gfx_exec_free(VgGfxExecutor *ex);
/* Stage source pixels for texture id (slot = id % VG_GFX_MAX_TEXTURES); copied into the slot. */
int  vg_gfx_exec_stage_texture(VgGfxExecutor *ex, uint32_t tex_id, const uint32_t *px, uint32_t w, uint32_t h);
/* Execute every command in the plan on the executor. Returns number of commands run, or negative on bad args. */
int  vg_gfx_exec_run(VgGfxExecutor *ex, const VgGfxPlan *plan);
/* One-line ASCII state summary (stats, hashes) for diagnostics/logs. */
int  vg_gfx_exec_describe(const VgGfxExecutor *ex, char *out, size_t cap);
#ifdef __cplusplus
}
#endif
#endif
