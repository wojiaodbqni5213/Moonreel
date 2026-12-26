/* win32_kernel_d.inc — R11: GDI32 soft-surface shims on top of C3 gfx_bridge, USER32 window/message/keyboard shims
 * on top of C4 DirectInput state, ADVAPI32 in-env registry + CryptoAPI pseudo-random.
 * WinExt is lazily calloc'd per WinEnv (WinEnv.ext); handles use distinct high-byte prefixes. */
#define WIN_EXT_MAX_DC 32
#define WIN_EXT_MAX_BMP 128
#define WIN_EXT_MAX_REG 16
#define WIN_EXT_MAX_REGVALS 8
#define WIN_EXT_MAX_FIND 8
#define WIN_EXT_MAX_EVENTS 16
#define WIN_EXT_MAX_MAP 8
#define WIN_EXT_MAX_OBJ 64
#define WIN_EXT_MAX_ENV 16
typedef struct WinGdiBitmap { int used; uint32_t w, h, bpp, px; } WinGdiBitmap;
typedef struct WinGdiDC { int used; uint32_t w, h, sel; int32_t text_color, bk_color; int bk_mode; uint32_t brush; uint32_t font; } WinGdiDC;
typedef struct WinGdiObj { int used; int kind; uint32_t color, w, h; } WinGdiObj;
typedef struct WinRegVal { int used; char name[64]; uint32_t type, len; uint8_t data[128]; } WinRegVal;
typedef struct WinRegKey { int used; uint32_t handle; char path[160]; WinRegVal vals[WIN_EXT_MAX_REGVALS]; } WinRegKey;
typedef struct WinEvent { int used; uint32_t handle; int signalled, manual; } WinEvent;
typedef struct WinFindState { int used; uint32_t handle; uint8_t data[640]; void *dir; char pat[128]; char dir_path[512]; } WinFindState;
typedef struct WinFileMap { int used; uint32_t handle; int slot; uint32_t size; } WinFileMap;
typedef struct WinExt {
    WinGdiDC dc[WIN_EXT_MAX_DC];
    WinGdiBitmap bmp[WIN_EXT_MAX_BMP];
    WinGdiObj obj[WIN_EXT_MAX_OBJ];
    WinRegKey reg[WIN_EXT_MAX_REG];
    WinEvent ev[WIN_EXT_MAX_EVENTS];
    WinFindState fnd[WIN_EXT_MAX_FIND];
    WinFileMap map[WIN_EXT_MAX_MAP];
    uint32_t next_ev, next_find, next_map, next_reg;
    uint64_t rng;
    int env_count;
    char env_store[WIN_EXT_MAX_ENV][192];
    int msg_quit_sent;
    uint32_t last_find_error;
    /* R12: TextOutA real glyph rasterisation counters (hDC draws, glyphs, covered pixels) */
    uint64_t textout_calls, textout_glyphs, textout_pixels;
} WinExt;
static WinExt *winext(WinEnv *e) { if (!e) return NULL; if (!e->ext) e->ext = calloc(1, sizeof(WinExt)); return (WinExt *)e->ext; }

/* ---- wide<->ansi path helpers (ANSI code page = low byte; non-ASCII wide paths are lossy, documented) ---- */
static void kwd_to_ansi(X86Cpu *c, uint32_t wp, char *out, int cap) {
    uint16_t w[512]; x86_rd_wstr(c, wp, w, 512); int i; for (i = 0; i < cap - 1 && i < 511 && w[i]; i++) out[i] = (char)(w[i] & 0xff);
    if (cap > 0) out[i] = 0;
}
static int k_ansi_to_wide_guest_copy(X86Cpu *c, uint32_t wp, const char *s, int maxchars) {
    int n = (int)strlen(s); if (n > maxchars - 1) n = maxchars - 1;
    for (int i = 0; i < n; i++) { uint16_t w = (uint16_t)(uint8_t)s[i]; x86mem_write(c->mem, wp + (uint32_t)i * 2, &w, 2); }
    uint16_t z = 0; x86mem_write(c->mem, wp + (uint32_t)n * 2, &z, 2); return n;
}

/* =============================== GDI32 =============================== */
static WinGdiBitmap *gdi_bmp(WinExt *x, uint32_t h) { if (x && (h & 0xFFFFFF00u) == 0x8B000000u) { int i = (int)(h & 0xffu); if (i < WIN_EXT_MAX_BMP && x->bmp[i].used) return &x->bmp[i]; } return NULL; }
static WinGdiDC *gdi_dc(WinExt *x, uint32_t h) { if (x && (h & 0xFFFFFF00u) == 0x8D000000u) { int i = (int)(h & 0xffu); if (i < WIN_EXT_MAX_DC && x->dc[i].used) return &x->dc[i]; } return NULL; }
static WinGdiObj *gdi_obj(WinExt *x, uint32_t h) { if (x && (h & 0xFFFFFF00u) == 0x8F000000u) { int i = (int)(h & 0xffu); if (i < WIN_EXT_MAX_OBJ && x->obj[i].used) return &x->obj[i]; } return NULL; }
static uint32_t gdi_new_bmp_at(WinEnv *e, WinExt *x, int idx, uint32_t w, uint32_t h) {
    if (w == 0 || h == 0 || (uint64_t)w * h > 16ull * 1024ull * 1024ull) return 0;
    uint32_t px = wmalloc(e, w * h * 4u); if (!px) return 0;
    x->bmp[idx].used = 1; x->bmp[idx].w = w; x->bmp[idx].h = h; x->bmp[idx].bpp = 32; x->bmp[idx].px = px;
    return 0x8B000000u | (uint32_t)idx;
}
static uint32_t gdi_new_bmp(WinEnv *e, WinExt *x, uint32_t w, uint32_t h) {
    for (int i = 1; i < WIN_EXT_MAX_BMP; i++) if (!x->bmp[i].used) return gdi_new_bmp_at(e, x, i, w, h);
    return 0;
}
static uint32_t gdi_new_dc_at(WinEnv *e, WinExt *x, int idx, uint32_t w, uint32_t h) {
    uint32_t bh = (idx == 0) ? gdi_new_bmp_at(e, x, 0, w, h) : gdi_new_bmp(e, x, w, h); if (!bh) return 0;
    memset(&x->dc[idx], 0, sizeof(x->dc[idx]));
    x->dc[idx].used = 1; x->dc[idx].w = w; x->dc[idx].h = h; x->dc[idx].sel = bh; x->dc[idx].bk_mode = 2; x->dc[idx].bk_color = 0xFFFFFF;
    return 0x8D000000u | (uint32_t)idx;
}
static uint32_t gdi_dc_handle_for(X86Cpu *c, uint32_t hdc) { (void)c; if (hdc == 0 || hdc == 0xFFFFFFFFu) return 0x8D000000u; return hdc; }
static int k_ext_get_dc(X86Cpu *c) {
    WinEnv *e = kenv(c); WinExt *x = winext(e); if (!x) RET(0);
    if (!x->dc[0].used) { if (!gdi_new_dc_at(e, x, 0, 640, 480)) RET(0); }
    RET(0x8D000000u);
}
static WinGdiDC *gdi_dc_resolve(X86Cpu *c, WinExt *x, uint32_t hdc, WinGdiBitmap **bmp_out) {
    if (hdc == 0 || hdc == 0xFFFFFFFFu) hdc = 0x8D000000u;
    WinGdiDC *d = gdi_dc(x, hdc); if (!d) return NULL;
    WinGdiBitmap *b = gdi_bmp(x, d->sel); if (!b) return NULL;
    if (bmp_out) *bmp_out = b; return d;
}
static uint32_t gdi_obj_new(WinExt *x, int kind, uint32_t a, uint32_t b) {
    for (int i = 1; i < WIN_EXT_MAX_OBJ; i++) if (!x->obj[i].used) { x->obj[i].used = 1; x->obj[i].kind = kind; x->obj[i].color = a; x->obj[i].w = b; return 0x8F000000u | (uint32_t)i; }
    return 0;
}
static int k_CreateCompatibleDC(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); WinExt *x = winext(e); if (!x) RET(0);
    uint32_t w = 640, h = 480; WinGdiDC *src = gdi_dc(x, ARG(0)); if (src) { w = src->w; h = src->h; }
    for (int i = 1; i < WIN_EXT_MAX_DC; i++) if (!x->dc[i].used) RET(gdi_new_dc_at(e, x, i, w, h));
    RET(0); }
