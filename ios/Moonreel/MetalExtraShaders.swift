// Moonreel iOS — R9 显示层扩展着色器源码（F-04：xBRZ 风格像素平滑 / Anime4K 风格梯度推采样）
// 与 MetalRenderer.swift 的主 pass / FSR 源码一样内嵌 MSL，运行时 device.makeLibrary(source:) 编译。
// 许可说明：
//   - xBRZ 上游（Zenju/xBRZ）为 GPL-3.0：本文件不拷贝其源码，仅按公开的「对角边角混合」算法思想
//     自写简化 2x 核（4 邻域 + 颜色距离权重），4x = 对 2x 结果再做一次 2x 迭代。
//   - Anime4K（bloc97/Anime4K）为 MIT：本文件不拷贝其 shader，仅自写「亮度梯度推采样 + 边缘混合」
//     简化版；RL 的 RCAS 增强复用 MetalRenderer 内已有的自写 FSR1 RCAS pass。
//   - 两者均为纯显示层后处理：只读游戏帧纹理，不改帧数据、不写游戏目录。缺省不启用（filter 0..6 走旧路径）。
// 所有 uniform 与 MetalRenderer.VGFilterUniforms / MSL struct VGFilterUniforms 逐字段一致（15 个 float，stride 80）。

enum MetalExtraShaders {
    /// 公共 MSL 头：与 MetalRenderer.VGFilterUniforms 对齐（15 float：2×float2 + 11×float）
    private static let commonHeader = """
    #include <metal_stdlib>
    using namespace metal;

    struct VGOut {
        float4 pos [[position]];
        float2 uv;
    };

    struct VGFilterUniforms {
        float2 srcSize;
        float2 dstSize;
        float filter;
        float sharpen;
        float rcasScale;
        float scanline;
        float vignette;
        float gamma;
        float dither;
        float rcasDenoise;
        float deband;
        float anime;
        float xbrzMode;
    };

    vertex VGOut vg_vertex(uint vid [[vertex_id]]) {
        const float2 p[4] = { float2(-1.0, -1.0), float2(1.0, -1.0), float2(-1.0, 1.0), float2(1.0, 1.0) };
        const float2 t[4] = { float2(0.0, 1.0), float2(1.0, 1.0), float2(0.0, 0.0), float2(1.0, 0.0) };
        VGOut o;
        o.pos = float4(p[vid], 0.0, 1.0);
        o.uv = t[vid];
        return o;
    }

    static float4 vg_fetch(texture2d<float> tex, int2 ip, int2 mx) {
        int2 q = min(max(ip, int2(0, 0)), mx);
        return tex.read(uint2(q));
    }
    """

