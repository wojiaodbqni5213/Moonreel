// Moonreel iOS — Metal 全屏纹理渲染（RGBA8 帧缓冲 → 纹理 → 缩放滤镜/超分 → 后处理 → letterbox 全屏四边形）
// R8-IOS-1：GPU 滤镜/缩放/超分（nearest / bilinear / bicubic Catmull-Rom / Lanczos3 / sharp-bilinear / FSR1 EASU+RCAS）
//           + 可选后处理（锐化 / 扫描线 / 暗角 / gamma / 4×4 有序抖动）+ 整数缩放 / letterbox / aspect。
// 着色器仍为内嵌 MSL 源码、运行时 device.makeLibrary(source:) 编译（不依赖 Xcode 离线 Metal 工具链）。
// 设置项见 MetalFilterSettings.swift；全部为显示辅助，不改帧数据；缺省设置 = 旧行为（最近邻；超分开=FSR1）。
import Metal
import MetalKit
import QuartzCore

/// 与 MSL `struct VGFilterUniforms` 逐字段对应的常量缓冲（全 float：2×float2 + 11×float，stride 80 字节，无隐式填充）
private struct VGFilterUniforms {
    var srcSize: SIMD2<Float> = SIMD2<Float>(0, 0)   // 游戏帧像素尺寸（xBRZ 预通道为预纹理尺寸）
    var dstSize: SIMD2<Float> = SIMD2<Float>(0, 0)   // 输出像素尺寸（主 pass=viewport；FSR/Anime4K=中间纹理）
    var filter: Float = 0                            // 0 nearest, 1 bilinear, 2 bicubic, 3 lanczos3, 4 sharp-bilinear
    var sharpen: Float = 0                           // 0...1 源域 4 邻域非锐化掩蔽（仅主 pass）
    var rcasScale: Float = 1                         // exp2(-sharpnessStops)
    var scanline: Float = 0                          // 0...1（1 = 隔行 ×0.85）
    var vignette: Float = 0                          // 0...1（1 = 1 - 0.25*dot(d,d)）
    var gamma: Float = 1                             // 输出 gamma，1 = 关闭
    var dither: Float = 0                            // 0 / 1
    var rcasDenoise: Float = 1                       // 0 / 1
    var deband: Float = 0                            // R9：0...1 去色带强度（0 = 关闭）
    var anime: Float = 0.5                           // R9：0...1 Anime4K 风格梯度推采样强度
    var xbrzMode: Float = 0                          // R9：0 = 2x 首次，1 = 4x 第二次迭代（权重略减）
}

final class MetalRenderer: NSObject, MTKViewDelegate {
    private let device: MTLDevice
    private let queue: MTLCommandQueue
    private var pipeline: MTLRenderPipelineState?        // 主 pass：缩放滤镜 + 锐化 + 后处理 → drawable
    private var pipelineEasu: MTLRenderPipelineState?    // FSR1 pass A：EASU 放大 → 中间纹理
    private var pipelineRcas: MTLRenderPipelineState?    // FSR1 pass B：RCAS 锐化 + 后处理 → drawable
    private var pipelineXbrz: MTLRenderPipelineState?    // R9：xBRZ 风格 2x 预通道（源纹理 → 2x/4x 中间纹理）
    private var pipelineAnimePush: MTLRenderPipelineState? // R9：Anime4K 风格梯度推采样（源纹理 → viewport 大小中间纹理）
    // R10-16：神经网络超分（ArtCNN / k7_modernAnime / CuNNy 风格）— 按需编译 + 中间纹理缓存（rgba16Float）
    private var neuralPipelines: [Int: [MTLRenderPipelineState]] = [:]   // key = MetalNeuralModel.rawValue；顺序 = functions
    private var neuralUnavailable: Set<Int> = []
    private var neuralTextures: [String: MTLTexture] = [:]
    private var neuralTextureDims: [String: (w: Int, h: Int)] = [:]
    private var neuralModelInUse: MetalNeuralModel?
    private var neuralLogged = Set<String>()
    // R11-18：动态降级守护（帧时 / 温度 / 内存 → 回落 bicubic + 释放中间纹理；冷却后探测恢复）
    private let neuralGuard = MetalNeuralGuard.shared
    private var linearSampler: MTLSamplerState?
    private var nearestSampler: MTLSamplerState?
    private var useSuperResolution = false
    private var texture: MTLTexture?
    private var texW = 0
    private var texH = 0
    private var lastSerial: Int32 = -1
    private var displayMode: VGDisplayScaleMode = .fit
    private var displayScale: CGFloat = 1
    private var filterSettings = VGFilterSettings()
    private var lastLoggedFilterLine = ""
    // R8-IOS-5（ios-perf-dev 集成片段 §4.2）：帧差 / 帧复用 / damage 局部上传 / 呈现与 GPU 指标（主线程）
    private let metrics = VGRenderMetrics.shared
    private let frameDiff = VGFrameDiffDetector(mode: VGRenderMetricsSettings.frameDiffMode)
    private var interTexture: MTLTexture?
    private var interW = 0
    private var interH = 0
    // R9：xBRZ 预纹理（A = 2x，B = 4x 第二次迭代结果；rgba8Unorm，GPU 私有）
    private var xbrzTexA: MTLTexture?
    private var xbrzTexB: MTLTexture?
    private var xbrzAW = 0
    private var xbrzAH = 0
    private var xbrzBW = 0
    private var xbrzBH = 0
    private var settingsObservers: [NSObjectProtocol] = []
    weak var session: VGGameSession?

    init(view: MTKView) {
        let dev = view.device ?? MTLCreateSystemDefaultDevice()!
        device = dev
        queue = dev.makeCommandQueue()!
        super.init()
        view.device = dev
        view.delegate = self
        view.isPaused = true
        view.enableSetNeedsDisplay = false
        view.framebufferOnly = true
        view.colorPixelFormat = .bgra8Unorm
        view.clearColor = MTLClearColor(red: 0, green: 0, blue: 0, alpha: 1)
        reloadFilterSettings()
        setupPipeline()
        // 外置设置变更（UserDefaults / VGSettings.notifyChange）→ 重读滤镜键；下一次 requestDraw 即用新参数
        let center = NotificationCenter.default
        for name in [VGSettings.settingsDidChange, UserDefaults.didChangeNotification] {
            let token = center.addObserver(forName: name, object: nil, queue: .main) { [weak self] _ in
                self?.reloadFilterSettings()
            }
            settingsObservers.append(token)
        }
    }

    deinit {
        for token in settingsObservers {
            NotificationCenter.default.removeObserver(token)
        }
    }

    // MARK: - 着色器（主 pass：缩放滤镜 + 锐化 + 后处理）

