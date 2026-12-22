// Moonreel iOS — F-08 手柄映射模型（iOS GameController 框架，外置输入辅助，不修改游戏内设置）
// 连接的手柄按键 / 左摇杆映射为与触屏、虚拟鼠标相同的输入动作（左键 / 右键 / 滚轮 / 虚拟鼠标 / 截图 / 快捷存读档）。
import Combine
import Foundation
import GameController

/// 手柄物理按键（扩展手柄 + 十字键 + 摇杆按下；简版手柄只支持 A / X / 菜单 / 十字键）
enum VGPadButton: String, CaseIterable, Identifiable {
    case a, b, x, y
    case leftShoulder, rightShoulder, leftTrigger, rightTrigger
    case menu, options, leftThumb, rightThumb
    case dpadUp, dpadDown, dpadLeft, dpadRight

    var id: String { rawValue }

    var title: String {
        switch self {
        case .a: return "A 键（下）"
        case .b: return "B 键（右）"
        case .x: return "X 键（左）"
        case .y: return "Y 键（上）"
        case .leftShoulder: return "左肩键 L1 / LB"
        case .rightShoulder: return "右肩键 R1 / RB"
        case .leftTrigger: return "左扳机 L2 / LT"
        case .rightTrigger: return "右扳机 R2 / RT"
        case .menu: return "菜单键（≡ / Options）"
        case .options: return "视图键 / Back"
        case .leftThumb: return "左摇杆按下 L3"
        case .rightThumb: return "右摇杆按下 R3"
        case .dpadUp: return "十字键 上"
        case .dpadDown: return "十字键 下"
        case .dpadLeft: return "十字键 左"
        case .dpadRight: return "十字键 右"
        }
    }
}

/// 手柄动作（与 GameController 的现有输入通道一一对应）
enum VGPadAction: String, CaseIterable, Identifiable {
    case confirm
    case cancel
    case wheelUp
    case wheelDown
    case toggleMouse
    case holdLeft
    case screenshot
    case quickSave
    case quickLoad
    case none

    var id: String { rawValue }

    var title: String {
        switch self {
        case .confirm: return "左键点按（推进对白）"
        case .cancel: return "右键点按（取消 / 菜单）"
        case .wheelUp: return "滚轮上一页"
        case .wheelDown: return "滚轮下一页"
        case .toggleMouse: return "开 / 关虚拟鼠标"
        case .holdLeft: return "按住左键（按下保持、松开释放）"
        case .screenshot: return "保存当前画面到截图画廊"
        case .quickSave: return "快捷存档（发送设定的功能键）"
        case .quickLoad: return "快捷读档（发送设定的功能键）"
        case .none: return "不映射（忽略）"
        }
    }

    var detail: String {
        switch self {
        case .confirm: return "等效触屏点按 / 外接键盘 Enter：在指针位置按一次左键。"
        case .cancel: return "等效长按 / 双指 / 外接键盘 Esc：触发右键（取消、打开游戏菜单）。"
        case .wheelUp: return "等效 PageUp / 双指下滑：向上滚一格（上一页）。"
        case .wheelDown: return "等效 PageDown / 双指上滑：向下滚一格（下一页）。"
        case .toggleMouse: return "等效 Tab：显示 / 隐藏虚拟鼠标面板与光标。"
        case .holdLeft: return "按下时保持左键按住、松开时释放；适合按住拖动类操作。"
        case .screenshot: return "把当前核心帧存为 PNG 到 Documents/Screenshots/，可在「截图管理」分享。"
        case .quickSave: return "发送快捷存档功能键给核心（默认 F5）；仅对绑定该功能键的引擎/游戏生效。"
        case .quickLoad: return "发送快捷读档功能键给核心（默认 F9）；仅对绑定该功能键的引擎/游戏生效。"
        case .none: return "该按键不触发任何动作。"
        }
    }

    static let quickSaveDefaultKey = 5
    static let quickLoadDefaultKey = 9
}

