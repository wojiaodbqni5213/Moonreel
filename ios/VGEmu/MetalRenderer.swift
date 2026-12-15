// VGEmu iOS — Metal 全屏纹理渲染（RGBA8 帧缓冲 → 纹理 → 等比 letterbox 全屏四边形）
import Metal
import MetalKit

final class MetalRenderer: NSObject, MTKViewDelegate {
    private let device: MTLDevice
    private let queue: MTLCommandQueue
    private var pipeline: MTLRenderPipelineState?
    private var texture: MTLTexture?
    private var texW = 0
    private var texH = 0
    private var lastSerial = -1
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

    private func setupPipeline() {
        guard let lib = device.makeDefaultLibrary(),
              let vfn = lib.makeFunction(name: "vg_vertex"),
              let ffn = lib.makeFunction(name: "vg_fragment") else {
            NSLog("VGEmu: Metal shader functions missing")
            return
        }
        let desc = MTLRenderPipelineDescriptor()
        desc.vertexFunction = vfn
        desc.fragmentFunction = ffn
        desc.colorAttachments[0].pixelFormat = .bgra8Unorm
        do {
            pipeline = try device.makeRenderPipelineState(descriptor: desc)
        } catch {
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
        // 等比适配：16:9 帧在 4:3 iPad 上上下留黑
        let dw = Double(view.drawableSize.width)
        let dh = Double(view.drawableSize.height)
        if dw > 0 && dh > 0 {
            let frameAspect = Double(w) / Double(h)
            var vw = dw
            var vh = dw / frameAspect
            if vh > dh {
                vh = dh
                vw = dh * frameAspect
            }
            let vx = (dw - vw) / 2.0
            let vy = (dh - vh) / 2.0
            enc.setViewport(MTLViewport(originX: vx, originY: vy, width: vw, height: vh, znear: 0, zfar: 1))
        }
        enc.setRenderPipelineState(pipeline)
        enc.setFragmentTexture(tex, index: 0)
        enc.drawPrimitives(type: .triangleStrip, vertexStart: 0, vertexCount: 4)
        enc.endEncoding()
        cmd.present(drawable)
        cmd.commit()
    }
}
