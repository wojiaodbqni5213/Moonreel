// VGEmu iOS — Metal 全屏纹理渲染（RGBA8 帧缓冲 → 纹理 → 等比 letterbox 全屏四边形）
import Metal
import MetalKit

final class MetalRenderer: NSObject, MTKViewDelegate {
    private let device: MTLDevice
    private let queue: MTLCommandQueue
    private var pipeline: MTLRenderPipelineState?
    private var linearSampler: MTLSamplerState?
    private var nearestSampler: MTLSamplerState?
    private var useSuperResolution = false
    private var texture: MTLTexture?
    private var texW = 0
    private var texH = 0
    private var lastSerial: Int32 = -1
    private var displayMode: VGDisplayScaleMode = .fit
    private var displayScale: CGFloat = 1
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
        setupPipeline()
    }

    // 着色器源码内嵌、运行时编译（device.makeLibrary(source:)）：
    // 不依赖 Xcode 的离线 Metal Toolchain（部分 CI 机器未安装 metal 工具链）
    private static let shaderSource = """
    #include <metal_stdlib>
    using namespace metal;

    struct VGOut {
        float4 pos [[position]];
        float2 uv;
    };

    vertex VGOut vg_vertex(uint vid [[vertex_id]]) {
        const float2 p[4] = { float2(-1.0, -1.0), float2(1.0, -1.0), float2(-1.0, 1.0), float2(1.0, 1.0) };
        const float2 t[4] = { float2(0.0, 1.0), float2(1.0, 1.0), float2(0.0, 0.0), float2(1.0, 0.0) };
        VGOut o;
        o.pos = float4(p[vid], 0.0, 1.0);
        o.uv = t[vid];
        return o;
    }

    fragment float4 vg_fragment(VGOut in [[stage_in]], texture2d<float> tex [[texture(0)]], sampler s [[sampler(0)]]) {
        return tex.sample(s, in.uv);
    }
    """

    private func setupPipeline() {
        let lib: MTLLibrary
        do {
            lib = try device.makeLibrary(source: MetalRenderer.shaderSource, options: nil)
            VGLog.write("metal: shader library compiled")
        } catch {
            VGLog.write("metal: shader compile error \(error)")
            NSLog("VGEmu: Metal shader compile error: \(error)")
            return
        }
        guard let vfn = lib.makeFunction(name: "vg_vertex"),
              let ffn = lib.makeFunction(name: "vg_fragment") else {
            VGLog.write("metal: shader functions missing")
            NSLog("VGEmu: Metal shader functions missing")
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
            NSLog("VGEmu: Metal pipeline error: \(error)")
        }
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
        useSuperResolution = VGSettings.superResolution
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

    func draw(in view: MTKView) {
        guard let session, let pixels = session.framePixels else { return }
        let w = Int(session.frameWidth)
        let h = Int(session.frameHeight)
        guard w > 0, h > 0, let pipeline else { return }
        if texture == nil || texW != w || texH != h {
            let desc = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .rgba8Unorm, width: w, height: h,
                                                                mipmapped: false)
            desc.usage = [.shaderRead]
            desc.storageMode = .shared
            texture = device.makeTexture(descriptor: desc)
            texW = w
            texH = h
            lastSerial = -1
        }
        guard let tex = texture else { return }
        if session.frameSerial != lastSerial {
            tex.replace(region: MTLRegionMake2D(0, 0, w, h), mipmapLevel: 0, withBytes: pixels,
                        bytesPerRow: w * 4)
            lastSerial = session.frameSerial
        }
        guard let drawable = view.currentDrawable,
              let rpd = view.currentRenderPassDescriptor,
              let cmd = queue.makeCommandBuffer(),
              let enc = cmd.makeRenderCommandEncoder(descriptor: rpd) else { return }
        // 等比适配：按当前帧尺寸（session.frameWidth/frameHeight）在 drawable 内居中 letterbox；
        // 触摸坐标映射用同一公式（MetalRenderer.viewportRect），保证不同屏幕 / 安全区下无偏移
        let rect = MetalRenderer.viewportRect(in: view.drawableSize, frameAspect: Double(w) / Double(h), mode: displayMode, scale: displayScale, frameWidth: CGFloat(w))
        if rect.width > 0 && rect.height > 0 {
            enc.setViewport(MTLViewport(originX: Double(rect.minX), originY: Double(rect.minY),
                                        width: Double(rect.width), height: Double(rect.height),
                                        znear: 0, zfar: 1))
        }
        enc.setRenderPipelineState(pipeline)
        enc.setFragmentTexture(tex, index: 0)
        enc.setFragmentSamplerState(useSuperResolution ? linearSampler : nearestSampler, index: 0)
        enc.drawPrimitives(type: .triangleStrip, vertexStart: 0, vertexCount: 4)
        enc.endEncoding()
        cmd.present(drawable)
        cmd.commit()
    }
}
