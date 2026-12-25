/* gfx_bridge.h — C3 graphics bridge skeleton: GDI/DirectDraw/D3D7/9/10/11(DXGI) → Metal command plan. C99. */
#ifndef VG_GFX_BRIDGE_H
#define VG_GFX_BRIDGE_H
#include <stdint.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef enum { VG_GFX_GDI = 0, VG_GFX_DDRAW, VG_GFX_D3D7, VG_GFX_D3D8, VG_GFX_D3D9, VG_GFX_D3D10, VG_GFX_D3D11, VG_GFX_OPENGL, VG_GFX_API_COUNT } VgGfxApi;
typedef enum { VG_BACKEND_NONE = 0, VG_BACKEND_METAL_NATIVE, VG_BACKEND_DXVK_MOLTENVK, VG_BACKEND_ANGLE_METAL, VG_BACKEND_SOFT_RASTER } VgGfxBackend;
typedef enum { VG_GFX_CMD_CREATE_SURFACE = 1, VG_GFX_CMD_UPLOAD_TEXTURE, VG_GFX_CMD_DRAW_SPRITE, VG_GFX_CMD_STRETCH_BLIT, VG_GFX_CMD_PRESENT, VG_GFX_CMD_SET_SCISSOR, VG_GFX_CMD_CLEAR } VgGfxCmdKind;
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
    uint32_t flags;
} VgGfxCmd;
#define VG_GFX_MAX_CMDS 256
typedef struct VgGfxPlan {
    VgGfxApi api; VgGfxBackend backend;
    VgGfxCmd cmds[VG_GFX_MAX_CMDS]; int ncmds; int overflow;
    uint32_t next_surface_id, next_texture_id;
    uint32_t stats[8]; /* count per VgGfxCmdKind */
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
/* Text summary of plan execution (what a Metal/CAMetalLayer backend would do). */
int vg_gfx_plan_describe(const VgGfxPlan *p, char *out, size_t cap);
/* Capability summary text for diagnostics page. */
int vg_gfx_caps_text(char *out, size_t cap);
#ifdef __cplusplus
}
#endif
#endif
