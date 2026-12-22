// Moonreel iOS — 渲染性能 / 功耗 / 可观测指标（R8-IOS-5，新增文件；不改动其他成员文件）
//
// 组成：
//   1. VGRenderMetrics            主线程指标采集器：帧间隔 / FPS / 掉帧 / 步进耗时 / 纹理上传字节 /
//                                 GPU 耗时 / 帧复用命中率 / 内存估算；同时是 debug overlay 的数据源；
//   2. VGFrameDiffDetector        帧差检测：精确行级（memcmp + 影子行，给出 damage 矩形）或稀疏采样（低内存启发式）；
//   3. VGIdleThrottler            空闲节流状态机（画面 + 输入 + 音频全部静默后降低 CADisplayLink 显示节拍；
//                                 低电量 / 过热时限制上限）；
//   4. VGPerfOverlayModel / View  SwiftUI 调试浮层（全中文），显示 VGRenderMetrics.shared.overlayLines()。
//
// 约束：
//   - 除 recordGPUFrame 外，所有接口只在主线程调用（CADisplayLink / MTKView.draw 均在主线程）。
//   - 只读 UserDefaults 辅助键（见 VGRenderMetricsSettings）；外置辅助设置只做省电/观测，不覆盖游戏内设置。
//   - 只读现有类型 VGLog.write、VGSettings 之外不依赖他人文件；集成片段见 G:/VGEmuTmp/ios8/SUMMARY_perf.md。

import Combine
import Darwin
import Foundation
import QuartzCore
import SwiftUI
import UIKit

// 数字格式化（文件内私有）：一位小数 / 整数
private func vgFmt1(_ value: Double) -> String { String(format: "%.1f", value) }
private func vgFmt0(_ value: Double) -> String { String(format: "%.0f", value) }

// MARK: - 辅助设置键（由 ios-assist-dev 的 SettingsView 决定是否暴露 UI；默认值保持现有行为）

enum VGRenderMetricsSettings {
    /// Bool，默认 false：游戏内调试浮层（显示 FPS / 帧时 / 掉帧 / 上传 / 复用 / 内存 / 节流）。
    static let overlayKey = "vgemu.setting.perfOverlay"
    /// Int（VGThrottleMode.rawValue），默认 1 = 自动：0 关闭 / 1 自动 / 2 积极。
    static let throttleModeKey = "vgemu.setting.idleThrottle"
    /// Int（VGFrameDiffMode.rawValue），默认 0 = 精确行级：0 精确行级 / 1 稀疏采样。
    static let frameDiffModeKey = "vgemu.setting.frameDiffMode"

    private static var defaults: UserDefaults { UserDefaults.standard }

    static var overlayEnabled: Bool { defaults.bool(forKey: overlayKey) }

    static var throttleMode: VGThrottleMode {
        guard defaults.object(forKey: throttleModeKey) != nil else { return .auto }
        return VGThrottleMode(rawValue: defaults.integer(forKey: throttleModeKey)) ?? .auto
    }

    static var frameDiffMode: VGFrameDiffMode {
        guard defaults.object(forKey: frameDiffModeKey) != nil else { return .exactRows }
        return VGFrameDiffMode(rawValue: defaults.integer(forKey: frameDiffModeKey)) ?? .exactRows
    }
}

// MARK: - 帧差 / damage

/// 纹理像素矩形（左上原点，单位：像素）。调用方用 MTLRegionMake2D(x, y, width, height) 转 Metal 区域。
struct VGDamageRect: Equatable {
    var x: Int
    var y: Int
    var width: Int
    var height: Int

    var isEmpty: Bool { width <= 0 || height <= 0 }

    var pixelCount: Int { max(0, width) * max(0, height) }
}

enum VGFrameDiffMode: Int, CaseIterable, Identifiable {
    /// 逐行 memcmp + 影子缓冲：精确检测像素变化，给出精确 damage 矩形；内存代价约一帧 RGBA（1280x720 ≈ 3.5 MB）。
    case exactRows = 0
    /// 稀疏采样：零额外帧缓冲（仅采样表几十 KB），亚毫秒；属于启发式估算，可能漏检采样点之间的细小变化。
    case sampled = 1

    var id: Int { rawValue }

    var title: String {
        switch self {
        case .exactRows: return "精确行级"
        case .sampled: return "稀疏采样"
        }
    }
}

struct VGFrameDiffResult: Equatable {
    /// 与上一帧基线相比像素完全一致（exactRows：精确；sampled：采样点一致）。
    var unchanged: Bool
    /// true 表示本帧建立了新基线（首帧 / 尺寸或模式变化），必须整帧上传。
    var baselineReset: Bool
    /// 发生变化的行数（exactRows 精确；sampled 为估算的受影响行跨度）。
    var changedRows: Int
    var totalRows: Int
    /// 精确模式且非基线重置时的最小变化矩形（左上原点）；nil 表示需要整帧上传。
    var damage: VGDamageRect?
    /// R9（F-05）：精确模式下按「连续变化行带」拆分的 damage 矩形列表（最多 maxDamageBands 个）。
    /// 仅非基线重置且带数不超过上限时非空；调用方优先按 bands 逐带局部 replace，减少文字框等局部更新的上传字节。
    /// 为空时回退到 damage 单矩形；damage 也为 nil 时整帧上传。
    var damageBands: [VGDamageRect] = []
    /// 变化比例：exactRows = changedRows / totalRows；sampled = 变化采样点 / 总采样点。
    var changeRatio: Double
    var elapsedMs: Double
    var mode: VGFrameDiffMode
}

/// 帧差检测器（主线程使用，非线程安全）。
/// 用法：每帧对 `session.framePixels` 调 `evaluate(pixels:width:height:bytesPerRow:)`；
/// 未变化 → 跳过上传与呈现（配合心跳）；变化 → 按 damage 做局部 replace 或整帧上传。
final class VGFrameDiffDetector {
    /// 单帧最多拆分的 damage 行带数量；超过则回退单矩形（避免大量小块 replace 的驱动开销）。
    static let maxDamageBands = 8

    private var storedMode: VGFrameDiffMode = .exactRows
    /// 运行中切换检测模式时自动丢弃基线（下一次 evaluate 整帧重建，避免用过期影子行误判 damage）。
    var mode: VGFrameDiffMode {
        get { storedMode }
        set {
            if newValue != storedMode {
                storedMode = newValue
                reset()   // 丢弃基线：下一次 evaluate 整帧重建，避免用过期影子行误判 damage
            }
        }
    }

    // exactRows 影子缓冲（打包行，UInt32 视图，要求源指针 4 字节对齐；core 帧缓冲由 C++ 分配，满足对齐）
    private var shadow: UnsafeMutablePointer<UInt32>?
    private var shadowWords = 0
    private var shadowW = 0
    private var shadowH = 0

    // sampled 采样表
    private var sampledPrev: [UInt32] = []
    private var sampledStepWords = 1
    private var sampledW = 0
    private var sampledH = 0
    private var sampledValid = false
    private let sampledTargetCount = 8192

