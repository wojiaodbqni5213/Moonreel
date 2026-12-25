/* gfx_bridge.c — C3 graphics bridge skeleton implementation (capability table + command plan). C99. */
#include "vgemu/compat/gfx_bridge.h"
#include <stdio.h>
#include <string.h>

static const VgGfxCaps g_caps[VG_GFX_API_COUNT] = {
    /* GDI */ { "GDI", VG_BACKEND_SOFT_RASTER, "GDI -> CPU RGBA surface (StretchDIBits/BitBlt) -> Metal texture.replace (reuse Moonreel MetalRenderer damage path)", VG_BACKEND_SOFT_RASTER, "self-written", 1 },
    /* DDRAW */ { "DirectDraw", VG_BACKEND_SOFT_RASTER, "DirectDraw surfaces/Blit -> CPU surfaces -> Metal blit; colorkey/ROP2/3 emulated on CPU", VG_BACKEND_SOFT_RASTER, "self-written (DXVK ddraw zlib optional, not needed for 2D)", 1 },
    /* D3D7 */ { "Direct3D 7", VG_BACKEND_DXVK_MOLTENVK, "D3D7 fixed-function -> translate to Metal pipeline (or D8VK/DXVK zlib -> MoltenVK Apache-2.0)", VG_BACKEND_NONE, "DXVK zlib, MoltenVK Apache-2.0 (evaluated)", 2 },
    /* D3D8 */ { "Direct3D 8", VG_BACKEND_DXVK_MOLTENVK, "D3D8 -> d3d8.dll from DXVK(zlib) -> Vulkan -> MoltenVK(Apache-2.0) -> Metal", VG_BACKEND_NONE, "DXVK zlib, MoltenVK Apache-2.0 (evaluated)", 2 },
    /* D3D9 */ { "Direct3D 9", VG_BACKEND_DXVK_MOLTENVK, "D3D9 -> DXVK d3d9.dll(zlib) -> Vulkan -> MoltenVK(Apache-2.0) -> Metal", VG_BACKEND_NONE, "DXVK zlib, MoltenVK Apache-2.0 (evaluated)", 2 },
    /* D3D10 */ { "Direct3D 10", VG_BACKEND_DXVK_MOLTENVK, "D3D10 -> DXVK d3d10core(zlib) -> MoltenVK; D3D10 feature level subset of D3D11", VG_BACKEND_NONE, "DXVK zlib, MoltenVK Apache-2.0 (evaluated)", 2 },
    /* D3D11 */ { "Direct3D 11 (DXGI)", VG_BACKEND_DXVK_MOLTENVK, "D3D11 -> DXVK d3d11(zlib) -> MoltenVK(Apache-2.0) -> Metal; shaders via SPIRV-Cross (Apache-2.0). Alternative: ANGLE(BSD-3) for GLES/EGL only", VG_BACKEND_NONE, "DXVK zlib, MoltenVK Apache-2.0, SPIRV-Cross Apache-2.0, ANGLE BSD-3 (evaluated)", 2 },
    /* OPENGL */ { "OpenGL 1.x-4.x", VG_BACKEND_ANGLE_METAL, "OpenGL -> ANGLE(BSD-3) GLES backend -> Metal (ANGLE Metal backend), or legacy GL 1.1 fixed pipeline on CPU", VG_BACKEND_NONE, "ANGLE BSD-3-Clause (evaluated)", 2 },
};
const VgGfxCaps *vg_gfx_caps(VgGfxApi api) { return (int)api >= 0 && api < VG_GFX_API_COUNT ? &g_caps[api] : NULL; }
void vg_gfx_plan_init(VgGfxPlan *p, VgGfxApi api, VgGfxBackend backend) { memset(p, 0, sizeof(*p)); p->api = api; p->backend = backend; p->next_surface_id = 1; p->next_texture_id = 1; }
int vg_gfx_plan_push(VgGfxPlan *p, const VgGfxCmd *c) {
    if (p->ncmds >= VG_GFX_MAX_CMDS) { p->overflow = 1; return -1; }
    p->cmds[p->ncmds++] = *c; if (c->kind < 8) p->stats[c->kind]++; return (int)c->kind;
}
static int emit(VgGfxPlan *p, uint32_t kind, uint32_t tex, uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh, uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh) {
    VgGfxCmd c; memset(&c, 0, sizeof(c)); c.kind = kind; c.texture_id = tex; c.src_x = sx; c.src_y = sy; c.src_w = sw; c.src_h = sh; c.dst_x = dx; c.dst_y = dy; c.dst_w = dw; c.dst_h = dh;
    return vg_gfx_plan_push(p, &c);
}
int vg_gfx_emit_create_surface(VgGfxPlan *p, uint32_t w, uint32_t h) { return emit(p, VG_GFX_CMD_CREATE_SURFACE, p->next_surface_id++, 0, 0, w, h, 0, 0, w, h); }
int vg_gfx_emit_upload_texture(VgGfxPlan *p, uint32_t w, uint32_t h) { return emit(p, VG_GFX_CMD_UPLOAD_TEXTURE, p->next_texture_id++, 0, 0, w, h, 0, 0, w, h); }
int vg_gfx_emit_blit(VgGfxPlan *p, uint32_t tex, uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh) { return emit(p, VG_GFX_CMD_DRAW_SPRITE, tex, 0, 0, dw, dh, dx, dy, dw, dh); }
int vg_gfx_emit_stretch_dibits(VgGfxPlan *p, uint32_t tex, uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh, uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh) { return emit(p, VG_GFX_CMD_STRETCH_BLIT, tex, sx, sy, sw, sh, dx, dy, dw, dh); }
int vg_gfx_emit_present(VgGfxPlan *p) { return emit(p, VG_GFX_CMD_PRESENT, 0, 0, 0, 0, 0, 0, 0, 0, 0); }
int vg_gfx_plan_describe(const VgGfxPlan *p, char *out, size_t cap) {
    const VgGfxCaps *caps = vg_gfx_caps(p->api);
    int n = snprintf(out, cap, "plan api=%s backend=%d cmds=%d create=%u upload=%u sprite=%u stretch=%u present=%u%s", caps ? caps->api_name : "?", (int)p->backend, p->ncmds,
        p->stats[VG_GFX_CMD_CREATE_SURFACE], p->stats[VG_GFX_CMD_UPLOAD_TEXTURE], p->stats[VG_GFX_CMD_DRAW_SPRITE], p->stats[VG_GFX_CMD_STRETCH_BLIT], p->stats[VG_GFX_CMD_PRESENT], p->overflow ? " OVERFLOW" : "");
    return n;
}
int vg_gfx_caps_text(char *out, size_t cap) {
    int n = 0;
    for (int i = 0; i < VG_GFX_API_COUNT; i++) { int k = snprintf(out + n, cap > (size_t)n ? cap - (size_t)n : 0, "%s: %s\n", g_caps[i].api_name, g_caps[i].primary_how); if (k < 0) break; n += k; }
    return n;
}
