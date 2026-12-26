// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-only check of brightness and automatic brightness on the tablet (or any Mac): what macOS holds as the built-in
// display's brightness, the ambient light sensor services corebrightnessd can use, and the backlight level the panel shows.
//
//   swift opd-brightness-check.swift              one reading
//   swift opd-brightness-check.swift --watch 30   one line a second for 30 s
//   swift opd-brightness-check.swift --log        also corebrightnessd's ALS lines of the last 2 minutes
//
// It changes nothing: DisplayServices is only asked, the I/O Registry only read, `log show` only reads the log.
import CoreGraphics
import Foundation
import IOKit

typealias GetBrightness = @convention(c) (UInt32, UnsafeMutablePointer<Float>) -> Int32
typealias DisplayQuery = @convention(c) (UInt32) -> Bool
typealias DisplayFlag = @convention(c) (UInt32, UnsafeMutablePointer<Bool>) -> Int32

let displayServices = dlopen("/System/Library/PrivateFrameworks/DisplayServices.framework/DisplayServices", RTLD_NOW)

func symbol<T>(_ name: String, as _: T.Type) -> T? {
    guard let displayServices, let sym = dlsym(displayServices, name) else { return nil }
    return unsafeBitCast(sym, to: T.self)
}

func builtinDisplay() -> CGDirectDisplayID {
    var ids = [CGDirectDisplayID](repeating: 0, count: 8)
    var count: UInt32 = 0
    guard CGGetOnlineDisplayList(UInt32(ids.count), &ids, &count) == .success else { return CGMainDisplayID() }
    return ids.prefix(Int(count)).first { CGDisplayIsBuiltin($0) != 0 } ?? CGMainDisplayID()
}

func properties(_ entry: io_registry_entry_t) -> [String: Any] {
    var props: Unmanaged<CFMutableDictionary>?
    guard IORegistryEntryCreateCFProperties(entry, &props, kCFAllocatorDefault, 0) == KERN_SUCCESS,
          let dict = props?.takeRetainedValue() as? [String: Any] else { return [:] }
    return dict
}

func services(_ cls: String) -> [(name: String, props: [String: Any])] {
    var iter: io_iterator_t = 0
    guard IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching(cls), &iter) == KERN_SUCCESS else { return [] }
    defer { IOObjectRelease(iter) }
    var out: [(String, [String: Any])] = []
    while case let entry = IOIteratorNext(iter), entry != 0 {
        var name = [CChar](repeating: 0, count: 128)
        IORegistryEntryGetName(entry, &name)
        out.append((String(cString: name), properties(entry)))
        IOObjectRelease(entry)
    }
    return out
}

// corebrightnessd takes (0xff00, 4) or (0x20, 0x41) as an ambient light sensor.
func isLightSensor(_ props: [String: Any]) -> Bool {
    let pairs = props["DeviceUsagePairs"] as? [[String: Any]] ?? []
    return pairs.contains { pair in
        let page = (pair["DeviceUsagePage"] as? NSNumber)?.intValue
        let usage = (pair["DeviceUsage"] as? NSNumber)?.intValue
        return (page == 0xff00 && usage == 4) || (page == 0x20 && usage == 0x41)
    }
}

func num(_ props: [String: Any], _ key: String) -> String {
    (props[key] as? NSNumber).map { "\($0)" } ?? "-"
}

func displayLine() -> String {
    let display = builtinDisplay()
    var level: Float = -1
    let got = symbol("DisplayServicesGetBrightness", as: GetBrightness.self).map { $0(display, &level) } ?? -1
    let alc = symbol("DisplayServicesHasAmbientLightCompensation", as: DisplayQuery.self).map { $0(display) ? "yes" : "no" } ?? "n/a"
    var enabled = false
    let alcOn = symbol("DisplayServicesAmbientLightCompensationEnabled", as: DisplayFlag.self)
        .map { $0(display, &enabled) == 0 ? (enabled ? "on" : "off") : "error" } ?? "n/a"
    let brightness = got == 0 ? String(format: "%.4f", level) : "error \(got)"
    return "macOS brightness=\(brightness) ambientLightSensor=\(alc) autoBrightness=\(alcOn) (display \(display))"
}

func sensorLines() -> [String] {
    let found = services("IOHIDEventService").filter { isLightSensor($0.props) }
    if found.isEmpty { return ["ALS: no light sensor service: System Settings shows no automatic brightness"] }
    return found.map { s in
        let p = s.props
        return "ALS \"\(s.name)\" builtIn=\((p["Built-In"] as? Bool) == true ? "yes" : "no") product=\(p["Product"] as? String ?? "-") " +
            "ReportInterval=\(num(p, "ReportInterval"))us lux=\(num(p, "CurrentLux")) sensorMilliLux=\(num(p, "SensorMilliLux")) " +
            "panel=\(num(p, "PanelPercent"))%"
    }
}

func backlightLines() -> [String] {
    services("AppleARMBacklight").map { s in
        let params = s.props["IODisplayParameters"] as? [String: Any] ?? [:]
        func field(_ key: String) -> String {
            let d = params[key] as? [String: Any] ?? [:]
            return "\(num(d, "value"))/\(num(d, "max"))"
        }
        return "backlight \"\(s.name)\" brightness=\(field("brightness")) rawBrightness=\(field("rawBrightness")) " +
            "milliNits=\(field("BrightnessMilliNits"))"
    }
}

func corebrightnessLog() {
    let task = Process()
    task.executableURL = URL(fileURLWithPath: "/usr/bin/log")
    task.arguments = ["show", "--last", "2m", "--style", "compact", "--predicate", "process == \"corebrightnessd\""]
    let pipe = Pipe()
    task.standardOutput = pipe
    guard (try? task.run()) != nil else { print("log show failed"); return }
    let text = String(decoding: pipe.fileHandleForReading.readDataToEndOfFile(), as: UTF8.self)
    task.waitUntilExit()
    let keys = ["ALS", "lux", "Lux", "useful devices", "natively supports", "report interval", "AutoBrightness", "Available"]
    for line in text.split(separator: "\n") where keys.contains(where: { line.contains($0) }) { print(line) }
}

let args = CommandLine.arguments
if let i = args.firstIndex(of: "--watch"), i + 1 < args.count, let seconds = Int(args[i + 1]) {
    for _ in 0..<max(seconds, 1) {
        let time = DateFormatter.localizedString(from: Date(), dateStyle: .none, timeStyle: .medium)
        print(([time, displayLine()] + sensorLines() + backlightLines()).joined(separator: " | "))
        Thread.sleep(forTimeInterval: 1)
    }
} else {
    print(displayLine())
    sensorLines().forEach { print($0) }
    backlightLines().forEach { print($0) }
}
if args.contains("--log") { corebrightnessLog() }