    private(set) var evaluationCount = 0
    private(set) var resetCount = 0

    init(mode: VGFrameDiffMode = .exactRows) {
        self.storedMode = mode
    }

    deinit {
        if let s = shadow {
            s.deinitialize(count: shadowWords)
            s.deallocate()
        }
        shadow = nil
    }

    /// 丢弃基线：下一次 evaluate 视为整帧变化。
    func reset() {
        // 只丢弃基线元数据：已分配内存保留复用，下次 evaluate 会重建整帧基线（整帧上传）
        shadowW = 0
        shadowH = 0
        sampledValid = false
    }

    func evaluate(pixels: UnsafeRawPointer, width: Int, height: Int, bytesPerRow: Int) -> VGFrameDiffResult {
        evaluationCount += 1
        let t0 = CACurrentMediaTime()
        let result: VGFrameDiffResult
        switch mode {
        case .exactRows:
            result = evaluateExact(pixels: pixels, width: width, height: height, bytesPerRow: bytesPerRow, t0: t0)
        case .sampled:
            result = evaluateSampled(pixels: pixels, width: width, height: height, bytesPerRow: bytesPerRow, t0: t0)
        }
        return result
    }

    // MARK: 精确行级

    private func evaluateExact(pixels: UnsafeRawPointer, width: Int, height: Int, bytesPerRow: Int, t0: CFTimeInterval) -> VGFrameDiffResult {
        guard width > 0, height > 0, bytesPerRow >= width * 4, bytesPerRow % 4 == 0,
              Int(bitPattern: pixels) % 4 == 0 else {
            return invalidateResult(width: width, height: height, t0: t0)
        }
        let rowWords = width
        let totalWords = rowWords * height
        let wordBytes = MemoryLayout<UInt32>.size
        let rowBytes = rowWords * wordBytes

        var baselineReset = false
        if shadow == nil || shadowWords != totalWords || shadowW != width || shadowH != height {
            if let old = shadow {
                old.deinitialize(count: shadowWords)
                old.deallocate()
            }
            let fresh = UnsafeMutablePointer<UInt32>.allocate(capacity: totalWords)
            fresh.initialize(repeating: 0, count: totalWords)
            shadow = fresh
            shadowWords = totalWords
            shadowW = width
            shadowH = height
            baselineReset = true
            resetCount += 1
        }
        guard let dst = shadow else {
            return invalidateResult(width: width, height: height, t0: t0)
        }
        let srcWordStride = bytesPerRow / wordBytes
        let src = pixels.assumingMemoryBound(to: UInt32.self)

        // 快路径：紧随（或连续）帧整帧一致，一次 memcmp 结束
        if !baselineReset && bytesPerRow == rowBytes {
            if memcmp(dst, pixels, rowBytes * height) == 0 {
                let ms = (CACurrentMediaTime() - t0) * 1000.0
                return VGFrameDiffResult(unchanged: true, baselineReset: false, changedRows: 0, totalRows: height,
                                         damage: nil, changeRatio: 0, elapsedMs: ms, mode: .exactRows)
            }
        }

        var changedRows = 0
        var firstRow = height
        var lastRow = -1
        var minX = width
        var maxX = -1
        // R9（F-05）：连续变化行带（band）收集；仅非基线重置时有效
        var bands: [VGDamageRect] = []
        var runStart = -1
        var runEnd = -1
        var runMinX = width
        var runMaxX = -1
        var bandsOverflow = false
        var y = 0
        while y < height {
            let dstRow = dst + y * rowWords
            let srcRow = src + y * srcWordStride
            if !baselineReset && memcmp(dstRow, srcRow, rowBytes) == 0 {
                // 行未变：结束当前变化行带
                if runStart >= 0 {
                    if bands.count < VGFrameDiffDetector.maxDamageBands {
                        bands.append(VGDamageRect(x: runMinX, y: runStart, width: runMaxX - runMinX + 1,
                                                  height: runEnd - runStart + 1))
                    } else {
                        bandsOverflow = true
                    }
                    runStart = -1
                }
                y += 1
                continue
            }
            changedRows += 1
            if y < firstRow { firstRow = y }
            if y > lastRow { lastRow = y }
            // 仅在变化行内双向扫描出 x 范围（在覆盖影子行之前比较）
            if !baselineReset {
                var l = 0
                while l < rowWords && dstRow[l] == srcRow[l] { l += 1 }
                if l < rowWords {
                    var r = rowWords - 1
                    while r > l && dstRow[r] == srcRow[r] { r -= 1 }
                    if l < minX { minX = l }
                    if r > maxX { maxX = r }
                    if runStart < 0 {
                        runStart = y
                        runMinX = l
                        runMaxX = r
                    } else {
                        if l < runMinX { runMinX = l }
                        if r > runMaxX { runMaxX = r }
                    }
                    runEnd = y
                }
            }
            _ = memcpy(dstRow, srcRow, rowBytes)
            y += 1
        }
        if runStart >= 0 {
            if bands.count < VGFrameDiffDetector.maxDamageBands {
                bands.append(VGDamageRect(x: runMinX, y: runStart, width: runMaxX - runMinX + 1,
                                          height: runEnd - runStart + 1))
            } else {
                bandsOverflow = true
            }
            runStart = -1
        }
        let elapsed = (CACurrentMediaTime() - t0) * 1000.0
        if changedRows == 0 && !baselineReset {
            return VGFrameDiffResult(unchanged: true, baselineReset: false, changedRows: 0, totalRows: height,
                                     damage: nil, changeRatio: 0, elapsedMs: elapsed, mode: .exactRows)
        }
        var damage: VGDamageRect?
        var outBands: [VGDamageRect] = []
        if baselineReset {
            // 新基线：纹理可能是新分配的，必须整帧上传
            damage = nil
        } else if maxX >= minX && lastRow >= firstRow {
            damage = VGDamageRect(x: minX, y: firstRow, width: maxX - minX + 1, height: lastRow - firstRow + 1)
            if !bandsOverflow && !bands.isEmpty { outBands = bands }
        } else {
            damage = nil
        }
        let ratio = height > 0 ? Double(changedRows) / Double(height) : 1.0
        return VGFrameDiffResult(unchanged: false, baselineReset: baselineReset, changedRows: changedRows,
                                 totalRows: height, damage: damage, damageBands: outBands, changeRatio: ratio,
                                 elapsedMs: elapsed, mode: .exactRows)
    }

    // MARK: 稀疏采样（低内存启发式）

