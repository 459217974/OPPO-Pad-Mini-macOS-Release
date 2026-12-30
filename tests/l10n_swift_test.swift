// SPDX-License-Identifier: BSD-2-Clause-Patent
import Foundation

@main
enum LanguageTests {
    private static func check(_ condition: Bool, line: UInt = #line) {
        guard condition else {
            fputs("Language check failed at line \(line)\n", stderr)
            exit(1)
        }
    }

    static func main() throws {
        let args = CommandLine.arguments
        if let pos = args.firstIndex(of: "--check-language") {
            let english = args[pos + 1] == "en"
            check(OPDL10n.language == (english ? .english : .chinese))
            var evaluated: [String] = []
            func render(_ value: String) -> String {
                evaluated.append(value)
                return value
            }
            let labelOnly = OPDL10n.s(en: render("English"), zh: render("中文"))
            check(evaluated == [labelOnly])
            check(labelOnly == (english ? "English" : "中文"))
            let kinds: [OPDInputContextKind] = [.normal, .url, .search, .email, .messaging, .terminal]
            let keys = kinds.map(\.returnKeyLabel)
            check(keys == (english
                ? ["Return", "Go", "Search", "Done", "Send", "Return"]
                : ["换行", "前往", "搜索", "完成", "发送", "换行"]))
            let label = OPDInputSourcePolicy.shortName(id: "com.example.wetype", localizedName: "", isChinese: true)
            check(label == (english ? "WeType" : "微信输入法"))
            func hint(_ locked: Bool, _ auto: Bool, _ lockOnly: Bool, _ dynamic: Bool) -> String {
                opdOrientationHUDSubtitle(label: "90°", locked: locked, autoRotate: auto,
                                          lockToggleOnly: lockOnly, dynamicVolumeKeys: dynamic)
            }
            check(hint(false, false, true, true).contains(english ? "Auto-rotate off" : "自动旋转未开启"))
            check(hint(true, false, false, false) == (english ? "Orientation locked" : "方向已锁定"))
            check(hint(false, false, false, false) == (english ? "Auto-rotate off" : "自动旋转未开启"))
            check(hint(false, true, false, false) == (english ? "Auto-rotation is on" : "自动旋转开启"))
            for locked in [false, true] {
                for auto in [false, true] {
                    check(hint(locked, auto, true, false) == hint(locked, auto, true, true))
                    check(hint(locked, auto, false, true).lowercased().contains(english ? "volume" : "音量"))
                }
            }
            func modeHint(_ mode: UInt32, _ enabled: Bool, _ single: Bool) -> String {
                opdModeHUDSubtitle(mode: mode, fourFingerToggle: enabled, singleTap4f: single)
            }
            for single in [false, true] {
                let gesture = english ? (single ? "4-finger tap" : "4-finger double-tap") : (single ? "四指轻点" : "四指双击")
                check(modeHint(1, false, single) == (english ? "Native multi-touch" : "原生多点触控"))
                check(modeHint(4, false, single) == (english ? "1 finger to move · 2 fingers to scroll" : "单指移动 · 双指滚动"))
                check(modeHint(1, true, single) == (english ? "\(gesture) for Trackpad" : "原生多点触控 · \(gesture)切到触控板"))
                check(modeHint(4, true, single) == (english ? "\(gesture) for Direct Touch" : "单指移动 · 双指滚动 · \(gesture)切到直触"))
                for enabled in [false, true] {
                    check(modeHint(2, enabled, single) == (english ? "Tap to click · Hold and drag" : "轻点即单击 · 按住可拖动"))
                }
            }
            check(OPDKernelSwitch.wifiAutoRejoin.rawValue == "wifiAutoRejoin")
            check(OPDInputContextKind.search.rawValue == 3)
            return
        }

        let choices: [([String], OPDLanguage)] = [
            ([], .chinese), (["fr-FR"], .chinese), (["enochian"], .chinese),
            (["EN_gb"], .english), (["zh-Hans", "en"], .chinese),
            (["ja-JP", "en-US", "zh-Hans"], .english), (["zh_CN"], .chinese),
            (["en", "zh"], .english), (["zh", "en"], .chinese)
        ]
        for (tags, expected) in choices {
            check(OPDLanguage.resolve(tags) == expected)
        }
        for (tags, expected) in [("(en-US)", "en"), ("(zh-Hans)", "zh"),
                                 ("(fr-FR)", "zh"), ("(fr-FR,en-GB,zh-CN)", "en"),
                                 ("(zh-Hans-CN,en-GB)", "zh")] {
            let process = Process()
            process.executableURL = URL(fileURLWithPath: args[0]).standardizedFileURL
            process.arguments = ["-AppleLanguages", tags, "--check-language", expected]
            try process.run()
            process.waitUntilExit()
            check(process.terminationReason == .exit && process.terminationStatus == 0)
        }
        print("PASS: l10n_swift_test (language priorities, keyboard labels, native preferences, stable IDs)")
    }
}
