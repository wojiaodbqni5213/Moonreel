// VGEmu iOS — 虚拟鼠标浮层（触摸屏没有鼠标：精确点工具栏、右键、滚轮，以及「按住→拖动→松开」的 flick 手势）
import SwiftUI

/// 触控板：手指拖动 → 相对移动游戏内指针（1280×720 坐标）
struct MouseTrackpad: View {
    let onMove: (CGFloat, CGFloat) -> Void
    @State private var last: CGSize = .zero

    var body: some View {
        ZStack {
            RoundedRectangle(cornerRadius: 12, style: .continuous)
                .fill(Color.white.opacity(0.10))
            RoundedRectangle(cornerRadius: 12, style: .continuous)
                .strokeBorder(Color.white.opacity(0.22), lineWidth: 1)
            VStack(spacing: 4) {
                Image(systemName: "cursorarrow.motionlines")
                    .font(.system(size: 20, weight: .semibold))
                    .foregroundStyle(.white.opacity(0.75))
                Text("拖动移动指针")
                    .font(.system(size: 11))
                    .foregroundStyle(.white.opacity(0.55))
            }
        }
        .frame(width: 150, height: 96)
        .contentShape(RoundedRectangle(cornerRadius: 12, style: .continuous))
        .gesture(
            DragGesture(minimumDistance: 0, coordinateSpace: .local)
                .onChanged { v in
                    let dx = v.translation.width - last.width
                    let dy = v.translation.height - last.height
                    last = v.translation
                    onMove(dx, dy)
                }
                .onEnded { _ in last = .zero }
        )
    }
}

/// 虚拟鼠标面板：触控板 + 左键/右键/按住 + 滚轮 + 功能键快捷按钮
struct VirtualMousePanel: View {
    @ObservedObject var controller: GameController
    /// 触控板每 pt 对应的脚本像素（1280×720 空间）
    private let moveScale: CGFloat = 2.4

    private func smallButton(_ title: String, active: Bool = false, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Text(title)
                .font(.system(size: 13, weight: .semibold))
                .foregroundStyle(.white)
                .padding(.horizontal, 12)
                .padding(.vertical, 8)
                .frame(minWidth: 44)
                .background(
                    RoundedRectangle(cornerRadius: 9, style: .continuous)
                        .fill(active ? Color.orange.opacity(0.85) : Color.white.opacity(0.16))
                )
        }
        .buttonStyle(.plain)
    }

    var body: some View {
        HStack(alignment: .center, spacing: 12) {
            MouseTrackpad { dx, dy in
                controller.moveVirtualPointer(dx: Double(dx * moveScale), dy: Double(dy * moveScale))
            }
            VStack(alignment: .leading, spacing: 8) {
                HStack(spacing: 8) {
                    smallButton("左键") { controller.leftClick() }
                    smallButton("右键") { controller.rightClick() }
                    smallButton(controller.holdLeft ? "松开" : "按住", active: controller.holdLeft) {
                        controller.setHoldLeft(!controller.holdLeft)
                    }
                    smallButton("滚轮▲") { controller.wheel(true) }
                    smallButton("滚轮▼") { controller.wheel(false) }
                }
                HStack(spacing: 8) {
                    Text("功能键")
                        .font(.system(size: 11))
                        .foregroundStyle(.white.opacity(0.5))
                    smallButton("设置F1") { controller.pressKey(1) }
                    smallButton("存档F2") { controller.pressKey(2) }
                    smallButton("读档F3") { controller.pressKey(3) }
                    smallButton("自动F6") { controller.pressKey(6) }
                    smallButton("快进F7") { controller.pressKey(7) }
                }
                Text(controller.holdLeft ? "左键按住中：在触控板上拖动（≥700ms 后拖 ≥64px）再点「松开」= flick 手势"
                                         : "点「按住」锁住左键，再在触控板上拖动并松开，可触发游戏的手势/拖拽")
                    .font(.system(size: 10))
                    .foregroundStyle(.white.opacity(0.5))
                    .lineLimit(1)
                    .minimumScaleFactor(0.7)
            }
        }
        .padding(10)
        .background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: 16, style: .continuous))
        .overlay(
            RoundedRectangle(cornerRadius: 16, style: .continuous)
                .strokeBorder(.white.opacity(0.15), lineWidth: 1)
        )
    }
}
