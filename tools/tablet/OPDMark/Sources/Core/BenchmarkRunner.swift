// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDMark — Master benchmark orchestrator, hard-timeout guard, Metal shader loader & temp lifecycle.

import Foundation
import Metal
import Combine

public struct RunConfiguration {
    public var mode: BenchmarkMode = .standard
    public var netTarget: String? = nil
    public var onlyCategories: Set<BenchmarkCategory>? = nil
    public var useStageWindow: Bool = true
    public var stressWindowDurationSec: Double = 5.0
    public var stressWindowsPerTrack: Int = 10

    public init() {}
}

public final class BenchmarkRunner: ObservableObject {
    @Published public var isRunning: Bool = false
    @Published public var progressFraction: Double = 0.0
    @Published public var currentStatusText: String = "Ready"
    @Published public var liveResults: [BenchmarkItemResult] = []
    @Published public var latestTelemetry: TelemetrySample? = nil
    @Published public var report: OPDMarkReport? = nil
    @Published public var systemInfo: SystemInfo

    private var telemetryPollTimer: Timer?

    public init() {
        self.systemInfo = SystemProbe.collectSystemInfo()
    }

    /// Utility for bounded synchronous operations with a hard timeout (unit-testable).
    public static func executeWithHardTimeout<T>(
        timeoutSeconds: Double,
        fallback: T,
        work: @escaping () -> T
    ) -> (value: T, timedOut: Bool) {
        let sem = DispatchSemaphore(value: 0)
        let lock = NSLock()
        var result: T? = nil
        DispatchQueue.global(qos: .userInitiated).async {
            let v = work()
            lock.lock()
            result = v
            lock.unlock()
            sem.signal()
        }
        let waitRes = sem.wait(timeout: .now() + timeoutSeconds)
        lock.lock()
        let finalVal = result
        lock.unlock()
        if waitRes == .timedOut || finalVal == nil {
            return (fallback, true)
        }
        return (finalVal!, false)
    }

    public static func loadMetalLibrary(device: MTLDevice) -> MTLLibrary? {
        if let libURL = Bundle.main.url(forResource: "OPDMarkShaders", withExtension: "metallib"),
           let lib = try? device.makeLibrary(URL: libURL) {
            return lib
        }
        if let resURL = Bundle.main.resourceURL {
            let libURL = resURL.appendingPathComponent("OPDMarkShaders.metallib")
            if let lib = try? device.makeLibrary(URL: libURL) {
                return lib
            }
            let srcURL = resURL.appendingPathComponent("OPDMarkShaders.metal")
            if let src = try? String(contentsOf: srcURL, encoding: .utf8),
               let lib = try? device.makeLibrary(source: src, options: nil) {
                return lib
            }
        }
        return device.makeDefaultLibrary()
    }

    public func runAsync(
        config: RunConfiguration,
        logHandler: ((String) -> Void)? = nil,
        completion: @escaping (OPDMarkReport) -> Void
    ) {
        DispatchQueue.main.async {
            self.isRunning = true
            self.progressFraction = 0.0
            self.currentStatusText = "Initializing hardware probes..."
            self.liveResults = []
            self.report = nil
        }

        DispatchQueue.global(qos: .userInitiated).async {
            let finalReport = self.runBlocking(config: config, logHandler: logHandler)
            DispatchQueue.main.async {
                self.report = finalReport
                self.isRunning = false
                self.progressFraction = 1.0
                self.currentStatusText = "Completed — Score \(String(format: "%.1f", finalReport.summary.overall_score)) (\(finalReport.summary.certification.grade))"
                completion(finalReport)
            }
        }
    }

    public func runBlocking(
        config: RunConfiguration,
        logHandler: ((String) -> Void)? = nil
    ) -> OPDMarkReport {
        let runStart = CFAbsoluteTimeGetCurrent()
        let opdHwCheck = SystemProbe.findOpdHwCheck()
        let sysInfo = SystemProbe.collectSystemInfo(opdHwCheck: opdHwCheck)
        DispatchQueue.main.async { self.systemInfo = sysInfo }

        let tempDir = FileManager.default.temporaryDirectory.appendingPathComponent("OPDMark-\(getpid())-\(UUID().uuidString.prefix(6))")
        try? FileManager.default.createDirectory(at: tempDir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: tempDir) }

