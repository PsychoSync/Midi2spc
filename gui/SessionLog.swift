import AppKit
import Foundation

// One debugging log per app launch, in ~/Library/Logs/Midi2Spc. Each line is
// "<ISO-8601 time> [<category>] <message>" and is written as it is logged.
final class SessionLog {
    static let shared = SessionLog()

    let fileURL: URL
    private let queue =
        DispatchQueue(label: "com.psychosync.midi2spc.sessionlog")
    private let handle: FileHandle?
    // Used only on queue.
    private let timestamps: ISO8601DateFormatter

    private init() {
        let directory =
            FileManager.default.homeDirectoryForCurrentUser
                .appendingPathComponent(
                    "Library/Logs/Midi2Spc",
                    isDirectory: true
                )
        let stamp = DateFormatter()
        stamp.locale = Locale(identifier: "en_US_POSIX")
        stamp.dateFormat = "yyyyMMdd-HHmmss"
        fileURL = directory.appendingPathComponent(
            "midi2spc-\(stamp.string(from: Date())).log"
        )
        handle = SessionLog.openHandle(at: fileURL)
        timestamps = ISO8601DateFormatter()
        timestamps.formatOptions = [.withInternetDateTime]
        timestamps.timeZone = .current

        let info = Bundle.main.infoDictionary
        let version =
            info?["CFBundleShortVersionString"] as? String ?? "unknown"
        let build = info?["CFBundleVersion"] as? String ?? "unknown"
        log("session", "launch Midi2Spc \(version) (\(build))")
        log(
            "session",
            "macOS \(ProcessInfo.processInfo.operatingSystemVersionString)"
        )
        log("session", "log file \(fileURL.path)")
    }

    func log(_ category: String, _ message: String) {
        let date = Date()
        let line = message
            .components(separatedBy: .newlines)
            .joined(separator: " / ")
        queue.async {
            guard let handle = self.handle else {
                return
            }
            let text =
                "\(self.timestamps.string(from: date)) [\(category)] \(line)\n"
            do {
                try handle.write(contentsOf: Data(text.utf8))
                try handle.synchronize()
            } catch {
                NSLog(
                    "Midi2Spc: unable to write session log: \(error.localizedDescription)"
                )
            }
        }
    }

    func revealInFinder() {
        NSWorkspace.shared.activateFileViewerSelecting([fileURL])
    }

    // Describes a file's size for log lines, e.g. "12345 bytes".
    static func sizeText(atPath path: String) -> String {
        byteCount(atPath: path).map { "\($0) bytes" } ?? "unknown size"
    }

    static func byteCount(atPath path: String) -> Int? {
        guard let attributes =
                try? FileManager.default.attributesOfItem(atPath: path),
              let size = attributes[.size] as? NSNumber else {
            return nil
        }
        return size.intValue
    }

    private static func openHandle(at url: URL) -> FileHandle? {
        do {
            try FileManager.default.createDirectory(
                at: url.deletingLastPathComponent(),
                withIntermediateDirectories: true
            )
            if !FileManager.default.fileExists(atPath: url.path) {
                FileManager.default.createFile(
                    atPath: url.path,
                    contents: nil
                )
            }
            let handle = try FileHandle(forWritingTo: url)
            _ = try handle.seekToEnd()
            return handle
        } catch {
            NSLog(
                "Midi2Spc: unable to open session log: \(error.localizedDescription)"
            )
            return nil
        }
    }
}
