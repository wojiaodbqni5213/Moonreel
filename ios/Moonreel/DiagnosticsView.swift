// Moonreel iOS — 诊断与日志（全中文；只读本机日志与设置，导出/分享/清空由用户主动发起）
// 内容：App/构建信息 + 设备环境 + 引擎与渲染后端（Metal）+ 外置设置摘要 + 游玩统计摘要 +
//       最近启动/引擎面包屑 + 每游戏外置辅助记录 + VGLog 原文导出。
// 纯 SwiftUI / UIKit / Metal（iOS 16 API），新文件由 XcodeGen 的 sources: Moonreel 自动收录，无需改 project.yml。
import SwiftUI
import UIKit
import Metal

struct VGDiagnosticsSnapshot {
    let version: String
    let build: String
    let bundleID: String
    let system: String
    let model: String
    let launchCount: Int
    let logBytes: Int
    let logModified: Date?
    let breadcrumbs: [VGLogEntry]
    let previewLines: [String]
    let exportedURL: URL?
    let exportedAt: Date
    let assistLines: [String]
    let assistEvents: [VGLogEntry]
    let hasRotated: Bool
    let deviceLines: [String]
    let environmentLines: [String]
    let settingsLines: [String]
    let extraSettingKeys: [String]
    let statsLines: [String]
    let configLines: [String]

    static func load() -> VGDiagnosticsSnapshot {
        let entries = VGLog.recentEntries(limit: 240)
        let crumbs = VGLog.breadcrumbs(from: entries, limit: 14)
        let tail = VGLog.readTail(maxBytes: 120_000)
        let preview = Array(tail.split(separator: "\n", omittingEmptySubsequences: true)
            .map { String($0) }
            .suffix(80))
        let assistLines = VGPerGameAssist.overrideSummaryLines()
        let assistEvents = Array(entries.filter { entry in
            entry.message.hasPrefix("game.assist.set") || entry.message.hasPrefix("game.assist.apply") ||
                entry.message.hasPrefix("game.assist.clear") || entry.message.hasPrefix("game.assist.fontfile")
        }.suffix(8))
        let deviceLines = VGLog.deviceInfoLines()
        let environmentLines = VGDiagnosticsProbe.environmentLines(entries: entries)
        let settingsLines = VGDiagnosticsProbe.settingsLines()
        let extraSettingKeys = VGDiagnosticsProbe.extraSettingKeys()
        let statsLines = VGDiagnosticsProbe.statsLines()
        let configLines = VGDiagnosticsProbe.gameConfigLines()

        var extra: [String] = []
        extra.append("【外置设置摘要（全局，仅辅助；游戏内优先）】")
        extra.append(contentsOf: settingsLines)
        if !extraSettingKeys.isEmpty {
            extra.append("")
            extra.append("【其他外置设置键（如新增渲染滤镜 / 音频参数）】")
            extra.append(contentsOf: extraSettingKeys)
        }
        extra.append("")
        extra.append("【引擎与渲染后端】")
        extra.append(contentsOf: environmentLines)
        extra.append("")
        extra.append("【游玩统计】")
        extra.append(contentsOf: statsLines)
        extra.append("")
        extra.append("【每游戏外置辅助偏好】")
        extra.append(contentsOf: assistLines)
        extra.append("")
        extra.append("【每游戏外置配置只读诊断（vgemu_config.json + 启动前 env；由 CoreBridge 读取，不写游戏目录）】")
        extra.append(contentsOf: configLines)
        if !assistEvents.isEmpty {
            extra.append("")
            extra.append("【最近的每游戏辅助设置事件】")
            for entry in assistEvents {
                extra.append(entry.timeText + "  " + entry.message)
            }
        }
        let exported = VGLog.exportDiagnostics(extraLines: extra)

        let system = UIDevice.current.systemVersion
        let model = UIDevice.current.model
        return VGDiagnosticsSnapshot(version: VGLog.appVersion,
                                     build: VGLog.appBuild,
                                     bundleID: VGLog.appBundleID,
                                     system: system,
                                     model: model,
                                     launchCount: VGLog.launchCount,
                                     logBytes: VGLog.fileSizeBytes(),
                                     logModified: VGLog.modifiedDate(),
                                     breadcrumbs: crumbs,
                                     previewLines: preview,
                                     exportedURL: exported,
                                     exportedAt: Date(),
                                     assistLines: assistLines,
                                     assistEvents: assistEvents,
                                     hasRotated: VGLog.hasRotatedLog,
                                     deviceLines: deviceLines,
                                     environmentLines: environmentLines,
                                     settingsLines: settingsLines,
                                     extraSettingKeys: extraSettingKeys,
                                     statsLines: statsLines,
                                     configLines: configLines)
    }
}

/// 诊断数据采集：只读取日志条目、系统 API 与 AppSettings 的只读接口，不修改任何设置或文件
private enum VGDiagnosticsProbe {
    /// 从 "key=value key2=value2" 形式的日志中取出某个键的值
    static func field(_ message: String, key: String) -> String? {
        let prefix = key + "="
        for token in message.split(separator: " ") where token.hasPrefix(prefix) {
            return String(token.dropFirst(prefix.count))
        }
        return nil
    }

