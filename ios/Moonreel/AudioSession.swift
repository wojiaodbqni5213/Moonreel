// Moonreel iOS — AVAudioSession 配置与通知解析（R8-IOS-9）
// 只负责：会话类别/激活/停用、首选采样率与低延迟 IO 缓冲、中断/路由变化通知解析、中文路由描述。
// 引擎暂停/恢复/重建由 AudioOutput 根据这里解析出的事件执行。
import AVFoundation
import UIKit

/// 系统中断事件（来电、闹钟、Siri、其他 App 抢占音频等）
enum VGAudioInterruptionEvent {
    case began
    case ended(shouldResume: Bool)
}

/// 音频路线变化（耳机插拔、蓝牙连接/断开、AirPlay 等）
struct VGAudioRouteChangeInfo {
    let reason: AVAudioSession.RouteChangeReason
    let reasonText: String
    let outputText: String
    let previousOutputText: String
}

enum VGAudioSessionSupport {
    /// 会话激活结果
    struct ActivationResult {
        let ok: Bool
        let hardwareSampleRate: Double
        let ioBufferDuration: Double
        let message: String
    }

    /// 配置并激活会话：类别 .playback（静音拨片不静音游戏音；不与其他 App 混音），
    /// 首选采样率与低延迟 IO 缓冲只是建议值，实际以系统返回为准。
    static func activate(preferredSampleRate: Double, preferredIOBufferDuration: Double) -> ActivationResult {
        let session = AVAudioSession.sharedInstance()
        var ok = true
        var message = ""
        do {
            try session.setCategory(.playback, mode: .default, options: [])
        } catch {
            ok = false
            message += " 类别设置失败：" + String(describing: error)
        }
        // setPreferredSampleRate / setPreferredIOBufferDuration 在 Swift 中为 throws、返回 Void
        // （实际是否接受以系统 session 的 sampleRate / ioBufferDuration 为准）
        do {
            try session.setPreferredSampleRate(preferredSampleRate)
        } catch {
            message += " 首选采样率未接受：" + String(describing: error)
        }
        do {
            try session.setPreferredIOBufferDuration(preferredIOBufferDuration)
        } catch {
            message += " 首选IO缓冲未接受：" + String(describing: error)
        }
        do {
            try session.setActive(true)
        } catch {
            ok = false
            message += " 激活失败：" + String(describing: error)
        }
        return ActivationResult(ok: ok,
                                hardwareSampleRate: session.sampleRate,
                                ioBufferDuration: session.ioBufferDuration,
                                message: message.trimmingCharacters(in: .whitespaces))
    }

    /// 重新激活（中断结束/媒体服务重置后）
    @discardableResult
    static func reactivate() -> Bool {
        let session = AVAudioSession.sharedInstance()
        do {
            try session.setActive(true)
            return true
        } catch {
            VGLog.write("audio.session.reactivate error \(error)")
            return false
        }
    }

    /// 停用会话并通知其他 App（游戏退出/停止时调用）
    static func deactivate() {
        let session = AVAudioSession.sharedInstance()
        do {
            try session.setActive(false, options: [.notifyOthersOnDeactivation])
        } catch {
            VGLog.write("audio.session.deactivate error \(error)")
        }
    }

    // MARK: - 通知解析

    static func parseInterruption(_ note: Notification) -> VGAudioInterruptionEvent? {
        guard let info = note.userInfo,
              let raw = (info[AVAudioSessionInterruptionTypeKey] as? NSNumber)?.uintValue,
              let type = AVAudioSession.InterruptionType(rawValue: raw) else { return nil }
        switch type {
        case .began:
            return .began
        case .ended:
            let optRaw = (info[AVAudioSessionInterruptionOptionKey] as? NSNumber)?.uintValue ?? 0
            let shouldResume = AVAudioSession.InterruptionOptions(rawValue: optRaw).contains(.shouldResume)
            return .ended(shouldResume: shouldResume)
        @unknown default:
            return nil
        }
    }

    static func parseRouteChange(_ note: Notification) -> VGAudioRouteChangeInfo? {
        guard let info = note.userInfo,
              let raw = (info[AVAudioSessionRouteChangeReasonKey] as? NSNumber)?.uintValue,
              let reason = AVAudioSession.RouteChangeReason(rawValue: raw) else { return nil }
        let previous = info[AVAudioSessionRouteChangePreviousRouteKey] as? AVAudioSessionRouteDescription
        let current = AVAudioSession.sharedInstance().currentRoute
        return VGAudioRouteChangeInfo(reason: reason,
                                      reasonText: reasonText(reason),
                                      outputText: outputSummary(current),
                                      previousOutputText: outputSummary(previous))
    }

    // MARK: - 中文描述

    static func reasonText(_ reason: AVAudioSession.RouteChangeReason) -> String {
        switch reason {
        case .unknown: return "未知"
        case .newDeviceAvailable: return "新设备接入"
        case .oldDeviceUnavailable: return "旧设备断开"
        case .categoryChange: return "会话类别变化"
        case .override: return "手动覆盖输出"
        case .wakeFromSleep: return "休眠唤醒"
        case .noSuitableRouteForCategory: return "无合适输出路由"
        case .routeConfigurationChange: return "路由配置变化"
        @unknown default: return "其他(" + String(reason.rawValue) + ")"
        }
    }

    static func portName(_ portType: AVAudioSession.Port) -> String {
        switch portType {
        case .builtInSpeaker: return "扬声器"
        case .builtInReceiver: return "听筒"
        case .headphones: return "有线耳机"
        case .headsetMic: return "耳麦"
        case .bluetoothA2DP, .bluetoothLE, .bluetoothHFP: return "蓝牙"
        case .airPlay: return "AirPlay"
        case .carAudio: return "车载音频"
        case .usbAudio: return "USB 音频"
        case .HDMI: return "HDMI"
        case .lineOut: return "线路输出"
        default: return "其他(" + portType.rawValue + ")"
        }
    }

    static func outputSummary(_ route: AVAudioSessionRouteDescription?) -> String {
        guard let route else { return "无" }
        let outs = route.outputs
        if outs.isEmpty { return "无" }
        return outs.map { portName($0.portType) }.joined(separator: "+")
    }

    static func currentOutputSummary() -> String {
        return outputSummary(AVAudioSession.sharedInstance().currentRoute)
    }
}
