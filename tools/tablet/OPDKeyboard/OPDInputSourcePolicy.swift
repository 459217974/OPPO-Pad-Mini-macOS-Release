// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure input source rules for the virtual keyboard: Chinese detection, spacebar names and
// the number of Globe presses allowed while walking to a chosen source.
// Built into the keyboard and tests/kbd_input_source_swift_test.swift.

import Foundation

struct OPDInputSourceItem: Identifiable, Equatable {
    let id: String
    let localizedName: String
    let shortName: String
    let isChinese: Bool
    let isSelected: Bool

    // TIS can repeat an ID. The Globe picker and cycling both need one entry per ID in system order.
    static func uniqueByID(_ items: [Self]) -> [Self] {
        var seen = Set<String>()
        return items.filter { seen.insert($0.id).inserted }
    }
}

enum OPDInputSourcePolicy {
    /// The enabled, select-capable keyboard input sources the manager lists, in system order,
    /// minus the PressAndHold and CharacterPalette modes, deduplicated by ID. Chinese input
    /// methods from any vendor (WeChat Input Method, Sogou, ...) stay in the list whether or not
    /// OPD Pinyin is installed.
    static func offeredSources(_ enabled: [OPDInputSourceItem]) -> [OPDInputSourceItem] {
        OPDInputSourceItem.uniqueByID(
            enabled.filter { !$0.id.contains("PressAndHold") && !$0.id.contains("CharacterPalette") }
        )
    }

    /// Consumer page usage of the "next input source" (Globe) key. The system picks the next
    /// source, exactly as it does for a hardware keyboard, and binds the input method in the
    /// frontmost app; `TISSelectInputSource` from a background app does not always do the latter.
    static let nextInputSourceUsage: UInt16 = 0x029D

    /// A single Globe press has an unambiguous destination only for this two-source pair.
    static func languageKeyTargetsABC(_ sources: [OPDInputSourceItem], currentID: String) -> Bool {
        let pinyin = "com.apple.inputmethod.SCIM.ITABC"
        return currentID == pinyin && sources.count == 2 &&
            sources.contains { $0.id == pinyin && $0.isSelected } &&
            sources.contains { $0.id == "com.apple.keylayout.ABC" && !$0.isSelected }
    }

    static func isChinese(id: String, languages: [String]) -> Bool {
        let low = id.lowercased()
        let markers = ["opdrime", "wetype", "scim", "tcim", "pinyin", "wubi", "shuangpin", "chinese", "im.rime"]
        if markers.contains(where: { low.contains($0) }) { return true }
        // Many Latin layouts list every language they can type, so only the primary one counts.
        return languages.first?.hasPrefix("zh") ?? false
    }

    static func shortName(id: String, localizedName: String, isChinese: Bool) -> String {
        let low = id.lowercased()
        if low.contains("opdrime") { return OPDL10n.s(en: "OPD pinyin", zh: "OPD 拼音") }
        if low.contains("wetype") { return OPDL10n.s(en: "WeType", zh: "微信输入法") }
        if low.hasPrefix("com.apple.inputmethod.scim") {
            if low.hasSuffix("itabc") { return OPDL10n.s(en: "Simplified Pinyin", zh: "简体拼音") }
            if low.contains("shuangpin") { return OPDL10n.s(en: "Shuangpin", zh: "双拼") }
            if low.contains("wb") || low.contains("wubi") { return OPDL10n.s(en: "Wubi", zh: "五笔") }
        }
        if low == "com.apple.keylayout.abc" { return "ABC" }
        if low == "com.apple.keylayout.us" { return "English" }
        if isChinese && localizedName.count > 8 { return OPDL10n.s(en: "Chinese", zh: "中文") }
        return localizedName
    }

    /// One full round over the enabled sources reaches every one of them.
    static func globeHopLimit(sourceCount: Int) -> Int {
        max(2, min(sourceCount, 8))
    }
}