static int k_DeleteDC(X86Cpu *c, X86Thunk *t) { (void)t; WinExt *x = winext(kenv(c)); WinGdiDC *d = gdi_dc(x, ARG(0)); if (!d) RET(0);
    WinGdiBitmap *b = gdi_bmp(x, d->sel); if (b) b->used = 0; d->used = 0; RET(1); }
static int k_DeleteObject(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); WinExt *x = winext(e); if (!x) RET(0); uint32_t h = ARG(0);
    if ((h & 0xFFFFFF00u) == 0x8B000000u) { WinGdiBitmap *b = gdi_bmp(x, h); if (b) { b->used = 0; RET(1); } RET(0); }
    if ((h & 0xFFFFFF00u) == 0x8F000000u) { WinGdiObj *o = gdi_obj(x, h); if (o) { o->used = 0; RET(1); } }
    RET(0); }
static int k_CreateDIBSection(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); WinExt *x = winext(e); if (!x) RET(0);
    uint32_t hdc = ARG(0), bmi = ARG(1), bitsout = ARG(3);
    int32_t bw = 0, bh = 0; x86mem_read(c->mem, bmi + 4, &bw, 4); x86mem_read(c->mem, bmi + 8, &bh, 4);
    if (bw <= 0 || bh == 0 || bw > 8192 || bh > 8192 || bh < -8192) RET(0);
    /* pixels are always stored top-down 32bpp BGRA (0xAARRGGBB words); guest asked-for bpp is recorded in the header */
    uint32_t w = (uint32_t)bw, h = (uint32_t)(bh < 0 ? -bh : bh);
    uint32_t hb = gdi_new_bmp(e, x, w, h); if (!hb) RET(0);
    WinGdiBitmap *b = gdi_bmp(x, hb);
    (void)hdc; /* the bitmap is created free-standing; the guest selects it with SelectObject(hdc, hbmp) */
    if (bitsout) x86mem_write(c->mem, bitsout, &b->px, 4);
    RET(hb); }
static int k_SelectObject(X86Cpu *c, X86Thunk *t) { (void)t; WinExt *x = winext(kenv(c)); if (!x) RET(0); WinGdiDC *d = gdi_dc(x, ARG(0)); if (!d) RET(0);
    uint32_t obj = ARG(1); WinGdiBitmap *b = gdi_bmp(x, obj);
    if (b) { uint32_t old = d->sel; d->sel = obj; d->w = b->w; d->h = b->h; RET(old); }
    if ((obj & 0xFFFFFF00u) == 0x8F000000u) { WinGdiObj *o = gdi_obj(x, obj); if (o) { if (o->kind == 2) d->brush = obj; else if (o->kind == 3) d->font = obj; RET(obj); } }
    RET(0); }
static int k_GetObjectA(X86Cpu *c, X86Thunk *t) { (void)t; WinExt *x = winext(kenv(c)); if (!x) RET(0); uint32_t h = ARG(0), cb = ARG(1), out = ARG(2); WinGdiBitmap *b = gdi_bmp(x, h);
    if (!b || !out) RET(0);
    uint32_t bm[6] = { 0, b->w, b->h, b->w * 4u, 0x00200001u, b->px }; /* bmPlanes(16)=1 | bmBitsPixel(16)=32 packed at offset 16, bmBits at 20 */
    uint32_t n = cb < 24 ? cb : 24; x86mem_write(c->mem, out, bm, n); RET(24u); }
static int k_CreateCompatibleBitmap(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); WinExt *x = winext(e); if (!x) RET(0);
    uint32_t w = ARG(1), h = ARG(2); if (!w || !h) { WinGdiDC *d = gdi_dc(x, ARG(0)); if (d) { w = d->w; h = d->h; } } RET(gdi_new_bmp(e, x, w, h)); }
static int k_CreateBitmap(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); WinExt *x = winext(e); if (!x) RET(0);
    uint32_t w = ARG(0), h = ARG(1), bits = ARG(4); uint32_t hb = gdi_new_bmp(e, x, w, h); if (!hb) RET(0);
    if (bits) { WinGdiBitmap *b = gdi_bmp(x, hb); uint8_t *dst = x86mem_ptr(e->mem, b->px); uint8_t *src = x86mem_ptr(e->mem, bits); if (x86mem_is_mapped(e->mem, bits, w * h * 4u)) memcpy(dst, src, (size_t)w * h * 4u); }
    RET(hb); }
static int k_CreateSolidBrush(X86Cpu *c, X86Thunk *t) { (void)t; WinExt *x = winext(kenv(c)); RET(x ? gdi_obj_new(x, 2, ARG(0), 0) : 0); }
static int k_CreatePen(X86Cpu *c, X86Thunk *t) { (void)t; WinExt *x = winext(kenv(c)); RET(x ? gdi_obj_new(x, 1, ARG(2), ARG(0)) : 0); }
static int k_CreateFontA(X86Cpu *c, X86Thunk *t) { (void)t; WinExt *x = winext(kenv(c)); RET(x ? gdi_obj_new(x, 3, 0, ARG(0)) : 0); }
static int k_CreateFontIndirectA(X86Cpu *c, X86Thunk *t) { (void)t; WinExt *x = winext(kenv(c)); if (!x) RET(0);
    int32_t lfHeight = 0; if (ARG(0)) x86mem_read(c->mem, ARG(0), &lfHeight, 4); /* LOGFONT.lfHeight is the first field */
    RET(gdi_obj_new(x, 3, 0, (uint32_t)lfHeight)); }
