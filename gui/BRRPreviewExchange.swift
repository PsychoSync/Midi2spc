import AppKit
import Foundation

/// Sends tracks and drum pieces to BRRPreview for editing, and applies the edited samples BRRPreview sends back.
///
/// The exchange folder is described in BRRPreview's `SampleExchange` (BRRCore): `manifest.json` lists the
/// samples; BRRPreview writes `results/<id>.brr` and `result.json`, then opens `midi2spc://brrpreview-result`.
private struct ExchangeManifest: Encodable {
    static let format = "midi2spc-samples"
    static let version = 1

    struct Item: Encodable {
        let id: String
        let kind: String
        let index: Int
        let name: String
        let file: String
        let source: String
        let sampleRate: Double
        let rootKey: Int?
        let loopStart: Int?
    }

    let format = ExchangeManifest.format
    let version = ExchangeManifest.version
    let song: String
    /// Identifies this export. BRRPreview returns results with it, so they reach the window that sent them.
    let exchangeID: String
    let samples: [Item]
}

/// Notifications shared with BRRPreview (its `SampleExchange` in BRRCore).
private enum ExchangeNotification {
    /// Posted by BRRPreview when an edited sample is sent back.
    static let result = Notification.Name("com.psychosync.brrpreview.sendResult")
    /// Posted here after a result is applied, so BRRPreview can show that Midi2spc took it.
    static let applied = Notification.Name("com.psychosync.midi2spc.applied")
}

/// Routes BRRPreview results to the window that exported the samples. Each export is registered to the
/// window that sent it, so a result changes that window's track or drum and no other.
@MainActor
private enum BRRPreviewResultRouter {
    private final class Owner {
        weak var appState: AppState?
        /// Root key of each row by row id, used to give the returned sample the pitch of the original.
        let rootKeys: [String: Int]
        let names: [String: String]
        init(_ appState: AppState, rootKeys: [String: Int], names: [String: String]) {
            self.appState = appState
            self.rootKeys = rootKeys
            self.names = names
        }
    }

    private static var owners: [String: Owner] = [:]
    private static var observing = false

    static func register(exchangeID: String, owner: AppState, rootKeys: [String: Int], names: [String: String]) {
        owners[exchangeID] = Owner(owner, rootKeys: rootKeys, names: names)
        guard !observing else { return }
        observing = true
        DistributedNotificationCenter.default().addObserver(
            forName: ExchangeNotification.result, object: nil, queue: .main
        ) { note in
            MainActor.assumeIsolated {
                guard let exchangeID = note.userInfo?["exchangeID"] as? String,
                      let owner = owners[exchangeID],
                      let appState = owner.appState
                else { return }
                appState.applyBRRPreviewResult(note.userInfo, rootKeys: owner.rootKeys, names: owner.names)
            }
        }
    }
}

/// One row from the track list or the drum list that is going to BRRPreview.
private struct ExchangeRow {
    let id: String
    let kind: String
    let index: Int
    let name: String
    let sampleName: String
    let assignedSamplePath: String
    let hasSoundFontSample: Bool
    let rowKey: String
}

/// Peaks of assigned samples, keyed by file and modification time, so a re-sent sample redraws.
private enum SampleWaveformCache {
    static var peaks: [String: [NSNumber]] = [:]
}

extension AppState {
    /// Sends the given tracks to BRRPreview. Tracks without a sample are reported and skipped.
    func sendTracksToBRRPreview(_ trackIndices: [Int]) {
        guard let analysis else { return }
        let rows: [ExchangeRow] = analysis.tracks
            .filter { trackIndices.contains(Int($0.trackIndex)) }
            .map {
                let index = Int($0.trackIndex)
                let instrument = $0.gmInstrumentName.isEmpty ? "" : " \($0.gmInstrumentName)"
                let label = $0.name.isEmpty ? "Track \(index)" : $0.name
                return ExchangeRow(
                    id: "track-\(index)",
                    kind: "track",
                    index: index,
                    name: "Track \(index) \(label)\(instrument)",
                    sampleName: exchangeSampleName(path: $0.assignedSamplePath,
                        fallback: $0.soundFontPresetName.isEmpty ? $0.gmInstrumentName : $0.soundFontPresetName),
                    assignedSamplePath: $0.assignedSamplePath,
                    hasSoundFontSample: $0.soundFontSampleCount > 0,
                    rowKey: "track:\(index)"
                )
            }
        sendRowsToBRRPreview(rows)
    }

