// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDMark — 1 Hz background telemetry monitor (IOPowerSources, thermalState, RSS, opd-hw-check).

import Foundation

public final class TelemetryMonitor {
    private let queue = DispatchQueue(label: "org.unixnu.opdmark.telemetry", qos: .utility)
    private let lock = NSLock()
    private var timer: DispatchSourceTimer?
    private var samples: [TelemetrySample] = []
    private var startTime: CFAbsoluteTime = 0
    private var currentPhase: String = "init"
    private let opdHwCheckPath: String?

    public init(opdHwCheckPath: String? = SystemProbe.findOpdHwCheck()) {
        self.opdHwCheckPath = opdHwCheckPath
    }

    public func setPhase(_ phase: String) {
        lock.lock()
        currentPhase = phase
        lock.unlock()
    }

    public func start() {
        lock.lock()
        samples.removeAll()
        startTime = CFAbsoluteTimeGetCurrent()
        lock.unlock()

        // Take an immediate initial sample
        collectOneSample()

        let t = DispatchSource.makeTimerSource(queue: queue)
        t.schedule(deadline: .now() + 1.0, repeating: 1.0, leeway: .milliseconds(100))
        t.setEventHandler { [weak self] in
            self?.collectOneSample()
        }
        timer = t
        t.resume()
    }

    public func stop() -> [TelemetrySample] {
        timer?.cancel()
        timer = nil
        // Final snapshot so end-of-run SMMU err & temps are captured accurately
        collectOneSample()
        lock.lock()
        let copy = samples
        lock.unlock()
        return copy
    }

    public func latestSample() -> TelemetrySample? {
        lock.lock()
        let last = samples.last
        lock.unlock()
        return last
    }

    // Battery current measures only part of the load while USB supplies power.
    private static func dischargePower(from battery: [String: Any]) -> Int? {
        guard battery["usbOnline"] as? Int == 0, battery["dischg"] as? Int == 1,
              let current = battery["ibatMa"] as? Int, current < 0,
              let voltage = battery["vbatMv"] as? Int, voltage > 0,
              let power = battery["powerMw"] as? Int, (1..<200_000).contains(power) else { return nil }
        return power
    }

    static func applyHardwareSnapshot(_ obj: [String: Any], to sample: inout TelemetrySample) {
        if let cpu = obj["cpu"] as? [String: Any] {
            sample.cpu_perf_mhz = cpu["perfMhz"] as? Int
            sample.cpu_prime_mhz = cpu["primeMhz"] as? Int
        }
        if let therm = obj["thermal"] as? [String: Any], (therm["validCount"] as? Int ?? 0) > 0 {
            sample.die_temp_c = (therm["maxC"] as? NSNumber)?.doubleValue
        }
        if let gpu = obj["gpu"] as? [String: Any] {
            sample.gpu_mhz = gpu["mhz"] as? Int
            sample.gpu_busy_pct = gpu["busyPct"] as? Int
        }
        if let bat = obj["battery"] as? [String: Any] {
            if bat["usbOnline"] as? Int == 1 || bat["chgSusp"] as? Int == 1 || bat["chgLimitPaused"] as? Int == 1 {
                sample.power_mw = nil
            } else if bat["valid"] as? Int == 1 {
                sample.power_mw = dischargePower(from: bat)
            }
            if bat["valid"] as? Int == 1 {
                sample.battery_pct = bat["socPct"] as? Int ?? sample.battery_pct
                sample.battery_temp_c = (bat["tempC"] as? NSNumber)?.doubleValue
            }
        }
        if let health = obj["health"] as? [String: Any] {
            sample.smmu_err_count = health["smmuErrCount"] as? Int
        }
    }

    private func collectOneSample() {
        lock.lock()
        let elapsed = max(0.0, CFAbsoluteTimeGetCurrent() - startTime)
        let phase = currentPhase
        lock.unlock()

        let mem = SystemProbe.currentProcessMemoryMB()
        let thermal = SystemProbe.thermalStateString()
        let ioBat = SystemProbe.readIOPowerBattery()

        var sample = TelemetrySample(
            t_s: (elapsed * 10.0).rounded() / 10.0,
            phase: phase,
            thermal_state: thermal,
            rss_mb: mem.footprintMB > 0 ? mem.footprintMB : mem.rssMB,
            battery_pct: ioBat.pct,
            power_mw: ioBat.powerMw,
            die_temp_c: nil,
            battery_temp_c: nil,
            cpu_perf_mhz: nil,
            cpu_prime_mhz: nil,
            gpu_mhz: nil,
            gpu_busy_pct: nil,
            smmu_err_count: nil
        )

        if let bin = opdHwCheckPath {
            let res = SystemProbe.runCommand(bin, args: ["--json"], timeoutSeconds: 0.85)
            if !res.timedOut, res.exitCode == 0, let data = res.stdout.data(using: .utf8),
               let obj = try? JSONSerialization.jsonObject(with: data) as? [String: Any] {
                Self.applyHardwareSnapshot(obj, to: &sample)
            }
        }

        lock.lock()
        samples.append(sample)
        lock.unlock()
    }
}
