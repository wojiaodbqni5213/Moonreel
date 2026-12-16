// VGEmu iOS — 游戏画面：CADisplayLink 驱动 core 步进 + Metal 渲染 + 触摸输入
import Combine
import MetalKit
import SwiftUI
import UIKit

final class GameController: NSObject, ObservableObject {
    let root: String
    let useCn: Bool
    var onExit: (() -> Void)?
    private var session: VGGameSession?
    private let audio = AudioOutput()
    private var displayLink: CADisplayLink?
    private var lastTime: CFTimeInterval = 0
    private var acc: Double = 0
    // 每步引擎固定混音 706 帧 @44100Hz（16.009ms），步进周期与之一致
    private let frameSec: Double = 706.0 / 44100.0
    private var renderer: MetalRenderer?
    private var ended = false
    private var tickCount = 0

    @Published var failed = false
    @Published var errorText = ""

    // 虚拟鼠标（触摸屏没有鼠标：精确操作工具栏、右键、滚轮与「按住→拖动→松开」flick 手势）
    @Published var mouseEnabled = false
    @Published var holdLeft = false
    private var virtualX: Int32 = 640
    private var virtualY: Int32 = 360

    init(root: String, useCn: Bool = true) {
        self.root = root
        self.useCn = useCn
        super.init()
    }

    func attach(view: MTKView) {
        VGLog.write("controller.attach")
        if renderer == nil {
            renderer = MetalRenderer(view: view)
        }
        renderer?.bind(view: view)
        renderer?.session = session
    }

    func start() {
        guard session == nil, !ended else { return }
        VGLog.write("controller.start root=\(root)")
        guard let s = VGGameSession(root: root, useCnPatch: useCn) else {
            VGLog.write("controller.start: session init failed")
            failed = true
            errorText = "无法创建游戏引擎（未识别的游戏目录？）"
            return
        }
        var err: NSString?
        VGLog.write("controller.start: calling startGame")
        let started = s.startGame(&err)
        VGLog.write("controller.start: startGame returned \(started) err=\((err as String?) ?? "")")
        guard started else {
            failed = true
            errorText = (err as String?) ?? "游戏启动失败"
            return
        }
        session = s
        renderer?.session = s
        audio.start(sampleRate: 44100)
        VGLog.write("controller.start: audio started")
        let link = CADisplayLink(target: self, selector: #selector(tick(_:)))
        link.preferredFrameRateRange = CAFrameRateRange(minimum: 60, maximum: 60, preferred: 60)
        link.add(to: .main, forMode: .common)
        displayLink = link
        lastTime = CACurrentMediaTime()
        VGLog.write("controller.start: displaylink added")
    }

    func stop() {
        if holdLeft {
            holdLeft = false
            session?.pressAction(0, down: false)
        }
        displayLink?.invalidate()
        displayLink = nil
        audio.stop()
        session = nil
    }

    @objc private func tick(_ link: CADisplayLink) {
        guard let s = session else { return }
        let now = CACurrentMediaTime()
        var dt = now - lastTime
        lastTime = now
        if dt > 0.25 { dt = 0.25 }
        acc += dt
        var ran = 0
        while acc >= frameSec && ran < 4 {
            acc -= frameSec
            ran += 1
            var rate: Int32 = 44100
            var ch: Int32 = 2
            if !s.stepFrame(&rate, channels: &ch) {
                VGLog.write("tick: stepFrame failed err=\(s.lastError)")
                failed = true
                errorText = s.lastError
                stop()
                return
            }
            if let pcm = s.audioPcm, s.audioSamples > 0 {
                audio.push(pcm: pcm.assumingMemoryBound(to: Int16.self), count: Int(s.audioSamples),
                           sampleRate: Int(rate), channels: Int(ch))
            }
            tickCount += 1
            if tickCount <= 5 || tickCount % 120 == 0 {
                VGLog.write("tick #\(tickCount) serial=\(s.frameSerial) size=\(s.frameWidth)x\(s.frameHeight) audio=\(s.audioSamples)")
            }
            if s.exited {
                VGLog.write("tick: engine exited -> back to library")
                ended = true
                stop()
                DispatchQueue.main.async { [weak self] in self?.onExit?() }
                return
            }
        }
        if ran > 0 {
            renderer?.requestDraw()
        }
    }

    // 输入（主线程）
    func setPointer(_ x: Int32, _ y: Int32) {
        session?.setPointerX(x, y: y)
    }

    func press(_ action: Int32, down: Bool) {
        session?.pressAction(action, down: down)
    }

    func pressKey(_ key: Int32) {
        session?.pressFunctionKey(key)
    }

    // 右键：key.cfg 绑定 action 1（取消/返回）与 action 6（手势/菜单）
    func rightClick() {
        guard let s = session else { return }
        s.pressAction(1, down: true)
        s.pressAction(6, down: true)
        s.pressAction(1, down: false)
        s.pressAction(6, down: false)
    }

    // ---- 虚拟鼠标（脚本坐标 1280×720）----
    func setVirtualPointer(_ x: Int32, _ y: Int32) {
        virtualX = max(0, min(1279, x))
        virtualY = max(0, min(719, y))
        session?.setPointerX(virtualX, y: virtualY)
    }

    func moveVirtualPointer(dx: Double, dy: Double) {
        setVirtualPointer(Int32(Double(virtualX) + dx), Int32(Double(virtualY) + dy))
    }

    func toggleMouse() {
        mouseEnabled.toggle()
        if mouseEnabled {
            setVirtualPointer(virtualX, virtualY)
        } else if holdLeft {
            setHoldLeft(false)
        }
    }

    func leftClick() {
        guard let s = session else { return }
        s.pressAction(0, down: true)
        s.pressAction(0, down: false)
    }

    /// 左键按住/松开（切换式）：按住后在触控板拖动再松开，可触发按住拖动类手势（flick 等）
    func setHoldLeft(_ on: Bool) {
        guard holdLeft != on else { return }
        holdLeft = on
        session?.pressAction(0, down: on)
    }

    func wheel(_ up: Bool) {
        guard let s = session else { return }
        let a: Int32 = up ? 2 : 3
        s.pressAction(a, down: true)
        s.pressAction(a, down: false)
    }
}

final class GameMTKView: MTKView {
    weak var controller: GameController?
    private var multiTouch = false
    private var trackingTouch = false
    private var startPoint: CGPoint = .zero
    private var moved = false
    private let dragThreshold: CGFloat = 14