    /// xBRZ 风格 2x 核：一次 render pass 把源纹理放大到 k×（k = dstSize/srcSize，通常为 2）。
    /// 每个目标子像素对应源像素的一个象限（左上/右上/左下/右下），按横邻/纵邻/对角邻的颜色关系
    /// 决定是否向边角邻居色混合，减轻对角阶梯锯齿；xbrzMode=1 表示 4x 的第二次迭代（权重略减）。
    static let xbrzSource = commonHeader + """
    // 感知加权颜色距离（0..1）：绿通道权重最高，红次之，蓝最低
    static float vg_col_dist(float3 a, float3 b) {
        float3 d = abs(a - b);
        return clamp(dot(d, float3(0.30, 0.59, 0.11)), 0.0, 1.0);
    }

    fragment float4 vg_xbrz2x(VGOut in [[stage_in]],
                              texture2d<float> tex [[texture(0)]],
                              constant VGFilterUniforms &u [[buffer(0)]]) {
        float2 srcSize = max(u.srcSize, float2(1.0, 1.0));
        float2 dstSize = max(u.dstSize, float2(1.0, 1.0));
        int2 mx = int2(srcSize) - int2(1, 1);
        // 目标像素整数坐标（帧缓冲左上原点）与放大倍数 k
        int2 op = int2(floor(in.pos.xy));
        float kfx = max(dstSize.x / srcSize.x, 1.0);
        float kfy = max(dstSize.y / srcSize.y, 1.0);
        int kx = max(1, int(floor(kfx + 0.5)));
        int ky = max(1, int(floor(kfy + 0.5)));
        int2 ip = int2(op.x / kx, op.y / ky);
        int2 sub = int2(op.x - ip.x * kx, op.y - ip.y * ky);
        // 象限方向：子像素在源像素左/上半 → 朝负方向取邻；右/下半 → 朝正方向取邻
        int2 dir = int2(sub.x * 2 < kx ? -1 : 1, sub.y * 2 < ky ? -1 : 1);
        float3 c = vg_fetch(tex, ip, mx).rgb;
        float3 sx = vg_fetch(tex, ip + int2(dir.x, 0), mx).rgb;   // 横邻
        float3 sy = vg_fetch(tex, ip + int2(0, dir.y), mx).rgb;   // 纵邻
        float3 dg = vg_fetch(tex, ip + dir, mx).rgb;              // 对角邻
        float3 outc = c;
        float dST = vg_col_dist(sx, sy);        // 横纵邻相似度
        float dCS = vg_col_dist(c, sx);         // 中心-横邻差
        float dCT = vg_col_dist(c, sy);         // 中心-纵邻差
        float dDG = vg_col_dist(dg, sx);        // 对角-横邻差
        float scale = u.xbrzMode > 0.5 ? 0.85 : 1.0;   // 4x 第二次迭代略减权重，防过柔
        // 规则 1：横邻与纵邻同色（差异极小）、中心与它们不同、对角又与邻居不同 → 对角阶梯的凸角
        //         向邻居色混合，把阶梯抹成斜坡
        if (dST < 0.06 && max(dCS, dCT) > 0.05 && dDG > 0.05) {
            float w = clamp(0.55 - 2.0 * dST, 0.0, 0.55) * scale;
            outc = mix(c, sx, w);
        } else if (vg_col_dist(dg, c) < 0.06 && dST < 0.06 && dCS > 0.05) {
            // 规则 2：对角与中心同色（凹角内侧），中心向邻居色轻推，补齐细线内侧缺口
            float w = clamp(0.30 - 1.5 * vg_col_dist(dg, c), 0.0, 0.30) * scale;
            outc = mix(c, sx, w);
        }
        return float4(outc, 1.0);
    }
    """

    /// Anime4K 风格简化：在目标分辨率（中间纹理）上按源纹理亮度梯度推采样。
    /// 3×3 亮度求梯度 → 只在明显边缘（总变差 g 大于阈值）沿梯度反向偏移采样；
    /// 偏移后的颜色按边缘强度与原双线性采样混合，再做少量高频补偿。需要绑定线性 sampler(index 0)。
    static let animeSource = commonHeader + """
    static float vg_luma(float3 rgb) {
        return dot(rgb, float3(0.2126, 0.7152, 0.0722));
    }

    fragment float4 vg_anime_push(VGOut in [[stage_in]],
                                 texture2d<float> tex [[texture(0)]],
                                 sampler sam [[sampler(0)]],
                                 constant VGFilterUniforms &u [[buffer(0)]]) {
        float2 srcSize = max(u.srcSize, float2(1.0, 1.0));
        float2 uv = in.uv;
        float2 tx = 1.0 / srcSize;
        // 十字 5 点亮度（Rec.709）
        float lL = vg_luma(tex.sample(sam, uv - float2(tx.x, 0.0)).rgb);
        float lR = vg_luma(tex.sample(sam, uv + float2(tx.x, 0.0)).rgb);
        float lU = vg_luma(tex.sample(sam, uv - float2(0.0, tx.y)).rgb);
        float lD = vg_luma(tex.sample(sam, uv + float2(0.0, tx.y)).rgb);
        float gx = lR - lL;
        float gy = lD - lU;
        float g = sqrt(gx * gx + gy * gy);
        // 边缘强度：总变差 < 0.02 视为平坦（纯双线性），> 0.25 为强边缘
        float edge = smoothstep(0.02, 0.25, g);
        float strength = u.anime * 0.5;   // anime 0..1 → 最大推挤 0.5 个源像素
        float2 off = float2(0.0);
        if (g > 1.0e-5) {
            float2 gn = float2(gx, gy) / g;
            off = gn * (strength * edge) * tx;
        }
        float3 base = tex.sample(sam, uv).rgb;
        float3 pushed = tex.sample(sam, uv - off).rgb;
        float3 back = tex.sample(sam, uv + off).rgb;
        // 边缘区更多采用推挤采样（锐化边缘、抑制振铃），平坦区保持原双线性
        float3 rgb = mix(base, pushed, clamp(edge * 0.85, 0.0, 1.0));
        // 高频补偿：原采样与反方向采样之差的一部分，只加在边缘区
        rgb += (base - back) * (0.25 * u.anime * edge);
        return float4(clamp(rgb, 0.0, 1.0), 1.0);
    }
    """
}
