#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Source checks for the WPSS vote wiring in Opd2515Rproc.cpp.

The decisions live in Opd2515WpssProto.h (OpdWpssBootBits, OpdWpssVotes) and are tested by tests/wifi_host_test.cpp.
These checks cut the calling functions out of the .cpp file and pin where those helpers are used.
"""

from __future__ import annotations

import unittest
from pathlib import Path

PKG = Path(__file__).resolve().parents[1] / "board/opd2515/package"


def function_body(source: str, signature: str) -> str:
    start = source.index(signature)
    depth = 0
    for i in range(source.index("{", start), len(source)):
        if source[i] == "{":
            depth += 1
        elif source[i] == "}":
            depth -= 1
            if depth == 0:
                return source[start:i + 1]
    raise AssertionError(f"unbalanced braces after {signature}")


class WpssVoteWiringTests(unittest.TestCase):
    rproc = (PKG / "Opd2515Rproc.cpp").read_text(encoding="utf-8")

    def test_votes_are_released_only_through_the_tracker(self) -> None:
        drop = function_body(self.rproc, "void dropWpssVotes() {")
        self.assertIn("if (!gWpssVotes.drop()) return;", drop)
        rest = self.rproc.replace(drop, "")
        self.assertNotIn("voteWpssRails(0, 0)", rest)
        lines = rest.splitlines()
        releases = [i for i, line in enumerate(lines) if 'voteBcm("CE0", gCe0.address, false);' in line]
        self.assertTrue(releases)
        for i in releases:  # what is left is the ADSP's own release, next to its rails
            self.assertIn("voteAdspRails(0, 0);", "\n".join(lines[max(0, i - 2):i + 1]), lines[i])

    def test_every_failed_start_after_the_vote_drops_it(self) -> None:
        start = function_body(self.rproc, "bool startWpssFirmware() {")
        taken = start.index('if (gWpssVotes.take()) voteBcm("CE0", gCe0.address, true);')
        failing = start[taken:start.index("WPSS READY")]
        wait = failing.index("const bool ready = waitUntil(8000")
        failing = failing[:wait] + failing[failing.index("});", wait):]  # the boot wait's own return false
        returns = failing.count("return false;")
        self.assertGreaterEqual(returns, 5)  # AOSS open, AOSS wait, auth/load, AUTH_AND_RESET, boot FAILED
        self.assertEqual(failing.count("dropWpssVotes();"), returns)

    def test_no_handover_release_between_the_vote_and_the_snapshot(self) -> None:
        start = function_body(self.rproc, "bool startWpssFirmware() {")
        guard = start.index("e.handedOver = true;")
        taken = start.index("gWpssVotes.take()")
        snapshot = start.index("OpdWpssBootBits boot(e.slaveBits);")
        reopened = start.index("e.handedOver = e.staleWord = !boot.fresh;")
        reset = start.index("QCOM_SCM_PAS_AUTH_AND_RESET")
        self.assertLess(guard, taken)
        self.assertLess(snapshot, reopened)
        self.assertLess(reopened, reset)
        self.assertNotIn("e.handedOver = false;", start[guard:reopened])

    def test_missed_zero_reports_the_first_new_value(self) -> None:
        start = function_body(self.rproc, "bool startWpssFirmware() {")
        wait = start[start.index("const bool ready = waitUntil(8000"):start.index("WPSS boot FAILED")]
        first = wait[wait.index("if (boot.missedClear) {"):]
        first = first[:first.index("}")]
        self.assertIn("opd_wifi_fault_note(", first)
        self.assertIn("dumpEdgeFatal(e);", first)
        self.assertIn("serviceEdgeSmp2p(e);", first)
        service = function_body(self.rproc, "void serviceEdgeSmp2p(EdgeState &e) {")
        self.assertIn("dumpEdgeFatal(e);", service)

    def test_stop_drops_the_votes(self) -> None:
        stop = function_body(self.rproc, "void runWpssStop() {")
        self.assertLess(stop.index("QCOM_SCM_PAS_SHUTDOWN"), stop.index("dropWpssVotes();"))
        restart = function_body(self.rproc, "void runWpssRestart() {")
        self.assertLess(restart.index("runWpssStop();"), restart.index("startWpssFirmware();"))
        service = function_body(self.rproc, "void serviceEdgeSmp2p(EdgeState &e) {")
        self.assertRegex(service, r"OPD_EDGE_WPSS && \(val & kSmp2pHandover\) && !e\.handedOver\) \{\s+"
                                  r"e\.handedOver = true;\s+dropWpssVotes\(\);")


if __name__ == "__main__":
    unittest.main()