    /// Sends the given drum pieces to BRRPreview, identified by MIDI note number.
    func sendDrumsToBRRPreview(_ notes: [Int]) {
        guard let analysis else { return }
        let rows: [ExchangeRow] = analysis.drumKit
            .filter { notes.contains(Int($0.noteNumber)) }
            .map {
                let note = Int($0.noteNumber)
                return ExchangeRow(
                    id: "drum-\(note)",
                    kind: "drum",
                    index: note,
                    name: "Drum \(note) \($0.name)",
                    sampleName: exchangeSampleName(path: $0.assignedSamplePath,
                        fallback: $0.soundFontPresetName.isEmpty ? $0.name : $0.soundFontPresetName),
                    assignedSamplePath: $0.assignedSamplePath,
                    hasSoundFontSample: $0.soundFontSampleCount > 0,
                    rowKey: "drum:\(note)"
                )
            }
        sendRowsToBRRPreview(rows)
    }

    /// Writes an exchange folder for the rows and opens it in BRRPreview.
    private func sendRowsToBRRPreview(_ rows: [ExchangeRow]) {
        guard let analysis, !rows.isEmpty else {
            alertMessage = "Select a track or drum piece with a sample to edit in BRRPreview."
            return
        }
        let song = URL(fileURLWithPath: analysis.sourcePath).deletingPathExtension().lastPathComponent
        let exchangeID = UUID().uuidString
        do {
            let folder = try makeExchangeFolder(song: song)
            let samplesFolder = folder.appendingPathComponent("samples", isDirectory: true)
            try FileManager.default.createDirectory(at: samplesFolder, withIntermediateDirectories: true)

            var items: [ExchangeManifest.Item] = []
            var skipped: [String] = []
            for row in rows {
                if let item = try exportRow(row, into: samplesFolder, analysis: analysis) {
                    items.append(item)
                } else {
                    skipped.append(row.name)
                }
            }
            guard !items.isEmpty else {
                alertMessage = "None of the selected rows has a sample to edit."
                return
            }

            let encoder = JSONEncoder()
            encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
            try encoder.encode(ExchangeManifest(song: song, exchangeID: exchangeID, samples: items))
                .write(to: folder.appendingPathComponent("manifest.json"), options: .atomic)
            let rootKeys = items.reduce(into: [String: Int]()) { keys, item in
                if let rootKey = item.rootKey { keys[item.id] = rootKey }
            }
            let names = Dictionary(uniqueKeysWithValues: rows.map { ($0.id, $0.sampleName) })
            BRRPreviewResultRouter.register(exchangeID: exchangeID, owner: self, rootKeys: rootKeys, names: names)

            // The first sample is the top of the list; BRRPreview opens it in the editor and comes forward.
            var components = URLComponents()
            components.scheme = "brrpreview"
            components.host = "import"
            components.queryItems = [URLQueryItem(name: "folder", value: folder.path)]
            guard let url = components.url else { return }
            let configuration = NSWorkspace.OpenConfiguration()
            configuration.activates = true
            NSWorkspace.shared.open(url, configuration: configuration) { [weak self] _, error in
                Task { @MainActor in
                    guard let error else { return }
                    self?.alertMessage = "Couldn't open BRRPreview (\(error.localizedDescription)). The samples are in \(folder.path)."
                }
            }
            if !skipped.isEmpty {
                alertMessage = "Skipped rows with no sample: \(skipped.joined(separator: ", "))."
            }
        } catch {
            alertMessage = "Couldn't send samples to BRRPreview: \(error.localizedDescription)"
        }
    }

