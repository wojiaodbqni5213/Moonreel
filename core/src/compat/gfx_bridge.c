/* gfx_bridge.c — C3 graphics bridge: capability table + command plan (R10) and CPU RGBA8888 soft-raster
 * executor (R11: surfaces, blits with colorkey/alpha/additive, nearest stretch, scissor, GDI ROPs, present hash).
 * Original project code; no third-party code. C99. */
#include "vgemu/compat/gfx_bridge.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const VgGfxCaps g_caps[VG_GFX_API_COUNT] = {
    /* GDI */ { "GDI", VG_BACKEND_SOFT_RASTER, "GDI -> CPU RGBA surface (StretchDIBits/BitBlt) -> Metal texture.replace (reuse Moonreel MetalRenderer damage path); R11: gdi32 shims land in vg_gfx_surface", VG_BACKEND_SOFT_RASTER, "self-written", 1 },
    /* DDRAW */ { "DirectDraw", VG_BACKEND_SOFT_RASTER, "DirectDraw surfaces/Blit -> CPU surfaces (vg_gfx_surface_blit colorkey/ROP) -> Metal blit; colorkey/ROP2/3 emulated on CPU", VG_BACKEND_SOFT_RASTER, "self-written (DXVK ddraw zlib optional, not needed for 2D)", 1 },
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
    p->cmds[p->ncmds++] = *c; if (c->kind < VG_GFX_STAT_KINDS) p->stats[c->kind]++; return (int)c->kind;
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
/* R11 emitters */
int vg_gfx_emit_clear(VgGfxPlan *p, uint32_t argb) { VgGfxCmd c; memset(&c, 0, sizeof(c)); c.kind = VG_GFX_CMD_CLEAR; c.color = argb; return vg_gfx_plan_push(p, &c); }
int vg_gfx_emit_fill_rect(VgGfxPlan *p, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t argb) { VgGfxCmd c; memset(&c, 0, sizeof(c)); c.kind = VG_GFX_CMD_FILL_RECT; c.dst_x = x; c.dst_y = y; c.dst_w = w; c.dst_h = h; c.color = argb; return vg_gfx_plan_push(p, &c); }
int vg_gfx_emit_set_scissor(VgGfxPlan *p, uint32_t x, uint32_t y, uint32_t w, uint32_t h) { VgGfxCmd c; memset(&c, 0, sizeof(c)); c.kind = VG_GFX_CMD_SET_SCISSOR; c.dst_x = x; c.dst_y = y; c.dst_w = w; c.dst_h = h; return vg_gfx_plan_push(p, &c); }
int vg_gfx_emit_blit_keyed(VgGfxPlan *p, uint32_t tex, uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh, uint32_t colorkey) {
    VgGfxCmd c; memset(&c, 0, sizeof(c)); c.kind = VG_GFX_CMD_DRAW_SPRITE; c.texture_id = tex; c.src_x = 0; c.src_y = 0; c.src_w = dw; c.src_h = dh; c.dst_x = dx; c.dst_y = dy; c.dst_w = dw; c.dst_h = dh;
    c.flags = VG_GFX_FLAG_COLORKEY; c.colorkey = colorkey; return vg_gfx_plan_push(p, &c);
}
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