    private func evaluateSampled(pixels: UnsafeRawPointer, width: Int, height: Int, bytesPerRow: Int, t0: CFTimeInterval) -> VGFrameDiffResult {
        guard width > 0, height > 0, bytesPerRow >= width * 4, bytesPerRow % 4 == 0,
              Int(bitPattern: pixels) % 4 == 0 else {
            return invalidateResult(width: width, height: height, t0: t0)
        }
        let totalWords = width * height
        let step = max(1, totalWords / max(1, sampledTargetCount))
        let count = (totalWords + step - 1) / step
        let srcWordStride = bytesPerRow / MemoryLayout<UInt32>.size
        let src = pixels.assumingMemoryBound(to: UInt32.self)

        var baselineReset = false
        if !sampledValid || sampledW != width || sampledH != height || sampledStepWords != step || sampledPrev.count != count {
            if sampledPrev.count != count {
                sampledPrev = [UInt32](repeating: 0, count: count)
            }
            sampledW = width
            sampledH = height
            sampledStepWords = step
            sampledValid = true
            baselineReset = true
            resetCount += 1
        }

        var changed = 0
        var firstIdx = totalWords
        var lastIdx = -1
        var i = 0
        while i < count {
            let idx = i * step
            if idx >= totalWords { break }
            let y = idx / width
            let x = idx - y * width
            let v = src[y * srcWordStride + x]
            if baselineReset || v != sampledPrev[i] {
                if v != sampledPrev[i] { sampledPrev[i] = v }
                changed += 1
                if idx < firstIdx { firstIdx = idx }
                if idx > lastIdx { lastIdx = idx }
            }
            i += 1
        }
        let elapsed = (CACurrentMediaTime() - t0) * 1000.0
        if changed == 0 && !baselineReset {
            return VGFrameDiffResult(unchanged: true, baselineReset: false, changedRows: 0, totalRows: height,
                                     damage: nil, changeRatio: 0, elapsedMs: elapsed, mode: .sampled)
        }
        var spanRows = height
        if !baselineReset && lastIdx >= firstIdx && firstIdx < totalWords {
            let firstRow = firstIdx / width
            let lastRow = min(height - 1, lastIdx / width)
            spanRows = max(0, lastRow - firstRow + 1)
        }
        let ratio = count > 0 ? Double(changed) / Double(count) : 1.0
        // sampled 模式的矩形只是估算，不用于局部上传：damage = nil → 调用方整帧上传
        return VGFrameDiffResult(unchanged: false, baselineReset: baselineReset, changedRows: spanRows,
                                 totalRows: height, damage: nil, changeRatio: ratio, elapsedMs: elapsed, mode: .sampled)
    }

    private func invalidateResult(width: Int, height: Int, t0: CFTimeInterval) -> VGFrameDiffResult {
        shadowW = 0
        shadowH = 0
        sampledValid = false
        let ms = (CACurrentMediaTime() - t0) * 1000.0
        return VGFrameDiffResult(unchanged: false, baselineReset: true, changedRows: max(0, height),
                                 totalRows: max(0, height), damage: nil, changeRatio: 1.0, elapsedMs: ms, mode: mode)
    }
}

// MARK: - 空闲节流

enum VGThrottleMode: Int, CaseIterable, Identifiable {
    /// 不节流：始终全速（低电量 / 过热时的降频上限也一并关闭）。
    case off = 0
    /// 自动：画面、触摸、可听音频全部静默 quietSeconds 后进入省电低帧率，任何活动立即唤醒全速。
    case auto = 1
    /// 积极：不等待音频静默（仅看画面与触摸）；音频缓冲较浅时可能出现爆音，需谨慎。
    case aggressive = 2

    var id: Int { rawValue }

    var title: String {
        switch self {
        case .off: return "关闭"
        case .auto: return "自动"
        case .aggressive: return "积极"
        }
    }

    var detail: String {
        switch self {
        case .off: return "始终全速刷新（最耗电）"
        case .auto: return "画面、触摸、音频全部静默后降低显示刷新率，有活动立即恢复"
        case .aggressive: return "不等待音频静默；省电更多，但可能影响音频缓冲较浅的游戏"
        }
    }
}

enum VGThrottleLevel: Int {
    case full = 0
    case idle = 1

    var title: String {
        switch self {
        case .full: return "全速"
        case .idle: return "省电低帧率"
        }
    }
}

/// CADisplayLink.preferredFrameRateRange 的纯值表示（Equatable，便于判断是否需要重设）。
struct VGPresentRate: Equatable {
    var minimum: Float
    var maximum: Float
    var preferred: Float
    var isIdle: Bool

    var caRange: CAFrameRateRange {
        CAFrameRateRange(minimum: minimum, maximum: maximum, preferred: preferred)
    }

    func differs(from range: CAFrameRateRange) -> Bool {
        abs(range.minimum - minimum) > 0.05 || abs(range.maximum - maximum) > 0.05 || abs((range.preferred ?? preferred) - preferred) > 0.05
    }
}

struct VGThrottleStatus: Equatable {
    var mode: VGThrottleMode
    var level: VGThrottleLevel
    var baseFPS: Float
    var activeFPS: Float
    var idleFPS: Float
    var quietSeconds: Double
    var silentSeconds: Double
    var lowPowerMode: Bool
    var thermalState: Int
    var cappedByPowerOrThermal: Bool
}

/// 空闲节流状态机（主线程）。只给出“建议的显示节拍与此时是否省电档”，由 GameController 写入 CADisplayLink。
/// 注意：节流只降低 CADisplayLink 触发频率（显示/合成唤醒），引擎逻辑步进仍须保持实时（见 SUMMARY 的 tick 片段）。
final class VGIdleThrottler {
    var mode: VGThrottleMode = .auto
    /// 自动模式：距最后一次活动（画面变化 / 触摸 / 可听音频）多久后进入省电档。
    var quietSeconds: Double = 3.0
    /// 积极模式的静默阈值。
    var aggressiveQuietSeconds: Double = 1.0
    /// 省电档的显示刷新率上限（帧/秒），默认 20。
    /// 选 20 的原因：20 是 60Hz / 120Hz 的公因数（CADisplayLink 可直接取到）；且 20Hz 时 dt≈50ms，
    /// 在 GameScreen 现有 `ran < 4` 与 `acc ≤ frameSec*4.2` 防雪崩上限内恰好可补齐（最多 4 步 = 64.0ms），
    /// 引擎步进保持实时；若降到 15Hz 则每 tick 需 4~5 步，会被上限截断导致约 4% 逻辑时钟落后。
    var idleFPS: Float = 20
    /// 触摸后至少保持全速的时长（防止按住/拖动过程中进出节流）。
    var wakeHoldSeconds: Double = 1.5
    /// 低电量 / 过热时是否自动把全速档上限压到 lowPowerCapFPS。
    var respectLowPowerMode: Bool = true
    var lowPowerCapFPS: Float = 30

    private(set) var level: VGThrottleLevel = .full
    private(set) var idleEntries = 0
    private(set) var wakeCount = 0
    private(set) var totalIdleSeconds = 0.0
    private var idleSince: Double?
    private var lastVisual: Double = 0
    private var lastInteraction: Double = 0
    private var lastAudio: Double = 0
    private var started = false

