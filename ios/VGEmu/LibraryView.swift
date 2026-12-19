// VGEmu iOS — 游戏库（卡牌网格 + 自定义封面：App 既是解压器又是启动器）
import SwiftUI
import PhotosUI
import UIKit
import UniformTypeIdentifiers

struct LibraryItem: Identifiable, Hashable {
    let id = UUID()
    let title: String
    let root: String
    let engine: String

    var engineName: String {
        switch engine.lowercased() {
        case "cmvs": return "CMVS"
        case "krkr": return "KiriKiri"
        case "ons": return "ONScripter"
        case "tyrano": return "TyranoScript"
        case "generic": return "通用模式"
        case "siglus": return "SiglusEngine"
        case "cs2": return "CatSystem2"
        case "krkrz": return "KiriKiri Z"
        case "sys4": return "System4"
        case "sys35": return "System35"
        case "artemis": return "Artemis Engine"
        case "bgi": return "BGI / Ethornell"
        case "pac": return "CRYSTALiA PAC"
        case "": return "未识别引擎"
        default: return engine.uppercased()
        }
    }

    var engineTint: Color {
        switch engine.lowercased() {
        case "cmvs": return Color(red: 0.86, green: 0.32, blue: 0.52)
        case "krkr": return Color(red: 0.30, green: 0.55, blue: 0.95)
        case "ons": return Color(red: 0.93, green: 0.60, blue: 0.20)
        case "tyrano": return Color(red: 0.18, green: 0.70, blue: 0.62)
        case "generic": return Color(red: 0.45, green: 0.50, blue: 0.62)
        case "siglus": return Color(red: 0.78, green: 0.36, blue: 0.30)
        case "cs2": return Color(red: 0.72, green: 0.45, blue: 0.85)
        case "krkrz": return Color(red: 0.25, green: 0.45, blue: 0.80)
        case "sys4": return Color(red: 0.85, green: 0.55, blue: 0.20)
        case "sys35": return Color(red: 0.55, green: 0.62, blue: 0.25)
        case "artemis": return Color(red: 0.80, green: 0.38, blue: 0.66)
        case "bgi": return Color(red: 0.36, green: 0.62, blue: 0.70)
        case "pac": return Color(red: 0.90, green: 0.52, blue: 0.30)
        default: return Color(red: 0.55, green: 0.55, blue: 0.60)
        }
    }
}

struct ActiveGame: Identifiable {
    let id = UUID()
    let game: LibraryItem
    let useCn: Bool
}

struct PatchEntry: Identifiable, Hashable {
    let id: String
    let name: String
    let kind: String
    let path: String
    let priority: Int

    var icon: String {
        switch kind {
        case "汉化补丁": return "character.book.closed.fill"
        case "字体补丁": return "textformat"
        case "修正补丁": return "wrench.and.screwdriver.fill"
        case "升级补丁": return "arrow.up.circle.fill"
        case "覆盖文件": return "square.stack.3d.up.fill"
        default: return "doc.zipper"
        }
    }
}

struct PatchInventory: Hashable {
    let entries: [PatchEntry]

    var chineseCount: Int { entries.filter { $0.kind == "汉化补丁" }.count }
    var originalCount: Int { entries.filter { $0.kind == "原版资源" }.count }
    var overlayCount: Int { entries.filter { $0.kind == "覆盖文件" }.count }
    var summary: String {
        if entries.isEmpty { return "未发现外置补丁，按原版资源启动" }
        return "发现 \(entries.count) 个补丁/覆盖文件 · 汉化 \(chineseCount) · 覆盖 \(overlayCount)"
    }

    var detail: String {
        if entries.isEmpty { return "未发现汉化、字体、修正或升级补丁。游戏内补丁选项仍由游戏自己管理。" }
        return "启动时由引擎按目录优先级读取；此处只显示文件状态，不替换或覆盖游戏内补丁设置。"
    }

    static func scan(root: String) -> PatchInventory {
        let fm = FileManager.default
        guard let e = fm.enumerator(at: URL(fileURLWithPath: root), includingPropertiesForKeys: [.isRegularFileKey, .fileSizeKey], options: [.skipsHiddenFiles]) else {
            return PatchInventory(entries: [])
        }
        let patchExtensions = Set(["evb", "chs", "xdelta", "ips", "patch"])
        var result: [PatchEntry] = []
        for case let url as URL in e {
            if result.count >= 96 { break }
            let name = url.lastPathComponent
            let lower = name.lowercased()
            let ext = url.pathExtension.lowercased()
            let namedOverlay = lower.hasPrefix("patch") || lower.hasPrefix("root.pfs.") || lower.hasPrefix("chs.") || lower.contains(".chs.") || lower.contains("汉化") || lower.contains("translation") || lower.contains("chinese")
            let namedPatch = lower.contains("patch") || lower.contains("font") || lower.contains("字库") || lower.contains("字体") || lower.contains("修正") || lower.contains("hotfix") || lower.contains("update") || lower.contains("升级")
            guard patchExtensions.contains(ext) || namedOverlay || namedPatch else { continue }
            let relative = url.path.replacingOccurrences(of: root, with: "").trimmingCharacters(in: CharacterSet(charactersIn: "/\\"))
            let kind: String
            if lower.contains("chs") || lower.contains("cn") || lower.contains("汉化") || lower.contains("translation") || lower.contains("chinese") {
                kind = "汉化补丁"
            } else if lower.contains("font") || lower.contains("字库") || lower.contains("字体") {
                kind = "字体补丁"
            } else if lower.contains("fix") || lower.contains("修正") || lower.contains("hotfix") {
                kind = "修正补丁"
            } else if lower.contains("update") || lower.contains("升级") || lower.contains("patch") {
                kind = "升级补丁"
            } else {
                kind = "覆盖文件"
            }
            result.append(PatchEntry(id: relative, name: name, kind: kind, path: relative, priority: 0))
        }
        return PatchInventory(entries: result.sorted { lhs, rhs in
            lhs.name.localizedStandardCompare(rhs.name) == .orderedAscending
        })
    }
}

enum GameLaunchMode {
    // 每个游戏单独记住启动方式：true = 汉化版（mai/sc + mai/pic），false = 原版日文
    // 未单独设置过的游戏使用「设置 → 默认启动模式」（仅默认值，可被单游戏菜单覆盖）
    static func useCn(for root: String) -> Bool {
        let key = "vgemu.useCn." + root
        if UserDefaults.standard.object(forKey: key) == nil { return VGSettings.defaultUseCn }
        return UserDefaults.standard.bool(forKey: key)
    }
    static func setUseCn(_ v: Bool, for root: String) {
        UserDefaults.standard.set(v, forKey: "vgemu.useCn." + root)
    }
    /// 该游戏是否已有单独覆盖（true = 菜单切换过，不再跟随全局默认启动模式）
    static func hasOverride(for root: String) -> Bool {
        UserDefaults.standard.object(forKey: "vgemu.useCn." + root) != nil
    }
    /// 清除单游戏覆盖，恢复跟随「设置 → 默认启动模式」
    static func clearOverride(for root: String) {
        UserDefaults.standard.removeObject(forKey: "vgemu.useCn." + root)
    }
    /// 全局默认启动模式（设置界面读写，仅作默认值）
    static var defaultUseCn: Bool {
        get { VGSettings.defaultUseCn }
        set {
            UserDefaults.standard.set(newValue, forKey: VGSettingsKey.defaultUseCn)
            VGSettings.notifyChange()
        }
    }
}

