// Moonreel iOS — 汉化补丁发现 / 管理（发现复用 PatchInventory.scan；管理清单存本机，R11-19 起导出给 core 消费）
// 发现 = 只读扫描游戏目录里的汉化/字体/修正/升级补丁与覆盖文件；管理 = 本机记录「启用标记 + 顺序」。
// R11-19：清单导出为 Documents/PatchPlans/<gameKey>.json，启动前通过 VGEMU_PATCH_PLAN 交给核心；
// 核心当前只有 KrkrEngine 消费（禁用不挂载；重排后按本页顺序定覆盖优先级），其余引擎/松散文件仍按默认规则加载。
import Foundation
import SwiftUI

// MARK: - 模型与存储

struct VGPatchOverride: Codable, Hashable {
    var path: String
    var enabled: Bool
    var order: Int
    var note: String
}

struct VGPatchPlan: Codable {
    var root: String
    var updatedAt: Double
    var entries: [VGPatchOverride]
    var reordered: Bool?      // 可选：旧（R10）记录无此字段 → false；true 表示玩家调整过顺序
}

struct VGPatchManagedEntry: Identifiable, Hashable {
    let path: String
    let name: String
    let kind: String
    let priority: Int
    let discovered: Bool
    var enabled: Bool
    var order: Int
    var note: String

    var id: String { path }
}

enum VGPatchManager {
    static let prefix = "vgemu.patch.manager."
    static let envKey = "VGEMU_PATCH_PLAN"
    static let corePlanVersion = 1
    static let honestyNote = "本页只管理 Moonreel 自己的补丁清单（启用标记与顺序）：记录保存在本机 UserDefaults，并把清单导出为 Documents/PatchPlans/<游戏键>.json，启动游戏前通过环境变量 VGEMU_PATCH_PLAN 交给核心。核心目前只有 KrkrEngine 读取这份清单——krkr 的 patch*.xp3 / chs*.xp3（含一级子目录里的 patch*/chs* 包）被禁用时不挂载；调整过顺序后按本页顺序决定覆盖优先级（第 1 位最优先）。未改动过清单时行为与默认完全一致；其余引擎与松散覆盖文件仍按各自默认规则加载。本页不会移动、删除或改写游戏目录里的文件。"

    private static var defaults: UserDefaults { UserDefaults.standard }

    static func storedPlan(for root: String) -> VGPatchPlan? {
        guard !root.isEmpty, let data = defaults.data(forKey: prefix + root),
              let plan = try? JSONDecoder().decode(VGPatchPlan.self, from: data) else { return nil }
        return plan
    }

    static func savePlan(_ plan: VGPatchPlan, for root: String) {
        guard !root.isEmpty else { return }
        if plan.entries.isEmpty {
            defaults.removeObject(forKey: prefix + root)
            return
        }
        if let data = try? JSONEncoder().encode(plan) {
            defaults.set(data, forKey: prefix + root)
        }
    }

    static func clear(for root: String) {
        guard !root.isEmpty else { return }
        defaults.removeObject(forKey: prefix + root)
        removeCorePlan(for: root)
        VGLog.write("patch.mgr.reset root=\(root)")
    }

    // MARK: - 核心消费（R11-19）：Documents/PatchPlans/<gameKey>.json + VGEMU_PATCH_PLAN

    /// 核心读取的补丁清单目录（App 自己的 Documents，不写游戏目录）
    static var plansDirectory: URL {
        return VGToolbox.docs.appendingPathComponent("PatchPlans", isDirectory: true)
    }

    static func corePlanURL(for root: String) -> URL {
        return plansDirectory.appendingPathComponent(VGToolbox.gameKey(for: root) + ".json")
    }

    /// 与 core vgemu/patch_plan.h 约定的 JSON 外形（键按字母序）：{"entries":[{"enabled","order","path"}],"reorder":bool,"root":...,"version":1}
    private struct CorePatchPlanFile: Codable {
        var version: Int
        var root: String
        var reorder: Bool
        var entries: [CorePatchPlanEntry]
    }

    private struct CorePatchPlanEntry: Codable {
        var path: String
        var enabled: Bool
        var order: Int
    }

    /// PatchInventory.scan 的默认发现顺序（未改动清单时核心按默认优先级挂载）
    static func discoveryOrder(for root: String) -> [String] {
        return PatchInventory.scan(root: root).entries.map { $0.path }
    }