    // 着色器源码内嵌、运行时编译（device.makeLibrary(source:)）：
    // 不依赖 Xcode 的离线 Metal Toolchain（部分 CI 机器未安装 metal 工具链）。
    // 许可：bicubic(Catmull-Rom) / 扫描线(隔行 ×0.85) / 暗角(1 - 0.25*dot(d,d)) 与 R7 原型 HLSL 同公式同常量；
    //       Lanczos3 / sharp-bilinear / Bayer 4×4 抖动为自写公开数学公式实现。
    private static let shaderSource = """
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

    // 整数坐标取 texel（clamp 到边缘）
    static float4 vg_fetch(texture2d<float> tex, int2 ip, int2 mx) {
        int2 q = min(max(ip, int2(0, 0)), mx);
        return tex.read(uint2(q));
    }

    // Catmull-Rom 权重（与 R7 原型 HLSL 相同）
    static void vg_bicubic_weights(float t, thread float4 &w) {
        w[0] = -0.5 * t * t * t + t * t - 0.5 * t;
        w[1] = 1.5 * t * t * t - 2.5 * t * t + 1.0;
        w[2] = -1.5 * t * t * t + 2.0 * t * t + 0.5 * t;
        w[3] = 0.5 * t * t * t - 0.5 * t * t;
    }

    // Lanczos3 核：sinc(x) * sinc(x/3)，|x| >= 3 为 0
    static float vg_lanczos3(float x) {
        x = abs(x);
        if (x < 1.0e-5) { return 1.0; }
        if (x >= 3.0) { return 0.0; }
        float px = 3.1415926535897932 * x;
        float px3 = px / 3.0;
        return (sin(px) / px) * (sin(px3) / px3);
    }

    // R9：Deband 去色带（自写）：与 4 邻域均值差很小的细阶梯视为量化色带，向邻域均值混合；
    // 差更大的像素视为真实边缘 / 文字，基本保留（amount 0...1，最大混合 75%）。
    static float3 vg_deband(float3 rgb, texture2d<float> tex, int2 ip, int2 mx, float amount) {
        float3 nb = vg_fetch(tex, ip + int2(1, 0), mx).rgb + vg_fetch(tex, ip + int2(-1, 0), mx).rgb
                  + vg_fetch(tex, ip + int2(0, 1), mx).rgb + vg_fetch(tex, ip + int2(0, -1), mx).rgb;
        nb *= 0.25;
        float3 d = rgb - nb;
        float m = max(abs(d.r), max(abs(d.g), abs(d.b)));
        float w = amount * (1.0 - smoothstep(0.0, 0.055, m));
        return mix(rgb, nb, w * 0.75);
    }

    // 后处理：扫描线 → 暗角 → gamma → 有序抖动（pixPos = 目标 framebuffer 像素坐标）
    static float3 vg_post(float3 rgb, float2 uv, float2 pixPos, constant VGFilterUniforms &u) {
        float2 dstSize = max(u.dstSize, float2(1.0, 1.0));
        if (u.scanline > 0.0005) {
            float row = floor(uv.y * dstSize.y);
            float odd = row - 2.0 * floor(row * 0.5);
            rgb *= (odd > 0.5) ? (1.0 - 0.15 * u.scanline) : 1.0;
        }
        if (u.vignette > 0.0005) {
            float2 vd = uv - float2(0.5, 0.5);
            float vig = 1.0 - (0.25 * u.vignette) * dot(vd, vd);
            rgb *= vig;
        }
        if (abs(u.gamma - 1.0) > 0.0005) {
            float g = max(u.gamma, 0.01);
            rgb = pow(clamp(rgb, 0.0, 1.0), float3(1.0 / g));
        }
        if (u.dither > 0.5) {
            uint2 q = uint2(max(pixPos, float2(0.0, 0.0))) & uint2(3u, 3u);
            uint c0 = (2u * (q.x & 1u) + 3u * (q.y & 1u)) & 3u;
            uint c1 = (2u * (q.x >> 1) + 3u * (q.y >> 1)) & 3u;
            float bayer = float(4u * c1 + c0);
            float dv = (bayer + 0.5) / 16.0 - 0.5;
            rgb += float3(dv / 255.0);
        }
        return clamp(rgb, 0.0, 1.0);
    }

    fragment float4 vg_fragment(VGOut in [[stage_in]],
                                texture2d<float> tex [[texture(0)]],
                                sampler sam [[sampler(0)]],
                                constant VGFilterUniforms &u [[buffer(0)]]) {
        float2 srcSize = max(u.srcSize, float2(1.0, 1.0));
        float2 dstSize = max(u.dstSize, float2(1.0, 1.0));
        int2 mx = int2(srcSize) - int2(1, 1);
        int flt = int(u.filter + 0.5);
        float3 rgb = float3(0.0, 0.0, 0.0);

        if (flt == 0) {
            // 最近邻（与旧 nearestSampler 结果等价）
            int2 ip = int2(floor(in.uv * srcSize));
            rgb = vg_fetch(tex, ip, mx).rgb;
        } else if (flt == 1) {
            // 双线性（与旧 linearSampler 性质等价）
            rgb = tex.sample(sam, in.uv).rgb;
        } else if (flt == 2) {
            // 双三次 Catmull-Rom 4×4（公式/常量同 R7 原型：fx = uv.x*W - 0.5）
            float fx = in.uv.x * srcSize.x - 0.5;
            float fy = in.uv.y * srcSize.y - 0.5;
            float bx = floor(fx);
            float by = floor(fy);
            float tx = fx - bx;
            float ty = fy - by;
            float4 wx;
            float4 wy;
            vg_bicubic_weights(tx, wx);
            vg_bicubic_weights(ty, wy);
            int ix = int(bx);
            int iy = int(by);
            float3 acc = float3(0.0, 0.0, 0.0);
            for (int j = 0; j < 4; j++) {
                float3 rowacc = float3(0.0, 0.0, 0.0);
                for (int i = 0; i < 4; i++) {
                    float4 c = vg_fetch(tex, int2(ix + i - 1, iy + j - 1), mx);
                    rowacc += wx[i] * c.rgb;
                }
                acc += wy[j] * rowacc;
            }
            rgb = acc;
        } else if (flt == 3) {
            // Lanczos3 6×6（i = -2..3）
            float fx = in.uv.x * srcSize.x - 0.5;
            float fy = in.uv.y * srcSize.y - 0.5;
            float bx = floor(fx);
            float by = floor(fy);
            float tx = fx - bx;
            float ty = fy - by;
            int ix = int(bx);
            int iy = int(by);
            float3 acc = float3(0.0, 0.0, 0.0);
            float wsum = 0.0;
            for (int j = 0; j < 6; j++) {
                float wy = vg_lanczos3(ty - float(j - 2));
                float3 rowacc = float3(0.0, 0.0, 0.0);
                float rw = 0.0;
                for (int i = 0; i < 6; i++) {
                    float wx = vg_lanczos3(tx - float(i - 2));
                    float4 c = vg_fetch(tex, int2(ix + i - 2, iy + j - 2), mx);
                    rowacc += wx * c.rgb;
                    rw += wx;
                }
                acc += wy * rowacc;
                wsum += wy * rw;
            }
            rgb = acc / (abs(wsum) > 1.0e-5 ? wsum : 1.0);
        } else if (flt == 4) {
            // 锐利双线性：像元中心附近死区保持最近邻，仅在边界两侧各 0.5/k 像元宽度内线性混合。
            // p = uv*srcSize 为像元单元坐标（texel n 覆盖 [n, n+1)，中心 n+0.5）；d = 相对中心偏移 [-0.5, 0.5)。
            // k = max(1, dst/src)；k=1 时退化为标准双线性。
            float2 p = in.uv * srcSize;
            float2 n = floor(p);
            float2 d = (p - n) - float2(0.5, 0.5);
            float2 k = max(float2(1.0, 1.0), dstSize / srcSize);
            float2 dead = float2(0.5, 0.5) * k - float2(0.5, 0.5);          // 0.5k - 0.5
            float2 wabs = clamp(k * abs(d) - dead, float2(0.0, 0.0), float2(0.5, 0.5));
            int2 ni = int2(n);
            int2 lo = ni;
            int2 hi = ni + int2(1, 1);
            float2 w = wabs;                                                // 朝 hi 的混合权重
            if (d.x < 0.0) { lo.x = ni.x - 1; hi.x = ni.x; w.x = 1.0 - wabs.x; }
            if (d.y < 0.0) { lo.y = ni.y - 1; hi.y = ni.y; w.y = 1.0 - wabs.y; }
            float4 c00 = vg_fetch(tex, int2(lo.x, lo.y), mx);
            float4 c10 = vg_fetch(tex, int2(hi.x, lo.y), mx);
            float4 c01 = vg_fetch(tex, int2(lo.x, hi.y), mx);
            float4 c11 = vg_fetch(tex, int2(hi.x, hi.y), mx);
            float4 top = mix(c00, c10, w.x);
            float4 bot = mix(c01, c11, w.x);
            rgb = mix(top, bot, w.y).rgb;
        } else {
            rgb = tex.sample(sam, in.uv).rgb;
        }

        rgb = clamp(rgb, 0.0, 1.0);

        // 源域 4 邻域非锐化掩蔽（仅非 FSR 路径；FSR1 的锐化由 RCAS 负责）
        if (u.sharpen > 0.0005) {
            float2 tx = 1.0 / srcSize;
            float3 nb = tex.sample(sam, in.uv + float2(tx.x, 0.0)).rgb
                      + tex.sample(sam, in.uv - float2(tx.x, 0.0)).rgb
                      + tex.sample(sam, in.uv + float2(0.0, tx.y)).rgb
                      + tex.sample(sam, in.uv - float2(0.0, tx.y)).rgb;
            float3 blur = nb * 0.25;
            rgb = clamp(rgb + (u.sharpen * 1.5) * (rgb - blur), 0.0, 1.0);
        }

        // R9：Deband 去色带（源域 4 邻域，默认关闭）
        if (u.deband > 0.0005) {
            int2 dip = int2(floor(in.uv * srcSize));
            rgb = vg_deband(rgb, tex, dip, mx, u.deband);
        }

        rgb = vg_post(rgb, in.uv, in.pos.xy, u);
        return float4(rgb, 1.0);
    }
    """