static int k_GetStockObject(X86Cpu *c, X86Thunk *t) { (void)t; WinExt *x = winext(kenv(c)); if (!x) RET(0); uint32_t i = ARG(0) & 0x3Fu; if (i == 0) i = 1;
    if (!x->obj[i].used) { x->obj[i].used = 1; x->obj[i].kind = 4; x->obj[i].color = i == 4 ? 0xFFFFFFu : 0; }
    RET(0x8F000000u | i); }
static int k_RealizePalette(X86Cpu *c, X86Thunk *t) { (void)t; RET(0); }
static int k_SelectPalette(X86Cpu *c, X86Thunk *t) { (void)t; RET(ARG(1)); }
static int k_UnrealizeObject(X86Cpu *c, X86Thunk *t) { (void)t; RET(1); }
static int k_GetDeviceCaps(X86Cpu *c, X86Thunk *t) { (void)t; WinExt *x = winext(kenv(c)); WinGdiBitmap *b = NULL; WinGdiDC *d = x ? gdi_dc_resolve(c, x, ARG(0), &b) : NULL;
    uint32_t idx = ARG(1), w = d && b ? b->w : 640, h = d && b ? b->h : 480;
    switch (idx) { case 8: RET(w); case 10: RET(h); case 12: RET(32); case 14: RET(1); case 88: case 90: RET(96); case 4: case 6: RET(1); default: RET(0); } }
static int k_SetBkMode(X86Cpu *c, X86Thunk *t) { (void)t; WinExt *x = winext(kenv(c)); WinGdiDC *d = x ? gdi_dc(x, ARG(0)) : NULL; if (!d) RET(0); int old = d->bk_mode; d->bk_mode = (int)ARG(1); RET(old); }
static int k_SetTextColor(X86Cpu *c, X86Thunk *t) { (void)t; WinExt *x = winext(kenv(c)); WinGdiDC *d = x ? gdi_dc(x, ARG(0)) : NULL; if (!d) RET(0); int32_t old = d->text_color; d->text_color = (int32_t)ARG(1) & 0xFFFFFF; RET(old); }
static int k_SetBkColor(X86Cpu *c, X86Thunk *t) { (void)t; WinExt *x = winext(kenv(c)); WinGdiDC *d = x ? gdi_dc(x, ARG(0)) : NULL; if (!d) RET(0); int32_t old = d->bk_color; d->bk_color = (int32_t)ARG(1) & 0xFFFFFF; RET(old); }
static int k_GetPixel(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); WinExt *x = winext(e); WinGdiBitmap *b = NULL; WinGdiDC *d = x ? gdi_dc_resolve(c, x, ARG(0), &b) : NULL; (void)d;
    if (!b) RET(0xFFFFFFFFu); int32_t px = (int32_t)ARG(1), py = (int32_t)ARG(2);
    if (px < 0 || py < 0 || (uint32_t)px >= b->w || (uint32_t)py >= b->h) RET(0xFFFFFFFFu);
    uint32_t v = 0; x86mem_read(e->mem, b->px + ((uint32_t)py * b->w + (uint32_t)px) * 4u, &v, 4); RET(v & 0xFFFFFFu); }
static int k_SetPixel(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); WinExt *x = winext(e); WinGdiBitmap *b = NULL; WinGdiDC *d = x ? gdi_dc_resolve(c, x, ARG(0), &b) : NULL; (void)d;
    if (!b) RET(0xFFFFFFFFu); int32_t px = (int32_t)ARG(1), py = (int32_t)ARG(2);
    if (px < 0 || py < 0 || (uint32_t)px >= b->w || (uint32_t)py >= b->h) RET(0xFFFFFFFFu);
    uint32_t addr = b->px + ((uint32_t)py * b->w + (uint32_t)px) * 4u, old = 0; x86mem_read(e->mem, addr, &old, 4);
    uint32_t nv = ARG(3) & 0xFFFFFFu; x86mem_write(e->mem, addr, &nv, 4); RET(old & 0xFFFFFFu); }
static int k_BitBlt(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); WinExt *x = winext(e); if (!x) RET(0);
    WinGdiBitmap *db = NULL, *sb = NULL; WinGdiDC *dd = gdi_dc_resolve(c, x, ARG(0), &db); WinGdiDC *sd = gdi_dc_resolve(c, x, ARG(5), &sb);
    if (!dd || !db || !sd || !sb) RET(0);
    int dx = (int32_t)ARG(1), dy = (int32_t)ARG(2), w = (int32_t)ARG(3), h = (int32_t)ARG(4), sx = (int32_t)ARG(6), sy = (int32_t)ARG(7); uint32_t rop = ARG(8);
    if (w <= 0 || h <= 0) RET(1);
    VgGfxSurface dst = { db->w, db->h, (uint32_t *)x86mem_ptr(e->mem, db->px) };
    VgGfxSurface src = { sb->w, sb->h, (uint32_t *)x86mem_ptr(e->mem, sb->px) };
    uint32_t pat = 0xFFFFFFu; if (dd->brush) { WinGdiObj *o = gdi_obj(x, dd->brush); if (o) pat = o->color; }
    int n = vg_gfx_surface_rop(&dst, dx, dy, w, h, &src, sx, sy, rop, pat);
    RET(n >= 0 ? 1u : 0u); }
static int k_StretchBlt(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); WinExt *x = winext(e); if (!x) RET(0);
    WinGdiBitmap *db = NULL, *sb = NULL; WinGdiDC *dd = gdi_dc_resolve(c, x, ARG(0), &db); WinGdiDC *sd = gdi_dc_resolve(c, x, ARG(5), &sb);
    if (!dd || !db || !sd || !sb) RET(0);
    int dx = (int32_t)ARG(1), dy = (int32_t)ARG(2), w = (int32_t)ARG(3), h = (int32_t)ARG(4), sx = (int32_t)ARG(6), sy = (int32_t)ARG(7), sw = (int32_t)ARG(8), sh = (int32_t)ARG(9); uint32_t rop = ARG(10);
    if (w <= 0 || h <= 0 || sw <= 0 || sh <= 0) RET(1);
    if ((rop & 0x00FF0000u) != 0x00CC0000u) RET(0); /* only SRCCOPY-family rops for stretched blits */
    VgGfxSurface dst = { db->w, db->h, (uint32_t *)x86mem_ptr(e->mem, db->px) };
    VgGfxSurface src = { sb->w, sb->h, (uint32_t *)x86mem_ptr(e->mem, sb->px) };
    uint32_t n = vg_gfx_surface_blit(&dst, dx, dy, w, h, &src, sx, sy, sw, sh, 0, 0);
    RET(n > 0 || (w > 0 && h > 0) ? 1u : 0u); }
