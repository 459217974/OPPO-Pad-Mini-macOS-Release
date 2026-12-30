// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for OPDInputSourcePolicy, compiled against the production file.

import Foundation

func check(_ cond: Bool, _ msg: String) {
    if !cond {
        fputs("FAIL: \(msg)\n", stderr)
        exit(1)
    }
}

private func item(_ id: String, chinese: Bool, selected: Bool = false) -> OPDInputSourceItem {
    OPDInputSourceItem(id: id, localizedName: id, shortName: id, isChinese: chinese, isSelected: selected)
}

private let abc = "com.apple.keylayout.ABC"
private let opdPinyin = "org.unixnu.inputmethod.OPDRime.Pinyin"
private let weChat = "com.tencent.inputmethod.wetype.pinyin"
private let sogou = "com.sogou.inputmethod.sogou.pinyin"
private let applePinyin = "com.apple.inputmethod.SCIM.ITABC"
private let pressAndHold = "com.apple.PressAndHold"

private func testOfferedSources() {
    let withOPD = [
        item(abc, chinese: false),
        item(opdPinyin, chinese: true),
        item(weChat, chinese: true, selected: true),
        item(sogou, chinese: true),
        item(applePinyin, chinese: true),
        item(pressAndHold, chinese: false),
        item("com.apple.CharacterPalette", chinese: false),
    ]
    let offered = OPDInputSourcePolicy.offeredSources(withOPD).map(\.id)
    check(offered == [abc, opdPinyin, weChat, sogou, applePinyin],
          "with OPD Pinyin installed every typing source stays, in order: \(offered)")

    let withoutOPD = withOPD.filter { $0.id != opdPinyin }
    let offeredWithout = OPDInputSourcePolicy.offeredSources(withoutOPD).map(\.id)
    check(offeredWithout == [abc, weChat, sogou, applePinyin],
          "without OPD Pinyin every typing source stays, in order: \(offeredWithout)")

    check(OPDInputSourcePolicy.offeredSources([]).isEmpty, "no enabled sources")
}

private func testLanguageKey() {
    let latin = item(abc, chinese: false)
    let pinyin = item(applePinyin, chinese: true, selected: true)
    func targetsABC(_ items: [OPDInputSourceItem], current: String = applePinyin) -> Bool {
        OPDInputSourcePolicy.languageKeyTargetsABC(OPDInputSourcePolicy.offeredSources(items), currentID: current)
    }
    check(targetsABC([pinyin, latin]) && targetsABC([latin, pinyin]), "both source orders")
    check(targetsABC([pinyin, latin, latin, item(pressAndHold, chinese: false)]), "one ABC destination")
    check(!targetsABC([pinyin, latin], current: abc) && !targetsABC([latin, pinyin], current: ""),
          "stale or unknown active source")
    check(!targetsABC([pinyin, item(abc, chinese: false, selected: true)]) &&
          !targetsABC([item(applePinyin, chinese: true), latin]), "inconsistent source selection")
    check(!targetsABC([]) && !targetsABC([pinyin]) &&
          !targetsABC([pinyin, item("com.apple.keylayout.US", chinese: false)]), "no ABC pair")
    for id in [weChat, sogou, opdPinyin, "com.apple.inputmethod.SCIM.Shuangpin"] {
        let other = item(id, chinese: true, selected: true)
        check(!targetsABC([latin, other], current: id), "respect the input method's own toggle")
        check(!targetsABC([pinyin, latin, item(id, chinese: true)]), "Globe has multiple destinations")
    }
}

