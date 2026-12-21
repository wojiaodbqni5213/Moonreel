// Moonreel iOS — 本地游玩统计（累计时长 / 次数 / 近 30 天 / 每日趋势 / 今日 / 连续天数）
// 只写本机 UserDefaults，不写游戏目录；由 GameController 在引擎成功启动后登记会话并累计前台时长。
import Foundation

struct VGPlaySessionRecord: Codable, Hashable {
    var startedAt: Double
    var seconds: Double
}

struct VGGameStats: Codable, Hashable {
    var totalSeconds: Double = 0
    var playCount: Int = 0
    var lastPlayedAt: Double? = nil
    var sessions: [VGPlaySessionRecord] = []
}

struct VGPlayDailyPoint: Identifiable, Hashable {
    let id: String
    let date: Date
    let dayLabel: String
    let fullLabel: String
    let count: Int
    let seconds: Double
}

struct VGPlayTotals: Hashable {
    let totalSeconds: Double
    let totalSessions: Int
    let last30Count: Int
    let last30Seconds: Double
    let playedGames: Int
}

/// 一段时间内的游玩汇总（今日 / 自定义区间共用）
struct VGPlayWindow: Hashable {
    let count: Int
    let seconds: Double

    var isEmpty: Bool { count == 0 }
}

enum VGPlayStats {
    private static let storeKey = "vgemu.stats.games.v1"
    private static let maxSessionsPerGame = 240
    private static var cache: [String: VGGameStats]?

    private static var defaults: UserDefaults { UserDefaults.standard }

    private static let dayIdFormatter: DateFormatter = {
        let formatter = DateFormatter()
        formatter.locale = Locale(identifier: "en_US_POSIX")
        formatter.dateFormat = "yyyy-MM-dd"
        return formatter
    }()

    private static let fullDayFormatter: DateFormatter = {
        let formatter = DateFormatter()
        formatter.locale = Locale(identifier: "zh_CN")
        formatter.dateFormat = "M月d日"
        return formatter
    }()

    private static let dateTimeFormatter: DateFormatter = {
        let formatter = DateFormatter()
        formatter.locale = Locale(identifier: "zh_CN")
        formatter.dateFormat = "yyyy-MM-dd HH:mm"
        return formatter
    }()

    // MARK: - 持久化

    private static func load() -> [String: VGGameStats] {
        if let cache { return cache }
        guard let data = defaults.data(forKey: storeKey),
              let decoded = try? JSONDecoder().decode([String: VGGameStats].self, from: data) else {
            let empty: [String: VGGameStats] = [:]
            cache = empty
            return empty
        }
        cache = decoded
        return decoded
    }

    private static func save(_ dict: [String: VGGameStats]) {
        cache = dict
        if let data = try? JSONEncoder().encode(dict) {
            defaults.set(data, forKey: storeKey)
        } else {
            VGLog.write("stats.encode.fail games=" + String(dict.count))
        }
    }

    static func all() -> [String: VGGameStats] { load() }

    static func stats(for root: String) -> VGGameStats { load()[root] ?? VGGameStats() }

    static func hasPlayed(_ root: String) -> Bool { stats(for: root).playCount > 0 }

    /// 最近一次会话记录（用于详情页显示「最近一次」）；没有记录时返回 nil
    static func lastSession(for root: String) -> VGPlaySessionRecord? {
        return stats(for: root).sessions.last
    }

    /// 第五轮及之前只保存了全局 lastPlayedRoot/lastPlayedAt；首次运行迁移为一条历史记录（不虚构其他游戏次数）
    static func migrateLegacyIfNeeded() {
        guard defaults.data(forKey: storeKey) == nil else { return }
        guard let lastRoot = VGSettings.lastPlayedRoot, !lastRoot.isEmpty else { return }
        let lastAt = VGSettings.lastPlayedAt ?? 0
        var stats = VGGameStats()
        stats.playCount = 1
        if lastAt > 0 {
            stats.lastPlayedAt = lastAt
            stats.sessions = [VGPlaySessionRecord(startedAt: lastAt, seconds: 0)]
        }
        save([lastRoot: stats])
        VGLog.write("stats.migrate legacyRoot=" + lastRoot + " lastAt=" + String(lastAt))
    }

    // MARK: - 会话记录

    /// 引擎成功启动后登记一次会话（playCount +1、记录开始时间）；失败启动不计入
    @discardableResult
    static func beginSession(root: String, at date: Date = Date()) -> VGPlaySessionRecord {
        let startedAt = date.timeIntervalSince1970
        var dict = load()
        var stats = dict[root] ?? VGGameStats()
        stats.playCount += 1
        stats.lastPlayedAt = startedAt
        let record = VGPlaySessionRecord(startedAt: startedAt, seconds: 0)
        stats.sessions.append(record)
        if stats.sessions.count > maxSessionsPerGame {
            stats.sessions.removeFirst(stats.sessions.count - maxSessionsPerGame)
        }
        dict[root] = stats
        save(dict)
        return record
    }