    /// 删除核心计划文件（清单回到默认时）
    static func removeCorePlan(for root: String) {
        guard !root.isEmpty else { return }
        let url = corePlanURL(for: root)
        if FileManager.default.fileExists(atPath: url.path) {
            try? FileManager.default.removeItem(at: url)
            VGLog.write("patch.mgr.export.removed root=\(root)")
        }
    }

    /// 把当前清单导出为核心可读 JSON；全部启用且未调整顺序时删除文件（核心走默认行为）。只写 App 自己的 Documents/PatchPlans/。
    static func exportCorePlan(for root: String) {
        guard !root.isEmpty else { return }
        guard let plan = storedPlan(for: root), !plan.entries.isEmpty else {
            removeCorePlan(for: root)
            return
        }
        let reordered = plan.reordered ?? false
        let disabled = plan.entries.filter { !$0.enabled }.count
        if disabled == 0 && !reordered {
            removeCorePlan(for: root)
            return
        }
        let ordered = plan.entries.sorted { lhs, rhs in
            if lhs.order != rhs.order { return lhs.order < rhs.order }
            return lhs.path.localizedStandardCompare(rhs.path) == .orderedAscending
        }
        let mapped: [CorePatchPlanEntry] = ordered.enumerated().map { pair in
            CorePatchPlanEntry(path: pair.element.path, enabled: pair.element.enabled, order: pair.offset)
        }
        let payload = CorePatchPlanFile(version: corePlanVersion, root: root, reorder: reordered, entries: mapped)
        let enc = JSONEncoder()
        enc.outputFormatting = [.sortedKeys]
        guard let data = try? enc.encode(payload) else {
            VGLog.write("patch.mgr.export.fail root=\(root) reason=encode")
            return
        }
        let fm = FileManager.default
        let url = corePlanURL(for: root)
        do {
            try fm.createDirectory(at: plansDirectory, withIntermediateDirectories: true)
            try data.write(to: url, options: .atomic)
            VGLog.write("patch.mgr.export root=\(root) entries=\(mapped.count) disabled=\(disabled) reorder=\(reordered ? 1 : 0) bytes=\(data.count) file=\(url.lastPathComponent)")
        } catch {
            VGLog.write("patch.mgr.export.fail root=\(root) reason=io")
        }
    }

    /// 启动游戏前设置 VGEMU_PATCH_PLAN（GameController.start 在创建会话前调用）；没有清单文件时 unset
    static func prepareEnvironment(for root: String) {
        guard !root.isEmpty else {
            _ = unsetenv(envKey)
            return
        }
        let url = corePlanURL(for: root)
        if FileManager.default.fileExists(atPath: url.path) {
            _ = setenv(envKey, url.path, 1)
            VGLog.write("patch.mgr.env root=\(root) active=1")
        } else {
            _ = unsetenv(envKey)
        }
    }

    /// 游戏结束后清理，避免影响其他游戏
    static func clearEnvironment() {
        _ = unsetenv(envKey)
    }

    /// 发现（PatchInventory.scan）+ 已保存的管理清单合并；清单里已不存在的路径标为「未找到」
    static func refresh(for root: String) -> [VGPatchManagedEntry] {
        let scanned = PatchInventory.scan(root: root).entries
        let plan = storedPlan(for: root)
        var overrideByPath: [String: VGPatchOverride] = [:]
        if let plan {
            for item in plan.entries { overrideByPath[item.path] = item }
        }
        var entries: [VGPatchManagedEntry] = []
        var known = Set<String>()
        var nextOrder = ((plan?.entries.map { $0.order }.max()) ?? -1) + 1
        for pe in scanned {
            known.insert(pe.path)
            if let ov = overrideByPath[pe.path] {
                entries.append(VGPatchManagedEntry(path: pe.path, name: pe.name, kind: pe.kind, priority: pe.priority, discovered: true,
                                                   enabled: ov.enabled, order: ov.order, note: ov.note))
            } else {
                entries.append(VGPatchManagedEntry(path: pe.path, name: pe.name, kind: pe.kind, priority: pe.priority, discovered: true,
                                                   enabled: true, order: nextOrder, note: ""))
                nextOrder += 1
            }
        }
        if let plan {
            for ov in plan.entries where !known.contains(ov.path) {
                entries.append(VGPatchManagedEntry(path: ov.path, name: (ov.path as NSString).lastPathComponent, kind: "未找到", priority: 0,
                                                   discovered: false, enabled: ov.enabled, order: ov.order, note: ov.note))
            }
        }
        entries.sort { lhs, rhs in
            if lhs.order != rhs.order { return lhs.order < rhs.order }
            return lhs.path.localizedStandardCompare(rhs.path) == .orderedAscending
        }
        VGLog.write("patch.mgr.scan root=\(root) discovered=\(scanned.count) total=\(entries.count) disabled=\(entries.filter { !$0.enabled }.count)")
        return entries
    }