private func testDeduplicateByID() {
    let abcItem = OPDInputSourceItem(id: abc, localizedName: "ABC",
                                     shortName: "ABC", isChinese: false, isSelected: false)
    let pinyinItem = OPDInputSourceItem(id: opdPinyin, localizedName: "OPD Pinyin",
                                        shortName: "OPD", isChinese: true, isSelected: true)
    let repeated = [abcItem] + Array(repeating: pinyinItem, count: 6)
    check(OPDInputSourceItem.uniqueByID(repeated) == [abcItem, pinyinItem],
          "uniqueByID must offer selected Pinyin once")
    let chosen = OPDInputSourcePolicy.offeredSources(repeated)
    check(chosen == [abcItem, pinyinItem],
          "offeredSources must offer selected Pinyin once")

    let other = OPDInputSourceItem(id: "example.other", localizedName: pinyinItem.localizedName,
                                   shortName: "Other", isChinese: true, isSelected: false)
    let renamed = OPDInputSourceItem(id: abcItem.id, localizedName: "Later name",
                                     shortName: "ABC", isChinese: false, isSelected: false)
    check(OPDInputSourceItem.uniqueByID([pinyinItem, abcItem, pinyinItem, other, renamed]) == [pinyinItem, abcItem, other],
          "Keep first occurrence and system order, even when distinct IDs share a name")
    check(OPDInputSourcePolicy.offeredSources([pinyinItem, abcItem, pinyinItem, other, renamed]) == [pinyinItem, abcItem, other],
          "offeredSources keeps first occurrence and system order")
    check(chosen.filter(\.isSelected) == [pinyinItem], "A repeated active source gets one checkmark")
    check(OPDInputSourcePolicy.globeHopLimit(sourceCount: chosen.count) == 2,
          "Duplicate rows must not extend the Globe walk")
    check(OPDInputSourceItem.uniqueByID([]).isEmpty, "An empty refresh must clear prior sources")
}

@main
struct KbdInputSourceSwiftTestMain {
    static func main() {
        testOfferedSources()
        testLanguageKey()
        testDeduplicateByID()
        // (id, localized name, languages, Chinese?, spacebar name)
        let table: [(String, String, [String], Bool, String)] = [
            ("com.tencent.inputmethod.wetype.pinyin", "微信输入法", ["zh-Hans"], true, "微信输入法"),
            ("com.tencent.inputmethod.wetype", "WeType", [], true, "微信输入法"),
            ("com.apple.inputmethod.SCIM.ITABC", "简体拼音", ["zh-Hans"], true, "简体拼音"),
            ("com.apple.inputmethod.SCIM.Shuangpin", "双拼 - 简体", ["zh-Hans"], true, "双拼"),
            ("com.apple.inputmethod.SCIM.WBX", "五笔型 - 简体", ["zh-Hans"], true, "五笔"),
            ("com.apple.inputmethod.TCIM.Zhuyin", "注音", ["zh-Hant"], true, "注音"),
            ("org.unixnu.inputmethod.OPDRime.pinyin", "OPD Pinyin", ["zh-Hans"], true, "OPD 拼音"),
            ("com.sogou.inputmethod.sogou.pinyin", "搜狗拼音", ["zh-Hans"], true, "搜狗拼音"),
            ("com.example.ime", "Some Very Long Chinese IME", ["zh-Hans"], true, "中文"),
            ("com.apple.keylayout.ABC", "ABC", ["en", "zh"], false, "ABC"),
            ("com.apple.keylayout.US", "U.S.", ["en"], false, "English"),
            ("com.apple.keylayout.German", "德语", ["de"], false, "德语"),
            ("com.apple.inputmethod.Kotoeri.RomajiTyping.Japanese", "日语 - 罗马字", ["ja"], false, "日语 - 罗马字"),
        ]
        for (id, name, langs, chinese, short) in table {
            let isZh = OPDInputSourcePolicy.isChinese(id: id, languages: langs)
            check(isZh == chinese, "\(id): isChinese=\(isZh)")
            let got = OPDInputSourcePolicy.shortName(id: id, localizedName: name, isChinese: isZh)
            check(got == short, "\(id): name '\(got)', expected '\(short)'")
        }

        check(OPDInputSourcePolicy.globeHopLimit(sourceCount: 0) == 2, "an unknown list still gets a retry")
        check(OPDInputSourcePolicy.globeHopLimit(sourceCount: 6) == 6, "every enabled source must be reachable")
        check(OPDInputSourcePolicy.globeHopLimit(sourceCount: 40) == 8, "the walk must stay short")
        check(OPDInputSourcePolicy.nextInputSourceUsage == 0x029D, "Globe usage")
        print("PASS: kbd_input_source_swift_test (\(table.count) input sources, offered sources, unique IDs, Globe hop limit)")
    }
}
