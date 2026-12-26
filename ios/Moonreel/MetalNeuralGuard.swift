// Moonreel iOS — R11-18 神经网络超分动态降级守护（ArtCNN / k7_modernAnime / CuNNy 风格）
// 目的：CNN 超分在低端 GPU 上单帧可达数十 ms、720p 中间纹理约 77~92 MiB。本守护实时监测
//       ① GPU 帧时（commandBuffer.gpuEndTime - gpuStartTime，只统计神经超分帧）
//       ② 热状态（ProcessInfo.thermalState 的 serious / critical）
//       ③ 内存（os_proc_available_memory 低于 2×中间纹理 + 128 MiB 余量、系统内存警告、纹理分配失败）
//       命中任一条件 → MetalRenderer 本帧回落主 pass 双三次，并释放 CNN 中间纹理（已编译管线保留）；
//       冷却期结束（帧时回落按 8→16→32→64 s 指数退避；温度 3 s；内存 8 s；分配失败 20 s）后进入探测期：
//       神经帧 GPU 耗时中位数回到预算内则恢复正常，否则再次回落并升级退避。
// 档位（键 vgemu.setting.neuralDegradeMode，Int 0/1/2，默认 0 自动）：
//       0 自动：帧时预算 15 ms（60 帧的 90%）；1 宽松：30 ms（30 帧的 90%）；2 关闭按帧时回落（温度/内存保护仍在）。
// 约束：纯显示层保护，不改帧数据、不写游戏目录；缺省（无键）行为 = 自动档，等价于 R10 的「始终神经滤镜 + 固定回落」再加保护。
// 线程模型：shouldUseNeural / noteInactive / noteAllocationFailure / reloadSettings / status* 在主线程（MetalRenderer.draw 等）调用；
//           noteGPUFrame 在 MTLCommandBuffer 完成回调线程调用；noteMemoryWarning 在主线程通知回调；
//           全部可变状态由 lock（NSLock）保护。
// 离线镜像自测：G:/VGEmuTmp/r11/R11-18/selftest_neural.py §F（判定逻辑与本文件逐条对应；改常量须同步）。
import Darwin
import Foundation
import QuartzCore
import UIKit

/// 神经超分性能保护档位（键 vgemu.setting.neuralDegradeMode；非法值/缺键回落 0 自动）
enum VGNeuralDegradeMode: Int, CaseIterable, Identifiable {
    case auto = 0
    case relaxed = 1
    case off = 2

    var id: Int { rawValue }

    var title: String {
        switch self {
        case .auto: return "自动（推荐：目标 60 帧）"
        case .relaxed: return "宽松（目标 30 帧，少回落）"
        case .off: return "关闭（仅保留过热/内存保护）"
        }
    }

    var detail: String {
        switch self {
        case .auto: return "逐帧统计神经超分 GPU 耗时：中位耗时超过 15 ms（60 帧预算的 90%）连续 6 帧，或系统热状态为严重/危急、可用内存不足、收到内存警告时，临时回落双三次并释放 CNN 中间纹理，冷却后自动探测恢复。画面静止时不做 CNN，不耗电。"
        case .relaxed: return "只有 GPU 中位耗时超过 30 ms（30 帧预算的 90%）才因性能回落，适合只求画质、能接受约 30 帧的机型；过热与内存保护不变。"
        case .off: return "不按帧时回落：始终使用所选神经滤镜。系统热状态为严重/危急、可用内存不足或收到内存警告时仍会临时回落双三次（防止过热降频与闪退），冷却后自动恢复。"
        }
    }

    /// 帧时预算（毫秒）：0 = 不按帧时回落。15.0 = 1000/60×0.9；30.0 = 1000/30×0.9
    var frameBudgetMs: Double {
        switch self {
        case .auto: return 15.0
        case .relaxed: return 30.0
        case .off: return 0.0
        }
    }
}

/// 神经超分动态降级状态机（`MetalNeuralGuard.shared` 为进程级单例；自测/调试可自建实例注入探针）
final class MetalNeuralGuard {
    static let shared = MetalNeuralGuard()

    // MARK: - 常量（离线镜像 selftest_neural.py §F 必须与下面逐项一致）