// 自定义封面存储：Documents/Library/.covers/<FNV1a(root)>.jpg（3:4 竖版，600×800）
final class CoverStore {
    static let shared = CoverStore()
    let dir: String
    private let cache = NSCache<NSString, UIImage>()

    private init() {
        let docs = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
        dir = docs.appendingPathComponent("Library/.covers").path
        try? FileManager.default.createDirectory(atPath: dir, withIntermediateDirectories: true)
        cache.countLimit = 64
    }

    private func key(for root: String) -> String {
        // FNV-1a 64，稳定且与路径一一对应
        var h: UInt64 = 0xcbf29ce484222325
        for b in root.utf8 {
            h ^= UInt64(b)
            h = h &* 0x100000001b3
        }
        return String(h, radix: 16)
    }

    func path(for root: String) -> String { dir + "/" + key(for: root) + ".jpg" }

    func hasCover(_ root: String) -> Bool {
        cache.object(forKey: key(for: root) as NSString) != nil || FileManager.default.fileExists(atPath: path(for: root))
    }

    func image(for root: String) -> UIImage? {
        let k = key(for: root) as NSString
        if let hit = cache.object(forKey: k) { return hit }
        guard let img = UIImage(contentsOfFile: path(for: root)) else { return nil }
        cache.setObject(img, forKey: k)
        return img
    }

    // 居中裁成 3:4 后缩到 600×800 存 JPEG
    @discardableResult
    func save(image: UIImage, for root: String) -> Bool {
        let target = CGSize(width: 600, height: 800)
        let src = image
        let scale = max(target.width / max(src.size.width, 1), target.height / max(src.size.height, 1))
        let drawSize = CGSize(width: src.size.width * scale, height: src.size.height * scale)
        let origin = CGPoint(x: (target.width - drawSize.width) / 2, y: (target.height - drawSize.height) / 2)
        let fmt = UIGraphicsImageRendererFormat()
        fmt.scale = 1
        fmt.opaque = true
        let out = UIGraphicsImageRenderer(size: target, format: fmt).image { ctx in
            UIColor.black.setFill()
            ctx.fill(CGRect(origin: .zero, size: target))
            src.draw(in: CGRect(origin: origin, size: drawSize))
        }
        guard let data = out.jpegData(compressionQuality: 0.86) else { return false }
        do {
            try data.write(to: URL(fileURLWithPath: path(for: root)), options: .atomic)
            cache.setObject(out, forKey: key(for: root) as NSString)
            return true
        } catch {
            return false
        }
    }

    func remove(_ root: String) {
        cache.removeObject(forKey: key(for: root) as NSString)
        try? FileManager.default.removeItem(atPath: path(for: root))
    }
}

final class LibraryModel: ObservableObject {
    @Published var games: [LibraryItem] = []
    @Published var covers: [String: UIImage] = [:]
    @Published var patchInfo: [String: PatchInventory] = [:]
    @Published var importing = false
    @Published var status: String?
    @Published var importProgress: String = "导入中…"
    @Published var needPassword: String?   // 正在等用户输入密码的压缩包路径
    @Published var passwordError: String?
    let libraryRoot: String
    private var lastArchive: String?
    private var lastArchiveURLs: [URL] = []   // 上次导入的压缩包（分卷时包含全部 part）
    private var layerPasswords: [Int: String] = [:]
    private var passwordDepth = 1

