// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <Foundation/Foundation.h>
#import <IOKit/pwr_mgt/IOPMLib.h>
#include <notify.h>
#include <os/log.h>
#include <sys/sysctl.h>

#include "OPDPowerStateRelay.h"

namespace opd_power_state {
namespace {

dispatch_queue_t gQueue;
int gWarningToken = NOTIFY_TOKEN_INVALID, gPressureToken = NOTIFY_TOKEN_INVALID;

// powerd has already picked the setting for the battery or the power adapter.
bool relayLowPower() {
    int on = NSProcessInfo.processInfo.lowPowerModeEnabled ? 1 : 0;
    return sysctlbyname(kLowPowerSysctl, nullptr, nullptr, &on, sizeof(on)) == 0;
}

bool relayThermalLevel() {
    int level = 0;
    size_t size = sizeof(level);
    if (sysctlbyname(kThermalLevelSysctl, &level, &size, nullptr, 0) != 0) return false;
    const int want = pressureLevel(level);
    uint64_t published = 0;
    if (want < 0 || notify_get_state(gPressureToken, &published) != NOTIFY_STATUS_OK) return false;
    if (published == static_cast<uint64_t>(want)) return true;
    return notify_set_state(gPressureToken, static_cast<uint64_t>(want)) == NOTIFY_STATUS_OK &&
           notify_post(kOSThermalNotificationPressureLevelName) == NOTIFY_STATUS_OK;
}

// The driver's sysctls may appear after the daemon starts, or never on an older kernel.
void relayFirstState(int triesLeft) {
    const bool lowPower = relayLowPower(), thermal = relayThermalLevel();
    if ((lowPower && thermal) || triesLeft == 0) return;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), gQueue, ^{ relayFirstState(triesLeft - 1); });
}

} // namespace

void start() {
    gQueue = dispatch_queue_create("org.unixnu.opdunlock.power-state", DISPATCH_QUEUE_SERIAL);
    dispatch_async(gQueue, ^{
        (void)NSProcessInfo.processInfo.lowPowerModeEnabled; // Foundation watches the setting from the first read on
        [NSNotificationCenter.defaultCenter addObserverForName:NSProcessInfoPowerStateDidChangeNotification object:nil queue:nil
                                                    usingBlock:^(NSNotification *) {
            dispatch_async(gQueue, ^{ relayLowPower(); });
        }];
        // powerd posts the first one when the driver reports a new level. thermalmonitord sets the second one to nominal when it
        // starts, which would hide a level that is still in force.
        const uint32_t warning = notify_register_dispatch(kIOPMThermalWarningNotificationKey, &gWarningToken, gQueue,
                                                          ^(int) { relayThermalLevel(); });
        const uint32_t pressure = notify_register_dispatch(kOSThermalNotificationPressureLevelName, &gPressureToken, gQueue,
                                                           ^(int) { relayThermalLevel(); });
        if (warning != NOTIFY_STATUS_OK || pressure != NOTIFY_STATUS_OK)
            os_log_error(OS_LOG_DEFAULT, "[power] no thermal notifications (%u, %u)", warning, pressure);
        relayFirstState(12);
    });
}

} // namespace opd_power_state
