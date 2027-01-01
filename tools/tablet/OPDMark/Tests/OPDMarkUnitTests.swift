// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDMark — Shared-source host unit tests covering scoring, checksums, JSON round-trip,
// comparison diff, hard timeouts, and SKIP non-penalization.

import AppKit
import Foundation

private var failures = 0
private var passed = 0

private func expect(_ cond: Bool, _ msg: String, file: String = #file, line: Int = #line) {
    if cond {
        passed += 1
    } else {
        failures += 1
        fputs("FAIL [\(URL(fileURLWithPath: file).lastPathComponent):\(line)]: \(msg)\n", stderr)
    }
}

private func makeMockSysInfo(model: String = "MacBookPro18,3", isOpd: Bool = false) -> SystemInfo {
    SystemInfo(
        hostname: "test-host",
        model_identifier: model,
        cpu_brand: "Apple M1 Pro",
        os_version: "27.0.1",
        os_build: "26A434",
        arch: "arm64",
        physical_cpu: 8,
        logical_cpu: 8,
        nperflevels: 2,
        perflevel0_cpus: 6,
        perflevel1_cpus: 2,
        perflevel0_name: "Performance",
        perflevel1_name: "Efficiency",
        memory_bytes: 16 * 1024 * 1024 * 1024,
        gpu_name: "Apple M1 Pro",
        gpu_has_unified_memory: true,
        gpu_recommended_max_working_set_bytes: 10 * 1024 * 1024 * 1024,
        gpu_max_threads_per_threadgroup: 1024,
        display_width: 3024,
        display_height: 1964,
        display_scale: 2.0,
        display_max_fps: 120,
        display_color_space: "Display P3",
        display_is_p3: true,
        is_opd2515: isOpd,
        opd_hw_check_path: isOpd ? "/Users/macos/bin/opd-hw-check" : nil
    )
}