/* ---------------- R11: CPU RGBA8888 surface ---------------- */
static int surf_ok(const VgGfxSurface *s) { return s && s->px && s->w && s->h; }
int vg_gfx_surface_init(VgGfxSurface *s, uint32_t w, uint32_t h) {
    if (!s) return -1;
    s->w = s->h = 0; s->px = NULL;
    if (w == 0 || h == 0 || (uint64_t)w * h > 64ull * 1024ull * 1024ull) return -1;
    s->px = (uint32_t *)calloc((size_t)w * h, sizeof(uint32_t));
    if (!s->px) return -1;
    s->w = w; s->h = h;
    return 0;
}
void vg_gfx_surface_free(VgGfxSurface *s) { if (!s) return; free(s->px); s->px = NULL; s->w = s->h = 0; }
void vg_gfx_surface_clear(VgGfxSurface *s, uint32_t argb) {
    if (!surf_ok(s)) return;
    for (uint64_t i = 0, n = (uint64_t)s->w * s->h; i < n; i++) s->px[i] = argb;
}
uint32_t vg_gfx_surface_get(const VgGfxSurface *s, int x, int y) {
    if (!surf_ok(s) || x < 0 || y < 0 || (uint32_t)x >= s->w || (uint32_t)y >= s->h) return 0;
    return s->px[(uint32_t)y * s->w + (uint32_t)x];
}
void vg_gfx_surface_put(VgGfxSurface *s, int x, int y, uint32_t argb) {
    if (!surf_ok(s) || x < 0 || y < 0 || (uint32_t)x >= s->w || (uint32_t)y >= s->h) return;
    s->px[(uint32_t)y * s->w + (uint32_t)x] = argb;
}
void vg_gfx_surface_fill_rect(VgGfxSurface *s, int x, int y, int w, int h, uint32_t argb) {
    if (!surf_ok(s) || w <= 0 || h <= 0) return;
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int64_t x1 = (int64_t)x + w, y1 = (int64_t)y + h;
    if (x1 > (int64_t)s->w) x1 = s->w;
    if (y1 > (int64_t)s->h) y1 = s->h;
    for (int yy = y0; yy < (int)y1; yy++) for (int xx = x0; xx < (int)x1; xx++) s->px[(uint32_t)yy * s->w + (uint32_t)xx] = argb;
}
uint32_t vg_gfx_surface_hash(const VgGfxSurface *s) {
    if (!surf_ok(s)) return 0;
    uint32_t h = 2166136261u;
    h = (h ^ s->w) * 16777619u; h = (h ^ s->h) * 16777619u;
    for (uint64_t i = 0, n = (uint64_t)s->w * s->h; i < n; i++) h = (h ^ s->px[i]) * 16777619u;
    return h;
}
static inline uint32_t blend_px(uint32_t d, uint32_t s, uint32_t flags) {
    if (flags & VG_GFX_FLAG_ADD) {
        uint32_t r = ((d & 0xFFu) + (s & 0xFFu)); if (r > 255) r = 255;
        uint32_t g = (((d >> 8) & 0xFFu) + ((s >> 8) & 0xFFu)); if (g > 255) g = 255;
        uint32_t b = (((d >> 16) & 0xFFu) + ((s >> 16) & 0xFFu)); if (b > 255) b = 255;
        return 0xFF000000u | (b << 16) | (g << 8) | r;
    }
    if (flags & VG_GFX_FLAG_ALPHA) {
        uint32_t a = (s >> 24) & 0xFFu;
        if (a == 255) return s | 0xFF000000u;
        if (a == 0) return d;
        uint32_t ia = 255u - a;
        uint32_t r = ((s & 0xFFu) * a + (d & 0xFFu) * ia + 127u) / 255u;
        uint32_t g = (((s >> 8) & 0xFFu) * a + ((d >> 8) & 0xFFu) * ia + 127u) / 255u;
        uint32_t b = (((s >> 16) & 0xFFu) * a + ((d >> 16) & 0xFFu) * ia + 127u) / 255u;
        return 0xFF000000u | (b << 16) | (g << 8) | r;
    }
    return s | 0xFF000000u;
}
static uint32_t blit_core(VgGfxSurface *dst, int dx, int dy, int dw, int dh, const VgGfxSurface *src, int sx, int sy, int sw, int sh, uint32_t flags, uint32_t colorkey, uint32_t *blends, uint32_t *keys) {
    if (!surf_ok(dst) || !surf_ok(src) || dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0) return 0;
    uint32_t written = 0;
    int cx0 = dx < 0 ? 0 : dx, cy0 = dy < 0 ? 0 : dy;
    int64_t cx1 = (int64_t)dx + dw, cy1 = (int64_t)dy + dh;
    if (cx1 > (int64_t)dst->w) cx1 = dst->w;
    if (cy1 > (int64_t)dst->h) cy1 = dst->h;
    for (int yy = cy0; yy < (int)cy1; yy++) {
        int v = (int)(((int64_t)(yy - dy) * sh) / dh); if (v < 0) v = 0; if (v >= sh) v = sh - 1;
        int svy = sy + v; if (svy < 0 || (uint32_t)svy >= src->h) continue;
        for (int xx = cx0; xx < (int)cx1; xx++) {
            int u = (int)(((int64_t)(xx - dx) * sw) / dw); if (u < 0) u = 0; if (u >= sw) u = sw - 1;
            int svx = sx + u; if (svx < 0 || (uint32_t)svx >= src->w) continue;
            uint32_t sp = src->px[(uint32_t)svy * src->w + (uint32_t)svx];
            if ((flags & VG_GFX_FLAG_COLORKEY) && sp == colorkey) { if (keys) (*keys)++; continue; }
            uint32_t *dp = &dst->px[(uint32_t)yy * dst->w + (uint32_t)xx];
            if (flags & (VG_GFX_FLAG_ALPHA | VG_GFX_FLAG_ADD)) { *dp = blend_px(*dp, sp, flags); if (blends) (*blends)++; }
            else *dp = sp | 0xFF000000u;
            written++;
        }
    }
    return written;
}
uint32_t vg_gfx_surface_blit(VgGfxSurface *dst, int dx, int dy, int dw, int dh, const VgGfxSurface *src, int sx, int sy, int sw, int sh, uint32_t flags, uint32_t colorkey) {
    return blit_core(dst, dx, dy, dw, dh, src, sx, sy, sw, sh, flags, colorkey, NULL, NULL);
}
int vg_gfx_surface_rop(VgGfxSurface *dst, int dx, int dy, int w, int h, const VgGfxSurface *src, int sx, int sy, uint32_t rop, uint32_t pat) {
    if (!surf_ok(dst) || w <= 0 || h <= 0) return -1;
    switch (rop) {
    case 0x00CC0020u: case 0x00660046u: case 0x00330008u: /* SRCCOPY, SRCINVERT, NOTSRCCOPY: need src */
        if (!surf_ok(src)) return -1;
        break;
    case 0x00000042u: case 0x00FF0062u: case 0x00F00021u: break; /* BLACKNESS, WHITENESS, PATCOPY */
    default: return -1;
    }
    int x0 = dx < 0 ? 0 : dx, y0 = dy < 0 ? 0 : dy;
    int64_t x1 = (int64_t)dx + w, y1 = (int64_t)dy + h;
    if (x1 > (int64_t)dst->w) x1 = dst->w;
    if (y1 > (int64_t)dst->h) y1 = dst->h;
    int written = 0;
    for (int yy = y0; yy < (int)y1; yy++) for (int xx = x0; xx < (int)x1; xx++) {
        uint32_t *dp = &dst->px[(uint32_t)yy * dst->w + (uint32_t)xx];
        switch (rop) {
        case 0x00CC0020u: { int u = sx + (xx - dx), v = sy + (yy - dy); uint32_t sp = (u >= 0 && v >= 0 && (uint32_t)u < src->w && (uint32_t)v < src->h) ? src->px[(uint32_t)v * src->w + (uint32_t)u] : 0; *dp = sp | 0xFF000000u; break; }
        case 0x00660046u: { int u = sx + (xx - dx), v = sy + (yy - dy); uint32_t sp = (u >= 0 && v >= 0 && (uint32_t)u < src->w && (uint32_t)v < src->h) ? src->px[(uint32_t)v * src->w + (uint32_t)u] : 0; *dp = (*dp ^ sp) | 0xFF000000u; break; }
        case 0x00330008u: { int u = sx + (xx - dx), v = sy + (yy - dy); uint32_t sp = (u >= 0 && v >= 0 && (uint32_t)u < src->w && (uint32_t)v < src->h) ? src->px[(uint32_t)v * src->w + (uint32_t)u] : 0; *dp = (~sp) | 0xFF000000u; break; }
        case 0x00000042u: *dp = 0xFF000000u; break;
        case 0x00FF0062u: *dp = 0xFFFFFFFFu; break;
        default: *dp = pat | 0xFF000000u; break;
        }
        written++;
    }
    return written;
}

