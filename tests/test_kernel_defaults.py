#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The settings that are on from boot, read from the driver source the kernel is built from.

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
        # Off again wherever the GPU service does not come up, as opd2515_gpu_recover_set() would refuse 1 there.
        self.assertIn("if (!gRec.journal.jobs || !gRec.savedRing || !gTook.cx) __atomic_store_n(&gRec.on, 0u", gpu)
        self.assertIn("if (!ok || mode < 7) __atomic_store_n(&gRec.on, 0u", gpu)
        probe_start = gpu[gpu.index("void opd2515_gpu_probe(void) {"):]
        self.assertLess(probe_start.index("__atomic_store_n(&gRec.on, 0u"), probe_start.index("kernel_thread_start"))

    def test_cpu_disk_is_on(self) -> None:
        self.assertIn('extern "C" { volatile uint32_t opd2515_cpu_disk = 1u; }', source("Opd2515ThermalPower.cpp"))

    def test_vt_keep_is_on(self) -> None:
        self.assertRegex(source("qcom_iris/kernel/VtHost.cpp"), r"\nvolatile uint32_t vt_host_keep = 1;")

    def test_gov_early_without_the_boot_argument(self) -> None:
        self.assertIn("constexpr uint32_t kGovEarlyDefault = 1u;", source("Opd2515PowerProto.h"))
        thermal = source("Opd2515ThermalPower.cpp")
        self.assertRegex(thermal, r"uint32_t early = kGovEarlyDefault;\n\s+\(void\)PE_parse_boot_argn\(\"opd-gov-early\"")

    def test_fixed_9v_pd_is_limited_to_13_5_w(self) -> None:
        proto = source("Opd2515FastChgProto.h")
        self.assertIn("constexpr uint32_t kPd9vMaxMa = 1500u;", proto)
        self.assertIn("return (busMv == 9000u && iclUa > cap) ? cap : iclUa;", proto)
        # The limit follows the voltage the charger was asked for, which stays at 5 V in a dark wake.
        fixed = source("Opd2515FastChg.cpp")
        fixed = fixed[fixed.index("void applyFixedPdBuck("):]
        fixed = fixed[:fixed.index("\n}\n")]
        self.assertRegex(fixed, r"iclUa = pdFixedIclUa\(plan\.iclUa, __atomic_load_n\(&gFc\.pdOverrideMv")
        self.assertIn("sendSoccpSetSync(kPropIclOrSusp, iclUa,", fixed)
        self.assertNotIn("sendSoccpSetSync(kPropIclOrSusp, plan.iclUa", fixed)


if __name__ == "__main__":
    unittest.main()