static int k_StretchDIBits(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); WinExt *x = winext(e); if (!x) RET(0);
    WinGdiBitmap *db = NULL; WinGdiDC *dd = gdi_dc_resolve(c, x, ARG(0), &db); if (!dd || !db) RET(0);
    int dx = (int32_t)ARG(1), dy = (int32_t)ARG(2), dw = (int32_t)ARG(3), dh = (int32_t)ARG(4), sx = (int32_t)ARG(5), sy = (int32_t)ARG(6), sw = (int32_t)ARG(7), sh = (int32_t)ARG(8);
    uint32_t bits = ARG(9), bmi = ARG(10), rop = ARG(12);
    if (dw <= 0 || dh <= 0) RET(0);
    if ((rop & 0x00FF0000u) != 0x00CC0000u) RET(0);
    int32_t bw = 0, bh = 0; x86mem_read(c->mem, bmi + 4, &bw, 4); x86mem_read(c->mem, bmi + 8, &bh, 4);
    if (bw <= 0 || bh == 0 || !bits) RET(0);
    uint32_t tw = (uint32_t)bw, th = (uint32_t)(bh < 0 ? -bh : bh);
    if (!x86mem_is_mapped(e->mem, bits, tw * th * 4u)) RET(0);
    VgGfxSurface dst = { db->w, db->h, (uint32_t *)x86mem_ptr(e->mem, db->px) };
    VgGfxSurface src = { tw, th, (uint32_t *)x86mem_ptr(e->mem, bits) };
    if (sw <= 0) { sx = 0; sw = (int32_t)tw; } if (sh <= 0) { sy = 0; sh = (int32_t)th; }
    uint32_t n = vg_gfx_surface_blit(&dst, dx, dy, dw, dh, &src, sx, sy, sw, sh, 0, 0);
    RET(n > 0 ? (uint32_t)dh : 0u); }
static int k_SetDIBitsToDevice(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); WinExt *x = winext(e); if (!x) RET(0);
    WinGdiBitmap *db = NULL; WinGdiDC *dd = gdi_dc_resolve(c, x, ARG(0), &db); if (!dd || !db) RET(0);
    int dx = (int32_t)ARG(1), dy = (int32_t)ARG(2), w = (int32_t)ARG(3), h = (int32_t)ARG(4), sx = (int32_t)ARG(5), sy = (int32_t)ARG(6);
    uint32_t bits = ARG(9), bmi = ARG(10);
    int32_t bw = 0, bh = 0; x86mem_read(c->mem, bmi + 4, &bw, 4); x86mem_read(c->mem, bmi + 8, &bh, 4);
    if (bw <= 0 || bh == 0 || !bits || w <= 0 || h <= 0) RET(0);
    uint32_t tw = (uint32_t)bw, th = (uint32_t)(bh < 0 ? -bh : bh);
    if (!x86mem_is_mapped(e->mem, bits, tw * th * 4u)) RET(0);
    VgGfxSurface dst = { db->w, db->h, (uint32_t *)x86mem_ptr(e->mem, db->px) };
    VgGfxSurface src = { tw, th, (uint32_t *)x86mem_ptr(e->mem, bits) };
    vg_gfx_surface_blit(&dst, dx, dy, w, h, &src, sx, sy, w, h, 0, 0); RET((uint32_t)h); }
static int k_GetDIBits(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); WinExt *x = winext(e); if (!x) RET(0);
    WinGdiBitmap *b = gdi_bmp(x, ARG(1)); uint32_t bits = ARG(4), bmi = ARG(5); if (!b || !bits) RET(0);
    int32_t bw = 0, bh = 0; x86mem_read(c->mem, bmi + 4, &bw, 4); x86mem_read(c->mem, bmi + 8, &bh, 4);
    uint32_t start = ARG(2), lines = ARG(3); if (lines == 0 || lines > b->h - start) lines = b->h > start ? b->h - start : 0;
    if (!lines) RET(0);
    uint32_t tw = (uint32_t)(bw > 0 ? bw : (int32_t)b->w), th = (uint32_t)(bh != 0 ? (bh < 0 ? -bh : bh) : (int32_t)b->h);
    if (tw > b->w) tw = b->w; if (th > b->h - start) th = b->h - start;
    uint32_t n = tw * th * 4u; if (x86mem_is_mapped(e->mem, bits, n)) memcpy(x86mem_ptr(e->mem, bits), x86mem_ptr(e->mem, b->px) + (size_t)start * b->w * 4u, n);
    RET(th); }
/* R12: TextOutA rasterises real glyphs through the C SoftGlyphRaster (vg_gfx_softglyph_raster) onto the DC's
 * selected DIB / C3 soft surface (vg_gfx_surface), honouring text colour, opaque background mode and font height. */
static int gdi_text_size(WinExt *x, WinGdiDC *d) {
    int size = 16;
    if (x && d && d->font) { WinGdiObj *f = gdi_obj(x, d->font); if (f) { int h = (int)(int32_t)f->w; if (h < 0) h = -h; if (h >= 6 && h <= 64) size = h; } }
    return size;
}
static uint32_t gdi_argb(int32_t colorref) { return 0xFF000000u | (((uint32_t)colorref & 0xFFu) << 16) | ((uint32_t)colorref & 0xFF00u) | (((uint32_t)colorref >> 16) & 0xFFu); }
static int k_TextOutA(X86Cpu *c, X86Thunk *t) { (void)t;
    WinEnv *e = kenv(c); WinExt *x = winext(e); if (!x) RET(1);
    WinGdiBitmap *b = NULL; WinGdiDC *d = gdi_dc_resolve(c, x, ARG(0), &b);
    uint32_t sp = ARG(3), cb = ARG(4);
    if (!d || !b || !sp) RET(1);
    char text[520]; int len = 0;
    if ((int32_t)cb <= 0) { for (; len < 511; len++) { uint8_t ch = 0; if (x86mem_read(e->mem, sp + (uint32_t)len, &ch, 1) != 0 || ch == 0) break; text[len] = (char)ch; } }
    else { len = (int)cb; if (len > 511) len = 511; if (x86mem_read(e->mem, sp, text, (uint32_t)len) != 0) RET(1); }
    text[len] = 0;
    int x0 = (int32_t)ARG(1), y0 = (int32_t)ARG(2), size = gdi_text_size(x, d);
    VgGfxSurface dst = { b->w, b->h, (uint32_t *)x86mem_ptr(e->mem, b->px) };
    uint32_t argb = gdi_argb(d->text_color);
    int adv = vg_gfx_text_measure(text, len, size, vg_gfx_softglyph_raster);
    if (d->bk_mode == 2 && adv > 0) vg_gfx_surface_fill_rect(&dst, x0, y0, adv, size, gdi_argb(d->bk_color));
    int pen = vg_gfx_draw_text_raster(&dst, text, len, x0, y0, size, argb, vg_gfx_softglyph_raster);
    x->textout_calls++; x->textout_glyphs += (uint64_t)len;
    { VgSoftGlyph g; for (int i = 0; i < len; i++) if (vg_gfx_softglyph_raster((uint8_t)text[i], size, &g) && g.width > 0) { for (int k = 0; k < g.width * g.height; k++) if (g.alpha[k]) x->textout_pixels++; } }
    RET(pen >= 0 ? 1u : 0u); }