    func cancelPassword() {
        layerPasswords.removeAll()
        passwordDepth = 1
        needPassword = nil
    }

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
        var cov: [String: UIImage] = [:]
        for d in raw {
            guard let title = d["title"] as? String, let path = d["path"] as? String else { continue }
            let engine = d["engine"] as? String ?? ""
            out.append(LibraryItem(title: title, root: path, engine: engine))
            if let img = CoverStore.shared.image(for: path) { cov[path] = img }
        }
        games = out
        covers = cov
        patchInfo = Dictionary(uniqueKeysWithValues: out.map { ($0.root, PatchInventory.scan(root: $0.root)) })
        for game in out {
            let audit = patchInfo[game.root] ?? PatchInventory(entries: [])
            let names = audit.entries.prefix(24).map { "\($0.kind):\($0.path)@\($0.priority)" }.joined(separator: ",")
            let namesText = names.isEmpty ? "none" : names
            VGLog.write("patch-scan title=\(game.title) root=\(game.root) total=\(audit.entries.count) files=\(namesText)")
        }
    }

    func setCover(image: UIImage, for game: LibraryItem) {
        if CoverStore.shared.save(image: image, for: game.root) {
            covers[game.root] = CoverStore.shared.image(for: game.root) ?? image
        }
    }

    func removeCover(for game: LibraryItem) {
        CoverStore.shared.remove(game.root)
        covers.removeValue(forKey: game.root)
    }

    func deleteGame(_ game: LibraryItem) {
        let dir = libraryRoot + "/" + game.title
        try? FileManager.default.removeItem(atPath: dir)
        CoverStore.shared.remove(game.root)
        reload()
    }

    /// 从多选/单选的压缩包里找出「主卷」：xxx.part1.rar（part 序号最小）/ 老式 xxx.rar（非 partN）
    static func volumeMain(_ urls: [URL]) -> URL? {
        if urls.isEmpty { return nil }
        var best: (Int, Int)? = nil
        for (i, u) in urls.enumerated() {
            let n = u.lastPathComponent.lowercased()
            if let r = n.range(of: "part[0-9]+", options: .regularExpression) {
                if let num = Int(n[r].dropFirst(4)) {
                    if best == nil || num < best!.0 { best = (num, i) }
                }
            }
        }
        if let b = best { return urls[b.1] }
        for u in urls {
            let n = u.lastPathComponent.lowercased()
            if n.hasSuffix(".rar") && !n.contains(".part") { return u }
        }
        return urls.first
    }

    func importArchive(_ url: URL, password: String = "") {
        importArchives([url], password: password)
    }

    /// 导入压缩包（支持分卷：把所有 part 一起传入，拷贝到同一临时目录后由 unrar 自动切卷）
    func importArchives(_ urls: [URL], password: String = "") {
        if importing || urls.isEmpty { return }
        importing = true
        status = nil
        passwordError = nil
        needPassword = nil
        lastArchiveURLs = urls
        lastArchive = (LibraryModel.volumeMain(urls) ?? urls[0]).path
        if password.isEmpty { cancelPassword() }
        else { layerPasswords[passwordDepth] = password }
        let credentials = layerPasswords
        let mainName = (LibraryModel.volumeMain(urls) ?? urls[0]).lastPathComponent
        importProgress = password.isEmpty ? "正在导入 \(mainName)…" : "正在用密码解压 \(mainName)…"
        let root = libraryRoot
        DispatchQueue.global(qos: .userInitiated).async {
            let fm = FileManager.default
            do {
                if try LayeredImport.run(urls, root: URL(fileURLWithPath: root), passwords: credentials, progress: { message in
                    DispatchQueue.main.async { self.importProgress = message }
                }) {
                    DispatchQueue.main.async {
                        self.importing = false
                        self.cancelPassword()
                        self.reload()
                    }
                    return
                }
            } catch LayeredImport.Failure.password(let depth) {
                DispatchQueue.main.async {
                    self.importing = false
                    self.passwordDepth = depth
                    self.passwordError = credentials.isEmpty ? "第 \(depth) 层需要密码" : "第 \(depth) 层密码不符或文件损坏"
                    self.needPassword = urls[0].path
                }
                return
            } catch {
                DispatchQueue.main.async {
                    self.importing = false
                    self.cancelPassword()
                    self.status = "导入失败：\(ChineseError.map(error))"
                }
                return
            }
            let tmpDir = fm.temporaryDirectory.appendingPathComponent("VGImport-\(UUID().uuidString)")
            try? fm.createDirectory(at: tmpDir, withIntermediateDirectories: true)
            var localURLs: [URL] = []
            for u in urls {
                let scoped = u.startAccessingSecurityScopedResource()
                let dst = tmpDir.appendingPathComponent(u.lastPathComponent)
                do {
                    try fm.copyItem(at: u, to: dst)
                    localURLs.append(dst)
                } catch {
                    // 拷贝失败（例如已在沙盒内）则直接使用原路径
                    localURLs.append(u)
                }
                if scoped { u.stopAccessingSecurityScopedResource() }
            }
            // 只选了一个分卷 part 时，尝试把同目录下的其它 part 也拷进来（能读到该目录时才有效）
            if localURLs.count == 1, let only = urls.first {
                let name = only.lastPathComponent.lowercased()
                if let r = name.range(of: "part[0-9]+", options: .regularExpression) {
                    let prefix = String(name[..<r.lowerBound])
                    let suffix = String(name[r.upperBound...])
                    let dir = only.deletingLastPathComponent()
                    let scopedDir = dir.startAccessingSecurityScopedResource()
                    if let items = try? fm.contentsOfDirectory(at: dir, includingPropertiesForKeys: nil) {
                        for it in items {
                            let n = it.lastPathComponent.lowercased()
                            if n == name || !n.hasPrefix(prefix) || !n.hasSuffix(suffix) { continue }
                            let dst = tmpDir.appendingPathComponent(it.lastPathComponent)
                            if !fm.fileExists(atPath: dst.path), (try? fm.copyItem(at: it, to: dst)) != nil {
                                localURLs.append(dst)
                            }
                        }
                    }
                    if scopedDir { dir.stopAccessingSecurityScopedResource() }
                }
            }
            let mainLocal = LibraryModel.volumeMain(localURLs) ?? localURLs[0]
            let archivePath = mainLocal.path
            try? fm.createDirectory(atPath: root, withIntermediateDirectories: true)
            var err: NSString?
            VGLog.write("import: start \(archivePath) parts=\(localURLs.count) -> \(root) pwd=\(password.isEmpty ? "no" : "yes")")
            let st = VGImportArchiveEx(archivePath, root, password.isEmpty ? nil : password, &err)
            VGLog.write("import: done status=\(st.rawValue) err=\((err as String?) ?? "")")
            try? fm.removeItem(at: tmpDir)
            DispatchQueue.main.async {
                self.importing = false
                self.cancelPassword()
                switch st {
                case .ok:
                    self.status = nil
                    self.reload()
                case .needPassword, .badPassword:
                    // 弹出密码框（记住上次的压缩包列表，用户输入后重试）
                    self.needPassword = urls.first?.path ?? archivePath
                    self.passwordError = (st == .badPassword) ? "密码不正确，请重试" : nil
                default:
                    let raw = (err as String?) ?? ""
                    var msg = ChineseError.map(raw)
                    if raw.contains("分卷") || raw.contains("EOPEN") || raw.contains("part") || raw.contains("volume") {
                        msg += "（分卷压缩包请把所有 part 一起选中导入）"
                    }
                    self.status = "导入失败：\(msg)"
                }
            }
        }
    }

    // 密码框确认后调用
    func retryWithPassword(_ pwd: String) {
        if !lastArchiveURLs.isEmpty {
            importArchives(lastArchiveURLs, password: pwd)
            return
        }
        guard let path = lastArchive else { return }
        importArchive(URL(fileURLWithPath: path), password: pwd)
    }
}

struct GameCardView: View {
    let game: LibraryItem
    let cover: UIImage?
    let useCn: Bool
    let hasCnOverride: Bool
    let defaultUseCn: Bool
    let onLaunch: () -> Void
    let onPickPhoto: () -> Void
    let onPickFile: () -> Void
    let onRemoveCover: () -> Void
    let onToggleCn: (Bool) -> Void
    let onResetCn: () -> Void
    let onDelete: () -> Void

    var body: some View {
        Color.clear
            .aspectRatio(3.0 / 4.0, contentMode: .fit)
            .overlay(
                ZStack(alignment: .bottom) {
                    // 封面 / 默认占位
                    if let cover {
                        Image(uiImage: cover)
                            .resizable()
                            .scaledToFill()
                    } else {
                        LinearGradient(colors: [game.engineTint.opacity(0.85), game.engineTint.opacity(0.35), Color.black.opacity(0.85)],
                                       startPoint: .topLeading, endPoint: .bottomTrailing)
                        VStack(spacing: 8) {
                            Image(systemName: game.engine.isEmpty ? "questionmark.square.dashed" : "gamecontroller.fill")
                                .font(.system(size: 38, weight: .semibold))
                                .foregroundStyle(.white.opacity(0.85))
                            Text(game.engineName)
                                .font(.caption.weight(.semibold))
                                .foregroundStyle(.white.opacity(0.75))
                        }
                        .offset(y: -28)
                    }
                    LinearGradient(colors: [.black.opacity(0.0), .black.opacity(0.72)], startPoint: .center, endPoint: .bottom)
                    VStack(alignment: .leading, spacing: 6) {
                        Text(game.title)
                            .font(.subheadline.weight(.semibold))
                            .foregroundStyle(.white)
                            .lineLimit(2)
                            .minimumScaleFactor(0.8)
                            .multilineTextAlignment(.leading)
                        HStack(spacing: 6) {
                            Text(game.engineName)
                                .font(.caption2.weight(.bold))
                                .padding(.horizontal, 6)
                                .padding(.vertical, 2)
                                .background(game.engineTint.opacity(0.9), in: Capsule())
                                .foregroundStyle(.white)
                            if !game.engine.isEmpty {
                                Text(useCn ? "汉化" : "原版")
                                    .font(.caption2.weight(.semibold))
                                    .padding(.horizontal, 6)
                                    .padding(.vertical, 2)
                                    .background(.white.opacity(0.22), in: Capsule())
                                    .foregroundStyle(.white)
                            }
                        }
                    }
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .padding(10)
                }
            )
            .clipShape(RoundedRectangle(cornerRadius: 16, style: .continuous))
            .overlay(
                RoundedRectangle(cornerRadius: 16, style: .continuous)
                    .strokeBorder(.white.opacity(0.14), lineWidth: 1)
            )
            .contentShape(RoundedRectangle(cornerRadius: 16, style: .continuous))
            .onTapGesture { onLaunch() }
            .overlay(alignment: .topTrailing) {
                Menu {
                    menuItems
                } label: {
                    Image(systemName: "ellipsis.circle.fill")
                        .font(.title3)
                        .foregroundStyle(.white.opacity(0.92), .black.opacity(0.45))
                        .frame(width: 44, height: 44)   // 点击区 ≥ 44×44pt
                        .contentShape(Rectangle())
                }
                .accessibilityLabel("游戏菜单")
            }
            .contextMenu { menuItems }
            .shadow(color: .black.opacity(0.28), radius: 10, x: 0, y: 6)
    }