    func reset(now: Double = CACurrentMediaTime()) {
        lastVisual = now
        lastInteraction = now
        lastAudio = now
        level = .full
        idleSince = nil
        started = true
    }

    /// 画面内容发生变化（帧差判定为 changed）：视为视觉活动。
    func noteVisualActivity(now: Double = CACurrentMediaTime()) {
        lastVisual = now
        wake(now: now)
    }

    /// 用户交互（触摸 / 按键 / 虚拟鼠标 / 外置文字辅助点击）。
    func noteInteraction(now: Double = CACurrentMediaTime()) {
        lastInteraction = now
        wake(now: now)
    }

    /// 引擎输出了可听音频（PCM 非静音）：视为活动。
    func noteAudioActive(now: Double = CACurrentMediaTime()) {
        lastAudio = now
        wake(now: now)
    }

    private func wake(now: Double) {
        if level == .idle {
            if let since = idleSince {
                totalIdleSeconds += max(0, now - since)
            }
            idleSince = nil
            level = .full
            wakeCount += 1
        }
    }

    private func activityAnchor() -> Double {
        switch mode {
        case .off: return nowInfinity()
        case .auto: return max(lastVisual, max(lastInteraction, lastAudio))
        case .aggressive: return max(lastVisual, lastInteraction)
        }
    }

    private func nowInfinity() -> Double { Double.greatestFiniteMagnitude }

    private func effectiveQuiet() -> Double {
        switch mode {
        case .off: return Double.greatestFiniteMagnitude
        case .auto: return max(0.5, quietSeconds)
        case .aggressive: return max(0.5, min(quietSeconds, aggressiveQuietSeconds))
        }
    }

    /// 推进状态机并返回当前档位。
    @discardableResult
    func evaluate(now: Double = CACurrentMediaTime()) -> VGThrottleLevel {
        guard started else { return .full }
        guard mode != .off else {
            wake(now: now)
            return .full
        }
        let quiet = effectiveQuiet()
        let anchor = activityAnchor()
        let silent = now - anchor
        let sinceInteraction = now - lastInteraction
        // 交互保持期不超过静默阈值：积极模式（quiet=1s）下不会因保持期反而更晚进入省电档
        let hold = min(wakeHoldSeconds, quiet)
        if level == .full {
            if silent >= quiet && sinceInteraction >= hold {
                level = .idle
                idleSince = now
                idleEntries += 1
            }
        } else if silent < 0.25 || sinceInteraction < wakeHoldSeconds * 0.5 {
            wake(now: now)
        }
        return level
    }

    /// 建议写入 CADisplayLink 的节拍（含低电量 / 过热上限与省电档）。
    func presentRate(baseFPS: Float, now: Double = CACurrentMediaTime(),
                     lowPower: Bool = ProcessInfo.processInfo.isLowPowerModeEnabled,
                     thermal: ProcessInfo.ThermalState = ProcessInfo.processInfo.thermalState) -> VGPresentRate {
        let base = max(1, baseFPS)
        var active = base
        if respectLowPowerMode && mode != .off {
            if lowPower && active > lowPowerCapFPS { active = lowPowerCapFPS }
            if (thermal == .serious || thermal == .critical) && active > lowPowerCapFPS { active = lowPowerCapFPS }
        }
        let lvl = evaluate(now: now)
        if lvl == .idle {
            let idle = max(1, min(active, idleFPS))
            return VGPresentRate(minimum: idle, maximum: idle, preferred: idle, isIdle: true)
        }
        // 与原有逻辑一致：minimum = max(15, fps/2)，maximum = preferred = fps
        let lo = min(max(Float(15), active / 2), active)
        return VGPresentRate(minimum: lo, maximum: active, preferred: active, isIdle: false)
    }

    func status(baseFPS: Float, now: Double = CACurrentMediaTime(),
                lowPower: Bool = ProcessInfo.processInfo.isLowPowerModeEnabled,
                thermal: ProcessInfo.ThermalState = ProcessInfo.processInfo.thermalState) -> VGThrottleStatus {
        let rate = presentRate(baseFPS: baseFPS, now: now, lowPower: lowPower, thermal: thermal)
        let base = max(1, baseFPS)
        let capped = respectLowPowerMode && mode != .off && base > lowPowerCapFPS &&
            (lowPower || thermal == .serious || thermal == .critical)
        var silent = 0.0
        if started && mode != .off {
            silent = max(0, now - activityAnchor())
        }
        return VGThrottleStatus(mode: mode, level: rate.isIdle ? .idle : .full, baseFPS: baseFPS,
                                activeFPS: rate.preferred, idleFPS: idleFPS, quietSeconds: effectiveQuiet(),
                                silentSeconds: silent, lowPowerMode: lowPower, thermalState: thermal.rawValue,
                                cappedByPowerOrThermal: capped)
    }

    static func thermalTitle(_ rawValue: Int) -> String {
        switch rawValue {
        case 0: return "正常"
        case 1: return "一般"
        case 2: return "偏高"
        case 3: return "严重"
        default: return "未知"
        }
    }
}

// MARK: - 指标快照

struct VGRenderMetricsSnapshot: Equatable {
    var timestamp: Double
    // 时序
    var tickCount: Int
    var presentCount: Int
    var skippedPresentCount: Int
    var presentFPS: Double
    var tickHz: Double
    var tickIntervalAvgMs: Double
    var tickIntervalP95Ms: Double
    var tickIntervalMaxMs: Double
    var droppedFrames: Int
    var droppedRate: Double
    // 引擎步进 / 渲染耗时
    var stepCount: Int
    var stepAvgMs: Double
    var stepMaxMs: Double
    var stepOverBudgetCount: Int
    var stepBudgetMs: Double
    var gpuCount: Int
    var gpuAvgMs: Double
    var gpuMaxMs: Double
    var presentCpuCount: Int
    var presentCpuAvgMs: Double
    var presentCpuMaxMs: Double
    // 纹理上传
    var uploadCount: Int
    var uploadPartialCount: Int
    var uploadSkippedCount: Int
    var uploadAvgMs: Double
    var uploadMaxMs: Double
    var uploadTotalBytes: UInt64
    var uploadAvgBytes: Double
    var uploadBytesPerSecond: Double
    var textureBytes: UInt64
    var textureAllocCount: Int
    var frameWidth: Int
    var frameHeight: Int
    var drawableWidth: Int
    var drawableHeight: Int
    // 帧复用 / 帧差
    var reuseHit: Int
    var reuseMiss: Int
    var reuseHitRate: Double
    var avgChangedRowRatio: Double
    // 内存
    var physFootprintBytes: UInt64
    var availableBytes: UInt64
    var memoryWarningCount: Int
    // 节流
    var throttle: VGThrottleStatus
}

// MARK: - 指标采集器

/// 渲染性能指标采集器（默认主线程；唯一例外 recordGPUFrame 由 MTLCommandBuffer 完成回调线程调用，内部加锁）。
/// 通过 `VGRenderMetrics.shared` 使用；每局 start 时 reset()，渲染循环内按 SUMMARY 片段打点即自动汇聚。
final class VGRenderMetrics {
    static let shared = VGRenderMetrics()

