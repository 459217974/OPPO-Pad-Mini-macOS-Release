// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <Foundation/Foundation.h>
#include <notify.h>
#include <os/log.h>
#include <sys/sysctl.h>

#include "OPDDisplayStateRelay.h"

namespace opd_display_state {
namespace {

// The driver turns the panel off 40 ms after a black frame when a report is there, and waits up to 2 s for a late one,
// so the relay has a queue that no other work of the daemon holds up.
dispatch_queue_t gQueue;
int gToken = NOTIFY_TOKEN_INVALID;

bool relay(bool starting) {
    uint64_t policy = 0;
    if (notify_get_state(gToken, &policy) != NOTIFY_STATUS_OK) return false;
    int value = valueToWrite(policy, starting);
    return value == kNothing || sysctlbyname(kSysctl, nullptr, nullptr, &value, sizeof(value)) == 0;
}

// The driver counts an off at once only after an on. Its sysctl may appear after the daemon starts, or never on an older
// kernel.
void relayFirst(int triesLeft) {
    if (relay(true) || triesLeft == 0) return;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), gQueue, ^{ relayFirst(triesLeft - 1); });
}

} // namespace

void start() {
    gQueue = dispatch_queue_create("org.unixnu.opdunlock.display-state",
        dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
    dispatch_async(gQueue, ^{
        const uint32_t rc = notify_register_dispatch(kPolicyNotification, &gToken, gQueue, ^(int) { relay(false); });
        if (rc == NOTIFY_STATUS_OK) relayFirst(12);
        else os_log_error(OS_LOG_DEFAULT, "[display-state] no display state from powerd (%u)", rc);
    });
}

} // namespace opd_display_state
