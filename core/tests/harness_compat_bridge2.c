/* harness_compat_bridge2.c — R11 tests for the real C3 soft-raster executor (gfx_bridge) and the real C4 audio /
 * input building blocks (media_bridge): mixer, resampler, DirectSound Lock/Unlock/Play, DirectInput state, WAV.
 * Original project test code (compat-runtime-dev, R11). C99. */
#include "vgemu/compat/gfx_bridge.h"
#include "vgemu/compat/media_bridge.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int pass, fail;
#define OK(cond, name) do { if (cond) { pass++; printf("PASS %s\n", name); } else { fail++; printf("FAIL %s (line %d)\n", name, __LINE__); } } while (0)

/* R12: C3 Metal upload hook recorder (stands in for the Swift MTLTexture.replace hook on the C side) */
typedef struct { int calls; uint32_t w, h, hash; uint32_t px[16]; uint64_t bytes; } UploadRec;
static UploadRec g_up;
static void upload_cb(void *user, const uint32_t *bg, uint32_t w, uint32_t h, uint32_t hash) {
    UploadRec *u = (UploadRec *)user;
    u->calls++; u->w = w; u->h = h; u->hash = hash; u->bytes += (uint64_t)w * h * 4u;
    if (w * h <= 16u && bg) memcpy(u->px, bg, (size_t)w * h * 4u);
}

static int push_cmd(VgGfxPlan *p, uint32_t kind, uint32_t tex, uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh, uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh, uint32_t flags, uint32_t color, uint32_t key) {
    VgGfxCmd c; memset(&c, 0, sizeof(c));
    c.kind = kind; c.texture_id = tex; c.src_x = sx; c.src_y = sy; c.src_w = sw; c.src_h = sh; c.dst_x = dx; c.dst_y = dy; c.dst_w = dw; c.dst_h = dh;
    c.flags = flags; c.color = color; c.colorkey = key;
    return vg_gfx_plan_push(p, &c);
}

