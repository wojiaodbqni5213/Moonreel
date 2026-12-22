// Moonreel iOS — F-15 截图管理 / 画廊导出（游戏内相机按钮或手柄按键把当前核心帧存为 PNG 到 Documents/Screenshots/）
// 全中文、Moonreel 暖色风格；只读写 App 自己的 Documents/Screenshots/，分享由用户主动发起。
import SwiftUI
import UIKit
import ImageIO

struct VGScreenshotRecord: Identifiable, Hashable {
    let url: URL
    let name: String
    let byteCount: Int
    let createdAt: Date
    let gameKey: String
    let gameTitle: String

    var id: String { url.path }
    var createdText: String { VGToolbox.dateTimeText(createdAt) }
}

/// 截图存储：Documents/Screenshots/<游戏键>/shot-<时间戳>.png
enum VGScreenshotStore {
    static let gameMetaPrefix = "vgemu.shot.game."

    static var rootDir: URL {
        return VGToolbox.docs.appendingPathComponent("Screenshots", isDirectory: true)
    }

    static func directory(forGame root: String) -> URL {
        return rootDir.appendingPathComponent(VGToolbox.gameKey(for: root), isDirectory: true)
    }

    private static func rememberGame(key: String, title: String) {
        UserDefaults.standard.set(title, forKey: gameMetaPrefix + key)
    }

    /// 把当前软件帧（RGBA8，原始分辨率）编码为 PNG 并保存；返回记录，失败返回 nil 并写日志
    @discardableResult
    static func save(rgba: Data, width: Int, height: Int, gameRoot: String, gameTitle: String) -> VGScreenshotRecord? {
        let fm = FileManager.default
        guard width > 0, height > 0, rgba.count == width * height * 4 else {
            VGLog.write("shot.save.fail reason=bad-frame width=\(width) height=\(height) bytes=\(rgba.count)")
            return nil
        }
        let bytesPerRow = width * 4
        let bitmapInfo = CGBitmapInfo(rawValue: CGImageAlphaInfo.noneSkipLast.rawValue | CGBitmapInfo.byteOrder32Big.rawValue)
        guard let provider = CGDataProvider(data: rgba as CFData),
              let cgImage = CGImage(width: width, height: height, bitsPerComponent: 8, bitsPerPixel: 32,
                                    bytesPerRow: bytesPerRow, space: CGColorSpaceCreateDeviceRGB(), bitmapInfo: bitmapInfo,
                                    provider: provider, decode: nil, shouldInterpolate: false, intent: .defaultIntent),
              let png = UIImage(cgImage: cgImage).pngData() else {
            VGLog.write("shot.save.fail reason=encode-failed size=\(width)x\(height)")
            return nil
        }
        let key = VGToolbox.gameKey(for: gameRoot)
        let dir = rootDir.appendingPathComponent(key, isDirectory: true)
        let now = Date()
        let stamp = VGToolbox.fileStampText(now)
        var name = "shot-" + stamp + ".png"
        var url = dir.appendingPathComponent(name)
        var suffix = 2
        while fm.fileExists(atPath: url.path) {
            name = "shot-" + stamp + "-" + String(suffix) + ".png"
            url = dir.appendingPathComponent(name)
            suffix += 1
        }
        do {
            try fm.createDirectory(at: dir, withIntermediateDirectories: true)
            try png.write(to: url, options: .atomic)
        } catch {
            VGLog.write("shot.save.fail reason=\(error.localizedDescription)")
            return nil
        }
        rememberGame(key: key, title: gameTitle)
        VGLog.write("shot.save game=\(key) file=\(name) bytes=\(png.count) size=\(width)x\(height)")
        return VGScreenshotRecord(url: url, name: name, byteCount: png.count, createdAt: now, gameKey: key, gameTitle: gameTitle)
    }

    /// 全部截图（按时间倒序）
    static func list() -> [VGScreenshotRecord] {
        let fm = FileManager.default
        guard let gameDirs = try? fm.contentsOfDirectory(at: rootDir, includingPropertiesForKeys: [.isDirectoryKey], options: [.skipsHiddenFiles]) else {
            return []
        }
        var out: [VGScreenshotRecord] = []
        let keys: [URLResourceKey] = [.isRegularFileKey, .fileSizeKey, .contentModificationDateKey]
        for gdir in gameDirs {
            guard let values = try? gdir.resourceValues(forKeys: [.isDirectoryKey]), values.isDirectory == true else { continue }
            let key = gdir.lastPathComponent
            let title = UserDefaults.standard.string(forKey: gameMetaPrefix + key) ?? "未知游戏"
            let files = (try? fm.contentsOfDirectory(at: gdir, includingPropertiesForKeys: keys, options: [.skipsHiddenFiles])) ?? []
            for file in files where file.pathExtension.lowercased() == "png" {
                guard let fv = try? file.resourceValues(forKeys: Set(keys)), fv.isRegularFile == true else { continue }
                out.append(VGScreenshotRecord(url: file, name: file.lastPathComponent, byteCount: fv.fileSize ?? 0,
                                              createdAt: fv.contentModificationDate ?? Date.distantPast,
                                              gameKey: key, gameTitle: title))
            }
        }
        out.sort { $0.createdAt > $1.createdAt }
        return out
    }

