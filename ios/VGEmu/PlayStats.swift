// VGEmu iOS — 本地游玩统计（累计时长 / 次数 / 近 30 天 / 14 天趋势）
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
        }
    }

    static func all() -> [String: VGGameStats] { load() }

    static func stats(for root: String) -> VGGameStats { load()[root] ?? VGGameStats() }

    static func hasPlayed(_ root: String) -> Bool { stats(for: root).playCount > 0 }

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
        VGLog.write("stats.migrate legacyRoot=\(lastRoot) lastAt=\(lastAt)")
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
        VGLog.write("stats.remove root=\(root)")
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
}