    static func environmentLines(entries: [VGLogEntry]) -> [String] {
        var lines: [String] = []

        // —— 渲染后端 / GPU ——
        if let device = MTLCreateSystemDefaultDevice() {
            lines.append("渲染后端：Metal（MTKView 呈现）")
            lines.append("GPU 设备：" + device.name + " · 统一内存：" + (device.hasUnifiedMemory ? "是" : "否"))
            let limit = device.recommendedMaxWorkingSetSize
            if limit > 0 {
                let mb = Double(limit) / (1024.0 * 1024.0)
                lines.append("GPU 建议工作集上限：" + String(format: "%.0f", mb) + " MB")
            }
        } else {
            lines.append("渲染后端：Metal 设备不可用（无法创建系统默认 GPU 设备）")
        }

        // —— Metal 管线状态（来自最近日志） ——
        let metalEvents = entries.filter { $0.message.hasPrefix("metal:") }
        if let ready = metalEvents.last(where: { $0.message.hasPrefix("metal: pipeline ready") }) {
            lines.append("Metal 渲染管线：就绪（" + ready.timeText + "）")
        } else if let failed = metalEvents.last(where: { $0.message.hasPrefix("metal: pipeline error") }) {
            lines.append("Metal 渲染管线：创建失败（" + failed.timeText + "）")
        } else if let missing = metalEvents.last(where: { $0.message.hasPrefix("metal: functions missing") }) {
            lines.append("Metal 渲染管线：着色器函数缺失（" + missing.timeText + "）")
        } else if let shader = metalEvents.last {
            let state = shader.message.contains("error") ? "编译失败" : "已编译"
            lines.append("Metal 着色器：" + state + "（" + shader.timeText + "）")
        } else {
            lines.append("Metal 渲染管线：尚无记录（进入游戏后在此显示）")
        }
        if let fsrReady = metalEvents.last(where: { $0.message.hasPrefix("metal: fsr1 pipelines ready") }) {
            lines.append("FSR1 超分管线：就绪（" + fsrReady.timeText + "）")
        } else if let fsrFallback = metalEvents.last(where: { $0.message.hasPrefix("metal: fsr1") }) {
            lines.append("FSR1 超分管线：不可用，回退双三次（" + fsrFallback.timeText + "）")
        }

        // —— 最近一次生效的渲染滤镜（MetalRenderer 写入 metal.filter: ...） ——
        if let filterLog = entries.last(where: { $0.message.hasPrefix("metal.filter:") }) {
            let detail = String(filterLog.message.dropFirst("metal.filter:".count)).trimmingCharacters(in: .whitespaces)
            lines.append("最近生效滤镜（" + filterLog.timeText + "）：" + detail)
        }

        // —— 性能摘要（可选：RenderMetrics 接入后写入 perf.summary） ——
        if let perf = entries.last(where: { $0.message.hasPrefix("perf.summary ") }) {
            let fps = field(perf.message, key: "fps") ?? "未知"
            let dropped = field(perf.message, key: "dropped") ?? "未知"
            let reuse = field(perf.message, key: "reuseHitPct") ?? "未知"
            let memory = field(perf.message, key: "memMB") ?? "未知"
            lines.append("最近性能摘要：" + fps + " 帧/秒 · 掉帧 " + dropped + " · 帧复用命中 " + reuse + "% · 内存 " + memory + " MB（" + perf.timeText + "）")
        }

        // —— 最近一次启动的游戏 / 首帧 / 刷新辅助 ——
        if let launch = entries.last(where: { $0.message.hasPrefix("game.launch ") }) {
            let engineID = field(launch.message, key: "engine") ?? ""
            let engineName = engineID.isEmpty ? "未知引擎" : LibraryItem.displayName(forEngine: engineID)
            let useCn = field(launch.message, key: "useCn")
            let modeText: String
            if useCn == "true" { modeText = "汉化补丁" } else if useCn == "false" { modeText = "原版资源" } else { modeText = "未知" }
            lines.append("最近启动：" + engineName + " · 启动模式 " + modeText + "（" + launch.timeText + "）")
        }
        if let first = entries.last(where: { $0.message.hasPrefix("game.firstframe ") }) {
            let size = field(first.message, key: "size") ?? "未知"
            lines.append("最近首帧画面：" + size + "（" + first.timeText + "）")
        }
        if let link = entries.last(where: { $0.message.contains("displaylink added") }) {
            let quality = field(link.message, key: "quality") ?? "未知"
            let fps = field(link.message, key: "fps") ?? "未知"
            lines.append("显示刷新辅助：画质 " + quality + " · 上限 " + fps + " 帧（" + link.timeText + "）")
        }
        let isFailure: (VGLogEntry) -> Bool = { entry in
            entry.message.hasPrefix("game.error ") || entry.message.hasPrefix("game.exit ") || entry.message.hasPrefix("game.start.fail ")
        }
        if let latestAny = entries.last(where: { $0.message.hasPrefix("game.") }), isFailure(latestAny) {
            lines.append("最近引擎事件：" + VGLog.markerLabel(for: latestAny.message) + "（" + latestAny.timeText + "）：" + String(latestAny.message.prefix(96)))
        }

        // —— 引擎 ——
        var seenEngines: [String] = []
        for entry in entries where entry.message.hasPrefix("game.launch ") {
            if let id = field(entry.message, key: "engine"), !id.isEmpty, !seenEngines.contains(id) {
                seenEngines.append(id)
            }
        }
        if !seenEngines.isEmpty {
            lines.append("日志中出现过的引擎：" + seenEngines.map { LibraryItem.displayName(forEngine: $0) }.joined(separator: "、"))
        }
        let allNames = LibraryItem.supportedEngineIDs.map { LibraryItem.displayName(forEngine: $0) }.joined(separator: "、")
        lines.append("已内置引擎（" + String(LibraryItem.supportedEngineIDs.count) + " 个）：" + allNames)
        return lines
    }

