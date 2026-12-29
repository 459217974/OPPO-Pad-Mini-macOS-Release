# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the direct pointer policy with real dispatch, real HID encoders and a recording gate."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

here = Path(__file__).resolve().parent
src = here.parent / "board/opd2515/package"
hid = (src / "Opd2515TouchHid.cpp").read_text()
hw = (src / "Opd2515HwMon.cpp").read_text()


def body(text, name, indent=""):
    start = text.index("\n" + indent + name) + 1
    end = text.index("\n" + indent + "}\n", start)
    return text[start:end] + "\n" + indent + "}\n"


def block(start, end):
    begin = hid.index(start)
    return hid[begin:hid.index(end, begin)]


def declaration(name):
    return next(line for line in hid.splitlines() if name in line and "=" in line)


def generate(out):
    reports = next(line for line in hid.splitlines() if "    uint8_t getLastTpButtons() const" in line) + "\n"
    reports += body(hid, "bool sendTouchFrame(", "    ")
    for name in ["sendTouchCancelFrame", "sendMouseReport", "sendTrackpadReport", "sendMouseFrame"]:
        reports += body(hid, "void " + name + "(", "    ")
    (out / "reports.inc").write_text(reports)
    policy = declaration("volatile uint32_t opd2515_touch_pointer_first") + "\n"
    if 'regSetting(&gOidTouchPointerFirst, "touch_pointer_first", &opd2515_touch_pointer_first, 1,' not in hw:
        raise RuntimeError("expected a bounded pointer switch")
    policy += body(hw, "static int sysctlSetting(")
    policy += body(hid, 'extern "C" void opd2515_kbd_get_direct_rects(')
    policy += block("static void resetGestureAndReleaseTrackpad() {", "void dispatchTouchSink(void *) {")
    policy += body(hid, "void dispatchTouchSink(void *) {").replace(
        '__asm__ volatile("dmb ish" ::: "memory");', '__atomic_thread_fence(__ATOMIC_SEQ_CST);')
    policy += block("enum PtrOp : uint8_t {", "constexpr uint32_t kPtrQueueCap")
    policy += declaration("static PtrMultiSlot gExecMulti") + "\n"
    policy += body(hid, "static void execOnePtrAction(")
    policy += body(hid, "static void execMultiPtrAction(")
    (out / "policy.inc").write_text(policy)


class TouchLandingTests(unittest.TestCase):
    def test_direct_landing(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        self.assertIsNotNone(cxx)
        with tempfile.TemporaryDirectory() as temp:
            out = Path(temp)
            generate(out)
            binary = out / "touch_land"
            subprocess.run([cxx, "-std=c++17", "-O1", "-Wall", "-Wextra", "-Werror", "-UNDEBUG",
                            "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined",
                            "-I", str(src), "-I", temp, str(here / "touch_land_host_test.cpp"),
                            "-o", str(binary)], check=True)
            result = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("PASS touch landing", result.stdout)


if __name__ == "__main__":
    unittest.main()
