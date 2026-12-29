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
            let hint = opdOrientationHUDSubtitle(label: "90°", locked: false, autoRotate: false, lockToggleOnly: true)
            check(hint.contains(english ? "Auto-rotate off" : "自动旋转未开启"))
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