    /// 帧时滑动窗口（最近 N 个神经帧 GPU 耗时）
    static let windowSize = 10
    /// 窗口内至少 6 个样本才做判定
    static let minSamples = 6
    /// 冷启动 / 切换模型后忽略前 2 个样本（管线状态上传 / 首次执行抖动）
    static let coldWarmup = 2
    /// 冷却后探测期忽略第 1 个样本（重新分配中间纹理）
    static let probeWarmup = 1
    /// 探测期样本数：中位耗时 ≤ 预算 → 恢复正常；否则再次回落
    static let probeSamples = 6
    /// 帧时回落基础冷却（秒）：8 → 16 → 32 → 64 指数退避
    static let cooldownBaseSeconds = 8.0
    /// 帧时回落冷却上限（秒）
    static let cooldownMaxSeconds = 64.0
    /// 帧时退避等级上限（1..4 → 8/16/32/64 s）
    static let maxFrameTimeLevel = 4
    /// 过热回落冷却（秒）；热状态每帧复查，仍过热则刷新截止
    static let thermalCooldownSeconds = 3.0
    /// 可用内存不足 / 内存警告回落冷却（秒）
    static let memoryCooldownSeconds = 8.0
    /// 中间纹理分配失败回落冷却（秒）
    static let allocCooldownSeconds = 20.0
    /// 可用内存探针限频（秒）
    static let memoryCheckIntervalSeconds = 0.5
    /// 需要 2× 中间纹理字节
    static let memorySafetyFactor = 2
    /// 另需 128 MiB 余量
    static let memoryReserveBytes: UInt64 = 128 << 20

    enum Reason: String {
        case none = "none"
        case thermal = "thermal"
        case memory = "memory"
        case memoryWarning = "memoryWarning"
        case allocation = "allocation"
        case frameTime = "frameTime"
    }

    enum Phase: String {
        case active = "active"
        case coolingDown = "cool"
        case probing = "probe"
    }

    // MARK: - 探针（默认系统 API；自测/调试可替换）

    private let thermalProvider: () -> ProcessInfo.ThermalState
    private let availableMemoryProvider: () -> UInt64
    private let nowProvider: () -> Double
    private let logSink: (String) -> Void

    // MARK: - 状态（lock 保护）

    private let lock = NSLock()
    private var mode: VGNeuralDegradeMode
    private var model: MetalNeuralModel?
    private var phase: Phase = .active
    private var reason: Reason = .none
    private var level = 0
    private var cooldownUntil = 0.0
    private var warmupLeft = 0
    private var samples: [Double] = []
    private var lastMemoryCheckAt = -1.0e9
    private var lastAvailableBytes: UInt64 = 0
    private var memoryWarningPending = false
    private var observers: [NSObjectProtocol] = []

    init(mode: VGNeuralDegradeMode = .auto,
         thermalProvider: @escaping () -> ProcessInfo.ThermalState = { ProcessInfo.processInfo.thermalState },
         availableMemoryProvider: @escaping () -> UInt64 = { MetalNeuralGuard.systemAvailableMemoryBytes() },
         nowProvider: @escaping () -> Double = { CACurrentMediaTime() },
         logSink: @escaping (String) -> Void = { VGLog.write($0) },
         observeMemoryWarnings: Bool = true) {
        self.mode = mode
        self.thermalProvider = thermalProvider
        self.availableMemoryProvider = availableMemoryProvider
        self.nowProvider = nowProvider
        self.logSink = logSink
        if observeMemoryWarnings {
            let token = NotificationCenter.default.addObserver(forName: UIApplication.didReceiveMemoryWarningNotification,
                                                               object: nil, queue: .main) { [weak self] _ in
                self?.noteMemoryWarning()
            }
            observers.append(token)
        }
    }

    deinit {
        for token in observers {
            NotificationCenter.default.removeObserver(token)
        }
    }

    /// 当前进程还能使用的内存（os_proc_available_memory，字节）；不可用返回 0（= 未知，不据此拦截）
    static func systemAvailableMemoryBytes() -> UInt64 {
        let value = os_proc_available_memory()
        return value > 0 ? UInt64(value) : 0
    }

    // MARK: - 估算（与 MetalRenderer.drawNeuralPath 的中间纹理分配一致：rgba16Float = 8 B/texel）