@main
struct OPDMarkUnitTestsMain {
    private static func testJSONFiles(_ report: OPDMarkReport, _ comparison: ReportComparison) {
        let fm = FileManager.default
        let root = fm.temporaryDirectory.appendingPathComponent("OPDMark-\(UUID().uuidString)", isDirectory: true)
        do {
            try fm.createDirectory(at: root, withIntermediateDirectories: false)
            defer { try? fm.removeItem(at: root) }
            let current = root.appendingPathComponent("本轮 结果/报告.json")
            let diff = root.appendingPathComponent("对比 结果/批次 1/差异.json")
            try BenchmarkRunner.writeJSON(report, to: current)
            let saved = try Data(contentsOf: current)
            let expected = try BenchmarkRunner.encodeReportJSON(report)
            expect(saved == expected, "Report export preserves JSON formatting")
            let sibling = current.deletingLastPathComponent().appendingPathComponent("差异.json")
            let equivalent = current.deletingLastPathComponent().path + "/./报告.json"
            expect(BenchmarkRunner.reportPathsConflict(inputs: [current.path], outputs: [equivalent]),
                   "A comparison output cannot replace its baseline")
            expect(BenchmarkRunner.reportPathsConflict(inputs: [current.path, diff.path], outputs: [current.path]),
                   "A comparison output cannot replace its current report")
            expect(BenchmarkRunner.reportPathsConflict(inputs: [current.path], outputs: [diff.path, diff.path]),
                   "A report and a comparison need distinct destinations even before creation")
            expect(!BenchmarkRunner.reportPathsConflict(inputs: [current.path, current.path], outputs: [sibling.path]),
                   "Comparing a report with itself may write to a sibling")
            expect(!BenchmarkRunner.reportPathsConflict(inputs: [current.path], outputs: [sibling.path, diff.path]),
                   "Distinct sibling and nested destinations are supported")
            let hard = root.appendingPathComponent("hard.json")
            let soft = root.appendingPathComponent("soft.json")
            let folder = root.appendingPathComponent("alias")
            let broken = root.appendingPathComponent("broken.json")
            try fm.linkItem(at: current, to: hard)
            try fm.createSymbolicLink(at: soft, withDestinationURL: current)
            try fm.createSymbolicLink(at: folder, withDestinationURL: current.deletingLastPathComponent())
            try fm.createSymbolicLink(at: broken, withDestinationURL: sibling)
            for alias in [hard, soft, folder.appendingPathComponent(current.lastPathComponent)] {
                expect(BenchmarkRunner.reportPathsConflict(inputs: [current.path], outputs: [alias.path]),
                       "A file alias cannot replace an input")
                expect(BenchmarkRunner.reportPathsConflict(inputs: [alias.path], outputs: [current.path]),
                       "Reading through an alias protects its destination")
            }
            let nested = sibling.appendingPathComponent("child.json")
            let aliased = folder.appendingPathComponent(sibling.lastPathComponent)
            let similar = sibling.appendingPathExtension("copy")
            expect(BenchmarkRunner.reportPathsConflict(inputs: [], outputs: [sibling.path, aliased.path]),
                   "New outputs cannot coincide through a directory link")
            expect(BenchmarkRunner.reportPathsConflict(inputs: [], outputs: [broken.path, sibling.path]),
                   "A dangling link can create the other output")
            expect(BenchmarkRunner.reportPathsConflict(inputs: [], outputs: [sibling.path, nested.path]),
                   "The first output cannot contain the second")
            expect(BenchmarkRunner.reportPathsConflict(inputs: [], outputs: [nested.path, sibling.path]),
                   "The second output cannot contain the first")
            expect(!BenchmarkRunner.reportPathsConflict(inputs: [soft.path], outputs: [similar.path, sibling.path]),
                   "Overlapping file name prefixes need not denote the same file")
            expect(!fm.fileExists(atPath: sibling.path), "Checking output paths does not create them")
            try BenchmarkRunner.writeJSON(comparison, to: diff)
            let decoded = try JSONDecoder().decode(ReportComparison.self, from: Data(contentsOf: diff))
            expect(decoded == comparison, "Create the comparison directory and preserve all fields")
            do {
                try BenchmarkRunner.writeJSON(comparison, to: current.appendingPathComponent("diff.json"))
                expect(false, "A file cannot be a comparison directory")
            } catch {
                let unchanged = try Data(contentsOf: current)
                expect(unchanged == saved, "A failed comparison export must keep the report intact")
            }
        } catch {
            expect(false, "JSON file export failed: \(error)")
        }
    }