/* ---------------- R11: executor over the command plan ---------------- */
void vg_gfx_exec_init(VgGfxExecutor *ex) { if (!ex) return; memset(ex, 0, sizeof(*ex)); }
void vg_gfx_exec_free(VgGfxExecutor *ex) {
    if (!ex) return;
    vg_gfx_surface_free(&ex->surf);
    for (int i = 0; i < VG_GFX_MAX_TEXTURES; i++) { free(ex->tex[i].px); ex->tex[i].px = NULL; ex->tex[i].w = ex->tex[i].h = 0; ex->tex[i].present = 0; }
    free(ex->last_frame); ex->last_frame = NULL; ex->last_frame_w = ex->last_frame_h = ex->last_frame_hash = ex->last_frame_seq = 0;
    ex->has_surface = 0;
}
int vg_gfx_exec_stage_texture(VgGfxExecutor *ex, uint32_t tex_id, const uint32_t *px, uint32_t w, uint32_t h) {
    if (!ex || !px || w == 0 || h == 0 || (uint64_t)w * h > 64ull * 1024ull * 1024ull) return -1;
    VgGfxTex *t = &ex->tex[tex_id % VG_GFX_MAX_TEXTURES];
    uint32_t *np = (uint32_t *)malloc((size_t)w * h * 4u);
    if (!np) return -1;
    memcpy(np, px, (size_t)w * h * 4u);
    free(t->px); t->px = np; t->w = w; t->h = h; t->present = 1;
    return 0;
}
/* Clip rect against the executor scissor (when one is set). Returns 1 when non-empty. */
static int exec_clip(const VgGfxExecutor *ex, int x, int y, int w, int h, int *ox, int *oy, int *ow, int *oh) {
    if (!ex->has_surface || w <= 0 || h <= 0) return 0;
    int64_t x1 = (int64_t)x + w, y1 = (int64_t)y + h;
    if (ex->has_scissor) {
        int64_t sx1 = (int64_t)ex->scissor_x + ex->scissor_w, sy1 = (int64_t)ex->scissor_y + ex->scissor_h;
        if (x < (int)ex->scissor_x) x = (int)ex->scissor_x;
        if (y < (int)ex->scissor_y) y = (int)ex->scissor_y;
        if (x1 > sx1) x1 = sx1; if (y1 > sy1) y1 = sy1;
    }
    if (x < 0) x = 0; if (y < 0) y = 0;
    if (x1 > (int64_t)ex->surf.w) x1 = ex->surf.w;
    if (y1 > (int64_t)ex->surf.h) y1 = ex->surf.h;
    if (x1 <= x || y1 <= y) return 0;
    *ox = x; *oy = y; *ow = (int)(x1 - x); *oh = (int)(y1 - y);
    return 1;
}
/* Blit with scissor: clip the destination rect, adjust the source rect proportionally, then run the scaled blit. */
static uint32_t exec_draw(VgGfxExecutor *ex, const VgGfxCmd *c, VgGfxTex *t, uint64_t *blends, uint64_t *keys) {
    int dx = (int)c->dst_x, dy = (int)c->dst_y, dw = (int)c->dst_w, dh = (int)c->dst_h;
    int sx = (int)c->src_x, sy = (int)c->src_y, sw = (int)c->src_w, sh = (int)c->src_h;
    if (sw <= 0) sw = dw; if (sh <= 0) sh = dh;
    if (dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0) return 0;
    /* clip the destination rect against the scissor; the nearest-neighbour mapping below keeps using the
     * unclipped (dx,dy,dw,dh)/(sx,sy,sw,sh) mapping so clipped draws stay pixel-exact */
    int rx = dx, ry = dy, cw = dw, ch = dh;
    if (ex->has_scissor) {
        int64_t x1 = (int64_t)dx + dw, y1 = (int64_t)dy + dh;
        int64_t scx1 = (int64_t)ex->scissor_x + ex->scissor_w, scy1 = (int64_t)ex->scissor_y + ex->scissor_h;
        if (rx < (int)ex->scissor_x) rx = (int)ex->scissor_x; if (ry < (int)ex->scissor_y) ry = (int)ex->scissor_y;
        if (x1 > scx1) x1 = scx1; if (y1 > scy1) y1 = scy1;
        if (x1 <= rx || y1 <= ry) return 0;
        cw = (int)(x1 - rx); ch = (int)(y1 - ry);
    }
    if (!ex->has_surface) return 0;
    /* integer nearest-neighbour blit, clipped to the primary surface */
    VgGfxSurface *dst = &ex->surf;
    int x0 = rx < 0 ? 0 : rx, y0 = ry < 0 ? 0 : ry;
    int64_t x1 = (int64_t)rx + cw, y1 = (int64_t)ry + ch;
    if (x1 > (int64_t)dst->w) x1 = dst->w; if (y1 > (int64_t)dst->h) y1 = dst->h;
    uint32_t written = 0;
    VgGfxSurface src = { t->w, t->h, t->px };
    for (int yy = y0; yy < (int)y1; yy++) {
        int v = (int)(((int64_t)(yy - dy) * sh) / dh); if (v < 0 || v >= sh) continue; /* outside the sprite: no clamp */
        for (int xx = x0; xx < (int)x1; xx++) {
            int u = (int)(((int64_t)(xx - dx) * sw) / dw); if (u < 0 || u >= sw) continue;
            uint32_t sp = vg_gfx_surface_get(&src, sx + u, sy + v);
            if ((c->flags & VG_GFX_FLAG_COLORKEY) && sp == c->colorkey) { (*keys)++; continue; }
            uint32_t *dp = &dst->px[(uint32_t)yy * dst->w + (uint32_t)xx];
            if (c->flags & (VG_GFX_FLAG_ALPHA | VG_GFX_FLAG_ADD)) { *dp = blend_px(*dp, sp, c->flags); (*blends)++; }
            else *dp = sp | 0xFF000000u;
            written++;
        }
    }
    return written;
}
int vg_gfx_exec_run(VgGfxExecutor *ex, const VgGfxPlan *plan) { return vg_gfx_exec_run_sink(ex, plan, NULL); }
int vg_gfx_exec_run_sink(VgGfxExecutor *ex, const VgGfxPlan *plan, VgGfxPresentSink *sink) {
    if (!ex || !plan) return -1;
    int ran = 0;
    for (int i = 0; i < plan->ncmds; i++) {
        const VgGfxCmd *c = &plan->cmds[i];
        switch (c->kind) {
        case VG_GFX_CMD_CREATE_SURFACE:
            if (ex->has_surface) vg_gfx_surface_free(&ex->surf);
            if (vg_gfx_surface_init(&ex->surf, c->dst_w ? c->dst_w : c->src_w, c->dst_h ? c->dst_h : c->src_h) != 0) { ex->stats.skipped_cmds++; continue; }
            ex->has_surface = 1; ex->has_scissor = 0; break;
        case VG_GFX_CMD_UPLOAD_TEXTURE: {
            VgGfxTex *t = &ex->tex[c->texture_id % VG_GFX_MAX_TEXTURES];
            if (!t->present) { /* no staged pixels: allocate a zeroed (fully transparent black) texture of the upload size */
                uint32_t w = c->src_w ? c->src_w : 1, h = c->src_h ? c->src_h : 1;
                if ((uint64_t)w * h > 16ull * 1024ull * 1024ull) { ex->stats.skipped_cmds++; continue; }
                uint32_t *np = (uint32_t *)calloc((size_t)w * h, 4);
                if (!np) { ex->stats.skipped_cmds++; continue; }
                free(t->px); t->px = np; t->w = w; t->h = h; t->present = 1;
            }
            break; }
        case VG_GFX_CMD_CLEAR:
            if (!ex->has_surface) { ex->stats.skipped_cmds++; continue; }
            vg_gfx_surface_clear(&ex->surf, c->color); ex->stats.clears++; ex->stats.pixel_writes += (uint64_t)ex->surf.w * ex->surf.h; break;
        case VG_GFX_CMD_SET_SCISSOR:
            ex->has_scissor = c->dst_w > 0 && c->dst_h > 0; ex->scissor_x = c->dst_x; ex->scissor_y = c->dst_y; ex->scissor_w = c->dst_w; ex->scissor_h = c->dst_h; ex->stats.scissor_sets++; break;
        case VG_GFX_CMD_FILL_RECT: {
            int cx, cy, cw, ch; if (!exec_clip(ex, (int)c->dst_x, (int)c->dst_y, (int)c->dst_w, (int)c->dst_h, &cx, &cy, &cw, &ch)) { ex->stats.skipped_cmds++; continue; }
            vg_gfx_surface_fill_rect(&ex->surf, cx, cy, cw, ch, c->color); ex->stats.fills++; ex->stats.pixel_writes += (uint64_t)cw * ch; break; }
        case VG_GFX_CMD_DRAW_SPRITE: case VG_GFX_CMD_STRETCH_BLIT: {
            VgGfxTex *t = &ex->tex[c->texture_id % VG_GFX_MAX_TEXTURES];
            if (!t->present || !t->px || !ex->has_surface) { ex->stats.skipped_cmds++; continue; }
            uint32_t w = exec_draw(ex, c, t, &ex->stats.blend_writes, &ex->stats.key_skips);
            ex->stats.pixel_writes += w;
            if (c->kind == VG_GFX_CMD_DRAW_SPRITE) ex->stats.draws++; else ex->stats.stretch_draws++;
            break; }
        case VG_GFX_CMD_PRESENT: {
            if (!ex->has_surface) { ex->stats.skipped_cmds++; continue; }
            uint32_t h = vg_gfx_surface_hash(&ex->surf);
            if (ex->stats.presents == 0) ex->stats.first_hash = h;
            ex->stats.last_hash = h;
            ex->stats.hash_chain = (ex->stats.hash_chain ^ h) * 16777619u;
            ex->stats.presents++;
            /* R12: snapshot the presented BGRA frame for the Metal texture upload path (hash fingerprint kept). */
            uint32_t npx = ex->surf.w * ex->surf.h;
            if (npx) {
                if (!ex->last_frame || ex->last_frame_w != ex->surf.w || ex->last_frame_h != ex->surf.h) {
                    uint32_t *nf = (uint32_t *)realloc(ex->last_frame, (size_t)npx * 4u);
                    if (nf) { ex->last_frame = nf; ex->last_frame_w = ex->surf.w; ex->last_frame_h = ex->surf.h; }
                    else { ex->last_frame_w = ex->last_frame_h = 0; }
                }
                if (ex->last_frame && ex->last_frame_w == ex->surf.w && ex->last_frame_h == ex->surf.h) {
                    memcpy(ex->last_frame, ex->surf.px, (size_t)npx * 4u);
                    ex->last_frame_hash = h; ex->last_frame_seq++;
                }
            }
            if (sink) {
                sink->frames_seen++;
                sink->last_w = ex->surf.w; sink->last_h = ex->surf.h; sink->last_hash = h; sink->last_seq = ex->last_frame_seq;
                if (sink->upload && ex->last_frame) {
                    sink->upload(sink->user, ex->last_frame, ex->surf.w, ex->surf.h, h);
                    sink->uploads++; sink->upload_bytes += (uint64_t)npx * 4u;
                }
            }
            break; }
        default: ex->stats.skipped_cmds++; continue;
        }
        ex->stats.cmds_run++; ran++;
    }
    return ran;
}
int vg_gfx_exec_describe(const VgGfxExecutor *ex, char *out, size_t cap) {
    if (!ex || !out || cap == 0) return 0;
    return snprintf(out, cap, "exec surface=%ux%u cmds=%u draws=%u stretch=%u clears=%u fills=%u scissor=%u skipped=%u pixel_writes=%llu blend=%llu keyskip=%llu presents=%u hash=0x%08x first=0x%08x chain=0x%08x",
        ex->surf.w, ex->surf.h, ex->stats.cmds_run, ex->stats.draws, ex->stats.stretch_draws, ex->stats.clears, ex->stats.fills, ex->stats.scissor_sets, ex->stats.skipped_cmds,
        (unsigned long long)ex->stats.pixel_writes, (unsigned long long)ex->stats.blend_writes, (unsigned long long)ex->stats.key_skips, ex->stats.presents, ex->stats.last_hash, ex->stats.first_hash, ex->stats.hash_chain);
}