    /// 中间纹理峰值字节：k7 = A,B(2W×2H)+C(3W×H) = 88·WH；ArtCNN = A,B,C(2W×2H)+D(W×H) = 104·WH；
    /// CuNNy 风格 = A,B(2W×H)+C(3W×H)+D(2W×2H) = 88·WH。
    static func textureBytes(for model: MetalNeuralModel, width: Int, height: Int) -> UInt64 {
        let wh = UInt64(max(0, width)) * UInt64(max(0, height))
        switch model {
        case .k7ModernAnime: return wh * 88
        case .artCNN: return wh * 104
        case .cunnyStyle: return wh * 88
        }
    }

    /// 允许启用神经超分所需的最小可用内存：2× 中间纹理 + 128 MiB 余量（720p：k7/CuNNy 风格 282.7 MiB，ArtCNN 310.8 MiB）
    static func memoryNeedBytes(for model: MetalNeuralModel, width: Int, height: Int) -> UInt64 {
        return textureBytes(for: model, width: width, height: height) * UInt64(memorySafetyFactor) + memoryReserveBytes
    }

    /// 中位数（偶数个取中间两数均值）
    static func median(_ values: [Double]) -> Double {
        guard !values.isEmpty else { return 0 }
        let s = values.sorted()
        let n = s.count
        if n % 2 == 1 { return s[n / 2] }
        return 0.5 * (s[n / 2 - 1] + s[n / 2])
    }

    // MARK: - 主线程接口

    /// 每帧在 MetalRenderer.draw()（主线程，神经滤镜被选中时）调用：true = 允许走 CNN 路径；false = 本帧回落双三次。
    func shouldUseNeural(model: MetalNeuralModel, frameWidth: Int, frameHeight: Int) -> Bool {
        lock.lock()
        defer { lock.unlock() }
        let now = nowProvider()

        // 0) 切换模型：清空帧时窗口与帧时退避（温度/内存条件在下面重新判定）
        if self.model != model {
            self.model = model
            samples.removeAll()
            level = 0
            if phase == .coolingDown && reason == .frameTime {
                enterProbe(detail: "model=" + model.tag)   // 新模型重新探测
            } else if phase != .coolingDown {
                warmupLeft = phase == .probing ? MetalNeuralGuard.probeWarmup : MetalNeuralGuard.coldWarmup
            }
        }

        // 1) 系统内存警告（上一帧之后收到过）：立即回落，冷却后探测
        if memoryWarningPending {
            memoryWarningPending = false
            degradeNow(now: now, reason: .memoryWarning, cooldownSeconds: MetalNeuralGuard.memoryCooldownSeconds,
                       detail: "thermal=" + thermalLabelText() + " availMB=" + availableMBText())
            return false
        }

        // 2) 热状态：serious / critical → 回落并保持，直到回到 nominal / fair（再过冷却）
        let thermal = thermalProvider()
        let thermalBad = (thermal == .serious || thermal == .critical)
        if thermalBad {
            if phase == .coolingDown && reason == .thermal {
                cooldownUntil = now + MetalNeuralGuard.thermalCooldownSeconds   // 仍然过热：刷新冷却截止
            } else {
                degradeNow(now: now, reason: .thermal, cooldownSeconds: MetalNeuralGuard.thermalCooldownSeconds,
                           detail: "thermal=" + MetalNeuralGuard.thermalLabel(thermal) + " availMB=" + availableMBText())
            }
            return false
        }
        // 热状态已恢复（nominal/fair）：不立即探测，等冷却截止（Step 4）——仍过热时上面已把截止刷新为 now + 3 s

        // 3) 可用内存（os_proc_available_memory；0 = 未知不拦；0.5 s 限频）
        if now - lastMemoryCheckAt >= MetalNeuralGuard.memoryCheckIntervalSeconds {
            lastMemoryCheckAt = now
            lastAvailableBytes = availableMemoryProvider()
        }
        let avail = lastAvailableBytes
        let need = MetalNeuralGuard.memoryNeedBytes(for: model, width: frameWidth, height: frameHeight)
        if avail > 0 && avail < need {
            if phase == .coolingDown && reason == .memory {
                cooldownUntil = now + MetalNeuralGuard.memoryCooldownSeconds   // 仍然不足：刷新冷却截止
            } else {
                degradeNow(now: now, reason: .memory, cooldownSeconds: MetalNeuralGuard.memoryCooldownSeconds,
                           detail: "thermal=" + MetalNeuralGuard.thermalLabel(thermal) + " availMB=" + availableMBText()
                               + " needMB=" + String(need >> 20))
            }
            return false
        }
        if phase == .coolingDown && reason == .memory, now >= cooldownUntil {
            enterProbe(detail: "thermal=" + MetalNeuralGuard.thermalLabel(thermal) + " availMB=" + availableMBText())
        }

        // 4) 仍在冷却（过热 / 帧时回落 / 内存警告 / 分配失败）；到点进入探测期
        if phase == .coolingDown {
            if now >= cooldownUntil {
                let prev = reason.rawValue
                enterProbe(detail: "prev=" + prev + " gpuBudgetMs=" + neuralFmt1(mode.frameBudgetMs)
                           + " thermal=" + MetalNeuralGuard.thermalLabel(thermal) + " availMB=" + availableMBText())
            } else {
                return false
            }
        }
        return true
    }