    @ViewBuilder private var menuItems: some View {
        Button { onLaunch() } label: { Label("开始游戏", systemImage: "play.fill") }
        if !game.engine.isEmpty {
            Divider()
            Button { onToggleCn(true) } label: { Label("运行汉化版（汉化补丁）", systemImage: useCn ? "checkmark.circle.fill" : "circle") }
            Button { onToggleCn(false) } label: { Label("运行原版（日文）", systemImage: useCn ? "circle" : "checkmark.circle.fill") }
            if hasCnOverride {
                Button { onResetCn() } label: { Label("跟随默认启动模式（当前：\(defaultUseCn ? "汉化优先" : "原版日文")）", systemImage: "arrow.uturn.backward") }
            }
        }
        Divider()
        Button { onPickPhoto() } label: { Label("从相册选择封面", systemImage: "photo.on.rectangle") }
        Button { onPickFile() } label: { Label("从文件选择封面", systemImage: "folder") }
        if cover != nil {
            Button { onRemoveCover() } label: { Label("恢复默认封面", systemImage: "arrow.uturn.backward") }
        }
        Divider()
        Button(role: .destructive) { onDelete() } label: { Label("从库中删除", systemImage: "trash") }
    }
}

private struct LegacyLibraryView: View {
    @StateObject private var model = LibraryModel()
    @State private var showImporter = false
    @State private var activeGame: ActiveGame?
    @State private var coverTarget: LibraryItem?
    @State private var photoItem: PhotosPickerItem?
    @State private var showPhotoPicker = false
    @State private var fileCoverTarget: LibraryItem?
    @State private var showFileCoverImporter = false
    @State private var deleteTarget: LibraryItem?
    @State private var passwordInput = ""
    @State private var showPasswordAlert = false
    @State private var showSettings = false

    private static let importTypes: [UTType] = {
        var t: [UTType] = [.data, .zip] // 数字分卷与改后缀的归档
        for ext in ["rar", "7z", "tar", "gz", "tgz", "bz2", "xz", "lzma", "zip"] {
            if let u = UTType(filenameExtension: ext), !t.contains(u) { t.append(u) }
        }
        return t
    }()

    private let columns = [GridItem(.adaptive(minimum: 168, maximum: 260), spacing: 18)]

    var body: some View {
        NavigationStack {
            ZStack {
                LinearGradient(colors: [Color(red: 0.07, green: 0.06, blue: 0.12), Color(red: 0.14, green: 0.08, blue: 0.16)],
                               startPoint: .top, endPoint: .bottom)
                    .ignoresSafeArea()
                if model.games.isEmpty {
                    VStack(spacing: 14) {
                        Image(systemName: "square.grid.2x2")
                            .font(.system(size: 52, weight: .light))
                            .foregroundStyle(.white.opacity(0.5))
                        Text("还没有游戏")
                            .font(.title3.weight(.semibold))
                            .foregroundStyle(.white.opacity(0.9))
                        Text("点右上角「+」导入压缩包。7z 分卷请同时选择 .001、.002 等全部文件，导入后直接从游戏库启动。")
                            .font(.footnote)
                            .foregroundStyle(.white.opacity(0.6))
                            .multilineTextAlignment(.center)
                            .padding(.horizontal, 40)
                    }
                } else {
                    ScrollView {
                        LazyVGrid(columns: columns, spacing: 20) {
                            ForEach(model.games) { g in
                                GameCardView(
                                    game: g,
                                    cover: model.covers[g.root],
                                    useCn: GameLaunchMode.useCn(for: g.root),
                                    hasCnOverride: GameLaunchMode.hasOverride(for: g.root),
                                    defaultUseCn: GameLaunchMode.defaultUseCn,
                                    onLaunch: {
                                        activeGame = ActiveGame(game: g, useCn: GameLaunchMode.useCn(for: g.root))
                                    },
                                    onPickPhoto: {
                                        coverTarget = g
                                        showPhotoPicker = true
                                    },
                                    onPickFile: {
                                        fileCoverTarget = g
                                        showFileCoverImporter = true
                                    },
                                    onRemoveCover: { model.removeCover(for: g) },
                                    onToggleCn: { v in
                                        GameLaunchMode.setUseCn(v, for: g.root)
                                        model.objectWillChange.send()
                                    },
                                    onResetCn: {
                                        GameLaunchMode.clearOverride(for: g.root)
                                        model.objectWillChange.send()
                                    },
                                    onDelete: { deleteTarget = g }
                                )
                            }
                        }
                        .padding(.horizontal, 18)
                        .padding(.top, 10)
                        .padding(.bottom, 30)
                    }
                }
            }
            .navigationTitle("VGEmu")
            .navigationBarTitleDisplayMode(.inline)
            .toolbarColorScheme(.dark, for: .navigationBar)
            .toolbar {
                ToolbarItem(placement: .navigationBarTrailing) {
                    Button {
                        showSettings = true
                    } label: {
                        Label("设置", systemImage: "gearshape").labelStyle(.iconOnly)
                    }
                    .frame(minWidth: 44, minHeight: 44)
                    .accessibilityLabel("设置")
                }
                ToolbarItem(placement: .navigationBarTrailing) {
                    Button {
                        showImporter = true
                    } label: {
                        Label("导入压缩包", systemImage: "plus").labelStyle(.titleAndIcon)
                    }
                    .accessibilityLabel("导入压缩包")
                }
            }
            .overlay {
                if model.importing {
                    VStack(spacing: 12) {
                        ProgressView()
                            .scaleEffect(1.2)
                        Text(model.importProgress)
                            .font(.footnote)
                    }
                    .padding(22)
                    .background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: 14))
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
        .sheet(isPresented: $showSettings) {
            SettingsView()
        }
        .onChange(of: showSettings) { showing in
            // 关闭设置后刷新卡片：默认启动模式（仅默认值）可能已变化
            if !showing { model.objectWillChange.send() }
        }
        .fileImporter(isPresented: $showImporter, allowedContentTypes: Self.importTypes, allowsMultipleSelection: true) { result in
            if case .success(let urls) = result, !urls.isEmpty {
                model.importArchives(urls)
            }
        }
        .photosPicker(isPresented: $showPhotoPicker, selection: $photoItem, matching: .images)
        .onChange(of: photoItem) { item in
            guard let item, let target = coverTarget else { return }
            coverTarget = nil
            photoItem = nil
            item.loadTransferable(type: Data.self) { res in
                if case .success(let data?) = res, let img = UIImage(data: data) {
                    DispatchQueue.main.async { model.setCover(image: img, for: target) }
                }
            }
        }
        .fileImporter(isPresented: $showFileCoverImporter, allowedContentTypes: [.image], allowsMultipleSelection: false) { result in
            guard let target = fileCoverTarget else { return }
            fileCoverTarget = nil
            if case .success(let urls) = result, let u = urls.first {
                let scoped = u.startAccessingSecurityScopedResource()
                defer { if scoped { u.stopAccessingSecurityScopedResource() } }
                if let data = try? Data(contentsOf: u), let img = UIImage(data: data) {
                    model.setCover(image: img, for: target)
                }
            }
        }
        .confirmationDialog("从库中删除「\(deleteTarget?.title ?? "")」？",
                            isPresented: Binding(get: { deleteTarget != nil }, set: { if !$0 { deleteTarget = nil } }),
                            titleVisibility: .visible) {
            Button("删除", role: .destructive) {
                if let g = deleteTarget { model.deleteGame(g) }
                deleteTarget = nil
            }
            Button("取消", role: .cancel) { deleteTarget = nil }
        } message: {
            Text("会删除已解压的游戏文件（含存档目录），无法恢复。")
        }
        .alert(model.passwordError ?? "压缩包已加密", isPresented: Binding(get: { model.needPassword != nil }, set: { if !$0 { model.needPassword = nil } })) {
            SecureField("密码", text: $passwordInput)
            Button("确定") {
                let pwd = passwordInput
                passwordInput = ""
                model.retryWithPassword(pwd)
            }
            Button("取消", role: .cancel) { passwordInput = ""; model.cancelPassword() }
        } message: {
            Text("输入压缩包密码后重试（支持 zip / rar / 7z 加密）。")
        }
        .onOpenURL { url in
            model.importArchive(url)
        }
        .onAppear { model.reload() }
    }
}

enum LibrarySection: String, CaseIterable, Identifiable {
    case all = "全部游戏"
    case recent = "最近游玩"
    case favorites = "我的收藏"
    case statistics = "统计概览"