    private static func pruneEmptyGameDir(_ key: String) {
        let fm = FileManager.default
        let dir = rootDir.appendingPathComponent(key, isDirectory: true)
        if let items = try? fm.contentsOfDirectory(atPath: dir.path), items.isEmpty {
            try? fm.removeItem(at: dir)
        }
    }

    /// 删除单张截图（仅限 Documents/Screenshots/ 之内）
    @discardableResult
    static func delete(_ record: VGScreenshotRecord) -> Bool {
        let fm = FileManager.default
        let base = rootDir.standardizedFileURL.path + "/"
        guard record.url.standardizedFileURL.path.hasPrefix(base) else { return false }
        do {
            try fm.removeItem(at: record.url)
        } catch {
            return false
        }
        pruneEmptyGameDir(record.gameKey)
        VGLog.write("shot.delete file=\(record.name)")
        return true
    }

    static func deleteAll() -> Int {
        let records = list()
        var removed = 0
        for record in records where delete(record) {
            removed += 1
        }
        VGLog.write("shot.delete.all removed=\(removed)")
        return removed
    }

    static func totalStats() -> (count: Int, bytes: Int) {
        let records = list()
        return (records.count, records.reduce(0) { $0 + $1.byteCount })
    }

    /// 用 ImageIO 按最大边长生成缩略图（列表滚动不读整张原图）
    static func thumbnail(url: URL, maxPixel: Int = 360) -> UIImage? {
        guard let source = CGImageSourceCreateWithURL(url as CFURL, nil) else { return nil }
        let options: [CFString: Any] = [
            kCGImageSourceCreateThumbnailFromImageAlways: true,
            kCGImageSourceCreateThumbnailWithTransform: true,
            kCGImageSourceThumbnailMaxPixelSize: maxPixel,
            kCGImageSourceShouldCacheImmediately: true
        ]
        guard let cgImage = CGImageSourceCreateThumbnailAtIndex(source, 0, options as CFDictionary) else { return nil }
        return UIImage(cgImage: cgImage)
    }

    static func image(url: URL) -> UIImage? {
        return UIImage(contentsOfFile: url.path)
    }
}

/// 截图管理页：列表 / 筛选 / 预览 / 分享导出 / 删除 / 清空
struct ScreenshotGalleryView: View {
    @State private var records: [VGScreenshotRecord] = []
    @State private var filterKey = ""
    @State private var preview: VGScreenshotRecord?
    @State private var showClearConfirm = false
    @State private var notice: String?

    private struct GameFilter: Identifiable {
        let id: String
        let title: String
    }

    private var gameFilters: [GameFilter] {
        var order: [String] = []
        var titles: [String: String] = [:]
        for record in records where titles[record.gameKey] == nil {
            titles[record.gameKey] = record.gameTitle
            order.append(record.gameKey)
        }
        return order.map { key in
            GameFilter(id: key, title: titles[key] ?? "未知游戏")
        }
    }

    private var visible: [VGScreenshotRecord] {
        if filterKey.isEmpty { return records }
        return records.filter { $0.gameKey == filterKey }
    }

