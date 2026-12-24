// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for tools/tablet/OPDPenBridge/main.m: the pen pressure is cleared at launch and whenever the reports that
// would end a stroke cannot arrive (Bluetooth off, pen disconnected, pen docked on the charger).
#import <Cocoa/Cocoa.h>
#import <CoreBluetooth/CoreBluetooth.h>
#import <objc/runtime.h>
#include <sys/sysctl.h>

static NSMutableArray<NSString *> *gPenCtrl;
static const char *gChargerStatus = "";

static int mockSysctl(const char *name, void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
    if (newp && strcmp(name, "kern.opd2515_pen_ctrl") == 0) {
        [gPenCtrl addObject:[[NSString alloc] initWithBytes:newp length:newlen encoding:NSUTF8StringEncoding]];
        return 0;
    }
    if (oldp && strcmp(name, "kern.opd2515_penchg_status") == 0) {
        *oldlenp = strlcpy(oldp, gChargerStatus, *oldlenp);
        return 0;
    }
    return newp ? 0 : -1;
}

#define sysctlbyname mockSysctl
#define main penBridgeMain
#include "../tools/tablet/OPDPenBridge/main.m"
#undef main
#undef sysctlbyname

@implementation OPDPenHUD
+ (instancetype)shared { return nil; }
- (void)showState:(OPDPenHUDState)state title:(NSString *)title subtitle:(NSString *)subtitle
          battery:(NSInteger)batteryPct duration:(NSTimeInterval)duration {
    (void)state; (void)title; (void)subtitle; (void)batteryPct; (void)duration;
}
- (void)hide {}
@end

@interface FakeCentral : NSObject
@property (assign) CBManagerState state;
@end
@implementation FakeCentral
@end

static int gFailures = 0;

static void expectCleared(const char *what, BOOL cleared) {
    if ([gPenCtrl containsObject:@"press 0"] != cleared) {
        fprintf(stderr, "FAIL: %s: pen_ctrl writes: %s\n", what, gPenCtrl.description.UTF8String);
        gFailures++;
    }
    [gPenCtrl removeAllObjects];
}

int main(void) {
    @autoreleasepool {
        (void)penBridgeMain;
        gPenCtrl = [NSMutableArray array];
        // Launch creates a central manager; the test must not reach the host's Bluetooth.
        Class meta = object_getClass([CBCentralManager class]);
        class_replaceMethod(meta, @selector(alloc), imp_implementationWithBlock(^id(id self) { (void)self; return nil; }), "@@:");

        PenBridge *bridge = [PenBridge new];
        gChargerStatus = "att=0 chg=0 soc=50";
        [bridge applicationDidFinishLaunching:[NSNotification notificationWithName:@"launch" object:nil]];
        [bridge.chgTimer invalidate];
        expectCleared("launch", YES);

        FakeCentral *central = [FakeCentral new];
        central.state = CBManagerStatePoweredOff;
        bridge.bleConnected = YES;
        [bridge centralManagerDidUpdateState:(CBCentralManager *)(id)central];
        expectCleared("Bluetooth off", YES);

        [bridge centralManager:(CBCentralManager *)(id)central
            didDisconnectPeripheral:(CBPeripheral *)(id)[NSObject new] error:nil];
        expectCleared("disconnect", YES);

        gChargerStatus = "att=1 chg=1 soc=50";
        [bridge pollChargerStatus];
        expectCleared("dock", YES);

        [bridge pollChargerStatus];
        expectCleared("still docked", NO);
        gChargerStatus = "att=0 chg=0 soc=50";
        [bridge pollChargerStatus];
        expectCleared("undock", NO);
    }
    if (gFailures) return 1;
    printf("PASS: pen_bridge_host_test (pressure cleared at launch, Bluetooth off, disconnect, dock)\n");
    return 0;
}
