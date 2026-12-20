// VGEmu iOS — App 入口
import SwiftUI

@main
struct VGEmuApp: App {
    init() {
        // 启动面包屑：版本 / 构建号 / 系统 / 设备型号，写入 Documents/vgemu.log（诊断页可导出）
        VGLog.writeAppLaunch()
    }

    var body: some Scene {
        WindowGroup {
            LibraryView()
        }
    }
}
