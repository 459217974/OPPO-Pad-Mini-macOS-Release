// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for OPDInputSourcePolicy, compiled against the production file.

import Foundation

func check(_ cond: Bool, _ msg: String) {
    if !cond {
        fputs("FAIL: \(msg)\n", stderr)
        exit(1)
    }
}

@main
struct KbdInputSourceSwiftTestMain {
    static func main() {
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
        print("PASS: kbd_input_source_swift_test (\(table.count) input sources, Globe hop limit)")
    }
}
