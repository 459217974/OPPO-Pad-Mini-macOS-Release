// SPDX-License-Identifier: BSD-2-Clause-Patent
import Foundation

enum OPDLanguage: String {
    case english = "en"
    case chinese = "zh-Hans"

    static func resolve(_ preferences: [String]) -> OPDLanguage {
        for identifier in preferences {
            let tag = identifier.replacingOccurrences(of: "_", with: "-").lowercased()
            if tag == "zh" || tag.hasPrefix("zh-") { return .chinese }
            if tag == "en" || tag.hasPrefix("en-") { return .english }
        }
        return .chinese
    }

    func text(en: String, zh: String) -> String {
        self == .english ? en : zh
    }
}

enum OPDL10n {
    // Each process uses the language selected by macOS for its own bundle.
    static let language = OPDLanguage.resolve(Locale.preferredLanguages)
    static var isChinese: Bool { language == .chinese }

    static func s(en: @autoclosure () -> String, zh: @autoclosure () -> String) -> String {
        isChinese ? zh() : en()
    }
}
