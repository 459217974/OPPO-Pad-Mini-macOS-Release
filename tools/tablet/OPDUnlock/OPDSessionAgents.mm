// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <SystemConfiguration/SystemConfiguration.h>
#include <os/log.h>
#include <unistd.h>

#include "OPDSessionAgents.h"
#include "OPDUnlockSystem.h"

namespace opd_session_agents {

bool isLockedOnConsole(id sessions, uint32_t uid) {
    if (![sessions isKindOfClass:NSArray.class]) return false;
    for (NSDictionary *session in (NSArray *)sessions) {
        if (![session isKindOfClass:NSDictionary.class]) continue;
        NSNumber *user = session[@"kCGSSessionUserIDKey"];
        NSNumber *onConsole = session[@"kCGSSessionOnConsoleKey"], *locked = session[@"CGSSessionScreenIsLocked"];
        if ([user isKindOfClass:NSNumber.class] && user.unsignedIntValue == uid &&
            [onConsole isKindOfClass:NSNumber.class] && onConsole.boolValue &&
            [locked isKindOfClass:NSNumber.class] && locked.boolValue) return true;
    }
    return false;
}

namespace {

// All of this is used on gQueue only.
dispatch_queue_t gQueue;
SCDynamicStoreRef gStore;
Watch gWatch;
uint64_t gRound = 0;

uint32_t consoleUid() {
    uid_t uid = 0;
    NSString *user = CFBridgingRelease(SCDynamicStoreCopyConsoleUser(gStore, &uid, nullptr));
    return user.length && ![user isEqualToString:@"loginwindow"] ? uid : 0;
}

bool isLocked(uint32_t uid) {
    const io_registry_entry_t root = IORegistryGetRootEntry(kIOMainPortDefault);
    id sessions = CFBridgingRelease(IORegistryEntryCreateCFProperty(root, CFSTR("IOConsoleUsers"), kCFAllocatorDefault, 0));
    IOObjectRelease(root);
    return isLockedOnConsole(sessions, uid);
}

void startAgents() {
    const std::string where = domain(gWatch.uid());
    std::string disabled;
    (void)opd_unlock_sys::runTask(@"/bin/launchctl", @[@"print-disabled", @(where.c_str())], nil, &disabled);
    for (size_t i = 0; i < kAgentCount; ++i) {
        if (!gWatch.wants(i)) continue;
        const Agent &agent = kAgents[i];
        if (access(agent.plist, F_OK) != 0 || isDisabled(disabled, agent.label)) {
            gWatch.settle(i);
            continue;
        }
        const std::string target = where + "/" + agent.label;
        const bool ok = opd_unlock_sys::runTask(@"/bin/launchctl", @[@"kickstart", @(target.c_str())], nil, nullptr);
        if (ok) gWatch.settle(i);
        else gWatch.failed(i);
        if (ok || !gWatch.wants(i)) {
            os_log(OS_LOG_DEFAULT, "[session-agents] locked session, start %{public}s ok=%d", target.c_str(), (int)ok);
        }
    }
}

void look(uint64_t round) {
    @autoreleasepool {
        if (round != gRound) return;
        gWatch.looked();
        if (isLocked(gWatch.uid())) startAgents();
        if (const int delay = gWatch.nextDelay()) {
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delay * static_cast<int64_t>(NSEC_PER_SEC)), gQueue, ^{ look(round); });
        }
    }
}

void consoleChanged() {
    const uint32_t before = gWatch.uid();
    const bool begins = gWatch.consoleChanged(consoleUid());
    if (gWatch.uid() != before) ++gRound; // ends the looks for the user before
    if (begins) look(gRound);
}

} // namespace

void start() {
    gQueue = dispatch_queue_create("org.unixnu.opdunlock.session-agents", DISPATCH_QUEUE_SERIAL);
    dispatch_async(gQueue, ^{
        gStore = SCDynamicStoreCreate(kCFAllocatorDefault, CFSTR("org.unixnu.opd-unlockd.session-agents"),
                                      [](SCDynamicStoreRef, CFArrayRef, void *) { consoleChanged(); }, nullptr);
        NSString *key = CFBridgingRelease(SCDynamicStoreKeyCreateConsoleUser(kCFAllocatorDefault));
        if (!gStore || !SCDynamicStoreSetNotificationKeys(gStore, (__bridge CFArrayRef)@[key], nullptr) ||
            !SCDynamicStoreSetDispatchQueue(gStore, gQueue)) {
            os_log_error(OS_LOG_DEFAULT, "[session-agents] console users are not reported: %{public}s", SCErrorString(SCError()));
        }
        // Somebody can be on the console already when this daemon starts.
        consoleChanged();
    });
}

} // namespace opd_session_agents