    @MainActor
    private static func testMainMenu() {
        let app = NSResponder()
        let items = OPDMarkMenu.make(for: app).items.flatMap { $0.submenu?.items ?? [] }
        let quit = items.first { $0.action == #selector(NSApplication.terminate(_:)) }
        let close = items.first { $0.action == #selector(NSWindow.performClose(_:)) }
        expect(quit?.keyEquivalent == "q" && quit?.keyEquivalentModifierMask == .command,
               "Command-Q quits the application")
        expect(quit?.target === app, "Quit targets the application")
        expect(close?.keyEquivalent == "w" && close?.keyEquivalentModifierMask == .command,
               "Command-W closes the active window")
        expect(close != nil && close?.target == nil, "Close follows the responder chain")
    }

    @MainActor
    static func main() {
        testMainMenu()
        let home = URL(fileURLWithPath: "/Volumes/Test Disk/测试", isDirectory: true)
        let local = "/Volumes/Test Disk/测试/bin/opd-hw-check"
        let system = "/usr/local/bin/opd-hw-check"
        let fallback = "/opt/opd/bin/opd-hw-check"
        func lookup(_ executables: Set<String>) -> String? {
            SystemProbe.findOpdHwCheck(home: home, isExecutable: executables.contains)
        }
        expect(lookup([local]) == local, "Find the helper in a custom home directory")
        expect(lookup([fallback, system, local]) == local, "Prefer the current user's helper")
        expect(lookup([fallback, system]) == system, "Prefer the system helper over the fallback")
        expect(lookup([fallback]) == fallback, "Use the fallback when it is the only executable")
        expect(lookup([]) == nil, "Skip helper telemetry when no executable is available")

        expect(SystemProbe.reportHelperPath(local, home: home) == "~/bin/opd-hw-check",
               "The report must omit the account directory")
        expect(SystemProbe.reportHelperPath(system, home: home) == system, "Keep system paths in reports")
        expect(SystemProbe.reportHelperPath(fallback, home: home) == fallback, "Keep fallback paths in reports")
        expect(SystemProbe.reportHelperPath(nil, home: home) == nil, "A missing helper stays absent in reports")

        // 1. Scoring formulas & numerical guardrails
        expect(abs(ScoringEngine.scoreHigherIsBetter(measured: 100, reference: 100) - 1000.0) < 0.01, "HigherIsBetter reference should be 1000")
        expect(abs(ScoringEngine.scoreHigherIsBetter(measured: 200, reference: 100) - 2000.0) < 0.01, "HigherIsBetter 2x should be 2000")
        expect(ScoringEngine.scoreHigherIsBetter(measured: -5, reference: 100) == 0.0, "Negative measured -> 0")
        expect(ScoringEngine.scoreHigherIsBetter(measured: .nan, reference: 100) == 0.0, "NaN measured -> 0")
        expect(ScoringEngine.scoreHigherIsBetter(measured: .infinity, reference: 100) == 0.0, "Inf measured -> 0")
        expect(abs(ScoringEngine.scoreLowerIsBetter(measured: 5.0, reference: 10.0) - 2000.0) < 0.01, "LowerIsBetter half latency -> 2000")
        expect(ScoringEngine.scoreLowerIsBetter(measured: 0.0, reference: 10.0) == 0.0, "LowerIsBetter zero -> 0")

        // 2. Geometric mean & thermal stability
        let gm = ScoringEngine.geometricMean([100.0, 400.0])
        expect(abs(gm - 200.0) < 0.01, "Geomean(100,400) == 200")
        let stab = ScoringEngine.computeStabilityPct(samples: [1000, 980, 950, 900, 900, 900])
        expect(abs(stab.peak - 1000.0) < 0.01, "Peak should be 1000")
        expect(abs(stab.steady - 900.0) < 0.01, "Steady tail avg should be 900")
        expect(abs(stab.stabilityPct - 90.0) < 0.01, "Stability should be 90.0%")

        // 3. Deterministic Checksums
        let shaAbc = ScoringEngine.sha256Hex(Data("abc".utf8))
        expect(shaAbc == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "SHA-256('abc') NIST vector")
        expect(ScoringEngine.fnv1a64String("OPD2515") == ScoringEngine.fnv1a64String("OPD2515"), "FNV1a deterministic")
        expect(ScoringEngine.fnv1a64String("OPD2515") != ScoringEngine.fnv1a64String("OPD2516"), "FNV1a distinct")

        // 4. SKIP exclusion rule (optional skipped tests must NEVER lower category or overall score!)
        let sysMac = makeMockSysInfo()
        let baseItems: [BenchmarkItemResult] = [
            BenchmarkItemResult(id: "cpu.single_core", name: "CPU SC", category: .cpu, status: .pass, score: 1000.0, checksum: "aaaa1111", duration_s: 1.0),
            BenchmarkItemResult(id: "network.loopback_stack", name: "Loopback", category: .network, status: .pass, score: 1000.0, duration_s: 1.0),
            BenchmarkItemResult(id: "system.coreaudio_output", name: "Audio", category: .system, status: .pass, score: 1000.0, metrics: ["sleep_assertion_leak": .bool(false)], duration_s: 0.5),
            BenchmarkItemResult(id: "memory.vm_pressure", name: "VM", category: .memory, status: .pass, score: 1000.0, metrics: ["memory_leak_detected": .bool(false)], duration_s: 0.5)
        ]
        let itemsWithSkips = baseItems + [
            BenchmarkItemResult(id: "network.bluetooth_probe", name: "BT", category: .network, status: .skip, score: 0.0, duration_s: 0.01, notes: "TCC skipped"),
            BenchmarkItemResult(id: "network.wireless_rtt", name: "RTT", category: .network, status: .skip, score: 0.0, duration_s: 0.01, notes: "Offline"),
            BenchmarkItemResult(id: "web.webgpu", name: "WebGPU", category: .web, status: .skip, score: 0.0, duration_s: 0.01, notes: "Unsupported")
        ]
        let sumBase = ScoringEngine.summarize(results: baseItems, telemetry: [], systemInfo: sysMac)
        let sumSkip = ScoringEngine.summarize(results: itemsWithSkips, telemetry: [], systemInfo: sysMac)
        expect(abs(sumBase.overall_score - 1000.0) < 0.1, "Base overall should be 1000.0, got \(sumBase.overall_score)")
        expect(abs(sumBase.overall_score - sumSkip.overall_score) < 0.01, "SKIP items must not alter overall score (\(sumBase.overall_score) vs \(sumSkip.overall_score))")
        expect(sumSkip.skip_count == 3, "Skip count should be 3")
        expect(sumSkip.certification.verdict == "CERTIFIED", "Verdict should be CERTIFIED despite SKIPs")

        // 5. HW fallback & SMMU error certification detection
        let fallbackItems = baseItems + [
            BenchmarkItemResult(id: "media.videotoolbox_hevc", name: "HEVC", category: .media, status: .fallback, score: 400.0, duration_s: 2.0, notes: "CPU_FALLBACK")
        ]
        let sumFb = ScoringEngine.summarize(results: fallbackItems, telemetry: [], systemInfo: sysMac)
        expect(!sumFb.certification.hardware_accel_verified, "FALLBACK in media should flip hardware_accel_verified=false")
        expect(sumFb.certification.verdict == "CERTIFIED_WITH_FALLBACK", "Verdict should be CERTIFIED_WITH_FALLBACK")

        let sysOpd = makeMockSysInfo(model: "OPD2515", isOpd: true)
        let goodTel = [
            TelemetrySample(t_s: 0, phase: "cpu", thermal_state: "nominal", rss_mb: 120, battery_pct: 80, power_mw: -6000, die_temp_c: 48.0, battery_temp_c: 32.0, cpu_perf_mhz: 2800, cpu_prime_mhz: 3802, gpu_mhz: 900, gpu_busy_pct: 60, smmu_err_count: 0),
            TelemetrySample(t_s: 1, phase: "gpu", thermal_state: "nominal", rss_mb: 150, battery_pct: 80, power_mw: -8000, die_temp_c: 55.0, battery_temp_c: 33.0, cpu_perf_mhz: 2800, cpu_prime_mhz: 3802, gpu_mhz: 1100, gpu_busy_pct: 95, smmu_err_count: 0)
        ]
        let sumOpdGood = ScoringEngine.summarize(results: baseItems, telemetry: goodTel, systemInfo: sysOpd)
        expect(sumOpdGood.certification.zero_smmu_errors == true, "OPD2515 0 SMMU err certified")
        expect(sumOpdGood.efficiency.avg_power_w == 7.0, "Avg power should be 7.0W")
        expect((sumOpdGood.efficiency.score_per_watt ?? 0) > 100.0, "Score/W should be computed")
        expect((sumOpdGood.efficiency.estimated_light_office_hours ?? 0) > 5.0, "Light office battery hours should be estimated")

        let battery = ["valid": 1, "dischg": 1, "usbOnline": 0, "vbatMv": 4000, "ibatMa": -1500, "powerMw": 6000]
        func measured(_ values: [String: Int], sensors: Int = 1) -> TelemetrySample {
            var sample = goodTel[0]
            sample.die_temp_c = nil
            TelemetryMonitor.applyHardwareSnapshot([
                "battery": values,
                "thermal": ["validCount": sensors, "maxC": sensors > 0 ? 42.5 : 0.0] as [String: Any]
            ], to: &sample)
            return sample
        }
        let unplugged = measured(battery)
        expect(unplugged.power_mw == 6000 && unplugged.die_temp_c == 42.5, "Read battery-only power and temperature")
        let plugged = measured(battery.merging(["usbOnline": 1]) { _, new in new })
        expect(plugged.power_mw == nil, "Do not treat USB-assisted discharge as device consumption")
        expect(measured(["valid": 1, "powerMw": 6000]).power_mw == nil, "An unknown supply cannot establish battery drain")
        expect(measured(["valid": 0]).power_mw == -6000, "An invalid helper reading keeps the system fallback")
        expect(measured(["valid": 0, "usbOnline": 1]).power_mw == nil,
               "USB present must override a stale system discharge reading")
        for flag in ["chgSusp", "chgLimitPaused"] {
            expect(measured(battery.merging([flag: 1]) { _, new in new }).power_mw == nil,
                   "A paused power input cannot establish battery-only operation")
        }
        expect(measured(battery.merging(["chgLimitOn": 1]) { _, new in new }).power_mw == 6000,
               "A configured charge limit does not imply external power")
        expect(measured(battery, sensors: 0).die_temp_c == nil, "A missing thermal sensor must not contribute a zero")
        for (key, value) in [("dischg", 0), ("ibatMa", 0), ("vbatMv", 0), ("powerMw", 0)] {
            let invalid = measured(battery.merging([key: value]) { _, new in new })
            expect(invalid.power_mw == nil, "Inconsistent battery signals: \(key)")
        }
        let mixed = ScoringEngine.computeEfficiency(overallScore: 1200, telemetry: [unplugged, plugged], systemInfo: sysOpd)
        expect(mixed.score_per_watt == nil && mixed.estimated_light_office_hours == nil,
               "Partial battery samples cannot represent a full run")
        func systemPower(_ source: String, _ charging: Bool, _ ma: Int) -> Int? {
            SystemProbe.dischargePower(from: ["Power Source State": source, "Is Charging": charging,
                                              "Voltage": 4000, "Current": ma])
        }
        expect(systemPower("Battery Power", false, -1750) == -7000, "System fallback keeps signed discharge")
        expect(systemPower("AC Power", false, -1750) == nil, "System fallback must exclude external power")
        expect(systemPower("Battery Power", true, 1750) == nil, "Charging is not discharge")
        expect(systemPower("Battery Power", false, 1750) == nil, "A positive signed current is not discharge")
        expect(systemPower("", false, -1750) == nil, "Skip unknown supply state")

        let badTel = [goodTel[0], TelemetrySample(t_s: 1, phase: "gpu", thermal_state: "fair", rss_mb: 150, battery_pct: 80, power_mw: -8000, die_temp_c: 60.0, battery_temp_c: 34.0, cpu_perf_mhz: 2800, cpu_prime_mhz: 3802, gpu_mhz: 1100, gpu_busy_pct: 95, smmu_err_count: 2)]
        let sumOpdBad = ScoringEngine.summarize(results: baseItems, telemetry: badTel, systemInfo: sysOpd)
        expect(sumOpdBad.certification.zero_smmu_errors == false, "SMMU delta > 0 must fail SMMU cert")
        expect(sumOpdBad.certification.verdict == "FAILED", "SMMU errors must mark verdict FAILED")

        // 6. JSON round-trip & CompareReporter diff
        let repBase = OPDMarkReport(
            schema_version: "1.0",
            tool_version: "1.0.0",
            mode: .standard,
            timestamp_iso8601: "2026-12-19T12:00:00Z",
            total_duration_s: 120.5,
            system_info: sysMac,
            summary: sumBase,
            results: baseItems,
            stress: nil,
            telemetry_samples: []
        )
        let curItems: [BenchmarkItemResult] = [
            BenchmarkItemResult(id: "cpu.single_core", name: "CPU SC", category: .cpu, status: .pass, score: 850.0, checksum: "bbbb2222", duration_s: 1.2),
            BenchmarkItemResult(id: "network.loopback_stack", name: "Loopback", category: .network, status: .fallback, score: 600.0, duration_s: 1.2),
            BenchmarkItemResult(id: "system.coreaudio_output", name: "Audio", category: .system, status: .pass, score: 1000.0, metrics: ["sleep_assertion_leak": .bool(false)], duration_s: 0.5),
            BenchmarkItemResult(id: "memory.vm_pressure", name: "VM", category: .memory, status: .pass, score: 900.0, metrics: ["memory_leak_detected": .bool(false)], duration_s: 0.5)
        ]
        let repCur = OPDMarkReport(
            schema_version: "1.0",
            tool_version: "1.0.0",
            mode: .standard,
            timestamp_iso8601: "2026-12-19T12:05:00Z",
            total_duration_s: 135.0,
            system_info: sysOpd,
            summary: ScoringEngine.summarize(results: curItems, telemetry: goodTel, systemInfo: sysOpd),
            results: curItems,
            stress: nil,
            telemetry_samples: goodTel
        )

        do {
            let data = try BenchmarkRunner.encodeReportJSON(repCur)
            let decoded = try BenchmarkRunner.decodeReportJSON(data)
            expect(decoded == repCur, "OPDMarkReport JSON encode/decode round-trip must be exact")
        } catch {
            expect(false, "JSON round-trip threw error: \(error)")
        }

        let comp = ScoringEngine.compare(current: repCur, baseline: repBase)
        testJSONFiles(repCur, comp)
        expect(comp.checksum_mismatches.count == 1, "Bit-exact cpu.single_core checksum mismatch should be flagged")
        expect(comp.regressions.count == 1, "PASS -> FALLBACK regression should be flagged")
        let table = ScoringEngine.formatComparisonTable(comp)
        expect(table.contains("OPD2515") && table.contains("MacBookPro18,3"), "Comparison table should list both models")

        // 7. Hard timeout guard (fast path & timeout path)
        let fast = BenchmarkRunner.executeWithHardTimeout(timeoutSeconds: 1.0, fallback: -1) { 42 }
        expect(!fast.timedOut && fast.value == 42, "Fast task should return value without timeout")

        let tStart = CFAbsoluteTimeGetCurrent()
        let slow = BenchmarkRunner.executeWithHardTimeout(timeoutSeconds: 0.15, fallback: -99) {
            Thread.sleep(forTimeInterval: 1.5)
            return 123
        }
        let tElapsed = CFAbsoluteTimeGetCurrent() - tStart
        expect(slow.timedOut && slow.value == -99 && tElapsed < 0.8, "Slow task must time out cleanly within guard window")

        // 8. Subprocess hard timeout termination
        let cmdT0 = CFAbsoluteTimeGetCurrent()
        let cmdRes = SystemProbe.runCommand("/bin/sleep", args: ["5"], timeoutSeconds: 0.25)
        let cmdDt = CFAbsoluteTimeGetCurrent() - cmdT0
        expect(cmdRes.timedOut && cmdDt < 1.5, "runCommand must terminate runaway subprocess cleanly")

        if failures == 0 {
            print("PASS: OPDMarkUnitTests (\(passed) assertions passed, 0 failed)")
            exit(0)
        } else {
            fputs("FAILED: OPDMarkUnitTests (\(passed) passed, \(failures) failed)\n", stderr)
            exit(1)
        }
    }
}
