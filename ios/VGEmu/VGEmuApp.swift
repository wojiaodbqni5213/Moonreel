// VGEmu iOS — App 入口
import SwiftUI

@main
struct VGEmuApp: App {
    init() {
        // 启动面包屑：版本 / 构建号 / 系统 / 设备型号，写入 Documents/vgemu.log（诊断页可导出）
        VGLog.writeAppLaunch()
        // 第五轮之前只保存全局 lastPlayedRoot/lastPlayedAt：首次运行迁移为一条游玩统计历史
        VGPlayStats.migrateLegacyIfNeeded()
    }

    var body: some Scene {
        WindowGroup {
            LibraryView()
        }
    }
}