    /// 更新本次会话的累计秒数（可多次调用作 15 秒检查点；只增不减；单会话最多计 24 小时）
    static func updateSessionDuration(root: String, startedAt: Double, seconds: Double) {
        guard seconds.isFinite, seconds > 0, startedAt > 0 else { return }
        var dict = load()
        var stats = dict[root] ?? VGGameStats()
        let clean = min(seconds, 24.0 * 3600.0)
        guard let index = stats.sessions.lastIndex(where: { abs($0.startedAt - startedAt) < 0.001 }) else { return }
        let old = stats.sessions[index].seconds
        guard clean > old else { return }
        stats.sessions[index].seconds = clean
        stats.totalSeconds += (clean - old)
        dict[root] = stats
        save(dict)
    }

    static func remove(root: String) {
        var dict = load()
        guard dict.removeValue(forKey: root) != nil else { return }
        save(dict)
        VGLog.write("stats.remove root=" + root)
    }

    /// 清除全部游玩统计（仅清空本机 UserDefaults 中的统计键，删除游戏文件不受影响）
    static func resetAll() {
        cache = [:]
        defaults.removeObject(forKey: storeKey)
        VGLog.write("stats.reset.all")
    }

    // MARK: - 汇总

    private static func cutoff30(now: Date) -> Double {
        let calendar = Calendar.current
        let today = calendar.startOfDay(for: now)
        let cutoff = calendar.date(byAdding: .day, value: -29, to: today) ?? today
        return cutoff.timeIntervalSince1970
    }

    private static func makeDailyPoints(days: Int, now: Date, dict: [String: VGGameStats]) -> [VGPlayDailyPoint] {
        let dayCount = max(1, min(days, 31))
        let calendar = Calendar.current
        let today = calendar.startOfDay(for: now)
        var points: [VGPlayDailyPoint] = []
        for offset in stride(from: dayCount - 1, through: 0, by: -1) {
            guard let day = calendar.date(byAdding: .day, value: -offset, to: today),
                  let next = calendar.date(byAdding: .day, value: 1, to: day) else { continue }
            let start = day.timeIntervalSince1970
            let end = next.timeIntervalSince1970
            var count = 0
            var seconds = 0.0
            for stats in dict.values {
                for record in stats.sessions where record.startedAt >= start && record.startedAt < end {
                    count += 1
                    seconds += max(0, record.seconds)
                }
            }
            let id = dayIdFormatter.string(from: day)
            let dayLabel = String(calendar.component(.day, from: day))
            let fullLabel = fullDayFormatter.string(from: day)
            points.append(VGPlayDailyPoint(id: id, date: day, dayLabel: dayLabel, fullLabel: fullLabel,
                                           count: count, seconds: seconds))
        }
        return points
    }

    static func dailyPoints(days: Int = 14, now: Date = Date()) -> [VGPlayDailyPoint] {
        return makeDailyPoints(days: days, now: now, dict: load())
    }

    static func last30Count(for stats: VGGameStats, now: Date = Date()) -> Int {
        let cutoff = cutoff30(now: now)
        return stats.sessions.filter { $0.startedAt >= cutoff }.count
    }

    static func last30Seconds(for stats: VGGameStats, now: Date = Date()) -> Double {
        let cutoff = cutoff30(now: now)
        return stats.sessions.filter { $0.startedAt >= cutoff }.reduce(0.0) { $0 + max(0, $1.seconds) }
    }

    /// 某天的起止时间戳（本地时区自然日）
    private static func dayBounds(for day: Date, calendar: Calendar) -> (Double, Double)? {
        let start = calendar.startOfDay(for: day)
        guard let next = calendar.date(byAdding: .day, value: 1, to: start) else { return nil }
        return (start.timeIntervalSince1970, next.timeIntervalSince1970)
    }

    /// 单个游戏在指定自然日内的游玩次数与时长
    static func window(for root: String, on day: Date = Date(), calendar: Calendar = Calendar.current) -> VGPlayWindow {
        guard let bounds = dayBounds(for: day, calendar: calendar) else { return VGPlayWindow(count: 0, seconds: 0) }
        let stats = stats(for: root)
        var count = 0
        var seconds = 0.0
        for record in stats.sessions where record.startedAt >= bounds.0 && record.startedAt < bounds.1 {
            count += 1
            seconds += max(0, record.seconds)
        }
        return VGPlayWindow(count: count, seconds: seconds)
    }

    /// 全部游戏在指定自然日内的游玩次数与时长
    static func windowAll(on day: Date = Date(), calendar: Calendar = Calendar.current) -> VGPlayWindow {
        guard let bounds = dayBounds(for: day, calendar: calendar) else { return VGPlayWindow(count: 0, seconds: 0) }
        var count = 0
        var seconds = 0.0
        for stats in load().values {
            for record in stats.sessions where record.startedAt >= bounds.0 && record.startedAt < bounds.1 {
                count += 1
                seconds += max(0, record.seconds)
            }
        }
        return VGPlayWindow(count: count, seconds: seconds)
    }

    /// 全部游戏中已产生游玩记录的自然日数量（区间内）
    static func activeDays(days: Int, now: Date = Date()) -> Int {
        return dailyPoints(days: days, now: now).filter { $0.count > 0 }.count
    }