    // MARK: - 着色器（FSR1：AMD FidelityFX Super Resolution 1，MIT）
    // 独立编译源：即使 FSR 库编译失败，主 pass（nearest/bilinear/bicubic/lanczos/sharp-bilinear）仍可用，
    // 请求 FSR1 时自动回落 bicubic。
    // 移植自 AMD FidelityFX FSR1 v1.20210629 (ffx_fsr1.h)：
    //   Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved.
    //   MIT License：Permission is hereby granted, free of charge, to any person obtaining a copy of this
    //   software and associated documentation files (the "Software"), to deal in the Software without
    //   restriction, including without limitation the rights to use, copy, modify, merge, publish,
    //   distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the
    //   Software is furnished to do so, subject to the following conditions: The above copyright notice
    //   and this permission notice shall be included in all copies or substantial portions of the Software.
    //   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED.
    // 说明：EASU/RCAS 为自写 MSL 实现（公式/常量与 ffx_fsr1.h 对齐）：原 gather4 改为 12 次直接 texel read；
    //       APRx 近似 rcp/rsqrt 改为精确 1/x、rsqrt，并对 0 除/NaN 路径加保护。
    private static let fsrShaderSource = """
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

    constant float VG_RCAS_LIMIT = 0.25 - (1.0 / 16.0);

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

    // R9：Deband 去色带（与主 pass 同一公式；此处作用于中间纹理 / 源纹理的 4 邻域）
    static float3 vg_deband(float3 rgb, texture2d<float> tex, int2 ip, int2 mx, float amount) {
        float3 nb = vg_fetch(tex, ip + int2(1, 0), mx).rgb + vg_fetch(tex, ip + int2(-1, 0), mx).rgb
                  + vg_fetch(tex, ip + int2(0, 1), mx).rgb + vg_fetch(tex, ip + int2(0, -1), mx).rgb;
        nb *= 0.25;
        float3 d = rgb - nb;
        float m = max(abs(d.r), max(abs(d.g), abs(d.b)));
        float w = amount * (1.0 - smoothstep(0.0, 0.055, m));
        return mix(rgb, nb, w * 0.75);
    }

    static float3 vg_post(float3 rgb, float2 uv, float2 pixPos, constant VGFilterUniforms &u) {
        float2 dstSize = max(u.dstSize, float2(1.0, 1.0));
        if (u.scanline > 0.0005) {
            float row = floor(uv.y * dstSize.y);
            float odd = row - 2.0 * floor(row * 0.5);
            rgb *= (odd > 0.5) ? (1.0 - 0.15 * u.scanline) : 1.0;
        }
        if (u.vignette > 0.0005) {
            float2 vd = uv - float2(0.5, 0.5);
            float vig = 1.0 - (0.25 * u.vignette) * dot(vd, vd);
            rgb *= vig;
        }
        if (abs(u.gamma - 1.0) > 0.0005) {
            float g = max(u.gamma, 0.01);
            rgb = pow(clamp(rgb, 0.0, 1.0), float3(1.0 / g));
        }
        if (u.dither > 0.5) {
            uint2 q = uint2(max(pixPos, float2(0.0, 0.0))) & uint2(3u, 3u);
            uint c0 = (2u * (q.x & 1u) + 3u * (q.y & 1u)) & 3u;
            uint c1 = (2u * (q.x >> 1) + 3u * (q.y >> 1)) & 3u;
            float bayer = float(4u * c1 + c0);
            float dv = (bayer + 0.5) / 16.0 - 0.5;
            rgb += float3(dv / 255.0);
        }
        return clamp(rgb, 0.0, 1.0);
    }

    // ---------------- EASU：12-tap 边缘自适应方向插值 ----------------
    static void vg_easu_tap(thread float3 &aC, thread float &aW, float2 off, float2 dir, float2 len,
                            float lob, float clp, float3 c) {
        float2 v;
        v.x = off.x * dir.x + off.y * dir.y;
        v.y = off.x * (-dir.y) + off.y * dir.x;
        v *= len;
        float d2 = v.x * v.x + v.y * v.y;
        d2 = min(d2, clp);
        float wB = (2.0 / 5.0) * d2 - 1.0;
        float wA = lob * d2 - 1.0;
        wB *= wB;
        wA *= wA;
        wB = (25.0 / 16.0) * wB - (25.0 / 16.0 - 1.0);
        float w = wB * wA;
        aC += c * w;
        aW += w;
    }

    static void vg_easu_set(thread float2 &dir, thread float &len, float2 pp,
                            bool biS, bool biT, bool biU, bool biV,
                            float lA, float lB, float lC, float lD, float lE) {
        float w = 0.0;
        if (biS) { w = (1.0 - pp.x) * (1.0 - pp.y); }
        if (biT) { w = pp.x * (1.0 - pp.y); }
        if (biU) { w = (1.0 - pp.x) * pp.y; }
        if (biV) { w = pp.x * pp.y; }
        float dc = lD - lC;
        float cb = lC - lB;
        float lenX = max(abs(dc), abs(cb));
        lenX = (lenX > 1.0e-20) ? (1.0 / lenX) : 0.0;
        float dirX = lD - lB;
        dir.x += dirX * w;
        lenX = saturate(abs(dirX) * lenX);
        lenX *= lenX;
        len += lenX * w;
        float ec = lE - lC;
        float ca = lC - lA;
        float lenY = max(abs(ec), abs(ca));
        lenY = (lenY > 1.0e-20) ? (1.0 / lenY) : 0.0;
        float dirY = lE - lA;
        dir.y += dirY * w;
        lenY = saturate(abs(dirY) * lenY);
        lenY *= lenY;
        len += lenY * w;
    }

    fragment float4 vg_fsr_easu(VGOut in [[stage_in]],
                                texture2d<float> tex [[texture(0)]],
                                constant VGFilterUniforms &u [[buffer(0)]]) {
        float2 srcSize = max(u.srcSize, float2(1.0, 1.0));
        float2 dstSize = max(u.dstSize, float2(1.0, 1.0));
        int2 mx = int2(srcSize) - int2(1, 1);
        // 输出整数像素位置（中间纹理与 viewport 同尺寸、全屏绘制）
        float2 opos = floor(in.uv * dstSize);
        opos = clamp(opos, float2(0.0, 0.0), dstSize - float2(1.0, 1.0));
        // 输入连续坐标（texel 中心在整数）：pp = ip * src/dst + (0.5 * src/dst - 0.5)
        // 对应 FsrEasuCon：con0.xy = inViewport/outSize，con0.zw = 0.5*inViewport/outSize - 0.5
        float2 ratio = srcSize / dstSize;
        float2 pp = opos * ratio + (float2(0.5, 0.5) * ratio - float2(0.5, 0.5));
        float2 fp = floor(pp);
        float2 fr = pp - fp;
        int2 ifp = int2(fp);

        // 12-tap 核（相对 f 的偏移）：
        //       b c
        //   e f g h
        //   i j k l
        //       n o
        float4 t_b = vg_fetch(tex, ifp + int2(0, -1), mx);
        float4 t_c = vg_fetch(tex, ifp + int2(1, -1), mx);
        float4 t_e = vg_fetch(tex, ifp + int2(-1, 0), mx);
        float4 t_f = vg_fetch(tex, ifp + int2(0, 0), mx);
        float4 t_g = vg_fetch(tex, ifp + int2(1, 0), mx);
        float4 t_h = vg_fetch(tex, ifp + int2(2, 0), mx);
        float4 t_i = vg_fetch(tex, ifp + int2(-1, 1), mx);
        float4 t_j = vg_fetch(tex, ifp + int2(0, 1), mx);
        float4 t_k = vg_fetch(tex, ifp + int2(1, 1), mx);
        float4 t_l = vg_fetch(tex, ifp + int2(2, 1), mx);
        float4 t_n = vg_fetch(tex, ifp + int2(0, 2), mx);
        float4 t_o = vg_fetch(tex, ifp + int2(1, 2), mx);

        // 亮度（×2）：0.5*B + (0.5*R + G)
        float bL = t_b.b * 0.5 + (t_b.r * 0.5 + t_b.g);
        float cL = t_c.b * 0.5 + (t_c.r * 0.5 + t_c.g);
        float eL = t_e.b * 0.5 + (t_e.r * 0.5 + t_e.g);
        float fL = t_f.b * 0.5 + (t_f.r * 0.5 + t_f.g);
        float gL = t_g.b * 0.5 + (t_g.r * 0.5 + t_g.g);
        float hL = t_h.b * 0.5 + (t_h.r * 0.5 + t_h.g);
        float iL = t_i.b * 0.5 + (t_i.r * 0.5 + t_i.g);
        float jL = t_j.b * 0.5 + (t_j.r * 0.5 + t_j.g);
        float kL = t_k.b * 0.5 + (t_k.r * 0.5 + t_k.g);
        float lL = t_l.b * 0.5 + (t_l.r * 0.5 + t_l.g);
        float nL = t_n.b * 0.5 + (t_n.r * 0.5 + t_n.g);
        float oL = t_o.b * 0.5 + (t_o.r * 0.5 + t_o.g);

        float2 dir = float2(0.0, 0.0);
        float len = 0.0;
        vg_easu_set(dir, len, fr, true, false, false, false, bL, eL, fL, gL, jL);
        vg_easu_set(dir, len, fr, false, true, false, false, cL, fL, gL, hL, kL);
        vg_easu_set(dir, len, fr, false, false, true, false, fL, iL, jL, kL, nL);
        vg_easu_set(dir, len, fr, false, false, false, true, gL, jL, kL, lL, oL);

        // 方向归一化（零方向保护）
        float2 dir2 = dir * dir;
        float dirR = dir2.x + dir2.y;
        bool zro = dirR < (1.0 / 32768.0);
        dirR = rsqrt(dirR > 1.0e-20 ? dirR : 1.0e-20);
        dirR = zro ? 1.0 : dirR;
        dir.x = zro ? 1.0 : dir.x;
        dir *= dirR;
        len = len * 0.5;
        len *= len;
        float maxD = max(abs(dir.x), abs(dir.y));
        float stretch = (dir.x * dir.x + dir.y * dir.y) / max(maxD, 1.0e-6);
        float2 len2 = float2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);
        float lob = 0.5 + ((1.0 / 4.0 - 0.04) - 0.5) * len;
        float clp = 1.0 / lob;

        // 4 近邻 min/max（去振铃）
        float3 min4 = min(min(min(t_f.rgb, t_g.rgb), t_j.rgb), t_k.rgb);
        float3 max4 = max(max(max(t_f.rgb, t_g.rgb), t_j.rgb), t_k.rgb);

        float3 aC = float3(0.0, 0.0, 0.0);
        float aW = 0.0;
        vg_easu_tap(aC, aW, float2(0.0, -1.0) - fr, dir, len2, lob, clp, t_b.rgb);
        vg_easu_tap(aC, aW, float2(1.0, -1.0) - fr, dir, len2, lob, clp, t_c.rgb);
        vg_easu_tap(aC, aW, float2(-1.0, 1.0) - fr, dir, len2, lob, clp, t_i.rgb);
        vg_easu_tap(aC, aW, float2(0.0, 1.0) - fr, dir, len2, lob, clp, t_j.rgb);
        vg_easu_tap(aC, aW, float2(0.0, 0.0) - fr, dir, len2, lob, clp, t_f.rgb);
        vg_easu_tap(aC, aW, float2(-1.0, 0.0) - fr, dir, len2, lob, clp, t_e.rgb);
        vg_easu_tap(aC, aW, float2(1.0, 1.0) - fr, dir, len2, lob, clp, t_k.rgb);
        vg_easu_tap(aC, aW, float2(2.0, 1.0) - fr, dir, len2, lob, clp, t_l.rgb);
        vg_easu_tap(aC, aW, float2(2.0, 0.0) - fr, dir, len2, lob, clp, t_h.rgb);
        vg_easu_tap(aC, aW, float2(1.0, 0.0) - fr, dir, len2, lob, clp, t_g.rgb);
        vg_easu_tap(aC, aW, float2(1.0, 2.0) - fr, dir, len2, lob, clp, t_o.rgb);
        vg_easu_tap(aC, aW, float2(0.0, 2.0) - fr, dir, len2, lob, clp, t_n.rgb);

        float3 pix = aC / (abs(aW) > 1.0e-12 ? aW : 1.0);
        pix = min(max4, max(min4, pix));
        return float4(clamp(pix, 0.0, 1.0), 1.0);
    }

    // ---------------- RCAS：Robust Contrast Adaptive Sharpening（输入 = EASU 中间纹理） ----------------
    fragment float4 vg_fsr_rcas(VGOut in [[stage_in]],
                                texture2d<float> tex [[texture(0)]],
                                constant VGFilterUniforms &u [[buffer(0)]]) {
        float2 dstSize = max(u.dstSize, float2(1.0, 1.0));
        int2 mx = int2(dstSize) - int2(1, 1);
        int2 ip = int2(floor(in.uv * dstSize));
        float3 b = vg_fetch(tex, ip + int2(0, -1), mx).rgb;
        float3 d = vg_fetch(tex, ip + int2(-1, 0), mx).rgb;
        float3 e = vg_fetch(tex, ip, mx).rgb;
        float3 f = vg_fetch(tex, ip + int2(1, 0), mx).rgb;
        float3 h = vg_fetch(tex, ip + int2(0, 1), mx).rgb;

        float bL = b.b * 0.5 + (b.r * 0.5 + b.g);
        float dL = d.b * 0.5 + (d.r * 0.5 + d.g);
        float eL = e.b * 0.5 + (e.r * 0.5 + e.g);
        float fL = f.b * 0.5 + (f.r * 0.5 + f.g);
        float hL = h.b * 0.5 + (h.r * 0.5 + h.g);

        // 噪声检测
        float nz = 0.25 * bL + 0.25 * dL + 0.25 * fL + 0.25 * hL - eL;
        float lMax = max(max(max(bL, dL), max(eL, fL)), hL);
        float lMin = min(min(min(bL, dL), min(eL, fL)), hL);
        float lRange = lMax - lMin;
        nz = saturate(abs(nz) / (lRange > 1.0e-6 ? lRange : 1.0e-6));
        nz = -0.5 * nz + 1.0;

        // 邻域 min/max
        float mn4R = min(min(min(b.r, d.r), f.r), h.r);
        float mn4G = min(min(min(b.g, d.g), f.g), h.g);
        float mn4B = min(min(min(b.b, d.b), f.b), h.b);
        float mx4R = max(max(max(b.r, d.r), f.r), h.r);
        float mx4G = max(max(max(b.g, d.g), f.g), h.g);
        float mx4B = max(max(max(b.b, d.b), f.b), h.b);

        // 不削波的最大锐度（分母加零除保护）
        float hitMinR = min(mn4R, e.r) / max(4.0 * mx4R, 1.0e-6);
        float hitMinG = min(mn4G, e.g) / max(4.0 * mx4G, 1.0e-6);
        float hitMinB = min(mn4B, e.b) / max(4.0 * mx4B, 1.0e-6);
        float hitMaxR = (1.0 - max(mx4R, e.r)) / min(4.0 * mn4R - 4.0, -1.0e-6);
        float hitMaxG = (1.0 - max(mx4G, e.g)) / min(4.0 * mn4G - 4.0, -1.0e-6);
        float hitMaxB = (1.0 - max(mx4B, e.b)) / min(4.0 * mn4B - 4.0, -1.0e-6);
        float lobeR = max(-hitMinR, hitMaxR);
        float lobeG = max(-hitMinG, hitMaxG);
        float lobeB = max(-hitMinB, hitMaxB);
        float lobe = max(-VG_RCAS_LIMIT, min(max(max(lobeR, lobeG), lobeB), 0.0)) * u.rcasScale;
        if (u.rcasDenoise > 0.5) { lobe *= nz; }

        float rcpL = 1.0 / (4.0 * lobe + 1.0);
        float3 rgb = (lobe * b + lobe * d + lobe * h + lobe * f + e) * rcpL;
        rgb = clamp(rgb, 0.0, 1.0);

        // R9：Deband 去色带（在 RCAS 后处理前，对中间纹理 4 邻域做阶梯平滑）
        if (u.deband > 0.0005) {
            rgb = vg_deband(rgb, tex, ip, mx, u.deband);
        }

        // 后处理（同主 pass；FSR1 不再叠加源域锐化）
        rgb = vg_post(rgb, in.uv, in.pos.xy, u);
        return float4(rgb, 1.0);
    }
    """

