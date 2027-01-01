// SPDX-License-Identifier: BSD-2-Clause-Patent
// Exercise the panel's published sample and its automatic refresh on entry.
#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#include <sys/sysctl.h>
#include <initializer_list>
#include "Opd2515TelemetryProto.h"

enum class Reply { Online, Offline, BasicError, DetailError, Short, BadVersion, NoDevices };
static Reply reply;
static unsigned queries;

static int fixtureRead(const char *key, void *data, size_t *size, void *, size_t) {
    if (!strcmp(key, "kern.opd2515.telemetry")) {
        if (reply == Reply::BasicError || *size != sizeof(Opd2515CoreTelemetryV1)) return -1;
        auto *core = static_cast<Opd2515CoreTelemetryV1 *>(data);
        core->abiVersion = OPD_TELEMETRY_ABI_VERSION;
        core->subsysCount = reply == Reply::NoDevices ? 0 : 1;
        return 0;
    }
    if (strcmp(key, "kern.opd2515.subsystems") || *size != sizeof(Opd2515SubsysSnapshotV1)) return -1;
    ++queries;
    if (reply == Reply::DetailError) return -1;
    if (reply == Reply::Short) --*size;
    auto *detail = static_cast<Opd2515SubsysSnapshotV1 *>(data);
    detail->abiVersion = OPD_TELEMETRY_ABI_VERSION + (reply == Reply::BadVersion);
    if (reply == Reply::NoDevices) return 0;
    detail->count = 1;
    strcpy(detail->entries[0].id, "wifi");
    strcpy(detail->entries[0].summary, reply == Reply::Online ? "connected" : "offline");
    return 0;
}

#define sysctlbyname fixtureRead
#define CACurrentMediaTime() 20.0
#include "../tools/tablet/OPDTouchControl/OPDTelemetryBridge.mm"
#undef CACurrentMediaTime
#undef sysctlbyname

@interface TestBridge : OPDTelemetryBridge
@end

@implementation TestBridge
- (void)refreshIpsCacheIfNeededWithUptimeMs:(uint64_t)uptimeMs force:(BOOL)force {}
- (NSArray<NSNumber *> *)sampleCpuUsageWithTotal:(double *)total { return @[]; }
- (void)sampleNetEn0Rx:(double *)rx tx:(double *)tx {}
@end

static unsigned failures;
static void expect(bool ok, const char *message) {
    if (!ok) {
        fprintf(stderr, "FAIL %s\n", message);
        ++failures;
    }
}

int main() {
    @autoreleasepool {
        TestBridge *bridge = [TestBridge new];
        __block NSArray<OPDSubsysEntry *> *published = nil;
        bridge.onSampleUpdated = ^(OPDCoreTelemetrySample *, NSArray<OPDSubsysEntry *> *entries) {
            published = entries;
        };
        reply = Reply::Online;
        [bridge sampleNowIncludeSubsystems:YES];
        expect([published.firstObject.summary isEqual:@"connected"], "initial reading");
        reply = Reply::Offline;
        [bridge sampleNowIncludeSubsystems:NO];
        expect(queries == 1, "basic polling must not query the registry");
        expect(published && !published.count, "basic reading must not publish stale details");

        [bridge startPollingWithInterval:30 includeSubsystems:YES];
        __block bool drained = false;
        dispatch_async(dispatch_get_main_queue(), ^{ drained = true; });
        for (int i = 0; i < 100 && !drained; ++i)
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
        [bridge stopPolling];
        expect(drained && queries == 2 && [published.firstObject.summary isEqual:@"offline"],
               "returning to overview must refresh missing details immediately");

        for (auto error : {Reply::BasicError, Reply::DetailError, Reply::Short, Reply::BadVersion, Reply::NoDevices}) {
            reply = Reply::Online;
            [bridge sampleNowIncludeSubsystems:YES];
            expect([published.firstObject.summary isEqual:@"connected"], "valid reading after failure");
            reply = error;
            [bridge sampleNowIncludeSubsystems:YES];
            expect(published && !published.count && !bridge.latestSubsystems.count,
                   "missing or invalid data must not preserve a previous status");
            expect(bridge.latestSample.kernelAvailable == (error != Reply::BasicError), "core availability");
            expect(bridge.latestSample.subsysCount == (error != Reply::BasicError && error != Reply::NoDevices),
                   "registry count comes from the core sample");
        }
    }
    if (failures) return 1;
    puts("PASS: panel_subsystems_host_test");
    return 0;
}
