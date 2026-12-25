/* route.h — C5 native-first / 32-bit compat / protected-exe routing classifier (skeleton). C99. */
#ifndef VG_ROUTE_H
#define VG_ROUTE_H
#include "vgemu/compat/pe32.h"
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef enum {
    VG_ROUTE_NOT_PE = 0,              /* not a PE or unreadable */
    VG_ROUTE_NATIVE_ENGINE,           /* native VGEmu/Moonreel engine handles it (preferred) */
    VG_ROUTE_COMPAT_X86_32,           /* 32-bit x86 PE -> IA-32 interpreter now, later A64 JIT */
    VG_ROUTE_COMPAT_X64_LATER,        /* 64-bit native PE -> not supported by compat runtime yet */
    VG_ROUTE_BLOCKED_PROTECTED,       /* packed/protected: never handed to interpreter */
    VG_ROUTE_BLOCKED_MANAGED_CLR,     /* .NET/CLR PE */
    VG_ROUTE_BLOCKED_UNITY_IL2CPP,    /* Unity IL2CPP x64 (e.g. D3D12 title): out of scope */
    VG_ROUTE_BLOCKED_16BIT,           /* 16-bit DOS/NE: out of scope */
    VG_ROUTE_BLOCKED_D3D12_32BIT      /* 32-bit D3D12 title: needs D3D12-on-Metal stack, currently out of scope */
} VgRoute;

typedef struct VgRouteInput {
    const Pe32Info *pe;        /* required unless native engine path */
    const char *native_engine; /* e.g. "cmvs", "renpy", "krkr"; NULL/"" if no native engine handles it */
    int looks_unity_il2cpp;    /* caller hint: GameAssembly.dll / IL2CPP metadata near exe */
    int looks_unity_mono;      /* caller hint: UnityPlayer.dll + Mono */
    int imports_d3d12;         /* pe import list contains d3d12*/
    int imports_d3d11;         /* d3d11/dxgi */
    int imports_ddraw_d3d8;    /* ddraw/d3d8/d3d9 legacy */
} VgRouteInput;

typedef struct VgRouteDecision {
    VgRoute route;
    const char *name;          /* stable enum name */
    const char *detail;        /* one-line explanation */
    const char *gfx_path;      /* recommended graphics bridge for this sample (or "-") */
    int priority;              /* 0=native,1=compat-ready,2=future,3=blocked */
} VgRouteDecision;

VgRouteDecision vg_route_classify(const VgRouteInput *in);
const char *vg_route_name(VgRoute r);
/* Fills VgRouteInput hints from import list already parsed into Pe32Info. */
void vg_route_fill_in_from_pe(VgRouteInput *in, const Pe32Info *pe);
/* convenience: parse file, classify with optional native engine hint and IL2CPP flag (0/1) */
VgRouteDecision vg_route_classify_file(const char *path, const char *native_engine, int looks_il2cpp);
const char *vg_route_priority_label(int priority);
#ifdef __cplusplus
}
#endif
#endif
