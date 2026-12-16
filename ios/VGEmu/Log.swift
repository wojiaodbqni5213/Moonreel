// VGEmu iOS — 轻量日志（写到 Documents/vgemu.log，方便真机闪退排查）
import Foundation

enum VGLog {
    private static let lock = NSLock()
    private static let url: URL = {
        let docs = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
        return docs.appendingPathComponent("vgemu.log")
    }()

    static func write(_ msg: String) {
        lock.lock()
        defer { lock.unlock() }
        let line = String(format: "%.3f ", Date().timeIntervalSince1970) + msg + "\n"
        guard let data = line.data(using: .utf8) else { return }
        if let h = try? FileHandle(forWritingTo: url) {
            h.seekToEndOfFile()
            h.write(data)
            try? h.close()
        } else {
            try? data.write(to: url)
        }
    }
}