    /// Writes one row's sample into the exchange. Returns nil when the row has no sample to give.
    private func exportRow(
        _ row: ExchangeRow,
        into samplesFolder: URL,
        analysis: Midi2SpcAnalysis
    ) throws -> ExchangeManifest.Item? {
        let base = fileSafeName(row.name)
        // Procedural samples are synthesized, not files, so there is nothing to send.
        if row.assignedSamplePath.hasPrefix("procedural:") {
            return nil
        }
        if !row.assignedSamplePath.isEmpty,
           !row.assignedSamplePath.hasPrefix("soundfont:") {
            let source = assignedSampleURL(row.assignedSamplePath)
            let ext = source.pathExtension.isEmpty ? "brr" : source.pathExtension.lowercased()
            let destination = samplesFolder.appendingPathComponent("\(base).\(ext)")
            try FileManager.default.copyItem(at: source, to: destination)
            // The root key comes from the BRR itself, the same way the compiler reads it.
            var rootKey: Int?
            if ext == "brr" {
                var failure: NSError?
                let pitch = Midi2SpcBridge.brrRootPitch(forPath: source.path, error: &failure)
                if let failure { throw failure }
                rootKey = pitch
            }
            return ExchangeManifest.Item(
                id: row.id, kind: row.kind, index: row.index, name: row.name,
                file: "samples/\(destination.lastPathComponent)",
                source: ext == "brr" ? "brr" : "wav",
                sampleRate: ext == "brr" ? 32_000 : 0,
                rootKey: rootKey, loopStart: nil
            )
        }
        guard row.hasSoundFontSample else { return nil }
        let destination = samplesFolder.appendingPathComponent("\(base).wav")
        let exported: Midi2SpcExchangeSample? = try Midi2SpcBridge.writeSoundFontSample(
            forRowKey: row.rowKey, analysis: analysis, toWAVPath: destination.path
        )
        guard let exported else { return nil }
        return ExchangeManifest.Item(
            id: row.id, kind: row.kind, index: row.index, name: row.name,
            file: "samples/\(destination.lastPathComponent)",
            source: "soundfont",
            sampleRate: Double(exported.sampleRate),
            rootKey: exported.rootKey,
            loopStart: exported.loopStart >= 0 ? exported.loopStart : nil
        )
    }

    /// Applies a sample BRRPreview sent back to the track or drum it came from, replacing its sample, then
    /// tells BRRPreview it was applied.
    fileprivate func applyBRRPreviewResult(_ userInfo: [AnyHashable: Any]?, rootKeys: [String: Int], names: [String: String]) {
        guard let exchangeID = userInfo?["exchangeID"] as? String,
              let id = userInfo?["id"] as? String,
              let kind = userInfo?["kind"] as? String,
              let index = (userInfo?["index"] as? NSNumber)?.intValue,
              let file = userInfo?["file"] as? String,
              FileManager.default.fileExists(atPath: file)
        else {
            alertMessage = "BRRPreview sent a sample that Midi2spc couldn't read."
            return
        }
        guard let rootKey = rootKeys[id] else {
            alertMessage = "Midi2spc no longer has the row that \(id) came from, so the sample wasn't applied."
            return
        }
        let stored: String
        do {
            var failure: NSError?
            _ = Midi2SpcBridge.brrRootPitch(forPath: file, error: &failure)
            if let failure { throw failure }
            stored = try storeEditedSample(file, name: names[id] ?? id, rootKey: rootKey)
        } catch {
            alertMessage = "Couldn't keep the edited sample: \(error.localizedDescription)"
            return
        }
        switch kind {
        case "track":
            selectSample(stored, forTrack: index)
        case "drum":
            selectDrumSample(stored, note: index)
        default:
            return
        }
        objectWillChange.send()
        DistributedNotificationCenter.default().postNotificationName(
            ExchangeNotification.applied,
            object: nil,
            userInfo: ["exchangeID": exchangeID, "id": id],
            deliverImmediately: true
        )
    }

