/* route.c — C5 routing strategy implementation: native engine first, compat runtime only as fallback. C99. */
#include "vgemu/compat/route.h"
#include <stdio.h>
#include <string.h>
#include <ctype.h>

const char *vg_route_name(VgRoute r) {
    switch (r) {
    case VG_ROUTE_NATIVE_ENGINE: return "NATIVE_ENGINE";
    case VG_ROUTE_COMPAT_X86_32: return "COMPAT_X86_32";
    case VG_ROUTE_COMPAT_X64_LATER: return "COMPAT_X64_LATER";
    case VG_ROUTE_BLOCKED_PROTECTED: return "BLOCKED_PROTECTED";
    case VG_ROUTE_BLOCKED_MANAGED_CLR: return "BLOCKED_MANAGED_CLR";
    case VG_ROUTE_BLOCKED_UNITY_IL2CPP: return "BLOCKED_UNITY_IL2CPP";
    case VG_ROUTE_BLOCKED_16BIT: return "BLOCKED_16BIT";
    case VG_ROUTE_BLOCKED_D3D12_32BIT: return "BLOCKED_D3D12_32BIT";
    default: return "NOT_PE";
    }
}
const char *vg_route_priority_label(int p) { return p == 0 ? "P0 native-first" : p == 1 ? "P1 compat-ready" : p == 2 ? "P2 future" : "P3 blocked"; }
static int contains_ci(const char *hay, const char *needle) {
    if (!hay || !needle || !*needle) return 0;
    for (; *hay; hay++) { const char *a = hay, *b = needle; while (*a && *b && tolower((unsigned char)*a) == tolower((unsigned char)*b)) { a++; b++; } if (!*b) return 1; }
    return 0;
}
void vg_route_fill_in_from_pe(VgRouteInput *in, const Pe32Info *pe) {
    in->pe = pe; in->imports_d3d12 = in->imports_d3d11 = in->imports_ddraw_d3d8 = 0;
    for (int i = 0; i < pe->import_dll_count; i++) {
        const char *d = pe->import_dlls[i];
        if (contains_ci(d, "d3d12")) in->imports_d3d12 = 1;
        if (contains_ci(d, "d3d11") || contains_ci(d, "dxgi")) in->imports_d3d11 = 1;
        if (contains_ci(d, "ddraw") || contains_ci(d, "d3d8") || contains_ci(d, "d3d9")) in->imports_ddraw_d3d8 = 1;
    }
}
VgRouteDecision vg_route_classify(const VgRouteInput *in) {
    VgRouteDecision d; memset(&d, 0, sizeof(d)); d.gfx_path = "-";
    const Pe32Info *pe = in->pe;
    /* 1. native engines always win: Moonreel native engines operate on game data directly */
    if (in->native_engine && in->native_engine[0] && strcmp(in->native_engine, "none") != 0) {
        d.route = VG_ROUTE_NATIVE_ENGINE; d.name = vg_route_name(d.route); d.detail = "native engine available -> native path preferred; compat runtime not used"; d.priority = 0; return d;
    }
    if (!pe) { d.route = VG_ROUTE_NOT_PE; d.name = vg_route_name(d.route); d.detail = "no PE parsed"; d.priority = 3; return d; }
    /* 2. protection gate: packed exes are never executed by the interpreter */
    if (pe->is_protected) {
        d.route = VG_ROUTE_BLOCKED_PROTECTED; d.name = vg_route_name(d.route); d.detail = "packed/protected image (Enigma/VMProtect/UPX/MPRESS/.adata): needs native engine data path or offline handling"; d.priority = 3; return d;
    }
    /* 3. 16-bit DOS/NE (MZ only without PE signature is reported by parser as error; heuristic machine==0) */
    if (pe->machine == 0 || pe->machine == 0x0) { d.route = VG_ROUTE_BLOCKED_16BIT; d.name = vg_route_name(d.route); d.detail = "16-bit/DOS image: out of scope"; d.priority = 3; return d; }
    /* 4. 64-bit images */
    if (pe->is_pe32plus || pe->machine == 0x8664) {
        if (pe->has_com) { d.route = VG_ROUTE_BLOCKED_MANAGED_CLR; d.name = vg_route_name(d.route); d.detail = ".NET/CLR assembly: not a compat-runtime target"; d.priority = 3; return d; }
        if (in->looks_unity_il2cpp) { d.route = VG_ROUTE_BLOCKED_UNITY_IL2CPP; d.name = vg_route_name(d.route); d.detail = "Unity IL2CPP x64 (+ D3D12): out of scope for now; asset/text tooling only"; d.gfx_path = "none (D3D12 IL2CPP)"; d.priority = 3; return d; }
        d.route = VG_ROUTE_COMPAT_X64_LATER; d.name = vg_route_name(d.route); d.detail = "64-bit PE: native 64-bit process or future x64 compat; not implemented in this round"; d.gfx_path = in->imports_d3d12 ? "D3D12->Metal (vkd3d-proton LGPL / Madeira-style, not integrated)" : (in->imports_d3d11 ? "DXVK(zlib)+MoltenVK(Apache-2.0) eval" : "GDI/DX via host"); d.priority = 2; return d;
    }
    /* 5. 32-bit x86 */
    if (in->imports_d3d12) { d.route = VG_ROUTE_BLOCKED_D3D12_32BIT; d.name = vg_route_name(d.route); d.detail = "32-bit D3D12: no iOS Metal path currently"; d.gfx_path = "none"; d.priority = 3; return d; }
    if (in->looks_unity_il2cpp) { d.route = VG_ROUTE_BLOCKED_UNITY_IL2CPP; d.name = vg_route_name(d.route); d.detail = "Unity IL2CPP title: asset/text tooling only"; d.priority = 3; return d; }
    d.route = VG_ROUTE_COMPAT_X86_32; d.name = vg_route_name(d.route); d.priority = 1;
    if (in->imports_d3d11) { d.detail = "32-bit x86 GUI (D3D11/DXGI): interpreter + GDI/DXGI->Metal bridge"; d.gfx_path = "D3D11: DXVK(zlib)+MoltenVK(Apache-2.0) eval, or native D3D11 on Windows host"; }
    else if (in->imports_ddraw_d3d8) { d.detail = "32-bit x86 GUI (DirectDraw/D3D7-9): interpreter + legacy 2D/3D bridge"; d.gfx_path = "DirectDraw/GDI -> CPU surface -> Metal texture blit; D3D9 via DXVK eval"; }
    else if (pe->subsystem == 2) { d.detail = "32-bit x86 GUI (GDI/User32): interpreter + GDI->Metal bridge"; d.gfx_path = "GDI -> CPU blit -> Metal texture"; }
    else { d.detail = "32-bit x86 console/CRT tool: interpreter + kernel32/msvcrt shims (proven on zsyncmake.exe)"; d.gfx_path = "-"; }
    return d;
}
VgRouteDecision vg_route_classify_file(const char *path, const char *native_engine, int looks_il2cpp) {
    VgRouteDecision d; memset(&d, 0, sizeof(d)); d.gfx_path = "-";
    static VgRouteDecision notpe = { VG_ROUTE_NOT_PE, "NOT_PE", "parse failed / not a PE", "-", 3 };
    static Pe32Info info;
    char err[128] = {0};
    if (pe32_parse_file(path, &info, err, sizeof(err)) != 0) { notpe.detail = err[0] ? err : "not a PE"; return notpe; }
    VgRouteInput in; memset(&in, 0, sizeof(in)); in.native_engine = native_engine; in.looks_unity_il2cpp = looks_il2cpp; vg_route_fill_in_from_pe(&in, &info);
    return vg_route_classify(&in);
}
