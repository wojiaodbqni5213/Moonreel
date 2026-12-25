// Moonreel iOS — F-06 存档管理界面（每游戏存档目录只读定位 / 本地备份存档集 / 导出导入 zip / 恢复 / 独立存档目录存档集）
// 全中文、Moonreel 暖色风格；备份与导出只写 App 文档目录，恢复写回需用户确认并先自动备份当前存档。
import SwiftUI
import UniformTypeIdentifiers

/// 存档管理首页：选择游戏 → 进入单游戏存档管理
struct SaveManagerHomeView: View {
    @State private var games: [VGToolGame] = []
    @State private var backupSets = 0
    @State private var backupBytes = 0

    var body: some View {
        List {
            Section {
                HStack(alignment: .top, spacing: 10) {
                    Image(systemName: "archivebox.fill").foregroundStyle(VGToolPalette.accent)
                    Text("存档管理只读取游戏目录来定位存档，备份与导出包都写在 Moonreel 自己的 Documents 目录；只有你确认「恢复到游戏」时才会写回游戏目录，并且写回前会自动备份当前存档。")
                        .font(.footnote.weight(.semibold))
                        .foregroundStyle(VGToolPalette.ink)
                        .fixedSize(horizontal: false, vertical: true)
                }
                .padding(10)
                .frame(maxWidth: .infinity, alignment: .leading)
                .background(VGToolPalette.warm, in: RoundedRectangle(cornerRadius: 12))
                Text("已有备份存档集：" + String(backupSets) + " 套 · 占用 " + VGToolbox.bytesText(backupBytes) + "（Documents/SaveBackups/）")
                    .font(.caption)
                    .foregroundStyle(.secondary)
            } header: {
                Text("备份与存档集")
            }

            Section {
                if games.isEmpty {
                    Text("游戏库还是空的：导入游戏后再回来管理存档。")
                        .font(.footnote)
                        .foregroundStyle(.secondary)
                } else {
                    ForEach(games) { game in
                        NavigationLink {
                            GameSaveView(game: game)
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
            } footer: {
                Text("进入某个游戏后可查看它当前的存档位置、创建多个备份存档集（命名 / 固定 / 导出 zip / 导入 / 恢复），也可为该游戏启用独立存档目录（存档集切换）。")
            }

            Section {
                NavigationLink {
                    SaveSyncView(game: nil)
                } label: {
                    Label("跨设备同步（端到端加密）…", systemImage: "lock.icloud")
                        .font(.footnote.weight(.semibold))
                        .frame(minHeight: 44)
                }
                .accessibilityLabel("打开跨设备同步设置")
                Text("镜像文件夹传输已可用（只写出密文 .mrsync）；WebDAV / S3 / 局域网为设计骨架，尚未实现传输。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            } header: {
                Text("同步")
            }
        }
        .tint(VGToolPalette.accent)
        .navigationTitle("存档管理")
        .navigationBarTitleDisplayMode(.inline)
        .onAppear { reload() }
    }

    private func reload() {
        games = VGToolbox.games()
        let stats = VGSaveManager.totalBackupStats()
        backupSets = stats.sets
        backupBytes = stats.bytes
    }
}

/// 单游戏存档管理
struct GameSaveView: View {
    let game: VGToolGame

    @State private var locations: [VGSaveLocation] = []
    @State private var backupSets: [VGSaveSet] = []
    @State private var setsEnabled = false
    @State private var saveSets: [String] = []
    @State private var activeSet = ""
    @State private var expandedLocations: Set<String> = []
    @State private var busyText: String?
    @State private var notice: String?
    @State private var errorText: String?
    @State private var exportError: String?
    @State private var exportURLs: [String: URL] = [:]
    @State private var showNewBackupAlert = false
    @State private var newBackupName = ""
    @State private var showNewSetAlert = false
    @State private var newSetName = ""
    @State private var showImporter = false
    @State private var restoreCandidate: VGSaveSet?
    @State private var deleteCandidate: VGSaveSet?
    @State private var deleteSetCandidate: String?
    @State private var retentionOn = false
    @State private var retentionLimit = VGSaveRetention.defaultLimit

    private static let importTypes: [UTType] = {
        var types: [UTType] = [.data]
        if let zip = UTType(filenameExtension: "zip") { types.insert(zip, at: 0) }
        return types
    }()

    private var totalFiles: Int { locations.reduce(0) { $0 + $1.files.count } }
    private var totalBytes: Int { locations.reduce(0) { $0 + $1.totalBytes } }

    var body: some View {
        List {
            Section {
                VStack(alignment: .leading, spacing: 4) {
                    Text(game.displayTitle)
                        .font(.subheadline.weight(.semibold))
                        .foregroundStyle(VGToolPalette.ink)
                        .lineLimit(2)
                    Text(game.engineName + " · " + game.dirName)
                        .font(.caption)
                        .foregroundStyle(.secondary)
                    Text("已定位 " + String(locations.count) + " 个存档位置 · " + String(totalFiles) + " 个文件 · " + VGToolbox.bytesText(totalBytes))
                        .font(.caption)
                        .foregroundStyle(VGToolPalette.accentDeep)
                }
                .padding(.vertical, 2)
            }

            statusSection

            locationsSection
            saveSetSection
            backupSection
            importSection
            syncSection
        }
        .tint(VGToolPalette.accent)
        .navigationTitle("存档管理")
        .navigationBarTitleDisplayMode(.inline)
        .onAppear { reload() }
        .alert("新建备份存档集", isPresented: $showNewBackupAlert) {
            TextField("存档集名称（可留空自动命名）", text: $newBackupName)
            Button("备份") { startBackup() }
            Button("取消", role: .cancel) { newBackupName = "" }
        } message: {
            Text("将把当前定位到的 " + String(totalFiles) + " 个存档文件（" + VGToolbox.bytesText(totalBytes) + "）复制到 Documents/SaveBackups/ 下的新存档集，不改动游戏目录。")
        }
        .alert("新建空存档集", isPresented: $showNewSetAlert) {
            TextField("存档集名称", text: $newSetName)
            Button("新建") { createSet() }
            Button("取消", role: .cancel) { newSetName = "" }
        } message: {
            Text("会在 Documents/SaveData/ 下为该游戏新建一个空存档集目录，并切换为当前存档集；下次启动游戏生效。")
        }
        .confirmationDialog("恢复存档集到游戏？", isPresented: Binding(get: { restoreCandidate != nil }, set: { if !$0 { restoreCandidate = nil } }), titleVisibility: .visible) {
            Button("恢复（先自动备份当前存档）") {
                if let target = restoreCandidate { startRestore(target) }
                restoreCandidate = nil
            }
            Button("取消", role: .cancel) { restoreCandidate = nil }
        } message: {
            Text("会把该存档集里的文件写回游戏目录（或当前独立存档目录，取决于备份时的来源）。写回前会先把当前存档自动备份为新存档集，可随时再恢复回来。")
        }
        .confirmationDialog("删除这个备份存档集？", isPresented: Binding(get: { deleteCandidate != nil }, set: { if !$0 { deleteCandidate = nil } }), titleVisibility: .visible) {
            Button("删除存档集", role: .destructive) {
                if let target = deleteCandidate { deleteBackup(target) }
                deleteCandidate = nil
            }
            Button("取消", role: .cancel) { deleteCandidate = nil }
        } message: {
            Text("只删除 Documents/SaveBackups/ 里的备份副本，不影响游戏目录与游戏内存档。")
        }
        .confirmationDialog("删除当前存档集？", isPresented: Binding(get: { deleteSetCandidate != nil }, set: { if !$0 { deleteSetCandidate = nil } }), titleVisibility: .visible) {
            Button("删除存档集", role: .destructive) {
                if let target = deleteSetCandidate { deleteSet(target) }
                deleteSetCandidate = nil
            }
            Button("取消", role: .cancel) { deleteSetCandidate = nil }
        } message: {
            Text("会删除 Documents/SaveData/ 里该存档集目录内的存档文件（使用该独立存档目录的引擎存档将随之丢失），至少保留一个存档集。")
        }
        .sheet(isPresented: $showImporter) {
            ImportDocumentPicker(contentTypes: Self.importTypes, allowsMultipleSelection: false, asCopy: true,
                                 onPick: { urls in
                                     showImporter = false
                                     if let url = urls.first { startImport(url, displayName: url.lastPathComponent) }
                                 },
                                 onCancel: { showImporter = false })
        }
    }

    // MARK: - 分区

    @ViewBuilder
    private var statusSection: some View {
        if busyText != nil || notice != nil || errorText != nil || exportError != nil {
            Section {
                if let text = busyText {
                    HStack(spacing: 10) {
                        ProgressView()
                        Text(text).font(.footnote).foregroundStyle(VGToolPalette.ink)
                    }
                }
                if let text = notice {
                    Label(text, systemImage: "checkmark.circle.fill")
                        .font(.footnote)
                        .foregroundStyle(Color(red: 0.22, green: 0.48, blue: 0.26))
                        .fixedSize(horizontal: false, vertical: true)
                }
                if let text = errorText {
                    Label(text, systemImage: "exclamationmark.triangle.fill")
                        .font(.footnote)
                        .foregroundStyle(Color.red.opacity(0.85))
                        .fixedSize(horizontal: false, vertical: true)
                }
                if let text = exportError {
                    Label(text, systemImage: "exclamationmark.triangle.fill")
                        .font(.footnote)
                        .foregroundStyle(Color.orange)
                        .fixedSize(horizontal: false, vertical: true)
                }
            }
        }
    }

    private var locationsSection: some View {
        Section {
            if locations.isEmpty {
                Text("未在游戏目录里发现常见存档目录或存档文件（可能尚未游玩产生存档，或该引擎把存档放在其他位置）。启用下方的独立存档目录后，支持 VGEMU_SAVEDIR 的引擎会把存档写到 Documents/SaveData/。")
                    .font(.footnote)
                    .foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            } else {
                ForEach(locations) { location in
                    DisclosureGroup(isExpanded: locationBinding(location.id)) {
                        if location.files.isEmpty {
                            Text("（空目录）").font(.caption).foregroundStyle(.secondary)
                        } else {
                            ForEach(location.files.prefix(60)) { file in
                                HStack(spacing: 8) {
                                    Text(displayFileTitle(file.relativePath, location: location))
                                        .font(.caption)
                                        .foregroundStyle(VGToolPalette.ink)
                                        .lineLimit(1)
                                        .truncationMode(.middle)
                                    Spacer(minLength: 4)
                                    Text(VGToolbox.bytesText(file.byteCount))
                                        .font(.caption2.monospacedDigit())
                                        .foregroundStyle(.secondary)
                                }
                                .accessibilityElement(children: .combine)
                                .accessibilityLabel(displayFileTitle(file.relativePath, location: location) + "，" + VGToolbox.bytesText(file.byteCount))
                            }
                            if location.files.count > 60 {
                                Text("……另有 " + String(location.files.count - 60) + " 个文件未列出。")
                                    .font(.caption2)
                                    .foregroundStyle(.secondary)
                            }
                        }
                    } label: {
                        VStack(alignment: .leading, spacing: 3) {
                            Text(location.relativeDir == "." ? "游戏根目录（存档文件）" : location.relativeDir)
                                .font(.footnote.weight(.semibold))
                                .foregroundStyle(VGToolPalette.ink)
                                .lineLimit(2)
                                .truncationMode(.middle)
                            Text(String(location.files.count) + " 个文件 · " + VGToolbox.bytesText(location.totalBytes) + " · 最近修改 " + VGToolbox.dateTimeText(location.latestModified))
                                .font(.caption2)
                                .foregroundStyle(.secondary)
                        }
                    }
                }
            }
        } header: {
            Text("存档位置（只读）")
        } footer: {
            Text("只读扫描游戏目录：名称含 save / 存档 / セーブ 的目录（最多 2 层）与根目录下的常见存档文件（.sav / .sgd / .sld / .gdb / .ksd 等）。扫描不会修改任何文件。")
        }
    }

    private var saveSetSection: some View {
        Section {
            Toggle(isOn: Binding(get: { setsEnabled }, set: { on in applySetEnabled(on) })) {
                Text("启用独立存档目录（存档集）")
            }
            if setsEnabled {
                if saveSets.isEmpty {
                    Text("尚未创建存档集。").font(.caption).foregroundStyle(.secondary)
                } else {
                    Picker("当前存档集", selection: Binding(get: { activeSet }, set: { switchSet($0) })) {
                        ForEach(saveSets, id: \.self) { name in
                            Text(name).tag(name)
                        }
                    }
                    .pickerStyle(.menu)
                    .frame(minHeight: 36)
                }
                HStack(spacing: 10) {
                    Button {
                        newSetName = ""
                        showNewSetAlert = true
                    } label: {
                        Label("新建空存档集…", systemImage: "plus.circle")
                            .font(.footnote.weight(.semibold))
                    }
                    .buttonStyle(.bordered)
                    .disabled(busyText != nil)
                    if saveSets.count > 1 {
                        Button(role: .destructive) {
                            deleteSetCandidate = activeSet
                        } label: {
                            Label("删除当前存档集…", systemImage: "trash")
                                .font(.footnote.weight(.semibold))
                        }
                        .buttonStyle(.bordered)
                        .disabled(busyText != nil)
                    }
                }
                .frame(minHeight: 44)
            }
        } header: {
            Text("独立存档目录（存档集）")
        } footer: {
            Text("开启后，启动游戏前会把当前存档集目录（Documents/SaveData/…）写入环境变量 VGEMU_SAVEDIR。核心中读取该变量的引擎（Artemis、Yu-Ris）会把存档读写到当前存档集；其他引擎忽略该变量，仍使用游戏目录内存档（可用下方备份/恢复管理）。切换存档集在下次启动游戏时生效，不写游戏目录。")
        }
    }

    private var backupSection: some View {
        Section {
            Button {
                newBackupName = ""
                showNewBackupAlert = true
            } label: {
                Label("新建备份存档集…", systemImage: "archivebox")
                    .font(.footnote.weight(.semibold))
                    .frame(minHeight: 44)
            }
            .buttonStyle(.bordered)
            .disabled(busyText != nil || totalFiles == 0)

            if backupSets.isEmpty {
                Text("还没有备份存档集。创建后会保存在 Documents/SaveBackups/，可导出为 zip 分享，也可稍后恢复到游戏。")
                    .font(.footnote)
                    .foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            } else {
                ForEach(backupSets) { set in
                    VGSaveSetRow(set: set,
                                 exportURL: exportURLs[set.id],
                                 busy: busyText != nil,
                                 onExport: { generateExport(set) },
                                 onPin: { togglePin(set) },
                                 onRestore: { restoreCandidate = set },
                                 onDelete: { deleteCandidate = set })
                }
            }

            Toggle(isOn: Binding(get: { retentionOn }, set: { on in applyRetentionEnabled(on) })) {
                Text("自动清理旧备份")
                    .font(.footnote.weight(.semibold))
            }
            if retentionOn {
                Stepper(value: Binding(get: { retentionLimit }, set: { v in applyRetentionLimit(v) }), in: VGSaveRetention.minLimit...VGSaveRetention.maxLimit) {
                    Text("保留最近 " + String(retentionLimit) + " 套未固定备份")
                        .font(.footnote)
                        .foregroundStyle(VGToolPalette.ink)
                }
            }
        } header: {
            Text("备份存档集（本地）")
        } footer: {
            Text("备份只复制当前定位到的存档文件到 Documents/SaveBackups/<游戏键>/<存档集名>/ 并写入 manifest.json；同一游戏可保留多套命名存档集。「固定」的备份带图钉标记，开启「自动清理旧备份」后也永远不会被自动删除（只能手动取消固定或手动删除）；未固定备份超过保留数量时，新建备份后会自动删掉最旧的几套。「导出 zip」为存储模式打包，可分享给其他设备再用「导入存档集」恢复。")
        }
    }

    private var importSection: some View {
        Section {
            Button {
                showImporter = true
            } label: {
                Label("导入存档集（.zip）…", systemImage: "square.and.arrow.down")
                    .font(.footnote.weight(.semibold))
                    .frame(minHeight: 44)
            }
            .buttonStyle(.bordered)
            .disabled(busyText != nil)
        } header: {
            Text("导入存档集")
        } footer: {
            Text("选择 Moonreel 导出的存档集 zip（存储模式）。导入只在本游戏下新增一套备份存档集，不会直接改动游戏目录；导入后如需要请点该存档集的「恢复到游戏」（写回前同样先自动备份当前存档）。")
        }
    }

    // MARK: - 绑定辅助

    private var syncSection: some View {
        Section {
            NavigationLink {
                SaveSyncView(game: game)
            } label: {
                Label("跨设备同步（端到端加密）…", systemImage: "lock.icloud")
                    .font(.footnote.weight(.semibold))
                    .frame(minHeight: 44)
            }
            .accessibilityLabel("打开本游戏的跨设备同步")
        } header: {
            Text("同步")
        } footer: {
            Text("备份可加密后写到本机镜像文件夹（只生成 .mrsync 密文，可交给「文件」/iCloud 网盘同步）；WebDAV / S3 / 局域网传输为设计骨架。加密与解密都在本机完成，服务器或网盘只看到密文。")
        }
    }

    private func locationBinding(_ id: String) -> Binding<Bool> {
        return Binding(get: { expandedLocations.contains(id) }, set: { open in
            if open { expandedLocations.insert(id) } else { expandedLocations.remove(id) }
        })
    }

    private func displayFileTitle(_ relativePath: String, location: VGSaveLocation) -> String {
        if location.relativeDir == "." { return relativePath }
        if relativePath.hasPrefix(location.relativeDir + "/") {
            return String(relativePath.dropFirst(location.relativeDir.count + 1))
        }
        return relativePath
    }

    // MARK: - 数据

    private func reload() {
        locations = VGSaveManager.locateAll(for: game)
        backupSets = VGSaveManager.listBackupSets(for: game.root)
        setsEnabled = VGSaveSetManager.isEnabled(for: game.root)
        saveSets = VGSaveSetManager.sets(for: game.root)
        activeSet = VGSaveSetManager.activeSet(for: game.root)
        retentionOn = VGSaveRetention.isEnabled
        retentionLimit = VGSaveRetention.limit
    }

    private func clearStatus() {
        notice = nil
        errorText = nil
        exportError = nil
    }

    // MARK: - 操作（重活在后台队列，完成后回主线程刷新）

    private func applySetEnabled(_ on: Bool) {
        clearStatus()
        VGSaveSetManager.setEnabled(on, for: game.root)
        reload()
        notice = on ? "已启用独立存档目录；当前存档集「" + activeSet + "」，下次启动游戏生效。" : "已关闭独立存档目录；下次启动游戏生效。"
    }

    private func switchSet(_ name: String) {
        clearStatus()
        VGSaveSetManager.switchActive(to: name, for: game.root)
        reload()
        notice = "已切换当前存档集为「" + activeSet + "」；下次启动游戏生效。"
    }

    private func createSet() {
        let name = newSetName.trimmingCharacters(in: .whitespacesAndNewlines)
        newSetName = ""
        clearStatus()
        let result = VGSaveSetManager.addSet(named: name, for: game.root)
        if let created = result.name {
            VGSaveSetManager.switchActive(to: created, for: game.root)
            reload()
            notice = "已新建并切换到存档集「" + created + "」；下次启动游戏生效。"
        } else {
            errorText = result.error ?? "新建存档集失败"
        }
    }

    private func deleteSet(_ name: String) {
        clearStatus()
        if let err = VGSaveSetManager.deleteSet(named: name, for: game.root) {
            errorText = err
        } else {
            notice = "已删除存档集「" + name + "」。"
        }
        reload()
    }

    private func startBackup() {
        let name = newBackupName.trimmingCharacters(in: .whitespacesAndNewlines)
        newBackupName = ""
        clearStatus()
        let locs = locations
        guard !locs.isEmpty else {
            errorText = "当前没有可备份的存档文件（游戏可能尚未产生存档，或存档不在常见位置）。"
            return
        }
        let target = game
        busyText = "正在备份存档…"
        DispatchQueue.global(qos: .userInitiated).async {
            let result = VGSaveManager.createBackup(game: target, locations: locs, setName: name)
            DispatchQueue.main.async {
                busyText = nil
                if let set = result.set {
                    notice = "已备份为存档集「" + set.name + "」（" + String(set.fileCount) + " 个文件，" + VGToolbox.bytesText(set.byteCount) + "）。"
                } else {
                    errorText = result.error ?? "备份失败"
                }
                reload()
            }
        }
    }

    private func startRestore(_ set: VGSaveSet) {
        clearStatus()
        let locs = locations
        let target = game
        busyText = "正在恢复存档集「" + set.name + "」…"
        DispatchQueue.global(qos: .userInitiated).async {
            let out = VGSaveManager.restore(set: set, game: target, currentLocations: locs)
            DispatchQueue.main.async {
                busyText = nil
                if let err = out.error {
                    var message = "恢复未完成：" + err
                    if !out.skipped.isEmpty { message += "（跳过 " + String(out.skipped.count) + " 个文件）" }
                    errorText = message
                } else {
                    var message = "已恢复 " + String(out.restored) + " 个文件"
                    if let auto = out.autoBackupName { message += "；恢复前已自动备份当前存档为「" + auto + "」" }
                    if !out.skipped.isEmpty { message += "；跳过 " + String(out.skipped.count) + " 个文件" }
                    notice = message + "。"
                }
                reload()
            }
        }
    }

    private func generateExport(_ set: VGSaveSet) {
        clearStatus()
        busyText = "正在打包导出 zip…"
        let root = game.root
        DispatchQueue.global(qos: .userInitiated).async {
            let out = VGSaveManager.exportZip(root: root, set: set)
            VGSaveManager.pruneExports()
            DispatchQueue.main.async {
                busyText = nil
                if let url = out.url {
                    exportURLs[set.id] = url
                    exportError = nil
                    notice = "已生成导出包：" + url.lastPathComponent + "（" + VGToolbox.bytesText(((try? FileManager.default.attributesOfItem(atPath: url.path))?[.size] as? NSNumber)?.intValue ?? 0) + "），请点「分享 zip」。"
                } else {
                    exportError = "导出失败：" + (out.error ?? "未知错误")
                }
            }
        }
    }

    private func startImport(_ url: URL, displayName: String) {
        clearStatus()
        let target = game
        busyText = "正在导入 " + displayName + "…"
        DispatchQueue.global(qos: .userInitiated).async {
            let out = VGSaveManager.importZip(from: url, game: target)
            DispatchQueue.main.async {
                busyText = nil
                if let name = out.setName {
                    notice = "已导入为存档集「" + name + "」（" + String(out.fileCount) + " 个文件）；可点它的「恢复到游戏」写回游戏目录，或点「导出 zip」再次分享。"
                } else {
                    errorText = out.error ?? "导入失败"
                }
                reload()
            }
        }
    }

    private func deleteBackup(_ set: VGSaveSet) {
        clearStatus()
        if let err = VGSaveManager.deleteBackupSet(for: game.root, set: set) {
            errorText = err
        } else {
            exportURLs.removeValue(forKey: set.id)
            notice = "已删除备份存档集「" + set.name + "」。"
        }
        reload()
    }

    private func togglePin(_ set: VGSaveSet) {
        clearStatus()
        if let err = VGSaveManager.setPinned(!set.pinned, for: game.root, set: set) {
            errorText = err
        } else if set.pinned {
            notice = "已取消固定「" + set.name + "」；下次自动清理时会按时间参与保留。"
        } else {
            notice = "已固定「" + set.name + "」；自动清理旧备份时不会删除它。"
        }
        reload()
    }

    private func applyRetentionEnabled(_ on: Bool) {
        clearStatus()
        VGSaveRetention.setEnabled(on)
        retentionOn = VGSaveRetention.isEnabled
        retentionLimit = VGSaveRetention.limit
        if on {
            let removed = VGSaveRetention.apply(for: game.root)
            notice = removed.isEmpty ? "已开启自动清理：当前未固定备份未超出保留数量（" + String(retentionLimit) + " 套）。"
                : "已开启自动清理：删除了 " + String(removed.count) + " 套最旧的未固定备份（固定备份不受影响）。"
        } else {
            notice = "已关闭自动清理；已有备份全部保留。"
        }
        reload()
    }

    private func applyRetentionLimit(_ value: Int) {
        clearStatus()
        VGSaveRetention.setLimit(value)
        retentionLimit = VGSaveRetention.limit
        if retentionOn {
            let removed = VGSaveRetention.apply(for: game.root)
            if removed.isEmpty {
                notice = "保留数量改为 " + String(retentionLimit) + " 套未固定备份。"
            } else {
                notice = "保留数量改为 " + String(retentionLimit) + " 套，删除了 " + String(removed.count) + " 套最旧的未固定备份（固定备份不受影响）。"
            }
        } else {
            notice = "保留数量改为 " + String(retentionLimit) + " 套（开启自动清理后生效）。"
        }
        reload()
    }
}

/// 备份存档集行：名称 / 固定标记 / 时间 / 文件数 / 占用 + 固定 / 导出 zip（生成后变分享）/ 恢复到游戏 / 删除
private struct VGSaveSetRow: View {
    let set: VGSaveSet
    let exportURL: URL?
    let busy: Bool
    let onExport: () -> Void
    let onPin: () -> Void
    let onRestore: () -> Void
    let onDelete: () -> Void

    var body: some View {
        VStack(alignment: .leading, spacing: 6) {
            HStack(spacing: 8) {
                Image(systemName: set.pinned ? "pin.fill" : "shippingbox.fill")
                    .font(.caption)
                    .foregroundStyle(VGToolPalette.accent)
                Text(set.name)
                    .font(.footnote.weight(.semibold))
                    .foregroundStyle(VGToolPalette.ink)
                    .lineLimit(2)
                Spacer(minLength: 4)
                if set.pinned {
                    Text("已固定")
                        .font(.caption2.weight(.semibold))
                        .foregroundStyle(VGToolPalette.accentDeep)
                        .padding(.horizontal, 6)
                        .padding(.vertical, 2)
                        .background(VGToolPalette.warm, in: Capsule())
                }
                if !set.hasManifest {
                    Text("无清单")
                        .font(.caption2)
                        .foregroundStyle(.orange)
                }
            }
            Text(set.createdAtText + " · " + String(set.fileCount) + " 个文件 · " + VGToolbox.bytesText(set.byteCount))
                .font(.caption2)
                .foregroundStyle(.secondary)
            HStack(spacing: 8) {
                Button(action: onPin) {
                    Label(set.pinned ? "取消固定" : "固定", systemImage: set.pinned ? "pin.slash" : "pin")
                        .font(.caption.weight(.semibold))
                        .frame(minHeight: 36)
                }
                .buttonStyle(.bordered)
                .disabled(busy || !set.hasManifest)
                .accessibilityLabel((set.pinned ? "取消固定存档集 " : "固定存档集 ") + set.name)
                if let exportURL {
                    ShareLink(item: exportURL) {
                        Label("分享 zip", systemImage: "square.and.arrow.up")
                            .font(.caption.weight(.semibold))
                            .frame(minHeight: 36)
                    }
                    .buttonStyle(.bordered)
                    .accessibilityLabel("分享存档集 " + set.name + " 的导出 zip")
                } else {
                    Button(action: onExport) {
                        Label("导出 zip", systemImage: "doc.zipper")
                            .font(.caption.weight(.semibold))
                            .frame(minHeight: 36)
                    }
                    .buttonStyle(.bordered)
                    .disabled(busy)
                    .accessibilityLabel("把存档集 " + set.name + " 打包为导出 zip")
                }
                Button(action: onRestore) {
                    Label("恢复到游戏", systemImage: "arrow.uturn.backward.circle")
                        .font(.caption.weight(.semibold))
                        .frame(minHeight: 36)
                }
                .buttonStyle(.bordered)
                .disabled(busy)
                .accessibilityLabel("把存档集 " + set.name + " 恢复到游戏")
                Button(role: .destructive, action: onDelete) {
                    Image(systemName: "trash")
                        .font(.caption.weight(.semibold))
                        .frame(minWidth: 36, minHeight: 36)
                }
                .buttonStyle(.bordered)
                .disabled(busy)
                .accessibilityLabel("删除存档集 " + set.name)
            }
        }
        .padding(.vertical, 4)
    }
}