        let device = MTLCreateSystemDefaultDevice()
        let library = device.flatMap { Self.loadMetalLibrary(device: $0) }
        let stage: BenchmarkStageWindow? = (config.useStageWindow && BenchmarkStageWindow.isWindowServerAvailable())
            ? BenchmarkStageWindow()
            : nil
        defer { stage?.close() }

        let telemetry = TelemetryMonitor(opdHwCheckPath: opdHwCheck)
        telemetry.start()

        let activeCats: [BenchmarkCategory] = BenchmarkCategory.scoredCategories.filter { cat in
            if let only = config.onlyCategories { return only.contains(cat) }
            return true
        }
        let totalSteps = activeCats.count + (config.mode == .stress ? 1 : 0)
        var stepDone = 0
        var allResults: [BenchmarkItemResult] = []

        func publishProgress(_ msg: String) {
            logHandler?(msg)
            let frac = totalSteps > 0 ? min(0.99, Double(stepDone) / Double(totalSteps)) : 0.0
            let tel = telemetry.latestSample()
            DispatchQueue.main.async {
                self.currentStatusText = msg
                self.progressFraction = frac
                self.latestTelemetry = tel
            }
        }

        func appendItems(_ items: [BenchmarkItemResult]) {
            allResults.append(contentsOf: items)
            for item in items {
                let stPad = ScoringEngine.padRight(item.status.rawValue, to: 8)
                let idPad = ScoringEngine.padRight(item.id, to: 30)
                let scPad = ScoringEngine.padLeft(String(format: "%.1f", item.score), to: 7)
                let durPad = String(format: "%.2fs", item.duration_s)
                logHandler?("  [\(stPad)] \(idPad) score=\(scPad)  (\(durPad))  \(item.notes)")
            }
            let snapshot = allResults
            DispatchQueue.main.async {
                self.liveResults = snapshot
            }
        }

        for cat in activeCats {
            telemetry.setPhase(cat.rawValue)
            publishProgress("[\(stepDone + 1)/\(totalSteps)] Running \(cat.displayName)...")

            let items: [BenchmarkItemResult]
            switch cat {
            case .cpu:
                items = CPUModule.run(systemInfo: sysInfo)
            case .compute:
                items = ComputeModule.run(tempDir: tempDir)
            case .memory:
                items = MemoryModule.run(device: device, library: library, systemInfo: sysInfo)
            case .gpu:
                items = GPUModule.run(device: device, library: library)
            case .web:
                items = WebModule.run(stageHost: stage, resourceBundle: Bundle.main)
            case .display:
                items = DisplayModule.run(device: device, library: library, stageHost: stage, systemInfo: sysInfo)
            case .media:
                items = MediaModule.run()
            case .aiVision:
                items = AIVisionModule.run(device: device)
            case .network:
                items = NetworkModule.run(netTarget: config.netTarget)
            case .system:
                items = SystemModule.run(tempDir: tempDir, telemetry: telemetry, systemInfo: sysInfo)
            case .stress:
                items = []
            }
            appendItems(items)
            stepDone += 1
        }

        var stressSummary: StressSummary? = nil
        if config.mode == .stress {
            publishProgress("[\(stepDone + 1)/\(totalSteps)] Running Sustained Thermal Stress Loops...")
            let (stressItems, summary) = StressModule.run(
                device: device,
                library: library,
                systemInfo: sysInfo,
                telemetry: telemetry,
                windowDurationSec: config.stressWindowDurationSec,
                windowsPerTrack: config.stressWindowsPerTrack,
                progress: { msg in publishProgress(msg) }
            )
            appendItems(stressItems)
            stressSummary = summary
            stepDone += 1
        }