/* ================= R12: present -> Metal upload sink + SoftGlyphRaster-compatible text ================= */
void vg_gfx_sink_init(VgGfxPresentSink *s, VgGfxMetalUploadFn fn, void *user) { if (!s) return; memset(s, 0, sizeof(*s)); s->upload = fn; s->user = user; }
uint32_t vg_gfx_exec_last_frame(const VgGfxExecutor *ex, uint32_t *dst, uint32_t max_px) {
    if (!ex || !dst || !ex->last_frame) return 0;
    uint32_t n = ex->last_frame_w * ex->last_frame_h; if (n > max_px) n = max_px;
    memcpy(dst, ex->last_frame, (size_t)n * 4u);
    return n;
}

/* 5x7 ASCII bitmap font for the C SoftGlyphRaster: 7 rows per glyph, bits 4..0 = columns left..right. */
typedef struct VgGlyphDef { uint8_t ch; uint8_t rows[7]; } VgGlyphDef;
static const VgGlyphDef g_font[] = {
    { 'A', { 0x0E,0x11,0x11,0x1F,0x11,0x11,0x11 } }, { 'B', { 0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E } },
    { 'C', { 0x0E,0x11,0x10,0x10,0x10,0x11,0x0E } }, { 'D', { 0x1E,0x11,0x11,0x11,0x11,0x11,0x1E } },
    { 'E', { 0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F } }, { 'F', { 0x1F,0x10,0x10,0x1E,0x10,0x10,0x10 } },
    { 'G', { 0x0E,0x11,0x10,0x17,0x11,0x11,0x0F } }, { 'H', { 0x11,0x11,0x11,0x1F,0x11,0x11,0x11 } },
    { 'I', { 0x0E,0x04,0x04,0x04,0x04,0x04,0x0E } }, { 'J', { 0x07,0x02,0x02,0x02,0x02,0x12,0x0C } },
    { 'K', { 0x11,0x12,0x14,0x18,0x14,0x12,0x11 } }, { 'L', { 0x10,0x10,0x10,0x10,0x10,0x10,0x1F } },
    { 'M', { 0x11,0x1B,0x15,0x15,0x11,0x11,0x11 } }, { 'N', { 0x11,0x19,0x15,0x13,0x11,0x11,0x11 } },
    { 'O', { 0x0E,0x11,0x11,0x11,0x11,0x11,0x0E } }, { 'P', { 0x1E,0x11,0x11,0x1E,0x10,0x10,0x10 } },
    { 'Q', { 0x0E,0x11,0x11,0x11,0x15,0x12,0x0D } }, { 'R', { 0x1E,0x11,0x11,0x1E,0x14,0x12,0x11 } },
    { 'S', { 0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E } }, { 'T', { 0x1F,0x04,0x04,0x04,0x04,0x04,0x04 } },
    { 'U', { 0x11,0x11,0x11,0x11,0x11,0x11,0x0E } }, { 'V', { 0x11,0x11,0x11,0x11,0x11,0x0A,0x04 } },
    { 'W', { 0x11,0x11,0x11,0x15,0x15,0x15,0x0A } }, { 'X', { 0x11,0x11,0x0A,0x04,0x0A,0x11,0x11 } },
    { 'Y', { 0x11,0x11,0x0A,0x04,0x04,0x04,0x04 } }, { 'Z', { 0x1F,0x01,0x02,0x04,0x08,0x10,0x1F } },
    { '0', { 0x0E,0x11,0x13,0x15,0x19,0x11,0x0E } }, { '1', { 0x04,0x0C,0x04,0x04,0x04,0x04,0x0E } },
    { '2', { 0x0E,0x11,0x01,0x02,0x04,0x08,0x1F } }, { '3', { 0x1F,0x02,0x04,0x02,0x01,0x11,0x0E } },
    { '4', { 0x02,0x06,0x0A,0x12,0x1F,0x02,0x02 } }, { '5', { 0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E } },
    { '6', { 0x06,0x08,0x10,0x1E,0x11,0x11,0x0E } }, { '7', { 0x1F,0x01,0x02,0x04,0x08,0x08,0x08 } },
    { '8', { 0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E } }, { '9', { 0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C } },
    { '.', { 0x00,0x00,0x00,0x00,0x00,0x0C,0x0C } }, { ',', { 0x00,0x00,0x00,0x00,0x0C,0x04,0x08 } },
    { '!', { 0x04,0x04,0x04,0x04,0x04,0x00,0x04 } }, { '?', { 0x0E,0x11,0x01,0x02,0x04,0x00,0x04 } },
    { ':', { 0x00,0x04,0x04,0x00,0x04,0x04,0x00 } }, { '-', { 0x00,0x00,0x00,0x1F,0x00,0x00,0x00 } },
    { '_', { 0x00,0x00,0x00,0x00,0x00,0x00,0x1F } }, { '/', { 0x01,0x02,0x02,0x04,0x08,0x08,0x10 } },
    { '(', { 0x02,0x04,0x08,0x08,0x08,0x04,0x02 } }, { ')', { 0x08,0x04,0x02,0x02,0x02,0x04,0x08 } },
    { '+', { 0x00,0x04,0x04,0x1F,0x04,0x04,0x00 } }, { '=', { 0x00,0x00,0x1F,0x00,0x1F,0x00,0x00 } },
    { '*', { 0x00,0x15,0x0E,0x1F,0x0E,0x15,0x00 } }, { '%', { 0x19,0x1A,0x02,0x04,0x08,0x0B,0x13 } },
    { '#', { 0x0A,0x0A,0x1F,0x0A,0x1F,0x0A,0x0A } }, { '$', { 0x04,0x0F,0x14,0x0E,0x05,0x1E,0x04 } },
    { '&', { 0x0C,0x12,0x14,0x08,0x15,0x12,0x0D } }, { '@', { 0x0E,0x11,0x17,0x15,0x17,0x10,0x0E } },
    { '>', { 0x10,0x08,0x04,0x02,0x04,0x08,0x10 } }, { '<', { 0x01,0x02,0x04,0x08,0x04,0x02,0x01 } },
    { '\'', { 0x04,0x04,0x00,0x00,0x00,0x00,0x00 } }, { '"', { 0x0A,0x0A,0x00,0x00,0x00,0x00,0x00 } },
    { ';', { 0x00,0x04,0x04,0x00,0x04,0x04,0x08 } }, { '[', { 0x0E,0x08,0x08,0x08,0x08,0x08,0x0E } },
    { ']', { 0x0E,0x02,0x02,0x02,0x02,0x02,0x0E } }, { '^', { 0x04,0x0A,0x11,0x00,0x00,0x00,0x00 } },
    { '`', { 0x08,0x04,0x00,0x00,0x00,0x00,0x00 } }, { '|', { 0x04,0x04,0x04,0x04,0x04,0x04,0x04 } },
    { '~', { 0x00,0x00,0x08,0x15,0x02,0x00,0x00 } },
};
static void glyph_box_rows(uint8_t rows[7]) { static const uint8_t box[7] = { 0x1F, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1F }; memcpy(rows, box, 7); }
int vg_gfx_softglyph_raster(uint32_t codepoint, int size, VgSoftGlyph *out) {
    if (!out) return 0;
    out->width = 0; out->height = 0; memset(out->alpha, 0, sizeof(out->alpha));
    if (codepoint < 0x20 || codepoint > 0xFFFF) return 0;
    int scale = (size > 0 ? size : 16) / 8; if (scale < 1) scale = 1; if (scale > 6) scale = 6; /* 5*6=30 <= VG_SOFTGLYPH_MAX */
    uint8_t rows[7]; memset(rows, 0, sizeof(rows));
    if (codepoint == ' ') { /* blank advance glyph */ }
    else {
        uint32_t cp = codepoint; if (cp >= 'a' && cp <= 'z') cp = cp - 'a' + 'A';
        int found = 0; for (int i = 0; i < (int)(sizeof(g_font) / sizeof(g_font[0])); i++) if ((uint32_t)g_font[i].ch == cp) { memcpy(rows, g_font[i].rows, 7); found = 1; break; }
        if (!found) glyph_box_rows(rows);
    }
    out->width = 5 * scale; out->height = 7 * scale;
    for (int gy = 0; gy < 7; gy++) for (int gx = 0; gx < 5; gx++) {
        uint8_t cov = (rows[gy] & (1u << (4 - gx))) ? 255 : 0;
        for (int sy = 0; sy < scale; sy++) for (int sx = 0; sx < scale; sx++) out->alpha[(gy * scale + sy) * out->width + (gx * scale + sx)] = cov;
    }
    return 1;
}
int vg_gfx_draw_softglyph(VgGfxSurface *s, const VgSoftGlyph *g, int x, int y, uint32_t argb) {
    if (!surf_ok(s) || !g || g->width <= 0 || g->height <= 0 || g->width > VG_SOFTGLYPH_MAX || g->height > VG_SOFTGLYPH_MAX) return 0;
    uint32_t sa = (argb >> 24) & 0xFFu; int written = 0; if (!sa) return 0;
    for (int gy = 0; gy < g->height; gy++) for (int gx = 0; gx < g->width; gx++) {
        uint8_t cov = g->alpha[gy * g->width + gx]; if (!cov) continue;
        int px = x + gx, py = y + gy; if (px < 0 || py < 0 || (uint32_t)px >= s->w || (uint32_t)py >= s->h) continue;
        uint32_t sp = (argb & 0x00FFFFFFu) | ((((sa * (uint32_t)cov) + 127u) / 255u) << 24);
        s->px[(uint32_t)py * s->w + (uint32_t)px] = blend_px(s->px[(uint32_t)py * s->w + (uint32_t)px], sp, VG_GFX_FLAG_ALPHA);
        written++;
    }
    return written;
}
static int text_glyph_space(int size) { int sp = (size > 0 ? size : 16) / 8; return sp < 1 ? 1 : sp; }
int vg_gfx_text_measure(const char *text, int n, int size, VgSoftGlyphRasterFn raster) {
    if (!text || !raster) return -1;
    int len = n > 0 ? n : (int)strlen(text); int pen = 0; VgSoftGlyph g;
    for (int i = 0; i < len; i++) {
        uint32_t cp = (uint8_t)text[i];
        if (raster(cp, size, &g) && g.width > 0) pen += g.width + text_glyph_space(size); else pen += (size > 0 ? size : 16) / 2;
    }
    return pen;
}
int vg_gfx_draw_text_raster(VgGfxSurface *s, const char *text, int n, int x, int y, int size, uint32_t argb, VgSoftGlyphRasterFn raster) {
    if (!surf_ok(s) || !text || !raster) return -1;
    int len = n > 0 ? n : (int)strlen(text); int pen = 0; VgSoftGlyph g;
    for (int i = 0; i < len; i++) {
        uint32_t cp = (uint8_t)text[i];
        if (raster(cp, size, &g) && g.width > 0) { vg_gfx_draw_softglyph(s, &g, x + pen, y, argb); pen += g.width + text_glyph_space(size); }
        else pen += (size > 0 ? size : 16) / 2;
    }
    return pen;
}