    /// GPU 完成回调（任意线程）：只统计神经超分帧的 GPU 耗时（commandBuffer.gpuEndTime - gpuStartTime，毫秒）。
    /// 窗口 ≥ minSamples（探测期 ≥ probeSamples）时取中位数：> 预算 → 帧时回落（退避升级）；探测期 ≤ 预算 → 恢复正常。
    func noteGPUFrame(durationMs: Double, now: Double? = nil) {
        guard durationMs.isFinite, durationMs > 0 else { return }
        lock.lock()
        defer { lock.unlock() }
        guard model != nil, phase == .active || phase == .probing else { return }
        if warmupLeft > 0 {
            warmupLeft -= 1
            return
        }
        let t = now ?? nowProvider()
        samples.append(durationMs)
        if samples.count > MetalNeuralGuard.windowSize {
            samples.removeFirst(samples.count - MetalNeuralGuard.windowSize)
        }
        let needed = phase == .probing ? MetalNeuralGuard.probeSamples : MetalNeuralGuard.minSamples
        guard samples.count >= needed else { return }
        let medianMs = MetalNeuralGuard.median(samples)
        let budget = mode.frameBudgetMs
        if budget > 0 && medianMs > budget {
            degradeFrameTime(now: t, medianMs: medianMs)
        } else if phase == .probing {
            phase = .active
            reason = .none
            level = 0
            samples.removeAll()
            warmupLeft = 0
            logSink("metal.neural.recover " + (model?.tag ?? "-") + " gpuMedianMs=" + neuralFmt1(medianMs)
                    + " budgetMs=" + neuralFmt1(budget) + " mode=" + String(mode.rawValue))
        }
    }

    /// 中间纹理分配失败 / 神经 pass 编码失败（主线程 draw 内）：本帧已回落双三次，进入冷却避免每帧重试抖动。
    func noteAllocationFailure() {
        lock.lock()
        defer { lock.unlock() }
        guard model != nil else { return }
        let now = nowProvider()
        degradeNow(now: now, reason: .allocation, cooldownSeconds: MetalNeuralGuard.allocCooldownSeconds,
                   detail: "availMB=" + availableMBText())
    }

    /// UIApplication.didReceiveMemoryWarningNotification（主线程通知回调）：置位；下一次 draw 立即回落并释放中间纹理。
    func noteMemoryWarning() {
        lock.lock()
        memoryWarningPending = true
        lock.unlock()
    }

    /// 当前未使用神经滤镜（主线程每帧调用，成本一次锁 + 早退）：清空会话状态；下次选神经滤镜时重新统计。
    func noteInactive() {
        lock.lock()
        defer { lock.unlock() }
        if model == nil && phase == .active && reason == .none && level == 0 && samples.isEmpty && warmupLeft == 0 {
            return
        }
        model = nil
        phase = .active
        reason = .none
        level = 0
        cooldownUntil = 0
        warmupLeft = 0
        samples.removeAll()
    }

    /// 设置变更（MetalRenderer.reloadFilterSettings）：切档；帧时窗口清空重算；「关闭」时若正因帧时回落则立即恢复。
    func reloadSettings(mode newMode: VGNeuralDegradeMode) {
        lock.lock()
        defer { lock.unlock() }
        if mode == newMode { return }
        mode = newMode
        if newMode == .off, phase == .coolingDown, reason == .frameTime {
            phase = .active
            reason = .none
            level = 0
            cooldownUntil = 0
            samples.removeAll()
            warmupLeft = MetalNeuralGuard.coldWarmup
            logSink("metal.neural.resume " + (model?.tag ?? "-") + " mode=off")
            return
        }
        samples.removeAll()
        if phase == .active {
            warmupLeft = max(warmupLeft, MetalNeuralGuard.coldWarmup)
        }
    }

