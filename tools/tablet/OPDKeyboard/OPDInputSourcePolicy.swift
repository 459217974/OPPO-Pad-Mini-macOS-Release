// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure input source rules for the virtual keyboard: Chinese detection, spacebar names and
// the number of Globe presses allowed while walking to a chosen source.
// Built into the keyboard and tests/kbd_input_source_swift_test.swift.

import Foundation

enum OPDInputSourcePolicy {
    /// Consumer page usage of the "next input source" (Globe) key. The system picks the next
    /// source, exactly as it does for a hardware keyboard, and binds the input method in the
    /// frontmost app; `TISSelectInputSource` from a background app does not always do the latter.
    static let nextInputSourceUsage: UInt16 = 0x029D

    static func isChinese(id: String, languages: [String]) -> Bool {
        let low = id.lowercased()
        let markers = ["opdrime", "wetype", "scim", "tcim", "pinyin", "wubi", "shuangpin", "chinese", "im.rime"]
        if markers.contains(where: { low.contains($0) }) { return true }
        // Many Latin layouts list every language they can type, so only the primary one counts.
        return languages.first?.hasPrefix("zh") ?? false
    }

    static func shortName(id: String, localizedName: String, isChinese: Bool) -> String {
        let low = id.lowercased()
        if low.contains("opdrime") { return "OPD 拼音" }
        if low.contains("wetype") { return "微信输入法" }
        if low.hasPrefix("com.apple.inputmethod.scim") {
            if low.hasSuffix("itabc") { return "简体拼音" }
            if low.contains("shuangpin") { return "双拼" }
            if low.contains("wb") || low.contains("wubi") { return "五笔" }
        }
        if low == "com.apple.keylayout.abc" { return "ABC" }
        if low == "com.apple.keylayout.us" { return "English" }
        if isChinese && localizedName.count > 8 { return "中文" }
        return localizedName
    }

    /// One full round over the enabled sources reaches every one of them.
    static func globeHopLimit(sourceCount: Int) -> Int {
        max(2, min(sourceCount, 8))
    }
}