static int k_GetTextExtentPoint32A(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); WinExt *x = winext(e);
    uint32_t sp = ARG(1), n = ARG(2), out = ARG(3);
    if (out) {
        int size = x ? gdi_text_size(x, gdi_dc(x, ARG(0))) : 16;
        char text[520]; int len = n > 511 ? 511 : (int)n;
        if (!sp || len <= 0 || !x || x86mem_read(e->mem, sp, text, (uint32_t)len) != 0) len = 0;
        text[len] = 0;
        int wd = len > 0 ? vg_gfx_text_measure(text, len, size, vg_gfx_softglyph_raster) : 0; if (wd < 0) wd = 0;
        uint32_t sz[2] = { (uint32_t)wd, (uint32_t)size };
        x86mem_write(c->mem, out, sz, 8);
    }
    RET(1); }
static int k_GetSysColor(X86Cpu *c, X86Thunk *t) { (void)t; switch (ARG(0)) { case 5: case 4: RET(0xFFFFFFu); case 15: RET(0xF0F0F0u); case 8: case 18: RET(0); case 6: RET(0x9A9A9Au); default: RET(0xC0C0C0u); } }
static int k_GetWindowDC(X86Cpu *c, X86Thunk *t) { (void)t; return k_ext_get_dc(c); }
static int k_CreatePalette(X86Cpu *c, X86Thunk *t) { (void)t; RET(0x00050001u); }
static int k_PatBlt(X86Cpu *c, X86Thunk *t) { (void)t; WinEnv *e = kenv(c); WinExt *x = winext(e); if (!x) RET(0); WinGdiBitmap *b = NULL; WinGdiDC *d = gdi_dc_resolve(c, x, ARG(0), &b); if (!d || !b) RET(0);
    uint32_t rop = ARG(5); VgGfxSurface dst = { b->w, b->h, (uint32_t *)x86mem_ptr(e->mem, b->px) }; uint32_t pat = 0; if (d->brush) { WinGdiObj *o = gdi_obj(x, d->brush); if (o) pat = o->color; }
    int n = vg_gfx_surface_rop(&dst, (int32_t)ARG(1), (int32_t)ARG(2), (int32_t)ARG(3), (int32_t)ARG(4), NULL, 0, 0, rop, pat); RET(n >= 0 ? 1u : 0u); }