    private static func persist(_ entries: [VGPatchManagedEntry], for root: String) {
        let overrides: [VGPatchOverride] = entries.enumerated().map { pair in
            VGPatchOverride(path: pair.element.path, enabled: pair.element.enabled, order: pair.offset, note: pair.element.note)
        }
        // 「重排」判定：已发现条目的相对顺序是否偏离 PatchInventory.scan 的默认顺序（仅切换启用标记不算重排）
        let discoveredOrder = entries.filter { $0.discovered }.map { $0.path }
        let reordered = discoveredOrder != discoveryOrder(for: root)
        savePlan(VGPatchPlan(root: root, updatedAt: Date().timeIntervalSince1970, entries: overrides, reordered: reordered), for: root)
        exportCorePlan(for: root)
        VGLog.write("patch.mgr.save root=\(root) entries=\(entries.count) disabled=\(entries.filter { !$0.enabled }.count) reordered=\(reordered ? 1 : 0)")
    }

    static func setEnabled(_ enabled: Bool, path: String, in entries: [VGPatchManagedEntry], root: String) -> [VGPatchManagedEntry] {
        var out = entries
        guard let idx = out.firstIndex(where: { $0.path == path }) else { return entries }
        out[idx].enabled = enabled
        persist(out, for: root)
        return out
    }

    static func move(path: String, delta: Int, in entries: [VGPatchManagedEntry], root: String) -> [VGPatchManagedEntry] {
        var out = entries
        guard let idx = out.firstIndex(where: { $0.path == path }) else { return entries }
        let target = idx + delta
        if target < 0 || target >= out.count { return entries }
        out.swapAt(idx, target)
        persist(out, for: root)
        return out
    }

    /// 清理清单里已找不到对应文件的记录
    static func dropMissing(in entries: [VGPatchManagedEntry], root: String) -> [VGPatchManagedEntry] {
        let kept = entries.filter { $0.discovered }
        persist(kept, for: root)
        return kept
    }
}

// MARK: - 界面

/// 全局入口：选择游戏 → 汉化补丁发现与管理
struct PatchManagerHomeView: View {
    @State private var games: [VGToolGame] = []

    var body: some View {
        List {
            Section {
                HStack(alignment: .top, spacing: 10) {
                    Image(systemName: "puzzlepiece.extension.fill").foregroundStyle(VGToolPalette.accent)
                    VStack(alignment: .leading, spacing: 4) {
                        Text("汉化补丁发现与管理")
                            .font(.footnote.weight(.semibold))
                            .foregroundStyle(VGToolPalette.ink)
                        Text("发现：只读扫描游戏目录里的汉化 / 字体 / 修正 / 升级补丁与覆盖文件（与游戏卡片上的补丁统计同一套规则）。管理：为每个补丁记启用标记、调整顺序；清单保存在本机并导出给核心（krkr 的 patch*.xp3 / chs*.xp3 从下次启动起按清单禁用或重排）。")
                            .font(.caption)
                            .foregroundStyle(VGToolPalette.ink)
                            .fixedSize(horizontal: false, vertical: true)
                    }
                }
                .padding(10)
                .frame(maxWidth: .infinity, alignment: .leading)
                .background(VGToolPalette.warm, in: RoundedRectangle(cornerRadius: 12))
            } header: {
                Text("补丁管理")
            } footer: {
                Text(VGPatchManager.honestyNote)
            }

            Section {
                if games.isEmpty {
                    Text("游戏库还是空的：导入游戏后再来管理补丁。")
                        .font(.footnote)
                        .foregroundStyle(.secondary)
                } else {
                    ForEach(games) { game in
                        NavigationLink {
                            PatchManagerGameView(game: game)
                        } label: {
                            VStack(alignment: .leading, spacing: 3) {
                                Text(game.displayTitle)
                                    .font(.subheadline.weight(.semibold))
                                    .foregroundStyle(VGToolPalette.ink)
                                    .lineLimit(1)
                                Text(game.engineName + " · " + game.dirName)
                                    .font(.caption)
                                    .foregroundStyle(.secondary)
                                    .lineLimit(1)
                            }
                            .frame(minHeight: 44, alignment: .leading)
                        }
                    }
                }
            } header: {
                Text("选择游戏")
            }
        }
        .tint(VGToolPalette.accent)
        .navigationTitle("汉化补丁管理")
        .navigationBarTitleDisplayMode(.inline)
        .onAppear { games = VGToolbox.games() }
    }
}