    private func setupPipeline() {
        VGLog.write("metal: uniform stride \(MemoryLayout<VGFilterUniforms>.stride)")
        // 1) 主 pass 库（缩放滤镜 + 锐化 + 后处理）
        guard let lib = compileLibrary(source: MetalRenderer.shaderSource, tag: "main") else {
            return
        }
        guard let vfn = lib.makeFunction(name: "vg_vertex"),
              let ffn = lib.makeFunction(name: "vg_fragment") else {
            VGLog.write("metal: shader functions missing")
            NSLog("Moonreel: Metal shader functions missing")
            return
        }
        let desc = MTLRenderPipelineDescriptor()
        desc.vertexFunction = vfn
        desc.fragmentFunction = ffn
        desc.colorAttachments[0].pixelFormat = .bgra8Unorm
        do {
            pipeline = try device.makeRenderPipelineState(descriptor: desc)
            let linear = MTLSamplerDescriptor()
            linear.minFilter = .linear
            linear.magFilter = .linear
            linear.sAddressMode = .clampToEdge
            linear.tAddressMode = .clampToEdge
            linearSampler = device.makeSamplerState(descriptor: linear)
            let nearest = MTLSamplerDescriptor()
            nearest.minFilter = .nearest
            nearest.magFilter = .nearest
            nearest.sAddressMode = .clampToEdge
            nearest.tAddressMode = .clampToEdge
            nearestSampler = device.makeSamplerState(descriptor: nearest)
            VGLog.write("metal: pipeline ready")
        } catch {
            VGLog.write("metal: pipeline error \(error)")
            NSLog("Moonreel: Metal pipeline error: \(error)")
        }

        // 2) FSR1 库（EASU + RCAS）：失败不影响主 pass，FSR1 请求会回落 bicubic
        pipelineEasu = nil
        pipelineRcas = nil
        guard let flib = compileLibrary(source: MetalRenderer.fsrShaderSource, tag: "fsr1") else {
            VGLog.write("metal: fsr1 unavailable, fallback bicubic")
            return
        }
        guard let fv = flib.makeFunction(name: "vg_vertex"),
              let fe = flib.makeFunction(name: "vg_fsr_easu"),
              let fr = flib.makeFunction(name: "vg_fsr_rcas") else {
            VGLog.write("metal: fsr1 functions missing, fallback bicubic")
            return
        }
        do {
            let dEasu = MTLRenderPipelineDescriptor()
            dEasu.vertexFunction = fv
            dEasu.fragmentFunction = fe
            dEasu.colorAttachments[0].pixelFormat = .rgba8Unorm   // 中间纹理
            pipelineEasu = try device.makeRenderPipelineState(descriptor: dEasu)
            let dRcas = MTLRenderPipelineDescriptor()
            dRcas.vertexFunction = fv
            dRcas.fragmentFunction = fr
            dRcas.colorAttachments[0].pixelFormat = .bgra8Unorm   // drawable
            pipelineRcas = try device.makeRenderPipelineState(descriptor: dRcas)
            VGLog.write("metal: fsr1 pipelines ready")
        } catch {
            pipelineEasu = nil
            pipelineRcas = nil
            VGLog.write("metal: fsr1 pipeline error \(error), fallback bicubic")
            NSLog("Moonreel: Metal fsr1 pipeline error: \(error)")
        }

        // 3) R9 扩展库（xBRZ 风格 2x 核 / Anime4K 风格梯度推采样）：任一失败仅禁用对应滤镜并回落主 pass
        pipelineXbrz = nil
        pipelineAnimePush = nil
        if let xlib = compileLibrary(source: MetalExtraShaders.xbrzSource, tag: "xbrz"),
           let xv = xlib.makeFunction(name: "vg_vertex"),
           let xf = xlib.makeFunction(name: "vg_xbrz2x") {
            do {
                let dX = MTLRenderPipelineDescriptor()
                dX.vertexFunction = xv
                dX.fragmentFunction = xf
                dX.colorAttachments[0].pixelFormat = .rgba8Unorm   // 2x / 4x 中间纹理
                pipelineXbrz = try device.makeRenderPipelineState(descriptor: dX)
                VGLog.write("metal: xbrz pipeline ready")
            } catch {
                pipelineXbrz = nil
                VGLog.write("metal: xbrz pipeline error \(error), fallback main pass")
            }
        } else {
            VGLog.write("metal: xbrz unavailable, fallback main pass")
        }
        if let alib = compileLibrary(source: MetalExtraShaders.animeSource, tag: "anime4k"),
           let av = alib.makeFunction(name: "vg_vertex"),
           let af = alib.makeFunction(name: "vg_anime_push") {
            do {
                let dA = MTLRenderPipelineDescriptor()
                dA.vertexFunction = av
                dA.fragmentFunction = af
                dA.colorAttachments[0].pixelFormat = .rgba8Unorm   // 与 FSR1 共用 EASU 中间纹理
                pipelineAnimePush = try device.makeRenderPipelineState(descriptor: dA)
                VGLog.write("metal: anime4k pipeline ready")
            } catch {
                pipelineAnimePush = nil
                VGLog.write("metal: anime4k pipeline error \(error), fallback main pass")
            }
        } else {
            VGLog.write("metal: anime4k unavailable, fallback main pass")
        }
    }