    var id: String { rawValue }
    var icon: String {
        switch self {
        case .all: return "square.grid.2x2.fill"
        case .recent: return "clock.fill"
        case .favorites: return "star.fill"
        case .statistics: return "chart.bar.fill"
        }
    }
}

enum LibraryFilter: String, CaseIterable, Identifiable {
    case all = "全部"
    case translated = "有汉化"
    case original = "原版"
    case patched = "有补丁"

    var id: String { rawValue }
}

enum LibrarySort: String, CaseIterable, Identifiable {
    case recent = "最近添加"
    case title = "名称"
    case engine = "引擎"

    var id: String { rawValue }
}

private struct WarmGameCard: View {
    let game: LibraryItem
    let cover: UIImage?
    let patch: PatchInventory
    let useCn: Bool
    let favorite: Bool
    let onLaunch: () -> Void
    let onSelect: () -> Void
    let onToggleFavorite: () -> Void

    var body: some View {
        VStack(alignment: .leading, spacing: 10) {
            ZStack(alignment: .topTrailing) {
                    Group {
                        if let cover {
                            Image(uiImage: cover).resizable().scaledToFill()
                        } else {
                            LinearGradient(colors: [Color(red: 0.95, green: 0.76, blue: 0.63), Color(red: 0.70, green: 0.40, blue: 0.32)], startPoint: .topLeading, endPoint: .bottomTrailing)
                            VStack(spacing: 8) {
                                Image(systemName: "gamecontroller.fill")
                                    .font(.system(size: 30, weight: .medium))
                                Text(game.engineName).font(.caption.weight(.semibold))
                            }
                            .foregroundStyle(.white.opacity(0.86))
                        }
                    }
                    .frame(maxWidth: .infinity)
                    .aspectRatio(0.78, contentMode: .fit)
                    .clipped()
                    .overlay(alignment: .bottomLeading) {
                        LinearGradient(colors: [.clear, .black.opacity(0.78)], startPoint: .center, endPoint: .bottom)
                            .frame(height: 86)
                            .overlay(alignment: .bottomLeading) {
                                Text(game.title)
                                    .font(.subheadline.weight(.bold))
                                    .foregroundStyle(.white)
                                    .lineLimit(2)
                                    .padding(12)
                            }
                    }
                    Button(action: onToggleFavorite) {
                        Image(systemName: favorite ? "star.fill" : "star")
                            .font(.subheadline.weight(.bold))
                            .foregroundStyle(favorite ? Color(red: 0.98, green: 0.70, blue: 0.22) : .white)
                            .frame(width: 44, height: 44)
                            .background(.black.opacity(0.24), in: Circle())
                    }
                    .buttonStyle(.plain)
                    .accessibilityLabel(favorite ? "取消收藏" : "收藏游戏")
                    .padding(7)
                }
                .contentShape(RoundedRectangle(cornerRadius: 18, style: .continuous))
                .onTapGesture { onSelect() }
                .clipShape(RoundedRectangle(cornerRadius: 18, style: .continuous))
            .overlay(RoundedRectangle(cornerRadius: 18, style: .continuous).stroke(Color.white.opacity(0.45), lineWidth: 1))
            .shadow(color: Color(red: 0.44, green: 0.22, blue: 0.14).opacity(0.16), radius: 11, y: 5)

            HStack(spacing: 6) {
                Text(game.engineName)
                    .font(.caption.weight(.bold))
                    .foregroundStyle(Color(red: 0.57, green: 0.27, blue: 0.20))
                Spacer()
                Text(useCn ? "汉化" : "原版")
                    .font(.caption2.weight(.bold))
                    .foregroundStyle(useCn ? Color(red: 0.68, green: 0.30, blue: 0.22) : .secondary)
            }
            HStack(spacing: 5) {
                Circle().fill(patch.entries.isEmpty ? Color.gray.opacity(0.55) : Color.green).frame(width: 7, height: 7)
                Text(patch.entries.isEmpty ? "原版资源" : "补丁已发现")
                    .font(.caption2)
                    .foregroundStyle(.secondary)
                Spacer()
                Button(action: onLaunch) {
                    Label("继续", systemImage: "play.fill")
                        .font(.caption.weight(.semibold))
                        .foregroundStyle(.white)
                        .padding(.horizontal, 10)
                        .padding(.vertical, 7)
                        .background(Color(red: 0.74, green: 0.34, blue: 0.25), in: Capsule())
                }
                .buttonStyle(.plain)
                .accessibilityLabel("开始游戏")
            }
        }
    }
}

private struct GameDetailView: View {
    let game: LibraryItem
    let cover: UIImage?
    let patch: PatchInventory
    let useCn: Bool
    let favorite: Bool
    let onLaunch: () -> Void
    let onToggleFavorite: () -> Void
    let onToggleMode: (Bool) -> Void
    let onPickCover: () -> Void
    let onPickFile: () -> Void
    let onDelete: () -> Void