    static func settingsLines() -> [String] {
        var lines: [String] = []
        let quality = VGSettings.renderQuality
        let renderScale = Int((quality.renderScale * 100).rounded())
        lines.append("渲染画质：" + quality.title + " · 刷新上限 " + String(Int(quality.maxFramesPerSecond)) + " 帧 · 渲染比例 " + String(renderScale) + "%")
        let scale = VGSettings.displayScaleMode
        var scaleText = scale.title
        if scale == .custom {
            scaleText += "（" + String(Int(VGSettings.customScalePercent.rounded())) + "%）"
        }
        lines.append("画面缩放：" + scaleText)
        let filter = VGFilterSettings.load()
        let superRes = VGSettings.superResolution
        let resolved = filter.resolvedFilter(superResolution: superRes)
        var filterText = resolved.title
        if filter.scaleFilter == .auto { filterText += "（自动）" }
        lines.append("渲染滤镜：" + filterText + " · 超分辨率开关：" + (superRes ? "开" : "关"))
        var postParts: [String] = []
        if filter.sharpen > 0.001 { postParts.append("锐化 " + String(format: "%.0f", filter.sharpen) + "%") }
        if resolved == .fsr1 { postParts.append("FSR 锐度 " + String(format: "%.2f", filter.fsrSharpness / 100.0)) }
        if filter.scanline > 0.001 { postParts.append("扫描线 " + String(format: "%.0f", filter.scanline) + "%") }
        if filter.vignette > 0.001 { postParts.append("暗角 " + String(format: "%.0f", filter.vignette) + "%") }
        if abs(filter.gamma - 1.0) > 0.0005 { postParts.append("Gamma " + String(format: "%.2f", filter.gamma)) }
        if filter.dither { postParts.append("抖动 开") }
        lines.append("后处理：" + (postParts.isEmpty ? "全部关闭" : postParts.joined(separator: " · ")))
        // R9（F-04 / VideoOutput）：去色带 / xBRZ 倍率 / Anime4K 强度 / 原生视频硬解优先
        lines.append("去色带（Deband）：" + (filter.deband > 0.001 ? String(format: "%.0f%%", filter.deband) : "关闭")
            + " · xBRZ 倍率：" + String(filter.xbrzLevel) + "x"
            + " · Anime4K 强度：" + String(format: "%.0f%%", filter.animeStrength))
        if resolved.isNeural {
            // R11-18：神经超分动态降级守护实时状态（档位 / 正常·探测·回落原因 / 帧时预算）
            lines.append("神经超分保护：" + MetalNeuralGuard.shared.statusText())
        }
        lines.append("原生视频硬解优先：" + (VGVideoSettings.prefersNativePlayback ? "开" : "关"))
        let preset = VGSettings.fontPreset
        var fontText = preset.title
        if preset == .chinese { fontText += "（" + VGSettings.chineseFont + "）" }
        lines.append("字体方案：" + fontText + " · 字形平滑：" + VGSettings.glyphSmoothing.title)
        let volumeText = VGSettings.muted ? "已静音" : String(Int(VGSettings.volumePercent.rounded())) + "%"
        lines.append("总输出音量：" + volumeText + "（只衰减 / 静音，不放大）")
        if VGSettings.textAssistEnabled {
            lines.append("外置自动推进：开启 · 节奏 " + VGSettings.textSpeed.title)
        } else {
            lines.append("外置自动推进：关闭（跟随游戏）")
        }
        lines.append("新游戏默认启动：" + (VGSettings.defaultUseCn ? "汉化优先" : "原版（日文）"))
        lines.append("输入辅助：拖动按住左键 " + (VGSettings.dragHoldsLeft ? "开" : "关") + " · 长按触觉反馈 " + (VGSettings.hapticFeedback ? "开" : "关"))
        // R9：过场视频支持矩阵（静态探测能力，不执行解码）
        lines.append(contentsOf: VGVideoSupport.supportMatrixText().components(separatedBy: "\n"))
        return lines
    }

