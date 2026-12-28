// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-side tests for the child processes started by OPDUpdaterSystem.swift. The children write more than a pipe holds
// (64 KB) to stderr and end themselves with SIGALRM if nobody reads it, so a blocked child fails the test instead of
// hanging it.

import Foundation

private var failures = 0

private func check(_ cond: Bool, _ msg: String, line: UInt = #line) {
    if !cond {
        fputs("FAIL [line \(line)]: \(msg)\n", stderr)
        failures += 1
    }
}

@main
struct UpdaterSubprocessSwiftTest {
    static let builder = #"""
    import json, os, signal, sys
    signal.alarm(10)
    profile = os.environ["OPD_OS_BUILD"]
    if profile != os.environ["OPD_EXPECT_BUILD"]:
        sys.exit(91)
    if sys.argv[1] == "check":
        if os.environ.get("OPD_TEST_INVALID_CHECK"):
            print("not json")
        else:
            print(json.dumps({"ready": True, "detail": profile}))
        sys.exit(int(os.environ.get("OPD_TEST_CHECK_RC", "0")))
    if sys.argv[1] == "init":
        print(profile)
        sys.exit(0)
    out = sys.argv[sys.argv.index("--out-dir") + 1]
    def progress(stage):
        print(json.dumps({"type": "progress", "stage": stage, "message": "m", "fraction": 0.5,
                          "bytesDone": 0, "bytesTotal": 0}), flush=True)
    progress("before")
    sys.stderr.write("first line\n" + "warning: noise\n" * 20000)
    sys.stderr.flush()
    progress("after")
    if os.environ.get("OPD_TEST_BUILD_FAILS"):
        sys.stderr.write("fatal: the actual reason")
        sys.exit(3)
    with open(os.path.join(out, "local-build-result.json"), "w") as f:
        json.dump({"ok": True, "kernel_args": "a=1", "components": [{
            "id": "kernel.macho", "esp_relpath": "e", "stable_relpath": "s", "local_path": "/x",
            "size": 1, "sha256": "00", "required": True}]}, f)
    """#

    static func main() throws {
        let dir = FileManager.default.temporaryDirectory.appendingPathComponent("opd-subprocess-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: dir) }
        let script = dir.appendingPathComponent("builder.py")
        try builder.write(to: script, atomically: true, encoding: .utf8)
        setenv("OPD_OTA_BUILDER_SCRIPT", script.path, 1)
        setenv("OPD_OTA_BUILDER_ROOT", dir.path, 1)

        try testRunnerDrainsBothStreams()
        try testBuilderProfiles(dir)
        testBuildFailureKeepsTheTail(dir)
        testOutputWithoutLineEnds()
        testEventAfterUnfinishedLine()

        if failures > 0 {
            fputs("FAILED: updater_subprocess_swift_test (\(failures) failures)\n", stderr)
            exit(1)
        }
        print("PASS: updater_subprocess_swift_test (runner + build profiles + build failure + long line + event after unfinished line)")
    }

    private static func testBuilderProfiles(_ dir: URL) throws {
        let profiles = [
            ("26C5035r", OPDUpdaterConstants.pinned26C5035rRootContentSha256),
            ("26C91", OPDUpdaterConstants.pinned26C91RootContentSha256),
        ]
        setenv("OPD_OS_BUILD", "26C91", 1)
        for unknown in [nil, "none", String(repeating: "8", count: 64)] as [String?] {
            let raw = unknown.map { "vroot_content=\($0)" } ?? "vroot=none"
            setenv("OPD_OTA_MOCK_BUILD_INFO", raw, 1)
            check(!OPDLocalBuilderBridge.checkBuilder(rootContentSha256: unknown).ready, "unknown root blocks check")
            do {
                _ = try OPDLocalBuilderBridge.initBuilder()
                check(false, "unknown root must block init")
            } catch OPDUpdaterSysError.stateInvalid { }
            do {
                _ = try build(dir) { _ in }
                check(false, "unknown root must block build")
            } catch OPDUpdaterSysError.stateInvalid { }
        }
        for (profile, digest) in profiles {
            setenv("OPD_OS_BUILD", profile == "26C91" ? "26C5035r" : "26C91", 1)
            setenv("OPD_EXPECT_BUILD", profile, 1)
            setenv("OPD_OTA_MOCK_BUILD_INFO", "vroot_content=\(digest.uppercased())", 1)
            let result = OPDLocalBuilderBridge.checkBuilder(rootContentSha256: digest)
            check(result.ready && result.detail == profile, "check uses \(profile): \(result.detail)")
            let initialized = try OPDLocalBuilderBridge.initBuilder()
            check(initialized.trimmingCharacters(in: .whitespacesAndNewlines) == profile, "init uses \(profile)")
            testBuildSurvivesLargeStderr(dir)
        }
        let root = OPDUpdaterConstants.pinned26C91RootContentSha256
        setenv("OPD_TEST_CHECK_RC", "3", 1)
        check(!OPDLocalBuilderBridge.checkBuilder(rootContentSha256: root).ready, "check exited unsuccessfully")
        unsetenv("OPD_TEST_CHECK_RC")
        setenv("OPD_TEST_INVALID_CHECK", "1", 1)
        check(!OPDLocalBuilderBridge.checkBuilder(rootContentSha256: root).ready, "malformed builder result")
        unsetenv("OPD_TEST_INVALID_CHECK")
    }

    private static func testRunnerDrainsBothStreams() throws {
        let code = "import signal,sys; signal.alarm(10); sys.stderr.write('e'*300000); sys.stderr.flush(); sys.stdout.write('o'*300000)"
        let res = try OPDProcessRunner.run("/usr/bin/python3", ["-c", code])
        check(res.exitCode == 0, "child finished: \(res.exitCode)")
        check(res.stdout == String(repeating: "o", count: 300_000), "stdout is complete and separate: \(res.stdout.count)")
        check(res.stderr == String(repeating: "e", count: 300_000), "stderr is complete and separate: \(res.stderr.count)")
    }

    private static func build(_ dir: URL, onProgress: @escaping (OPDProgressEvent) -> Void) throws -> String {
        try OPDLocalBuilderBridge.buildFromSourceTarball(
            rootContentSha256: OPDSystemProbe.readBuildInfo().vrootContent,
            tarballURL: dir.appendingPathComponent("source.tar.gz"), unixnuCommit: "", outDir: dir, onProgress: onProgress
        ).kernelArgs
    }

    private static func testBuildSurvivesLargeStderr(_ dir: URL) {
        var stages: [String] = []
        do {
            let args = try build(dir) { stages.append($0.stage) }
            check(args == "a=1", "build result is read: \(args)")
        } catch {
            check(false, "build with a large stderr failed: \(error.localizedDescription.prefix(200))")
        }
        check(stages == ["before", "after"], "progress events around the noise: \(stages)")
    }

    private static func testBuildFailureKeepsTheTail(_ dir: URL) {
        setenv("OPD_TEST_BUILD_FAILS", "1", 1)
        defer { unsetenv("OPD_TEST_BUILD_FAILS") }
        do {
            _ = try build(dir) { _ in }
            check(false, "a failing build must throw")
        } catch OPDUpdaterSysError.commandFailed(_, let rc, let text) {
            check(rc == 3, "exit code: \(rc)")
            check(text.hasSuffix("fatal: the actual reason"), "the last line is kept: \(text.suffix(80))")
            check(text.utf8.count <= 8192 && text.utf8.count > 8000, "the tail is 8 KB: \(text.utf8.count)")
            check(!text.contains("first line") && !text.contains("\"progress\""), "old lines and progress events are left out")
        } catch {
            check(false, "unexpected error: \(error)")
        }
    }

    private static func testOutputWithoutLineEnds() {
        var output = OPDBuilderOutput()
        for _ in 0..<100 { _ = output.append(Data(repeating: UInt8(ascii: "."), count: 4096)) }
        _ = output.append(Data("end".utf8))
        check(output.diagnostics.utf8.count == 8192 && output.diagnostics.hasSuffix("end"), "an endless line keeps its tail")
    }

    private static func testEventAfterUnfinishedLine() {
        func event(_ message: String) -> String {
            #"{"bytesDone": 0, "bytesTotal": 0, "fraction": 0.5, "message": "\#(message)", "stage": "s", "type": "progress"}"# + "\n"
        }
        var output = OPDBuilderOutput()
        let events = output.append(Data(("linking {\"x\"} 50%" + event(#"a {\"b\"}"#) + event("plain") + "{\"note\": 1}\n").utf8))
        check(events.map(\.message) == [#"a {"b"}"#, "plain"], "the event after unfinished text is reported: \(events.map(\.message))")
        check(output.diagnostics == "linking {\"x\"} 50%\n{\"note\": 1}", "the text itself is kept: \(output.diagnostics)")
    }
}