/// 单游戏补丁清单
struct PatchManagerGameView: View {
    let game: VGToolGame

    @State private var entries: [VGPatchManagedEntry] = []
    @State private var loading = false
    @State private var loadedOnce = false
    @State private var notice: String?
    @State private var errorText: String?

    private var discoveredCount: Int { entries.filter { $0.discovered }.count }
    private var missingCount: Int { entries.filter { !$0.discovered }.count }
    private var disabledCount: Int { entries.filter { !$0.enabled }.count }

    var body: some View {
        List {
            summarySection
            if loading && entries.isEmpty {
                Section {
                    HStack(spacing: 10) {
                        ProgressView()
                        Text("正在只读扫描补丁…").font(.footnote).foregroundStyle(VGToolPalette.ink)
                    }
                }
            } else if entries.isEmpty {
                Section {
                    Text(loadedOnce ? "这个游戏目录里没有发现汉化、字体、修正、升级补丁或覆盖文件（或游戏尚未解包）。" : "尚未扫描。")
                        .font(.footnote)
                        .foregroundStyle(.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                }
            } else {
                patchSection
            }
            actionSection
        }
        .tint(VGToolPalette.accent)
        .navigationTitle("补丁管理")
        .navigationBarTitleDisplayMode(.inline)
        .onAppear {
            if !loadedOnce { reload() }
        }
    }

    private var summarySection: some View {
        Section {
            VStack(alignment: .leading, spacing: 4) {
                Text(game.displayTitle)
                    .font(.subheadline.weight(.semibold))
                    .foregroundStyle(VGToolPalette.ink)
                    .lineLimit(2)
                Text(game.engineName + " · " + game.dirName)
                    .font(.caption)
                    .foregroundStyle(.secondary)
                Text("已发现 " + String(discoveredCount) + " 个补丁/覆盖文件 · 已标记禁用 " + String(disabledCount) + " 个" + (missingCount > 0 ? " · 清单中 " + String(missingCount) + " 项未找到" : ""))
                    .font(.caption)
                    .foregroundStyle(VGToolPalette.accentDeep)
            }
            .padding(.vertical, 2)
            if let notice {
                Label(notice, systemImage: "checkmark.circle.fill")
                    .font(.caption)
                    .foregroundStyle(Color(red: 0.22, green: 0.48, blue: 0.26))
                    .fixedSize(horizontal: false, vertical: true)
            }
            if let errorText {
                Label(errorText, systemImage: "exclamationmark.triangle.fill")
                    .font(.caption)
                    .foregroundStyle(Color.red.opacity(0.85))
                    .fixedSize(horizontal: false, vertical: true)
            }
        } header: {
            Text("概览")
        } footer: {
            Text(VGPatchManager.honestyNote)
        }
    }

    private var patchSection: some View {
        Section {
            ForEach(Array(entries.enumerated()), id: \.element.id) { pair in
                let entry = pair.element
                VStack(alignment: .leading, spacing: 6) {
                    Toggle(isOn: Binding(get: { entry.enabled }, set: { value in toggle(entry, value) })) {
                        VStack(alignment: .leading, spacing: 2) {
                            Text(entry.name)
                                .font(.footnote.weight(.semibold))
                                .foregroundStyle(entry.enabled ? VGToolPalette.ink : VGToolPalette.head)
                                .lineLimit(1)
                                .truncationMode(.middle)
                            Text(entry.kind + " · 优先级 " + String(entry.priority) + " · 第 " + String(pair.offset + 1) + " 位")
                                .font(.caption2)
                                .foregroundStyle(.secondary)
                        }
                    }
                    .disabled(loading)
                    .accessibilityLabel((entry.enabled ? "禁用 " : "启用 ") + entry.name)

                    Text(entry.path)
                        .font(.caption2.monospaced())
                        .foregroundStyle(.secondary)
                        .lineLimit(1)
                        .truncationMode(.middle)

                    if !entry.discovered {
                        Text("清单里有记录，但当前扫描没找到该文件（可能已被移走或改名）。")
                            .font(.caption2)
                            .foregroundStyle(.orange)
                            .fixedSize(horizontal: false, vertical: true)
                    }

                    HStack(spacing: 8) {
                        Button {
                            move(entry, -1)
                        } label: {
                            Label("上移", systemImage: "chevron.up")
                                .font(.caption.weight(.semibold))
                                .frame(minHeight: 34)
                        }
                        .buttonStyle(.bordered)
                        .disabled(loading || pair.offset == 0 || entry.path == entries.first?.path)
                        .accessibilityLabel("上移 " + entry.name)

                        Button {
                            move(entry, 1)
                        } label: {
                            Label("下移", systemImage: "chevron.down")
                                .font(.caption.weight(.semibold))
                                .frame(minHeight: 34)
                        }
                        .buttonStyle(.bordered)
                        .disabled(loading || pair.offset >= entries.count - 1)
                        .accessibilityLabel("下移 " + entry.name)
                    }
                }
                .padding(.vertical, 2)
            }
        } header: {
            Text("补丁与覆盖文件（启用标记 / 顺序）")
        } footer: {
            Text("顺序越靠前表示你期望它优先被读取；点击上移/下移调整，切换开关标记启用/禁用。改动只写入本机补丁清单（patch.mgr.save 日志）并导出到 Documents/PatchPlans/ 供核心读取（patch.mgr.export 日志），不会移动、删除或改写游戏目录里的文件。全部恢复启用且顺序与默认一致时，导出文件会被删除，核心回到默认行为。")
        }
    }

    private var actionSection: some View {
        Section {
            Button {
                reload()
            } label: {
                Label("重新扫描（只读）", systemImage: "arrow.clockwise")
                    .font(.footnote.weight(.semibold))
                    .frame(minHeight: 40)
            }
            .buttonStyle(.bordered)
            .disabled(loading)
            .accessibilityLabel("重新扫描补丁")

            if missingCount > 0 {
                Button {
                    notice = nil
                    errorText = nil
                    let removed = missingCount
                    entries = VGPatchManager.dropMissing(in: entries, root: game.root)
                    notice = "已清理 " + String(removed) + " 项未找到的记录。"
                } label: {
                    Label("清理未找到的记录", systemImage: "trash.slash")
                        .font(.footnote.weight(.semibold))
                        .frame(minHeight: 40)
                }
                .buttonStyle(.bordered)
                .disabled(loading)
                .accessibilityLabel("清理未找到的补丁记录")
            }

            Button(role: .destructive) {
                notice = nil
                errorText = nil
                VGPatchManager.clear(for: game.root)
                reload()
                notice = "已重置为默认顺序（全部启用，按发现的优先级排列）。"
            } label: {
                Label("重置为默认顺序", systemImage: "arrow.counterclockwise")
                    .font(.footnote.weight(.semibold))
                    .frame(minHeight: 40)
            }
            .buttonStyle(.bordered)
            .disabled(loading || VGPatchManager.storedPlan(for: game.root) == nil)
            .accessibilityLabel("重置补丁清单为默认顺序")
        } header: {
            Text("操作")
        } footer: {
            Text("提示：汉化补丁是否真正生效取决于引擎实现与打包方式；若怀疑补丁导致问题，可先把对应的 krkr 补丁包在此禁用（下次启动生效），或把补丁任务记入清单并反馈。核心日志里会输出 [vgemu_config] patch-plan: … 说明清单是否生效。")
        }
    }

    // MARK: - 操作

    private func reload() {
        guard !loading else { return }
        loading = true
        let root = game.root
        DispatchQueue.global(qos: .userInitiated).async {
            let out = VGPatchManager.refresh(for: root)
            DispatchQueue.main.async {
                entries = out
                loading = false
                loadedOnce = true
            }
        }
    }

    private func toggle(_ entry: VGPatchManagedEntry, _ value: Bool) {
        notice = nil
        errorText = nil
        entries = VGPatchManager.setEnabled(value, path: entry.path, in: entries, root: game.root)
        notice = (value ? "已标记启用「" : "已标记禁用「") + entry.name + "」：清单已保存并导出，下次启动游戏生效。"
    }

    private func move(_ entry: VGPatchManagedEntry, _ delta: Int) {
        notice = nil
        errorText = nil
        entries = VGPatchManager.move(path: entry.path, delta: delta, in: entries, root: game.root)
    }
}