/* =============================== USER32 =============================== */
#define VG_FAKE_HWND 0x00010001u
static void user_fill_msg(X86Cpu *c, uint32_t outp) { if (!outp) return; uint32_t m[6] = { VG_FAKE_HWND, 0x0012u, 0, 0, 0, 0 }; x86mem_write(c->mem, outp, m, 24); }
static int k_FindWindowA(X86Cpu *c, X86Thunk *t) { (void)t; (void)c; RET(0); }
static int k_FindWindowExA(X86Cpu *c, X86Thunk *t) { (void)t; (void)c; RET(0); }
static int k_GetWindowTextA(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t out = ARG(1); if (out) x86_wr8(c, out, 0); RET(0); }
static int k_GetWindowTextW(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t out = ARG(1); if (out) x86_wr16(c, out, 0); RET(0); }
static int k_SetWindowTextA(X86Cpu *c, X86Thunk *t) { (void)t; (void)c; RET(1); }
static int k_SetWindowTextW(X86Cpu *c, X86Thunk *t) { (void)t; (void)c; RET(1); }
static int k_GetClassNameA(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t out = ARG(1); if (out) x86_wr8(c, out, 0); RET(0); }
static int k_IsWindow(X86Cpu *c, X86Thunk *t) { (void)t; RET(ARG(0) == VG_FAKE_HWND ? 1u : 0u); }
static int k_IsWindowVisible(X86Cpu *c, X86Thunk *t) { (void)t; RET(1); }
static int k_ShowWindow(X86Cpu *c, X86Thunk *t) { (void)t; RET(1); }
static int k_GetWindowLongA(X86Cpu *c, X86Thunk *t) { (void)t; RET(0); }
static int k_SetWindowLongA(X86Cpu *c, X86Thunk *t) { (void)t; RET(0); }
static int k_GetClientRect(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t out = ARG(1); if (out) { int32_t r[4] = { 0, 0, 640, 480 }; x86mem_write(c->mem, out, r, 16); } RET(1); }
static int k_GetWindowRect(X86Cpu *c, X86Thunk *t) { return k_GetClientRect(c, t); }
static int k_AdjustWindowRect(X86Cpu *c, X86Thunk *t) { (void)t; (void)c; RET(1); }
static int k_GetAsyncKeyState(X86Cpu *c, X86Thunk *t) { (void)t; VgDiState *di = vg_di_shared(); uint32_t vk = ARG(0) & 0xFFu; int down = vg_di_vk_down(di, vk); int pressed = vg_di_vk_pressed(di, vk); RET((down ? 0x8000u : 0u) | (pressed ? 1u : 0u)); }
static int k_GetKeyState(X86Cpu *c, X86Thunk *t) { (void)t; VgDiState *di = vg_di_shared(); uint32_t vk = ARG(0) & 0xFFu; RET(vg_di_vk_down(di, vk) ? 0x8000u : 0u); }
static int k_GetCursorPos(X86Cpu *c, X86Thunk *t) { (void)t; VgDiState *di = vg_di_shared(); int32_t pt[2] = { 320 + di->axis[0] / 4, 240 + di->axis[1] / 4 }; if (ARG(0)) x86mem_write(c->mem, ARG(0), pt, 8); RET(1); }
static int k_SetCursorPos(X86Cpu *c, X86Thunk *t) { (void)t; VgDiState *di = vg_di_shared(); vg_di_set_axis(di, 0, ((int32_t)ARG(0) - 320) * 4); vg_di_set_axis(di, 1, ((int32_t)ARG(1) - 240) * 4); RET(1); }
static int k_SetTimer(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t id = ARG(1); RET(id ? id : 1u); }
static int k_KillTimer(X86Cpu *c, X86Thunk *t) { (void)t; RET(1); }
static int k_PostQuitMessage(X86Cpu *c, X86Thunk *t) { (void)t; WinExt *x = winext(kenv(c)); if (x) x->msg_quit_sent = 1; RET(0); }
static int k_PeekMessageA(X86Cpu *c, X86Thunk *t) { (void)t; WinExt *x = winext(kenv(c)); if (x && x->msg_quit_sent) { user_fill_msg(c, ARG(0)); RET(1); } if (x) x->msg_quit_sent = 1; user_fill_msg(c, ARG(0)); RET(1); }
static int k_GetMessageA(X86Cpu *c, X86Thunk *t) { (void)t; WinExt *x = winext(kenv(c)); if (x) x->msg_quit_sent = 1; user_fill_msg(c, ARG(0)); RET(0); }
static int k_TranslateMessage(X86Cpu *c, X86Thunk *t) { (void)t; RET(1); }
static int k_DispatchMessageA(X86Cpu *c, X86Thunk *t) { (void)t; RET(0); }
static int k_DefWindowProcA(X86Cpu *c, X86Thunk *t) { (void)t; RET(0); }
static int k_RegisterClassA(X86Cpu *c, X86Thunk *t) { (void)t; RET(0xC001u); }
static int k_RegisterClassExA(X86Cpu *c, X86Thunk *t) { (void)t; RET(0xC001u); }
static int k_CreateWindowExA(X86Cpu *c, X86Thunk *t) { (void)t; RET(VG_FAKE_HWND); }
static int k_DestroyWindow(X86Cpu *c, X86Thunk *t) { (void)t; RET(1); }
static int k_GetDlgItem(X86Cpu *c, X86Thunk *t) { (void)t; RET(VG_FAKE_HWND + 1u); }
static int k_SetDlgItemTextA(X86Cpu *c, X86Thunk *t) { (void)t; RET(1); }
static int k_GetDlgItemTextA(X86Cpu *c, X86Thunk *t) { (void)t; if (ARG(2)) x86_wr8(c, ARG(2), 0); RET(0); }
static int k_EnableWindow(X86Cpu *c, X86Thunk *t) { (void)t; RET(1); }
static int k_SetFocus(X86Cpu *c, X86Thunk *t) { (void)t; RET(0); }
static int k_GetFocus(X86Cpu *c, X86Thunk *t) { (void)t; RET(VG_FAKE_HWND); }
static int k_SetForegroundWindow(X86Cpu *c, X86Thunk *t) { (void)t; RET(1); }
static int k_GetParent(X86Cpu *c, X86Thunk *t) { (void)t; RET(0); }
static int k_MoveWindow(X86Cpu *c, X86Thunk *t) { (void)t; RET(1); }
static int k_SetWindowPos(X86Cpu *c, X86Thunk *t) { (void)t; RET(1); }
static int k_InvalidateRect(X86Cpu *c, X86Thunk *t) { (void)t; RET(1); }
static int k_UpdateWindow(X86Cpu *c, X86Thunk *t) { (void)t; RET(1); }
static int k_BeginPaint(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t out = ARG(1); if (out) { uint8_t z[64]; memset(z, 0, sizeof(z)); uint32_t hdc = 0x8D000000u; memcpy(z, &hdc, 4); x86mem_write(c->mem, out, z, 64); } RET(0x8D000000u); }
static int k_EndPaint(X86Cpu *c, X86Thunk *t) { (void)t; RET(1); }
static int k_GetMessagePos(X86Cpu *c, X86Thunk *t) { (void)t; RET(0); }
static int k_GetQueueStatus(X86Cpu *c, X86Thunk *t) { (void)t; RET(0); }
static int k_GetLastActivePopup(X86Cpu *c, X86Thunk *t) { (void)t; RET(ARG(0)); }
static int k_CharUpperA(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t p = ARG(0); if (p < 0x10000u) RET((uint32_t)toupper((int)p)); char b[1024]; int n = x86_rd_cstr(c, p, b, sizeof(b)); if (n < 0) n = (int)strlen(b); for (int i = 0; i < n; i++) b[i] = (char)toupper((unsigned char)b[i]); x86_wr_cstr(c, p, b, sizeof(b)); RET(p); }
static int k_CharLowerA(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t p = ARG(0); if (p < 0x10000u) RET((uint32_t)tolower((int)p)); char b[1024]; int n = x86_rd_cstr(c, p, b, sizeof(b)); if (n < 0) n = (int)strlen(b); for (int i = 0; i < n; i++) b[i] = (char)tolower((unsigned char)b[i]); x86_wr_cstr(c, p, b, sizeof(b)); RET(p); }
static int k_CharNextA(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t p = ARG(0); RET(x86_rd8(c, p) ? p + 1u : p); }
static int k_LoadStringA(X86Cpu *c, X86Thunk *t) { (void)t; if (ARG(2)) x86_wr8(c, ARG(2), 0); RET(0); }
static int k_LoadCursorA(X86Cpu *c, X86Thunk *t) { (void)t; RET(0x00020001u); }
static int k_LoadIconA(X86Cpu *c, X86Thunk *t) { (void)t; RET(0x00020002u); }
static int k_GetProcessWindowStation(X86Cpu *c, X86Thunk *t) { (void)t; RET(0x00030001u); }
static int k_GetUserObjectInformationA(X86Cpu *c, X86Thunk *t) { (void)t; RET(0); }
static int k_SendMessageA(X86Cpu *c, X86Thunk *t) { (void)t; RET(0); }
static int k_PostMessageA(X86Cpu *c, X86Thunk *t) { (void)t; RET(1); }
/* wsprintfA (cdecl varargs): %d %i %u %x %X %s %c %p %% with flags/width/zero-pad, l/ll/I64 length */
static int k_wsprintfA(X86Cpu *c, X86Thunk *t) {
    (void)t; uint32_t dst = ARG(0), fmtp = ARG(1); char fmt[512]; x86_rd_cstr(c, fmtp, fmt, sizeof(fmt));
    char out[1024]; size_t ol = 0; uint32_t ap = c->r[4] + 8u; const char *p = fmt;
    while (*p && ol + 80 < sizeof(out)) {
        if (*p != '%') { out[ol++] = *p++; continue; }
        p++; if (*p == '%') { out[ol++] = '%'; p++; continue; }
        if (!*p) break;
        char spec[32]; int si = 0; spec[si++] = '%';
        while (*p && strchr("-+ #0", *p) && si < 24) spec[si++] = *p++;
        while (*p >= '0' && *p <= '9' && si < 24) spec[si++] = *p++;
        int lenmod = 0; /* 0=int, 2=64-bit */
        if (*p == 'l') { if (p[1] == 'l') { lenmod = 2; p += 2; } else { lenmod = 0; p++; } }
        else if (*p == 'I' && p[1] == '6' && p[2] == '4') { lenmod = 2; p += 3; }
        char conv = *p; if (!conv) break; p++;
        char tmp[256]; int n = 0;
        if (conv == 'd' || conv == 'i') { long long v; if (lenmod == 2) { uint64_t q = 0; x86mem_read(c->mem, ap, &q, 8); ap += 8; v = (long long)q; } else { v = (int32_t)x86_rd32(c, ap); ap += 4; }
            char hf[40]; memcpy(hf, spec, (size_t)si); hf[si] = 0; strcat(hf, "lld"); n = snprintf(tmp, sizeof(tmp), hf, v); }
        else if (conv == 'u' || conv == 'x' || conv == 'X' || conv == 'o') { unsigned long long v; if (lenmod == 2) { uint64_t q = 0; x86mem_read(c->mem, ap, &q, 8); ap += 8; v = q; } else { v = x86_rd32(c, ap); ap += 4; }
            char hf[40]; memcpy(hf, spec, (size_t)si); hf[si] = 0; hf[si] = 'l'; hf[si + 1] = 'l'; hf[si + 2] = conv; hf[si + 3] = 0; n = snprintf(tmp, sizeof(tmp), hf, v); }
        else if (conv == 'c') { int ch = (int)x86_rd32(c, ap); ap += 4; tmp[0] = (char)ch; tmp[1] = 0; n = 1; }
        else if (conv == 's') { uint32_t sp = x86_rd32(c, ap); ap += 4; char sbuf[600]; if (sp) { if (x86_rd_cstr(c, sp, sbuf, sizeof(sbuf)) < 0) sbuf[sizeof(sbuf) - 1] = 0; } else strcpy(sbuf, "(null)");
            char hf[40]; memcpy(hf, spec, (size_t)si); hf[si] = 0; strcat(hf, "s"); n = snprintf(tmp, sizeof(tmp), hf, sbuf); }
        else if (conv == 'p') { uint32_t v = x86_rd32(c, ap); ap += 4; n = snprintf(tmp, sizeof(tmp), "%08X", v); }
        else { tmp[0] = '%'; tmp[1] = conv; tmp[2] = 0; n = 2; }
        if (n > 0) { size_t take = (size_t)n; if (ol + take + 1 >= sizeof(out)) take = sizeof(out) - 1 - ol; memcpy(out + ol, tmp, take); ol += take; }
    }
    out[ol] = 0; x86mem_write(c->mem, dst, out, (uint32_t)ol + 1); RET((uint32_t)ol);
}