    // 配置
    /// 外置画质设置给出的显示上限（来自 VGSettings.renderQuality.maxFramesPerSecond）。
    var baseFPS: Float = 60
    /// 单步引擎预算：与 GameScreen.frameSec 一致（每步混音 706 帧 @44100Hz ≈ 16.009ms）。
    var stepBudgetMs: Double = 1000.0 * 706.0 / 44100.0
    /// 画面静止时最久多久强制呈现一次（帧复用心跳，避免系统回收图层后画面丢失）。
    var heartbeatSeconds: Double = 1.0
    /// overlay 刷新间隔（秒）。
    var overlayRefreshSeconds: Double = 0.25
    /// 周期性性能摘要日志间隔（秒）。
    var logIntervalSeconds: Double = 30.0

    let throttle = VGIdleThrottler()

    // 计时状态
    private var startedAt: Double = 0
    private var lastTickTime: Double = 0
    private var lastActiveFPS: Float = 0
    private var lastStepBegin: Double = 0
    private var lastPresentTime: Double = 0
    private var lastStepSerial: Int32 = -1
    private var lastLogTime: Double = 0
    private var tickIntervals: [Double] = []
    private var tickRingIndex = 0
    private let tickRingCapacity = 240
    private var presentTimes: [Double] = []
    private var uploadWindowTimes: [Double] = []
    private var uploadWindowBytes: [UInt64] = []

    // 计数器
    private var tickCount = 0
    private var stepCount = 0
    private var presentCount = 0
    private var presentSkippedCount = 0
    private var droppedFrames = 0
    private var stepSumMs = 0.0
    private var stepMaxMs = 0.0
    private var stepOverBudgetCount = 0
    private var presentCpuCount = 0
    private var presentCpuSumMs = 0.0
    private var presentCpuMaxMs = 0.0
    private var uploadCount = 0
    private var uploadPartialCount = 0
    private var uploadSkippedCount = 0
    private var uploadSumMs = 0.0
    private var uploadMaxMs = 0.0
    private var uploadTotalBytes: UInt64 = 0
    private var reuseHit = 0
    private var reuseMiss = 0
    private var changedRowsSum = 0
    private var totalRowsSum = 0
    private var textureBytes: UInt64 = 0
    private var textureAllocCount = 0
    private var frameWidth = 0
    private var frameHeight = 0
    private var drawableWidth = 0
    private var drawableHeight = 0
    private var memoryWarningCount = 0
    private var diffReported = false
    private var serialChanges = 0

    // GPU 耗时（完成回调线程写入）
    private let gpuLock = NSLock()
    private var gpuCount = 0
    private var gpuSumMs = 0.0
    private var gpuMaxMs = 0.0

    private var observers: [NSObjectProtocol] = []

    init() {
        let center = NotificationCenter.default
        let token = center.addObserver(forName: UIApplication.didReceiveMemoryWarningNotification,
                                       object: nil, queue: .main) { [weak self] _ in
            self?.noteMemoryWarning()
        }
        observers.append(token)
    }

    deinit {
        for token in observers {
            NotificationCenter.default.removeObserver(token)
        }
    }

    // MARK: 生命周期 / 设置

    /// 每局开始 / 结束时调用：清空全部计数器与基线状态。throttle.mode 从辅助设置重新读取。
    func reset(now: Double = CACurrentMediaTime(), baseFPS: Float? = nil) {
        if let baseFPS {
            self.baseFPS = baseFPS
        }
        throttle.mode = VGRenderMetricsSettings.throttleMode
        throttle.reset(now: now)
        startedAt = now
        lastTickTime = 0
        lastActiveFPS = 0
        lastStepBegin = 0
        lastPresentTime = 0
        lastStepSerial = -1
        lastLogTime = now
        tickIntervals.removeAll(keepingCapacity: true)
        tickRingIndex = 0
        presentTimes.removeAll(keepingCapacity: true)
        uploadWindowTimes.removeAll(keepingCapacity: true)
        uploadWindowBytes.removeAll(keepingCapacity: true)
        tickCount = 0
        stepCount = 0
        presentCount = 0
        presentSkippedCount = 0
        droppedFrames = 0
        stepSumMs = 0
        stepMaxMs = 0
        stepOverBudgetCount = 0
        presentCpuCount = 0
        presentCpuSumMs = 0
        presentCpuMaxMs = 0
        uploadCount = 0
        uploadPartialCount = 0
        uploadSkippedCount = 0
        uploadSumMs = 0
        uploadMaxMs = 0
        uploadTotalBytes = 0
        reuseHit = 0
        reuseMiss = 0
        changedRowsSum = 0
        totalRowsSum = 0
        textureBytes = 0
        textureAllocCount = 0
        memoryWarningCount = 0
        diffReported = false
        serialChanges = 0
        gpuLock.lock()
        gpuCount = 0
        gpuSumMs = 0
        gpuMaxMs = 0
        gpuLock.unlock()
    }

    /// 外置设置变更（画质 / 节流模式）后调用。
    func reloadSettings() {
        throttle.mode = VGRenderMetricsSettings.throttleMode
    }

    // MARK: 显示节拍（GameController.tick）

    /// 每次 CADisplayLink 回调开头调用。activeFPS 为当前写入 displayLink 的 preferred 帧率。
    /// 仅在刷新率档位稳定时统计帧间隔与掉帧，避免切换档位（全速 ↔ 省电）时误报掉帧。
    func recordDisplayTick(now: Double = CACurrentMediaTime(), activeFPS: Float) {
        tickCount += 1
        let fps = max(Double(activeFPS), 1)
        if lastTickTime > 0 {
            let dt = now - lastTickTime
            let rateStable = lastActiveFPS > 0 && abs(activeFPS - lastActiveFPS) < 0.5
            if rateStable && dt > 0 && dt < 0.5 {
                if tickIntervals.count < tickRingCapacity {
                    tickIntervals.append(dt)
                } else {
                    tickIntervals[tickRingIndex % tickRingCapacity] = dt
                }
                tickRingIndex = (tickRingIndex + 1) % tickRingCapacity
                let expected = 1.0 / fps
                if dt > expected * 1.5 {
                    let missed = Int((dt / expected).rounded()) - 1
                    droppedFrames += max(1, missed)
                }
            }
        }
        lastTickTime = now
        lastActiveFPS = activeFPS
    }

    // MARK: 引擎步进

    func beginStep(now: Double = CACurrentMediaTime()) {
        lastStepBegin = now
    }

