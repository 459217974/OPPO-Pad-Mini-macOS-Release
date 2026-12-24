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
        testBuildSurvivesLargeStderr(dir)
        testBuildFailureKeepsTheTail(dir)
        testOutputWithoutLineEnds()
        testEventAfterUnfinishedLine()

        if failures > 0 {
            fputs("FAILED: updater_subprocess_swift_test (\(failures) failures)\n", stderr)
            exit(1)
        }
        print("PASS: updater_subprocess_swift_test (runner + build + build failure + long line + event after unfinished line)")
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
