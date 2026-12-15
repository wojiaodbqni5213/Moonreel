#include <metal_stdlib>
using namespace metal;

struct VGOut {
    float4 pos [[position]];
    float2 uv;
};

// 全屏四边形（triangleStrip 4 顶点）；帧缓冲为 RGBA8 顶向下，纹理坐标 v 向下
vertex VGOut vg_vertex(uint vid [[vertex_id]]) {
    const float2 p[4] = { float2(-1.0, -1.0), float2(1.0, -1.0), float2(-1.0, 1.0), float2(1.0, 1.0) };
    const float2 t[4] = { float2(0.0, 1.0), float2(1.0, 1.0), float2(0.0, 0.0), float2(1.0, 0.0) };
    VGOut o;
    o.pos = float4(p[vid], 0.0, 1.0);
    o.uv = t[vid];
    return o;
}

fragment float4 vg_fragment(VGOut in [[stage_in]], texture2d<float> tex [[texture(0)]]) {
    constexpr sampler s(filter::linear, address::clamp_to_edge);
    return tex.sample(s, in.uv);
}
