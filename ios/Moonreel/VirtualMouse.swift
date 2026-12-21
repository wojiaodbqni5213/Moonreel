// Moonreel iOS — 虚拟鼠标浮层（触摸屏没有鼠标：精确点工具栏、右键、滚轮，以及「按住→拖动→松开」的 flick 手势）
// 所有按钮点击区 ≥ 44×44pt；横屏 / 竖屏 / iPhone / iPad 自适应，由外层按安全区避让。
// R8-IOS-8：触控板加速度 + 灵敏度档位 + 轻点=左键 + 键盘快捷提示；光标位置由 GameScreen 的 VirtualCursorMark 显示。
import CoreGraphics
import SwiftUI

/// 触控板：手指拖动 → 相对移动游戏内指针（坐标范围按当前 frame 尺寸由 GameController 限制）；轻点 = 左键点按
struct MouseTrackpad: View {
    let onMove: (CGFloat, CGFloat) -> Void
    let onTap: () -> Void
    @State private var last: CGSize = .zero
    @State private var moved: CGFloat = 0

    var body: some View {
        ZStack {
            RoundedRectangle(cornerRadius: 12, style: .continuous)
                .fill(Color.white.opacity(0.10))
            RoundedRectangle(cornerRadius: 12, style: .continuous)
                .strokeBorder(Color.white.opacity(0.22), lineWidth: 1)
            VStack(spacing: 4) {
                Image(systemName: "cursorarrow.motionlines")
                    .font(.system(size: 18, weight: .semibold))
                    .foregroundStyle(.white.opacity(0.75))
                Text("拖动移动 · 轻点左键")
                    .font(.system(size: 11))
                    .foregroundStyle(.white.opacity(0.55))
                    .lineLimit(1)
                    .minimumScaleFactor(0.7)
            }
            .padding(.horizontal, 4)
        }
        .contentShape(RoundedRectangle(cornerRadius: 12, style: .continuous))
        .gesture(
            DragGesture(minimumDistance: 0, coordinateSpace: .local)
                .onChanged { v in
                    let dx = v.translation.width - last.width
                    let dy = v.translation.height - last.height
                    last = v.translation
                    moved = max(moved, hypot(v.translation.width, v.translation.height))
                    onMove(dx, dy)
                }
                .onEnded { v in
                    let total = hypot(v.translation.width, v.translation.height)
                    let wasTap = max(moved, total) <= 6
                    last = .zero
                    moved = 0
                    if wasTap { onTap() }
                }
        )
        .accessibilityElement(children: .ignore)
        .accessibilityLabel("虚拟触控板：拖动移动游戏内指针，轻点等于左键")
        .accessibilityHint("手指在触控板上拖动，相对移动游戏内指针；轻点触控板等于左键点按")
    }
}

/// 虚拟鼠标面板：触控板 + 左键/右键/按住 + 滚轮 + 灵敏度 + 功能键快捷按钮 + 外接键盘提示
struct VirtualMousePanel: View {
    @ObservedObject var controller: GameController
    /// 触控板每 pt 对应的脚本像素（基础值；再乘以加速度、灵敏度档位与画面分辨率比例）
    private let moveScale: CGFloat = 2.4
    @AppStorage(VGInputTuning.trackpadSensitivityKey) private var trackpadSensitivity: Double = 1.0