    // MARK: - 诊断（中文状态 / 英文日志摘要）

    /// 诊断页一行中文状态
    func statusText() -> String {
        lock.lock()
        defer { lock.unlock() }
        let state: String
        switch phase {
        case .active: state = "正常"
        case .probing: state = "探测恢复中"
        case .coolingDown: state = "已回落双三次（原因：" + MetalNeuralGuard.reasonTitle(reason) + "）"
        }
        let budget = mode.frameBudgetMs > 0 ? neuralFmt1(mode.frameBudgetMs) + " ms" : "关闭"
        return state + " · 档位：" + mode.title + " · 帧时预算：" + budget
    }

    /// 日志/调试用一行摘要
    func statusSummary() -> String {
        lock.lock()
        defer { lock.unlock() }
        let med = samples.isEmpty ? 0 : MetalNeuralGuard.median(samples)
        let cap = phase == .probing ? MetalNeuralGuard.probeSamples : MetalNeuralGuard.windowSize
        return "mode=" + String(mode.rawValue) + " phase=" + phase.rawValue + " reason=" + reason.rawValue
            + " level=" + String(level) + " model=" + (model?.tag ?? "-")
            + " samples=" + String(samples.count) + "/" + String(cap)
            + " medianMs=" + neuralFmt1(med) + " budgetMs=" + neuralFmt1(mode.frameBudgetMs)
            + " thermal=" + thermalLabelText() + " availMB=" + availableMBText()
    }

    static func reasonTitle(_ r: Reason) -> String {
        switch r {
        case .none: return "无"
        case .thermal: return "设备过热"
        case .memory: return "可用内存不足"
        case .memoryWarning: return "系统内存警告"
        case .allocation: return "中间纹理分配失败"
        case .frameTime: return "GPU 帧时超预算"
        }
    }

    static func thermalLabel(_ state: ProcessInfo.ThermalState) -> String {
        switch state {
        case .nominal: return "nominal"
        case .fair: return "fair"
        case .serious: return "serious"
        case .critical: return "critical"
        @unknown default: return "unknown"
        }
    }

    // MARK: - 内部（调用方须已持锁）

    private func thermalLabelText() -> String {
        return MetalNeuralGuard.thermalLabel(thermalProvider())
    }

    private func availableMBText() -> String {
        return String(lastAvailableBytes >> 20)
    }

    private func enterProbe(detail: String) {
        phase = .probing
        reason = .none
        samples.removeAll()
        warmupLeft = MetalNeuralGuard.probeWarmup
        logSink("metal.neural.probe " + (model?.tag ?? "-") + " " + detail)
    }

    private func degradeNow(now: Double, reason newReason: Reason, cooldownSeconds: Double, detail: String) {
        let already = (phase == .coolingDown && reason == newReason)
        phase = .coolingDown
        reason = newReason
        cooldownUntil = now + cooldownSeconds
        samples.removeAll()
        warmupLeft = 0
        if newReason != .frameTime { level = 0 }
        if !already {
            logSink("metal.neural.degrade " + (model?.tag ?? "-") + " reason=" + newReason.rawValue
                    + " level=" + String(level) + " cooldownS=" + neuralFmt0(cooldownSeconds) + " " + detail)
        }
    }

    private func degradeFrameTime(now: Double, medianMs: Double) {
        let budget = mode.frameBudgetMs
        level = min(level + 1, MetalNeuralGuard.maxFrameTimeLevel)
        let cooldown = min(MetalNeuralGuard.cooldownBaseSeconds * pow(2.0, Double(level - 1)), MetalNeuralGuard.cooldownMaxSeconds)
        phase = .coolingDown
        reason = .frameTime
        cooldownUntil = now + cooldown
        samples.removeAll()
        warmupLeft = 0
        logSink("metal.neural.degrade " + (model?.tag ?? "-") + " reason=frameTime gpuMedianMs=" + neuralFmt1(medianMs)
                + " budgetMs=" + neuralFmt1(budget) + " level=" + String(level) + " cooldownS=" + neuralFmt0(cooldown)
                + " thermal=" + thermalLabelText() + " availMB=" + availableMBText())
    }
}

private func neuralFmt1(_ value: Double) -> String { String(format: "%.1f", value) }
private func neuralFmt0(_ value: Double) -> String { String(format: "%.0f", value) }
