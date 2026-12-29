// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-side real-source Swift unit tests for OPDDisplayScaleCore.swift:
//   1. targetLogicalSize (landscape & portrait for 2.0 / 2.5 / 2.625)
//   2. selectBestHiDpiModeIndex (refresh-rate preservation across 144/120/90/60 Hz,
//      strict 2x HiDPI filtering, missing target, no-preference highest Hz, nearest-Hz fallback & ties,
//      ProMotion kept as ProMotion and fixed rates kept fixed)
//   3. detectFactor (all presets in landscape & portrait plus boundary / invalid inputs)

import Foundation

private var failures = 0

private func check(_ cond: Bool, _ msg: String, file: StaticString = #file, line: UInt = #line) {
    if !cond {
        fputs("FAIL [\(file):\(line)]: \(msg)\n", stderr)
        failures += 1
    }
}

@main
struct DisplayScaleSwiftTest {
    static func main() {
        testTargetLogicalSize()
        testSelectBestHiDpiModeRefreshPreservation()
        testSelectBestHiDpiModeFilteringAndMissing()
        testSelectBestHiDpiModeFallbackAndTies()
        testSelectBestHiDpiModeKeepsProMotion()
        testDetectFactor()
        testModeSummary()

        if failures > 0 {
            fputs("FAILED: display_scale_swift_test (\(failures) failures)\n", stderr)
            exit(1)
        }
        print("PASS: display_scale_swift_test (7/7 suites: target-size + refresh-fidelity + hidpi-filter + fallback-ties + promotion + detect-factor + mode-summary)")
    }

    private static func testModeSummary() {
        for (width, height, factor) in [(1260, 840, "2.0"), (1008, 672, "2.5"), (960, 640, "2.625"), (1120, 746, "2.252")] {
            for (w, h) in [(width, height), (height, width)] {
                let label = OPDDisplayScaleCore.modeSummary(width: w, height: h, refreshRate: 119.99)
                check(label == "\(w)×\(h) pt · 120 Hz · \(factor)×", "show the actual scale in either orientation")
            }
        }
        for hz in [0.0, -1, 0.1, .nan, .infinity] {
            check(OPDDisplayScaleCore.modeSummary(width: 960, height: 640, refreshRate: hz) == "960×640 pt · 2.625×",
                  "omit an unavailable refresh rate")
        }
        for (w, h) in [(960, 0), (0, 640), (-1, 640)] {
            check(OPDDisplayScaleCore.modeSummary(width: w, height: h, refreshRate: 90) == nil,
                  "clear the label when the mode dimensions are invalid")
        }
    }

    private static func testTargetLogicalSize() {
        // Landscape
        check(OPDDisplayScaleCore.targetLogicalSize(factor: 2.0, landscape: true) == (1260, 840),
              "2.0x landscape must map to 1260x840")
        check(OPDDisplayScaleCore.targetLogicalSize(factor: 2.5, landscape: true) == (1008, 672),
              "2.5x landscape must map to 1008x672")
        check(OPDDisplayScaleCore.targetLogicalSize(factor: 2.625, landscape: true) == (960, 640),
              "2.625x landscape must map to 960x640")

        // Portrait
        check(OPDDisplayScaleCore.targetLogicalSize(factor: 2.0, landscape: false) == (840, 1260),
              "2.0x portrait must map to 840x1260")
        check(OPDDisplayScaleCore.targetLogicalSize(factor: 2.5, landscape: false) == (672, 1008),
              "2.5x portrait must map to 672x1008")
        check(OPDDisplayScaleCore.targetLogicalSize(factor: 2.625, landscape: false) == (640, 960),
              "2.625x portrait must map to 640x960")

        // Floating-point tolerance around presets
        check(OPDDisplayScaleCore.targetLogicalSize(factor: 2.005, landscape: true) == (1260, 840),
              "factor within 0.01 of 2.0 must resolve to 2.0x preset")
        check(OPDDisplayScaleCore.targetLogicalSize(factor: 2.495, landscape: false) == (672, 1008),
              "factor within 0.01 of 2.5 must resolve to 2.5x preset")
    }