/// 手柄与会话快捷键设置（UserDefaults 持久化；键前缀 vgemu.setting.pad. / vgemu.setting.tools.）
enum VGPadSettings {
    static let enabledKey = "vgemu.setting.pad.enabled"
    static let mapPrefix = "vgemu.setting.pad.map."
    static let stickSpeedKey = "vgemu.setting.pad.stickSpeed"
    static let deadzoneKey = "vgemu.setting.pad.deadzone"
    static let quickSaveKeyKey = "vgemu.setting.tools.quickSaveKey"
    static let quickLoadKeyKey = "vgemu.setting.tools.quickLoadKey"

    private static var defaults: UserDefaults { UserDefaults.standard }

    /// 默认开启：未连接手柄时无影响；连接后即可操作（可在设置页关闭）
    static var enabled: Bool {
        guard defaults.object(forKey: enabledKey) != nil else { return true }
        return defaults.bool(forKey: enabledKey)
    }

    static func setEnabled(_ on: Bool) {
        defaults.set(on, forKey: enabledKey)
        VGLog.write("input.gamepad.enabled value=\(on ? 1 : 0)")
    }

    static func defaultAction(for button: VGPadButton) -> VGPadAction {
        switch button {
        case .a: return .confirm
        case .b: return .cancel
        case .x: return .toggleMouse
        case .y: return .wheelDown
        case .leftShoulder: return .wheelUp
        case .rightShoulder: return .wheelDown
        case .leftTrigger: return .holdLeft
        case .rightTrigger: return .none
        case .menu: return .cancel
        case .options: return .none
        case .leftThumb: return .toggleMouse
        case .rightThumb: return .screenshot
        case .dpadUp, .dpadDown, .dpadLeft, .dpadRight: return .none
        }
    }

    static func action(for button: VGPadButton) -> VGPadAction {
        guard let raw = defaults.string(forKey: mapPrefix + button.rawValue) else { return defaultAction(for: button) }
        return VGPadAction(rawValue: raw) ?? defaultAction(for: button)
    }

    static func setAction(_ action: VGPadAction, for button: VGPadButton) {
        if action == defaultAction(for: button) {
            defaults.removeObject(forKey: mapPrefix + button.rawValue)
        } else {
            defaults.set(action.rawValue, forKey: mapPrefix + button.rawValue)
        }
        VGLog.write("input.gamepad.map button=\(button.rawValue) action=\(action.rawValue)")
    }

    static func resetMapping() {
        for button in VGPadButton.allCases { defaults.removeObject(forKey: mapPrefix + button.rawValue) }
        VGLog.write("input.gamepad.map.reset")
    }

    /// 左摇杆移动虚拟指针的速度倍率（0.2x ~ 2.0x，默认 0.6x；1.0x 约 1 秒横穿画面）
    static var stickSpeed: Double {
        guard defaults.object(forKey: stickSpeedKey) != nil else { return 0.6 }
        return min(2.0, max(0.2, defaults.double(forKey: stickSpeedKey)))
    }

    static func setStickSpeed(_ value: Double) {
        defaults.set(min(2.0, max(0.2, value)), forKey: stickSpeedKey)
    }

    /// 左摇杆死区（0.08 ~ 0.60，默认 0.25）
    static var deadzone: Double {
        guard defaults.object(forKey: deadzoneKey) != nil else { return 0.25 }
        return min(0.6, max(0.08, defaults.double(forKey: deadzoneKey)))
    }

    static func setDeadzone(_ value: Double) {
        defaults.set(min(0.6, max(0.08, value)), forKey: deadzoneKey)
    }

    static var quickSaveKey: Int {
        let v = defaults.integer(forKey: quickSaveKeyKey)
        return (v >= 1 && v <= 12) ? v : VGPadAction.quickSaveDefaultKey
    }

    static var quickLoadKey: Int {
        let v = defaults.integer(forKey: quickLoadKeyKey)
        return (v >= 1 && v <= 12) ? v : VGPadAction.quickLoadDefaultKey
    }

    static func setQuickSaveKey(_ value: Int) {
        let fixed = min(12, max(1, value))
        defaults.set(fixed, forKey: quickSaveKeyKey)
        VGLog.write("input.quick.key kind=save key=\(fixed)")
    }

    static func setQuickLoadKey(_ value: Int) {
        let fixed = min(12, max(1, value))
        defaults.set(fixed, forKey: quickLoadKeyKey)
        VGLog.write("input.quick.key kind=load key=\(fixed)")
    }

