// SPDX-License-Identifier: BSD-2-Clause-Patent
// What opd-unlockd passes on between macOS and the power driver. The kernel is not told about Low Power Mode, and
// ProcessInfo.thermalState comes from a notification whose level thermalmonitord reads from Apple's own sensors.
#pragma once
#include <libkern/OSThermalNotification.h>

namespace opd_power_state {

constexpr char kLowPowerSysctl[] = "kern.opd2515.low_power";
constexpr char kThermalLevelSysctl[] = "kern.opd2515.thermal_level";

// The driver's level 0..3 as macOS states it; ProcessInfo shows nominal, fair, serious and critical. Moderate and Heavy are both
// fair. -1: not a level.
constexpr int pressureLevel(int driverLevel) {
    return driverLevel == 0 ? kOSThermalPressureLevelNominal
         : driverLevel == 1 ? kOSThermalPressureLevelModerate
         : driverLevel == 2 ? kOSThermalPressureLevelTrapping
         : driverLevel == 3 ? kOSThermalPressureLevelSleeping : -1;
}

void start();

} // namespace opd_power_state
