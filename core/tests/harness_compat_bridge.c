/* harness_bridge.c — tests for C3 graphics plan + C4 media caps/PCM ring + C5 routing rules. C99. */
#include "vgemu/compat/gfx_bridge.h"
#include "vgemu/compat/media_bridge.h"
#include "vgemu/compat/route.h"
#include <stdio.h>
#include <string.h>
static int pass, fail;
#define OK(cond, name) do { if (cond) { pass++; printf("PASS %s\n", name); } else { fail++; printf("FAIL %s\n", name); } } while (0)
int main(void) {
    /* C3: synthetic 2D frame plan for a GDI/DirectDraw game: create surface, upload sprite sheet, blit 3 sprites, present */
    VgGfxPlan p; vg_gfx_plan_init(&p, VG_GFX_GDI, VG_BACKEND_SOFT_RASTER);
    vg_gfx_emit_create_surface(&p, 1280, 720); uint32_t tex = vg_gfx_emit_upload_texture(&p, 1024, 1024) > 0 ? p.next_texture_id - 1 : 0;
    for (int i = 0; i < 3; i++) vg_gfx_emit_blit(&p, tex, (uint32_t)(100 * i), 50, 64, 64);
    vg_gfx_emit_stretch_dibits(&p, tex, 0, 768, 1280, 720, 0, 0, 1280, 720); vg_gfx_emit_present(&p);
    char buf[256]; vg_gfx_plan_describe(&p, buf, sizeof(buf)); printf("  %s\n", buf);
    OK(p.ncmds == 7 && p.stats[VG_GFX_CMD_DRAW_SPRITE] == 3 && p.stats[VG_GFX_CMD_STRETCH_BLIT] == 1 && p.stats[VG_GFX_CMD_PRESENT] == 1 && !p.overflow, "C3 plan: GDI surface/upload/3 blits/stretch/present ordered");
    const VgGfxCaps *c = vg_gfx_caps(VG_GFX_D3D11); OK(c && c->primary == VG_BACKEND_DXVK_MOLTENVK && strstr(c->license_note, "DXVK") && strstr(c->primary_how, "MoltenVK"), "C3 caps: D3D11 -> DXVK(zlib)+MoltenVK(Apache-2.0)");
    c = vg_gfx_caps(VG_GFX_GDI); OK(c && c->emulation_feasible == 1 && c->primary == VG_BACKEND_SOFT_RASTER, "C3 caps: GDI -> CPU surface -> Metal blit");
    c = vg_gfx_caps(VG_GFX_OPENGL); OK(c && c->primary == VG_BACKEND_ANGLE_METAL && strstr(c->license_note, "BSD-3"), "C3 caps: OpenGL -> ANGLE(BSD-3)");
    OK(p.stats[VG_GFX_CMD_PRESENT] == 1 && vg_gfx_caps((VgGfxApi)99) == NULL, "C3 caps guard invalid api");
    /* C4: capability table + PCM ring/mix */
    const VgMediaCaps *m = vg_media_caps(VG_MEDIA_DSOUND); OK(m && strstr(m->ios_route, "AudioPCM") && m->implemented_now == 1, "C4 caps: DirectSound -> PCM ring -> AudioPCM");
    m = vg_media_caps(VG_MEDIA_XAUDIO2); OK(m && strstr(m->third_party, "FAudio") && strstr(m->third_party, "zlib"), "C4 caps: XAudio2/FAudio(zlib) evaluated");
    m = vg_media_caps(VG_MEDIA_WMV); OK(m && strstr(m->windows_host, "MF"), "C4 caps: WMV -> Media Foundation on Windows host, iOS blocked");
    VgPcmRing r; vg_pcm_init(&r); int16_t src[256]; for (int i = 0; i < 256; i++) src[i] = (int16_t)(i * 100 - 12000);
    uint32_t w = vg_pcm_write(&r, src, 256); int16_t out[256]; uint32_t rd = vg_pcm_read(&r, out, 256);
    OK(w == 256 && rd == 256 && memcmp(out, src, sizeof(src)) == 0 && r.dropped == 0, "C4 PCM ring: 256-sample write/read roundtrip");
    int16_t dmix[4] = { 1000, -1000, 30000, -32000 }, s2[4] = { 1000, -1000, 30000, -30000 }; vg_pcm_mix_into(dmix, s2, 4, 128);
    OK(dmix[0] == 1500 && dmix[1] == -1500 && dmix[2] == 32767 && dmix[3] == -32768, "C4 PCM mix: gain q8 + saturation clamps to +/-32767");
    /* C5: routing rules */
    Pe32Info pe; memset(&pe, 0, sizeof(pe)); pe.machine = 0x14c; pe.bits = 32; pe.subsystem = 3;
    VgRouteInput in; memset(&in, 0, sizeof(in)); in.pe = &pe;
    VgRouteDecision d = vg_route_classify(&in); OK(d.route == VG_ROUTE_COMPAT_X86_32 && d.priority == 1, "C5: plain x86 console PE -> COMPAT_X86_32");
    in.native_engine = "cmvs"; d = vg_route_classify(&in); OK(d.route == VG_ROUTE_NATIVE_ENGINE && d.priority == 0, "C5: native engine hint wins over compat");
    in.native_engine = NULL; pe.is_protected = 1; strcpy(pe.packer, "Enigma"); d = vg_route_classify(&in); OK(d.route == VG_ROUTE_BLOCKED_PROTECTED, "C5: protected exe -> BLOCKED_PROTECTED (never interpreted)");
    pe.is_protected = 0; pe.is_pe32plus = 1; pe.bits = 64; pe.machine = 0x8664; in.looks_unity_il2cpp = 1; d = vg_route_classify(&in); OK(d.route == VG_ROUTE_BLOCKED_UNITY_IL2CPP, "C5: x64 Unity IL2CPP -> BLOCKED_UNITY_IL2CPP");
    in.looks_unity_il2cpp = 0; in.native_engine = "renpy"; d = vg_route_classify(&in); OK(d.route == VG_ROUTE_NATIVE_ENGINE, "C5: Ren'Py exe -> native renpy engine (even if x64)");
    in.native_engine = NULL; pe.has_com = 1; d = vg_route_classify(&in); OK(d.route == VG_ROUTE_BLOCKED_MANAGED_CLR, "C5: CLR assembly -> BLOCKED_MANAGED_CLR");
    pe.has_com = 0; in.looks_unity_mono = 1; d = vg_route_classify(&in); OK(d.route == VG_ROUTE_COMPAT_X64_LATER && d.priority == 2, "C5: x64 Unity Mono -> COMPAT_X64_LATER (future)");
    memset(&pe, 0, sizeof(pe)); pe.machine = 0x14c; pe.bits = 32; in.looks_unity_mono = 0; in.pe = &pe; in.imports_d3d12 = 1; d = vg_route_classify(&in); OK(d.route == VG_ROUTE_BLOCKED_D3D12_32BIT, "C5: 32-bit D3D12 -> BLOCKED_D3D12_32BIT");
    in.imports_d3d12 = 0; in.imports_d3d11 = 1; d = vg_route_classify(&in); OK(d.route == VG_ROUTE_COMPAT_X86_32 && strstr(d.gfx_path, "DXVK"), "C5: x86 D3D11 title -> COMPAT_X86_32 + DXVK/MoltenVK gfx path");
    char text[1536]; vg_media_caps_text(text, sizeof(text)); vg_gfx_caps_text(text, sizeof(text));
    OK(strlen(text) > 100, "caps text rendering for diagnostics");
    printf("SUMMARY harness_bridge PASS=%d FAIL=%d\n", pass, fail);
    return fail ? 1 : 0;
}