    /// 功能键 1..12 → 名称（F1..F12）
    static func functionKeyName(_ key: Int) -> String {
        switch key {
        case 1: return "F1"
        case 2: return "F2"
        case 3: return "F3"
        case 4: return "F4"
        case 5: return "F5"
        case 6: return "F6"
        case 7: return "F7"
        case 8: return "F8"
        case 9: return "F9"
        case 10: return "F10"
        case 11: return "F11"
        case 12: return "F12"
        default: return "F" + String(key)
        }
    }
}

/// 手柄中枢：监听 GCController 连接 / 断开，把手柄按键与左摇杆回调转发给当前游戏会话（GameController 挂 closure）。
/// 主线程使用（GameController 在 start / stop 中挂载与卸载）。
final class VGGamepadHub: ObservableObject {
    static let shared = VGGamepadHub()

    @Published private(set) var connectedNames: [String] = []

    var onAction: ((VGPadAction) -> Void)?
    var onPointer: ((Double, Double) -> Void)?
    var onHoldLeft: ((Bool) -> Void)?

    private var observers: [NSObjectProtocol] = []
    private var observing = false
    private var configured = Set<ObjectIdentifier>()
    private var holdLeftCount = 0
    private var loggedFirstInput = false

    private init() {}

    var isConnected: Bool { !connectedNames.isEmpty }

    /// 开始监听连接变化（设置页与游戏会话共用；可重复调用）
    func startObservingIfNeeded() {
        if observing { return }
        observing = true
        let center = NotificationCenter.default
        observers.append(center.addObserver(forName: .GCControllerDidConnect, object: nil, queue: .main) { [weak self] _ in
            self?.configureAll()
            self?.refreshNames()
        })
        observers.append(center.addObserver(forName: .GCControllerDidDisconnect, object: nil, queue: .main) { [weak self] _ in
            self?.configureAll()
            self?.refreshNames()
        })
    }

    /// 游戏会话开始时调用：监听连接、为已连接手柄安装回调
    func activate() {
        startObservingIfNeeded()
        configureAll()
        refreshNames()
    }

    /// 游戏会话结束时调用：释放回调与按住的左键
    func deactivate() {
        if holdLeftCount > 0 {
            holdLeftCount = 0
            onHoldLeft?(false)
        }
        onAction = nil
        onPointer = nil
        onHoldLeft = nil
    }

    func refreshNames() {
        let names = GCController.controllers().map { controller -> String in
            let vendor = controller.vendorName ?? ""
            return vendor.isEmpty ? "无线手柄" : vendor
        }
        if names != connectedNames { connectedNames = names }
    }

    func startDiscovery() {
        GCController.startWirelessControllerDiscovery(completionHandler: nil)
        VGLog.write("input.gamepad.discovery start")
    }

    func stopDiscovery() {
        GCController.stopWirelessControllerDiscovery()
    }

    private func configureAll() {
        let controllers = GCController.controllers()
        let live = Set(controllers.map { ObjectIdentifier($0) })
        configured = configured.intersection(live)
        for controller in controllers {
            let id = ObjectIdentifier(controller)
            if configured.contains(id) { continue }
            configured.insert(id)
            configure(controller)
        }
    }

