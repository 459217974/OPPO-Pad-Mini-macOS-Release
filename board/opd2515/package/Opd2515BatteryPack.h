// SPDX-License-Identifier: BSD-2-Clause-Patent
// "BatteryData" of the battery pack: what powerd (macOS 27.3) judges the battery's health by.
// No kernel dependency: shared by Opd2515Battery.cpp and tests/battery_host_test.cpp.

#pragma once

#include <stdint.h>

namespace opd2515_battery {

// powerd files its health record under the pack's serial number and gives up without one. The firmware
// reports none, and the tablet has a single built-in pack, so any name does that is the same at every start.
// yzddmr6/onepluspad-2pro-macos found that powerd takes 17 or 18 characters for an Apple serial number with a date in it.
constexpr char kPackSerial[] = "OPD2515-BATTERY-INTERNAL";
static_assert(sizeof(kPackSerial) - 1 != 17 && sizeof(kPackSerial) - 1 != 18, "powerd would read a date from the serial number");

struct PackReading {
    int64_t percent;
    int64_t mv;
    int64_t ma;             // positive = charging
    int64_t centiC;
    int64_t remainingMah;
    int64_t fullMah;
    int64_t designMah;
    int64_t cycles;
    bool    full;
};

// Same limits as the power source's own Temperature: the firmware also answers with placeholder values.
constexpr bool packTemperatureValid(int64_t centiC) { return centiC > -2000 && centiC < 8000; }

// FullyCharged of the pack stands beside StateOfCharge, the real percentage. The power source's own flag stays set while
// the shown percentage is held at 100 and the battery runs down on the charger, so it does not fit here.
constexpr bool packFull(bool firmwareSaysFull, int64_t percent) { return firmwareSaysFull || percent >= 100; }

// `put` takes (key, int64_t) and (key, const char *).
template <class Put>
void describePack(const PackReading &r, Put &&put) {
    put("Serial", static_cast<const char *>(kPackSerial));
    if (packTemperatureValid(r.centiC)) {
        put("Temperature", r.centiC);
        put("VirtualTemperature", r.centiC);
    }
    put("Voltage", r.mv);
    put("AverageCurrent", r.ma);
    put("InstantAmperage", r.ma);
    put("StateOfCharge", r.percent);
    put("FullyCharged", static_cast<int64_t>(r.full ? 1 : 0));
    put("RemainingCapacity", r.remainingMah);
    put("AppleRawCurrentCapacity", r.remainingMah);
    // In here MaxCapacity is mAh, not the 100 % of the power source itself.
    put("MaxCapacity", r.fullMah);
    put("FullChargeCapacity", r.fullMah);
    put("NominalChargeCapacity", r.fullMah);
    put("AppleRawMaxCapacity", r.fullMah);
    put("DesignCapacity", r.designMah);
    put("CycleCount", r.cycles);
    // The firmware reports neither of these: 1000 cycles is Apple's figure for MacBook batteries, 0 means no fault.
    put("DesignCycleCount9C", static_cast<int64_t>(1000));
    put("PermanentFailureStatus", static_cast<int64_t>(0));
}

} // namespace opd2515_battery
