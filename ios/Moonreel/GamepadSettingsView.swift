// Moonreel iOS — F-08 手柄映射设置 + 快捷存读档设置入口（外置输入辅助；不修改游戏内按键设置）
// 手柄：GameController 框架（MFi / Xbox / PS 等蓝牙或有线手柄）；快捷存读档：经核心功能键通道发送 F1~F12。
import SwiftUI

struct GamepadSettingsView: View {
    @StateObject private var hub = VGGamepadHub.shared
    @State private var enabled = VGPadSettings.enabled
    @State private var stickSpeed = VGPadSettings.stickSpeed
    @State private var deadzone = VGPadSettings.deadzone
    @State private var mapping: [VGPadButton: VGPadAction] = GamepadSettingsView.loadMapping()
    @State private var quickSaveKey = VGPadSettings.quickSaveKey
    @State private var quickLoadKey = VGPadSettings.quickLoadKey
    @State private var notice: String?

    private static func loadMapping() -> [VGPadButton: VGPadAction] {
        var out: [VGPadButton: VGPadAction] = [:]
        for button in VGPadButton.allCases {
            out[button] = VGPadSettings.action(for: button)
        }
        return out
    }

    var body: some View {
        Form {
            statusSection
            mappingSection
            stickSection
            quickSection
            actionHelpSection
        }
        .tint(VGToolPalette.accent)
        .navigationTitle("手柄与快捷存读档")
        .navigationBarTitleDisplayMode(.inline)
        .onAppear {
            hub.activate()
            reload()
        }
        .onDisappear {
            hub.stopDiscovery()
        }
    }

    // MARK: - 状态

    private var statusSection: some View {
        Section {
            HStack(alignment: .top, spacing: 10) {
                Image(systemName: hub.isConnected ? "gamecontroller.fill" : "gamecontroller")
                    .foregroundStyle(hub.isConnected ? VGToolPalette.accent : .secondary)
                VStack(alignment: .leading, spacing: 3) {
                    if hub.isConnected {
                        Text("已连接 " + String(hub.connectedNames.count) + " 个手柄")
                            .font(.footnote.weight(.semibold))
                            .foregroundStyle(VGToolPalette.ink)
                        Text(hub.connectedNames.joined(separator: "、"))
                            .font(.caption)
                            .foregroundStyle(.secondary)
                            .fixedSize(horizontal: false, vertical: true)
                    } else {
                        Text("尚未检测到手柄")
                            .font(.footnote.weight(.semibold))
                            .foregroundStyle(VGToolPalette.ink)
                        Text("请在系统「设置 → 蓝牙」配对支持 MFi / Xbox / PlayStation 布局的手柄，或点下方按钮搜索无线手柄。")
                            .font(.caption)
                            .foregroundStyle(.secondary)
                            .fixedSize(horizontal: false, vertical: true)
                    }
                }
                Spacer(minLength: 0)
            }
            .padding(10)
            .frame(maxWidth: .infinity, alignment: .leading)
            .background(VGToolPalette.warm, in: RoundedRectangle(cornerRadius: 12))

            HStack(spacing: 10) {
                Button {
                    hub.refreshNames()
                    notice = hub.isConnected ? "已刷新：检测到 " + String(hub.connectedNames.count) + " 个手柄" : "已刷新：仍未检测到手柄"
                } label: {
                    Label("刷新状态", systemImage: "arrow.clockwise")
                        .font(.footnote.weight(.semibold))
                        .frame(minHeight: 40)
                }
                .buttonStyle(.bordered)
                .accessibilityLabel("刷新手柄连接状态")

                Button {
                    hub.startDiscovery()
                    notice = "正在搜索无线手柄（蓝牙）；配对期间请保持本页打开"
                } label: {
                    Label("搜索无线手柄", systemImage: "antenna.radiowaves.left.and.right")
                        .font(.footnote.weight(.semibold))
                        .frame(minHeight: 40)
                }
                .buttonStyle(.bordered)
                .accessibilityLabel("搜索无线手柄")
            }
            .frame(minHeight: 44)

            Toggle("启用手柄映射", isOn: Binding(get: { enabled }, set: { on in
                enabled = on
                VGPadSettings.setEnabled(on)
                notice = on ? "已开启手柄映射：进入游戏后用手柄按键操作" : "已关闭手柄映射：手柄按键不再触发任何动作"
            }))
            .accessibilityLabel("启用手柄映射")

            if let notice {
                Text(notice)
                    .font(.caption)
                    .foregroundStyle(VGToolPalette.accentDeep)
                    .fixedSize(horizontal: false, vertical: true)
            }
        } header: {
            Text("手柄状态")
        } footer: {
            Text("手柄映射是外置输入辅助：把实体手柄的按键与左摇杆翻译成与触屏 / 虚拟鼠标相同的输入动作，不修改游戏内按键设置，也不会让游戏误以为有键盘鼠标。未连接手柄时没有任何影响。")
        }
    }

    // MARK: - 按键映射