    private func configure(_ controller: GCController) {
        controller.playerIndex = .index1
        if let pad = controller.extendedGamepad {
            pad.buttonA.pressedChangedHandler = { [weak self] _, _, pressed in self?.button(.a, pressed: pressed) }
            pad.buttonB.pressedChangedHandler = { [weak self] _, _, pressed in self?.button(.b, pressed: pressed) }
            pad.buttonX.pressedChangedHandler = { [weak self] _, _, pressed in self?.button(.x, pressed: pressed) }
            pad.buttonY.pressedChangedHandler = { [weak self] _, _, pressed in self?.button(.y, pressed: pressed) }
            pad.leftShoulder.pressedChangedHandler = { [weak self] _, _, pressed in self?.button(.leftShoulder, pressed: pressed) }
            pad.rightShoulder.pressedChangedHandler = { [weak self] _, _, pressed in self?.button(.rightShoulder, pressed: pressed) }
            pad.leftTrigger.pressedChangedHandler = { [weak self] _, _, pressed in self?.button(.leftTrigger, pressed: pressed) }
            pad.rightTrigger.pressedChangedHandler = { [weak self] _, _, pressed in self?.button(.rightTrigger, pressed: pressed) }
            pad.leftThumbstickButton?.pressedChangedHandler = { [weak self] _, _, pressed in self?.button(.leftThumb, pressed: pressed) }
            pad.rightThumbstickButton?.pressedChangedHandler = { [weak self] _, _, pressed in self?.button(.rightThumb, pressed: pressed) }
            pad.dpad.up.pressedChangedHandler = { [weak self] _, _, pressed in self?.button(.dpadUp, pressed: pressed) }
            pad.dpad.down.pressedChangedHandler = { [weak self] _, _, pressed in self?.button(.dpadDown, pressed: pressed) }
            pad.dpad.left.pressedChangedHandler = { [weak self] _, _, pressed in self?.button(.dpadLeft, pressed: pressed) }
            pad.dpad.right.pressedChangedHandler = { [weak self] _, _, pressed in self?.button(.dpadRight, pressed: pressed) }
            pad.buttonMenu.pressedChangedHandler = { [weak self] _, _, pressed in self?.button(.menu, pressed: pressed) }
            pad.buttonOptions?.pressedChangedHandler = { [weak self] _, _, pressed in self?.button(.options, pressed: pressed) }
            pad.leftThumbstick.valueChangedHandler = { [weak self] _, x, y in self?.stick(x: x, y: y) }
        } else if let pad = controller.microGamepad {
            pad.buttonA.pressedChangedHandler = { [weak self] _, _, pressed in self?.button(.a, pressed: pressed) }
            pad.buttonX.pressedChangedHandler = { [weak self] _, _, pressed in self?.button(.x, pressed: pressed) }
            pad.dpad.up.pressedChangedHandler = { [weak self] _, _, pressed in self?.button(.dpadUp, pressed: pressed) }
            pad.dpad.down.pressedChangedHandler = { [weak self] _, _, pressed in self?.button(.dpadDown, pressed: pressed) }
            pad.dpad.left.pressedChangedHandler = { [weak self] _, _, pressed in self?.button(.dpadLeft, pressed: pressed) }
            pad.dpad.right.pressedChangedHandler = { [weak self] _, _, pressed in self?.button(.dpadRight, pressed: pressed) }
            pad.buttonMenu.pressedChangedHandler = { [weak self] _, _, pressed in self?.button(.menu, pressed: pressed) }
        }
        let vendor = controller.vendorName ?? "unknown"
        let extendedFlag = controller.extendedGamepad != nil ? 1 : 0
        let microFlag = controller.microGamepad != nil ? 1 : 0
        VGLog.write("input.gamepad.configure vendor=\(vendor) extended=\(extendedFlag) micro=\(microFlag)")
    }

    private func button(_ button: VGPadButton, pressed: Bool) {
        guard VGPadSettings.enabled else { return }
        let action = VGPadSettings.action(for: button)
        if action == .none { return }
        if !loggedFirstInput {
            loggedFirstInput = true
            VGLog.write("input.gamepad first button=\(button.rawValue) action=\(action.rawValue)")
        }
        if action == .holdLeft {
            if pressed {
                holdLeftCount += 1
                if holdLeftCount == 1 { onHoldLeft?(true) }
            } else {
                holdLeftCount = max(0, holdLeftCount - 1)
                if holdLeftCount == 0 { onHoldLeft?(false) }
            }
            return
        }
        guard pressed else { return }
        onAction?(action)
    }

    private func stick(x: Float, y: Float) {
        guard VGPadSettings.enabled else { return }
        let dz = Float(VGPadSettings.deadzone)
        let mag = (x * x + y * y).squareRoot()
        if mag < dz || mag < 0.0001 { return }
        let clamped = min(mag, 1)
        let scaled = (clamped - dz) / max(1 - dz, 0.01)
        let factor = scaled / mag
        if !loggedFirstInput {
            loggedFirstInput = true
            VGLog.write("input.gamepad first control=leftStick")
        }
        onPointer?(Double(x * factor), Double(y * factor))
    }
}