/* =============================== ADVAPI32 =============================== */
static WinRegKey *reg_find(WinExt *x, const char *path) { for (int i = 0; i < WIN_EXT_MAX_REG; i++) if (x->reg[i].used && strcasecmp(x->reg[i].path, path) == 0) return &x->reg[i]; return NULL; }
static WinRegKey *reg_open(WinExt *x, const char *path, int create) {
    WinRegKey *k = reg_find(x, path); if (k) return k; if (!create) return NULL;
    for (int i = 0; i < WIN_EXT_MAX_REG; i++) if (!x->reg[i].used) { memset(&x->reg[i], 0, sizeof(x->reg[i])); x->reg[i].used = 1; x->reg[i].handle = 0x89000000u | (uint32_t)i; snprintf(x->reg[i].path, sizeof(x->reg[i].path), "%s", path); return &x->reg[i]; }
    return NULL;
}
static WinRegKey *reg_from_handle(WinExt *x, uint32_t h) { if ((h & 0xFFFFFF00u) == 0x89000000u) { int i = (int)(h & 0xffu); if (i < WIN_EXT_MAX_REG && x->reg[i].used) return &x->reg[i]; } return NULL; }
static uint32_t reg_open_impl(X86Cpu *c, uint32_t hkey, uint32_t subp, int wide, int create, uint32_t *err_out) {
    WinEnv *e = kenv(c); WinExt *x = winext(e); if (!x) { if (err_out) *err_out = 8; return 0; }
    char sub[160]; if (wide) kwd_to_ansi(c, subp, sub, sizeof(sub)); else x86_rd_cstr(c, subp, sub, sizeof(sub));
    WinRegKey *parent = reg_from_handle(x, hkey);
    char path[160]; if (parent && sub[0]) snprintf(path, sizeof(path), "%s\\%s", parent->path, sub); else if (parent) snprintf(path, sizeof(path), "%s", parent->path); else snprintf(path, sizeof(path), "%s", sub);
    WinRegKey *k = reg_open(x, path, create);
    if (!k) { if (err_out) *err_out = 2; return 0; }
    if (err_out) *err_out = 0; return k->handle;
}
static int k_RegOpenKeyExA(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t err = 0; uint32_t h = reg_open_impl(c, ARG(0), ARG(1), 0, 0, &err); if (h && ARG(4)) x86_wr32(c, ARG(4), h); RET(err); }
static int k_RegOpenKeyExW(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t err = 0; uint32_t h = reg_open_impl(c, ARG(0), ARG(1), 1, 0, &err); if (h && ARG(4)) x86_wr32(c, ARG(4), h); RET(err); }
static int k_RegCreateKeyExA(X86Cpu *c, X86Thunk *t) { (void)t; WinExt *x = winext(kenv(c)); uint32_t err = 0; char sub[160]; x86_rd_cstr(c, ARG(1), sub, sizeof(sub));
    WinRegKey *before = NULL; WinRegKey *parent = x ? reg_from_handle(x, ARG(0)) : NULL; char path[160]; if (parent && sub[0]) snprintf(path, sizeof(path), "%s\\%s", parent->path, sub); else snprintf(path, sizeof(path), "%s", sub);
    if (x) before = reg_find(x, path);
    uint32_t h = reg_open_impl(c, ARG(0), ARG(1), 0, 1, &err);
    if (h && ARG(7)) x86_wr32(c, ARG(7), h); if (h && ARG(8)) x86_wr32(c, ARG(8), before ? 2u : 1u); RET(err); }
static int k_RegCreateKeyExW(X86Cpu *c, X86Thunk *t) { (void)t; WinExt *x = winext(kenv(c)); uint32_t err = 0; char sub[160]; kwd_to_ansi(c, ARG(1), sub, sizeof(sub));
    WinRegKey *before = NULL; WinRegKey *parent = x ? reg_from_handle(x, ARG(0)) : NULL; char path[160]; if (parent && sub[0]) snprintf(path, sizeof(path), "%s\\%s", parent->path, sub); else snprintf(path, sizeof(path), "%s", sub);
    if (x) before = reg_find(x, path);
    uint32_t h = reg_open_impl(c, ARG(0), ARG(1), 1, 1, &err);
    if (h && ARG(7)) x86_wr32(c, ARG(7), h); if (h && ARG(8)) x86_wr32(c, ARG(8), before ? 2u : 1u); RET(err); }