    var body: some View {
        NavigationStack {
            ScrollView {
                VStack(alignment: .leading, spacing: 18) {
                    HStack(alignment: .top, spacing: 16) {
                        Group {
                            if let cover { Image(uiImage: cover).resizable().scaledToFill() }
                            else { LinearGradient(colors: [game.engineTint, game.engineTint.opacity(0.45)], startPoint: .topLeading, endPoint: .bottomTrailing) }
                        }
                        .frame(width: 120, height: 160)
                        .clipShape(RoundedRectangle(cornerRadius: 16, style: .continuous))
                        VStack(alignment: .leading, spacing: 8) {
                            Text(game.title).font(.title2.weight(.bold)).foregroundStyle(Color(red: 0.26, green: 0.16, blue: 0.12))
                            Label(game.engineName, systemImage: "cpu").font(.subheadline).foregroundStyle(.secondary)
                            Text(patch.summary).font(.caption).foregroundStyle(.secondary)
                            Button(action: onLaunch) {
                                Label("继续游戏", systemImage: "play.fill")
                                    .font(.headline)
                                    .foregroundStyle(.white)
                                    .frame(maxWidth: .infinity)
                                    .padding(.vertical, 12)
                                    .background(Color(red: 0.74, green: 0.34, blue: 0.25), in: RoundedRectangle(cornerRadius: 12))
                            }
                            .buttonStyle(.plain)
                        }
                    }
                    HStack(spacing: 10) {
                        Button(action: onToggleFavorite) {
                            Label(favorite ? "已收藏" : "收藏", systemImage: favorite ? "star.fill" : "star")
                                .frame(maxWidth: .infinity).padding(.vertical, 10)
                                .background(Color(red: 0.98, green: 0.91, blue: 0.83), in: RoundedRectangle(cornerRadius: 10))
                        }
                        Button(action: onPickCover) {
                            Label("相册封面", systemImage: "photo")
                                .frame(maxWidth: .infinity).padding(.vertical, 10)
                                .background(Color(red: 0.98, green: 0.91, blue: 0.83), in: RoundedRectangle(cornerRadius: 10))
                        }
                        Button(action: onPickFile) {
                            Label("文件封面", systemImage: "folder")
                                .frame(maxWidth: .infinity).padding(.vertical, 10)
                                .background(Color(red: 0.98, green: 0.91, blue: 0.83), in: RoundedRectangle(cornerRadius: 10))
                        }
                    }
                    .buttonStyle(.plain)
                    .foregroundStyle(Color(red: 0.52, green: 0.25, blue: 0.18))
                    GroupBox("启动模式") {
                        VStack(alignment: .leading, spacing: 10) {
                            Picker("启动模式", selection: Binding(get: { useCn }, set: onToggleMode)) {
                                Text("汉化补丁").tag(true)
                                Text("原版资源").tag(false)
                            }
                            .pickerStyle(.segmented)
                            Text("外置模式只选择启动时使用的资源；游戏内补丁、脚本与画面设置仍由游戏自己处理。")
                                .font(.caption).foregroundStyle(.secondary)
                        }
                    }
                    GroupBox("补丁状态") {
                        VStack(alignment: .leading, spacing: 10) {
                            Text(patch.detail).font(.caption).foregroundStyle(.secondary)
                            if patch.entries.isEmpty {
                                Label("未检测到外置补丁", systemImage: "checkmark.circle")
                                    .foregroundStyle(.secondary)
                            } else {
                                ForEach(patch.entries.prefix(12)) { item in
                                    HStack(spacing: 8) {
                                        Image(systemName: item.icon).foregroundStyle(Color(red: 0.70, green: 0.33, blue: 0.24))
                                        VStack(alignment: .leading, spacing: 2) {
                                            Text(item.name).font(.subheadline).lineLimit(1)
                                            Text("\(item.kind) · 优先级 \(item.priority) · 已发现")
                                                .font(.caption2).foregroundStyle(.secondary)
                                        }
                                        Spacer()
                                        Image(systemName: "checkmark.circle.fill").foregroundStyle(.green)
                                    }
                                }
                                if patch.entries.count > 12 {
                                    Text("另有 \(patch.entries.count - 12) 个补丁文件，启动时按同样优先级处理。")
                                        .font(.caption).foregroundStyle(.secondary)
                                }
                            }
                        }
                    }
                    Text("补丁说明：汉化、字体、修正、升级与容器覆盖文件会显示在这里。游戏启动仍由核心引擎决定挂载顺序，外置设置不会替换游戏内补丁选项。")
                        .font(.footnote).foregroundStyle(.secondary)
                    Button(role: .destructive, action: onDelete) {
                        Label("从库中删除游戏", systemImage: "trash")
                            .frame(maxWidth: .infinity).padding(.vertical, 11)
                            .background(Color.red.opacity(0.08), in: RoundedRectangle(cornerRadius: 10))
                    }
                    .buttonStyle(.plain)
                    .accessibilityLabel("从库中删除游戏")
                }
                .padding(20)
            }
            .navigationTitle("游戏详情")
            .navigationBarTitleDisplayMode(.inline)
        }
    }
}

struct LibraryView: View {
    @StateObject private var model = LibraryModel()
    @State private var section: LibrarySection = .all
    @State private var filter: LibraryFilter = .all
    @State private var sort: LibrarySort = .recent
    @State private var query = ""
    @State private var selectedGame: LibraryItem?
    @State private var activeGame: ActiveGame?
    @State private var showImporter = false
    @State private var showSettings = false
    @State private var coverTarget: LibraryItem?
    @State private var photoItem: PhotosPickerItem?
    @State private var showPhotoPicker = false
    @State private var fileCoverTarget: LibraryItem?
    @State private var showFileCoverImporter = false
    @State private var deleteTarget: LibraryItem?
    @State private var passwordInput = ""

    private static let importTypes: [UTType] = {
        var t: [UTType] = [.data, .zip]
        for ext in ["rar", "7z", "tar", "gz", "tgz", "bz2", "xz", "lzma", "zip"] {
            if let u = UTType(filenameExtension: ext), !t.contains(u) { t.append(u) }
        }
        return t
    }()

    private var visibleGames: [LibraryItem] {
        var result = model.games
        switch section {
        case .all: break
        case .recent:
            if let last = VGSettings.lastPlayedRoot, let item = result.first(where: { $0.root == last }) { result = [item] }
            else { result = Array(result.prefix(6)) }
        case .favorites: result = result.filter { VGSettings.isFavorite($0.root) }
        case .statistics: result = []
        }
        if !query.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
            result = result.filter { $0.title.localizedCaseInsensitiveContains(query) || $0.engineName.localizedCaseInsensitiveContains(query) }
        }
        result = result.filter { game in
            let patch = model.patchInfo[game.root] ?? PatchInventory(entries: [])
            switch filter {
            case .all: return true
            case .translated: return GameLaunchMode.useCn(for: game.root)
            case .original: return !GameLaunchMode.useCn(for: game.root)
            case .patched: return !patch.entries.isEmpty
            }
        }
        switch sort {
        case .recent: break
        case .title: result.sort { $0.title.localizedStandardCompare($1.title) == .orderedAscending }
        case .engine: result.sort { $0.engineName.localizedStandardCompare($1.engineName) == .orderedAscending }
        }
        return result
    }