    /// vgemu.setting.* / vgemu.render.* 等前缀下、未被上面摘要覆盖的 UserDefaults 键（自动展示新增的滤镜/缩放/音频参数）
    static func extraSettingKeys() -> [String] {
        let known: Set<String> = [
            VGSettingsKey.volumePercent, VGSettingsKey.muted, VGSettingsKey.textAssistEnabled,
            VGSettingsKey.textSpeed, VGSettingsKey.defaultUseCn, VGSettingsKey.renderQuality,
            VGSettingsKey.displayScaleMode, VGSettingsKey.customScalePercent, VGSettingsKey.superResolution,
            VGSettingsKey.fontPreset, VGSettingsKey.chineseFont, VGSettingsKey.glyphSmoothing,
            VGSettingsKey.dragHoldsLeft, VGSettingsKey.hapticFeedback,
            VGSettingsKey.defaultEncoding, VGSettingsKey.defaultFontFile,
            VGSettingsKey.scaleFilter, VGSettingsKey.fsrSharpness, VGSettingsKey.sharpen,
            VGSettingsKey.scanline, VGSettingsKey.vignette, VGSettingsKey.gamma, VGSettingsKey.dither,
            VGSettingsKey.deband, VGSettingsKey.xbrzLevel, VGSettingsKey.animeStrength, VGSettingsKey.videoNativePlayback,
            VGSettingsKey.neuralDegradeMode
        ]
        let prefixes = ["vgemu.setting.", "vgemu.render.", "vgemu.metal.", "vgemu.audio.", "vgemu.video.", "vgemu.media.", "vgemu.filter."]
        let dict = UserDefaults.standard.dictionaryRepresentation()
        var out: [String] = []
        for key in dict.keys.sorted() where !known.contains(key) {
            guard prefixes.contains(where: { key.hasPrefix($0) }) else { continue }
            let value = dict[key]
            if let text = value as? String {
                out.append(key + " = " + text)
            } else if let number = value as? NSNumber {
                out.append(key + " = " + number.stringValue)
            } else if let data = value as? Data {
                out.append(key + " = <数据 " + String(data.count) + " 字节>")
            } else if let raw = value {
                out.append(key + " = " + String(describing: raw))
            }
        }
        return out
    }

    /// Documents/Library 下的游戏目录（与库扫描一致：跳过隐藏目录与旧版 import_ 临时目录，按名称排序）
    static func installedGameRoots() -> [URL] {
        let docs = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
        let library = docs.appendingPathComponent("Library", isDirectory: true)
        guard let items = try? FileManager.default.contentsOfDirectory(at: library, includingPropertiesForKeys: [.isDirectoryKey], options: [.skipsHiddenFiles]) else {
            return []
        }
        var roots: [URL] = []
        for item in items {
            let name = item.lastPathComponent
            if name.hasPrefix(".") || name.hasPrefix("import_") { continue }
            let values = try? item.resourceValues(forKeys: [.isDirectoryKey])
            if values?.isDirectory == true { roots.append(item) }
        }
        return roots.sorted { $0.lastPathComponent.localizedStandardCompare($1.lastPathComponent) == .orderedAscending }
    }

    static func installedGameCount() -> Int {
        return installedGameRoots().count
    }

    private static func infoBool(_ info: [String: Any], _ key: String) -> Bool {
        if let number = info[key] as? NSNumber { return number.boolValue }
        if let flag = info[key] as? Bool { return flag }
        return false
    }

    private static func infoText(_ info: [String: Any], _ key: String) -> String {
        if let text = info[key] as? String { return text }
        return ""
    }

    /// 缩短 Documents/ 前缀，便于在诊断页阅读
    private static func shortPath(_ path: String) -> String {
        if let range = path.range(of: "/Documents/") {
            return "Documents/" + String(path[range.upperBound...])
        }
        return path
    }

    /// 每游戏外置配置只读诊断（CoreBridge 的 VGInspectGameConfig：读取 vgemu_config.json 与当前 env 兜底，不写游戏目录）
    static func gameConfigLines(limit: Int = 12) -> [String] {
        let roots = installedGameRoots()
        if roots.isEmpty { return ["尚未导入游戏，暂无每游戏外置配置记录。"] }
        var lines: [String] = []
        for (index, dir) in roots.enumerated() {
            if index >= limit {
                lines.append("……另有 " + String(roots.count - limit) + " 个游戏未列出（诊断仅展示前 " + String(limit) + " 个目录）。")
                break
            }
            let info = VGInspectGameConfig(dir.path)
            let name = dir.lastPathComponent
            let present = infoBool(info, "present")
            let loaded = infoBool(info, "loaded")
            let valid = infoBool(info, "valid")
            let cfgError = infoText(info, "error")
            let encName = infoText(info, "encodingName")
            let encSource = infoText(info, "encodingSource")
            let fontSource = infoText(info, "fontSource")
            let fontPath = infoText(info, "fontPath")
            let fontResolved = infoBool(info, "fontResolved")
            let fontError = infoText(info, "fontError")
            let envEnc = infoText(info, "envEncoding")
            let envFont = infoText(info, "envFontFile")

            var head = name + "："
            if loaded {
                head += valid ? "vgemu_config.json 已加载且有效" : "vgemu_config.json 已加载但存在无效项"
            } else if present {
                head += "发现 vgemu_config.json 但加载失败"
            } else {
                head += "未提供 vgemu_config.json（按引擎默认 / 自动检测）"
            }
            if !cfgError.isEmpty { head += "；配置错误：" + cfgError }
            lines.append(head)

            let envEncText = (envEnc.isEmpty || envEnc == "none") ? "未设置" : envEnc
            let envFontText = (envFont.isEmpty || envFont == "none") ? "未设置" : shortPath(envFont)
            var encText = "编码：" + (encName.isEmpty ? "auto" : encName) + "（来源：" + (encSource.isEmpty ? "auto" : encSource) + "）"
            encText += "；当前进程 env 编码：" + envEncText
            if fontResolved, !fontPath.isEmpty {
                encText += "；字体文件：已解析 " + shortPath(fontPath) + "（来源：" + (fontSource.isEmpty ? "config" : fontSource) + "）"
            } else if !fontPath.isEmpty || !fontError.isEmpty {
                encText += "；字体文件：未解析" + (fontError.isEmpty ? "" : "（" + fontError + "）")
            } else {
                encText += "；字体文件：未配置"
            }
            encText += "；当前进程 env 字体：" + envFontText
            lines.append("    " + encText)

            let notes = (info["notes"] as? [String]) ?? []
            if !notes.isEmpty {
                lines.append("    配置备注：" + notes.prefix(3).joined(separator: "；"))
            }
        }
        return lines
    }