    private func compileLibrary(source: String, tag: String) -> MTLLibrary? {
        do {
            let lib = try device.makeLibrary(source: source, options: nil)
            VGLog.write("metal: \(tag) shader library compiled")
            return lib
        } catch {
            VGLog.write("metal: \(tag) shader compile error \(error)")
            NSLog("Moonreel: Metal \(tag) shader compile error: \(error)")
            return nil
        }
    }

    // MARK: - 外置滤镜设置

    /// 重读 UserDefaults 中的滤镜/缩放/超分键（GameScreen.applySettings → setDisplayMode 时也会调用）
    func reloadFilterSettings() {
        useSuperResolution = VGSettings.superResolution
        filterSettings = VGFilterSettings.load()
        neuralGuard.reloadSettings(mode: filterSettings.neuralDegradeMode)   // R11-18：性能保护档位即时生效
        // R9（F-05）：帧差检测模式运行时可切换；模式变化时 setter 自动丢弃基线（下一帧整帧重建）
        let wantedDiffMode = VGRenderMetricsSettings.frameDiffMode
        if frameDiff.mode != wantedDiffMode { frameDiff.mode = wantedDiffMode }
        let line = filterSettings.summary(superResolution: useSuperResolution)
        if line != lastLoggedFilterLine {
            lastLoggedFilterLine = line
            VGLog.write("metal.filter: \(line)")
        }
    }

    /// 调试/诊断用：当前外置滤镜设置摘要（只读 UserDefaults，不依赖已创建实例）
    static var activeFilterSummary: String {
        let sr = UserDefaults.standard.bool(forKey: "vgemu.setting.superResolution")
        return VGFilterSettings.load().summary(superResolution: sr)
    }

    func requestDraw() {
        // 由 CADisplayLink 主线程调用；MTKView 处于手动模式（isPaused=true）
        delegateView?.draw()
    }

    private weak var delegateView: MTKView?
    func bind(view: MTKView) {
        delegateView = view
    }

    func setDisplayMode(_ mode: VGDisplayScaleMode, scale: CGFloat) {
        displayMode = mode
        displayScale = scale
        reloadFilterSettings()
        delegateView?.setNeedsDisplay()
    }

    /// 等比 letterbox 区域（与 Metal 渲染视口完全一致，Touch 坐标映射共用同一公式）：
    /// 在 size 中按 frameAspect 居中放最大内接矩形；size 可以是 drawable 像素（渲染）
    /// 或视图 point（触摸），两者纵横比一致，归一化坐标相同。
    static func viewportRect(in size: CGSize, frameAspect: Double, mode: VGDisplayScaleMode = .fit, scale: CGFloat = 1, frameWidth: CGFloat = 1280) -> CGRect {
        let dw = Double(size.width)
        let dh = Double(size.height)
        guard dw > 0, dh > 0, frameAspect > 0, frameAspect.isFinite else {
            return CGRect(origin: .zero, size: size)
        }
        if mode == .stretch { return CGRect(origin: .zero, size: size) }
        var vw = dw
        var vh = dw / frameAspect
        if vh > dh {
            vh = dh
            vw = dh * frameAspect
        }
        if mode == .integer {
            // 整数倍模式以游戏像素尺寸为基准，空间不足时退回适应，避免裁切。
            let gameWidth = max(Double(frameWidth), 1)
            let gameHeight = gameWidth / frameAspect
            let factor = floor(min(dw / gameWidth, dh / gameHeight))
            if factor >= 1 {
                vw = gameWidth * factor
                vh = gameHeight * factor
            }
        } else if mode == .custom {
            let custom = min(2.0, max(0.5, Double(scale)))
            vw *= custom
            vh *= custom
        }
        return CGRect(x: (dw - vw) / 2.0, y: (dh - vh) / 2.0, width: vw, height: vh)
    }

    func mtkView(_ view: MTKView, drawableSizeWillChange size: CGSize) {}

    // MARK: - FSR1 中间纹理（与 viewport 像素同尺寸，rgba8Unorm，仅 GPU 私有）