    private var lastPlayedGame: LibraryItem? {
        guard let root = VGSettings.lastPlayedRoot else { return nil }
        return model.games.first { $0.root == root }
    }

    var body: some View {
        NavigationSplitView {
            sidebar
        } detail: {
            libraryContent
        }
        .tint(Color(red: 0.69, green: 0.30, blue: 0.21))
        .background(Color(red: 0.99, green: 0.96, blue: 0.91))
        .sheet(item: $selectedGame) { game in
            GameDetailView(game: game,
                           cover: model.covers[game.root],
                           patch: model.patchInfo[game.root] ?? PatchInventory(entries: []),
                           useCn: GameLaunchMode.useCn(for: game.root),
                           favorite: VGSettings.isFavorite(game.root),
                           onLaunch: { launch(game) },
                           onToggleFavorite: { VGSettings.setFavorite(!VGSettings.isFavorite(game.root), root: game.root); model.objectWillChange.send() },
                           onToggleMode: { value in GameLaunchMode.setUseCn(value, for: game.root); model.objectWillChange.send() },
                           onPickCover: { coverTarget = game; showPhotoPicker = true },
                           onPickFile: { fileCoverTarget = game; showFileCoverImporter = true },
                           onDelete: { selectedGame = nil; deleteTarget = game })
        }
        .fullScreenCover(item: $activeGame) { active in
            GameScreen(game: active.game, useCn: active.useCn)
        }
        .sheet(isPresented: $showSettings) { SettingsView() }
        .onChange(of: showSettings) { isOpen in
            if !isOpen { model.objectWillChange.send() }
        }
        .fileImporter(isPresented: $showImporter, allowedContentTypes: Self.importTypes, allowsMultipleSelection: true) { result in
            if case .success(let urls) = result, !urls.isEmpty { model.importArchives(urls) }
        }
        .photosPicker(isPresented: $showPhotoPicker, selection: $photoItem, matching: .images)
        .onChange(of: photoItem) { item in
            guard let item, let target = coverTarget else { return }
            coverTarget = nil; photoItem = nil
            item.loadTransferable(type: Data.self) { result in
                if case .success(let data?) = result, let image = UIImage(data: data) {
                    DispatchQueue.main.async { model.setCover(image: image, for: target); model.objectWillChange.send() }
                }
            }
        }
        .fileImporter(isPresented: $showFileCoverImporter, allowedContentTypes: [.image], allowsMultipleSelection: false) { result in
            guard let target = fileCoverTarget else { return }
            fileCoverTarget = nil
            if case .success(let urls) = result, let url = urls.first {
                let scoped = url.startAccessingSecurityScopedResource(); defer { if scoped { url.stopAccessingSecurityScopedResource() } }
                if let data = try? Data(contentsOf: url), let image = UIImage(data: data) { model.setCover(image: image, for: target); model.objectWillChange.send() }
            }
        }
        .confirmationDialog("从库中删除「\(deleteTarget?.title ?? "")」？", isPresented: Binding(get: { deleteTarget != nil }, set: { if !$0 { deleteTarget = nil } }), titleVisibility: .visible) {
            Button("删除", role: .destructive) { if let target = deleteTarget { model.deleteGame(target) }; deleteTarget = nil }
            Button("取消", role: .cancel) { deleteTarget = nil }
        } message: { Text("会删除已解压的游戏文件（含存档目录），无法恢复。") }
        .alert(model.passwordError ?? "压缩包已加密", isPresented: Binding(get: { model.needPassword != nil }, set: { if !$0 { model.needPassword = nil } })) {
            SecureField("密码", text: $passwordInput)
            Button("确定") { let password = passwordInput; passwordInput = ""; model.retryWithPassword(password) }
            Button("取消", role: .cancel) { passwordInput = ""; model.cancelPassword() }
        } message: { Text("输入压缩包密码后重试（支持 zip / rar / 7z 加密）。") }
        .onOpenURL { model.importArchive($0) }
        .onAppear { model.reload() }
    }

    private var sidebar: some View {
        VStack(alignment: .leading, spacing: 18) {
            HStack(spacing: 10) {
                Image(systemName: "books.vertical.fill").font(.title2).foregroundStyle(Color(red: 0.70, green: 0.30, blue: 0.22))
                VStack(alignment: .leading, spacing: 2) {
                    Text("VGEmu").font(.title3.weight(.bold))
                    Text("我的游戏库").font(.caption).foregroundStyle(.secondary)
                }
            }
            .padding(.horizontal, 12)
            VStack(alignment: .leading, spacing: 5) {
                ForEach(LibrarySection.allCases) { item in
                    Button { section = item } label: {
                        Label(item.rawValue, systemImage: item.icon)
                            .font(.subheadline.weight(section == item ? .semibold : .regular))
                            .foregroundStyle(section == item ? Color(red: 0.56, green: 0.23, blue: 0.17) : .primary)
                            .frame(maxWidth: .infinity, alignment: .leading)
                            .padding(.horizontal, 12).padding(.vertical, 11)
                            .background(section == item ? Color(red: 0.96, green: 0.84, blue: 0.73) : .clear, in: RoundedRectangle(cornerRadius: 12))
                    }
                    .buttonStyle(.plain)
                }
            }
            Divider().padding(.horizontal, 12)
            VStack(alignment: .leading, spacing: 8) {
                Text("库状态").font(.caption.weight(.semibold)).foregroundStyle(.secondary).padding(.horizontal, 12)
                Label("游戏 \(model.games.count) 个", systemImage: "gamecontroller").font(.caption).foregroundStyle(.secondary).padding(.horizontal, 12)
                Label("补丁 \(model.patchInfo.values.filter { !$0.entries.isEmpty }.count) 个", systemImage: "square.stack.3d.up").font(.caption).foregroundStyle(.secondary).padding(.horizontal, 12)
            }
            Spacer()
            Button { showSettings = true } label: {
                Label("设置", systemImage: "gearshape.fill").frame(maxWidth: .infinity, alignment: .leading).padding(.horizontal, 12).padding(.vertical, 11)
            }
            .buttonStyle(.plain).foregroundStyle(.secondary)
            .accessibilityLabel("设置")
        }
        .padding(.top, 22).padding(.horizontal, 8).padding(.bottom, 14)
        .background(Color(red: 0.98, green: 0.93, blue: 0.87))
        .navigationSplitViewColumnWidth(min: 205, ideal: 225, max: 260)
    }