int main(void) {
    /* ================= C3: surfaces ================= */
    VgGfxSurface s; memset(&s, 0, sizeof(s));
    OK(vg_gfx_surface_init(&s, 0, 4) != 0 && s.px == NULL, "C3 surface: init rejects zero width");
    OK(vg_gfx_surface_init(&s, 4, 4) == 0 && s.w == 4 && s.h == 4 && s.px != NULL, "C3 surface: init 4x4 RGBA8888");
    vg_gfx_surface_clear(&s, 0xFF102030u);
    uint32_t h0 = vg_gfx_surface_hash(&s);
    OK(vg_gfx_surface_get(&s, 0, 0) == 0xFF102030u && vg_gfx_surface_get(&s, 3, 3) == 0xFF102030u && vg_gfx_surface_get(&s, 4, 0) == 0 && vg_gfx_surface_get(&s, -1, 0) == 0, "C3 surface: clear fills, out-of-bounds get = 0");
    vg_gfx_surface_put(&s, 1, 1, 0xFFAABBCCu);
    OK(vg_gfx_surface_get(&s, 1, 1) == 0xFFAABBCCu && vg_gfx_surface_hash(&s) != h0 && h0 != 0, "C3 surface: put + hash changes (FNV-1a)");
    vg_gfx_surface_clear(&s, 0);
    vg_gfx_surface_fill_rect(&s, -1, -1, 3, 3, 0xFF00FF00u);
    OK(vg_gfx_surface_get(&s, 0, 0) == 0xFF00FF00u && vg_gfx_surface_get(&s, 1, 1) == 0xFF00FF00u && vg_gfx_surface_get(&s, 2, 2) == 0 && vg_gfx_surface_get(&s, 1, 2) == 0, "C3 surface: fill_rect clips negative origin");
    vg_gfx_surface_free(&s);
    OK(s.px == NULL && s.w == 0, "C3 surface: free clears state");

    /* ================= C3: executor over the command plan ================= */
    VgGfxExecutor ex; vg_gfx_exec_init(&ex);
    /* 4x4 sprite: colorkey magenta at (0,0),(3,3); alpha/colour gradient elsewhere */
    uint32_t sprite[16];
    for (int i = 0; i < 16; i++) sprite[i] = 0xFF000000u | (uint32_t)(i * 0x00010101u) | 0x00000010u;
    sprite[0] = 0xFFFF00FFu; sprite[15] = 0xFFFF00FFu;
    OK(vg_gfx_exec_stage_texture(&ex, 1, sprite, 4, 4) == 0, "C3 exec: stage 4x4 sprite texture (id 1)");

    VgGfxPlan p; vg_gfx_plan_init(&p, VG_GFX_GDI, VG_BACKEND_SOFT_RASTER);
    vg_gfx_emit_create_surface(&p, 64, 32);
    vg_gfx_emit_upload_texture(&p, 4, 4);                       /* tex id 1 */
    vg_gfx_emit_clear(&p, 0xFF000000u);
    vg_gfx_emit_blit_keyed(&p, 1, 4, 4, 4, 4, 0xFFFF00FFu);     /* keyed 1:1 draw at (4,4) */
    OK(p.ncmds == 4 && p.stats[VG_GFX_CMD_CLEAR] == 1 && p.stats[VG_GFX_CMD_DRAW_SPRITE] == 1, "C3 plan: R11 emitters counted in plan stats");
    int ran = vg_gfx_exec_run(&ex, &p);
    OK(ran == 4 && ex.has_surface && ex.surf.w == 64 && ex.surf.h == 32, "C3 exec: surface created 64x32, 4 commands run");
    OK(vg_gfx_surface_get(&ex.surf, 4, 4) == 0xFF000000u && vg_gfx_surface_get(&ex.surf, 7, 7) == 0xFF000000u, "C3 exec: colorkey pixels leave destination intact");
    OK(vg_gfx_surface_get(&ex.surf, 5, 4) == sprite[1] && vg_gfx_surface_get(&ex.surf, 6, 5) == sprite[6], "C3 exec: opaque sprite pixels copied 1:1");
    OK(ex.stats.key_skips == 2 && ex.stats.draws == 1 && ex.stats.blend_writes == 0 && ex.stats.pixel_writes == 64 * 32 + 14, "C3 exec: stats key_skips=2 draws=1 opaque writes=14");

    /* stretch-blit: 2x2 texture (id 2) scaled to 8x8 at (20,0), nearest neighbour */
    uint32_t quad[4] = { 0xFF010203u, 0xFF040506u, 0xFF070809u, 0xFF0A0B0Cu };
    vg_gfx_exec_stage_texture(&ex, 2, quad, 2, 2);
    VgGfxPlan p2; vg_gfx_plan_init(&p2, VG_GFX_DDRAW, VG_BACKEND_SOFT_RASTER);
    vg_gfx_emit_stretch_dibits(&p2, 2, 0, 0, 2, 2, 20, 0, 8, 8);
    vg_gfx_exec_run(&ex, &p2);
    OK(vg_gfx_surface_get(&ex.surf, 20, 0) == quad[0] && vg_gfx_surface_get(&ex.surf, 23, 3) == quad[0] && vg_gfx_surface_get(&ex.surf, 24, 0) == quad[1] && vg_gfx_surface_get(&ex.surf, 20, 4) == quad[2] && vg_gfx_surface_get(&ex.surf, 27, 7) == quad[3], "C3 exec: stretch blit 2x2 -> 8x8 nearest neighbour quadrant mapping");
    OK(ex.stats.stretch_draws == 1 && vg_gfx_surface_get(&ex.surf, 28, 0) == 0xFF000000u, "C3 exec: stretch stats + no write outside 8x8 dst rect");

    /* alpha blend + additive blend through two more plans (1x1 staged textures) */
    uint32_t alphaW = 0x80FFFFFFu, addpx = 0xFF102030u;
    vg_gfx_exec_stage_texture(&ex, 3, &alphaW, 1, 1);
    vg_gfx_exec_stage_texture(&ex, 4, &addpx, 1, 1);
    VgGfxPlan p3; vg_gfx_plan_init(&p3, VG_GFX_DDRAW, VG_BACKEND_SOFT_RASTER);
    push_cmd(&p3, VG_GFX_CMD_FILL_RECT, 0, 0, 0, 0, 0, 0, 0, 8, 8, 0, 0xFF000000u, 0);
    push_cmd(&p3, VG_GFX_CMD_UPLOAD_TEXTURE, 3, 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 0);
    push_cmd(&p3, VG_GFX_CMD_DRAW_SPRITE, 3, 0, 0, 1, 1, 0, 0, 1, 1, VG_GFX_FLAG_ALPHA, 0, 0); /* 0x80FFFFFF over black */
    vg_gfx_exec_run(&ex, &p3);
    OK(vg_gfx_surface_get(&ex.surf, 0, 0) == 0xFF808080u, "C3 exec: alpha 0x80 source over black -> 0xFF808080");
    VgGfxPlan p4; vg_gfx_plan_init(&p4, VG_GFX_DDRAW, VG_BACKEND_SOFT_RASTER);
    push_cmd(&p4, VG_GFX_CMD_UPLOAD_TEXTURE, 4, 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 0);
    push_cmd(&p4, VG_GFX_CMD_DRAW_SPRITE, 4, 0, 0, 1, 1, 0, 0, 1, 1, VG_GFX_FLAG_ADD, 0, 0);      /* 0xFF102030 over 0xFF808080 */
    vg_gfx_exec_run(&ex, &p4);
    OK(vg_gfx_surface_get(&ex.surf, 0, 0) == 0xFF90A0B0u && vg_gfx_surface_get(&ex.surf, 1, 0) == 0xFF000000u, "C3 exec: additive blend 0xFF808080 + 0xFF102030 -> 0xFF90A0B0 (saturating)");
    { /* additive saturation: 0xF0 + 0x80 clamps to 0xFF */
        uint32_t d0 = 0xFFF0E0D0u, s0 = 0xFF908070u, exp = 0xFFFFFFFFu; uint32_t *pp = (uint32_t *)malloc(4); memcpy(pp, &d0, 4);
        VgGfxSurface one = { 1, 1, pp };
        vg_gfx_surface_blit(&one, 0, 0, 1, 1, &(VgGfxSurface){ 1, 1, &s0 }, 0, 0, 1, 1, VG_GFX_FLAG_ADD, 0);
        OK(one.px[0] == exp, "C3 surface: additive blend saturates channels at 0xFF");
        free(pp);
    }
    /* scissor: fill entire primary with red but scissor to (8,8,8,8) -> only that rect changes */
    vg_gfx_surface_clear(&ex.surf, 0xFF000000u);
    VgGfxPlan p5; vg_gfx_plan_init(&p5, VG_GFX_GDI, VG_BACKEND_SOFT_RASTER);
    vg_gfx_emit_set_scissor(&p5, 8, 8, 8, 8);
    vg_gfx_emit_fill_rect(&p5, 0, 0, 64, 32, 0xFFFF0000u);
    vg_gfx_exec_run(&ex, &p5);
    OK(vg_gfx_surface_get(&ex.surf, 8, 8) == 0xFFFF0000u && vg_gfx_surface_get(&ex.surf, 15, 15) == 0xFFFF0000u && vg_gfx_surface_get(&ex.surf, 7, 8) == 0xFF000000u && vg_gfx_surface_get(&ex.surf, 16, 8) == 0xFF000000u && vg_gfx_surface_get(&ex.surf, 8, 16) == 0xFF000000u, "C3 exec: scissor clips fill_rect to 8x8");
    /* keyed blit clipped by scissor: sprite dst (4..8) with scissor (6,6,8,8) writes only (6..8)x(6..8);
     * (6,6)=src(2,2), (7,6)=src(3,2), (7,7)=src(3,3)=colorkey -> skipped, outside scissor stays black, (8,8) stays red */
    {
        VgGfxPlan p6; vg_gfx_plan_init(&p6, VG_GFX_GDI, VG_BACKEND_SOFT_RASTER);
        vg_gfx_emit_set_scissor(&p6, 6, 6, 8, 8);
        vg_gfx_emit_blit_keyed(&p6, 1, 4, 4, 4, 4, 0xFFFF00FFu);
        vg_gfx_exec_run(&ex, &p6);
        OK(vg_gfx_surface_get(&ex.surf, 6, 6) == sprite[10] && vg_gfx_surface_get(&ex.surf, 7, 6) == sprite[11] && vg_gfx_surface_get(&ex.surf, 7, 7) == 0xFF000000u && vg_gfx_surface_get(&ex.surf, 5, 5) == 0xFF000000u && vg_gfx_surface_get(&ex.surf, 8, 8) == 0xFFFF0000u, "C3 exec: scissor clips keyed sprite (dst-mapped source coords preserved, key pixel skipped)");
    }
    /* present hashes */
    VgGfxPlan p7; vg_gfx_plan_init(&p7, VG_GFX_GDI, VG_BACKEND_SOFT_RASTER);
    vg_gfx_emit_present(&p7);
    vg_gfx_exec_run(&ex, &p7);
    uint32_t hA = ex.stats.last_hash;
    vg_gfx_surface_put(&ex.surf, 0, 0, 0xFF123456u);
    vg_gfx_exec_run(&ex, &p7);
    OK(ex.stats.presents == 2 && ex.stats.first_hash == hA && ex.stats.last_hash != hA && ex.stats.hash_chain != 0, "C3 exec: two presents -> first_hash fixed, last_hash changes after pixel edit, chain advances");
    char line[320]; vg_gfx_exec_describe(&ex, line, sizeof(line));
    OK(strstr(line, "exec surface=64x32") && strstr(line, "presents=2") && strstr(line, "hash=0x") && strstr(line, "blend="), "C3 exec: describe line has surface/stats/hash");
    /* determinism: identical plan on a fresh executor -> identical present hash */
    {
        VgGfxExecutor ex2; vg_gfx_exec_init(&ex2);
        vg_gfx_exec_stage_texture(&ex2, 1, sprite, 4, 4);
        VgGfxPlan d; vg_gfx_plan_init(&d, VG_GFX_GDI, VG_BACKEND_SOFT_RASTER);
        vg_gfx_emit_create_surface(&d, 64, 32); vg_gfx_emit_upload_texture(&d, 4, 4); vg_gfx_emit_clear(&d, 0xFF000000u); vg_gfx_emit_blit_keyed(&d, 1, 4, 4, 4, 4, 0xFFFF00FFu); vg_gfx_emit_present(&d);
        vg_gfx_exec_run(&ex2, &d);
        VgGfxExecutor ex3; vg_gfx_exec_init(&ex3);
        vg_gfx_exec_stage_texture(&ex3, 1, sprite, 4, 4);
        vg_gfx_exec_run(&ex3, &d);
        OK(ex2.stats.last_hash == ex3.stats.last_hash && ex2.stats.presents == 1 && ex2.stats.cmds_run == 5, "C3 exec: deterministic present hash across independent executors");
        vg_gfx_exec_free(&ex2); vg_gfx_exec_free(&ex3);
    }
    /* ROPs */
    {
        VgGfxSurface a, b; vg_gfx_surface_init(&a, 4, 4); vg_gfx_surface_init(&b, 4, 4);
        for (int i = 0; i < 16; i++) { b.px[i] = 0xFF000000u | (uint32_t)(i * 0x00001010u); a.px[i] = 0xFF010101u; }
        int n1 = vg_gfx_surface_rop(&a, 0, 0, 4, 4, &b, 0, 0, 0x00CC0020u, 0);
        int c1 = a.px[5] == (b.px[5] | 0xFF000000u);
        int n2 = vg_gfx_surface_rop(&a, 0, 0, 4, 4, &b, 0, 0, 0x00660046u, 0); /* XOR: identical src/dst -> 0 -> 0xFF000000 */
        int c2 = (a.px[5] == 0xFF000000u && n2 == 16);
        int n3 = vg_gfx_surface_rop(&a, 0, 0, 2, 2, NULL, 0, 0, 0x00F00021u, 0xFF334455u); /* PATCOPY */
        int c3 = a.px[0] == 0xFF334455u;
        int n4 = vg_gfx_surface_rop(&a, 0, 0, 2, 2, NULL, 0, 0, 0x00000042u, 0);            /* BLACKNESS */
        int c4 = a.px[0] == 0xFF000000u;
        int n5 = vg_gfx_surface_rop(&a, 0, 0, 2, 2, NULL, 0, 0, 0x00FF0062u, 0);            /* WHITENESS */
        int c5 = a.px[4] == 0xFFFFFFFFu && a.px[2] == 0xFF000000u;
        int n6 = vg_gfx_surface_rop(&a, 0, 0, 2, 2, &b, 0, 0, 0x12345678u, 0);              /* unsupported */
        OK(n1 == 16 && c1 && c2 && c3 && n3 == 4 && n4 == 4 && c4 && n5 == 4 && c5 && n6 == -1, "C3 ROP: SRCCOPY / SRCINVERT / PATCOPY / BLACKNESS / WHITENESS ok, bad rop rejected");
        vg_gfx_surface_free(&a); vg_gfx_surface_free(&b);
    }
    { VgGfxPlan big; vg_gfx_plan_init(&big, VG_GFX_GDI, VG_BACKEND_SOFT_RASTER); int lastok = 0; for (int i = 0; i < VG_GFX_MAX_CMDS + 5; i++) lastok = vg_gfx_emit_present(&big); OK(big.ncmds == VG_GFX_MAX_CMDS && big.overflow == 1 && lastok == -1, "C3 plan: overflow flagged after 256 commands"); }
    { const VgGfxCaps *c = vg_gfx_caps(VG_GFX_DDRAW); OK(c && c->emulation_feasible == 1 && strstr(c->primary_how, "vg_gfx_surface_blit") != NULL, "C3 caps: DirectDraw -> CPU surface with colorkey/ROP blit"); }
    vg_gfx_exec_free(&ex);
    OK(ex.surf.px == NULL && ex.tex[1].px == NULL, "C3 exec: free releases surface + staged textures");

    /* ================= C4: resampler ================= */
    OK(vg_pcm_resample_count(4096, 48000, 24000) == 2048 && vg_pcm_resample_count(3, 8000, 44100) == 17 && vg_pcm_resample_count(100, 48000, 44100) == 92, "C4 resample: source frame count (down 2:1, up ceil)");
    {
        int16_t ramp[16]; for (int i = 0; i < 16; i++) ramp[i] = (int16_t)(i * 100);
        int16_t down[8]; uint32_t nd = vg_pcm_resample_linear(ramp, 16, 48000, down, 8, 24000);
        int okd = nd == 8; for (int i = 0; i < 8; i++) if (down[i] != ramp[2 * i]) okd = 0;
        OK(okd, "C4 resample: 48k->24k exact 2:1 decimation");
        int16_t up[32]; uint32_t nu = vg_pcm_resample_linear(ramp, 8, 24000, up, 16, 48000);
        OK(nu == 16 && up[0] == ramp[0] && up[1] == 50 && up[2] == ramp[1] && up[3] == 150 && up[14] == ramp[7], "C4 resample: 24k->48k linear interpolation midpoints");
    }
    /* ================= C4: mixer ================= */
    {
        static int16_t c1000[400], c500[400], out[1200];
        for (int i = 0; i < 400; i++) { c1000[i] = 1000; c500[i] = 500; }
        VgAudioMixer mx; vg_mix_init(&mx, 48000);
        int v = vg_mix_play(&mx, c1000, 100, 48000, 0, 256, 0);
        OK(v == 0 && vg_mix_active_voices(&mx) == 1, "C4 mixer: play voice 0 at 48k");
        uint32_t n = vg_mix_render(&mx, out, 50);
        int okc = n == 50; for (int i = 0; i < 50; i++) if (out[i * 2] != 1000 || out[i * 2 + 1] != 1000) okc = 0;
        OK(okc, "C4 mixer: 48k voice gain 256 centre pan -> L=R=1000 for 50 frames");
        vg_mix_render(&mx, out, 100);
        OK(vg_mix_active_voices(&mx) == 0, "C4 mixer: non-looping voice ends after its 100 frames");
        vg_mix_stop_all(&mx);
        int vp = vg_mix_play(&mx, c1000, 400, 48000, 0, 256, -256);
        uint32_t np = vg_mix_render(&mx, out, 8);
        OK(vp >= 0 && np == 8 && out[0] == 2000 && out[1] == 0 && out[14] == 2000 && out[15] == 0, "C4 mixer: hard-left pan (-256) -> L=2000, R=0");
        vg_mix_stop_all(&mx);
        static const int16_t four[4] = { 1, 2, 3, 4 };
        vg_mix_play(&mx, four, 4, 48000, 1, 256, 0);
        vg_mix_render(&mx, out, 10);
        OK(out[0] == 1 && out[2] == 2 && out[4] == 3 && out[6] == 4 && out[8] == 1 && out[10] == 2 && out[12] == 3 && out[14] == 4 && out[16] == 1 && out[18] == 2, "C4 mixer: looping 4-sample voice repeats 1,2,3,4,1,2,3,4,1,2");
        vg_mix_stop_all(&mx);
        vg_mix_play(&mx, c1000, 100, 48000, 0, 256, 0); vg_mix_play(&mx, c500, 100, 48000, 0, 256, 0);
        vg_mix_render(&mx, out, 4);
        OK(out[0] == 1500 && out[1] == 1500, "C4 mixer: two voices summed (1000+500=1500)");
        vg_mix_stop_all(&mx);
        static int16_t big1[16], big2[16]; for (int i = 0; i < 16; i++) { big1[i] = 30000; big2[i] = 10000; }
        vg_mix_play(&mx, big1, 16, 48000, 0, 256, 0); vg_mix_play(&mx, big2, 16, 48000, 0, 256, 0);
        vg_mix_render(&mx, out, 16);
        OK(out[0] == 32767 && out[1] == 32767 && mx.clipped > 0 && mx.peak_abs == 40000, "C4 mixer: saturation clamps 40000 -> 32767, tracks clipped/peak");
        vg_mix_stop_all(&mx);
        int vr = vg_mix_play(&mx, c1000, 100, 24000, 0, 256, 0);
        vg_mix_render(&mx, out, 60);
        int okr = vr >= 0; for (int i = 0; i < 60; i++) if (out[i * 2] != 1000) okr = 0; /* 100 frames @24k -> 200 frames @48k */
        int still_active = (vg_mix_active_voices(&mx) == 1);
        vg_mix_render(&mx, out, 150);
        int stopped_after = (vg_mix_active_voices(&mx) == 0);
        OK(okr && still_active && stopped_after, "C4 mixer: 24k voice upsampled into 48k output, ends after 100 src frames (~200 out frames)");
        vg_mix_stop_all(&mx);
        /* streaming ring voice */
        int sid = vg_mix_stream_open(&mx, 48000, 256, 0);
        int16_t ramp[64]; for (int i = 0; i < 64; i++) ramp[i] = (int16_t)(i * 10);
        uint32_t wrote = vg_mix_stream_write(&mx, ramp, 64);
        uint32_t got = vg_mix_render(&mx, out, 32);
        int oks = sid >= 0 && wrote == 64 && got == 32; for (int i = 0; i < 32; i++) if (out[i * 2] != ramp[i]) oks = 0;
        OK(oks, "C4 mixer: stream ring 64 samples -> 32 output frames match source ramp");
        vg_mix_stream_close(&mx, sid);
    }
    /* ================= C4: DirectSound buffer model ================= */
    {
        VgDsBuffer b; OK(vg_ds_init(&b, 8, 48000) == 0, "C4 DS: init 8-frame 48k buffer");
        int16_t *p1 = NULL, *p2 = NULL; uint32_t n1 = 0, n2 = 0;
        int lk = vg_ds_lock(&b, 6, 4, &p1, &n1, &p2, &n2);
        OK(lk == 0 && n1 == 2 && n2 == 2 && p1 == b.data + 6 && p2 == b.data, "C4 DS: Lock(6,4) wraps -> two spans (2 frames @6, 2 frames @0)");
        p1[0] = 40; p1[1] = 41; p2[0] = 42; p2[1] = 43;
        int lk2 = vg_ds_lock(&b, 0, 2, &p1, &n1, &p2, &n2);
        int ul = vg_ds_unlock(&b, 4);
        OK(lk2 == -2 && ul == 4 && b.write_pos == 2 && b.filled == 4 && b.locked == 0, "C4 DS: second Lock rejected while locked; Unlock(4) advances write cursor to 2");
        VgDsBuffer b2; vg_ds_init(&b2, 8, 48000);
        static int16_t pat8[8] = { 10, 20, 30, 40, 50, 60, 70, 80 };
        vg_ds_lock(&b2, 0, 8, &p1, &n1, &p2, &n2); memcpy(p1, pat8, sizeof(pat8)); vg_ds_unlock(&b2, 8);
        OK(n1 == 8 && n2 == 0 && b2.filled == 8 && b2.write_pos == 0, "C4 DS: full 8-frame write commits (write cursor wraps to 0, filled=8)");
        vg_ds_play(&b2, 1, 256, 0, 1);
        VgDsBuffer *one[1] = { &b2 };
        int16_t out[32]; uint32_t m = vg_ds_mix(one, 1, out, 16, 48000);
        int okm = m == 16 && b2.playing == 1 && b2.frames_played >= 15;
        for (int i = 0; i < 16; i++) if (out[i * 2] != pat8[i % 8] || out[i * 2 + 1] != pat8[i % 8]) okm = 0;
        OK(okm, "C4 DS: looping Play -> 16 mixed frames repeat 8-sample pattern");
        vg_ds_stop(&b2);
        vg_ds_lock(&b2, 0, 8, &p1, &n1, &p2, &n2); memcpy(p1, pat8, sizeof(pat8)); vg_ds_unlock(&b2, 8); /* refill for the non-loop pass */
        vg_ds_play(&b2, 0, 256, 0, 1);
        vg_ds_mix(one, 1, out, 12, 48000);
        OK(b2.playing == 0 && b2.underruns >= 1 && out[14] == 80 && out[16] == 0 && out[18] == 0 && out[20] == 0, "C4 DS: non-looping buffer plays 8 frames then underruns, then silence");
        VgDsBuffer b3; vg_ds_init(&b3, 16, 24000);
        static int16_t k2000[16]; for (int i = 0; i < 16; i++) k2000[i] = 2000;
        vg_ds_lock(&b3, 0, 16, &p1, &n1, &p2, &n2); memcpy(p1, k2000, sizeof(k2000)); vg_ds_unlock(&b3, 16);
        vg_ds_play(&b3, 0, 256, 0, 1);
        VgDsBuffer *three[1] = { &b3 };
        uint32_t m3 = vg_ds_mix(three, 1, out, 24, 48000);
        int ok3 = m3 == 24 && out[0] == 2000 && out[46] == 2000 && b3.frames_played >= 11 && b3.frames_played <= 13;
        OK(ok3, "C4 DS: 24k buffer mixed into 48k output at half speed (16 src frames ~ 32 out frames)");
        vg_ds_free(&b); vg_ds_free(&b2); vg_ds_free(&b3);
        OK(b.data == NULL && b2.data == NULL && b3.data == NULL, "C4 DS: free releases buffers");
    }
    /* ================= C4: DirectInput state ================= */
    {
        VgDiState di; vg_di_init(&di);
        vg_di_set_key(&di, 0x1C, 1); /* DIK_RETURN */
        OK(vg_di_key_down(&di, 0x1C) && vg_di_key_pressed(&di, 0x1C) && !vg_di_key_released(&di, 0x1C), "C4 DI: key down + pressed edge before poll");
        uint8_t kb[256]; int nd = vg_di_read_keyboard(&di, kb);
        OK(nd == 1 && kb[0x1C] == 0x80 && kb[0x01] == 0, "C4 DI: GetDeviceState keyboard table has DIK_RETURN=0x80");
        vg_di_poll(&di);
        OK(vg_di_key_down(&di, 0x1C) && !vg_di_key_pressed(&di, 0x1C) && di.poll_count == 1, "C4 DI: poll latches edge (pressed clears, down stays)");
        vg_di_set_key(&di, 0x1C, 0);
        OK(!vg_di_key_down(&di, 0x1C) && vg_di_key_released(&di, 0x1C) && vg_di_key_pressed(&di, 0x1C) == 0, "C4 DI: release edge reported once");
        vg_di_poll(&di);
        OK(!vg_di_key_released(&di, 0x1C), "C4 DI: release edge clears on next poll");
        vg_di_set_vk(&di, 0x0D, 1);
        OK(vg_di_vk_down(&di, 0x0D) && vg_di_vk_pressed(&di, 0x0D) && !vg_di_vk_pressed(&di, 0x0D), "C4 DI: VK pressed latch is consume-on-read (GetAsyncKeyState low bit)");
        vg_di_set_axis(&di, 0, 5000); vg_di_set_axis(&di, 1, -5000); vg_di_set_axis(&di, 9, 100);
        OK(di.axis[0] == 1000 && di.axis[1] == -1000 && di.axis[9] == 0, "C4 DI: axes clamp to +/-1000, bad index ignored");
        vg_di_set_buttons(&di, 0x5); vg_di_poll(&di); vg_di_set_buttons(&di, 0x1);
        OK(di.buttons == 1 && di.buttons_prev == 5, "C4 DI: buttons latch across poll");
        VgDiState *sh = vg_di_shared();
        OK(sh != NULL && sh == vg_di_shared() && vg_di_key_down(sh, 0x39) == 0, "C4 DI: shared process-wide device state");
        vg_di_set_key(sh, 0x39, 1); OK(vg_di_key_down(vg_di_shared(), 0x39) == 1, "C4 DI: shared state visible via vg_di_shared()"); vg_di_set_key(sh, 0x39, 0);
    }
    /* ================= C4: WAV parser ================= */
    {
        uint8_t wav[64]; memset(wav, 0, sizeof(wav));
        memcpy(wav, "RIFF", 4); wav[4] = 52; memcpy(wav + 8, "WAVE", 4);
        memcpy(wav + 12, "fmt ", 4); wav[16] = 16;
        wav[20] = 1; wav[22] = 1; wav[24] = 0x22; wav[25] = 0x56; /* rate 22050 */
        wav[34] = 16; wav[32] = 2; /* block_align 2, bits 16 */
        memcpy(wav + 36, "data", 4); wav[40] = 8;
        VgWavInfo wi; int wr = vg_wav_parse(wav, sizeof(wav), &wi);
        OK(wr == 0 && wi.format_tag == 1 && wi.channels == 1 && wi.rate == 22050 && wi.bits == 16 && wi.block_align == 2 && wi.data_offset == 44 && wi.data_bytes == 8 && wi.frames == 4, "C4 WAV: PCM 22050Hz mono 16-bit header parsed (4 frames)");
        wav[0] = 'X'; OK(vg_wav_parse(wav, sizeof(wav), &wi) < 0, "C4 WAV: non-RIFF rejected");
        VgWavInfo wi2; OK(vg_wav_parse(wav, 8, &wi2) < 0, "C4 WAV: truncated header rejected");
    }
    { const VgMediaCaps *m = vg_media_caps(VG_MEDIA_DINPUT); OK(m && m->implemented_now == 1 && strstr(m->ios_route, "VgDiState") != NULL, "C4 caps: DirectInput -> VgDiState shared with TouchControls (implemented_now=1)"); }
    { const VgMediaCaps *m = vg_media_caps(VG_MEDIA_DSOUND); OK(m && strstr(m->ios_route, "VgDsBuffer") != NULL && strstr(m->ios_route, "AudioPCM") != NULL, "C4 caps: DirectSound route mentions VgDsBuffer ring + AudioPCM"); }

    /* ================= R12: C3 present -> Metal texture upload hook (hash fingerprint kept) ================= */
    {
        VgGfxExecutor exu; vg_gfx_exec_init(&exu);
        uint32_t t2[4] = { 0xFF102030u, 0xFF405060u, 0xFF708090u, 0xFFA0B0C0u };
        vg_gfx_exec_stage_texture(&exu, 1, t2, 2, 2);
        VgGfxPresentSink sink; vg_gfx_sink_init(&sink, upload_cb, &g_up);
        g_up.calls = 0; g_up.bytes = 0; g_up.w = g_up.h = g_up.hash = 0; memset(g_up.px, 0, sizeof(g_up.px));
        VgGfxPlan mp; vg_gfx_plan_init(&mp, VG_GFX_GDI, VG_BACKEND_SOFT_RASTER);
        vg_gfx_emit_create_surface(&mp, 4, 4);
        vg_gfx_emit_upload_texture(&mp, 2, 2);
        vg_gfx_emit_clear(&mp, 0xFF000000u);
        vg_gfx_emit_stretch_dibits(&mp, 1, 0, 0, 2, 2, 0, 0, 4, 4);
        vg_gfx_emit_present(&mp);
        int mr = vg_gfx_exec_run_sink(&exu, &mp, &sink);
        uint32_t h1 = sink.last_hash;
        OK(mr == 5 && sink.frames_seen == 1 && sink.uploads == 1 && g_up.calls == 1 && sink.upload_bytes == 64 && g_up.bytes == 64 && g_up.w == 4 && g_up.h == 4 && g_up.hash == h1, "R12 C3 Metal sink: PRESENT hands 4x4 BGRA frame (64 B) to the upload hook; hash fingerprint recorded");
        int px_ok = 1; for (int yy = 0; yy < 4; yy++) for (int xx = 0; xx < 4; xx++) { uint32_t want = t2[(yy / 2) * 2 + (xx / 2)]; if (g_up.px[yy * 4 + xx] != want) px_ok = 0; }
        OK(px_ok && g_up.px[0] == 0xFF102030u && g_up.px[15] == 0xFFA0B0C0u, "R12 C3 Metal sink: uploaded pixels equal the stretched 2x2->4x4 surface (pixel-exact upload)");
        vg_gfx_surface_put(&exu.surf, 0, 0, 0xFFABCDEFu);
        VgGfxPlan mp2; vg_gfx_plan_init(&mp2, VG_GFX_GDI, VG_BACKEND_SOFT_RASTER); vg_gfx_emit_present(&mp2);
        vg_gfx_exec_run_sink(&exu, &mp2, &sink);
        OK(sink.frames_seen == 2 && sink.uploads == 2 && g_up.calls == 2 && sink.upload_bytes == 128 && g_up.px[0] == 0xFFABCDEFu && sink.last_hash != h1, "R12 C3 Metal sink: second PRESENT after pixel edit uploads new frame; hash changes (fingerprint + upload kept together)");
        uint32_t fr[16]; uint32_t fn = vg_gfx_exec_last_frame(&exu, fr, 16);
        int fr_ok = fn == 16; for (int i = 0; i < 16; i++) if (fr[i] != exu.surf.px[i]) fr_ok = 0;
        OK(fr_ok && vg_gfx_exec_last_frame(&exu, fr, 5) == 5 && vg_gfx_exec_last_frame(NULL, fr, 16) == 0, "R12 C3 Metal sink: vg_gfx_exec_last_frame returns the presented BGRA snapshot (capacity-capped)");
        OK(sink.last_hash == exu.stats.last_hash && exu.stats.first_hash == h1 && sink.last_seq == exu.last_frame_seq && exu.stats.presents == 2, "R12 C3: present hash chain / first_hash / frame sequence unchanged (FNV-1a fingerprint tests still green)");
        VgGfxPlan mp3; vg_gfx_plan_init(&mp3, VG_GFX_GDI, VG_BACKEND_SOFT_RASTER); vg_gfx_emit_present(&mp3);
        int u0 = sink.uploads; vg_gfx_exec_run(&exu, &mp3);
        OK(sink.uploads == u0 && exu.stats.presents == 3 && exu.last_frame_seq == 3, "R12 C3: plain vg_gfx_exec_run(Present) advances the frame snapshot without invoking a sink");
        vg_gfx_exec_free(&exu);
        OK(exu.last_frame == NULL && exu.last_frame_w == 0, "R12 C3 exec free releases the presented-frame snapshot");
    }
    /* ================= R12: SoftGlyphRaster-compatible C glyph raster + text on C3 surface ================= */
    {
        VgSoftGlyph g, g2;
        OK(vg_gfx_softglyph_raster('A', 16, &g) == 1 && g.width == 10 && g.height == 14 && g.alpha[0] == 0 && g.alpha[2] == 255 && g.alpha[6] == 255, "R12 SoftGlyphRaster: 'A' @16px -> 10x14 coverage glyph, scaled 2x, top row = 01110 pattern");
        OK(vg_gfx_softglyph_raster('a', 16, &g2) == 1 && g2.width == g.width && g2.height == g.height && memcmp(g.alpha, g2.alpha, (size_t)g.width * g.height) == 0, "R12 SoftGlyphRaster: lowercase 'a' maps to the uppercase glyph shape");
        VgSoftGlyph sp; int spo = vg_gfx_softglyph_raster(' ', 16, &sp); int sp_nonzero = 0; for (int i = 0; i < sp.width * sp.height; i++) if (sp.alpha[i]) sp_nonzero = 1;
        OK(spo == 1 && sp.width == 10 && sp.height == 14 && sp_nonzero == 0, "R12 SoftGlyphRaster: space -> blank 10x14 advance glyph");
        VgSoftGlyph bx; OK(vg_gfx_softglyph_raster(0x4E2D, 16, &bx) == 1 && bx.width == 10 && bx.alpha[0] == 255 && bx.alpha[9] == 255 && bx.alpha[22] == 0 && vg_gfx_softglyph_raster(0x01, 16, &g) == 0, "R12 SoftGlyphRaster: non-ASCII printable -> box glyph; control char rejected");
        VgGfxSurface ts; vg_gfx_surface_init(&ts, 48, 16); vg_gfx_surface_clear(&ts, 0xFF000000u);
        int adv = vg_gfx_draw_text_raster(&ts, "A", 1, 0, 0, 16, 0xFFFFFFFFu, vg_gfx_softglyph_raster);
        OK(adv == 12 && vg_gfx_surface_get(&ts, 2, 0) == 0xFFFFFFFFu && vg_gfx_surface_get(&ts, 3, 1) == 0xFFFFFFFFu && vg_gfx_surface_get(&ts, 0, 0) == 0xFF000000u && vg_gfx_surface_get(&ts, 12, 0) == 0xFF000000u, "R12 text draw: 'A' at (0,0) size 16 -> advance 12 px, coverage pixels white, holes stay background");
        int mw = vg_gfx_text_measure("A B", 3, 16, vg_gfx_softglyph_raster);
        int adv2 = vg_gfx_draw_text_raster(&ts, "A B", 3, 0, 0, 16, 0xFFFFFFFFu, vg_gfx_softglyph_raster);
        OK(mw == 36 && adv2 == 36 && vg_gfx_surface_get(&ts, 26, 0) == 0xFFFFFFFFu && vg_gfx_surface_get(&ts, 12 + 2, 0) == 0xFF000000u, "R12 text draw: measure == draw advance for 3 glyphs (14+12+10... = 36 px), space is blank, 'B' lands at x=24");
        VgGfxSurface t2s; vg_gfx_surface_init(&t2s, 16, 16); vg_gfx_surface_clear(&t2s, 0xFF000000u);
        vg_gfx_draw_text_raster(&t2s, ".", 1, 0, 0, 16, 0xFFFF0000u, vg_gfx_softglyph_raster);
        OK(vg_gfx_surface_get(&t2s, 2, 10) == 0xFFFF0000u && vg_gfx_surface_get(&t2s, 5, 13) == 0xFFFF0000u && vg_gfx_surface_get(&t2s, 0, 0) == 0xFF000000u, "R12 text draw: '.' tinted red 0xFFFF0000 lands at bottom rows (x2..5, y10..13)");
        VgGfxSurface t3s; vg_gfx_surface_init(&t3s, 16, 16); vg_gfx_surface_clear(&t3s, 0xFF000000u);
        vg_gfx_draw_text_raster(&t3s, ".", 1, 0, 0, 16, 0x80FFFF00u, vg_gfx_softglyph_raster);
        OK(vg_gfx_surface_get(&t3s, 2, 10) == 0xFF808000u, "R12 text draw: alpha 0x80 yellow over black -> 0xFF808000 (source-over coverage blend)");
        int neg = vg_gfx_surface_get(&ts, 0, 0) == 0xFF000000u; /* surface untouched outside glyph cells */
        OK(vg_gfx_draw_text_raster(NULL, "A", 1, 0, 0, 16, 0xFFFFFFFFu, vg_gfx_softglyph_raster) == -1 && vg_gfx_text_measure(NULL, 1, 16, vg_gfx_softglyph_raster) == -1 && neg, "R12 text draw: NULL args rejected (-1)");
        vg_gfx_surface_free(&ts); vg_gfx_surface_free(&t2s); vg_gfx_surface_free(&t3s);
    }
    /* ================= R12: C4 ring/mixer -> AVAudioEngine pull source (VgAudioHost) ================= */
    {
        VgAudioHost *h = vg_audio_host_create(48000);
        OK(h != NULL && h->out_rate == 48000 && vg_audio_host_pull_s16(NULL, NULL, 4) == 0, "R12 C4 host: create 48k pull source; NULL-safe pull");
        static const int16_t four[4] = { 10, 20, 30, 40 };
        int v = vg_audio_host_play_pcm(h, four, 4, 48000, 1, 256, 0);
        float fo[16]; uint32_t fn = vg_audio_host_pull_f32(h, fo, 8);
        int fo_ok = v == 0 && fn == 8 && fo[0] > 0.00030f && fo[0] < 0.00031f && fo[1] == fo[0] && fo[2] > 0.00060f && fo[8] == fo[0] && fo[14] > 0.00120f;
        OK(fo_ok, "R12 C4 host: AVAudioSourceNode pull_f32: mono loop 10,20,30,40,10,20,30,40 -> interleaved float L=R=f/32768");
        uint64_t pulls = 0, frm = 0; uint32_t act = 0, pk = 0; vg_audio_host_stats(h, &pulls, &frm, &act, &pk);
        OK(pulls == 1 && frm == 8 && act == 1 && pk == 40, "R12 C4 host: stats after one pull (pulls=1 frames=8 active=1 peak=40)");
        vg_audio_host_destroy(h);
        VgAudioHost *r = vg_audio_host_create(48000);
        int16_t ramp64[64]; for (int i = 0; i < 64; i++) ramp64[i] = (int16_t)(i * 10);
        uint32_t wr = vg_audio_host_ring_write(r, ramp64, 50); /* 48 frames + look-ahead samples for the interpolating stream */
        int16_t so[64]; uint32_t rn = vg_audio_host_pull_s16(r, so, 32);
        int rok = wr == 50 && rn == 32; for (int i = 0; i < 32; i++) if (so[i * 2] != ramp64[i] || so[i * 2 + 1] != ramp64[i]) rok = 0;
        OK(rok, "R12 C4 host: ring_write 50 ramp samples -> pull_s16 32 stereo frames L=R=ramp 0..310 (C4 ring -> pull path)");
        float ff[64]; uint32_t fn2 = vg_audio_host_pull_f32(r, ff, 16);
        OK(fn2 == 16 && ff[0] > 0.0097f && ff[0] < 0.0098f && ff[1] == ff[0] && ff[30] > 0.0143f && ff[30] < 0.0144f && ff[31] == ff[30], "R12 C4 host: pull_f32 continues the stream: 16 float frames 320..470 (frame 0 = 320/32768, frame 15 = 470/32768, L=R)");
        vg_audio_host_stats(r, &pulls, &frm, &act, &pk);
        OK(frm == 48 && pk == 470 && act == 0, "R12 C4 host: cumulative frames=48 peak=470 from the ring stream (active_voices counts mixer voices only: 0)");
        vg_audio_host_destroy(r);
    }

    printf("SUMMARY harness_compat_bridge2 PASS=%d FAIL=%d\n", pass, fail);
    return fail ? 1 : 0;
}