    private func ensureIntermediate(width: Int, height: Int) -> MTLTexture? {
        if let t = interTexture, interW == width, interH == height { return t }
        let desc = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .rgba8Unorm, width: width, height: height,
                                                            mipmapped: false)
        desc.usage = [.renderTarget, .shaderRead]
        desc.storageMode = .private
        interTexture = device.makeTexture(descriptor: desc)
        interW = width
        interH = height
        if interTexture == nil {
            VGLog.write("metal: intermediate texture alloc failed \(width)x\(height)")
        }
        return interTexture
    }

    private func makeUniforms(srcW: Int, srcH: Int, dstW: Float, dstH: Float, filterCode: Float) -> VGFilterUniforms {
        var u = VGFilterUniforms()
        u.srcSize = SIMD2<Float>(Float(srcW), Float(srcH))
        u.dstSize = SIMD2<Float>(max(dstW, 1), max(dstH, 1))
        u.filter = filterCode
        u.sharpen = filterCode == 5 ? 0 : Float(filterSettings.sharpen / 100.0)
        // FSR1 RCAS：stops = fsrSharpness/100（0...2）→ scale = 2^(-stops)
        u.rcasScale = Float(pow(2.0, -filterSettings.fsrSharpness / 100.0))
        u.scanline = Float(filterSettings.scanline / 100.0)
        u.vignette = Float(filterSettings.vignette / 100.0)
        u.gamma = Float(filterSettings.gamma)
        u.dither = filterSettings.dither ? 1 : 0
        u.rcasDenoise = 1
        u.deband = Float(filterSettings.deband / 100.0)
        u.anime = Float(filterSettings.animeStrength / 100.0)
        u.xbrzMode = 0
        return u
    }

    /// 滤镜 → 主 pass 的 MSL filter 码（0 nearest, 1 bilinear, 2 bicubic, 3 lanczos3, 4 sharp-bilinear）
    private static func mainFilterCode(_ filter: VGScaleFilter) -> Float {
        switch filter {
        case .nearest, .auto: return 0
        case .bilinear: return 1
        case .bicubic: return 2
        case .lanczos3: return 3
        case .sharpBilinear: return 4
        case .fsr1: return 2   // FSR 不可用时回落 bicubic
        case .xbrz: return 2   // xBRZ 管线不可用时回落 bicubic
        case .anime4k: return 2 // Anime4K 管线不可用时回落 bicubic
        case .cunny, .artcnn, .k7: return 2 // R10：神经管线不可用 / 超预算 / 倍率不足时回落 bicubic
        }
    }

    // MARK: - R9：xBRZ 预纹理与预通道

    /// xBRZ 预纹理像素预算（约 64MB rgba8）：超过则不做对应倍率，避免 4K 源 4x 爆内存
    private static let xbrzMaxPixels = 4096 * 4096

    private func ensureXbrzTexture(slot: Int, width: Int, height: Int) -> MTLTexture? {
        if slot == 0 {
            if let t = xbrzTexA, xbrzAW == width, xbrzAH == height { return t }
            let desc = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .rgba8Unorm, width: width, height: height, mipmapped: false)
            desc.usage = [.renderTarget, .shaderRead]
            desc.storageMode = .private
            xbrzTexA = device.makeTexture(descriptor: desc)
            xbrzAW = width
            xbrzAH = height
            if xbrzTexA == nil { VGLog.write("metal: xbrz texture A alloc failed \(width)x\(height)") }
            return xbrzTexA
        }
        if let t = xbrzTexB, xbrzBW == width, xbrzBH == height { return t }
        let desc = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .rgba8Unorm, width: width, height: height, mipmapped: false)
        desc.usage = [.renderTarget, .shaderRead]
        desc.storageMode = .private
        xbrzTexB = device.makeTexture(descriptor: desc)
        xbrzBW = width
        xbrzBH = height
        if xbrzTexB == nil { VGLog.write("metal: xbrz texture B alloc failed \(width)x\(height)") }
        return xbrzTexB
    }

    /// xBRZ 风格路径：源纹理 →（2x）→ [可选再 2x → 4x] → 主 pass 采样预纹理并做后处理 → drawable。
    /// 返回 false 表示未编码（像素预算不足 / 纹理或编码器失败），由调用方回落主 pass。
    private func drawXbrzPath(cmd: MTLCommandBuffer, rpd: MTLRenderPassDescriptor, tex: MTLTexture,
                              w: Int, h: Int, rect: CGRect, pipeline pX: MTLRenderPipelineState) -> Bool {
        let twoW = w * 2
        let twoH = h * 2
        guard twoW * twoH <= MetalRenderer.xbrzMaxPixels else {
            VGLog.write("metal.filter: xbrz skipped (budget) src=\(w)x\(h)")
            return false
        }
        guard let a = ensureXbrzTexture(slot: 0, width: twoW, height: twoH),
              encodeXbrzPass(cmd: cmd, pipeline: pX, src: tex, srcW: w, srcH: h, dst: a, dstW: twoW, dstH: twoH, mode: 0) else {
            return false
        }
        var outTex = a
        var outW = twoW
        var outH = twoH
        let level = filterSettings.xbrzLevel == 4 ? 4 : 2
        if level == 4 {
            let fourW = w * 4
            let fourH = h * 4
            if fourW * fourH <= MetalRenderer.xbrzMaxPixels,
               let b = ensureXbrzTexture(slot: 1, width: fourW, height: fourH),
               encodeXbrzPass(cmd: cmd, pipeline: pX, src: a, srcW: twoW, srcH: twoH, dst: b, dstW: fourW, dstH: fourH, mode: 1) {
                outTex = b
                outW = fourW
                outH = fourH
            } else {
                VGLog.write("metal.filter: xbrz 4x skipped (budget) src=\(w)x\(h) -> 2x")
            }
        }
        // 目标视口 ≥ 预纹理宽 → 最近邻保持平滑后的硬像素；缩小显示 → 双线性防混叠
        let code: Float = Double(rect.width) >= Double(outW) - 0.5 ? 0 : 1
        drawMainPass(cmd: cmd, rpd: rpd, tex: outTex, srcW: outW, srcH: outH, rect: rect, filterCode: code)
        return true
    }

    private func encodeXbrzPass(cmd: MTLCommandBuffer, pipeline: MTLRenderPipelineState, src: MTLTexture,
                                srcW: Int, srcH: Int, dst: MTLTexture, dstW: Int, dstH: Int, mode: Float) -> Bool {
        let rp = MTLRenderPassDescriptor()
        rp.colorAttachments[0].texture = dst
        rp.colorAttachments[0].loadAction = .dontCare
        rp.colorAttachments[0].storeAction = .store
        guard let enc = cmd.makeRenderCommandEncoder(descriptor: rp) else { return false }
        enc.setViewport(MTLViewport(originX: 0, originY: 0, width: Double(dstW), height: Double(dstH), znear: 0, zfar: 1))
        enc.setRenderPipelineState(pipeline)
        enc.setFragmentTexture(src, index: 0)
        var u = VGFilterUniforms()
        u.srcSize = SIMD2<Float>(Float(srcW), Float(srcH))
        u.dstSize = SIMD2<Float>(Float(dstW), Float(dstH))
        u.xbrzMode = mode
        enc.setFragmentBytes(&u, length: MemoryLayout<VGFilterUniforms>.stride, index: 0)
        enc.drawPrimitives(type: .triangleStrip, vertexStart: 0, vertexCount: 4)
        enc.endEncoding()
        return true
    }

    // MARK: - R10-16：神经网络超分（多 pass CNN；MSL 与权重见 MetalNeuralShaders.swift）

    /// 源帧像素预算（1280×720）：超过则回落主 pass 双三次，避免 2x 中间纹理爆内存（720p 时 k7≈77MB / ArtCNN≈91MB）
    private static let neuralMaxPixels = 1280 * 720
    /// 仅当显示放大倍率 ≥ 1.2 时才做 CNN 超分（与上游 mpv WHEN OUTPUT.w > HOOKED.w * 1.2 的门槛一致）
    private static let neuralMinScale = 1.2

    /// 按需编译/获取某模型的全部片段管线（首次选择该滤镜时才编译；失败记入 unavailable 并回落双三次）
    private func ensureNeuralPipelines(_ model: MetalNeuralModel) -> [MTLRenderPipelineState]? {
        let key = model.rawValue
        if neuralUnavailable.contains(key) { return nil }
        if let ready = neuralPipelines[key], ready.count == model.functions.count { return ready }
        guard let lib = compileLibrary(source: model.shaderSource, tag: "neural-\(model.tag)"),
              let vfn = lib.makeFunction(name: "vg_vertex") else {
            neuralUnavailable.insert(key)
            return nil
        }
        var states: [MTLRenderPipelineState] = []
        for name in model.functions {
            guard let ffn = lib.makeFunction(name: name) else {
                VGLog.write("metal: neural \(model.tag) function missing \(name), fallback bicubic")
                neuralUnavailable.insert(key)
                return nil
            }
            let desc = MTLRenderPipelineDescriptor()
            desc.vertexFunction = vfn
            desc.fragmentFunction = ffn
            desc.colorAttachments[0].pixelFormat = .rgba16Float   // 激活/中间结果 16-bit float
            do {
                states.append(try device.makeRenderPipelineState(descriptor: desc))
            } catch {
                VGLog.write("metal: neural \(model.tag) pipeline error \(error), fallback bicubic")
                neuralUnavailable.insert(key)
                return nil
            }
        }
        neuralPipelines[key] = states
        VGLog.write("metal: neural \(model.tag) pipelines ready passes=\(states.count) weights=\(model.weightCount) macPerPixel=\(model.macsPerPixel)")
        return states
    }

    private func ensureNeuralTexture(_ key: String, _ width: Int, _ height: Int) -> MTLTexture? {
        if let t = neuralTextures[key], let d = neuralTextureDims[key], d.w == width, d.h == height { return t }
        let desc = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .rgba16Float, width: width, height: height, mipmapped: false)
        desc.usage = [.renderTarget, .shaderRead]
        desc.storageMode = .private
        guard let t = device.makeTexture(descriptor: desc) else {
            VGLog.write("metal: neural texture alloc failed \(key) \(width)x\(height)")
            neuralTextures.removeValue(forKey: key)
            neuralTextureDims.removeValue(forKey: key)
            return nil
        }
        neuralTextures[key] = t
        neuralTextureDims[key] = (width, height)
        return t
    }

    private func encodeNeuralPass(cmd: MTLCommandBuffer, pipeline: MTLRenderPipelineState,
                                  tex0: MTLTexture, tex1: MTLTexture?, sampler: MTLSamplerState?,
                                  dst: MTLTexture, dstW: Int, dstH: Int, srcLogicalW: Int, srcLogicalH: Int) -> Bool {
        let rp = MTLRenderPassDescriptor()
        rp.colorAttachments[0].texture = dst
        rp.colorAttachments[0].loadAction = .dontCare
        rp.colorAttachments[0].storeAction = .store
        guard let enc = cmd.makeRenderCommandEncoder(descriptor: rp) else { return false }
        enc.setViewport(MTLViewport(originX: 0, originY: 0, width: Double(dstW), height: Double(dstH), znear: 0, zfar: 1))
        enc.setRenderPipelineState(pipeline)
        enc.setFragmentTexture(tex0, index: 0)
        if let t1 = tex1 { enc.setFragmentTexture(t1, index: 1) }
        if let s = sampler { enc.setFragmentSamplerState(s, index: 0) }
        var u = VGFilterUniforms()
        u.srcSize = SIMD2<Float>(Float(srcLogicalW), Float(srcLogicalH))
        u.dstSize = SIMD2<Float>(Float(dstW), Float(dstH))
        enc.setFragmentBytes(&u, length: MemoryLayout<VGFilterUniforms>.stride, index: 0)
        enc.drawPrimitives(type: .triangleStrip, vertexStart: 0, vertexCount: 4)
        enc.endEncoding()
        return true
    }

    /// 神经网络路径：源纹理 → N 个卷积 pass（rgba16Float 打包中间纹理）→ final（2x RGBA）→ 主 pass 采样 + 后处理。
    /// 返回 false 表示未编码（预算/倍率/管线/纹理任一不满足），调用方回落主 pass 双三次。
    private func drawNeuralPath(cmd: MTLCommandBuffer, rpd: MTLRenderPassDescriptor, model: MetalNeuralModel,
                                tex: MTLTexture, w: Int, h: Int, rect: CGRect) -> Bool {
        guard w * h <= MetalRenderer.neuralMaxPixels,
              Double(rect.width) >= Double(w) * MetalRenderer.neuralMinScale,
              Double(rect.height) >= Double(h) * MetalRenderer.neuralMinScale else { return false }
        if neuralUnavailable.contains(model.rawValue) { return false }
        guard let ps = ensureNeuralPipelines(model) else { return false }
        if neuralModelInUse != model {
            neuralTextures.removeAll()
            neuralTextureDims.removeAll()
            neuralModelInUse = model
        }
        let tag = model.tag
        let twoW = w * 2
        let twoH = h * 2
        var finalTex: MTLTexture?
        switch model {
        case .k7ModernAnime:
            guard let a = ensureNeuralTexture(tag + ".a", twoW, twoH),
                  let b = ensureNeuralTexture(tag + ".b", twoW, twoH),
                  let c = ensureNeuralTexture(tag + ".c", w * 3, h) else { return false }
            // conv0: src→A；conv1..6: A→B→A→B→A→B→A；conv7: A→C(3W×H)；final: C + src → B(2W×2H)
            var ok = encodeNeuralPass(cmd: cmd, pipeline: ps[0], tex0: tex, tex1: nil, sampler: nil, dst: a, dstW: twoW, dstH: twoH, srcLogicalW: w, srcLogicalH: h)
            for i in 1...6 where ok {
                let srcT = (i % 2 == 1) ? a : b
                let dstT = (i % 2 == 1) ? b : a
                ok = encodeNeuralPass(cmd: cmd, pipeline: ps[i], tex0: srcT, tex1: nil, sampler: nil, dst: dstT, dstW: twoW, dstH: twoH, srcLogicalW: w, srcLogicalH: h)
            }
            if ok { ok = encodeNeuralPass(cmd: cmd, pipeline: ps[7], tex0: a, tex1: nil, sampler: nil, dst: c, dstW: w * 3, dstH: h, srcLogicalW: w, srcLogicalH: h) }
            if ok { ok = encodeNeuralPass(cmd: cmd, pipeline: ps[8], tex0: c, tex1: tex, sampler: nil, dst: b, dstW: twoW, dstH: twoH, srcLogicalW: w, srcLogicalH: h) }
            guard ok else { return false }
            finalTex = b
        case .artCNN:
            guard let a = ensureNeuralTexture(tag + ".a", twoW, twoH),
                  let b = ensureNeuralTexture(tag + ".b", twoW, twoH),
                  let c = ensureNeuralTexture(tag + ".c", twoW, twoH),
                  let d = ensureNeuralTexture(tag + ".d", w, h) else { return false }
            // conv0: src→A；conv1: A→B；conv2: B→C；conv3: C→B；conv4: B→C；conv5: C→B(=conv2d_5)
            let chain: [(MTLTexture, MTLTexture)] = [(a, b), (b, c), (c, b), (b, c), (c, b)]
            var ok = encodeNeuralPass(cmd: cmd, pipeline: ps[0], tex0: tex, tex1: nil, sampler: nil, dst: a, dstW: twoW, dstH: twoH, srcLogicalW: w, srcLogicalH: h)
            for i in 1...5 where ok {
                ok = encodeNeuralPass(cmd: cmd, pipeline: ps[i], tex0: chain[i - 1].0, tex1: nil, sampler: nil, dst: chain[i - 1].1, dstW: twoW, dstH: twoH, srcLogicalW: w, srcLogicalH: h)
            }
            // conv6：texture0 = conv2d_5 (B)，texture1 = conv2d (A，长跳连) → D (1x, 4ch)
            if ok { ok = encodeNeuralPass(cmd: cmd, pipeline: ps[6], tex0: b, tex1: a, sampler: nil, dst: d, dstW: w, dstH: h, srcLogicalW: w, srcLogicalH: h) }
            // final：depth-to-space + 色度重建（D + src → C 2x RGBA）
            if ok { ok = encodeNeuralPass(cmd: cmd, pipeline: ps[7], tex0: d, tex1: tex, sampler: linearSampler, dst: c, dstW: twoW, dstH: twoH, srcLogicalW: w, srcLogicalH: h) }
            guard ok else { return false }
            finalTex = c
        case .cunnyStyle:
            guard let a = ensureNeuralTexture(tag + ".a", twoW, h),
                  let b = ensureNeuralTexture(tag + ".b", twoW, h),
                  let c = ensureNeuralTexture(tag + ".c", w * 3, h),
                  let d = ensureNeuralTexture(tag + ".d", twoW, twoH) else { return false }
            // in: src→A(2W×H)；h1: A→B；h2: B→A；out: A→C(3W×H)；final: C + src → D(2W×2H)
            var ok = encodeNeuralPass(cmd: cmd, pipeline: ps[0], tex0: tex, tex1: nil, sampler: nil, dst: a, dstW: twoW, dstH: h, srcLogicalW: w, srcLogicalH: h)
            if ok { ok = encodeNeuralPass(cmd: cmd, pipeline: ps[1], tex0: a, tex1: nil, sampler: nil, dst: b, dstW: twoW, dstH: h, srcLogicalW: w, srcLogicalH: h) }
            if ok { ok = encodeNeuralPass(cmd: cmd, pipeline: ps[2], tex0: b, tex1: nil, sampler: nil, dst: a, dstW: twoW, dstH: h, srcLogicalW: w, srcLogicalH: h) }
            if ok { ok = encodeNeuralPass(cmd: cmd, pipeline: ps[3], tex0: a, tex1: nil, sampler: nil, dst: c, dstW: w * 3, dstH: h, srcLogicalW: w, srcLogicalH: h) }
            if ok { ok = encodeNeuralPass(cmd: cmd, pipeline: ps[4], tex0: c, tex1: tex, sampler: linearSampler, dst: d, dstW: twoW, dstH: twoH, srcLogicalW: w, srcLogicalH: h) }
            guard ok else { return false }
            finalTex = d
        }
        guard let outTex = finalTex else { return false }
        // 目标视口 ≥ 2x 纹理宽 → 最近邻保持 CNN 输出；否则双线性降采样防混叠（与 xBRZ 路径同一策略）
        let code: Float = Double(rect.width) >= Double(twoW) - 0.5 ? 0 : 1
        let logKey = "\(tag)-\(w)x\(h)"
        if !neuralLogged.contains(logKey) {
            neuralLogged.insert(logKey)
            VGLog.write("metal.filter: neural \(tag) src=\(w)x\(h) dst=\(twoW)x\(twoH) passes=\(ps.count)")
        }
        drawMainPass(cmd: cmd, rpd: rpd, tex: outTex, srcW: twoW, srcH: twoH, rect: rect, filterCode: code)
        return true
    }

    func draw(in view: MTKView) {
        guard let session, let pixels = session.framePixels else { return }
        let w = Int(session.frameWidth)
        let h = Int(session.frameHeight)
        guard w > 0, h > 0, let pipeline else { return }
        metrics.recordDrawableSize(width: Int(view.drawableSize.width), height: Int(view.drawableSize.height))
        if texture == nil || texW != w || texH != h {
            let desc = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .rgba8Unorm, width: w, height: h,
                                                                mipmapped: false)
            desc.usage = [.shaderRead]
            desc.storageMode = .shared
            texture = device.makeTexture(descriptor: desc)
            texW = w
            texH = h
            lastSerial = -1
            metrics.recordTextureAllocation(width: w, height: h)   // 仅在(重)分配时计数
            frameDiff.reset()                                      // 新纹理：下一帧重建基线并整帧上传
        }
        guard let tex = texture else { return }

        // ===== 帧差 / 帧复用 / damage 局部上传（R8-IOS-5；与滤镜/超分无关）=====
        let now = CACurrentMediaTime()
        let diff = frameDiff.evaluate(pixels: pixels, width: w, height: h, bytesPerRow: w * 4)
        if diff.unchanged {
            metrics.noteFrameUnchanged(now: now, totalRows: h)
            metrics.recordUploadSkipped()
            lastSerial = session.frameSerial
            if !metrics.shouldPresentUnchangedFrame(now: now) {
                metrics.recordPresentSkipped()   // 画面未变且心跳未到：不取 drawable、不编码、不呈现
                return
            }
            // 心跳到点：纹理内容未变，跳过上传，继续走下面的呈现（刷新屏幕上的最后一帧）
        } else {
            metrics.noteFrameChanged(now: now, changedRows: diff.changedRows, totalRows: diff.totalRows)
            let upT0 = CACurrentMediaTime()
            let fullBytes = w * h * 4
            let rowBytes = w * 4
            var uploadedBytes = fullBytes
            var partial = false
            if diff.mode == .exactRows {
                // R9（F-05）：优先按连续变化行带（最多 8 带）逐带局部 replace；带总字节 > 整帧 90% 时直接整帧
                let bands = diff.damageBands
                var bandBytes = 0
                for b in bands { bandBytes += b.width * b.height * 4 }
                if !bands.isEmpty && bandBytes * 10 <= fullBytes * 9 {
                    for b in bands {
                        let src = pixels.advanced(by: b.y * rowBytes + b.x * 4)
                        tex.replace(region: MTLRegionMake2D(b.x, b.y, b.width, b.height), mipmapLevel: 0,
                                    withBytes: src, bytesPerRow: rowBytes)
                    }
                    uploadedBytes = bandBytes
                    partial = true
                } else if let d = diff.damage, !d.isEmpty, d.width * d.height * 4 * 10 <= fullBytes * 9 {
                    // 精确 damage 单矩形：只上传变化矩形（源行距仍为 w*4 字节）
                    let src = pixels.advanced(by: d.y * rowBytes + d.x * 4)
                    tex.replace(region: MTLRegionMake2D(d.x, d.y, d.width, d.height), mipmapLevel: 0,
                                withBytes: src, bytesPerRow: rowBytes)
                    uploadedBytes = d.width * d.height * 4
                    partial = true
                }
            }
            if !partial {
                tex.replace(region: MTLRegionMake2D(0, 0, w, h), mipmapLevel: 0, withBytes: pixels, bytesPerRow: rowBytes)
                uploadedBytes = fullBytes
            }
            metrics.recordUpload(bytes: uploadedBytes,
                                 durationMs: (CACurrentMediaTime() - upT0) * 1000.0, partial: partial, now: now)
            lastSerial = session.frameSerial
        }
        let presentT0 = CACurrentMediaTime()
        guard let drawable = view.currentDrawable,
              let rpd = view.currentRenderPassDescriptor,
              let cmd = queue.makeCommandBuffer() else { return }
        // 等比适配：按当前帧尺寸（session.frameWidth/frameHeight）在 drawable 内居中 letterbox；
        // 触摸坐标映射用同一公式（MetalRenderer.viewportRect），保证不同屏幕 / 安全区下无偏移
        let rect = MetalRenderer.viewportRect(in: view.drawableSize, frameAspect: Double(w) / Double(h), mode: displayMode, scale: displayScale, frameWidth: CGFloat(w))
        let resolved = filterSettings.resolvedFilter(superResolution: useSuperResolution)

        // R9：xBRZ 风格像素平滑（2x/4x 预通道 → 主 pass 采样预纹理并做后处理）
        var handled = false
        if resolved == .xbrz, let pX = pipelineXbrz, rect.width >= 1, rect.height >= 1 {
            handled = drawXbrzPath(cmd: cmd, rpd: rpd, tex: tex, w: w, h: h, rect: rect, pipeline: pX)
        }

        // R10：神经网络超分（ArtCNN / k7_modernAnime / CuNNy 风格）多 pass CNN；不可用/超预算/倍率不足 → 回落主 pass 双三次
        var neuralRan = false
        if !resolved.isNeural {
            neuralGuard.noteInactive()   // R11-18：离开神经滤镜，清空帧时窗口/退避状态
        }
        if !resolved.isNeural, neuralModelInUse != nil {
            // 切回非神经滤镜：释放 CNN 中间纹理（720p 时每套约 50~92MB）
            neuralTextures.removeAll()
            neuralTextureDims.removeAll()
            neuralModelInUse = nil
        }
        if !handled, resolved.isNeural, rect.width >= 1, rect.height >= 1 {
            // R11-18：动态降级守护（帧时中位数超预算 / 过热 / 内存不足 / 内存警告 / 分配失败 → 本帧回落 bicubic）
            let model: MetalNeuralModel = resolved == .artcnn ? .artCNN : (resolved == .k7 ? .k7ModernAnime : .cunnyStyle)
            if neuralGuard.shouldUseNeural(model: model, frameWidth: w, frameHeight: h) {
                switch resolved {
                case .artcnn: handled = drawNeuralPath(cmd: cmd, rpd: rpd, model: .artCNN, tex: tex, w: w, h: h, rect: rect)
                case .k7: handled = drawNeuralPath(cmd: cmd, rpd: rpd, model: .k7ModernAnime, tex: tex, w: w, h: h, rect: rect)
                case .cunny: handled = drawNeuralPath(cmd: cmd, rpd: rpd, model: .cunnyStyle, tex: tex, w: w, h: h, rect: rect)
                default: break
                }
                // drawNeuralPath 在预算/倍率/管线/纹理/编码任一不满足时返回 false；预算内且非管线不可用 → 视为分配/编码失败，
                // 让守护冷却 20 s 后重试（避免每帧重试造成卡顿）；本帧已回落主 pass 双三次。
                if !handled {
                    let withinBudget = w * h <= MetalRenderer.neuralMaxPixels
                        && Double(rect.width) >= Double(w) * MetalRenderer.neuralMinScale
                        && Double(rect.height) >= Double(h) * MetalRenderer.neuralMinScale
                    if withinBudget && !neuralUnavailable.contains(model.rawValue) {
                        neuralGuard.noteAllocationFailure()
                    }
                }
            }
            neuralRan = handled && resolved.isNeural
        }
        if !neuralRan, neuralModelInUse != nil, !neuralTextures.isEmpty {
            // R11-18：动态降级/回落时释放 CNN 中间纹理（保留已编译管线，恢复时只需重新分配纹理）
            neuralTextures.removeAll()
            neuralTextureDims.removeAll()
        }

        // FSR1（EASU）与 Anime4K 风格（梯度推采样）共用中间纹理 + RCAS pass B；
        // 任一管线/纹理不可用则自动回落主 pass（bicubic）
        var multiReady = false
        var multiPassA: MTLRenderPipelineState?
        if !handled, (resolved == .fsr1 || resolved == .anime4k), pipelineRcas != nil, linearSampler != nil,
           rect.width >= 1, rect.height >= 1 {
            if resolved == .anime4k, let pPush = pipelineAnimePush {
                let iw = max(1, Int(rect.width.rounded()))
                let ih = max(1, Int(rect.height.rounded()))
                multiReady = ensureIntermediate(width: iw, height: ih) != nil
                multiPassA = pPush
            } else if resolved == .fsr1, let pEasu = pipelineEasu {
                let iw = max(1, Int(rect.width.rounded()))
                let ih = max(1, Int(rect.height.rounded()))
                multiReady = ensureIntermediate(width: iw, height: ih) != nil
                multiPassA = pEasu
            }
        }
        if !handled, multiReady, let inter = interTexture, let pA = multiPassA, let pRcas = pipelineRcas {
            let iw = interW
            let ih = interH
            // Pass A：EASU（FSR1）或 梯度推采样（Anime4K 风格）放大 源纹理 → 中间纹理（尺寸 iw×ih）
            let rpA = MTLRenderPassDescriptor()
            rpA.colorAttachments[0].texture = inter
            rpA.colorAttachments[0].loadAction = .dontCare
            rpA.colorAttachments[0].storeAction = .store
            var encodedA = false
            if let encA = cmd.makeRenderCommandEncoder(descriptor: rpA) {
                encA.setViewport(MTLViewport(originX: 0, originY: 0, width: Double(iw), height: Double(ih), znear: 0, zfar: 1))
                encA.setRenderPipelineState(pA)
                encA.setFragmentTexture(tex, index: 0)
                var uA = VGFilterUniforms()
                uA.srcSize = SIMD2<Float>(Float(w), Float(h))
                uA.dstSize = SIMD2<Float>(Float(iw), Float(ih))
                if resolved == .anime4k {
                    encA.setFragmentSamplerState(linearSampler, index: 0)
                    uA.anime = Float(filterSettings.animeStrength / 100.0)
                } else {
                    uA.gamma = 1
                    uA.rcasScale = 1
                    uA.rcasDenoise = 1
                }
                encA.setFragmentBytes(&uA, length: MemoryLayout<VGFilterUniforms>.stride, index: 0)
                encA.drawPrimitives(type: .triangleStrip, vertexStart: 0, vertexCount: 4)
                encA.endEncoding()
                encodedA = true
            }
            // Pass B：RCAS 锐化（+ Deband + 后处理）→ drawable（viewport = letterbox 矩形）
            if encodedA, let encB = cmd.makeRenderCommandEncoder(descriptor: rpd) {
                encB.setViewport(MTLViewport(originX: Double(rect.minX), originY: Double(rect.minY),
                                             width: Double(rect.width), height: Double(rect.height),
                                             znear: 0, zfar: 1))
                encB.setRenderPipelineState(pRcas)
                encB.setFragmentTexture(inter, index: 0)
                var uB = makeUniforms(srcW: w, srcH: h, dstW: Float(iw), dstH: Float(ih), filterCode: 5)
                encB.setFragmentBytes(&uB, length: MemoryLayout<VGFilterUniforms>.stride, index: 0)
                encB.drawPrimitives(type: .triangleStrip, vertexStart: 0, vertexCount: 4)
                encB.endEncoding()
                handled = true
            }
        }
        if !handled {
            drawMainPass(cmd: cmd, rpd: rpd, tex: tex, srcW: w, srcH: h, rect: rect,
                         filterCode: MetalRenderer.mainFilterCode(resolved))
        }
        cmd.present(drawable)
        cmd.addCompletedHandler { [weak self] cb in
            let gpuMs = (cb.gpuEndTime - cb.gpuStartTime) * 1000.0
            if gpuMs.isFinite && gpuMs > 0 {
                VGRenderMetrics.shared.recordGPUFrame(durationMs: gpuMs)
                // R11-18：仅把神经超分帧的 GPU 耗时喂给降级守护（任意线程，内部加锁）
                if neuralRan { self?.neuralGuard.noteGPUFrame(durationMs: gpuMs) }
            }
        }
        cmd.commit()
        metrics.recordPresent(now: presentT0, durationMs: (CACurrentMediaTime() - presentT0) * 1000.0)
    }

    /// 主 pass：缩放滤镜 + 锐化 + Deband + 后处理 → drawable（viewport = letterbox 矩形）
    /// srcW/srcH 为被采样纹理的像素尺寸（通常 = 游戏帧；xBRZ 路径下 = 2x/4x 预纹理）。
    private func drawMainPass(cmd: MTLCommandBuffer, rpd: MTLRenderPassDescriptor, tex: MTLTexture,
                              srcW: Int, srcH: Int, rect: CGRect, filterCode: Float) {
        guard let pipeline, let enc = cmd.makeRenderCommandEncoder(descriptor: rpd) else { return }
        if rect.width > 0 && rect.height > 0 {
            enc.setViewport(MTLViewport(originX: Double(rect.minX), originY: Double(rect.minY),
                                        width: Double(rect.width), height: Double(rect.height),
                                        znear: 0, zfar: 1))
        }
        enc.setRenderPipelineState(pipeline)
        enc.setFragmentTexture(tex, index: 0)
        enc.setFragmentSamplerState(linearSampler, index: 0)
        var u = makeUniforms(srcW: srcW, srcH: srcH, dstW: Float(max(rect.width, 1)), dstH: Float(max(rect.height, 1)),
                             filterCode: filterCode)
        enc.setFragmentBytes(&u, length: MemoryLayout<VGFilterUniforms>.stride, index: 0)
        enc.drawPrimitives(type: .triangleStrip, vertexStart: 0, vertexCount: 4)
        enc.endEncoding()
    }
}