static WinRegVal *reg_find_val(WinRegKey *k, const char *name) { const char *n = name && name[0] ? name : ""; for (int i = 0; i < WIN_EXT_MAX_REGVALS; i++) if (k->vals[i].used && strcasecmp(k->vals[i].name, n) == 0) return &k->vals[i]; return NULL; }
static uint32_t reg_query_impl(X86Cpu *c, WinExt *x, uint32_t hkey, uint32_t namep, int wide, uint32_t typep, uint32_t datap, uint32_t cbp) {
    WinRegKey *k = x ? reg_from_handle(x, hkey) : NULL; if (!k) return 2;
    char name[64]; if (wide) kwd_to_ansi(c, namep, name, sizeof(name)); else if (namep) x86_rd_cstr(c, namep, name, sizeof(name)); else name[0] = 0;
    WinRegVal *v = reg_find_val(k, name); if (!v) return 2;
    uint32_t cb = 0; if (cbp) { x86mem_read(c->mem, cbp, &cb, 4); }
    uint32_t wr = cb < v->len ? cb : v->len;
    if (datap && wr) x86mem_write(c->mem, datap, v->data, wr);
    if (typep) x86_wr32(c, typep, v->type);
    if (cbp) x86_wr32(c, cbp, v->len);
    return (datap && cb < v->len) ? 234u : 0u; /* ERROR_MORE_DATA when the caller's buffer was too small */
}
static int k_RegQueryValueExA(X86Cpu *c, X86Thunk *t) { (void)t; RET(reg_query_impl(c, winext(kenv(c)), ARG(0), ARG(1), 0, ARG(3), ARG(4), ARG(5))); }
static int k_RegQueryValueExW(X86Cpu *c, X86Thunk *t) { (void)t; RET(reg_query_impl(c, winext(kenv(c)), ARG(0), ARG(1), 1, ARG(3), ARG(4), ARG(5))); }
static uint32_t reg_set_impl(X86Cpu *c, WinExt *x, uint32_t hkey, uint32_t namep, int wide, uint32_t type, uint32_t datap, uint32_t cb) {
    WinRegKey *k = x ? reg_from_handle(x, hkey) : NULL; if (!k) return 6;
    char name[64]; if (wide) kwd_to_ansi(c, namep, name, sizeof(name)); else if (namep) x86_rd_cstr(c, namep, name, sizeof(name)); else name[0] = 0;
    WinRegVal *v = reg_find_val(k, name);
    if (!v) { for (int i = 0; i < WIN_EXT_MAX_REGVALS; i++) if (!k->vals[i].used) { v = &k->vals[i]; memset(v, 0, sizeof(*v)); v->used = 1; snprintf(v->name, sizeof(v->name), "%s", name[0] ? name : ""); break; } }
    if (!v) return 8;
    v->type = type; v->len = cb > sizeof(v->data) ? (uint32_t)sizeof(v->data) : cb;
    if (datap && v->len) x86mem_read(c->mem, datap, v->data, v->len);
    return 0;
}
static int k_RegSetValueExA(X86Cpu *c, X86Thunk *t) { (void)t; RET(reg_set_impl(c, winext(kenv(c)), ARG(0), ARG(1), 0, ARG(3), ARG(4), ARG(5))); }
static int k_RegSetValueExW(X86Cpu *c, X86Thunk *t) { (void)t; RET(reg_set_impl(c, winext(kenv(c)), ARG(0), ARG(1), 1, ARG(3), ARG(4), ARG(5))); }
static int k_RegDeleteValueA(X86Cpu *c, X86Thunk *t) { (void)t; WinExt *x = winext(kenv(c)); WinRegKey *k = x ? reg_from_handle(x, ARG(0)) : NULL; if (!k) RET(6); char name[64] = {0}; if (ARG(1)) x86_rd_cstr(c, ARG(1), name, sizeof(name));
    WinRegVal *v = reg_find_val(k, name); if (!v) RET(2); v->used = 0; RET(0); }
static int k_RegDeleteKeyA(X86Cpu *c, X86Thunk *t) { (void)t; WinExt *x = winext(kenv(c)); WinRegKey *k = x ? reg_from_handle(x, ARG(0)) : NULL; if (!k) RET(6); k->used = 0; RET(0); }
static int k_RegEnumKeyExA(X86Cpu *c, X86Thunk *t) { (void)t; RET(259u); /* ERROR_NO_MORE_ITEMS */ }
static int k_RegEnumValueA(X86Cpu *c, X86Thunk *t) { (void)t; RET(259u); }
static int k_RegQueryInfoKeyA(X86Cpu *c, X86Thunk *t) { (void)t; WinExt *x = winext(kenv(c)); WinRegKey *k = x ? reg_from_handle(x, ARG(0)) : NULL; if (!k) RET(6);
    uint32_t nvals = 0; for (int i = 0; i < WIN_EXT_MAX_REGVALS; i++) if (k->vals[i].used) nvals++;
    if (ARG(6)) x86_wr32(c, ARG(6), nvals); if (ARG(7)) x86_wr32(c, ARG(7), 64); if (ARG(8)) x86_wr32(c, ARG(8), 0);
    if (ARG(9)) x86_wr32(c, ARG(9), 0); if (ARG(10)) x86_wr32(c, ARG(10), 128); if (ARG(11)) x86_wr32(c, ARG(11), 0); RET(0); }
static int k_RegOpenKeyA(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t err = 0; uint32_t h = reg_open_impl(c, ARG(0), ARG(1), 0, 0, &err); if (h && ARG(2)) x86_wr32(c, ARG(2), h); RET(err); }
static int k_RegQueryValueA(X86Cpu *c, X86Thunk *t) { (void)t; RET(2); }
static int k_RegFlushKey(X86Cpu *c, X86Thunk *t) { (void)t; RET(0); }
static int k_RegCloseKey(X86Cpu *c, X86Thunk *t) { (void)t; (void)c; RET(0); }
static int k_GetUserNameW(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t buf = ARG(0), szp = ARG(1); uint32_t sz = 0; if (szp) x86mem_read(c->mem, szp, &sz, 4);
    if (!buf || sz < 5) { if (szp) x86_wr32(c, szp, 5); RET(0); } k_ansi_to_wide_guest_copy(c, buf, "user", 5); if (szp) x86_wr32(c, szp, 5); RET(1); }
static uint64_t crypt_next(WinExt *x) { uint64_t s = x ? x->rng : 0x9E3779B97F4A7C15ull; if (!s) s = 0x2545F4914F6CDD1Dull; s ^= s << 13; s ^= s >> 7; s ^= s << 17; if (s == 0) s = 0x9E3779B97F4A7C15ull; if (x) x->rng = s; return s; }
static int k_CryptAcquireContextA(X86Cpu *c, X86Thunk *t) { (void)t; uint32_t out = ARG(0); if (out) x86_wr32(c, out, 0x00040001u); RET(1); }
static int k_CryptReleaseContext(X86Cpu *c, X86Thunk *t) { (void)t; RET(1); }
static int k_CryptGenRandom(X86Cpu *c, X86Thunk *t) { (void)t; WinExt *x = winext(kenv(c)); uint32_t len = ARG(1), buf = ARG(2); if (len > 65536) len = 65536;
    for (uint32_t o = 0; o < len; o += 8) { uint64_t r = crypt_next(x); uint32_t n = len - o < 8 ? len - o : 8; x86mem_write(c->mem, buf + o, &r, n); } RET(1); }
static int k_SystemFunction036(X86Cpu *c, X86Thunk *t) { (void)t; WinExt *x = winext(kenv(c)); uint32_t buf = ARG(0), len = ARG(1); if (len > 65536) len = 65536;
    for (uint32_t o = 0; o < len; o += 8) { uint64_t r = crypt_next(x); uint32_t n = len - o < 8 ? len - o : 8; x86mem_write(c->mem, buf + o, &r, n); } RET(1); }
static int k_CryptCreateHash(X86Cpu *c, X86Thunk *t) { (void)t; WinExt *x = winext(kenv(c)); if (x) crypt_next(x); uint32_t out = ARG(4); if (out) x86_wr32(c, out, 0x00040002u); RET(1); }
static int k_CryptHashData(X86Cpu *c, X86Thunk *t) { (void)t; WinExt *x = winext(kenv(c)); if (x) { uint64_t r = crypt_next(x); x->rng = r; } RET(1); }
static int k_CryptGetHashParam(X86Cpu *c, X86Thunk *t) { (void)t; RET(0); }
static int k_CryptDestroyHash(X86Cpu *c, X86Thunk *t) { (void)t; RET(1); }