    private var libraryContent: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 20) {
                HStack(alignment: .top) {
                    VStack(alignment: .leading, spacing: 5) {
                        Text(section.rawValue).font(.largeTitle.weight(.bold)).foregroundStyle(Color(red: 0.27, green: 0.17, blue: 0.12))
                        Text(section == .statistics ? "游玩数据与补丁概况" : "选择一部作品开始游戏")
                            .font(.subheadline).foregroundStyle(.secondary)
                    }
                    Spacer()
                    Button { showImporter = true } label: {
                        Label("导入游戏", systemImage: "plus")
                            .font(.subheadline.weight(.semibold)).foregroundStyle(.white)
                            .padding(.horizontal, 14).padding(.vertical, 10)
                            .background(Color(red: 0.74, green: 0.34, blue: 0.25), in: Capsule())
                    }
                    .buttonStyle(.plain).accessibilityLabel("导入游戏")
                }
                if section != .statistics {
                    if let last = lastPlayedGame, section == .all || section == .recent {
                        continueBanner(last)
                    }
                    HStack(spacing: 10) {
                        Image(systemName: "magnifyingglass").foregroundStyle(.secondary)
                        TextField("搜索游戏名称或引擎", text: $query)
                            .textFieldStyle(.plain)
                            .accessibilityLabel("搜索游戏名称或引擎")
                        if !query.isEmpty { Button { query = "" } label: { Image(systemName: "xmark.circle.fill").foregroundStyle(.secondary) }.buttonStyle(.plain) }
                    }
                    .padding(12).background(.white.opacity(0.76), in: RoundedRectangle(cornerRadius: 13))
                    ScrollView(.horizontal, showsIndicators: false) {
                        HStack(spacing: 8) {
                            ForEach(LibraryFilter.allCases) { item in
                                Button { filter = item } label: {
                                    Text(item.rawValue).font(.caption.weight(.semibold)).foregroundStyle(filter == item ? .white : Color(red: 0.50, green: 0.26, blue: 0.20)).padding(.horizontal, 12).padding(.vertical, 8).background(filter == item ? Color(red: 0.72, green: 0.33, blue: 0.24) : Color.white.opacity(0.8), in: Capsule())
                                }.buttonStyle(.plain)
                            }
                            Menu {
                                ForEach(LibrarySort.allCases) { item in Button { sort = item } label: { Label(item.rawValue, systemImage: sort == item ? "checkmark" : "arrow.up.arrow.down") } }
                            } label: { Label("排序：\(sort.rawValue)", systemImage: "arrow.up.arrow.down").font(.caption.weight(.semibold)).foregroundStyle(Color(red: 0.50, green: 0.26, blue: 0.20)).padding(.horizontal, 12).padding(.vertical, 8).background(Color.white.opacity(0.8), in: Capsule()) }
                        }
                    }
                }
                if section == .statistics { statisticsView } else if visibleGames.isEmpty { emptyView } else {
                    LazyVGrid(columns: [GridItem(.adaptive(minimum: 180, maximum: 280), spacing: 18)], spacing: 20) {
                        ForEach(visibleGames) { game in
                            WarmGameCard(game: game, cover: model.covers[game.root], patch: model.patchInfo[game.root] ?? PatchInventory(entries: []), useCn: GameLaunchMode.useCn(for: game.root), favorite: VGSettings.isFavorite(game.root), onLaunch: { launch(game) }, onSelect: { selectedGame = game }, onToggleFavorite: { VGSettings.setFavorite(!VGSettings.isFavorite(game.root), root: game.root); model.objectWillChange.send() })
                        }
                    }
                }
            }
            .padding(.horizontal, 26).padding(.top, 26).padding(.bottom, 34)
        }
        .background(Color(red: 0.99, green: 0.96, blue: 0.91).ignoresSafeArea())
        .overlay(alignment: .top) {
            if model.importing { ProgressView(model.importProgress).padding(12).background(.white, in: Capsule()).shadow(radius: 8).padding(.top, 10) }
        }
        .navigationBarTitleDisplayMode(.inline)
    }

    private func continueBanner(_ game: LibraryItem) -> some View {
        Button { launch(game) } label: {
            HStack(spacing: 14) {
                Image(systemName: "play.circle.fill").font(.system(size: 32)).foregroundStyle(Color(red: 0.74, green: 0.34, blue: 0.25))
                VStack(alignment: .leading, spacing: 3) { Text("继续游戏").font(.headline).foregroundStyle(.primary); Text(game.title).font(.subheadline).foregroundStyle(.secondary).lineLimit(1) }
                Spacer(); Image(systemName: "chevron.right").foregroundStyle(.secondary)
            }
            .padding(16).background(Color(red: 1.0, green: 0.90, blue: 0.78), in: RoundedRectangle(cornerRadius: 16))
        }.buttonStyle(.plain)
    }

    private var emptyView: some View {
        VStack(spacing: 12) {
            Image(systemName: "books.vertical").font(.system(size: 48, weight: .light)).foregroundStyle(Color(red: 0.73, green: 0.48, blue: 0.38))
            Text(model.games.isEmpty ? "游戏库还是空的" : "没有符合条件的游戏").font(.title3.weight(.semibold))
            Text(model.games.isEmpty ? "导入压缩包后，作品会出现在这里。" : "试试更换筛选条件或搜索关键词。").font(.footnote).foregroundStyle(.secondary)
            if model.games.isEmpty { Button("导入第一部游戏") { showImporter = true }.buttonStyle(.borderedProminent) }
        }.frame(maxWidth: .infinity).padding(.vertical, 70)
    }

    private var statisticsView: some View {
        let patched = model.patchInfo.values.filter { !$0.entries.isEmpty }.count
        let favorites = model.games.filter { VGSettings.isFavorite($0.root) }.count
        return VStack(alignment: .leading, spacing: 14) {
            HStack(spacing: 12) {
                statCard(title: "游戏总数", value: "\(model.games.count)", icon: "gamecontroller.fill")
                statCard(title: "我的收藏", value: "\(favorites)", icon: "star.fill")
                statCard(title: "已检测补丁", value: "\(patched)", icon: "square.stack.3d.up.fill")
            }
            GroupBox("补丁覆盖概况") {
                VStack(alignment: .leading, spacing: 8) {
                    Text("每个游戏会在详情页列出汉化、字体、修正、升级与覆盖文件。启动顺序由引擎控制，未检测到的文件不会被虚报为已加载。")
                        .font(.footnote).foregroundStyle(.secondary)
                    ForEach(model.games.prefix(10)) { game in
                        let patch = model.patchInfo[game.root] ?? PatchInventory(entries: [])
                        HStack { Text(game.title).lineLimit(1); Spacer(); Text(patch.entries.isEmpty ? "原版" : "\(patch.entries.count) 个文件").font(.caption).foregroundStyle(.secondary) }
                    }
                }.padding(.vertical, 4)
            }
        }
    }

    private func statCard(title: String, value: String, icon: String) -> some View {
        VStack(alignment: .leading, spacing: 8) {
            Image(systemName: icon).foregroundStyle(Color(red: 0.70, green: 0.30, blue: 0.22))
            Text(value).font(.title2.weight(.bold))
            Text(title).font(.caption).foregroundStyle(.secondary)
        }.frame(maxWidth: .infinity, alignment: .leading).padding(14).background(.white.opacity(0.75), in: RoundedRectangle(cornerRadius: 14))
    }

    private func launch(_ game: LibraryItem) {
        VGSettings.recordLaunch(root: game.root)
        activeGame = ActiveGame(game: game, useCn: GameLaunchMode.useCn(for: game.root))
    }
}