    func endStep(now: Double = CACurrentMediaTime(), serial: Int32 = 0, width: Int = 0, height: Int = 0) {
        stepCount += 1
        if lastStepBegin > 0 {
            let ms = max(0, (now - lastStepBegin) * 1000.0)
            stepSumMs += ms
            if ms > stepMaxMs { stepMaxMs = ms }
            if ms > stepBudgetMs { stepOverBudgetCount += 1 }
        }
        if width > 0 && height > 0 {
            frameWidth = width
            frameHeight = height
        }
        if serial != lastStepSerial {
            if lastStepSerial != -1 { serialChanges += 1 }
            lastStepSerial = serial
            // 安全兜底：若渲染层尚未接入帧差回报（noteFrameChanged/Unchanged），用 serial 变化近似“画面有活动”，
            // 避免自动节流在游戏画面仍在变化时误入省电档。接入帧差后以像素变化为准。
            if !diffReported {
                throttle.noteVisualActivity(now: now)
            }
        }
    }

    // MARK: 渲染层（MetalRenderer.draw）

    func recordDrawableSize(width: Int, height: Int) {
        if width > 0 && height > 0 {
            drawableWidth = width
            drawableHeight = height
        }
    }

    func recordTextureAllocation(width: Int, height: Int) {
        guard width > 0, height > 0 else { return }
        textureBytes = UInt64(width) * UInt64(height) * 4
        textureAllocCount += 1
    }

    /// 一次纹理上传完成。bytes 为实际上传字节数（局部上传时小于整帧），durationMs 为 replace 调用耗时。
    func recordUpload(bytes: Int, durationMs: Double, partial: Bool = false, now: Double = CACurrentMediaTime()) {
        let clean = max(0, bytes)
        uploadCount += 1
        if partial { uploadPartialCount += 1 }
        uploadTotalBytes += UInt64(clean)
        let ms = max(0, durationMs)
        uploadSumMs += ms
        if ms > uploadMaxMs { uploadMaxMs = ms }
        uploadWindowTimes.append(now)
        uploadWindowBytes.append(UInt64(clean))
        while let first = uploadWindowTimes.first, first <= now - 1.0, !uploadWindowTimes.isEmpty {
            uploadWindowTimes.removeFirst()
            uploadWindowBytes.removeFirst()
        }
        if uploadWindowTimes.count > 480 {
            uploadWindowTimes.removeFirst(uploadWindowTimes.count - 480)
            uploadWindowBytes.removeFirst(uploadWindowBytes.count - 480)
        }
    }

    /// 本帧纹理未变，整帧跳过上传。
    func recordUploadSkipped() {
        uploadSkippedCount += 1
    }

    /// 帧差判定为像素有变化（changedRows / totalRows 用于统计“变更行比例”）。
    func noteFrameChanged(now: Double = CACurrentMediaTime(), changedRows: Int = 0, totalRows: Int = 0) {
        diffReported = true
        reuseMiss += 1
        changedRowsSum += max(0, min(changedRows, max(0, totalRows)))
        totalRowsSum += max(0, totalRows)
        throttle.noteVisualActivity(now: now)
    }

    /// 帧差判定为像素未变（命中帧复用）。
    func noteFrameUnchanged(now: Double = CACurrentMediaTime(), totalRows: Int = 0) {
        diffReported = true
        reuseHit += 1
        totalRowsSum += max(0, totalRows)
    }

    /// 一次实际呈现（命令缓冲已提交 present）。durationMs 为 CPU 侧编码+提交耗时（可选，传 0 表示未测）。
    func recordPresent(now: Double = CACurrentMediaTime(), durationMs: Double = 0) {
        presentCount += 1
        lastPresentTime = now
        presentTimes.append(now)
        while let first = presentTimes.first, first <= now - 1.0, !presentTimes.isEmpty {
            presentTimes.removeFirst()
        }
        if presentTimes.count > 240 {
            presentTimes.removeFirst(presentTimes.count - 240)
        }
        if durationMs > 0 {
            presentCpuCount += 1
            presentCpuSumMs += durationMs
            if durationMs > presentCpuMaxMs { presentCpuMaxMs = durationMs }
        }
    }

    /// 本帧跳过呈现（画面未变且心跳未到）。
    func recordPresentSkipped() {
        presentSkippedCount += 1
    }

    /// GPU 帧耗时：在 MTLCommandBuffer.addCompletedHandler 内调用（任意线程，内部加锁）。
    /// 取 (commandBuffer.gpuEndTime - commandBuffer.gpuStartTime) * 1000。
    func recordGPUFrame(durationMs: Double) {
        guard durationMs.isFinite, durationMs >= 0 else { return }
        gpuLock.lock()
        gpuCount += 1
        gpuSumMs += durationMs
        if durationMs > gpuMaxMs { gpuMaxMs = durationMs }
        gpuLock.unlock()
    }

    /// 画面未变时是否必须“心跳呈现”一次（到点返回 true 并更新节拍基准由随后的 recordPresent 负责）。
    func shouldPresentUnchangedFrame(now: Double = CACurrentMediaTime()) -> Bool {
        if lastPresentTime <= 0 { return true }
        return now - lastPresentTime >= max(0.05, heartbeatSeconds)
    }

    // MARK: 交互 / 音频 / 内存

    func noteInteraction(now: Double = CACurrentMediaTime()) {
        throttle.noteInteraction(now: now)
    }

    func noteAudioActive(now: Double = CACurrentMediaTime()) {
        throttle.noteAudioActive(now: now)
    }

    func noteMemoryWarning() {
        memoryWarningCount += 1
        let footprintMB = VGRenderMetrics.formatMB(VGRenderMetrics.physFootprintBytes())
        VGLog.write("perf.memoryWarning count=" + String(memoryWarningCount) + " footprintMB=" + footprintMB)
    }

    /// 判断引擎输出的 PCM（int16 交错）是否可听：阈值 ±64（约 -54 dBFS），忽略极低电平底噪。
    static func pcmIsAudible(_ pcm: UnsafePointer<Int16>?, count: Int) -> Bool {
        guard let pcm, count > 0 else { return false }
        var i = 0
        while i < count {
            let v = Int(pcm[i])
            if v > 64 || v < -64 { return true }
            i += 1
        }
        return false
    }

    // MARK: 节流建议

    func recommendedPresentRate(now: Double = CACurrentMediaTime()) -> VGPresentRate {
        throttle.presentRate(baseFPS: baseFPS, now: now)
    }

    // MARK: 快照

    private func recentTickStats() -> (avgMs: Double, p95Ms: Double, maxMs: Double) {
        let n = tickIntervals.count
        guard n > 0 else { return (0, 0, 0) }
        var sum = 0.0
        var mx = 0.0
        for v in tickIntervals {
            sum += v
            if v > mx { mx = v }
        }
        let sorted = tickIntervals.sorted()
        let idx = min(n - 1, max(0, Int((Double(n - 1) * 0.95).rounded())))
        return (sum / Double(n) * 1000.0, sorted[idx] * 1000.0, mx * 1000.0)
    }

    private func currentPresentFPS(now: Double) -> Double {
        while let first = presentTimes.first, first <= now - 1.0, !presentTimes.isEmpty {
            presentTimes.removeFirst()
        }
        let cnt = presentTimes.count
        guard cnt > 0 else { return 0 }
        let windowStart = max(startedAt, now - 1.0)
        let window = max(0.25, now - windowStart)
        return Double(cnt) / window
    }