    // 视图坐标 → 脚本坐标 1280×720（按 Metal 渲染的等比 letterbox 区域换算）
    private func scriptPoint(_ p: CGPoint) -> (Int32, Int32) {
        let dw = max(bounds.width, 1)
        let dh = max(bounds.height, 1)
        let frameAspect = 1280.0 / 720.0
        var vw = dw
        var vh = dw / frameAspect
        if vh > dh {
            vh = dh
            vw = dh * frameAspect
        }
        let vx = (dw - vw) / 2
        let vy = (dh - vh) / 2
        let nx = (p.x - vx) / vw
        let ny = (p.y - vy) / vh
        let sx = max(0.0, min(1.0, Double(nx))) * 1280.0
        let sy = max(0.0, min(1.0, Double(ny))) * 720.0
        return (Int32(sx), Int32(sy))
    }

    override func touchesBegan(_ touches: Set<UITouch>, with event: UIEvent?) {
        super.touchesBegan(touches, with: event)
        if let all = event?.allTouches, all.count >= 2 {
            // 双指触摸 = 右键（取消/菜单）
            multiTouch = true
            trackingTouch = false
            controller?.press(1, down: true)
            controller?.press(6, down: true)
            return
        }
        if let t = touches.first {
            let p = t.location(in: self)
            startPoint = p
            moved = false
            trackingTouch = true
            let (x, y) = scriptPoint(p)
            controller?.setPointer(x, y)
        }
    }

    override func touchesMoved(_ touches: Set<UITouch>, with event: UIEvent?) {
        super.touchesMoved(touches, with: event)
        if multiTouch || !trackingTouch { return }
        if let t = touches.first {
            let p = t.location(in: self)
            if !moved && hypot(p.x - startPoint.x, p.y - startPoint.y) > dragThreshold {
                moved = true
            }
            let (x, y) = scriptPoint(p)
            controller?.setPointer(x, y)
        }
    }

    override func touchesEnded(_ touches: Set<UITouch>, with event: UIEvent?) {
        super.touchesEnded(touches, with: event)
        finishTouches(touches, event: event)
    }

