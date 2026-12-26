// Moonreel iOS — 游戏库（卡牌网格 + 自定义封面：App 既是解压器又是启动器）
import SwiftUI
import PhotosUI
import UIKit
import UniformTypeIdentifiers

struct LibraryItem: Identifiable, Hashable {
    let title: String
    let root: String
    let engine: String

    /// 稳定标识：以游戏根目录路径作为 id，重新扫描后卡片身份不变（避免列表状态与动画被重置）
    var id: String { root }

    init(title: String, root: String, engine: String) {
        self.title = title
        self.root = root
        self.engine = engine
    }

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
        case "advhd": return "WillPlus / AdvHD"
        case "yuris": return "Yu-Ris"
        case "renpy": return "Ren'Py"
        case "haison": return "Haison"
        case "qlie": return "QLIE"
        case "blackcyc": return "Black Cyc"
        // R11-05：与 core EngineRegistry 的 24 引擎对齐（R11-04 静态发现 F3）
        case "tanuki": return "TanukiSoft"
        case "leaf": return "Leaf / AQUAPLUS"
        case "silkyplus": return "Silky's PLUS"
        case "moonstone": return "Moonstone"
        case "system3": return "AliceSoft System3"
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
        case "advhd": return Color(red: 0.45, green: 0.66, blue: 0.42)
        case "yuris": return Color(red: 0.58, green: 0.40, blue: 0.82)
        case "renpy": return Color(red: 0.20, green: 0.68, blue: 0.50)
        case "haison": return Color(red: 0.62, green: 0.36, blue: 0.46)
        case "qlie": return Color(red: 0.42, green: 0.58, blue: 0.78)
        case "blackcyc": return Color(red: 0.42, green: 0.22, blue: 0.24)
        // R11-05：R10 四引擎 + system3（probe-only）配色
        case "tanuki": return Color(red: 0.72, green: 0.52, blue: 0.36)
        case "leaf": return Color(red: 0.30, green: 0.58, blue: 0.86)
        case "silkyplus": return Color(red: 0.50, green: 0.44, blue: 0.82)
        case "moonstone": return Color(red: 0.36, green: 0.60, blue: 0.62)
        case "system3": return Color(red: 0.70, green: 0.44, blue: 0.40)
        default: return Color(red: 0.55, green: 0.55, blue: 0.60)
        }
    }

    /// 已内置的引擎标识（与 core EngineRegistry 的 id 对应；新增引擎时在此登记中文品牌名与配色）
    static let supportedEngineIDs: [String] = [
        "cmvs", "krkr", "ons", "tyrano", "generic", "siglus", "cs2", "krkrz", "sys4",
        "sys35", "artemis", "bgi", "pac", "advhd", "yuris", "renpy", "haison", "qlie", "blackcyc",
        // R11-05：补齐 R10 四引擎（桥接已在 CoreBridge.mm）与 system3（probe-only，start() 恒报阻塞）；与 core 24 对齐
        "tanuki", "leaf", "silkyplus", "moonstone", "system3"
    ]

    /// 引擎 id → 显示名称（诊断页 / 统计页 / 空库提示共用）
    static func displayName(forEngine engine: String) -> String {
        return LibraryItem(title: "", root: "", engine: engine).engineName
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
    let truncated: Bool

    init(entries: [PatchEntry], truncated: Bool = false) {
        self.entries = entries
        self.truncated = truncated
    }

    var chineseCount: Int { entries.filter { $0.kind == "汉化补丁" }.count }
    var fontCount: Int { entries.filter { $0.kind == "字体补丁" }.count }
    var fixCount: Int { entries.filter { $0.kind == "修正补丁" }.count }
    var updateCount: Int { entries.filter { $0.kind == "升级补丁" }.count }
    var overlayCount: Int { entries.filter { $0.kind == "覆盖文件" }.count }
    var originalCount: Int { entries.filter { $0.kind == "原版资源" }.count }
    var hasChinesePatch: Bool { chineseCount > 0 }

    /// 分类统计（只列出数量大于 0 的类型）
    var breakdown: String {
        var parts: [String] = []
        if chineseCount > 0 { parts.append("汉化 " + String(chineseCount)) }
        if fontCount > 0 { parts.append("字体 " + String(fontCount)) }
        if fixCount > 0 { parts.append("修正 " + String(fixCount)) }
        if updateCount > 0 { parts.append("升级 " + String(updateCount)) }
        if overlayCount > 0 { parts.append("覆盖 " + String(overlayCount)) }
        return parts.joined(separator: " · ")
    }

    var summary: String {
        if entries.isEmpty { return "未发现外置补丁，按原版资源启动" }
        var text = "发现 " + String(entries.count) + " 个补丁/覆盖文件"
        if truncated { text += "（已达扫描上限，仅列出前 " + String(entries.count) + " 个）" }
        if !breakdown.isEmpty { text += " · " + breakdown }
        return text
    }

    var detail: String {
        if entries.isEmpty { return "未发现汉化、字体、修正或升级补丁。游戏内补丁选项仍由游戏自己管理。" }
        var text = "启动时由引擎按目录优先级读取；此处只显示已发现的文件，不代表已加载或已生效，实际挂载以引擎与 VGLog 为准。"
        if truncated { text += " 当前只列出前 " + String(entries.count) + " 个匹配文件，其余未列入。" }
        return text
    }

    private static func priority(for kind: String) -> Int {
        switch kind {
        case "汉化补丁": return 300
        case "字体补丁": return 280
        case "修正补丁": return 260
        case "升级补丁": return 240
        case "覆盖文件": return 200
        default: return 100
        }
    }

    static func scan(root: String) -> PatchInventory {
        let fm = FileManager.default
        let rootURL = URL(fileURLWithPath: root)
        guard let e = fm.enumerator(at: rootURL, includingPropertiesForKeys: [.isRegularFileKey, .fileSizeKey], options: [.skipsHiddenFiles]) else {
            return PatchInventory(entries: [])
        }
        let patchExtensions = Set(["evb", "chs", "xdelta", "ips", "patch"])
        let maxEntries = 96
        var result: [PatchEntry] = []
        var truncated = false
        for case let url as URL in e {
            // 只统计文件（目录名含 patch/font 等不应计入）
            let values = try? url.resourceValues(forKeys: [.isRegularFileKey])
            guard values?.isRegularFile == true else { continue }
            let name = url.lastPathComponent
            let lower = name.lowercased()
            let ext = url.pathExtension.lowercased()
            let namedOverlay = lower.hasPrefix("patch") || lower.hasPrefix("root.pfs.") || lower.hasPrefix("chs.") || lower.contains(".chs.") || lower.contains("汉化") || lower.contains("translation") || lower.contains("chinese")
            let namedPatch = lower.contains("patch") || lower.contains("font") || lower.contains("字库") || lower.contains("字体") || lower.contains("修正") || lower.contains("hotfix") || lower.contains("update") || lower.contains("升级")
            guard patchExtensions.contains(ext) || namedOverlay || namedPatch else { continue }
            if result.count >= maxEntries {
                truncated = true
                break
            }
            let fullPath = url.path
            let rootPath = rootURL.path
            let relative: String
            if fullPath.hasPrefix(rootPath) {
                relative = String(fullPath.dropFirst(rootPath.count)).trimmingCharacters(in: CharacterSet(charactersIn: "/\\"))
            } else {
                relative = name
            }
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
            result.append(PatchEntry(id: relative, name: name, kind: kind, path: relative, priority: priority(for: kind)))
        }
        let sorted = result.sorted { lhs, rhs in
            if lhs.priority != rhs.priority { return lhs.priority > rhs.priority }
            let order = lhs.name.localizedStandardCompare(rhs.name)
            if order != .orderedSame { return order == .orderedAscending }
            return lhs.path < rhs.path
        }
        return PatchInventory(entries: sorted, truncated: truncated)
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
    @Published var notice: String?          // 成功提示（如导入完成），数秒后自动消失
    @Published var importProgress: String = "导入中…"
    @Published var needPassword: String?   // 正在等用户输入密码的压缩包路径
    @Published var passwordError: String?
    let libraryRoot: String
    private var lastArchive: String?
    private var lastArchiveURLs: [URL] = []   // 上次导入的压缩包（分卷时包含全部 part）
    private var layerPasswords: [Int: String] = [:]
    private var passwordDepth = 1
    private var noticeToken = 0

    /// 显示一条成功提示，4 秒后自动消失（期间若有新提示则只保留最新一条）
    func showNotice(_ text: String) {
        notice = text
        noticeToken += 1
        let token = noticeToken
        DispatchQueue.main.asyncAfter(deadline: .now() + 4.0) { [weak self] in
            guard let strong = self, strong.noticeToken == token else { return }
            strong.notice = nil
        }
    }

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
        // 清理上次会话遗留的稳定导入副本（tmp/VGStable-*；系统也可能已回收）
        let tmpDir = FileManager.default.temporaryDirectory
        if let items = try? FileManager.default.contentsOfDirectory(at: tmpDir, includingPropertiesForKeys: nil) {
            for item in items where item.lastPathComponent.hasPrefix("VGStable-") {
                try? FileManager.default.removeItem(at: item)
            }
        }
        reload()
    }

    func reload() {
        let raw = VGScanLibrary(libraryRoot)
        var out: [LibraryItem] = []
        var cov: [String: UIImage] = [:]
        for d in raw {
            guard let rawTitle = d["title"] as? String, let path = d["path"] as? String else { continue }
            let title = VGPerGameAssist.customTitle(for: path) ?? rawTitle
            let engine = d["engine"] as? String ?? ""
            out.append(LibraryItem(title: title, root: path, engine: engine))
            if !VGPerGameAssist.isCoverHidden(for: path), let img = CoverStore.shared.image(for: path) { cov[path] = img }
        }
        games = out
        covers = cov
        patchInfo = Dictionary(out.map { ($0.root, PatchInventory.scan(root: $0.root)) }, uniquingKeysWith: { _, latest in latest })
        for game in out {
            let audit = patchInfo[game.root] ?? PatchInventory(entries: [])
            let names = audit.entries.prefix(24).map { "\($0.kind):\($0.path)@\($0.priority)" }.joined(separator: ",")
            let namesText = names.isEmpty ? "none" : names
            let truncatedText = audit.truncated ? "yes" : "no"
            VGLog.write("patch-scan title=\(game.title) root=\(game.root) total=\(audit.entries.count) truncated=\(truncatedText) files=\(namesText)")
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
        let fm = FileManager.default
        // 只用扫描返回的真实目录，不用 title 拼路径（重名目录会带 _2 后缀，title 也可能与目录名不同）
        let rootURL = URL(fileURLWithPath: game.root).standardizedFileURL
        let libraryURL = URL(fileURLWithPath: libraryRoot).standardizedFileURL
        let libraryPrefix = libraryURL.path.hasSuffix("/") ? libraryURL.path : libraryURL.path + "/"
        var deleted = false
        if rootURL.path.hasPrefix(libraryPrefix) {
            do {
                try fm.removeItem(at: rootURL)
                deleted = true
                VGLog.write("library.delete title=\(game.title) root=\(game.root)")
            } catch {
                let mapped = ChineseError.map(error)
                status = "删除失败：" + mapped
                VGLog.write("library.delete.fail title=\(game.title) root=\(game.root) reason=\(mapped)")
            }
        } else {
            status = "删除失败：游戏目录不在库目录内"
            VGLog.write("library.delete.skip title=\(game.title) root=\(game.root) reason=outside-library")
        }
        if deleted {
            CoverStore.shared.remove(game.root)
            GameLaunchMode.clearOverride(for: game.root)
            VGSettings.forget(root: game.root)
            reload()
            showNotice("已从库中删除：" + game.title)
        } else {
            reload()
        }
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
        let reqNames = urls.prefix(6).map { $0.lastPathComponent }.joined(separator: ",")
        if importing {
            VGLog.write("import: archives ignored busy count=\(urls.count) names=\(reqNames)")
            return
        }
        if urls.isEmpty { return }
        VGLog.write("import: archives requested count=\(urls.count) names=\(reqNames)")
        importing = true
        status = nil
        notice = nil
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
            // 文档选择器 asCopy 返回的副本位于 tmp/com.moonreel.app-Inbox/，可能被系统回收（例如等待输入密码较久后重试）。
            // 进入后台导入的第一步就是把它复制到本 App 的稳定临时目录，后续重试/分层解压只使用稳定副本。
            var workURLs = urls
            let needsStable = urls.contains { $0.path.contains("/tmp/") || $0.path.contains("-Inbox/") }
            if needsStable {
                do {
                    let stableDir = fm.temporaryDirectory.appendingPathComponent("VGStable-\(UUID().uuidString)", isDirectory: true)
                    try fm.createDirectory(at: stableDir, withIntermediateDirectories: true)
                    var stabilized: [URL] = []
                    for u in urls {
                        let dst = stableDir.appendingPathComponent(u.lastPathComponent)
                        try fm.copyItem(at: u, to: dst)
                        stabilized.append(dst)
                    }
                    workURLs = stabilized
                    let mainStable = (LibraryModel.volumeMain(workURLs) ?? workURLs[0]).path
                    VGLog.write("import: stable copies=\(workURLs.count) dir=\(stableDir.lastPathComponent) names=\(workURLs.prefix(6).map { $0.lastPathComponent }.joined(separator: ","))")
                    DispatchQueue.main.async {
                        self.lastArchiveURLs = workURLs
                        self.lastArchive = mainStable
                    }
                } catch {
                    VGLog.write("import: stable copy fail reason=\(ChineseError.map(error))")
                }
            }
            do {
                if try LayeredImport.run(workURLs, root: URL(fileURLWithPath: root), passwords: credentials, progress: { message in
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
                    self.needPassword = workURLs[0].path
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
            VGLog.write("import: legacy prep count=\(workURLs.count) names=\(workURLs.prefix(6).map { $0.lastPathComponent }.joined(separator: ","))")
            for u in workURLs {
                // 文档选择器以 asCopy=true 返回的 URL 已在 App 沙盒（tmp/Documents）内：直接使用，不再二次拷贝
                if ImportAccess.isSandboxLocal(u) {
                    localURLs.append(u)
                    VGLog.write("import: legacy use-local name=\(u.lastPathComponent) path=\(u.path)")
                    continue
                }
                let scoped = u.startAccessingSecurityScopedResource()
                let dst = tmpDir.appendingPathComponent(u.lastPathComponent)
                VGLog.write("import: copy begin name=\(u.lastPathComponent) scoped=\(scoped)")
                do {
                    try fm.copyItem(at: u, to: dst)
                    localURLs.append(dst)
                    VGLog.write("import: copy done name=\(u.lastPathComponent)")
                } catch {
                    // 拷贝失败（例如已在沙盒内）则直接使用原路径
                    localURLs.append(u)
                    VGLog.write("import: copy fail name=\(u.lastPathComponent) reason=\(ChineseError.map(error))")
                }
                if scoped { u.stopAccessingSecurityScopedResource() }
            }
            // 只选了一个分卷 part 时，尝试把同目录下的其它 part 也拷进来（能读到该目录时才有效）
            if localURLs.count == 1, let only = workURLs.first {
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
                    let before = Set(self.games.map { $0.root })
                    self.reload()
                    let added = self.games.filter { !before.contains($0.root) }
                    if added.isEmpty {
                        self.showNotice("导入完成，未新增游戏目录（可能已存在同名游戏）")
                    } else if added.count == 1, let first = added.first {
                        self.showNotice("导入完成：" + first.title + "（" + first.engineName + "）")
                    } else {
                        self.showNotice("导入完成，新增 " + String(added.count) + " 个游戏")
                    }
                case .needPassword, .badPassword:
                    // 弹出密码框（记住上次的压缩包列表，用户输入后重试）
                    self.needPassword = workURLs.first?.path ?? archivePath
                    self.passwordError = (st == .badPassword) ? "密码不正确，请重试" : nil
                default:
                    let raw = (err as String?) ?? ""
                    var msg = ChineseError.map(raw)
                    // 未识别的英文错误会带「操作失败：」前缀；这里统一由下面的「导入失败」前缀引导，避免重复
                    if msg.hasPrefix("操作失败：") { msg = String(msg.dropFirst("操作失败：".count)) }
                    if raw.contains("分卷") || raw.contains("EOPEN") || raw.contains("part") || raw.contains("volume") {
                        msg += "（分卷压缩包请把所有 part 一起选中导入）"
                    }
                    let statusText = ChineseError.importStatusText(rawValue: st.rawValue)
                    let detailText = msg.contains(statusText) ? msg : (statusText + "：" + msg)
                    self.status = detailText.hasPrefix("导入失败") ? detailText : ("导入失败：" + detailText)
                }
            }
        }
    }

    /// 在所选文件夹内（最多 maxDepth 层）查找可识别的游戏目录：对每个候选目录调用 core 的 VGScanLibrary（扫描其直接子目录）。
    static func discoverGameDirs(under url: URL, maxDepth: Int = 3) -> [URL] {
        let fm = FileManager.default
        var found: [URL] = []
        var visited = 0
        func visit(_ dir: URL, _ depth: Int) {
            if visited > 400 { return }
            visited += 1
            let raw = VGScanLibrary(dir.path)
            var gamePaths: [String] = []
            for d in raw {
                if let p = d["path"] as? String {
                    let sp = URL(fileURLWithPath: p).standardizedFileURL.path
                    if !gamePaths.contains(sp) { gamePaths.append(sp) }
                }
            }
            for p in gamePaths where !found.contains(where: { $0.path == p }) {
                found.append(URL(fileURLWithPath: p, isDirectory: true))
            }
            if depth >= maxDepth { return }
            guard let items = try? fm.contentsOfDirectory(at: dir, includingPropertiesForKeys: [.isDirectoryKey], options: [.skipsHiddenFiles]) else { return }
            for item in items {
                let p = item.standardizedFileURL.path
                if gamePaths.contains(where: { p == $0 || p.hasPrefix($0 + "/") }) { continue }
                var isDir: ObjCBool = false
                if fm.fileExists(atPath: p, isDirectory: &isDir), isDir.boolValue { visit(item, depth + 1) }
            }
        }
        visit(url, 0)
        return found
    }

    /// 导入已解压好的游戏文件夹（文件夹选择器以 asCopy=false 返回 security-scoped URL，后台复制/移动进库）。
    /// 若所选目录本身不是游戏（例如选中了包含多个游戏的上级目录），递归查找其中的游戏目录并逐个导入。
    func importFolder(_ url: URL) {
        if importing {
            VGLog.write("import: folder ignored busy name=\(url.lastPathComponent)")
            return
        }
        importing = true
        status = nil
        notice = nil
        passwordError = nil
        needPassword = nil
        let folderName = url.lastPathComponent
        importProgress = "正在导入文件夹 \(folderName)…"
        VGLog.write("import: folder requested name=\(folderName) path=\(url.path)")
        let root = libraryRoot
        DispatchQueue.global(qos: .userInitiated).async {
            let fm = FileManager.default
            let sandboxLocal = ImportAccess.isSandboxLocal(url)
            let scoped = sandboxLocal ? false : url.startAccessingSecurityScopedResource()
            defer { if scoped { url.stopAccessingSecurityScopedResource() } }
            do {
                var isDir: ObjCBool = false
                guard fm.fileExists(atPath: url.path, isDirectory: &isDir), isDir.boolValue else {
                    throw LayeredImport.Failure.invalid("所选项目不是文件夹：" + folderName)
                }
                let children = (try? fm.contentsOfDirectory(atPath: url.path)) ?? []
                guard !children.isEmpty else {
                    throw LayeredImport.Failure.invalid("所选文件夹为空：" + folderName)
                }
                try fm.createDirectory(atPath: root, withIntermediateDirectories: true)
                let rootURL = URL(fileURLWithPath: root, isDirectory: true)
                let candidates = LibraryModel.discoverGameDirs(under: url)
                let sources = candidates.isEmpty ? [url] : candidates
                VGLog.write("import: folder scan name=\(folderName) candidates=\(sources.count) paths=\(sources.prefix(4).map { $0.lastPathComponent }.joined(separator: ","))")
                var imported: [String] = []
                var firstError: Error?
                for src in sources {
                    let rawName = src.lastPathComponent.trimmingCharacters(in: .whitespacesAndNewlines)
                    let stem = (rawName.isEmpty || rawName.hasPrefix(".")) ? "未命名游戏" : String(rawName.prefix(120))
                    var target = rootURL.appendingPathComponent(stem, isDirectory: true)
                    var index = 2
                    while fm.fileExists(atPath: target.path) {
                        target = rootURL.appendingPathComponent("\(stem)_\(index)", isDirectory: true)
                        index += 1
                    }
                    VGLog.write("import: folder copy begin name=\(src.lastPathComponent) sandboxLocal=\(sandboxLocal) -> \(target.path)")
                    DispatchQueue.main.async { self.importProgress = "正在复制文件夹 \(src.lastPathComponent)…" }
                    do {
                        do {
                            // 沙盒内（asCopy/tmp）的源目录可原子移动；外部目录 move 失败则复制
                            try fm.moveItem(at: src, to: target)
                        } catch {
                            try fm.copyItem(at: src, to: target)
                        }
                        imported.append(target.lastPathComponent)
                        VGLog.write("import: folder copied \(src.lastPathComponent) -> \(target.lastPathComponent)")
                    } catch {
                        if firstError == nil { firstError = error }
                        VGLog.write("import: folder copy fail name=\(src.lastPathComponent) reason=\(ChineseError.map(error))")
                    }
                }
                guard !imported.isEmpty else { throw firstError ?? LayeredImport.Failure.invalid("没有可导入的文件夹") }
                VGLog.write("import: folder done count=\(imported.count) names=\(imported.prefix(6).joined(separator: ","))")
                DispatchQueue.main.async {
                    self.importing = false
                    self.reload()
                    if imported.count == 1 {
                        let ok = self.games.contains { $0.root.hasSuffix("/" + imported[0]) }
                        self.showNotice(ok ? "导入完成：" + imported[0] : "导入完成，未识别出游戏目录：" + imported[0])
                    } else {
                        self.showNotice("导入完成：新增 " + String(imported.count) + " 个游戏文件夹")
                    }
                }
            } catch {
                let mapped = ChineseError.map(error)
                VGLog.write("import-fail folder name=\(folderName) reason=\(mapped)")
                DispatchQueue.main.async {
                    self.importing = false
                    self.status = "导入失败：" + mapped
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
            .navigationTitle("Moonreel")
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
    case unplayed = "未开始"
    case recent = "最近游玩"
    case favorites = "我的收藏"
    case statistics = "统计概览"

    var id: String { rawValue }
    var icon: String {
        switch self {
        case .all: return "square.grid.2x2.fill"
        case .unplayed: return "hourglass"
        case .recent: return "clock.fill"
        case .favorites: return "star.fill"
        case .statistics: return "chart.bar.fill"
        }
    }
}

enum LibraryFilter: String, CaseIterable, Identifiable {
    case all = "全部"
    case unplayed = "未开始"
    case translated = "有汉化"
    case original = "原版"
    case patched = "有补丁"

    var id: String { rawValue }
}

enum LibrarySort: String, CaseIterable, Identifiable {
    case lastPlayed = "最近游玩"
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
                        .padding(.horizontal, 12)
                        .frame(minHeight: 44)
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

    @Environment(\.dismiss) private var dismiss
    @State private var encodingAssist: VGTextEncodingAssist
    @State private var fontAssist: VGFontAssist
    @State private var fontAssistFile: String?
    @State private var fontImportError: String?
    @State private var showFontImporter = false
    @State private var showAllPatches = false

    init(game: LibraryItem, cover: UIImage?, patch: PatchInventory, useCn: Bool, favorite: Bool,
         onLaunch: @escaping () -> Void, onToggleFavorite: @escaping () -> Void,
         onToggleMode: @escaping (Bool) -> Void, onPickCover: @escaping () -> Void,
         onPickFile: @escaping () -> Void, onDelete: @escaping () -> Void) {
        self.game = game
        self.cover = cover
        self.patch = patch
        self.useCn = useCn
        self.favorite = favorite
        self.onLaunch = onLaunch
        self.onToggleFavorite = onToggleFavorite
        self.onToggleMode = onToggleMode
        self.onPickCover = onPickCover
        self.onPickFile = onPickFile
        self.onDelete = onDelete
        _encodingAssist = State(initialValue: VGPerGameAssist.encoding(for: game.root))
        _fontAssist = State(initialValue: VGPerGameAssist.font(for: game.root))
        _fontAssistFile = State(initialValue: VGPerGameAssist.validFontFilePath(for: game.root))
    }

    private var fontAssistDetail: String {
        if fontAssist == .followGlobal {
            let globalName = VGSettings.fontPreset.title
            return "参考全局外置字体方案（当前：" + globalName + "）；作为 iOS 字形回退，游戏内显式字体仍优先。"
        }
        return fontAssist.detail
    }

    private var fontFileNameText: String? {
        guard let path = fontAssistFile, !path.isEmpty else { return nil }
        return VGFontFileStore.displayName(forPath: path)
    }

    private var encodingStatusText: String {
        if encodingAssist == .followGame { return "跟随游戏（默认，自动检测）" }
        return "外置辅助：" + encodingAssist.title + "（启动前 env，游戏内优先）"
    }

    private func logAssistChange() {
        let enc = encodingAssist.logName
        let fnt = fontAssist.logName
        let file = VGPerGameAssist.fontFileDisplayName(for: game.root)
        VGLog.write("game.assist.set title=\(game.title) root=\(game.root) encoding=\(enc) font=\(fnt) fontFile=\(file) mode=assist-only")
    }

    private func handleFontImport(_ result: Result<[URL], Error>) {
        switch result {
        case .success(let urls):
            guard let url = urls.first else { return }
            let outcome = VGFontFileStore.importFont(from: url, forRoot: game.root)
            if let path = outcome.path {
                VGPerGameAssist.setFontFilePath(path, for: game.root)
                fontAssistFile = path
                fontImportError = nil
                logAssistChange()
            } else {
                let message = outcome.error ?? "字体文件导入失败"
                fontImportError = message
                VGLog.write("game.assist.fontfile.fail root=\(game.root) reason=\(message)")
            }
        case .failure(let error):
            let message = ChineseError.map(error)
            fontImportError = "选择字体文件失败：" + message
            VGLog.write("game.assist.fontfile.fail root=\(game.root) reason=\(message)")
        }
    }

    private func clearFontFile() {
        VGPerGameAssist.setFontFilePath(nil, for: game.root)
        fontAssistFile = nil
        fontImportError = nil
        logAssistChange()
    }

    var body: some View {
        NavigationStack {
            ScrollView {
                VStack(alignment: .leading, spacing: 18) {
                    headerBlock
                    quickActionsRow
                    statsBox
                    launchModeBox
                    patchStatusBox
                    assistBox
                    bottomBlock
                }
                .padding(20)
            }
            .navigationTitle("游戏详情")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .navigationBarTrailing) {
                    Button("完成") { dismiss() }
                        .accessibilityLabel("完成并关闭游戏详情")
                }
            }
        }
    }

    private var headerBlock: some View {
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
                        .frame(maxWidth: .infinity, minHeight: 44)
                        .padding(.vertical, 8)
                        .background(Color(red: 0.74, green: 0.34, blue: 0.25), in: RoundedRectangle(cornerRadius: 12))
                }
                .buttonStyle(.plain)
                .accessibilityLabel("继续游戏")
            }
        }
    }

    private var quickActionsRow: some View {
        HStack(spacing: 10) {
            Button(action: onToggleFavorite) {
                Label(favorite ? "已收藏" : "收藏", systemImage: favorite ? "star.fill" : "star")
                    .lineLimit(1).minimumScaleFactor(0.75)
                    .frame(maxWidth: .infinity, minHeight: 44)
                    .background(Color(red: 0.98, green: 0.91, blue: 0.83), in: RoundedRectangle(cornerRadius: 10))
            }
            Button(action: onPickCover) {
                Label("相册封面", systemImage: "photo")
                    .lineLimit(1).minimumScaleFactor(0.75)
                    .frame(maxWidth: .infinity, minHeight: 44)
                    .background(Color(red: 0.98, green: 0.91, blue: 0.83), in: RoundedRectangle(cornerRadius: 10))
            }
            Button(action: onPickFile) {
                Label("文件封面", systemImage: "folder")
                    .lineLimit(1).minimumScaleFactor(0.75)
                    .frame(maxWidth: .infinity, minHeight: 44)
                    .background(Color(red: 0.98, green: 0.91, blue: 0.83), in: RoundedRectangle(cornerRadius: 10))
            }
        }
        .buttonStyle(.plain)
        .foregroundStyle(Color(red: 0.52, green: 0.25, blue: 0.18))
    }

    private var statsBox: some View {
        let stats = VGPlayStats.stats(for: game.root)
        let lastText = VGPlayStats.formattedDateTime(stats.lastPlayedAt)
        let durationText = VGPlayStats.formattedDuration(stats.totalSeconds)
        let totalText = String(stats.playCount) + " 次"
        let recentText = String(VGPlayStats.last30Count(for: stats)) + " 次 · " + VGPlayStats.formattedDuration(VGPlayStats.last30Seconds(for: stats))
        let today = VGPlayStats.window(for: game.root)
        let todayText = today.isEmpty ? "今日尚未游玩" : (VGPlayStats.formattedDuration(today.seconds) + " · " + String(today.count) + " 次")
        let lastSession = VGPlayStats.lastSession(for: game.root)
        let lastSessionText: String
        if let lastSession, lastSession.seconds >= 1 {
            lastSessionText = VGPlayStats.formattedDuration(lastSession.seconds)
        } else {
            lastSessionText = "暂无完整记录"
        }
        let encStatus = encodingStatusText
        return GroupBox("游玩记录与外置编码状态") {
            VStack(alignment: .leading, spacing: 8) {
                infoRow("上次游玩", lastText)
                infoRow("累计时长", durationText)
                infoRow("累计游玩", totalText)
                infoRow("近 30 天", recentText)
                infoRow("今日游玩", todayText)
                infoRow("最近一次", lastSessionText)
                Divider()
                infoRow("编码辅助", encStatus)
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
            Spacer(minLength: 0)
        }
        .frame(minHeight: 28)
    }

    private var launchModeBox: some View {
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
    }

    private var shownEntries: [PatchEntry] {
        showAllPatches ? patch.entries : Array(patch.entries.prefix(12))
    }

    private var patchStatusBox: some View {
        GroupBox("补丁状态") {
            VStack(alignment: .leading, spacing: 10) {
                Text(patch.summary)
                    .font(.footnote.weight(.semibold))
                    .foregroundStyle(Color(red: 0.42, green: 0.21, blue: 0.15))
                    .fixedSize(horizontal: false, vertical: true)
                Text(patch.detail).font(.caption).foregroundStyle(.secondary)
                if patch.entries.isEmpty {
                    Label("未检测到外置补丁", systemImage: "checkmark.circle")
                        .foregroundStyle(.secondary)
                } else {
                    patchEntriesList
                }
            }
        }
    }

    private var patchEntriesList: some View {
        VStack(alignment: .leading, spacing: 10) {
            ForEach(shownEntries) { item in
                HStack(spacing: 8) {
                    Image(systemName: item.icon).foregroundStyle(Color(red: 0.70, green: 0.33, blue: 0.24))
                    VStack(alignment: .leading, spacing: 2) {
                        Text(item.name).font(.subheadline).lineLimit(1)
                        Text(item.kind + " · 优先级 " + String(item.priority) + " · 已发现（以引擎日志为准）")
                            .font(.caption2).foregroundStyle(.secondary)
                            .fixedSize(horizontal: false, vertical: true)
                    }
                    Spacer(minLength: 0)
                    Image(systemName: "checkmark.circle.fill").foregroundStyle(.green)
                }
                .frame(minHeight: 36)
            }
            if patch.entries.count > 12 {
                Button {
                    showAllPatches.toggle()
                } label: {
                    Text(showAllPatches ? "收起补丁列表" : "查看全部 " + String(patch.entries.count) + " 个补丁文件")
                        .font(.caption.weight(.semibold))
                        .frame(maxWidth: .infinity, minHeight: 44)
                        .background(Color(red: 0.98, green: 0.91, blue: 0.83), in: RoundedRectangle(cornerRadius: 10))
                }
                .buttonStyle(.plain)
                .foregroundStyle(Color(red: 0.52, green: 0.25, blue: 0.18))
                .accessibilityLabel(showAllPatches ? "收起补丁列表" : "查看全部补丁文件")
            }
        }
    }

    private var assistBox: some View {
        GroupBox("每游戏外置辅助") {
            VStack(alignment: .leading, spacing: 10) {
                HStack(alignment: .top, spacing: 8) {
                    Image(systemName: "info.circle.fill").foregroundStyle(.orange)
                    Text("外置辅助，游戏内优先；仅作兜底，不修改游戏文件。")
                        .font(.caption.weight(.semibold))
                        .foregroundStyle(Color(red: 0.42, green: 0.21, blue: 0.15))
                        .fixedSize(horizontal: false, vertical: true)
                }
                Picker("文本编码辅助", selection: $encodingAssist) {
                    ForEach(VGTextEncodingAssist.allCases) { item in
                        Text(item.title).tag(item)
                    }
                }
                .pickerStyle(.menu)
                .frame(minHeight: 44)
                .accessibilityLabel("每游戏文本编码外置辅助")
                Text(encodingAssist.detail)
                    .font(.caption).foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
                Divider()
                Picker("字体辅助", selection: $fontAssist) {
                    ForEach(VGFontAssist.allCases) { item in
                        Text(item.title).tag(item)
                    }
                }
                .pickerStyle(.menu)
                .frame(minHeight: 44)
                .accessibilityLabel("每游戏字体外置辅助")
                Text(fontAssistDetail)
                    .font(.caption).foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
                Divider()
                VStack(alignment: .leading, spacing: 8) {
                    Text("外置字体文件（可选）")
                        .font(.caption.weight(.semibold))
                        .foregroundStyle(Color(red: 0.42, green: 0.21, blue: 0.15))
                    if let name = fontFileNameText {
                        Text("已选择：" + name)
                            .font(.caption.weight(.semibold))
                            .foregroundStyle(Color(red: 0.27, green: 0.17, blue: 0.12))
                            .lineLimit(2)
                    } else {
                        Text("未选择；仅使用上方字体方案与游戏自身字体。")
                            .font(.caption)
                            .foregroundStyle(.secondary)
                    }
                    HStack(spacing: 10) {
                        Button {
                            showFontImporter = true
                        } label: {
                            Label(fontAssistFile == nil ? "选择字体文件" : "更换字体文件", systemImage: "folder")
                                .font(.footnote.weight(.semibold))
                                .frame(maxWidth: .infinity, minHeight: 44)
                                .background(Color(red: 0.98, green: 0.91, blue: 0.83), in: RoundedRectangle(cornerRadius: 10))
                        }
                        .buttonStyle(.plain)
                        .foregroundStyle(Color(red: 0.52, green: 0.25, blue: 0.18))
                        .accessibilityLabel("选择外置字体文件")
                        if fontAssistFile != nil {
                            Button(role: .destructive) {
                                clearFontFile()
                            } label: {
                                Label("清除", systemImage: "trash")
                                    .font(.footnote.weight(.semibold))
                                    .frame(minWidth: 72, minHeight: 44)
                                    .background(Color.red.opacity(0.08), in: RoundedRectangle(cornerRadius: 10))
                            }
                            .buttonStyle(.plain)
                            .foregroundStyle(Color.red.opacity(0.85))
                            .accessibilityLabel("清除外置字体文件")
                        }
                    }
                    if let error = fontImportError {
                        Text(error)
                            .font(.caption2)
                            .foregroundStyle(Color.red)
                            .fixedSize(horizontal: false, vertical: true)
                    }
                    Text("支持 TTF / OTF / TTC，1 字节至 32 MB；只复制到 App 文档目录，不写入游戏目录。启动前经 VGEMU_FONT_FILE 作为最低优先级兜底，游戏内显式字体优先。")
                        .font(.caption2).foregroundStyle(.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                }
                Text("启动前会设置 VGEMU_TEXT_ENCODING / VGEMU_FONT_FILE 并在 iOS 字形层应用字体方案作为回退；仅已接入该通道的核心引擎会消费（未接入时保留记录），游戏内/配置显式编码与字体始终优先，不修改游戏文件。实际以诊断日志 game.assist.apply 为准。")
                    .font(.caption2).foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            }
        }
        .onChange(of: encodingAssist) { _ in
            VGPerGameAssist.setEncoding(encodingAssist, for: game.root)
            logAssistChange()
        }
        .onChange(of: fontAssist) { _ in
            VGPerGameAssist.setFont(fontAssist, for: game.root)
            logAssistChange()
        }
        .fileImporter(isPresented: $showFontImporter, allowedContentTypes: [.data], allowsMultipleSelection: false) { result in
            handleFontImport(result)
        }
    }

    private var bottomBlock: some View {
        VStack(alignment: .leading, spacing: 18) {
            Text("补丁说明：汉化、字体、修正、升级与容器覆盖文件会显示在这里，仅表示已发现；是否加载与生效由核心引擎决定（可对照诊断日志）。EVB 等容器补丁同样以引擎实际解包结果为准，外置设置不会替换游戏内补丁选项。")
                .font(.footnote).foregroundStyle(.secondary)
            NavigationLink {
                DiagnosticsView(showsDoneButton: false)
            } label: {
                Label("查看诊断与日志（本机）", systemImage: "doc.text.magnifyingglass")
                    .font(.footnote.weight(.semibold))
                    .frame(maxWidth: .infinity, minHeight: 44)
                    .background(Color(red: 0.98, green: 0.91, blue: 0.83), in: RoundedRectangle(cornerRadius: 10))
            }
            .buttonStyle(.plain)
            .foregroundStyle(Color(red: 0.52, green: 0.25, blue: 0.18))
            .accessibilityLabel("查看诊断与日志")
            Button(role: .destructive, action: onDelete) {
                Label("从库中删除游戏", systemImage: "trash")
                    .frame(maxWidth: .infinity, minHeight: 44)
                    .padding(.vertical, 8)
                    .background(Color.red.opacity(0.08), in: RoundedRectangle(cornerRadius: 10))
            }
            .buttonStyle(.plain)
            .accessibilityLabel("从库中删除游戏")
        }
    }
}

/// 详情页 sheet 关闭后要接着执行的动作（避免在详情 sheet 仍呈现时再弹全屏/相册/文件选择器）
private enum LibraryDetailFollowUp {
    case launch(LibraryItem)
    case delete(LibraryItem)
    case photo(LibraryItem)
    case file(LibraryItem)
}

struct LibraryView: View {
    @Environment(\.horizontalSizeClass) private var horizontalSizeClass
    @StateObject private var model = LibraryModel()
    @State private var section: LibrarySection = .all
    @State private var filter: LibraryFilter = .all
    @State private var sort: LibrarySort = .lastPlayed
    @State private var statsMetric: Int = 0
    @State private var statsRange: Int = 14
    @State private var query = ""
    @State private var selectedGame: LibraryItem?
    @State private var pendingDetailAction: LibraryDetailFollowUp?
    @State private var activeGame: ActiveGame?
    @State private var showArchivePicker = false
    @State private var showFolderPicker = false
    @State private var showFolderGuide = false
    @State private var settingsGame: LibraryItem?
    @State private var titleEditGame: LibraryItem?
    @State private var showSettings = false
    @State private var showDiagnostics = false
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

    private func lastPlayedTS(_ root: String, statsMap: [String: VGGameStats]) -> Double {
        if let value = statsMap[root]?.lastPlayedAt, value > 0 { return value }
        if VGSettings.lastPlayedRoot == root, let legacy = VGSettings.lastPlayedAt { return legacy }
        return 0
    }

    private var visibleGames: [LibraryItem] {
        var result = model.games
        let statsMap = VGPlayStats.all()
        switch section {
        case .all: break
        case .unplayed:
            result = result.filter { (statsMap[$0.root]?.playCount ?? 0) == 0 }
        case .recent:
            // 按最近成功启动时间排序；旧版 recentRoots 仅作为无统计时间时的兜底顺序
            let recentRoots = VGSettings.recentPlayedRoots
            result = result.filter { game in
                recentRoots.contains(game.root) || (statsMap[game.root]?.playCount ?? 0) > 0 || game.root == VGSettings.lastPlayedRoot
            }
            result.sort { lhs, rhs in
                let lt = lastPlayedTS(lhs.root, statsMap: statsMap)
                let rt = lastPlayedTS(rhs.root, statsMap: statsMap)
                if lt != rt { return lt > rt }
                let li = recentRoots.firstIndex(of: lhs.root) ?? Int.max
                let ri = recentRoots.firstIndex(of: rhs.root) ?? Int.max
                if li != ri { return li < ri }
                return lhs.title.localizedStandardCompare(rhs.title) == .orderedAscending
            }
        case .favorites: result = result.filter { VGSettings.isFavorite($0.root) }
        case .statistics: result = []
        }
        if !trimmedQuery.isEmpty {
            result = result.filter { $0.title.localizedCaseInsensitiveContains(trimmedQuery) || $0.engineName.localizedCaseInsensitiveContains(trimmedQuery) }
        }
        result = result.filter { game in
            let patch = model.patchInfo[game.root] ?? PatchInventory(entries: [])
            switch filter {
            case .all: return true
            case .unplayed: return (statsMap[game.root]?.playCount ?? 0) == 0
            // 筛选按“已发现的补丁文件”判断，与实际启动模式解耦
            case .translated: return patch.hasChinesePatch
            case .original: return !patch.hasChinesePatch
            case .patched: return !patch.entries.isEmpty
            }
        }
        switch sort {
        case .lastPlayed:
            result.sort { lhs, rhs in
                let lt = lastPlayedTS(lhs.root, statsMap: statsMap)
                let rt = lastPlayedTS(rhs.root, statsMap: statsMap)
                if lt != rt { return lt > rt }
                let lc = statsMap[lhs.root]?.playCount ?? 0
                let rc = statsMap[rhs.root]?.playCount ?? 0
                if lc != rc { return lc > rc }
                return lhs.title.localizedStandardCompare(rhs.title) == .orderedAscending
            }
        case .recent: break
        case .title: result.sort { $0.title.localizedStandardCompare($1.title) == .orderedAscending }
        case .engine: result.sort { $0.engineName.localizedStandardCompare($1.engineName) == .orderedAscending }
        }
        return result
    }

    private var trimmedQuery: String {
        query.trimmingCharacters(in: .whitespacesAndNewlines)
    }

    private func isRecentEmptyState(_ games: [LibraryItem]) -> Bool {
        section == .recent && trimmedQuery.isEmpty && filter == .all && games.isEmpty
    }

    private func isUnplayedEmptyState(_ games: [LibraryItem]) -> Bool {
        section == .unplayed && trimmedQuery.isEmpty && filter == .all && !model.games.isEmpty && games.isEmpty
    }

    private var lastPlayedGame: LibraryItem? {
        guard let root = VGSettings.lastPlayedRoot else { return nil }
        return model.games.first { $0.root == root }
    }

    @ViewBuilder private var rootContent: some View {
        if horizontalSizeClass == .compact {
            // iPhone / iPad 窄分屏：用 NavigationStack + 顶部分区条，侧栏不会把内容挡在第二列。
            NavigationStack {
                libraryContent
                    .navigationTitle("Moonreel")
                    .navigationBarTitleDisplayMode(.inline)
                    .toolbar {
                        ToolbarItemGroup(placement: .navigationBarTrailing) {
                            Button { showDiagnostics = true } label: {
                                Image(systemName: "doc.text.magnifyingglass")
                            }
                            .accessibilityLabel("诊断与日志")
                            Button { showSettings = true } label: {
                                Image(systemName: "gearshape.fill")
                            }
                            .accessibilityLabel("设置")
                        }
                    }
            }
        } else {
            NavigationSplitView {
                sidebar
            } detail: {
                libraryContent
            }
        }
    }

    private var gridColumns: [GridItem] {
        let compact = horizontalSizeClass == .compact
        return [GridItem(.adaptive(minimum: compact ? 150 : 180, maximum: compact ? 240 : 280), spacing: 18)]
    }

    private var compactSectionBar: some View {
        ScrollView(.horizontal, showsIndicators: false) {
            HStack(spacing: 8) {
                ForEach(LibrarySection.allCases) { item in
                    Button {
                        section = item
                    } label: {
                        Label(item.rawValue, systemImage: item.icon)
                            .font(.caption.weight(.semibold))
                            .foregroundStyle(section == item ? Color.white : Color(red: 0.50, green: 0.26, blue: 0.20))
                            .padding(.horizontal, 12)
                            .frame(minHeight: 44)
                            .background(section == item ? Color(red: 0.72, green: 0.33, blue: 0.24) : Color.white.opacity(0.8), in: Capsule())
                    }
                    .buttonStyle(.plain)
                    .accessibilityLabel(item.rawValue)
                }
            }
        }
    }

    var body: some View {
        rootContent
        .tint(Color(red: 0.69, green: 0.30, blue: 0.21))
        .background(Color(red: 0.99, green: 0.96, blue: 0.91))
        .safeAreaInset(edge: .bottom, spacing: 0) {
            if !model.importing {
                if let status = model.status {
                    statusToast(status, isError: true)
                } else if let notice = model.notice {
                    statusToast(notice, isError: false)
                }
            }
        }
        .sheet(item: $selectedGame, onDismiss: { handlePendingDetailAction() }) { game in
            GameDetailView(game: game,
                           cover: model.covers[game.root],
                           patch: model.patchInfo[game.root] ?? PatchInventory(entries: []),
                           useCn: GameLaunchMode.useCn(for: game.root),
                           favorite: VGSettings.isFavorite(game.root),
                           onLaunch: { pendingDetailAction = .launch(game); selectedGame = nil },
                           onToggleFavorite: { VGSettings.setFavorite(!VGSettings.isFavorite(game.root), root: game.root); model.objectWillChange.send() },
                           onToggleMode: { value in GameLaunchMode.setUseCn(value, for: game.root); model.objectWillChange.send() },
                           onPickCover: { pendingDetailAction = .photo(game); selectedGame = nil },
                           onPickFile: { pendingDetailAction = .file(game); selectedGame = nil },
                           onDelete: { pendingDetailAction = .delete(game); selectedGame = nil })
        }
        .fullScreenCover(item: $activeGame) { active in
            GameScreen(game: active.game, useCn: active.useCn)
        }
        .sheet(isPresented: $showSettings) { SettingsView() }
        .onChange(of: showSettings) { isOpen in
            if !isOpen { model.objectWillChange.send() }
        }
        .sheet(isPresented: $showDiagnostics) {
            NavigationStack {
                DiagnosticsView(showsDoneButton: true)
            }
        }
        .sheet(isPresented: $showArchivePicker) {
            ImportDocumentPicker(contentTypes: Self.importTypes, allowsMultipleSelection: true, asCopy: true,
                                 onPick: { urls in
                                     showArchivePicker = false
                                     VGLog.write("import: picker archives count=\(urls.count) names=\(urls.prefix(6).map { $0.lastPathComponent }.joined(separator: ","))")
                                     model.importArchives(urls)
                                 },
                                 onCancel: {
                                     showArchivePicker = false
                                     VGLog.write("import: picker archives cancel")
                                 })
        }
        .sheet(isPresented: $showFolderPicker) {
            ImportDocumentPicker(contentTypes: [.folder], allowsMultipleSelection: false, asCopy: false,
                                 onPick: { urls in
                                     showFolderPicker = false
                                     guard let first = urls.first else { return }
                                     VGLog.write("import: picker folder picked name=\(first.lastPathComponent)")
                                     model.importFolder(first)
                                 },
                                 onCancel: {
                                     showFolderPicker = false
                                     VGLog.write("import: picker folder cancel")
                                 })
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
        .sheet(item: $settingsGame, onDismiss: { model.reload(); model.objectWillChange.send() }) { game in
            GameSettingsView(game: game)
        }
        .sheet(item: $titleEditGame) { game in
            EditTitleView(game: game) { newTitle in
                VGPerGameAssist.setCustomTitle(newTitle, for: game.root)
                model.reload()
                model.showNotice(newTitle == nil ? "已恢复默认标题" : "标题已更新")
            }
        }
        .sheet(isPresented: $showFolderGuide) {
            FolderImportGuideView(onContinue: {
                showFolderGuide = false
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.35) { showFolderPicker = true }
            }, onCancel: { showFolderGuide = false })
        }
        .onOpenURL { model.importArchive($0) }
        .onAppear { model.reload() }
    }

    private func statusToast(_ status: String, isError: Bool = true) -> some View {
        HStack(alignment: .top, spacing: 10) {
            Image(systemName: isError ? "exclamationmark.triangle.fill" : "checkmark.circle.fill")
                .foregroundStyle(isError ? Color.orange : Color.green)
            Text(status)
                .font(.footnote)
                .foregroundStyle(Color(red: 0.27, green: 0.17, blue: 0.12))
                .fixedSize(horizontal: false, vertical: true)
            Spacer(minLength: 0)
            Button {
                if isError {
                    model.status = nil
                } else {
                    model.notice = nil
                }
            } label: {
                Image(systemName: "xmark.circle.fill")
                    .foregroundStyle(.secondary)
                    .frame(width: 44, height: 44)
            }
            .buttonStyle(.plain)
            .accessibilityLabel(isError ? "关闭错误提示" : "关闭提示")
        }
        .padding(.leading, 14).padding(.trailing, 4).padding(.vertical, 4)
        .background(.regularMaterial, in: RoundedRectangle(cornerRadius: 14))
        .shadow(color: .black.opacity(0.12), radius: 8, y: 3)
        .padding(.horizontal, 16).padding(.vertical, 8)
    }

    private func handlePendingDetailAction() {
        guard let action = pendingDetailAction else { return }
        pendingDetailAction = nil
        // 等详情 sheet 完全收起后再弹全屏游戏 / 相册 / 文件选择器或确认框
        DispatchQueue.main.async {
            switch action {
            case .launch(let game):
                launch(game)
            case .delete(let game):
                deleteTarget = game
            case .photo(let game):
                coverTarget = game
                showPhotoPicker = true
            case .file(let game):
                fileCoverTarget = game
                showFileCoverImporter = true
            }
        }
    }

    private var sidebar: some View {
        let statsMap = VGPlayStats.all()
        let unplayedCount = model.games.filter { (statsMap[$0.root]?.playCount ?? 0) == 0 }.count
        return VStack(alignment: .leading, spacing: 18) {
            HStack(spacing: 10) {
                Image(systemName: "books.vertical.fill").font(.title2).foregroundStyle(Color(red: 0.70, green: 0.30, blue: 0.22))
                VStack(alignment: .leading, spacing: 2) {
                    Text("Moonreel").font(.title3.weight(.bold))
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
                            .frame(maxWidth: .infinity, minHeight: 44, alignment: .leading)
                            .padding(.horizontal, 12)
                            .background(section == item ? Color(red: 0.96, green: 0.84, blue: 0.73) : .clear, in: RoundedRectangle(cornerRadius: 12))
                    }
                    .buttonStyle(.plain)
                }
            }
            Divider().padding(.horizontal, 12)
            VStack(alignment: .leading, spacing: 8) {
                Text("库状态").font(.caption.weight(.semibold)).foregroundStyle(.secondary).padding(.horizontal, 12)
                Label("游戏 \(model.games.count) 个", systemImage: "gamecontroller").font(.caption).foregroundStyle(.secondary).padding(.horizontal, 12)
                Label("未开始 \(unplayedCount) 个", systemImage: "hourglass").font(.caption).foregroundStyle(.secondary).padding(.horizontal, 12)
                Label("补丁 \(model.patchInfo.values.filter { !$0.entries.isEmpty }.count) 个", systemImage: "square.stack.3d.up").font(.caption).foregroundStyle(.secondary).padding(.horizontal, 12)
            }
            Spacer()
            VStack(alignment: .leading, spacing: 3) {
                Text("Moonreel 版本 " + VGLog.appVersion + "（构建 " + VGLog.appBuild + "）")
                    .font(.caption2.weight(.semibold))
                    .foregroundStyle(.secondary)
                Text("内置 " + String(LibraryItem.supportedEngineIDs.count) + " 个引擎 · 需要 iOS 16 及以上")
                    .font(.caption2)
                    .foregroundStyle(.secondary)
            }
            .padding(.horizontal, 12)
            .accessibilityElement(children: .combine)
            Button { showDiagnostics = true } label: {
                Label("诊断与日志", systemImage: "doc.text.magnifyingglass")
                    .frame(maxWidth: .infinity, minHeight: 44, alignment: .leading)
                    .padding(.horizontal, 12)
            }
            .buttonStyle(.plain).foregroundStyle(.secondary)
            .accessibilityLabel("诊断与日志")
            Button { showSettings = true } label: {
                Label("设置", systemImage: "gearshape.fill")
                    .frame(maxWidth: .infinity, minHeight: 44, alignment: .leading)
                    .padding(.horizontal, 12)
            }
            .buttonStyle(.plain).foregroundStyle(.secondary)
            .accessibilityLabel("设置")
        }
        .padding(.top, 22).padding(.horizontal, 8).padding(.bottom, 14)
        .background(Color(red: 0.98, green: 0.93, blue: 0.87))
        .navigationSplitViewColumnWidth(min: 205, ideal: 225, max: 260)
    }

    private var libraryContent: some View {
        // 每次刷新界面只计算一次可见列表（筛选 / 搜索 / 排序），避免多次重复排序与读取统计
        let games = visibleGames
        return ScrollView {
            VStack(alignment: .leading, spacing: 20) {
                if horizontalSizeClass == .compact {
                    compactSectionBar
                }
                HStack(alignment: .top) {
                    VStack(alignment: .leading, spacing: 5) {
                        Text(section.rawValue).font(.largeTitle.weight(.bold)).foregroundStyle(Color(red: 0.27, green: 0.17, blue: 0.12))
                        Text(section == .statistics ? "游玩数据与补丁概况" : "选择一部作品开始游戏")
                            .font(.subheadline).foregroundStyle(.secondary)
                    }
                    Spacer()
                    HStack(spacing: 8) {
                        Button { showArchivePicker = true } label: {
                            Label("导入压缩包", systemImage: "plus")
                                .font(.subheadline.weight(.semibold)).foregroundStyle(.white)
                                .padding(.horizontal, 12).frame(minHeight: 44)
                                .background(Color(red: 0.74, green: 0.34, blue: 0.25), in: Capsule())
                        }
                        .buttonStyle(.plain).accessibilityLabel("导入压缩包")
                        Button { showFolderGuide = true } label: {
                            Label("导入文件夹", systemImage: "folder")
                                .font(.subheadline.weight(.semibold)).foregroundStyle(Color(red: 0.56, green: 0.23, blue: 0.17))
                                .padding(.horizontal, 12).frame(minHeight: 44)
                                .background(Color.white.opacity(0.85), in: Capsule())
                        }
                        .buttonStyle(.plain).accessibilityLabel("导入文件夹")
                    }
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
                        if !query.isEmpty {
                            Button { query = "" } label: {
                                Image(systemName: "xmark.circle.fill")
                                    .foregroundStyle(.secondary)
                                    .frame(width: 44, height: 44)
                                    .contentShape(Rectangle())
                            }
                            .buttonStyle(.plain)
                            .accessibilityLabel("清空搜索")
                        }
                    }
                    .padding(.leading, 12).padding(.trailing, 2).padding(.vertical, 2)
                    .background(.white.opacity(0.76), in: RoundedRectangle(cornerRadius: 13))
                    ScrollView(.horizontal, showsIndicators: false) {
                        HStack(spacing: 8) {
                            ForEach(LibraryFilter.allCases) { item in
                                Button { filter = item } label: {
                                    Text(item.rawValue).font(.caption.weight(.semibold)).foregroundStyle(filter == item ? .white : Color(red: 0.50, green: 0.26, blue: 0.20)).padding(.horizontal, 12).frame(minHeight: 44).background(filter == item ? Color(red: 0.72, green: 0.33, blue: 0.24) : Color.white.opacity(0.8), in: Capsule())
                                }.buttonStyle(.plain).accessibilityLabel("筛选：" + item.rawValue)
                            }
                            Menu {
                                ForEach(LibrarySort.allCases) { item in Button { sort = item } label: { Label(item.rawValue, systemImage: sort == item ? "checkmark" : "arrow.up.arrow.down") } }
                            } label: { Label("排序：\(sort.rawValue)", systemImage: "arrow.up.arrow.down").font(.caption.weight(.semibold)).foregroundStyle(Color(red: 0.50, green: 0.26, blue: 0.20)).padding(.horizontal, 12).frame(minHeight: 44).background(Color.white.opacity(0.8), in: Capsule()) }
                        }
                    }
                    if filter == .unplayed {
                        Text("筛选按成功启动记录统计：尚未成功开始过的游戏显示在此。")
                            .font(.caption2).foregroundStyle(.secondary)
                    } else if filter != .all {
                        Text("筛选按已发现的补丁文件统计，不代表已加载；实际挂载以引擎与诊断日志为准。")
                            .font(.caption2).foregroundStyle(.secondary)
                    }
                }
                if section == .statistics { statisticsView } else if games.isEmpty { emptyView(games) } else {
                    LazyVGrid(columns: gridColumns, spacing: 20) {
                        ForEach(games) { game in
                            WarmGameCard(game: game, cover: model.covers[game.root], patch: model.patchInfo[game.root] ?? PatchInventory(entries: []), useCn: GameLaunchMode.useCn(for: game.root), favorite: VGSettings.isFavorite(game.root), onLaunch: { launch(game) }, onSelect: { selectedGame = game }, onToggleFavorite: { VGSettings.setFavorite(!VGSettings.isFavorite(game.root), root: game.root); model.objectWillChange.send() })
                                .contextMenu {
                                    Button { settingsGame = game } label: { Label("游戏设置…", systemImage: "slider.horizontal.3") }
                                    Button {
                                        VGSettings.setFavorite(!VGSettings.isFavorite(game.root), root: game.root)
                                        model.objectWillChange.send()
                                    } label: {
                                        Label(VGSettings.isFavorite(game.root) ? "取消收藏" : "收藏",
                                              systemImage: VGSettings.isFavorite(game.root) ? "star.slash" : "star")
                                    }
                                    Button { titleEditGame = game } label: { Label("修改显示标题…", systemImage: "pencil") }
                                    Button {
                                        let hidden = VGPerGameAssist.isCoverHidden(for: game.root)
                                        VGPerGameAssist.setCoverHidden(!hidden, for: game.root)
                                        model.reload()
                                    } label: {
                                        Label(VGPerGameAssist.isCoverHidden(for: game.root) ? "恢复封面" : "隐藏封面", systemImage: VGPerGameAssist.isCoverHidden(for: game.root) ? "eye" : "eye.slash")
                                    }
                                    Button { showDiagnostics = true } label: { Label("诊断与日志…", systemImage: "doc.text.magnifyingglass") }
                                    Divider()
                                    Button(role: .destructive) { deleteTarget = game } label: { Label("移出游戏库", systemImage: "trash") }
                                }
                        }
                    }
                }
            }
            .padding(.horizontal, horizontalSizeClass == .compact ? 18 : 26)
            .padding(.top, horizontalSizeClass == .compact ? 14 : 26)
            .padding(.bottom, 34)
        }
        .refreshable { model.reload() }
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
        .accessibilityElement(children: .combine)
        .accessibilityLabel("继续游戏：" + game.title)
    }

    private func emptyTitle(_ games: [LibraryItem]) -> String {
        if model.games.isEmpty { return "游戏库还是空的" }
        if isUnplayedEmptyState(games) { return "所有游戏都已开始" }
        if isRecentEmptyState(games) { return "还没有游玩记录" }
        return "没有符合条件的游戏"
    }

    private func emptyMessage(_ games: [LibraryItem]) -> String {
        if model.games.isEmpty { return "导入压缩包后，作品会出现在这里。" }
        if isUnplayedEmptyState(games) { return "未开始的游戏会出现在这里；可切换其他分区或导入新游戏。" }
        if isRecentEmptyState(games) { return "从游戏卡片成功启动一部作品后，它会出现在最近游玩中。" }
        return "试试更换筛选条件或搜索关键词。"
    }

    private var emptyEngineHintText: String {
        let total = String(LibraryItem.supportedEngineIDs.count)
        let names = LibraryItem.supportedEngineIDs.prefix(6).map { LibraryItem.displayName(forEngine: $0) }
        let preview = names.joined(separator: " · ")
        return "支持 " + total + " 个引擎：" + preview + " 等；导入后自动识别引擎。"
    }

    private func emptyView(_ games: [LibraryItem]) -> some View {
        VStack(spacing: 12) {
            Image(systemName: "books.vertical").font(.system(size: 48, weight: .light)).foregroundStyle(Color(red: 0.73, green: 0.48, blue: 0.38))
            Text(emptyTitle(games)).font(.title3.weight(.semibold))
            Text(emptyMessage(games)).font(.footnote).foregroundStyle(.secondary).multilineTextAlignment(.center)
            if model.games.isEmpty {
                HStack(spacing: 12) {
                    Button("导入压缩包") { showArchivePicker = true }
                        .buttonStyle(.borderedProminent)
                        .frame(minHeight: 44)
                    Button("导入文件夹") { showFolderGuide = true }
                        .buttonStyle(.bordered)
                        .frame(minHeight: 44)
                }
                Text(emptyEngineHintText)
                    .font(.caption2)
                    .foregroundStyle(.secondary)
                    .multilineTextAlignment(.center)
                    .padding(.horizontal, 24)
                    .fixedSize(horizontal: false, vertical: true)
            }
        }.frame(maxWidth: .infinity).padding(.vertical, 70)
    }

    private struct EngineCount: Identifiable {
        let id: String
        let name: String
        let count: Int
    }

    private var statisticsView: some View {
        let patched = model.patchInfo.values.filter { !$0.entries.isEmpty }.count
        let favorites = model.games.filter { VGSettings.isFavorite($0.root) }.count
        let totals = VGPlayStats.totals()
        let today = VGPlayStats.windowAll()
        let streak = VGPlayStats.currentStreak()
        let gameCountText = String(model.games.count)
        let playedText = String(totals.playedGames) + " / " + String(model.games.count)
        let favoriteText = String(favorites)
        let patchedText = String(patched)
        let durationText = VGPlayStats.formattedDuration(totals.totalSeconds)
        let sessionsText = String(totals.totalSessions) + " 次"
        let last30Text = String(totals.last30Count) + " 次 · " + VGPlayStats.formattedDuration(totals.last30Seconds)
        let todayText = today.isEmpty ? "0 分钟" : VGPlayStats.formattedDuration(today.seconds)
        let streakText = String(streak) + " 天"
        let engineCounts: [EngineCount] = statisticsEngineCounts()
        return VStack(alignment: .leading, spacing: 14) {
            LazyVGrid(columns: [GridItem(.adaptive(minimum: horizontalSizeClass == .compact ? 138 : 168, maximum: 240), spacing: 10)], spacing: 10) {
                statCard(title: "游戏总数", value: gameCountText, icon: "gamecontroller.fill")
                statCard(title: "已开始游戏", value: playedText, icon: "play.circle.fill")
                statCard(title: "我的收藏", value: favoriteText, icon: "star.fill")
                statCard(title: "已检测补丁", value: patchedText, icon: "square.stack.3d.up.fill")
                statCard(title: "累计时长", value: durationText, icon: "clock.fill")
                statCard(title: "累计游玩", value: sessionsText, icon: "arrow.clockwise.circle.fill")
                statCard(title: "近 30 天", value: last30Text, icon: "calendar")
                statCard(title: "今日游玩", value: todayText, icon: "sun.max.fill")
                statCard(title: "连续游玩", value: streakText, icon: "flame.fill")
            }
            trendBox
            GroupBox("补丁覆盖概况") {
                VStack(alignment: .leading, spacing: 8) {
                    Text("每个游戏会在详情页列出已发现的汉化、字体、修正、升级与覆盖文件；是否加载由引擎决定，以引擎日志与诊断页为准，未检测到的文件不会被虚报为已加载。")
                        .font(.footnote).foregroundStyle(.secondary)
                    ForEach(model.games.prefix(10)) { game in
                        let patch = model.patchInfo[game.root] ?? PatchInventory(entries: [])
                        HStack {
                            Text(game.title).lineLimit(1)
                            Spacer()
                            Text(patch.entries.isEmpty ? "原版" : "已发现 " + String(patch.entries.count) + " 个文件")
                                .font(.caption).foregroundStyle(.secondary)
                        }
                    }
                }.padding(.vertical, 4)
            }
            if !engineCounts.isEmpty {
                GroupBox("引擎分布") {
                    VStack(alignment: .leading, spacing: 8) {
                        ForEach(engineCounts) { item in
                            HStack {
                                Text(item.name).lineLimit(1)
                                Spacer()
                                Text(String(item.count) + " 个").font(.caption).foregroundStyle(.secondary)
                            }
                        }
                        Text("按游戏库扫描结果统计（仅展示，不改变引擎识别与启动方式）。")
                            .font(.caption2).foregroundStyle(.secondary)
                    }.padding(.vertical, 4)
                }
            }
        }
    }

    /// 按引擎显示名称汇总游戏数量（数量多的在前，同数量按名称排序）
    private func statisticsEngineCounts() -> [EngineCount] {
        var order: [String] = []
        var counts: [String: Int] = [:]
        for game in model.games {
            let name = game.engineName
            if counts[name] == nil { order.append(name) }
            counts[name] = (counts[name] ?? 0) + 1
        }
        return order.map { EngineCount(id: $0, name: $0, count: counts[$0] ?? 0) }
            .sorted { lhs, rhs in lhs.count != rhs.count ? lhs.count > rhs.count : lhs.name < rhs.name }
    }

    private var trendBox: some View {
        let days = [7, 14, 30].contains(statsRange) ? statsRange : 14
        let points = VGPlayStats.dailyPoints(days: days)
        let isDuration = statsMetric == 0
        let values = points.map { isDuration ? ($0.seconds / 60.0) : Double($0.count) }
        let peak = values.max() ?? 0
        let maxValue = max(peak, 1.0)
        let totalSeconds = points.reduce(0.0) { $0 + $1.seconds }
        let peakSeconds = points.map { $0.seconds }.max() ?? 0
        let totalCount = points.reduce(0) { $0 + $1.count }
        let peakCount = points.map { $0.count }.max() ?? 0
        let totalText: String
        let peakText: String
        if isDuration {
            totalText = VGPlayStats.formattedDuration(totalSeconds)
            peakText = VGPlayStats.formattedDuration(peakSeconds)
        } else {
            totalText = String(totalCount) + " 次"
            peakText = String(peakCount) + " 次"
        }
        let activeDays = points.filter { $0.count > 0 }.count
        let bestPoint = points.max { lhs, rhs in
            let lv = isDuration ? lhs.seconds : Double(lhs.count)
            let rv = isDuration ? rhs.seconds : Double(rhs.count)
            return lv < rv
        }
        let bestText: String?
        if let best = bestPoint, best.count > 0 {
            let bestValue = isDuration ? VGPlayStats.formattedDuration(best.seconds) : (String(best.count) + " 次")
            bestText = "最活跃的一天：" + best.fullLabel + "（" + bestValue + "）· 有游玩记录 " + String(activeDays) + " 天"
        } else {
            bestText = nil
        }
        let titleText: String
        switch days {
        case 7: titleText = "近 7 天游玩趋势"
        case 30: titleText = "近 30 天游玩趋势"
        default: titleText = "近 14 天游玩趋势"
        }
        return GroupBox(titleText) {
            VStack(alignment: .leading, spacing: 10) {
                Picker("趋势指标", selection: $statsMetric) {
                    Text("游玩时长（分钟）").tag(0)
                    Text("游玩次数").tag(1)
                }
                .pickerStyle(.segmented)
                .frame(minHeight: 44)
                .accessibilityLabel("趋势图指标")
                Picker("趋势范围", selection: $statsRange) {
                    Text("近 7 天").tag(7)
                    Text("近 14 天").tag(14)
                    Text("近 30 天").tag(30)
                }
                .pickerStyle(.segmented)
                .frame(minHeight: 44)
                .accessibilityLabel("趋势图时间范围")
                Text("近 " + String(days) + " 天合计 " + totalText + " · 单日峰值 " + peakText)
                    .font(.footnote.weight(.semibold))
                    .foregroundStyle(Color(red: 0.42, green: 0.21, blue: 0.15))
                    .fixedSize(horizontal: false, vertical: true)
                if let bestText {
                    Text(bestText)
                        .font(.caption)
                        .foregroundStyle(.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                }
                if points.isEmpty {
                    Text("暂无趋势数据").font(.footnote).foregroundStyle(.secondary)
                } else {
                    HStack(alignment: .bottom, spacing: points.count > 14 ? 2 : 4) {
                        ForEach(points) { point in
                            trendBar(point: point, isDuration: isDuration, maxValue: maxValue)
                        }
                    }
                    .frame(height: 126, alignment: .bottom)
                    .frame(maxWidth: 560, alignment: .leading)
                    .accessibilityElement(children: .contain)
                }
                Text("按成功启动的会话统计（每游戏保留最近 240 次）；时长为 App 前台累计，每 15 秒写入检查点，异常退出最多丢失约 15 秒。")
                    .font(.caption2).foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            }
        }
    }

    private func trendBar(point: VGPlayDailyPoint, isDuration: Bool, maxValue: Double) -> some View {
        let raw = isDuration ? (point.seconds / 60.0) : Double(point.count)
        let ratio = maxValue > 0 ? min(1.0, max(0.0, raw / maxValue)) : 0.0
        let barHeight: CGFloat = raw > 0 ? max(6, CGFloat(ratio) * 84) : 2
        let barColor = raw > 0 ? Color(red: 0.76, green: 0.34, blue: 0.25) : Color(red: 0.82, green: 0.70, blue: 0.62).opacity(0.45)
        let valueText = isDuration ? VGPlayStats.formattedDuration(point.seconds) : String(point.count) + " 次"
        return VStack(spacing: 4) {
            Spacer(minLength: 0)
            RoundedRectangle(cornerRadius: 4, style: .continuous)
                .fill(barColor)
                .frame(height: barHeight)
            Text(point.dayLabel)
                .font(.system(size: 9))
                .foregroundStyle(.secondary)
                .lineLimit(1)
                .minimumScaleFactor(0.55)
        }
        .frame(maxWidth: .infinity)
        .frame(height: 126, alignment: .bottom)
        .accessibilityElement(children: .ignore)
        .accessibilityLabel(point.fullLabel + "：" + valueText)
    }

    private func statCard(title: String, value: String, icon: String) -> some View {
        VStack(alignment: .leading, spacing: 8) {
            Image(systemName: icon).foregroundStyle(Color(red: 0.70, green: 0.30, blue: 0.22))
            Text(value).font(.title3.weight(.bold)).lineLimit(1).minimumScaleFactor(0.55)
            Text(title).font(.caption).foregroundStyle(.secondary)
        }
        .frame(maxWidth: .infinity, alignment: .leading)
        .padding(14)
        .background(.white.opacity(0.75), in: RoundedRectangle(cornerRadius: 14))
        .accessibilityElement(children: .combine)
        .accessibilityLabel(title + "：" + value)
    }

    private func launch(_ game: LibraryItem) {
        let useCn = GameLaunchMode.useCn(for: game.root)
        let assist = VGPerGameAssist.summary(for: game.root)
        VGSettings.recordLaunch(root: game.root)
        VGLog.write("game.launch title=\(game.title) engine=\(game.engine) root=\(game.root) useCn=\(useCn) \(assist)")
        activeGame = ActiveGame(game: game, useCn: useCn)
    }
}