        let telemetrySamples = telemetry.stop()
        let totalDuration = max(0.001, CFAbsoluteTimeGetCurrent() - runStart)
        let summary = ScoringEngine.summarize(results: allResults, telemetry: telemetrySamples, systemInfo: sysInfo)

        let iso = ISO8601DateFormatter()
        iso.formatOptions = [.withInternetDateTime, .withFractionalSeconds]

        return OPDMarkReport(
            schema_version: "1.0",
            tool_version: "1.0.0",
            mode: config.mode,
            timestamp_iso8601: iso.string(from: Date()),
            total_duration_s: (totalDuration * 100.0).rounded() / 100.0,
            system_info: sysInfo,
            summary: summary,
            results: allResults,
            stress: stressSummary,
            telemetry_samples: telemetrySamples
        )
    }

    public static func encodeReportJSON(_ report: OPDMarkReport) throws -> Data {
        return try encodeJSON(report)
    }

    private static func encodeJSON<T: Encodable>(_ value: T) throws -> Data {
        let enc = JSONEncoder()
        enc.outputFormatting = [.prettyPrinted, .sortedKeys]
        return try enc.encode(value)
    }

    // The two comparison inputs may coincide. Each output must name a separate file.
    static func reportPathsConflict(inputs: [String], outputs: [String]) -> Bool {
        if outputs.isEmpty { return false }
        let sources = inputs.compactMap(reportURL)
        guard sources.count == inputs.count else { return true }
        var targets: [URL] = []
        for path in outputs {
            guard let target = reportURL(path) else { return true }
            if sources.contains(where: { sameReportFile($0, target) }) { return true }
            for other in targets {
                // One output cannot be the directory containing another output.
                var a = target, b = other
                let depth = a.pathComponents.count - b.pathComponents.count
                for _ in 0..<max(0, depth) { a.deleteLastPathComponent() }
                for _ in 0..<max(0, -depth) { b.deleteLastPathComponent() }
                if sameReportFile(a, b) { return true }
            }
            targets.append(target)
        }
        return false
    }

    private static func reportURL(_ path: String) -> URL? {
        // Match the writer's URL construction. Resolve the existing prefix before adding new directories.
        var prefix = URL(fileURLWithPath: path).path as NSString
        var missing: [String] = []
        while prefix.length > 1 && !FileManager.default.fileExists(atPath: prefix as String) {
            // A dangling link can create a destination shared by another report.
            if (try? FileManager.default.destinationOfSymbolicLink(atPath: prefix as String)) != nil { return nil }
            missing.append(prefix.lastPathComponent)
            prefix = prefix.deletingLastPathComponent as NSString
        }
        var url = URL(fileURLWithPath: prefix as String).resolvingSymlinksInPath()
        for part in missing.reversed() { url.appendPathComponent(part) }
        return url.standardizedFileURL
    }

    private static func sameReportFile(_ lhs: URL, _ rhs: URL) -> Bool {
        if lhs.path == rhs.path { return true }
        if let a = try? lhs.resourceValues(forKeys: [.fileResourceIdentifierKey]).fileResourceIdentifier,
           let b = try? rhs.resourceValues(forKeys: [.fileResourceIdentifierKey]).fileResourceIdentifier {
            return a.isEqual(b)
        }
        // A new output and its parent directory may not exist yet.
        guard lhs.path.caseInsensitiveCompare(rhs.path) == .orderedSame else { return false }
        var dir = lhs.deletingLastPathComponent()
        while dir.path != "/" && !FileManager.default.fileExists(atPath: dir.path) {
            dir.deleteLastPathComponent()
        }
        return (try? dir.resourceValues(forKeys: [.volumeSupportsCaseSensitiveNamesKey]).volumeSupportsCaseSensitiveNames) == false
    }

    static func writeJSON<T: Encodable>(_ value: T, to url: URL) throws {
        let data = try encodeJSON(value)
        try FileManager.default.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
        try data.write(to: url)
    }

    public static func decodeReportJSON(_ data: Data) throws -> OPDMarkReport {
        return try JSONDecoder().decode(OPDMarkReport.self, from: data)
    }
}