    /// Copies a sample BRRPreview sent back into Midi2spc's own folder. The root key is in the name so the
    /// compiler plays the sample at the pitch of the sample it replaces, and the copy outlives BRRPreview's
    /// exchange folder. A new name per send keeps the compiler from reusing a stale copy.
    private func storeEditedSample(_ source: String, name: String, rootKey: Int) throws -> String {
        let support = try FileManager.default.url(
            for: .applicationSupportDirectory, in: .userDomainMask, appropriateFor: nil, create: true
        )
        let folder = support
            .appendingPathComponent("Midi2Spc", isDirectory: true)
            .appendingPathComponent("Edited Samples", isDirectory: true)
        try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        let destination = folder.appendingPathComponent("\(fileSafeName(name))-mod-\(UUID().uuidString)-root\(rootKey).brr")
        try FileManager.default.copyItem(at: URL(fileURLWithPath: source), to: destination)
        return destination.path
    }

    private func exchangeSampleName(path: String, fallback: String) -> String {
        guard !path.isEmpty else { return fallback.isEmpty ? "Sample" : fallback }
        let stem = URL(fileURLWithPath: path).deletingPathExtension().lastPathComponent
        if let marker = stem.range(of: "-mod-") {
            return String(stem[..<marker.lowerBound])
        }
        return path.hasPrefix("/") ? (fallback.isEmpty ? "Sample" : fallback) : stem
    }

    /// The waveform a row shows: its assigned sample when it has one, otherwise its SoundFont zone.
    func rowWaveform(assignedSamplePath: String, fallback: [NSNumber]) -> [NSNumber] {
        // SoundFont samples have no file; their waveform comes from the compiled row.
        guard !assignedSamplePath.isEmpty, !assignedSamplePath.hasPrefix("soundfont:") else { return fallback }
        let url = assignedSampleURL(assignedSamplePath)
        let modified = (try? url.resourceValues(forKeys: [.contentModificationDateKey]))?
            .contentModificationDate?.timeIntervalSince1970 ?? 0
        let key = "\(url.path)|\(modified)"
        if let cached = SampleWaveformCache.peaks[key] { return cached }
        guard let peaks = Midi2SpcBridge.waveformPeaks(forSamplePath: url.path, count: 240) else {
            return fallback
        }
        SampleWaveformCache.peaks[key] = peaks
        return peaks
    }

    private func makeExchangeFolder(song: String) throws -> URL {
        let support = try FileManager.default.url(
            for: .applicationSupportDirectory, in: .userDomainMask, appropriateFor: nil, create: true
        )
        let stamp = Date().formatted(.iso8601.year().month().day().time(includingFractionalSeconds: false))
            .replacingOccurrences(of: ":", with: "-")
        let folder = support
            .appendingPathComponent("Midi2Spc", isDirectory: true)
            .appendingPathComponent("BRRPreview", isDirectory: true)
            .appendingPathComponent("\(fileSafeName(song))-\(stamp)", isDirectory: true)
        try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        return folder
    }

    /// Bundled samples are stored relative to the app's BRR pack; other assignments are absolute paths.
    private func assignedSampleURL(_ path: String) -> URL {
        if path.hasPrefix("/") { return URL(fileURLWithPath: path) }
        let pack = Bundle.main.resourceURL?.appendingPathComponent("BRR_samples_pack", isDirectory: true)
        return (pack ?? URL(fileURLWithPath: "/")).appendingPathComponent(path)
    }

    private func fileSafeName(_ name: String) -> String {
        let unsafe = CharacterSet(charactersIn: "/:\\")
        let cleaned = name.components(separatedBy: unsafe).joined(separator: "_")
            .trimmingCharacters(in: .whitespacesAndNewlines)
        return cleaned.isEmpty ? "sample" : cleaned
    }
}