int vg_gfx_metal_sink_selftest(VgGfxMetalUploadFn fn, void *user, uint32_t *out_px, uint32_t out_cap,
                               uint32_t *out_w, uint32_t *out_h, uint32_t *out_hash, uint32_t *out_uploads, uint64_t *out_bytes) {
    VgGfxExecutor ex; vg_gfx_exec_init(&ex);
    uint32_t tile[4] = { 0xFF112233u, 0xFF445566u, 0xFF778899u, 0xFFAABBCCu };
    vg_gfx_exec_stage_texture(&ex, 1, tile, 2, 2);
    VgGfxPlan p; vg_gfx_plan_init(&p, VG_GFX_GDI, VG_BACKEND_SOFT_RASTER);
    vg_gfx_emit_create_surface(&p, 8, 8);
    vg_gfx_emit_upload_texture(&p, 2, 2);
    vg_gfx_emit_clear(&p, 0xFF000000u);
    vg_gfx_emit_fill_rect(&p, 0, 0, 8, 4, 0xFF204060u);
    vg_gfx_emit_stretch_dibits(&p, 1, 0, 0, 2, 2, 4, 4, 4, 4);
    vg_gfx_emit_present(&p);
    VgGfxPresentSink sink; vg_gfx_sink_init(&sink, fn, user);
    int ran = vg_gfx_exec_run_sink(&ex, &p, &sink);
    if (out_w) *out_w = ex.surf.w; if (out_h) *out_h = ex.surf.h; if (out_hash) *out_hash = sink.last_hash;
    if (out_uploads) *out_uploads = sink.uploads; if (out_bytes) *out_bytes = sink.upload_bytes;
    if (out_px && out_cap) (void)vg_gfx_exec_last_frame(&ex, out_px, out_cap);
    vg_gfx_exec_free(&ex);
    return ran;
}

