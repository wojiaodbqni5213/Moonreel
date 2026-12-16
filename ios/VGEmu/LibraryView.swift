// VGEmu iOS — 游戏库（App 既是解压器又是启动器：导入 ZIP → 解压 → 识别引擎 → 启动）
import SwiftUI
import UniformTypeIdentifiers

struct LibraryItem: Identifiable, Hashable {
    let id = UUID()
    let title: String
    let root: String
    let engine: String
}

struct ActiveGame: Identifiable {
    let id = UUID()
    let game: LibraryItem
    let useCn: Bool
}

enum GameLaunchMode {
    // 每个游戏单独记住启动方式：true = 汉化版（mai/sc + mai/pic），false = 原版日文
    static func useCn(for root: String) -> Bool {
        let key = "vgemu.useCn." + root
        if UserDefaults.standard.object(forKey: key) == nil { return true }
        return UserDefaults.standard.bool(forKey: key)
    }
    static func setUseCn(_ v: Bool, for root: String) {
        UserDefaults.standard.set(v, forKey: "vgemu.useCn." + root)
    }
}

final class LibraryModel: ObservableObject {
    @Published var games: [LibraryItem] = []
    @Published var importing = false
    @Published var status: String?
    let libraryRoot: String

    init() {
        let docs = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
        libraryRoot = docs.appendingPathComponent("Library").path
        try? FileManager.default.createDirectory(atPath: libraryRoot, withIntermediateDirectories: true)
        // 清理旧版本按临时文件名 import_<UUID> 导入留下的目录
        if let names = try? FileManager.default.contentsOfDirectory(atPath: libraryRoot) {
            for n in names where n.hasPrefix("import_") {
                try? FileManager.default.removeItem(atPath: libraryRoot + "/" + n)
            }
        }
        reload()
    }

    func reload() {
        let raw = VGScanLibrary(libraryRoot)
        var out: [LibraryItem] = []
        for d in raw {
            guard let title = d["title"] as? String, let path = d["path"] as? String else { continue }
            let engine = d["engine"] as? String ?? ""
            out.append(LibraryItem(title: title, root: path, engine: engine))
        }
        games = out
    }

    func importArchive(_ url: URL) {
        if importing { return }
        importing = true
        status = "正在导入 \(url.lastPathComponent)…"
        let root = libraryRoot
        DispatchQueue.global(qos: .userInitiated).async {
            let scoped = url.startAccessingSecurityScopedResource()
            // 先拷贝到临时目录（流式拷贝，避免把大压缩包读进内存），用原文件名命名以便游戏库显示正确标题
            let stem = url.deletingPathExtension().lastPathComponent
            let safe = stem.isEmpty ? "game" : stem
            let tmp = FileManager.default.temporaryDirectory.appendingPathComponent("\(safe).zip")
            var archivePath = url.path
            do {
                try? FileManager.default.removeItem(at: tmp)
                try FileManager.default.copyItem(at: url, to: tmp)
                archivePath = tmp.path
            } catch {
                // 拷贝失败（例如已在沙盒内）则直接使用原路径
            }
            if scoped { url.stopAccessingSecurityScopedResource() }
            // 先用 Foundation 确保游戏库目录存在（避免 C++ 侧在沙盒里逐级创建目录出问题）
            try? FileManager.default.createDirectory(atPath: root, withIntermediateDirectories: true)
            var err: NSString?
            VGLog.write("import: start \(archivePath) -> \(root)")
            let ok = VGImportArchive(archivePath, root, &err)
            VGLog.write("import: done ok=\(ok) err=\((err as String?) ?? "")")
            if archivePath == tmp.path {
                try? FileManager.default.removeItem(at: tmp)
            }
            DispatchQueue.main.async {
                self.importing = false
                if ok {
                    self.status = nil
                    self.reload()
                } else {
                    self.status = "导入失败：\((err as String?) ?? "未知错误")"
                }
            }
        }
    }
}

struct LibraryView: View {
    @StateObject private var model = LibraryModel()
    @State private var showImporter = false
    @State private var activeGame: ActiveGame?

    var body: some View {
        NavigationStack {
            List {
                if model.games.isEmpty {
                    Section {
                        Text("还没有游戏。点右上角「+」选择 ZIP 压缩包，或在「文件」App 里把压缩包分享到 VGEmu。")
                            .foregroundStyle(.secondary)
                    }
                }
                ForEach(model.games) { g in
                    HStack(spacing: 12) {
                        Button {
                            activeGame = ActiveGame(game: g, useCn: GameLaunchMode.useCn(for: g.root))
                        } label: {
                            HStack {
                                VStack(alignment: .leading, spacing: 4) {
                                    Text(g.title)
                                        .font(.headline)
                                    Text(g.engine.isEmpty ? "未识别引擎" : "引擎：\(g.engine)")
                                        .font(.caption)
                                        .foregroundStyle(.secondary)
                                }
                                Spacer()
                                if g.engine.isEmpty {
                                    Image(systemName: "exclamationmark.triangle")
                                        .foregroundStyle(.orange)
                                } else {
                                    Image(systemName: "play.circle.fill")
                                        .font(.title2)
                                }
                            }
                        }
                        .buttonStyle(.plain)
                        Menu {
                            Button {
                                GameLaunchMode.setUseCn(true, for: g.root)
                                model.objectWillChange.send()
                            } label: {
                                Label("运行汉化版（汉化补丁）", systemImage: GameLaunchMode.useCn(for: g.root) ? "checkmark" : "")
                            }
                            Button {
                                GameLaunchMode.setUseCn(false, for: g.root)
                                model.objectWillChange.send()
                            } label: {
                                Label("运行原版（日文）", systemImage: GameLaunchMode.useCn(for: g.root) ? "" : "checkmark")
                            }
                        } label: {
                            VStack(spacing: 2) {
                                Image(systemName: "gearshape")
                                Text(GameLaunchMode.useCn(for: g.root) ? "汉化" : "原版")
                                    .font(.caption2)
                            }
                            .foregroundStyle(.secondary)
                        }
                    }
                }
            }
            .navigationTitle("VGEmu")
            .toolbar {
                ToolbarItem(placement: .navigationBarTrailing) {
                    Button {
                        showImporter = true
                    } label: {
                        Image(systemName: "plus")
                    }
                }
            }
            .overlay {
                if model.importing {
                    ProgressView(model.status ?? "导入中…")
                        .padding(20)
                        .background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: 12))
                } else if let s = model.status {
                    VStack {
                        Spacer()
                        Text(s)
                            .font(.footnote)
                            .padding(12)
                            .background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: 10))
                            .padding(.bottom, 24)
                    }
                }
            }
        }
        .fullScreenCover(item: $activeGame) { a in
            GameScreen(game: a.game, useCn: a.useCn)
        }
        .fileImporter(isPresented: $showImporter, allowedContentTypes: [.zip], allowsMultipleSelection: false) { result in
            if case .success(let urls) = result, let u = urls.first {
                model.importArchive(u)
            }
        }
        .onOpenURL { url in
            model.importArchive(url)
        }
        .onAppear { model.reload() }
    }
}