    private func currentUploadBytesPerSecond(now: Double) -> Double {
        while let first = uploadWindowTimes.first, first <= now - 1.0, !uploadWindowTimes.isEmpty {
            uploadWindowTimes.removeFirst()
            uploadWindowBytes.removeFirst()
        }
        var sum: UInt64 = 0
        for b in uploadWindowBytes { sum += b }
        let windowStart = max(startedAt, now - 1.0)
        let window = max(0.25, now - windowStart)
        return Double(sum) / window
    }

    func snapshot(now: Double = CACurrentMediaTime()) -> VGRenderMetricsSnapshot {
        let tick = recentTickStats()
        let tickHz = tick.avgMs > 0 ? 1000.0 / tick.avgMs : 0
        let fps = currentPresentFPS(now: now)
        let uploadBps = currentUploadBytesPerSecond(now: now)
        let checks = reuseHit + reuseMiss
        let hitRate = checks > 0 ? Double(reuseHit) / Double(checks) : 0
        let rowRatio = totalRowsSum > 0 ? Double(changedRowsSum) / Double(totalRowsSum) : 0
        let droppedRate = Double(droppedFrames) / Double(max(1, tickCount + droppedFrames))
        let stepAvg = stepCount > 0 ? stepSumMs / Double(stepCount) : 0
        let uploadAvgMs = uploadCount > 0 ? uploadSumMs / Double(uploadCount) : 0
        let presentCpuAvg = presentCpuCount > 0 ? presentCpuSumMs / Double(presentCpuCount) : 0
        let uploadAvgBytes = uploadCount > 0 ? Double(uploadTotalBytes) / Double(uploadCount) : 0
        gpuLock.lock()
        let gCount = gpuCount
        let gAvg = gpuCount > 0 ? gpuSumMs / Double(gpuCount) : 0
        let gMax = gpuMaxMs
        gpuLock.unlock()
        let status = throttle.status(baseFPS: baseFPS, now: now)
        return VGRenderMetricsSnapshot(
            timestamp: now,
            tickCount: tickCount,
            presentCount: presentCount,
            skippedPresentCount: presentSkippedCount,
            presentFPS: fps,
            tickHz: tickHz,
            tickIntervalAvgMs: tick.avgMs,
            tickIntervalP95Ms: tick.p95Ms,
            tickIntervalMaxMs: tick.maxMs,
            droppedFrames: droppedFrames,
            droppedRate: droppedRate,
            stepCount: stepCount,
            stepAvgMs: stepAvg,
            stepMaxMs: stepMaxMs,
            stepOverBudgetCount: stepOverBudgetCount,
            stepBudgetMs: stepBudgetMs,
            gpuCount: gCount,
            gpuAvgMs: gAvg,
            gpuMaxMs: gMax,
            presentCpuCount: presentCpuCount,
            presentCpuAvgMs: presentCpuAvg,
            presentCpuMaxMs: presentCpuMaxMs,
            uploadCount: uploadCount,
            uploadPartialCount: uploadPartialCount,
            uploadSkippedCount: uploadSkippedCount,
            uploadAvgMs: uploadAvgMs,
            uploadMaxMs: uploadMaxMs,
            uploadTotalBytes: uploadTotalBytes,
            uploadAvgBytes: uploadAvgBytes,
            uploadBytesPerSecond: uploadBps,
            textureBytes: textureBytes,
            textureAllocCount: textureAllocCount,
            frameWidth: frameWidth,
            frameHeight: frameHeight,
            drawableWidth: drawableWidth,
            drawableHeight: drawableHeight,
            reuseHit: reuseHit,
            reuseMiss: reuseMiss,
            reuseHitRate: hitRate,
            avgChangedRowRatio: rowRatio,
            physFootprintBytes: VGRenderMetrics.physFootprintBytes(),
            availableBytes: VGRenderMetrics.availableMemoryBytes(),
            memoryWarningCount: memoryWarningCount,
            throttle: status
        )
    }

    // MARK: Overlay 文本（全中文）

    static func formatMB(_ bytes: UInt64) -> String {
        String(format: "%.1f", Double(bytes) / 1048576.0)
    }

    func overlayLines(now: Double = CACurrentMediaTime()) -> [String] {
        let s = snapshot(now: now)
        let th = s.throttle
        let activeText = th.level == .idle ? vgFmt0(Double(th.activeFPS)) + "（省电）" : vgFmt0(Double(th.activeFPS))
        let line1 = "渲染性能 " + vgFmt1(s.presentFPS) + " 帧/秒 · 节拍 " + vgFmt1(s.tickHz) + "Hz · 目标 " + activeText
        let line2 = "帧时 " + vgFmt1(s.tickIntervalAvgMs) + "ms（P95 " + vgFmt1(s.tickIntervalP95Ms) + " / 最大 " + vgFmt1(s.tickIntervalMaxMs) +
            "）· 掉帧 " + String(s.droppedFrames) + "（" + vgFmt1(s.droppedRate * 100.0) + "%）"
        let gpuText = s.gpuCount > 0 ? vgFmt1(s.gpuAvgMs) + "ms" : "--"
        let cpuText = s.presentCpuCount > 0 ? vgFmt1(s.presentCpuAvgMs) + "ms" : "--"
        let line3 = "步进 " + vgFmt1(s.stepAvgMs) + "ms/步（超预算 " + String(s.stepOverBudgetCount) + "）· GPU " + gpuText + " · 呈现 " + cpuText
        let uploadAndSkip = s.uploadCount + s.uploadSkippedCount
        let line4 = "上传 " + String(s.uploadCount) + "/" + String(uploadAndSkip) + " 帧（局部 " + String(s.uploadPartialCount) +
            "）· " + vgFmt1(s.uploadBytesPerSecond / 1048576.0) + " MB/s · 纹理 " + VGRenderMetrics.formatMB(s.textureBytes) +
            " MB · 复用命中 " + vgFmt1(s.reuseHitRate * 100.0) + "%（" + String(s.reuseHit) + "/" + String(s.reuseHit + s.reuseMiss) + "）"
        let availText = s.availableBytes > 0 ? VGRenderMetrics.formatMB(s.availableBytes) + " MB" : "--"
        let line5 = "帧差变更行 " + vgFmt1(s.avgChangedRowRatio * 100.0) + "% · 画面 " + String(s.frameWidth) + "x" + String(s.frameHeight) +
            " → 输出 " + String(s.drawableWidth) + "x" + String(s.drawableHeight) +
            " · 内存 " + VGRenderMetrics.formatMB(s.physFootprintBytes) + " MB · 可用 " + availText +
            " · 内存警告 " + String(s.memoryWarningCount)
        let thermalText = VGIdleThrottler.thermalTitle(th.thermalState)
        let line6 = "节流 " + th.mode.title + "模式/" + th.level.title + " · 静默 " + vgFmt1(th.silentSeconds) + "s · 低电量 " +
            (th.lowPowerMode ? "开" : "关") + " · 温度 " + thermalText + (th.cappedByPowerOrThermal ? " · 已降频" : "")
        return [line1, line2, line3, line4, line5, line6]
    }