    /// 连续游玩天数：从今天（今天还没玩则从昨天）向前连续有记录的天数；上限 4000 天防止异常数据死循环
    static func currentStreak(now: Date = Date(), calendar: Calendar = Calendar.current) -> Int {
        let dict = load()
        let today = calendar.startOfDay(for: now)
        var day = today
        if !hasPlay(on: day, dict: dict, calendar: calendar) {
            guard let yesterday = calendar.date(byAdding: .day, value: -1, to: today), hasPlay(on: yesterday, dict: dict, calendar: calendar) else {
                return 0
            }
            day = yesterday
        }
        var streak = 0
        while streak < 4000, hasPlay(on: day, dict: dict, calendar: calendar) {
            streak += 1
            guard let prev = calendar.date(byAdding: .day, value: -1, to: day) else { break }
            day = prev
        }
        return streak
    }

    private static func hasPlay(on day: Date, dict: [String: VGGameStats], calendar: Calendar) -> Bool {
        guard let bounds = dayBounds(for: day, calendar: calendar) else { return false }
        for stats in dict.values {
            if stats.sessions.contains(where: { $0.startedAt >= bounds.0 && $0.startedAt < bounds.1 }) { return true }
        }
        return false
    }

    /// 有效会话（时长大于 0）的平均时长；没有有效会话返回 0
    static func averageSessionSeconds() -> Double {
        var total = 0.0
        var count = 0
        for stats in load().values {
            for record in stats.sessions where record.seconds > 0 {
                total += record.seconds
                count += 1
            }
        }
        guard count > 0 else { return 0 }
        return total / Double(count)
    }

    static func totals(now: Date = Date()) -> VGPlayTotals {
        let dict = load()
        let cutoff = cutoff30(now: now)
        var totalSeconds = 0.0
        var totalSessions = 0
        var last30 = 0
        var last30Seconds = 0.0
        var playedGames = 0
        for stats in dict.values {
            totalSeconds += stats.totalSeconds
            totalSessions += stats.playCount
            if stats.playCount > 0 { playedGames += 1 }
            for record in stats.sessions where record.startedAt >= cutoff {
                last30 += 1
                last30Seconds += max(0, record.seconds)
            }
        }
        return VGPlayTotals(totalSeconds: totalSeconds,
                            totalSessions: totalSessions,
                            last30Count: last30,
                            last30Seconds: last30Seconds,
                            playedGames: playedGames)
    }

    /// 诊断导出用的中文摘要行
    static func summaryLines(now: Date = Date()) -> [String] {
        let totals = totals(now: now)
        if totals.totalSessions == 0 { return ["暂无游玩记录。"] }
        let today = windowAll(on: now)
        let streak = currentStreak(now: now)
        let average = averageSessionSeconds()
        var lines: [String] = []
        lines.append("累计时长：" + formattedDuration(totals.totalSeconds) + "；累计游玩：" + String(totals.totalSessions) + " 次；已开始游戏：" + String(totals.playedGames) + " 个")
        lines.append("近 30 天：" + String(totals.last30Count) + " 次 · " + formattedDuration(totals.last30Seconds))
        lines.append("今日：" + String(today.count) + " 次 · " + formattedDuration(today.seconds) + "；连续游玩：" + String(streak) + " 天；平均每次：" + formattedDuration(average))
        let recent = dailyPoints(days: 14, now: now)
        let active = recent.filter { $0.count > 0 }.count
        let totalSeconds = recent.reduce(0.0) { $0 + $1.seconds }
        lines.append("近 14 天：活跃 " + String(active) + " 天 · 共 " + formattedDuration(totalSeconds) + "（每日明细见 App 统计概览页）")
        return lines
    }

    // MARK: - 中文格式化

    static func formattedDuration(_ seconds: Double) -> String {
        guard seconds.isFinite, seconds > 0 else { return "0 分钟" }
        let totalMinutes = Int(seconds / 60.0)
        if totalMinutes < 1 { return "不足 1 分钟" }
        let hours = totalMinutes / 60
        let minutes = totalMinutes % 60
        if hours > 0 { return String(hours) + " 小时 " + String(minutes) + " 分钟" }
        return String(minutes) + " 分钟"
    }

    static func formattedDateTime(_ timestamp: Double?) -> String {
        guard let timestamp, timestamp > 0 else { return "尚未游玩" }
        return dateTimeFormatter.string(from: Date(timeIntervalSince1970: timestamp))
    }

    /// 精确到秒级的时长（用于诊断摘要，如 "1 小时 2 分 3 秒"）
    static func formattedDurationExact(_ seconds: Double) -> String {
        guard seconds.isFinite, seconds > 0 else { return "0 秒" }
        let total = Int(seconds.rounded())
        let hours = total / 3600
        let minutes = (total % 3600) / 60
        let secs = total % 60
        if hours > 0 { return String(hours) + " 小时 " + String(minutes) + " 分 " + String(secs) + " 秒" }
        if minutes > 0 { return String(minutes) + " 分 " + String(secs) + " 秒" }
        return String(secs) + " 秒"
    }
}