    private func smallButton(_ title: String, active: Bool = false, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Text(title)
                .font(.system(size: 12, weight: .semibold))
                .foregroundStyle(.white)
                .lineLimit(1)
                .minimumScaleFactor(0.75)
                .padding(.horizontal, 7)
                .frame(minWidth: 44, minHeight: 44)   // 点击区 ≥ 44×44pt
                .background(
                    RoundedRectangle(cornerRadius: 10, style: .continuous)
                        .fill(active ? Color.orange.opacity(0.85) : Color.white.opacity(0.16))
                )
                .contentShape(Rectangle())
        }
        .buttonStyle(.plain)
        .accessibilityLabel(title)
    }

    /// 灵敏度显示文案（全中文）
    private var sensitivityTitle: String {
        let s = trackpadSensitivity <= 0 ? 1.0 : trackpadSensitivity
        if s < 0.8 { return "手感·慢" }
        if s < 1.3 { return "手感·标准" }
        if s < 2.0 { return "手感·快" }
        return "手感·极快"
    }

    private func cycleSensitivity() {
        let current = trackpadSensitivity <= 0 ? 1.0 : trackpadSensitivity
        trackpadSensitivity = VGInputTuning.nextSensitivity(after: current)
    }

    private var trackpad: some View {
        MouseTrackpad(onMove: { dx, dy in
            // 加速度：慢拖精细、快拖跨屏；灵敏度档位（外置可选键）；画面越宽每 pt 对应像素越多（保持边缘可达）
            let boost = VGInputTuning.trackpadBoost(dx: dx, dy: dy)
            let widthFactor = max(0.75, min(2.0, CGFloat(controller.frameWidth) / 1280.0))
            let gain = moveScale * boost * CGFloat(trackpadSensitivity <= 0 ? 1.0 : trackpadSensitivity) * widthFactor
            controller.moveVirtualPointer(dx: Double(dx * gain), dy: Double(dy * gain))
        }, onTap: {
            controller.leftClick()
        })
    }

    private var controls: some View {
        VStack(alignment: .leading, spacing: 4) {
            HStack(spacing: 4) {
                smallButton("左键") { controller.leftClick() }
                smallButton("右键") { controller.rightClick() }
                smallButton(controller.holdLeft ? "松开" : "按住", active: controller.holdLeft) {
                    controller.setHoldLeft(!controller.holdLeft)
                }
                smallButton("滚轮▲") { controller.wheel(true) }
                smallButton("滚轮▼") { controller.wheel(false) }
                smallButton(sensitivityTitle) { cycleSensitivity() }
            }
            HStack(spacing: 4) {
                Text("功能键")
                    .font(.system(size: 10))
                    .foregroundStyle(.white.opacity(0.55))
                    .fixedSize()
                smallButton("设置F1") { controller.pressKey(1) }
                smallButton("存档F2") { controller.pressKey(2) }
                smallButton("读档F3") { controller.pressKey(3) }
                smallButton("自动F6") { controller.pressKey(6) }
                smallButton("快进F7") { controller.pressKey(7) }
            }
            Text(controller.holdLeft
                 ? "左键按住中：在触控板上拖动（≥700ms 后拖 ≥64px）再点「松开」= 甩动手势"
                 : "点「按住」锁住左键，再在触控板上拖动并松开，可触发游戏的手势/拖拽")
                .font(.system(size: 10))
                .foregroundStyle(.white.opacity(0.55))
                .lineLimit(1)
                .minimumScaleFactor(0.6)
            Text(VGKeyboardHint.title)
                .font(.system(size: 10))
                .foregroundStyle(.white.opacity(0.45))
                .lineLimit(2)
                .minimumScaleFactor(0.6)
                .fixedSize(horizontal: false, vertical: true)
        }
    }

    var body: some View {
        // 宽屏（iPad / iPhone 横屏）→ 横向布局；窄屏（iPhone 竖屏）→ 上下布局
        ViewThatFits(in: .horizontal) {
            regularLayout
            compactLayout
        }
        .padding(8)
        .background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: 16, style: .continuous))
        .overlay(
            RoundedRectangle(cornerRadius: 16, style: .continuous)
                .strokeBorder(.white.opacity(0.15), lineWidth: 1)
        )
    }

    private var regularLayout: some View {
        HStack(alignment: .center, spacing: 10) {
            trackpad.frame(width: 150, height: 96)
            controls
        }
    }

    private var compactLayout: some View {
        VStack(spacing: 6) {
            trackpad.frame(width: 150, height: 64)
            controls
        }
    }
}
