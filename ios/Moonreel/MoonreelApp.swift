// Moonreel iOS — App 入口（应用壳）
// 职责：启动面包屑（版本/构建/系统/设备/启动次数/外置设置快照）、旧版统计迁移、前后台生命周期日志、
//       统一浅色外观（界面配色按暖色浅底设计，避免深色模式下系统控件与自定义颜色冲突）。
import SwiftUI
import UIKit

@main
struct MoonreelApp: App {
    @Environment(\.scenePhase) private var scenePhase
    @State private var lastLifecyclePhase: ScenePhase = .inactive

    init() {
        // 启动面包屑：版本 / 构建号 / 系统 / 设备型号 / 启动次数 + 外置设置快照，写入 Documents/vgemu.log（诊断页可查看与导出）
        VGLog.writeAppLaunch()
        // 第五轮之前只保存全局 lastPlayedRoot/lastPlayedAt：首次运行迁移为一条游玩统计历史
        VGPlayStats.migrateLegacyIfNeeded()
    }

    var body: some Scene {
        WindowGroup {
            LibraryView()
                .preferredColorScheme(.light)
                .onChange(of: scenePhase) { phase in
                    handleScenePhase(phase)
                }
        }
    }

    /// 只记录前后台切换（不记录 inactive，避免控制中心/通知栏导致日志刷屏）
    private func handleScenePhase(_ phase: ScenePhase) {
        switch phase {
        case .active:
            if lastLifecyclePhase == .background {
                VGLog.write("app.lifecycle event=foreground")
            }
        case .background:
            VGLog.write("app.lifecycle event=background")
        case .inactive:
            break
        @unknown default:
            break
        }
        lastLifecyclePhase = phase
    }
}