    private var totalBytes: Int {
        records.reduce(0) { $0 + $1.byteCount }
    }

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 14) {
                headerCard
                if records.isEmpty {
                    emptyCard
                } else {
                    filterBar
                    LazyVGrid(columns: [GridItem(.adaptive(minimum: 150), spacing: 12)], spacing: 12) {
                        ForEach(visible) { record in
                            Button {
                                preview = record
                            } label: {
                                ScreenshotCard(record: record)
                            }
                            .buttonStyle(.plain)
                            .accessibilityLabel("查看截图 " + record.gameTitle + "，" + record.createdText)
                            .contextMenu {
                                ShareLink(item: record.url) {
                                    Label("分享 / 导出", systemImage: "square.and.arrow.up")
                                }
                                Button(role: .destructive) {
                                    deleteRecord(record)
                                } label: {
                                    Label("删除", systemImage: "trash")
                                }
                            }
                        }
                    }
                }
                if let notice {
                    Text(notice)
                        .font(.footnote)
                        .foregroundStyle(VGToolPalette.accentDeep)
                        .fixedSize(horizontal: false, vertical: true)
                }
            }
            .padding(16)
        }
        .background(VGToolPalette.paper.ignoresSafeArea())
        .navigationTitle("截图管理")
        .navigationBarTitleDisplayMode(.inline)
        .toolbar {
            ToolbarItem(placement: .navigationBarTrailing) {
                Button(role: .destructive) {
                    showClearConfirm = true
                } label: {
                    Image(systemName: "trash")
                }
                .disabled(records.isEmpty)
                .accessibilityLabel("清空全部截图")
            }
        }
        .onAppear { reload() }
        .sheet(item: $preview) { record in
            NavigationStack {
                ScreenshotDetailView(record: record, onDelete: {
                    preview = nil
                    DispatchQueue.main.asyncAfter(deadline: .now() + 0.35) {
                        deleteRecord(record)
                    }
                })
            }
        }
        .confirmationDialog("清空全部截图？", isPresented: $showClearConfirm, titleVisibility: .visible) {
            Button("清空", role: .destructive) { clearAll() }
            Button("取消", role: .cancel) {}
        } message: {
            Text("会删除 Documents/Screenshots/ 里的全部截图文件，无法恢复。")
        }
    }

    private var headerCard: some View {
        HStack(alignment: .top, spacing: 10) {
            Image(systemName: "photo.stack.fill")
                .foregroundStyle(VGToolPalette.accent)
            VStack(alignment: .leading, spacing: 4) {
                Text("共 " + String(records.count) + " 张截图 · 占用 " + VGToolbox.bytesText(totalBytes))
                    .font(.footnote.weight(.semibold))
                    .foregroundStyle(VGToolPalette.ink)
                Text("游戏内点右上角相机按钮（或按手柄「截图」键，默认 R3）可把当前画面存为 PNG 到 Documents/Screenshots/。截图是核心的原始软件帧（未叠加显示层滤镜）；点缩略图预览并分享 / 导出。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            }
        }
        .padding(12)
        .frame(maxWidth: .infinity, alignment: .leading)
        .background(VGToolPalette.warm, in: RoundedRectangle(cornerRadius: 14))
    }

    private var emptyCard: some View {
        VStack(spacing: 10) {
            Image(systemName: "camera.viewfinder")
                .font(.system(size: 40, weight: .light))
                .foregroundStyle(VGToolPalette.accent.opacity(0.75))
            Text("还没有截图")
                .font(.subheadline.weight(.semibold))
                .foregroundStyle(VGToolPalette.ink)
            Text("进入游戏后点右上角的相机按钮即可截图；游戏外接手柄时也可按映射为「保存当前画面到截图画廊」的按键（默认右摇杆按下 R3）。")
                .font(.caption)
                .foregroundStyle(.secondary)
                .multilineTextAlignment(.center)
                .fixedSize(horizontal: false, vertical: true)
        }
        .frame(maxWidth: .infinity)
        .padding(.vertical, 46)
        .padding(.horizontal, 16)
        .background(Color.white.opacity(0.75), in: RoundedRectangle(cornerRadius: 16))
    }

    private var filterBar: some View {
        ScrollView(.horizontal, showsIndicators: false) {
            HStack(spacing: 8) {
                filterChip(title: "全部（" + String(records.count) + "）", selected: filterKey.isEmpty) {
                    filterKey = ""
                }
                ForEach(gameFilters) { item in
                    filterChip(title: item.title, selected: filterKey == item.id) {
                        filterKey = item.id
                    }
                }
            }
        }
    }

    private func filterChip(title: String, selected: Bool, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Text(title)
                .font(.caption.weight(.semibold))
                .foregroundStyle(selected ? Color.white : VGToolPalette.accentDeep)
                .lineLimit(1)
                .padding(.horizontal, 12)
                .frame(minHeight: 36)
                .background(selected ? VGToolPalette.accent : Color.white.opacity(0.85), in: Capsule())
        }
        .buttonStyle(.plain)
        .accessibilityLabel("筛选：" + title)
    }

    private func reload() {
        records = VGScreenshotStore.list()
        if !filterKey.isEmpty && !gameFilters.contains(where: { $0.id == filterKey }) {
            filterKey = ""
        }
    }

    private func deleteRecord(_ record: VGScreenshotRecord) {
        if VGScreenshotStore.delete(record) {
            notice = "已删除 " + record.name + "。"
        } else {
            notice = "删除失败：" + record.name
        }
        reload()
    }

    private func clearAll() {
        let removed = VGScreenshotStore.deleteAll()
        notice = "已清空 " + String(removed) + " 张截图。"
        reload()
    }
}