    static func statsLines() -> [String] {
        var lines: [String] = []
        lines.append("游戏库目录：" + String(installedGameCount()) + " 个")
        lines.append(contentsOf: VGPlayStats.summaryLines())
        return lines
    }
}

private enum VGDiagnosticsFormatter {
    static func bytes(_ value: Int) -> String {
        let kb = Double(value) / 1024.0
        if kb < 1024.0 {
            let text = String(format: "%.1f", kb)
            return text + " KB（" + String(value) + " 字节）"
        }
        let text = String(format: "%.2f", kb / 1024.0)
        return text + " MB（" + String(value) + " 字节）"
    }

    static func dateTime(_ date: Date?) -> String {
        guard let date else { return "暂无记录" }
        let formatter = DateFormatter()
        formatter.locale = Locale(identifier: "zh_CN")
        formatter.dateFormat = "yyyy-MM-dd HH:mm:ss"
        return formatter.string(from: date)
    }
}

struct DiagnosticsView: View {
    let showsDoneButton: Bool
    @Environment(\.dismiss) private var dismiss
    @State private var snapshot: VGDiagnosticsSnapshot?
    @State private var copied = false
    @State private var copiedSummary = false
    @State private var showClearConfirm = false

    init(showsDoneButton: Bool = false) {
        self.showsDoneButton = showsDoneButton
    }

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 16) {
                noticeCard
                if let current = snapshot {
                    appCard(current)
                    deviceCard(current)
                    environmentCard(current)
                    settingsCard(current)
                    statsCard(current)
                    exportCard(current)
                    breadcrumbCard(current)
                    assistCard(current)
                    configCard(current)
                    previewCard(current)
                } else {
                    ProgressView("正在读取日志…")
                        .frame(maxWidth: .infinity)
                        .padding(.vertical, 60)
                }
            }
            .padding(18)
        }
        .background(Color(red: 0.99, green: 0.96, blue: 0.91).ignoresSafeArea())
        .navigationTitle("诊断与日志")
        .navigationBarTitleDisplayMode(.inline)
        .modifier(DiagnosticsDoneToolbar(showsDoneButton: showsDoneButton, onDone: { dismiss() }))
        .onAppear { reload() }
        .confirmationDialog("清空全部日志？", isPresented: $showClearConfirm, titleVisibility: .visible) {
            Button("清空日志", role: .destructive) { clearLogs() }
            Button("取消", role: .cancel) {}
        } message: {
            Text("会同时删除 vgemu.log 与轮转备份 vgemu.log.1，不影响游戏库、存档与已有诊断报告文件。")
        }
    }

    // MARK: - 数据

    private func reload() {
        copied = false
        copiedSummary = false
        snapshot = VGDiagnosticsSnapshot.load()
    }

    private func copyLog(_ current: VGDiagnosticsSnapshot) {
        let text = current.previewLines.isEmpty
            ? "（暂无日志）"
            : current.previewLines.joined(separator: "\n")
        UIPasteboard.general.string = text
        copied = true
        let count = current.previewLines.count
        VGLog.write("diag.copy lines=" + String(count))
    }

    private func summaryText(_ current: VGDiagnosticsSnapshot) -> String {
        var lines: [String] = []
        lines.append("Moonreel iOS 诊断摘要")
        lines.append("应用版本：" + current.version + "（构建 " + current.build + "）· " + current.bundleID)
        lines.append("")
        lines.append("【设备与运行环境】")
        lines.append(contentsOf: current.deviceLines)
        lines.append("")
        lines.append("【引擎与渲染后端】")
        lines.append(contentsOf: current.environmentLines)
        lines.append("")
        lines.append("【外置设置摘要】")
        lines.append(contentsOf: current.settingsLines)
        if !current.extraSettingKeys.isEmpty {
            lines.append("")
            lines.append("【其他外置设置键】")
            lines.append(contentsOf: current.extraSettingKeys)
        }
        lines.append("")
        lines.append("【游玩统计】")
        lines.append(contentsOf: current.statsLines)
        lines.append("")
        lines.append("【每游戏外置辅助偏好】")
        lines.append(contentsOf: current.assistLines)
        lines.append("")
        lines.append("【每游戏外置配置只读诊断（vgemu_config.json + 启动前 env）】")
        lines.append(contentsOf: current.configLines)
        return lines.joined(separator: "\n")
    }

    private func copySummary(_ current: VGDiagnosticsSnapshot) {
        let text = summaryText(current)
        UIPasteboard.general.string = text
        copiedSummary = true
        let count = text.split(separator: "\n", omittingEmptySubsequences: true).count
        VGLog.write("diag.copy kind=summary lines=" + String(count))
    }

    private func clearLogs() {
        let ok = VGLog.clearAllLogs()
        VGLog.write("diag.clear ok=" + (ok ? "yes" : "no"))
        reload()
    }

    // MARK: - 卡片

    private var noticeCard: some View {
        HStack(alignment: .top, spacing: 10) {
            Image(systemName: "info.circle.fill").foregroundStyle(Color.orange)
            Text("诊断信息只保存在本机 Documents 目录；导出、分享与清空由你主动发起。日志仅含版本信息、启动步骤、引擎名、文件清单、外置设置与错误摘要，不含游戏素材。")
                .font(.footnote.weight(.semibold))
                .foregroundStyle(Color(red: 0.35, green: 0.24, blue: 0.18))
                .fixedSize(horizontal: false, vertical: true)
        }
        .padding(14)
        .frame(maxWidth: .infinity, alignment: .leading)
        .background(Color(red: 1.0, green: 0.92, blue: 0.82), in: RoundedRectangle(cornerRadius: 14))
        .accessibilityElement(children: .combine)
        .accessibilityLabel("提示：诊断信息只保存在本机，导出、分享与清空由你主动发起")
    }

    private func card<Content: View>(_ title: String, systemImage: String, @ViewBuilder content: () -> Content) -> some View {
        VStack(alignment: .leading, spacing: 10) {
            Label(title, systemImage: systemImage)
                .font(.headline)
                .foregroundStyle(Color(red: 0.42, green: 0.21, blue: 0.15))
            content()
        }
        .padding(14)
        .frame(maxWidth: .infinity, alignment: .leading)
        .background(Color.white.opacity(0.82), in: RoundedRectangle(cornerRadius: 16))
        .overlay(RoundedRectangle(cornerRadius: 16).stroke(Color.white.opacity(0.55), lineWidth: 1))
        .shadow(color: Color(red: 0.44, green: 0.22, blue: 0.14).opacity(0.08), radius: 8, y: 4)
    }

    private func appCard(_ current: VGDiagnosticsSnapshot) -> some View {
        card("应用与日志概况", systemImage: "iphone") {
            VStack(alignment: .leading, spacing: 8) {
                infoRow("应用版本", current.version + "（构建 " + current.build + "）")
                infoRow("应用标识", current.bundleID)
                infoRow("系统与设备", "iOS " + current.system + " · " + current.model + "（" + VGLog.deviceIdiomText + "）")
                infoRow("启动次数", "第 " + String(max(1, current.launchCount)) + " 次")
                infoRow("日志文件", "Documents/vgemu.log")
                infoRow("日志大小", VGDiagnosticsFormatter.bytes(current.logBytes))
                infoRow("最近写入", VGDiagnosticsFormatter.dateTime(current.logModified))
                if current.hasRotated {
                    Text("另有旧日志 vgemu.log.1（轮转备份，不包含在本次导出内）。")
                        .font(.caption2).foregroundStyle(.secondary)
                }
            }
        }
    }

    private func infoRow(_ title: String, _ value: String) -> some View {
        HStack(alignment: .firstTextBaseline, spacing: 10) {
            Text(title)
                .font(.caption)
                .foregroundStyle(.secondary)
                .frame(width: 76, alignment: .leading)
            Text(value)
                .font(.footnote.weight(.medium))
                .foregroundStyle(Color(red: 0.27, green: 0.17, blue: 0.12))
                .fixedSize(horizontal: false, vertical: true)
                .textSelection(.enabled)
            Spacer(minLength: 0)
        }
    }

    private func lineList(_ lines: [String]) -> some View {
        VStack(alignment: .leading, spacing: 6) {
            ForEach(lines.indices, id: \.self) { index in
                Text(lines[index])
                    .font(.footnote)
                    .foregroundStyle(Color(red: 0.27, green: 0.17, blue: 0.12))
                    .fixedSize(horizontal: false, vertical: true)
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .textSelection(.enabled)
            }
        }
    }

    private func deviceCard(_ current: VGDiagnosticsSnapshot) -> some View {
        card("设备与运行环境", systemImage: "cpu") {
            lineList(current.deviceLines)
        }
    }

    private func environmentCard(_ current: VGDiagnosticsSnapshot) -> some View {
        card("引擎与渲染后端", systemImage: "rectangle.on.rectangle.angled") {
            VStack(alignment: .leading, spacing: 8) {
                lineList(current.environmentLines)
                Text("渲染后端为 Metal（MTKView 呈现 + 核心软件帧纹理上传）；外置画面缩放、超分辨率与滤镜只作用于 App 渲染层，游戏内画质设置优先。")
                    .font(.caption2)
                    .foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            }
        }
    }

    private func settingsCard(_ current: VGDiagnosticsSnapshot) -> some View {
        card("外置设置摘要（仅辅助，游戏内优先）", systemImage: "slider.horizontal.3") {
            VStack(alignment: .leading, spacing: 8) {
                lineList(current.settingsLines)
                if !current.extraSettingKeys.isEmpty {
                    Divider()
                    Text("其他外置设置键（如新增滤镜 / 缩放 / 音频参数）")
                        .font(.caption.weight(.semibold))
                        .foregroundStyle(Color(red: 0.42, green: 0.21, blue: 0.15))
                    lineList(current.extraSettingKeys)
                }
                Text("以上为当前保存的外置全局设置；实际生效以进入游戏时写入的 app.launch.settings 与游戏内设置为准。")
                    .font(.caption2)
                    .foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            }
        }
    }

    private func statsCard(_ current: VGDiagnosticsSnapshot) -> some View {
        card("游玩统计摘要", systemImage: "chart.bar.fill") {
            lineList(current.statsLines)
        }
    }

    private func exportCard(_ current: VGDiagnosticsSnapshot) -> some View {
        card("导出诊断报告", systemImage: "square.and.arrow.up") {
            VStack(alignment: .leading, spacing: 10) {
                if let url = current.exportedURL {
                    ShareLink(item: url) {
                        Label("导出并分享诊断报告", systemImage: "square.and.arrow.up")
                            .font(.subheadline.weight(.semibold))
                            .foregroundStyle(.white)
                            .frame(maxWidth: .infinity, minHeight: 44)
                            .background(Color(red: 0.74, green: 0.34, blue: 0.25), in: RoundedRectangle(cornerRadius: 12))
                    }
                    .buttonStyle(.plain)
                    .accessibilityLabel("导出并分享诊断报告")
                    Text("已生成：" + url.lastPathComponent + "（" + VGDiagnosticsFormatter.dateTime(current.exportedAt) + "）")
                        .font(.caption2)
                        .foregroundStyle(.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                        .textSelection(.enabled)
                    Text("报告为纯文本（.txt），包含 App/构建信息、设备与运行环境、引擎与渲染后端、外置设置摘要、游玩统计摘要、每游戏外置辅助记录、启动面包屑和最近 VGLog 原文；分享面板里可存到「文件」、隔空投送或发给开发者。也可在「文件」App → 我的 iPhone/iPad → Moonreel → Diagnostics 找到，最多保留最近 6 份。")
                        .font(.caption)
                        .foregroundStyle(.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                } else {
                    Label("导出文件生成失败，请确认设备存储空间后重试。", systemImage: "exclamationmark.triangle.fill")
                        .font(.footnote)
                        .foregroundStyle(.orange)
                }
                Button {
                    copySummary(current)
                } label: {
                    Label(copiedSummary ? "摘要已复制" : "复制诊断摘要", systemImage: copiedSummary ? "checkmark.circle.fill" : "doc.on.clipboard")
                        .font(.footnote.weight(.semibold))
                        .frame(maxWidth: .infinity, minHeight: 44)
                        .background(Color(red: 0.98, green: 0.91, blue: 0.83), in: RoundedRectangle(cornerRadius: 12))
                }
                .buttonStyle(.plain)
                .foregroundStyle(Color(red: 0.52, green: 0.25, blue: 0.18))
                .accessibilityLabel("复制诊断摘要到剪贴板")
                HStack(spacing: 10) {
                    Button {
                        copyLog(current)
                    } label: {
                        Label(copied ? "已复制" : "复制日志", systemImage: copied ? "checkmark.circle.fill" : "doc.on.doc")
                            .font(.footnote.weight(.semibold))
                            .frame(maxWidth: .infinity, minHeight: 44)
                            .background(Color(red: 0.98, green: 0.91, blue: 0.83), in: RoundedRectangle(cornerRadius: 12))
                    }
                    .buttonStyle(.plain)
                    .foregroundStyle(Color(red: 0.52, green: 0.25, blue: 0.18))
                    .accessibilityLabel("复制最近日志到剪贴板")

                    Button {
                        reload()
                    } label: {
                        Label("刷新", systemImage: "arrow.clockwise")
                            .font(.footnote.weight(.semibold))
                            .frame(maxWidth: .infinity, minHeight: 44)
                            .background(Color(red: 0.98, green: 0.91, blue: 0.83), in: RoundedRectangle(cornerRadius: 12))
                    }
                    .buttonStyle(.plain)
                    .foregroundStyle(Color(red: 0.52, green: 0.25, blue: 0.18))
                    .accessibilityLabel("刷新日志并重新生成诊断报告")
                }
                Button(role: .destructive) {
                    showClearConfirm = true
                } label: {
                    Label("清空日志", systemImage: "trash")
                        .font(.footnote.weight(.semibold))
                        .frame(maxWidth: .infinity, minHeight: 44)
                        .background(Color.red.opacity(0.08), in: RoundedRectangle(cornerRadius: 12))
                }
                .buttonStyle(.plain)
                .foregroundStyle(Color.red.opacity(0.85))
                .accessibilityLabel("清空全部日志")
            }
        }
    }

    private func breadcrumbCard(_ current: VGDiagnosticsSnapshot) -> some View {
        card("最近启动与引擎", systemImage: "list.bullet.rectangle") {
            if current.breadcrumbs.isEmpty {
                Text("暂无启动面包屑；启动游戏后这里会显示版本、引擎、画面尺寸与错误记录。")
                    .font(.footnote)
                    .foregroundStyle(.secondary)
            } else {
                VStack(alignment: .leading, spacing: 10) {
                    ForEach(current.breadcrumbs) { entry in
                        HStack(alignment: .top, spacing: 8) {
                            Text(entry.timeText)
                                .font(.caption2.monospacedDigit())
                                .foregroundStyle(Color(red: 0.70, green: 0.33, blue: 0.24))
                                .frame(width: 58, alignment: .leading)
                            VStack(alignment: .leading, spacing: 3) {
                                Text(VGLog.markerLabel(for: entry.message))
                                    .font(.system(size: 9, weight: .semibold))
                                    .foregroundStyle(Color(red: 0.52, green: 0.25, blue: 0.18))
                                    .padding(.horizontal, 6)
                                    .padding(.vertical, 1)
                                    .background(Color(red: 0.98, green: 0.91, blue: 0.83), in: Capsule())
                                Text(entry.message)
                                    .font(.system(size: 11, design: .monospaced))
                                    .foregroundStyle(Color(red: 0.27, green: 0.17, blue: 0.12))
                                    .fixedSize(horizontal: false, vertical: true)
                                    .textSelection(.enabled)
                            }
                            Spacer(minLength: 0)
                        }
                    }
                }
                Text("按时间从旧到新显示最近 " + String(current.breadcrumbs.count) + " 条；完整日志见下方预览或导出的报告。")
                    .font(.caption2)
                    .foregroundStyle(.secondary)
            }
        }
    }

    private func assistCard(_ current: VGDiagnosticsSnapshot) -> some View {
        card("每游戏外置辅助（启动前兜底）", systemImage: "slider.horizontal.3") {
            VStack(alignment: .leading, spacing: 8) {
                lineList(current.assistLines)
                if !current.assistEvents.isEmpty {
                    Divider()
                    Text("最近的每游戏辅助设置事件")
                        .font(.caption.weight(.semibold))
                        .foregroundStyle(Color(red: 0.42, green: 0.21, blue: 0.15))
                    VStack(alignment: .leading, spacing: 5) {
                        ForEach(current.assistEvents) { entry in
                            HStack(alignment: .top, spacing: 8) {
                                Text(entry.timeText)
                                    .font(.caption2.monospacedDigit())
                                    .foregroundStyle(Color(red: 0.70, green: 0.33, blue: 0.24))
                                    .frame(width: 58, alignment: .leading)
                                Text(entry.message)
                                    .font(.system(size: 11, design: .monospaced))
                                    .foregroundStyle(Color(red: 0.27, green: 0.17, blue: 0.12))
                                    .fixedSize(horizontal: false, vertical: true)
                                    .textSelection(.enabled)
                                Spacer(minLength: 0)
                            }
                        }
                    }
                }
                Text("编码与字体文件在启动前经 VGEMU_TEXT_ENCODING / VGEMU_FONT_FILE 作为最低优先级兜底，字体方案作用于 iOS 字形回退；仅已接入该通道的核心引擎会消费（未接入时保留记录）。不会修改游戏文件，游戏内显式设置优先，实际见 game.assist.apply 日志。")
                    .font(.caption2)
                    .foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            }
        }
    }

    private func configCard(_ current: VGDiagnosticsSnapshot) -> some View {
        card("外置配置诊断（game_config，只读）", systemImage: "wrench.and.screwdriver") {
            VStack(alignment: .leading, spacing: 8) {
                lineList(current.configLines)
                Text("由 CoreBridge 只读检查每个游戏目录的 vgemu_config.json 与当前进程环境变量（不修改、不写入游戏目录）。启动前外置 env 仅在游戏运行期间存在，退出后显示「未设置」属正常；游戏内显式编码与字体优先，实际消费结果以进入游戏时的 game.assist.apply / vgemu.config 日志与游戏内表现为准。")
                    .font(.caption2)
                    .foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            }
        }
    }

    private func previewCard(_ current: VGDiagnosticsSnapshot) -> some View {
        card("日志预览", systemImage: "doc.text") {
            VStack(alignment: .leading, spacing: 8) {
                Text("最近 " + String(current.previewLines.count) + " 行；完整日志（有效上限 400 KB）见导出的诊断报告。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
                if current.previewLines.isEmpty {
                    Text("（暂无日志）")
                        .font(.footnote)
                        .foregroundStyle(.secondary)
                } else {
                    Text(current.previewLines.joined(separator: "\n"))
                        .font(.system(size: 10, design: .monospaced))
                        .foregroundStyle(Color(red: 0.25, green: 0.20, blue: 0.17))
                        .frame(maxWidth: .infinity, alignment: .leading)
                        .fixedSize(horizontal: false, vertical: true)
                        .textSelection(.enabled)
                }
            }
        }
    }
}

/// 作为独立 sheet 展示时在右上角提供「完成」；从设置页 NavigationLink 推入时用系统返回按钮。
private struct DiagnosticsDoneToolbar: ViewModifier {
    let showsDoneButton: Bool
    let onDone: () -> Void

    @ViewBuilder
    func body(content: Content) -> some View {
        if showsDoneButton {
            content.toolbar {
                ToolbarItem(placement: .navigationBarTrailing) {
                    Button("完成") { onDone() }
                        .accessibilityLabel("完成并关闭诊断与日志")
                }
            }
        } else {
            content
        }
    }
}