    override func touchesCancelled(_ touches: Set<UITouch>, with event: UIEvent?) {
        super.touchesCancelled(touches, with: event)
        finishTouches(touches, event: event)
    }

    private func finishTouches(_ touches: Set<UITouch>, event: UIEvent?) {
        if multiTouch {
            let remaining = event?.allTouches?.filter { $0.phase != .ended && $0.phase != .cancelled } ?? []
            if remaining.isEmpty {
                multiTouch = false
                controller?.press(1, down: false)
                controller?.press(6, down: false)
            }
            return
        }
        if trackingTouch {
            trackingTouch = false
            // 只有「点按」（位移小于阈值）才发送左键点击；拖动只移动指针，不触发游戏手势/点击，
            // 避免滑动时误触游戏的 flick 手势或触发返回
            if !moved, let t = touches.first {
                let (x, y) = scriptPoint(t.location(in: self))
                controller?.setPointer(x, y)
                controller?.press(0, down: true)
                controller?.press(0, down: false)
            }
        }
    }
}

struct MetalGameView: UIViewRepresentable {
    @ObservedObject var controller: GameController

    func makeUIView(context: Context) -> GameMTKView {
        let v = GameMTKView(frame: .zero, device: MTLCreateSystemDefaultDevice())
        v.controller = controller
        v.isMultipleTouchEnabled = true
        controller.attach(view: v)
        return v
    }

    func updateUIView(_ uiView: GameMTKView, context: Context) {
        uiView.controller = controller
    }
}

struct GameScreen: View {
    let game: LibraryItem
    let useCn: Bool
    @StateObject private var controller: GameController
    @Environment(\.dismiss) private var dismiss

    init(game: LibraryItem, useCn: Bool = true) {
        self.game = game
        self.useCn = useCn
        _controller = StateObject(wrappedValue: GameController(root: game.root, useCn: useCn))
    }

    var body: some View {
        ZStack(alignment: .bottomTrailing) {
            MetalGameView(controller: controller)
                .ignoresSafeArea()
            if controller.failed {
                VStack(spacing: 12) {
                    Text("启动失败")
                        .font(.title2)
                        .bold()
                    Text(controller.errorText)
                        .font(.footnote)
                        .multilineTextAlignment(.center)
                }
                .padding(24)
                .background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: 16))
                .padding()
                .frame(maxWidth: .infinity, maxHeight: .infinity)
            } else {
                Button {
                    controller.rightClick()
                } label: {
                    Image(systemName: "ellipsis.circle.fill")
                        .font(.system(size: 30))
                        .foregroundStyle(.white.opacity(0.5))
                }
                .padding(.trailing, 18)
                .padding(.bottom, 18)
            }
            if controller.mouseEnabled && !controller.failed {
                VirtualMousePanel(controller: controller)
                    .padding(.horizontal, 12)
                    .padding(.bottom, 10)
                    .frame(maxWidth: .infinity, alignment: .center)
                    .transition(.move(edge: .bottom).combined(with: .opacity))
            }
        }
        .overlay(alignment: .topTrailing) {
            if !controller.failed {
                Button {
                    withAnimation(.easeOut(duration: 0.18)) { controller.toggleMouse() }
                } label: {
                    Image(systemName: controller.mouseEnabled ? "cursorarrow.rays" : "cursorarrow")
                        .font(.system(size: 24))
                        .foregroundStyle(controller.mouseEnabled ? Color.orange : Color.white.opacity(0.5))
                }
                .padding(.trailing, 18)
                .padding(.top, 14)
            }
        }
        .overlay(alignment: .topLeading) {
            Button {
                VGLog.write("close button tapped")
                controller.stop()
                dismiss()
            } label: {
                Image(systemName: "xmark.circle.fill")
                    .font(.system(size: 26))
                    .foregroundStyle(.white.opacity(0.45))
            }
            .padding(.leading, 18)
            .padding(.top, 14)
        }
        .background(Color.black.ignoresSafeArea())
        .statusBarHidden(true)
        .persistentSystemOverlays(.hidden)
        .onAppear {
            controller.onExit = { dismiss() }
            controller.start()
        }
        .onDisappear { controller.stop() }
    }
}