private struct ScreenshotCard: View {
    let record: VGScreenshotRecord
    @State private var thumb: UIImage?

    var body: some View {
        VStack(alignment: .leading, spacing: 6) {
            ZStack {
                RoundedRectangle(cornerRadius: 10)
                    .fill(Color.black.opacity(0.06))
                if let thumb {
                    Image(uiImage: thumb)
                        .resizable()
                        .scaledToFit()
                        .clipShape(RoundedRectangle(cornerRadius: 10))
                } else {
                    Image(systemName: "photo")
                        .font(.title3)
                        .foregroundStyle(.secondary)
                }
            }
            .frame(height: 104)
            .frame(maxWidth: .infinity)
            .clipped()
            Text(record.gameTitle)
                .font(.caption.weight(.semibold))
                .foregroundStyle(VGToolPalette.ink)
                .lineLimit(1)
            Text(record.createdText + " · " + VGToolbox.bytesText(record.byteCount))
                .font(.caption2)
                .foregroundStyle(.secondary)
                .lineLimit(1)
        }
        .padding(8)
        .background(Color.white.opacity(0.88), in: RoundedRectangle(cornerRadius: 14))
        .overlay(RoundedRectangle(cornerRadius: 14).stroke(Color.white.opacity(0.6), lineWidth: 1))
        .shadow(color: VGToolPalette.head.opacity(0.08), radius: 6, y: 3)
        .task(id: record.url) {
            let url = record.url
            let image = await Task.detached(priority: .utility) {
                VGScreenshotStore.thumbnail(url: url, maxPixel: 360)
            }.value
            if !Task.isCancelled {
                thumb = image
            }
        }
    }
}

private struct ScreenshotDetailView: View {
    let record: VGScreenshotRecord
    let onDelete: () -> Void
    @Environment(\.dismiss) private var dismiss
    @State private var fullImage: UIImage?
    @State private var confirmDelete = false

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 12) {
                if let fullImage {
                    Image(uiImage: fullImage)
                        .resizable()
                        .scaledToFit()
                        .clipShape(RoundedRectangle(cornerRadius: 12))
                        .frame(maxWidth: .infinity)
                        .background(Color.black.opacity(0.05), in: RoundedRectangle(cornerRadius: 12))
                } else {
                    ZStack {
                        RoundedRectangle(cornerRadius: 12).fill(Color.black.opacity(0.06))
                        ProgressView()
                    }
                    .frame(height: 200)
                }
                Text(record.gameTitle)
                    .font(.headline)
                    .foregroundStyle(VGToolPalette.ink)
                Text("文件：" + record.name)
                    .font(.caption)
                    .foregroundStyle(.secondary)
                    .textSelection(.enabled)
                Text("时间：" + record.createdText + " · 大小：" + VGToolbox.bytesText(record.byteCount))
                    .font(.caption)
                    .foregroundStyle(.secondary)

                ShareLink(item: record.url) {
                    Label("分享 / 导出图片", systemImage: "square.and.arrow.up")
                        .font(.subheadline.weight(.semibold))
                        .foregroundStyle(.white)
                        .frame(maxWidth: .infinity, minHeight: 44)
                        .background(VGToolPalette.accent, in: RoundedRectangle(cornerRadius: 12))
                }
                .buttonStyle(.plain)
                .accessibilityLabel("分享或导出这张截图")

                Button(role: .destructive) {
                    confirmDelete = true
                } label: {
                    Label("删除这张截图", systemImage: "trash")
                        .font(.footnote.weight(.semibold))
                        .frame(maxWidth: .infinity, minHeight: 44)
                }
                .buttonStyle(.bordered)

                Text("截图保存在 Documents/Screenshots/（App 文档目录）；分享面板里可存到「文件」、隔空投送或保存到照片。删除只影响这张截图文件，不影响游戏与存档。")
                    .font(.caption2)
                    .foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            }
            .padding(16)
        }
        .background(VGToolPalette.paper.ignoresSafeArea())
        .navigationTitle("截图详情")
        .navigationBarTitleDisplayMode(.inline)
        .toolbar {
            ToolbarItem(placement: .navigationBarTrailing) {
                Button("完成") { dismiss() }
                    .accessibilityLabel("完成并关闭截图详情")
            }
        }
        .onAppear {
            fullImage = VGScreenshotStore.image(url: record.url)
        }
        .confirmationDialog("删除这张截图？", isPresented: $confirmDelete, titleVisibility: .visible) {
            Button("删除", role: .destructive) { onDelete() }
            Button("取消", role: .cancel) {}
        } message: {
            Text("只删除 Documents/Screenshots/ 里的这张截图，不影响游戏与存档。")
        }
    }
}
