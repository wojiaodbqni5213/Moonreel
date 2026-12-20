// VGEmu iOS — 诊断与日志（全中文；只读本机日志与设置，导出/分享由用户主动发起）
// 借鉴 Aether 诊断体验但保持轻量：App/构建信息 + 最近启动/引擎面包屑 + 每游戏外置偏好 + VGLog 原文导出。
// 纯 SwiftUI / UIKit（iOS 16 API），新文件由 XcodeGen 的 sources: VGEmu 自动收录，无需改 project.yml。
import SwiftUI
import UIKit

struct VGDiagnosticsSnapshot {
    let version: String
    let build: String
    let system: String
    let model: String
    let logBytes: Int
    let logModified: Date?
    let breadcrumbs: [VGLogEntry]
    let previewLines: [String]
    let exportedURL: URL?
    let assistLines: [String]
    let hasRotated: Bool

    static func load() -> VGDiagnosticsSnapshot {
        let entries = VGLog.recentEntries(limit: 240)
        let crumbs = VGLog.breadcrumbs(from: entries, limit: 14)
        let tail = VGLog.readTail(maxBytes: 120_000)
        let preview = Array(tail.split(separator: "\n", omittingEmptySubsequences: true)
            .map { String($0) }
            .suffix(80))
        let assistLines = VGPerGameAssist.overrideSummaryLines()

        var extra = assistLines
        let assistEvents = entries.filter { $0.message.hasPrefix("game.assist.set") }.suffix(6)
        if !assistEvents.isEmpty {
            extra.append("")
            extra.append("最近的每游戏辅助设置事件：")
            for entry in assistEvents {
                extra.append(entry.timeText + "  " + entry.message)
            }
        }
        let exported = VGLog.exportDiagnostics(extraLines: extra)

        let system = UIDevice.current.systemVersion
        let model = UIDevice.current.model
        return VGDiagnosticsSnapshot(version: VGLog.appVersion,
                                     build: VGLog.appBuild,
                                     system: system,
                                     model: model,
                                     logBytes: VGLog.fileSizeBytes(),
                                     logModified: VGLog.modifiedDate(),
                                     breadcrumbs: crumbs,
                                     previewLines: preview,
                                     exportedURL: exported,
                                     assistLines: assistLines,
                                     hasRotated: VGLog.hasRotatedLog)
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

    init(showsDoneButton: Bool = false) {
        self.showsDoneButton = showsDoneButton
    }

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 16) {
                noticeCard
                if let current = snapshot {
                    appCard(current)
                    exportCard(current)
                    breadcrumbCard(current)
                    assistCard(current)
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
    }

    // MARK: - 数据

    private func reload() {
        copied = false
        snapshot = VGDiagnosticsSnapshot.load()
    }

    private func copyLog(_ current: VGDiagnosticsSnapshot) {
        let text = current.previewLines.isEmpty
            ? "（暂无日志）"
            : current.previewLines.joined(separator: "\n")
        UIPasteboard.general.string = text
        copied = true
        let count = current.previewLines.count
        VGLog.write("diag.copy lines=\(count)")
    }

    // MARK: - 卡片

    private var noticeCard: some View {
        HStack(alignment: .top, spacing: 10) {
            Image(systemName: "info.circle.fill").foregroundStyle(Color.orange)
            Text("诊断信息只保存在本机 Documents 目录；导出与分享由你主动发起。日志仅含版本信息、启动步骤、引擎名、文件清单与错误摘要，不含游戏素材。")
                .font(.footnote.weight(.semibold))
                .foregroundStyle(Color(red: 0.35, green: 0.24, blue: 0.18))
        }
        .padding(14)
        .frame(maxWidth: .infinity, alignment: .leading)
        .background(Color(red: 1.0, green: 0.92, blue: 0.82), in: RoundedRectangle(cornerRadius: 14))
        .accessibilityElement(children: .combine)
        .accessibilityLabel("提示：诊断信息只保存在本机，导出与分享由你主动发起")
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
                infoRow("系统与设备", "iOS " + current.system + " · " + current.model)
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
                .textSelection(.enabled)
            Spacer(minLength: 0)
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
                    Text("已生成：" + url.lastPathComponent)
                        .font(.caption2)
                        .foregroundStyle(.secondary)
                        .textSelection(.enabled)
                    Text("报告为纯文本（.txt），包含 App/构建信息、启动与引擎面包屑、每游戏外置辅助记录和最近 VGLog 原文；分享面板里可存到「文件」、隔空投送或发给开发者。也可在「文件」App → 我的 iPhone/iPad → VGEmu → Diagnostics 找到，最多保留最近 6 份。")
                        .font(.caption)
                        .foregroundStyle(.secondary)
                } else {
                    Label("导出文件生成失败，请确认设备存储空间后重试。", systemImage: "exclamationmark.triangle.fill")
                        .font(.footnote)
                        .foregroundStyle(.orange)
                }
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
                VStack(alignment: .leading, spacing: 8) {
                    ForEach(current.breadcrumbs) { entry in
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
                Text("按时间从旧到新显示最近 " + String(current.breadcrumbs.count) + " 条；完整日志见下方预览或导出的报告。")
                    .font(.caption2)
                    .foregroundStyle(.secondary)
            }
        }
    }

    private func assistCard(_ current: VGDiagnosticsSnapshot) -> some View {
        card("每游戏外置辅助（启动前兜底）", systemImage: "slider.horizontal.3") {
            VStack(alignment: .leading, spacing: 6) {
                ForEach(current.assistLines.indices, id: \.self) { index in
                    Text(current.assistLines[index])
                        .font(.footnote)
                        .foregroundStyle(Color(red: 0.27, green: 0.17, blue: 0.12))
                        .fixedSize(horizontal: false, vertical: true)
                        .textSelection(.enabled)
                }
                Text("编码与字体文件在启动前经 VGEMU_TEXT_ENCODING / VGEMU_FONT_FILE 作为最低优先级兜底，字体方案作用于 iOS 字形回退；仅已接入该通道的核心引擎会消费（未接入时保留记录）。不会修改游戏文件，游戏内显式设置优先，实际见 game.assist.apply 日志。")
                    .font(.caption2)
                    .foregroundStyle(.secondary)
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
