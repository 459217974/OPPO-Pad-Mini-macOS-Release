#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""What is on, or off, from boot, read from the driver source the kernel is built from.

Each of these is a kern.opd2515 sysctl whose initial value is the default; opd-unlockd writes one only when the user has
saved a choice in the control center. Several driver objects lose __mod_init_func at link time, so a default that needed
a constructor there would silently be 0. The values here are constant initializers, apart from gWifi's, whose static
initializer stays in Opd2515Wifi.o and runs with the kernel's own. The policies behind the values have their own host
tests (display, dpout_fault, vt_host, power, fastchg).
"""

from __future__ import annotations

import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PKG = ROOT / "board/opd2515/package"


def source(name: str) -> str:
    return (PKG / name).read_text(encoding="utf-8")


class KernelDefaults(unittest.TestCase):
    def test_auto_refresh_is_on(self) -> None:
        probe = source("Opd2515DpuProbe.cpp")
        self.assertRegex(probe, r"static volatile uint32_t gRefreshMode = opd2515_refresh::kModeOn;")
        self.assertRegex(source("Opd2515RefreshPolicy.h"), r"\n    uint32_t mode = kModeOn;")
        # Nothing writes the setting at boot, so the first decision is started once direct scan-out is live.
        live = probe[probe.index("DIRECT SCANOUT LIVE!"):]
        self.assertLess(live.index("kickRefresh();"), live.index("return true;"))

    def test_dpu_fault_keep_is_on(self) -> None:
        self.assertIn("static volatile uint32_t gFaultKeep = 1u;", source("Opd2515DpuProbe.cpp"))

    def test_wifi_auto_rejoin_is_on(self) -> None:
        self.assertRegex(source("Opd2515Wifi.cpp"), r"volatile bool\s+saQueryOn = true;")

    def test_gpu_recover_is_on_with_a_gpu(self) -> None:
        gpu = source("Opd2515GpuProbe.cpp")
        self.assertRegex(gpu, r"struct GpuRecovery \{\n    volatile uint32_t on = 1u;")
        self.assertIn("GpuRecovery gRec = {};", gpu)
        # 0 wherever no GPU service runs, as opd2515_gpu_recover_set() would refuse 1 there: every way out of the GPU's
        # thread passes cleanup_maps, and without the journal, the ring copy or the CX vote the service runs without it.
        self.assertIn("if (!gRec.journal.jobs || !gRec.savedRing || !gTook.cx) __atomic_store_n(&gRec.on, 0u", gpu)
        thread = gpu[gpu.index("void runGpuProbe(void *arg, wait_result_t) {"):]
        thread = thread[:thread.index("\n}\n")]
        self.assertEqual(thread.count("goto "), thread.count("goto cleanup_maps;"))
        self.assertNotRegex(thread[:thread.index("\ncleanup_maps:\n")], r"\breturn\s*;")
        self.assertRegex(thread, r"\ncleanup_maps:\n    __atomic_store_n\(&gRec\.on, 0u")
        probe = gpu[gpu.index("void opd2515_gpu_probe(void) {"):]
        probe = probe[:probe.index("\n}\n")]
        self.assertLess(probe.index("__atomic_store_n(&gRec.on, 0u"), probe.index("kernel_thread_start"))
        self.assertRegex(probe, r"\} else \{\n        __atomic_store_n\(&gRec\.on, 0u")

    def test_cpu_disk_is_on(self) -> None:
        self.assertIn('extern "C" { volatile uint32_t opd2515_cpu_disk = 1u; }', source("Opd2515ThermalPower.cpp"))

    def test_vt_keep_is_on(self) -> None:
        self.assertRegex(source("qcom_iris/kernel/VtHost.cpp"), r"\nvolatile uint32_t vt_host_keep = 1;")

    def test_vt_anew_is_on(self) -> None:
        self.assertRegex(source("qcom_iris/kernel/VtHost.cpp"), r"\nvolatile uint32_t vt_host_anew = 1;")

    def test_gov_early_without_the_boot_argument(self) -> None:
        self.assertIn("constexpr uint32_t kGovEarlyDefault = 1u;", source("Opd2515PowerProto.h"))
        thermal = source("Opd2515ThermalPower.cpp")
        self.assertRegex(thermal, r"uint32_t early = kGovEarlyDefault;\n\s+\(void\)PE_parse_boot_argn\(\"opd-gov-early\"")

    def test_awake_watchdog_is_off_without_the_boot_argument(self) -> None:
        self.assertIn("constexpr uint32_t kAwakeDefault = 0u;", source("Opd2515SleepGuard.h"))
        self.assertRegex(source("Opd2515Lpm.cpp"), r"uint32_t want = dog::kAwakeDefault;\n\s+\(void\)PE_parse_boot_argn\(\"opd-dog\"")

    def test_fixed_pd_is_limited_to_13_5_w_and_2_a(self) -> None:
        proto = source("Opd2515FastChgProto.h")
        self.assertIn("constexpr uint32_t kPdInputMw = 13500u, kPdMaxMa = 2000u;", proto)
        self.assertIn("return iclUa > cap ? cap : iclUa;", proto)
        # The limit follows the voltage the charger was asked for, which stays at 5 V in a dark wake.
        fixed = source("Opd2515FastChg.cpp")
        fixed = fixed[fixed.index("void applyFixedPdBuck("):]
        fixed = fixed[:fixed.index("\n}\n")]
        self.assertRegex(fixed, r"iclUa = pdFixedIclUa\(plan\.iclUa, __atomic_load_n\(&gFc\.pdOverrideMv")
        self.assertIn("sendSoccpSetSync(kPropIclOrSusp, iclUa,", fixed)
        self.assertNotIn("sendSoccpSetSync(kPropIclOrSusp, plan.iclUa", fixed)


    def test_hot_power_off_ages_readings_by_the_sleep_clock(self) -> None:
        # The system wakes for a few hundred ms per notice while asleep: a reading's age for the 70 C power-off counts the
        # time asleep, or one old hot reading would count again at every wake.
        battery = source("Opd2515Battery.cpp")
        self.assertRegex(battery, r"hotOffRead\(hotOff, vals\[5\], readAt\[5\], oemTempCentiC, readAt\[kPollCount\], sleepClockMs\(\), &hot\)")
        self.assertRegex(battery, r"mach_continuous_time")

    def test_only_macos_display_sleep_turns_the_screen_off(self) -> None:
        # The panel goes off for macOS's display sleep (kern.opd2515.idle_sleep follows the blank); no timer of the driver's
        # own counts idle time.
        self.assertNotIn("idle_display", source("Opd2515HwMon.cpp"))
        self.assertNotRegex(source("Opd2515Buttons.cpp"), r"idleWorker|opd2515_idle_(mode|set_mode|enqueue|status)")
        self.assertIn('regChild(&gOidIdleSleep,   "idle_sleep"', source("Opd2515HwMon.cpp"))

    def test_idle_sleep_follows_macos_from_boot(self) -> None:
        # Display and system sleep as set in System Settings without a write of the sysctl: with idle_sleep at 0 the touch
        # driver would report a user every 45 s and a blank of macOS's display sleep would be lit again.
        self.assertIn("constexpr uint32_t kIdleDefault = kIdleSystem;", source("Opd2515LpmProto.h"))
        thermal = source("Opd2515ThermalPower.cpp")
        listen = thermal[thermal.index("static void sysAnnouncedListen("):]
        listen = listen[:listen.index("\n}\n")]
        self.assertIn("if (IOService::getPMRootDomain()) idleSetDefault();", listen)
        default = thermal[thermal.index("static void idleSetDefault(void) {"):]
        default = default[:default.index("\n}\n")]
        # A write of the sysctl before the default keeps its value.
        self.assertIn("__atomic_compare_exchange_n(&gIdle.chosen, &none, 1u", default)
        self.assertIn("idleSetMode(opd2515_lpm::kIdleDefault)", default)
        write = thermal[thermal.index('extern "C" bool opd2515_idle_sleep_set_mode(uint32_t mode) {'):]
        # An invalid value is refused before it marks the mode as chosen.
        self.assertRegex(write, r"^[^}]*\{\n    if \(mode >= opd2515_lpm::kIdleModes\) return false;\n"
                                r"    __atomic_store_n\(&gIdle\.chosen, 1u, __ATOMIC_RELEASE\);\n    return idleSetMode\(mode\);")

    def test_a_blank_turns_the_panel_off_only_with_macos_display_off(self) -> None:
        # Input of a USB or Bluetooth keyboard or mouse does not reach the touch driver, so its quiet time says nothing
        # about whether somebody uses the tablet. Only the Sleep command's blank turns the panel off without macOS's report.
        proto = source("Opd2515LpmProto.h")
        turns = proto[proto.index("inline bool idleBlankTurnsOff("):]
        turns = turns[:turns.index("\n}\n")]
        self.assertNotIn("sinceInputMs", turns)
        self.assertIn("return noGraphics && sinceOnMs >= kSleepOffOnMs;", turns)
        thermal = source("Opd2515ThermalPower.cpp")
        self.assertNotIn('opd2515_buttons_set_screen_off(1, "idle")', thermal)
        # The Sleep command's blank sends no lock keys: macOS locks as set in System Settings, and the keys would count
        # as user activity and cancel the sleep.
        off = thermal[thermal.index("static void idleScreenOff("):]
        off = off[:off.index("\n}\n")]
        self.assertIn("opd2515_buttons_system_sleep()", off)
        self.assertNotIn("opd2515_buttons_set_screen_off", off)
        # A blank waits for macOS's report in looks kBlankOffWaitMs apart, each from the time of the look before.
        wait = thermal[thermal.index("static void idleBlankLater("):]
        wait = wait[:wait.index("\n}\n")]
        self.assertIn("thread_call_enter_delayed(gIdle.blank, mach_absolute_time() + wait)", wait)

    def body(self, text: str, head: str) -> str:
        # The definition, not a declaration ahead of it.
        at = text.index(head)
        while text[at:text.index("\n", at)].rstrip().endswith(";"):
            at = text.index(head, at + 1)
        part = text[at:]
        return part[:part.index("\n}\n")]

    def test_a_waiting_blank_keeps_its_slot(self) -> None:
        # A wait looks again at the same blank; only a final decision frees the slot (opd2515_lpm::BlankSlot).
        thermal = source("Opd2515ThermalPower.cpp")
        decide = self.body(thermal, "static void idleBlankDecide(")
        self.assertIn("blankSlotPeek(gIdle.waiting, &arms)", decide)
        self.assertIn("blankSlotSettle(gIdle.waiting, blankAt, arms, action)", decide)
        self.assertNotIn("__atomic_exchange_n", decide)
        self.assertIn("if (next != 0u) idleBlankWait(next);", decide)
        self.assertIn("blankSlotArm(gIdle.waiting, blankAt)", self.body(thermal, "static void idleBlankWait("))

    def test_a_panel_off_for_sleep_goes_on_with_macos(self) -> None:
        # The blank into sleep and the driver's sleep turn the panel off like macOS's display off: macOS's on lights it
        # whenever macOS may have turned its display on, also when the driver's own wake does not run.
        thermal = source("Opd2515ThermalPower.cpp")
        buttons = source("Opd2515Buttons.cpp")
        sleep = self.body(buttons, 'extern "C" bool opd2515_buttons_system_sleep(')
        self.assertIn("gMacOffEpoch = __atomic_load_n(&gScreenEpoch, __ATOMIC_ACQUIRE);", sleep)
        self.assertIn("opd2515_buttons::macLightsPanel(", self.body(buttons, 'extern "C" bool opd2515_buttons_follow_mac_display('))
        off = self.body(thermal, "static void idleScreenOff(")
        self.assertIn("idleMacOff();", off)
        self.assertIn("idleMacMayBeOn();", off)
        self.assertIn("if (opd2515_buttons_system_sleep()) idleMacOff();", self.body(thermal, "static int sysSleep("))
        self.assertIn("__atomic_store_n(&gIdle.asked, 1u", self.body(thermal, "static void idleMacOff("))
        capability = self.body(thermal, "static IOReturn sysCapability(")
        self.assertIn("idleMacMayBeOn();", capability[capability.index("if (graphics)"):])
        announced = self.body(thermal, "static IOReturn sysAnnounced(")
        self.assertIn("idleMacMayBeOn();", announced[announced.index("kIOMessageSystemWillNotSleep ||"):])
        self.assertIn("idleMacMayBeOn();", self.body(thermal, "static void idleOnSignal("))
        self.assertIn("idleMacMayBeOn();", self.body(thermal, "static void sysScreenOn("))
        may = self.body(thermal, "static void idleMacMayBeOn(")
        self.assertIn("gSys.wakeDue", may)
        self.assertIn("thread_call_enter(gIdle.relight)", may)
        self.assertIn("opd2515_lpm::macRelights(", self.body(thermal, "static void idleRelight("))

if __name__ == "__main__":
    unittest.main()