    private var mappingSection: some View {
        Section {
            if !enabled {
                Text("手柄映射已关闭；打开上方「启用手柄映射」后下方映射才会生效。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }
            ForEach(VGPadButton.allCases) { button in
                Picker(button.title, selection: Binding(get: { mapping[button] ?? .none }, set: { value in
                    mapping[button] = value
                    VGPadSettings.setAction(value, for: button)
                })) {
                    ForEach(VGPadAction.allCases) { action in
                        Text(action.title).tag(action)
                    }
                }
                .pickerStyle(.menu)
                .frame(minHeight: 36)
                .accessibilityLabel("手柄按键 " + button.title + " 的映射动作")
            }
            Button(role: .destructive) {
                VGPadSettings.resetMapping()
                mapping = Self.loadMapping()
                notice = "已恢复默认手柄映射"
            } label: {
                Label("恢复默认映射", systemImage: "arrow.counterclockwise")
                    .font(.footnote.weight(.semibold))
                    .frame(minHeight: 40)
            }
            .buttonStyle(.bordered)
        } header: {
            Text("按键映射")
        } footer: {
            Text("默认：A = 左键点按，B / 菜单键 = 右键取消，X = 虚拟鼠标，Y / 右肩键 = 滚轮下一页，左肩键 = 滚轮上一页，左扳机 = 按住左键，左摇杆按下 = 虚拟鼠标，右摇杆按下 = 截图。可随时在本页修改，或点「恢复默认映射」还原。")
        }
    }

    // MARK: - 左摇杆

    private var stickSection: some View {
        Section {
            VStack(alignment: .leading, spacing: 4) {
                HStack {
                    Text("指针移动速度")
                    Spacer()
                    Text(String(format: "%.1f", stickSpeed) + "x")
                        .monospacedDigit()
                        .foregroundStyle(.secondary)
                }
                Slider(value: Binding(get: { stickSpeed }, set: { value in
                    let fixed = (min(2.0, max(0.2, value)) * 10).rounded() / 10
                    stickSpeed = fixed
                    VGPadSettings.setStickSpeed(fixed)
                }), in: 0.2...2.0, step: 0.1)
                .accessibilityLabel("左摇杆指针移动速度")
            }
            VStack(alignment: .leading, spacing: 4) {
                HStack {
                    Text("摇杆死区")
                    Spacer()
                    Text(String(Int((deadzone * 100).rounded())) + "%")
                        .monospacedDigit()
                        .foregroundStyle(.secondary)
                }
                Slider(value: Binding(get: { deadzone }, set: { value in
                    let fixed = (min(0.6, max(0.08, value)) * 100).rounded() / 100
                    deadzone = fixed
                    VGPadSettings.setDeadzone(fixed)
                }), in: 0.08...0.60, step: 0.02)
                .accessibilityLabel("左摇杆死区")
            }
            Text("左摇杆推动时移动虚拟鼠标指针（会自动打开虚拟鼠标面板并显示光标）；死区越大越不容易误动，速度 1.0x 约 1 秒横穿画面。")
                .font(.footnote)
                .foregroundStyle(.secondary)
                .fixedSize(horizontal: false, vertical: true)
        } header: {
            Text("左摇杆")
        }
    }

    // MARK: - 快捷存读档

    private var quickSection: some View {
        Section {
            Picker("快捷存档功能键", selection: Binding(get: { quickSaveKey }, set: { value in
                quickSaveKey = value
                VGPadSettings.setQuickSaveKey(value)
            })) {
                ForEach(1...12, id: \.self) { key in
                    Text(VGPadSettings.functionKeyName(key)).tag(key)
                }
            }
            .pickerStyle(.menu)
            .frame(minHeight: 36)
            .accessibilityLabel("快捷存档功能键")

            Picker("快捷读档功能键", selection: Binding(get: { quickLoadKey }, set: { value in
                quickLoadKey = value
                VGPadSettings.setQuickLoadKey(value)
            })) {
                ForEach(1...12, id: \.self) { key in
                    Text(VGPadSettings.functionKeyName(key)).tag(key)
                }
            }
            .pickerStyle(.menu)
            .frame(minHeight: 36)
            .accessibilityLabel("快捷读档功能键")

            Text("当前：快捷存档 = " + VGPadSettings.functionKeyName(quickSaveKey) + " · 快捷读档 = " + VGPadSettings.functionKeyName(quickLoadKey))
                .font(.caption)
                .foregroundStyle(VGToolPalette.accentDeep)
        } header: {
            Text("快捷存读档")
        } footer: {
            Text("Moonreel 没有跨引擎的通用存读档接口，所以快捷存读档走与外接键盘相同的「功能键」通道：把手柄按键映射为「快捷存档 / 快捷读档」后，按下时会向核心发送上面选定的功能键（默认 " + VGPadSettings.functionKeyName(VGPadAction.quickSaveDefaultKey) + " / " + VGPadSettings.functionKeyName(VGPadAction.quickLoadDefaultKey) + "，等效外接键盘按 F5 / F9）。只有在该引擎/游戏自身把该功能键绑定为存读档时才会生效；未绑定时游戏不会响应。最稳妥的存读档方式仍是在游戏内菜单里存档，或使用「设置 → 存档管理」备份/恢复存档集。")
        }
    }

    // MARK: - 动作说明

    private var actionHelpSection: some View {
        Section {
            ForEach(VGPadAction.allCases) { action in
                if action != .none {
                    VStack(alignment: .leading, spacing: 2) {
                        Text(action.title)
                            .font(.caption.weight(.semibold))
                            .foregroundStyle(VGToolPalette.ink)
                        Text(action.detail)
                            .font(.caption2)
                            .foregroundStyle(.secondary)
                            .fixedSize(horizontal: false, vertical: true)
                    }
                    .padding(.vertical, 2)
                }
            }
        } header: {
            Text("动作说明")
        } footer: {
            Text("所有手柄动作与触屏手势、虚拟鼠标、外接键盘完全等价；手柄输入只影响 Moonreel 的输入翻译层，不写入游戏目录或存档。")
        }
    }

    private func reload() {
        enabled = VGPadSettings.enabled
        stickSpeed = VGPadSettings.stickSpeed
        deadzone = VGPadSettings.deadzone
        mapping = Self.loadMapping()
        quickSaveKey = VGPadSettings.quickSaveKey
        quickLoadKey = VGPadSettings.quickLoadKey
    }
}