    private static func testSelectBestHiDpiModeRefreshPreservation() {
        let modes: [OPDDisplayModeCandidate] = [
            // 0: 1x non-HiDPI decoy at 120 Hz
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 1008, refreshRate: 120.0),
            // 1: 60 Hz 2x HiDPI
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, refreshRate: 60.0),
            // 2: 90 Hz 2x HiDPI
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, refreshRate: 90.0),
            // 3: 120 Hz 2x HiDPI
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, refreshRate: 120.0),
            // 4: 144 Hz 2x HiDPI
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, refreshRate: 144.0),
            // 5: Different resolution at 144 Hz
            OPDDisplayModeCandidate(width: 1260, height: 840, pixelWidth: 2520, refreshRate: 144.0),
        ]

        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: modes, targetWidth: 1008, targetHeight: 672, preferredRefreshRate: 60.0
        ) == 1, "preferred 60 Hz must select 60 Hz 2x mode (index 1)")

        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: modes, targetWidth: 1008, targetHeight: 672, preferredRefreshRate: 90.0
        ) == 2, "preferred 90 Hz must select 90 Hz 2x mode (index 2)")

        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: modes, targetWidth: 1008, targetHeight: 672, preferredRefreshRate: 120.0
        ) == 3, "preferred 120 Hz must select 120 Hz 2x mode (index 3), skipping 1x decoy at index 0")

        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: modes, targetWidth: 1008, targetHeight: 672, preferredRefreshRate: 144.0
        ) == 4, "preferred 144 Hz must select 144 Hz 2x mode (index 4)")

        // Portrait 2.5x multi-rate check (672x1008 -> pixelWidth 1344)
        let portraitModes: [OPDDisplayModeCandidate] = [
            OPDDisplayModeCandidate(width: 672, height: 1008, pixelWidth: 1344, refreshRate: 144.0),
            OPDDisplayModeCandidate(width: 672, height: 1008, pixelWidth: 1344, refreshRate: 120.0),
            OPDDisplayModeCandidate(width: 672, height: 1008, pixelWidth: 1344, refreshRate: 60.0),
        ]
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: portraitModes, targetWidth: 672, targetHeight: 1008, preferredRefreshRate: 120.0
        ) == 1, "portrait preferred 120 Hz must preserve 120 Hz instead of picking first 144 Hz entry")
    }

    private static func testSelectBestHiDpiModeFilteringAndMissing() {
        // Non-HiDPI 1x and non-2x modes must be strictly rejected
        let nonHiDpiOnly: [OPDDisplayModeCandidate] = [
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 1008, refreshRate: 120.0),
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 1512, refreshRate: 120.0),
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 3024, refreshRate: 120.0),
            // Swapped orientation (portrait when asking landscape)
            OPDDisplayModeCandidate(width: 672, height: 1008, pixelWidth: 1344, refreshRate: 120.0),
            // Different logical size
            OPDDisplayModeCandidate(width: 1260, height: 840, pixelWidth: 2520, refreshRate: 120.0),
        ]

        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: nonHiDpiOnly, targetWidth: 1008, targetHeight: 672, preferredRefreshRate: 120.0
        ) == nil, "must return nil when only 1x / non-2x / wrong-orientation modes exist")

        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: [], targetWidth: 1008, targetHeight: 672, preferredRefreshRate: 120.0
        ) == nil, "empty candidate list must return nil")

        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: nonHiDpiOnly, targetWidth: 0, targetHeight: 672, preferredRefreshRate: 120.0
        ) == nil, "non-positive targetWidth must return nil")

        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: nonHiDpiOnly, targetWidth: 1008, targetHeight: 0, preferredRefreshRate: 120.0
        ) == nil, "non-positive targetHeight must return nil")
    }

    private static func testSelectBestHiDpiModeFallbackAndTies() {
        // 1. No preference (preferredRefreshRate <= 0 or NaN) -> pick highest refresh rate
        let unsortedRates: [OPDDisplayModeCandidate] = [
            OPDDisplayModeCandidate(width: 960, height: 640, pixelWidth: 1920, refreshRate: 60.0),
            OPDDisplayModeCandidate(width: 960, height: 640, pixelWidth: 1920, refreshRate: 144.0),
            OPDDisplayModeCandidate(width: 960, height: 640, pixelWidth: 1920, refreshRate: 90.0),
            OPDDisplayModeCandidate(width: 960, height: 640, pixelWidth: 1920, refreshRate: 144.0),
        ]
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: unsortedRates, targetWidth: 960, targetHeight: 640, preferredRefreshRate: 0.0
        ) == 1, "preferred=0 must pick highest refresh rate (144 Hz) and break tie by earlier index")

        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: unsortedRates, targetWidth: 960, targetHeight: 640, preferredRefreshRate: -60.0
        ) == 1, "negative preferred refresh rate must pick highest refresh rate")

        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: unsortedRates, targetWidth: 960, targetHeight: 640, preferredRefreshRate: .nan
        ) == 1, "NaN preferred refresh rate must fall back to highest refresh rate")

        // 2. Nearest refresh rate fallback when exact rate is missing
        let partialRates: [OPDDisplayModeCandidate] = [
            OPDDisplayModeCandidate(width: 1260, height: 840, pixelWidth: 2520, refreshRate: 60.0),
            OPDDisplayModeCandidate(width: 1260, height: 840, pixelWidth: 2520, refreshRate: 120.0),
            OPDDisplayModeCandidate(width: 1260, height: 840, pixelWidth: 2520, refreshRate: 144.0),
        ]
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: partialRates, targetWidth: 1260, targetHeight: 840, preferredRefreshRate: 100.0
        ) == 1, "preferred 100 Hz with [60, 120, 144] must pick nearest 120 Hz")

        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: partialRates, targetWidth: 1260, targetHeight: 840, preferredRefreshRate: 75.0
        ) == 0, "preferred 75 Hz with [60, 120, 144] must pick nearest 60 Hz")

        // 3. Equidistant refresh rates (90 Hz between 60 Hz and 120 Hz) -> prefer higher refresh rate
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: partialRates, targetWidth: 1260, targetHeight: 840, preferredRefreshRate: 90.0
        ) == 1, "equidistant preferred 90 Hz between 60 and 120 Hz must prefer higher 120 Hz")

        // 4. Error difference within <= 0.01 Hz tolerance -> prefer higher refresh rate
        let nearTolerance: [OPDDisplayModeCandidate] = [
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, refreshRate: 119.996),
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, refreshRate: 120.005),
        ]
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: nearTolerance, targetWidth: 1008, targetHeight: 672, preferredRefreshRate: 120.0
        ) == 1, "diffs 0.004 vs 0.005 (delta <= 0.01) must prefer higher refresh rate 120.005 Hz")

        // 5. Exact duplicate refresh rates -> keep earlier index
        let duplicates: [OPDDisplayModeCandidate] = [
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, refreshRate: 120.0),
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, refreshRate: 120.0),
        ]
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: duplicates, targetWidth: 1008, targetHeight: 672, preferredRefreshRate: 120.0
        ) == 0, "identical refresh rates must keep earlier index")
    }

    private static func testSelectBestHiDpiModeKeepsProMotion() {
        // One size: fixed 144/120/90/60 Hz and the ProMotion mode at 120 Hz.
        let modes: [OPDDisplayModeCandidate] = [
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, refreshRate: 144.0),
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, refreshRate: 120.0),
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, refreshRate: 120.0, isVRR: true),
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, refreshRate: 90.0),
            OPDDisplayModeCandidate(width: 1008, height: 672, pixelWidth: 2016, refreshRate: 60.0),
        ]
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: modes, targetWidth: 1008, targetHeight: 672, preferredRefreshRate: 120.0, preferredVRR: true
        ) == 2, "ProMotion must stay ProMotion at a new scale (index 2)")
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: modes, targetWidth: 1008, targetHeight: 672, preferredRefreshRate: 120.0, preferredVRR: false
        ) == 1, "a fixed 120 Hz mode must stay fixed (index 1)")
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: modes, targetWidth: 1008, targetHeight: 672, preferredRefreshRate: 90.0, preferredVRR: false
        ) == 3, "a fixed 90 Hz mode must stay fixed at 90 Hz (index 3)")
        let noProMotion = modes.filter { !$0.isVRR }
        check(OPDDisplayScaleCore.selectBestHiDpiModeIndex(
            candidates: noProMotion, targetWidth: 1008, targetHeight: 672, preferredRefreshRate: 120.0, preferredVRR: true
        ) == 1, "without a ProMotion mode the refresh rate in use decides (index 1)")
    }

    private static func testDetectFactor() {
        // Exact presets (landscape & portrait)
        check(OPDDisplayScaleCore.detectFactor(width: 1260, height: 840) == 2.0,
              "1260x840 must detect 2.0")
        check(OPDDisplayScaleCore.detectFactor(width: 840, height: 1260) == 2.0,
              "840x1260 must detect 2.0")
        check(OPDDisplayScaleCore.detectFactor(width: 1008, height: 672) == 2.5,
              "1008x672 must detect 2.5")
        check(OPDDisplayScaleCore.detectFactor(width: 672, height: 1008) == 2.5,
              "672x1008 must detect 2.5")
        check(OPDDisplayScaleCore.detectFactor(width: 960, height: 640) == 2.625,
              "960x640 must detect 2.625")
        check(OPDDisplayScaleCore.detectFactor(width: 640, height: 960) == 2.625,
              "640x960 must detect 2.625")

        // Boundary / fallback cases
        check(OPDDisplayScaleCore.detectFactor(width: 0, height: 0) == 2.0,
              "0x0 must default to 2.0")
        check(OPDDisplayScaleCore.detectFactor(width: -100, height: 840) == 2.0,
              "negative width must default to 2.0")
        check(OPDDisplayScaleCore.detectFactor(width: 1260, height: 0) == 2.0,
              "zero height must default to 2.0")
        check(OPDDisplayScaleCore.detectFactor(width: 2520, height: 1680) == 2.0,
              "1x native 2520x1680 (eff=1.0) must default to 2.0")
        check(OPDDisplayScaleCore.detectFactor(width: 1120, height: 746) == 2.0,
              "intermediate ~2.25x (eff=2.252) belongs to no preset and must read as 2.0")
        check(OPDDisplayScaleCore.detectFactor(width: 1200, height: 800) == 2.0,
              "shortEdge 800 (eff=2.1) must detect 2.0")
        check(OPDDisplayScaleCore.detectFactor(width: 975, height: 650) == 2.625,
              "shortEdge 650 (eff=2.585, nearer to 2.625) must detect 2.625")
    }
}
