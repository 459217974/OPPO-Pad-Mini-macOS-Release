// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared diagnostic log sanitizer for OPDTouchControl (host-testable without ObjC++ bridges).

import Darwin
import Foundation

enum OPDLogSanitizer {
    private struct Rule {
        let regex: NSRegularExpression
        let template: String
    }

    private static let preIPv6Rules: [Rule] = compile([
        // Private keys, GitHub / API tokens, Bearer credentials
        (#"(?s)-----BEGIN [A-Z0-9 ]*PRIVATE KEY-----.*?-----END [A-Z0-9 ]*PRIVATE KEY-----"#, "<REDACTED_PRIVATE_KEY>"),
        (#"\b(?:ghp|gho|ghu|ghs|ghr)_[A-Za-z0-9]{20,}\b"#, "<REDACTED_GH_TOKEN>"),
        (#"\bgithub_pat_[A-Za-z0-9_]{20,}\b"#, "<REDACTED_GH_TOKEN>"),
        (#"(?i)\b(Bearer\s+)[A-Za-z0-9._\-+/=]{16,}"#, "$1<REDACTED>"),
        (#"\bsk-(?:proj-|live-|test-)?[A-Za-z0-9_\-]{20,}\b"#, "<REDACTED_API_KEY>"),
        // The console prints up to 32 SSID bytes verbatim, including punctuation and newlines.
        // Match the final driver fields. On a clipped record, stop at the line boundary.
        (#"(4-WAY COMPLETE! Link UP \()(?:[\s\S]{0,32}(?=, \d+ MHz, bw=\d+ he=\d+ pmf=\d+ igtk=\d+ AID=)|[^\r\n]*)"#, "$1<SSID>"),
        (#"(\boffCh=\d+\) ssid=)'(?:[\s\S]{0,32}'(?= freq=\d+ bw=\d+ he=\d+ akm=\d+ pmf=\d+ igtk=)|[^\r\n]*)"#, "$1<REDACTED>"),
        (#"(\bconnId=\d+ ssid=)(?:'|<REDACTED>(?! freq=\d+\)(?:[\r\n]|$)))(?:[\s\S]{0,32}'(?= freq=\d+\)(?:[\r\n]|$))|[^\r\n]*)"#, "$1<REDACTED>"),
        // Scan rows end in a raw SSID and CRLF. Older bundles already mask the BSSID.
        (#"(\[wifi\][ \t]+\d+[ \t]+-?\d+[ \t]+\d+[ \t]+\d+[ \t]+[A-Z0-9/-]+[ \t]+)(?:(?:[0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}|<MAC>)[ \t]+(?:[\s\S]{0,32}?(?=\r\n)|[^\r\n]*)"#, "$1<MAC>  <SSID>"),
        // Redact wifi_diag history before a key like token= in an SSID can consume its closing quote.
        (#"(#\d+:[A-Z_]+/\d+@\d+\([^)\r\n]*\)')[^'\r\n]*"#, "$1<SSID>"),
        // Key-value secrets / Wi-Fi identifiers / hardware serials
        (#"(?i)\b(psk|passphrase|password|passwd|secret|token|apikey|api_key)\s*([=:])\s*(\"[^\"]*\"|'[^']*'|\S+)"#, "$1$2<REDACTED>"),
        (#"(?i)\b(ssid|bssid)\s*([=:])\s*(\"[^\"]*\"|'[^']*'|\S+)"#, "$1$2<REDACTED>"),
        // OPD2515 Wi-Fi driver / wifi_diag inline SSID formats
        (#"(\bJOIN:?\s+)'[^']*'"#, "$1'<SSID>'"),
        (#"(?<!4-WAY COMPLETE! )(\bLink UP \()([^,\)]+)(,\s*\d+\s*MHz)"#, "$1<SSID>$3"),
        (#"(?i)\b(serialno|serial-number|ro\.serialno|ro\.boot\.serialno|uniquechipid|unique-chip-id|ecid|mlbsn|mlb-serial-number)\s*([=:])\s*(\"[^\"]*\"|'[^']*'|\S+)"#, "$1$2<REDACTED>"),
        // Emails / Apple IDs
        (#"[A-Za-z0-9._%+\-]+@[A-Za-z0-9.\-]+\.[A-Za-z]{2,}"#, "<EMAIL>"),
        // Home paths: run Windows rule before /Users/ so C:/Users/First Last is redacted as one segment (keep /Users/Shared)
        (#"(?i)(\b[A-Z]:[\\/]Users[\\/])[^\\/\r\n<>\"']+(?=[\\/\r\n]|$)"#, "$1<user>"),
        (#"/Users/(?!Shared(?:/|$))[A-Za-z0-9._\-]+"#, "/Users/<user>"),
        (#"/home/[A-Za-z0-9._\-]+"#, "/home/<user>"),
        // MAC addresses (keep '-' before ':' so ICU does not parse '[:' as a POSIX class)
        (#"(?<![0-9A-Fa-f:])(?:[0-9A-Fa-f]{2}[-:]){5}[0-9A-Fa-f]{2}(?![0-9A-Fa-f:])"#, "<MAC>"),
    ])

    // Parse complete IPv6 candidates, including compressed and IPv4-mapped forms.
    // inet_pton avoids treating timestamps and other colon-delimited tokens as IPs.
    private static let ipv6CandidateRegex = try! NSRegularExpression(
        pattern: #"(?<![\w:])(?=[0-9A-Fa-f:.]*:)[0-9A-Fa-f:][0-9A-Fa-f:.]*(?:%[A-Za-z0-9._-]+)?(?![\w:])"#,
        options: []
    )

    private static let postIPv6Rules: [Rule] = compile([
        // Private vs public IPv4 (preserve 127.0.0.1 and 0.0.0.0)
        (#"\b(?:10\.\d{1,3}\.\d{1,3}\.\d{1,3}|192\.168\.\d{1,3}\.\d{1,3}|172\.(?:1[6-9]|2\d|3[01])\.\d{1,3}\.\d{1,3})\b"#, "<LAN_IP>"),
        (#"\b(?!127\.0\.0\.1\b)(?!0\.0\.0\.0\b)(?:25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d)(?:\.(?:25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d)){3}\b"#, "<IP>"),
    ])

    private static func compile(_ defs: [(String, String)]) -> [Rule] {
        defs.map { pat, tmpl in
            // Fail fast rather than silently dropping a privacy rule via try? / compactMap.
            Rule(regex: try! NSRegularExpression(pattern: pat, options: []), template: tmpl)
        }
    }

    private static func redactIPv6(_ input: String) -> String {
        let fullRange = NSRange(input.startIndex..<input.endIndex, in: input)
        let matches = ipv6CandidateRegex.matches(in: input, options: [], range: fullRange)
        guard !matches.isEmpty else { return input }

        let mutable = NSMutableString(string: input)
        for match in matches.reversed() {
            guard let swiftRange = Range(match.range, in: input) else { continue }
            let token = String(input[swiftRange])
            var address = token
            while address.hasSuffix(".") { address.removeLast() }
            let trailingDots = String(token.dropFirst(address.count))

            let baseAddr: String
            let zone: String?
            if let pct = address.firstIndex(of: "%") {
                baseAddr = String(address[..<pct])
                zone = String(address[address.index(after: pct)...])
            } else {
                baseAddr = address
                zone = nil
            }

            var addr = in6_addr()
            guard baseAddr.withCString({ inet_pton(AF_INET6, $0, &addr) }) == 1 else { continue }
            let isLinkLocal = withUnsafeBytes(of: &addr) { raw in
                raw[0] == 0xfe && (raw[1] & 0xc0) == 0x80
            }
            let replacement = isLinkLocal
                ? "<LINK_LOCAL_V6\(zone.map { "%\($0)" } ?? "")>"
                : "<IPV6>"
            mutable.replaceCharacters(in: match.range, with: replacement + trailingDots)
        }
        return mutable as String
    }

    static func sanitize(_ input: String) -> String {
        guard !input.isEmpty else { return input }
        var out = input
        for r in preIPv6Rules {
            let range = NSRange(out.startIndex..<out.endIndex, in: out)
            out = r.regex.stringByReplacingMatches(in: out, options: [], range: range, withTemplate: r.template)
        }
        out = redactIPv6(out)
        for r in postIPv6Rules {
            let range = NSRange(out.startIndex..<out.endIndex, in: out)
            out = r.regex.stringByReplacingMatches(in: out, options: [], range: range, withTemplate: r.template)
        }
        return out
    }
}