    /// 单行摘要（日志 / 诊断导出用）。
    func summaryLine(now: Double = CACurrentMediaTime()) -> String {
        let s = snapshot(now: now)
        let th = s.throttle
        let checks = s.reuseHit + s.reuseMiss
        let hitPct = checks > 0 ? s.reuseHitRate * 100.0 : 0
        return "perf.summary fps=" + vgFmt1(s.presentFPS) +
            " tickHz=" + vgFmt1(s.tickHz) +
            " stepAvgMs=" + vgFmt1(s.stepAvgMs) +
            " stepMaxMs=" + vgFmt1(s.stepMaxMs) +
            " overBudget=" + String(s.stepOverBudgetCount) +
            " gpuAvgMs=" + (s.gpuCount > 0 ? vgFmt1(s.gpuAvgMs) : "0.0") +
            " presentCpuAvgMs=" + (s.presentCpuCount > 0 ? vgFmt1(s.presentCpuAvgMs) : "0.0") +
            " dropped=" + String(s.droppedFrames) +
            " uploads=" + String(s.uploadCount) +
            " partial=" + String(s.uploadPartialCount) +
            " uploadSkips=" + String(s.uploadSkippedCount) +
            " presentSkips=" + String(s.skippedPresentCount) +
            " uploadBps=" + vgFmt0(s.uploadBytesPerSecond) +
            " uploadAvgMs=" + vgFmt1(s.uploadAvgMs) +
            " reuseHitPct=" + vgFmt1(hitPct) +
            " changedRowPct=" + vgFmt1(s.avgChangedRowRatio * 100.0) +
            " texMB=" + VGRenderMetrics.formatMB(s.textureBytes) +
            " memMB=" + VGRenderMetrics.formatMB(s.physFootprintBytes) +
            " warn=" + String(s.memoryWarningCount) +
            " throttleMode=" + String(th.mode.rawValue) +
            " level=" + String(th.level.rawValue) +
            " activeFPS=" + vgFmt0(Double(th.activeFPS)) +
            " lowPower=" + String(th.lowPowerMode ? 1 : 0) +
            " thermal=" + String(th.thermalState) +
            " capped=" + String(th.cappedByPowerOrThermal ? 1 : 0)
    }

    /// 每 logIntervalSeconds 写一条 perf.summary 到 vgemu.log（主线程调用）。
    func maybeWritePeriodicLog(now: Double = CACurrentMediaTime(), force: Bool = false) {
        if !force && now - lastLogTime < logIntervalSeconds { return }
        lastLogTime = now
        VGLog.write(summaryLine(now: now))
    }

    // MARK: 内存估算

    /// 进程物理内存占用（phys_footprint，字节）；失败返回 0。
    static func physFootprintBytes() -> UInt64 {
        var info = task_vm_info_data_t()
        var count = mach_msg_type_number_t(MemoryLayout<task_vm_info_data_t>.stride / MemoryLayout<natural_t>.stride)
        let result: kern_return_t = withUnsafeMutablePointer(to: &info) { ptr -> kern_return_t in
            ptr.withMemoryRebound(to: integer_t.self, capacity: Int(count)) { intPtr in
                task_info(mach_task_self_, task_flavor_t(TASK_VM_INFO), intPtr, &count)
            }
        }
        guard result == KERN_SUCCESS else { return 0 }
        return UInt64(info.phys_footprint)
    }

    /// 当前进程还能使用的内存（os_proc_available_memory，字节）；不可用返回 0。
    static func availableMemoryBytes() -> UInt64 {
        let value = os_proc_available_memory()
        return value > 0 ? UInt64(value) : 0
    }

    /// 帧缓冲与纹理的显存/内存粗估（供诊断页展示）：帧缓冲 width*height*4 + 纹理 width*height*4。
    static func estimatedGraphicsBytes(width: Int, height: Int) -> UInt64 {
        guard width > 0, height > 0 else { return 0 }
        return UInt64(width) * UInt64(height) * 4 * 2
    }
}

// MARK: - Debug Overlay 数据源与视图

/// 浮层数据源：GameController.tick 末尾调用 refresh(now:)（内部按 refreshInterval 限频，约 4 次/秒）。
final class VGPerfOverlayModel: ObservableObject {
    @Published var visible: Bool
    @Published private(set) var lines: [String] = []

    private var lastRefresh: Double = 0
    var refreshInterval: Double = VGRenderMetrics.shared.overlayRefreshSeconds

    init(visible: Bool = VGRenderMetricsSettings.overlayEnabled) {
        self.visible = visible
    }

    /// 外置设置变更后重新读取可见性。
    func reloadVisibility() {
        let next = VGRenderMetricsSettings.overlayEnabled
        if next != visible { visible = next }
        if !next && !lines.isEmpty { lines = [] }
    }

    func refresh(now: Double = CACurrentMediaTime(), force: Bool = false) {
        if !force && now - lastRefresh < refreshInterval { return }
        lastRefresh = now
        guard visible else {
            if !lines.isEmpty { lines = [] }
            return
        }
        let next = VGRenderMetrics.shared.overlayLines(now: now)
        if next != lines { lines = next }
    }
}

/// 全中文调试浮层：6 行等宽小字、半透明黑底、不拦截触摸（allowsHitTesting(false)）。
/// 由 GameScreen 叠加在画面左上（让开关闭按钮，按安全区内缩），例如：
///   VGPerfOverlayView(model: perfOverlay).padding(.leading, insets.leading + 58).padding(.top, insets.top + 8)
struct VGPerfOverlayView: View {
    @ObservedObject var model: VGPerfOverlayModel

    var body: some View {
        Group {
            if model.visible && !model.lines.isEmpty {
                VStack(alignment: .leading, spacing: 2) {
                    ForEach(model.lines.indices, id: \.self) { index in
                        Text(model.lines[index])
                            .font(.system(size: 11, weight: .medium, design: .monospaced))
                            .foregroundColor(.white)
                            .lineLimit(1)
                            .minimumScaleFactor(0.6)
                    }
                }
                .padding(.horizontal, 8)
                .padding(.vertical, 6)
                .background(Color.black.opacity(0.58))
                .clipShape(RoundedRectangle(cornerRadius: 8, style: .continuous))
                .overlay(
                    RoundedRectangle(cornerRadius: 8, style: .continuous)
                        .stroke(Color.white.opacity(0.18), lineWidth: 0.5)
                )
                .allowsHitTesting(false)
                .accessibilityElement(children: .ignore)
                .accessibilityLabel("渲染性能浮层")
                .accessibilityValue(model.lines.joined(separator: "；"))
            }
        }
    }
}
