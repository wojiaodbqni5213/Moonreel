// Moonreel iOS — 输入控制辅助（R8-IOS-8）：硬件键盘映射、触控手感参数、虚拟指针光标浮层
// 仅辅助输入，不改变游戏内设置；全部主线程使用（UIKit 手势/按键回调与 SwiftUI 浮层）。
import CoreGraphics
import SwiftUI
import UIKit

/// 硬件键盘 / 外接手柄键盘（iPad、带键盘的 iPhone）按键 → 游戏输入动作
enum VGKeyAction: Equatable {
    case leftClick          // Enter / 空格：左键点按（推进对白）
    case rightClick         // Esc / Delete：右键点按（取消 / 菜单）
    case wheel(up: Bool)    // PageUp / Home = 上一页；PageDown / End = 下一页
    case pointer(dx: Double, dy: Double)   // 方向键：相对移动脚本指针（单位方向）
    case functionKey(Int32) // F1..F12 → core pressFunctionKey(1..12)
    case toggleMouse        // Tab：开 / 关虚拟鼠标面板
    case unhandled          // 未映射按键：交还系统处理
}

enum VGKeyboardMap {
    /// 纯映射，不做系统保留判断；GameMTKView 在调用前过滤 Command / Control 组合键
    static func action(for usage: UIKeyboardHIDUsage) -> VGKeyAction {
        switch usage {
        case .keyboardReturnOrEnter, .keyboardSpacebar:
            return .leftClick
        case .keyboardEscape, .keyboardDeleteOrBackspace:
            return .rightClick
        case .keyboardLeftArrow:
            return .pointer(dx: -1, dy: 0)
        case .keyboardRightArrow:
            return .pointer(dx: 1, dy: 0)
        case .keyboardUpArrow:
            return .pointer(dx: 0, dy: -1)
        case .keyboardDownArrow:
            return .pointer(dx: 0, dy: 1)
        case .keyboardPageUp, .keyboardHome:
            return .wheel(up: true)
        case .keyboardPageDown, .keyboardEnd:
            return .wheel(up: false)
        case .keyboardTab:
            return .toggleMouse
        case .keyboardF1: return .functionKey(1)
        case .keyboardF2: return .functionKey(2)
        case .keyboardF3: return .functionKey(3)
        case .keyboardF4: return .functionKey(4)
        case .keyboardF5: return .functionKey(5)
        case .keyboardF6: return .functionKey(6)
        case .keyboardF7: return .functionKey(7)
        case .keyboardF8: return .functionKey(8)
        case .keyboardF9: return .functionKey(9)
        case .keyboardF10: return .functionKey(10)
        case .keyboardF11: return .functionKey(11)
        case .keyboardF12: return .functionKey(12)
        default:
            return .unhandled
        }
    }

    /// 日志用 ASCII 名称
    static func logName(for usage: UIKeyboardHIDUsage) -> String {
        switch usage {
        case .keyboardReturnOrEnter: return "enter"
        case .keyboardSpacebar: return "space"
        case .keyboardEscape: return "esc"
        case .keyboardDeleteOrBackspace: return "delete"
        case .keyboardLeftArrow: return "left"
        case .keyboardRightArrow: return "right"
        case .keyboardUpArrow: return "up"
        case .keyboardDownArrow: return "down"
        case .keyboardPageUp: return "pageup"
        case .keyboardPageDown: return "pagedown"
        case .keyboardHome: return "home"
        case .keyboardEnd: return "end"
        case .keyboardTab: return "tab"
        case .keyboardF1: return "f1"
        case .keyboardF2: return "f2"
        case .keyboardF3: return "f3"
        case .keyboardF4: return "f4"
        case .keyboardF5: return "f5"
        case .keyboardF6: return "f6"
        case .keyboardF7: return "f7"
        case .keyboardF8: return "f8"
        case .keyboardF9: return "f9"
        case .keyboardF10: return "f10"
        case .keyboardF11: return "f11"
        case .keyboardF12: return "f12"
        default: return "other"
        }
    }
}

/// 触控手感参数（可选外置键；缺省值 = 原行为，不写游戏目录）
enum VGInputTuning {
    /// 触控板灵敏度倍率（0.6 / 1.0 / 1.6 / 2.4）；SettingsView 可选用同一键做 UI
    static let trackpadSensitivityKey = "vgemu.setting.input.trackpadSensitivity"
    static let sensitivityChoices: [Double] = [0.6, 1.0, 1.6, 2.4]

    static var trackpadSensitivity: Double {
        let v = UserDefaults.standard.double(forKey: trackpadSensitivityKey)
        if v <= 0 { return 1.0 }
        return min(3.0, max(0.25, v))
    }

    /// 循环切到下一档灵敏度
    static func nextSensitivity(after current: Double) -> Double {
        if let idx = sensitivityChoices.firstIndex(where: { abs($0 - current) < 0.01 }) {
            return sensitivityChoices[(idx + 1) % sensitivityChoices.count]
        }
        return 1.0
    }

    /// 触控板加速度曲线：慢拖更精细（0.6x），快拖更快跨屏（最高 2.2x）
    static func trackpadBoost(dx: CGFloat, dy: CGFloat) -> CGFloat {
        let speed = hypot(dx, dy)
        return min(2.2, max(0.6, 0.6 + speed * 0.06))
    }

    // 双指手势状态机参数（与 GameMTKView 共用）
    static let twoFingerMoveThreshold: CGFloat = 14      // 超过即判为滑动（pt）
    static let twoFingerNotch: CGFloat = 46              // 双指垂直滑动每 46pt 一格滚轮
    static let twoFingerHorizontalMin: CGFloat = 56      // 双指横向滑动触发一次右键的最小位移
    static let twoFingerHoldDelay: CFTimeInterval = 0.26 // 双指按住不动达到该时长 = 保持右键
    static let twoFingerTapMaxDuration: CFTimeInterval = 0.40  // 双指快速抬起 = 右键点按
    static let keyboardRepeatGuard: CFTimeInterval = 0.28      // Tab / F 键连发去抖
}

/// 虚拟鼠标光标浮层（仅 mouseEnabled 时显示；不拦截触摸：allowsHitTesting(false)）
struct VirtualCursorMark: View {
    var body: some View {
        ZStack {
            Circle()
                .fill(Color.orange.opacity(0.20))
                .frame(width: 30, height: 30)
            Circle()
                .strokeBorder(Color.orange.opacity(0.92), lineWidth: 1.5)
                .frame(width: 22, height: 22)
            Circle()
                .fill(Color.white)
                .frame(width: 5, height: 5)
        }
        .frame(width: 44, height: 44)
        .allowsHitTesting(false)
        .accessibilityHidden(true)
    }
}

/// 键盘快捷提示（仅在开启虚拟鼠标面板时展示，保持界面全中文）
enum VGKeyboardHint {
    static let title = "外接键盘：方向键移动指针（Shift 加速 / Option 精调），Enter/空格=左键，Esc=右键，PageUp/PageDown=滚轮，Tab=虚拟鼠标，F1~F12=功能键"
}
