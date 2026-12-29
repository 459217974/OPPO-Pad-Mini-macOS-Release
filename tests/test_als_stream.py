#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the HID report interval and ambient-light stream with a controlled scheduler."""
from __future__ import annotations

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PACKAGE = ROOT / "board/opd2515/package"


def cut(text: str, start: str, stop: str) -> str:
    if text.count(start) != 1:
        raise ValueError(f"expected one {start!r}")
    i = text.index(start)
    return text[i:text.index(stop, i)]


def function(text: str, start: str) -> str:
    return cut(text, start, "\n}") + "\n}"


def stream_code() -> str:
    hid = (PACKAGE / "Opd2515AmbientLight.cpp").read_text(encoding="utf-8")
    sns = (PACKAGE / "Opd2515Sensors.cpp").read_text(encoding="utf-8")
    packet = cut(sns, "static void handleSnsQmiData(", "processAlsReading(sl.lastVals")
    # Keep the packet snapshot and its matching call site together.
    return "\n".join([
        cut(hid, 'extern "C" void opd2515_sensors_set_als_interval(', ";") + ";",
        cut(hid, "IOService *gAls;", "IOHIDEvent *currentEvent("),
        cut(hid, "void queueLatest()", "bool number("),
        "struct Light : IOHIDEventService {",
        cut(hid, "    IOReturn setProperties(", "\n    }"), "    }\n};",
        cut(hid, "static void storeLux(", 'extern "C" void opd2515_als_hid_register('),
        "void allocateWorker() {",
        *(line for line in hid.splitlines() if "gStreamCall = thread_call_allocate(" in line),
        "}",
        cut(sns, "static IOLock *gAlsLock", 'extern "C" int opd2515_sensors_lid_closed('),
        function(sns, "static bool alsWanted()"),
        function(sns, "static void processAlsReading("),
        cut(sns, "static void setAlsStream(", "static void printStatus()"),
        function(sns, 'extern "C" void opd2515_sensors_set_sleep('),
        function(sns, 'extern "C" void opd2515_sensors_set_als_interval('),
        "void reading(int32_t milliLux) {",
        "    constexpr int match = kKindLight;",
        *(line for line in packet.splitlines() if "const uint32_t alsEpoch =" in line),
        "    " + cut(packet, "processAlsReading(milliLux,", ";") + ";",
        "}",
    ])


class AmbientLightStreamTests(unittest.TestCase):
    def test_stream(self) -> None:
        cxx = shutil.which("clang++") or shutil.which("g++")
        self.assertIsNotNone(cxx, "no C++ compiler")
        with tempfile.TemporaryDirectory() as td:
            (Path(td) / "als_stream.inc").write_text(stream_code(), encoding="utf-8")
            exe = Path(td) / "als_stream_host_test"
            build = subprocess.run(
                [cxx, "-std=c++17", "-Wall", "-Wextra", "-O1", "-fsanitize=address,undefined",
                 "-fno-sanitize-recover=all", "-I", td, "-I", str(PACKAGE),
                 str(ROOT / "tests/als_stream_host_test.cpp"), "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(build.returncode, 0, build.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
