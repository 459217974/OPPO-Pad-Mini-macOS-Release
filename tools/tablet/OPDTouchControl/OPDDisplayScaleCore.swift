// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure, zero-AppKit HiDPI display scale selection and factor detection core shared by:
//   - OPDDisplayScale (settings page and first-use guide)
//   - Host-side Swift unit tests (tests/display_scale_swift_test.swift)

import Foundation

/// Pure value snapshot of a `CGDisplayMode` entry for deterministic mode selection.
public struct OPDDisplayModeCandidate: Equatable, Sendable {
    public let width: Int
    public let height: Int
    public let pixelWidth: Int
    public let refreshRate: Double
    /// SkyLight's IsVRR: the ProMotion mode, listed next to the fixed mode of the same rate.
    public let isVRR: Bool

    public init(width: Int, height: Int, pixelWidth: Int, refreshRate: Double, isVRR: Bool = false) {
        self.width = width
        self.height = height
        self.pixelWidth = pixelWidth
        self.refreshRate = refreshRate
        self.isVRR = isVRR
    }
}

/// Pure HiDPI display scaling core for the 8.8" 1680x2520 OPD2515 panel.
public enum OPDDisplayScaleCore {
    /// Physical short-edge pixel count of the OPD2515 panel (1680x2520).
    public static let panelShortEdgePixels: Double = 1680.0
    /// Refresh-rate error tolerance (Hz) within which a higher refresh rate is preferred.
    public static let refreshRateTieToleranceHz: Double = 0.01

    /// The live mode can have a different scale from the nearest preset.
    static func modeSummary(width: Int, height: Int, refreshRate: Double) -> String? {
        guard width > 0, height > 0 else { return nil }
        let scale = panelShortEdgePixels / Double(min(width, height))
        let factor = scale == 2 ? "2.0" : String(format: "%.4g", scale)
        let rate = refreshRate.isFinite && refreshRate >= 1 ? String(format: " · %.0f Hz", refreshRate) : ""
        return "\(width)×\(height) pt\(rate) · \(factor)×"
    }

    /// Returns the target logical point dimensions `(width, height)` for a HiDPI scale preset
    /// in the requested orientation:
    /// - `2.0`   -> `1260x840` (landscape) / `840x1260` (portrait)
    /// - `2.5`   -> `1008x672` (landscape) / `672x1008` (portrait)
    /// - `2.625` -> `960x640`  (landscape) / `640x960`  (portrait)
    public static func targetLogicalSize(factor: Double, landscape: Bool) -> (width: Int, height: Int) {
        if abs(factor - 2.0) < 0.01 {
            return landscape ? (1260, 840) : (840, 1260)
        } else if abs(factor - 2.5) < 0.01 {
            return landscape ? (1008, 672) : (672, 1008)
        } else {
            return landscape ? (960, 640) : (640, 960)
        }
    }

    /// Selects the index of the best matching 2x HiDPI display mode candidate.
    ///
    /// Rules:
    /// 1. Strictly filters to `width == targetWidth && height == targetHeight && pixelWidth == targetWidth * 2`.
    ///    When `preferredVRR` is given and some of those match it, only those stay: ProMotion stays ProMotion and a fixed
    ///    rate stays fixed.
    /// 2. If `preferredRefreshRate > 0` (and finite), prefers candidates minimizing
    ///    `abs(refreshRate - preferredRefreshRate)`.
    /// 3. Whenever candidates are within `0.01` Hz of the minimum refresh-rate error (or when
    ///    `preferredRefreshRate <= 0`), prefers the higher `refreshRate`, breaking exact ties
    ///    by earlier array index.
    public static func selectBestHiDpiModeIndex(
        candidates: [OPDDisplayModeCandidate],
        targetWidth: Int,
        targetHeight: Int,
        preferredRefreshRate: Double,
        preferredVRR: Bool? = nil
    ) -> Int? {
        guard targetWidth > 0, targetHeight > 0 else { return nil }
        let requiredPixelWidth = targetWidth * 2

        let sizeIndices = candidates.indices.filter { idx in
            let c = candidates[idx]
            return c.width == targetWidth && c.height == targetHeight && c.pixelWidth == requiredPixelWidth
        }
        guard !sizeIndices.isEmpty else { return nil }
        let vrrIndices = preferredVRR.map { want in sizeIndices.filter { candidates[$0].isVRR == want } } ?? []
        let matchingIndices = vrrIndices.isEmpty ? sizeIndices : vrrIndices

        let hasPreference = preferredRefreshRate.isFinite && preferredRefreshRate > 0
        if !hasPreference {
            var bestIdx = matchingIndices[0]
            var bestRate = candidates[bestIdx].refreshRate.isFinite ? candidates[bestIdx].refreshRate : -Double.infinity
            for idx in matchingIndices.dropFirst() {
                let rate = candidates[idx].refreshRate.isFinite ? candidates[idx].refreshRate : -Double.infinity
                if rate > bestRate {
                    bestIdx = idx
                    bestRate = rate
                }
            }
            return bestIdx
        }

        var minDiff = Double.infinity
        for idx in matchingIndices {
            let rate = candidates[idx].refreshRate
            let diff = rate.isFinite ? abs(rate - preferredRefreshRate) : Double.infinity
            if diff < minDiff {
                minDiff = diff
            }
        }

        var bestIdx: Int?
        var bestRate = -Double.infinity
        for idx in matchingIndices {
            let rate = candidates[idx].refreshRate
            let diff = rate.isFinite ? abs(rate - preferredRefreshRate) : Double.infinity
            let withinTolerance = minDiff.isFinite
                ? (diff - minDiff <= refreshRateTieToleranceHz)
                : true
            guard withinTolerance else { continue }
            let comparableRate = rate.isFinite ? rate : -Double.infinity
            if bestIdx == nil || comparableRate > bestRate {
                bestIdx = idx
                bestRate = comparableRate
            }
        }
        return bestIdx
    }

    /// The scale preset (`2.0`, `2.5` or `2.625`) that the display size `(width, height)` in points belongs to,
    /// or `2.0` when it belongs to none.
    public static func detectFactor(width: Int, height: Int) -> Double {
        let shortEdge = min(width, height)
        guard shortEdge > 0 else { return 2.0 }
        let eff = panelShortEdgePixels / Double(shortEdge)
        if abs(eff - 2.625) < 0.0625 { return 2.625 }
        if abs(eff - 2.5) <= 0.0625 { return 2.5 }
        return 2.0
    }
}
