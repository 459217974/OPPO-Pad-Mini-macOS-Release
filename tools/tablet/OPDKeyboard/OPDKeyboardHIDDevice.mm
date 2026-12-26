// SPDX-License-Identifier: BSD-2-Clause-Patent

#import "OPDKeyboardHIDDevice.h"
#import <ApplicationServices/ApplicationServices.h>
#import <CoreGraphics/CoreGraphics.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/IOMessage.h>
#import <IOKit/hid/IOHIDManager.h>

#include <dlfcn.h>
#include <math.h>
#include <vector>
#include "OPDBuiltinDisplay.h"
#include "OPDKeyboardHIDCore.h"

@interface OPDKeyboardHIDDevice ()
- (void)attachControlDevice:(IOHIDDeviceRef)dev;
- (void)detachControlDevice:(IOHIDDeviceRef)dev;
- (void)externalKeyboard:(IOHIDDeviceRef)dev added:(BOOL)added;
- (void)handleKeyEvent:(CGEventRef)event type:(CGEventType)type;
- (void)handleTouchReport:(const uint8_t *)report length:(size_t)length;
- (void)handleGestureAction;
@end

static OPDKeyboardHIDDevice *fromContext(void *ctx) { return (__bridge OPDKeyboardHIDDevice *)ctx; }

static void onControlMatched(void *ctx, IOReturn, void *, IOHIDDeviceRef dev) { [fromContext(ctx) attachControlDevice:dev]; }
static void onControlRemoved(void *ctx, IOReturn, void *, IOHIDDeviceRef dev) { [fromContext(ctx) detachControlDevice:dev]; }
static void onKeyboardMatched(void *ctx, IOReturn, void *, IOHIDDeviceRef dev) { [fromContext(ctx) externalKeyboard:dev added:YES]; }
static void onKeyboardRemoved(void *ctx, IOReturn, void *, IOHIDDeviceRef dev) { [fromContext(ctx) externalKeyboard:dev added:NO]; }

static CGEventRef onKeyEvent(CGEventTapProxy, CGEventType type, CGEventRef event, void *ctx) {
    [fromContext(ctx) handleKeyEvent:event type:type];
    return event;
}

static void onTouchReport(void *ctx, IOReturn, void *, IOHIDReportType, uint32_t reportID, uint8_t *report, CFIndex length) {
    if (reportID == 1u && length > 0) [fromContext(ctx) handleTouchReport:report length:(size_t)length];
}

static void onServiceInterest(void *ctx, io_service_t, uint32_t messageType, void *) {
    if (messageType != kIOMessageServicePropertyChange) return;
    OPDKeyboardHIDDevice *device = fromContext(ctx);
    dispatch_async(dispatch_get_main_queue(), ^{ [device handleGestureAction]; });
}

static int intProperty(IOHIDDeviceRef dev, CFStringRef key) {
    int v = 0;
    CFTypeRef ref = IOHIDDeviceGetProperty(dev, key);
    if (ref && CFGetTypeID(ref) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)ref, kCFNumberIntType, &v);
    return v;
}

static BOOL readRegistryNumber(io_service_t service, CFStringRef key, uint32_t *out) {
    if (!service) return NO;
    CFTypeRef ref = IORegistryEntryCreateCFProperty(service, key, kCFAllocatorDefault, 0);
    if (!ref) return NO;
    BOOL ok = CFGetTypeID(ref) == CFNumberGetTypeID() && CFNumberGetValue((CFNumberRef)ref, kCFNumberSInt32Type, out);
    CFRelease(ref);
    return ok;
}

static BOOL isExternalKeyboard(IOHIDDeviceRef dev) {
    NSString *name = nil;
    CFTypeRef ref = IOHIDDeviceGetProperty(dev, CFSTR(kIOHIDProductKey));
    if (ref && CFGetTypeID(ref) == CFStringGetTypeID()) name = (__bridge NSString *)ref;
    return opd_kbd_hid::isExternalKeyboard(intProperty(dev, CFSTR(kIOHIDVendorIDKey)),
                                           intProperty(dev, CFSTR(kIOHIDProductIDKey)), name.UTF8String);
}

static uint64_t registryID(IOHIDDeviceRef dev) {
    uint64_t id = 0;
    io_service_t service = IOHIDDeviceGetService(dev);
    if (service) IORegistryEntryGetRegistryEntryID(service, &id);
    return id;
}

/// The registry ID of the IOHIDEventService that sent the event, 0 for an event that no HID service sent.
/// Both functions are private and looked up at run time, so a system without them reports 0.
static uint64_t hidSenderOf(CGEventRef event) {
    typedef CFTypeRef (*CopyHIDEvent)(CGEventRef);
    typedef uint64_t (*GetSenderID)(CFTypeRef);
    static const CopyHIDEvent copyHIDEvent = (CopyHIDEvent)dlsym(RTLD_DEFAULT, "CGEventCopyIOHIDEvent");
    static const GetSenderID getSenderID = (GetSenderID)dlsym(RTLD_DEFAULT, "IOHIDEventGetSenderID");
    if (!copyHIDEvent || !getSenderID) return 0;
    CFTypeRef hidEvent = copyHIDEvent(event);
    if (!hidEvent) return 0;
    uint64_t sender = getSenderID(hidEvent);
    CFRelease(hidEvent);
    return sender;
}

/// The registry ID of the IOHIDDevice an event service belongs to. The service sits under an IOHIDInterface
/// or directly under the device.
static uint64_t hidDeviceAbove(uint64_t sender) {
    if (sender == 0) return 0;
    io_registry_entry_t entry = IOServiceGetMatchingService(kIOMainPortDefault, IORegistryEntryIDMatching(sender));
    for (int depth = 0; entry && depth <= 4; ++depth) {
        if (IOObjectConformsTo(entry, "IOHIDDevice")) {
            uint64_t id = 0;
            IORegistryEntryGetRegistryEntryID(entry, &id);
            IOObjectRelease(entry);
            return id;
        }
        io_registry_entry_t parent = 0;
        if (IORegistryEntryGetParentEntry(entry, kIOServicePlane, &parent) != KERN_SUCCESS) parent = 0;
        IOObjectRelease(entry);
        entry = parent;
    }
    if (entry) IOObjectRelease(entry);
    return 0;
}

@implementation OPDKeyboardHIDDevice {
    IOHIDManagerRef _controlMgr;
    IOHIDManagerRef _touchMgr;
    IOHIDManagerRef _keyboardMgr;
    IOHIDDeviceRef _control;
    IONotificationPortRef _notifyPort;
    io_object_t _interest;
    io_service_t _service;
    uint32_t _lastActionSeq;
    dispatch_queue_t _ioQueue;
    opd_kbd_hid::TypedKeyboards _typed;
    /// Registry IDs of the keyboards in `_typed`, by device; the removal callback finds them here.
    NSMutableDictionary<NSValue *, NSNumber *> *_keyboardIds;
    /// IOHIDDevice registry ID (0 when none) by event sender; emptied whenever a keyboard comes or goes.
    NSMutableDictionary<NSNumber *, NSNumber *> *_senderDevices;
    CFMachPortRef _keyTap;
    CFRunLoopSourceRef _keyTapSource;
    id _accessibilityObserver;
    opd_kbd_hid::TouchEdgeTracker _edges;
    BOOL _touchOpenFailed;
}

- (instancetype)init {
    self = [super init];
    if (self) {
        dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
        _ioQueue = dispatch_queue_create("org.unixnu.opdkbd.hidio", attr);
        _keyboardIds = [NSMutableDictionary dictionary];
        _senderDevices = [NSMutableDictionary dictionary];
    }
    return self;
}

- (void)start {
    if (_controlMgr) return;
    _touchMgr = [self managerMatching:@{ @(kIOHIDVendorIDKey): @(opd_kbd_hid::kVendorId),
                                         @(kIOHIDProductIDKey): @(opd_kbd_hid::kTouchScreenProductId) }
                              matched:NULL removed:NULL];
    IOHIDManagerRegisterInputReportCallback(_touchMgr, onTouchReport, (__bridge void *)self);
    IOReturn rc = IOHIDManagerOpen(_touchMgr, kIOHIDOptionsTypeNone);
    _touchOpenFailed = rc != kIOReturnSuccess;
    if (_touchOpenFailed) NSLog(@"[kbd-hid] touch screen did not open: 0x%08x", rc);

    _controlMgr = [self managerMatching:@{ @(kIOHIDVendorIDKey): @(opd_kbd_hid::kVendorId),
                                           @(kIOHIDProductIDKey): @(opd_kbd_hid::kControlProductId) }
                                matched:onControlMatched removed:onControlRemoved];
    IOHIDManagerOpen(_controlMgr, kIOHIDOptionsTypeNone);
    for (NSValue *dev in [self devicesOf:_controlMgr]) [self attachControlDevice:(IOHIDDeviceRef)dev.pointerValue];

    // Never opened, because opening a keyboard asks for Input Monitoring. The manager lists the candidates;
    // the key tap tells which of them typed.
    _keyboardMgr = [self managerMatching:@{ @(kIOHIDDeviceUsagePageKey): @(kHIDPage_GenericDesktop),
                                            @(kIOHIDDeviceUsageKey): @(kHIDUsage_GD_Keyboard) }
                                 matched:onKeyboardMatched removed:onKeyboardRemoved];
    for (NSValue *dev in [self devicesOf:_keyboardMgr]) [self externalKeyboard:(IOHIDDeviceRef)dev.pointerValue added:YES];

    // The tap needs Accessibility; once it is granted, the tap starts without a relaunch.
    __weak OPDKeyboardHIDDevice *weakSelf = self;
    _accessibilityObserver = [[NSDistributedNotificationCenter defaultCenter]
        addObserverForName:@"com.apple.accessibility.api" object:nil queue:NSOperationQueue.mainQueue
                usingBlock:^(NSNotification *) {
                    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{
                        [weakSelf updateKeyTap];
                    });
                }];
    [self updateKeyTap];
}

- (void)stop {
    dispatch_sync(_ioQueue, ^{});
    if (_interest) { IOObjectRelease(_interest); _interest = 0; }
    if (_service) { IOObjectRelease(_service); _service = 0; }
    if (_notifyPort) { IONotificationPortDestroy(_notifyPort); _notifyPort = NULL; }
    if (_control) { CFRelease(_control); _control = NULL; }
    for (IOHIDManagerRef *mgr : { &_touchMgr, &_controlMgr, &_keyboardMgr }) {
        if (!*mgr) continue;
        IOHIDManagerUnscheduleFromRunLoop(*mgr, CFRunLoopGetMain(), kCFRunLoopCommonModes);
        if (mgr != &_keyboardMgr) IOHIDManagerClose(*mgr, kIOHIDOptionsTypeNone);
        CFRelease(*mgr);
        *mgr = NULL;
    }
    if (_accessibilityObserver) {
        [[NSDistributedNotificationCenter defaultCenter] removeObserver:_accessibilityObserver];
        _accessibilityObserver = nil;
    }
    _typed.clear();
    [_keyboardIds removeAllObjects];
    [_senderDevices removeAllObjects];
    [self removeKeyTap];
}

- (IOHIDManagerRef)managerMatching:(NSDictionary *)match
                           matched:(nullable IOHIDDeviceCallback)matched
                           removed:(nullable IOHIDDeviceCallback)removed CF_RETURNS_RETAINED {
    IOHIDManagerRef mgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
    IOHIDManagerSetDeviceMatching(mgr, (__bridge CFDictionaryRef)match);
    if (matched) IOHIDManagerRegisterDeviceMatchingCallback(mgr, matched, (__bridge void *)self);
    if (removed) IOHIDManagerRegisterDeviceRemovalCallback(mgr, removed, (__bridge void *)self);
    IOHIDManagerScheduleWithRunLoop(mgr, CFRunLoopGetMain(), kCFRunLoopCommonModes);
    return mgr;
}

- (NSArray<NSValue *> *)devicesOf:(IOHIDManagerRef)mgr {
    NSMutableArray<NSValue *> *out = [NSMutableArray array];
    CFSetRef set = IOHIDManagerCopyDevices(mgr);
    if (!set) return out;
    std::vector<const void *> devices((size_t)CFSetGetCount(set));
    CFSetGetValues(set, devices.data());
    for (const void *dev : devices) [out addObject:[NSValue valueWithPointer:dev]];
    CFRelease(set);
    return out;
}

// -----------------------------------------------------------------------------
// Control device
// -----------------------------------------------------------------------------
- (void)attachControlDevice:(IOHIDDeviceRef)dev {
    if (!_service) [self attachService];
    if (_control) return;
    IOReturn rc = IOHIDDeviceOpen(dev, kIOHIDOptionsTypeNone);
    if (rc == kIOReturnSuccess || rc == kIOReturnExclusiveAccess) {
        _control = (IOHIDDeviceRef)CFRetain(dev);
    }
}

- (void)detachControlDevice:(IOHIDDeviceRef)dev {
    if (_control != dev) return;
    CFRelease(_control);
    _control = NULL;
}

- (void)attachService {
    io_iterator_t iter = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("Opd2515TouchHid"), &iter) != KERN_SUCCESS) return;
    io_service_t svc = 0;
    while (!_service && (svc = IOIteratorNext(iter)) != 0) {
        uint32_t pid = 0;
        if (readRegistryNumber(svc, CFSTR("ProductID"), &pid) && pid == (uint32_t)opd_kbd_hid::kControlProductId) {
            _service = svc;
        } else {
            IOObjectRelease(svc);
        }
    }
    IOObjectRelease(iter);
    if (!_service) return;
    _notifyPort = IONotificationPortCreate(kIOMainPortDefault);
    CFRunLoopAddSource(CFRunLoopGetMain(), IONotificationPortGetRunLoopSource(_notifyPort), kCFRunLoopCommonModes);
    IOServiceAddInterestNotification(_notifyPort, _service, kIOGeneralInterest, onServiceInterest,
                                     (__bridge void *)self, &_interest);
    // The registry keeps the last action across launches of this app; it counts as handled.
    readRegistryNumber(_service, CFSTR("Opd2515GestureActionSeq"), &_lastActionSeq);
}

- (void)handleGestureAction {
    // The driver writes the action before its sequence number, so the number is read first.
    uint32_t seq = 0, action = 0;
    if (!readRegistryNumber(_service, CFSTR("Opd2515GestureActionSeq"), &seq) || seq == _lastActionSeq) return;
    if (!readRegistryNumber(_service, CFSTR("Opd2515GestureAction"), &action)) return;
    _lastActionSeq = seq;
    if (action == opd2515_touch::kGestKeyToggleKeyboard && self.onToggleKeyboardRequested) self.onToggleKeyboardRequested();
}

/// Feature reports go out on a serial queue so a slow driver call never delays drawing.
- (BOOL)sendFeature:(uint8_t)reportID bytes:(const uint8_t *)bytes length:(size_t)length {
    if (!_control) {
        for (NSValue *dev in _controlMgr ? [self devicesOf:_controlMgr] : @[]) [self attachControlDevice:(IOHIDDeviceRef)dev.pointerValue];
        if (!_control) return NO;
    }
    IOHIDDeviceRef dev = (IOHIDDeviceRef)CFRetain(_control);
    NSData *payload = [NSData dataWithBytes:bytes length:length];
    dispatch_async(_ioQueue, ^{
        const uint8_t *p = (const uint8_t *)payload.bytes;
        IOReturn rc = IOHIDDeviceSetReport(dev, kIOHIDReportTypeFeature, reportID, p, (CFIndex)length);
        if (rc != kIOReturnSuccess) {
            // Some transports expect the payload without its leading report ID.
            IOHIDDeviceSetReport(dev, kIOHIDReportTypeFeature, reportID, p + 1, (CFIndex)length - 1);
        }
        CFRelease(dev);
    });
    return YES;
}

- (uint32_t)mode {
    uint32_t mode = 0;
    BOOL ok = readRegistryNumber(_service, CFSTR("Opd2515TouchMode"), &mode) && mode >= 1u && mode <= 4u;
    return ok ? mode : (uint32_t)opd2515_touch::kModeTouch;
}

- (void)setTouchMode:(uint32_t)newMode {
    uint32_t seq = 0;
    readRegistryNumber(_service, CFSTR("Opd2515TouchModeSeq"), &seq);
    uint8_t pkt[opd2515_touch::kTouchCtrlReportLen] = {0};
    if (!opd_kbd_hid::encodeModeOnlyReport(newMode, seq, pkt)) return;
    [self sendFeature:opd2515_touch::kTouchCtrlReportId bytes:pkt length:sizeof(pkt)];
}

// -----------------------------------------------------------------------------
// Keys and direct-touch zones
// -----------------------------------------------------------------------------
- (BOOL)sendInject:(const uint8_t *)pkt {
    return [self sendFeature:opd2515_kbd::kKbdInjectReportId bytes:pkt length:opd2515_kbd::kKbdInjectReportLen];
}

- (BOOL)sendKeyStateMods:(uint8_t)mods keys:(nullable const uint8_t *)keys count:(uint32_t)count {
    uint8_t pkt[opd2515_kbd::kKbdInjectReportLen] = {0};
    opd2515_kbd::encodeKbdSetKeyState(mods, keys, count, pkt);
    return [self sendInject:pkt];
}

- (BOOL)sendConsumerTap:(uint16_t)usage {
    uint8_t pkt[opd2515_kbd::kKbdInjectReportLen] = {0};
    opd2515_kbd::encodeKbdConsumerTap(usage, pkt);
    return [self sendInject:pkt];
}

- (BOOL)clearAllKeys {
    uint8_t pkt[opd2515_kbd::kKbdInjectReportLen] = {0};
    opd2515_kbd::encodeKbdClearAll(pkt);
    return [self sendInject:pkt];
}

- (BOOL)syncPanel:(NSRect)p screen:(NSRect)s rotation:(int32_t)rotationDeg secondary:(BOOL)secondary {
    uint8_t pkt[opd2515_kbd::kKbdInjectReportLen] = {0};
    opd_kbd_hid::encodePanelRect({ p.origin.x, p.origin.y, p.size.width, p.size.height },
                                 { s.origin.x, s.origin.y, s.size.width, s.size.height }, rotationDeg, secondary, pkt);
    return [self sendInject:pkt];
}

- (BOOL)syncLogicalPanelFrame:(NSRect)panelFrame inScreenFrame:(NSRect)screenFrame rotationDeg:(int32_t)rotationDeg {
    return [self syncPanel:panelFrame screen:screenFrame rotation:rotationDeg secondary:NO];
}

- (BOOL)syncSecondaryLogicalPanelFrame:(NSRect)panelFrame inScreenFrame:(NSRect)screenFrame rotationDeg:(int32_t)rotationDeg {
    return [self syncPanel:panelFrame screen:screenFrame rotation:rotationDeg secondary:YES];
}

- (BOOL)clearDirectTouchRect {
    return [self syncPanel:NSZeroRect screen:NSZeroRect rotation:0 secondary:NO];
}

// -----------------------------------------------------------------------------
// Touch edges and external keyboards
// -----------------------------------------------------------------------------
- (BOOL)isTouchScreenReadable { return !_touchOpenFailed; }

- (BOOL)isTouchScreenTouched { return _edges.isTouched(); }

- (void)forgetTouches { _edges.forget(); }

- (void)handleTouchReport:(const uint8_t *)report length:(size_t)length {
    _touchOpenFailed = NO;
    opd_kbd_hid::TouchEdge edge = _edges.feed(report, length, [] { return (int)llround(CGDisplayRotation(opd_display::resolveBuiltinDisplayID())); });
    if (edge == opd_kbd_hid::TouchEdge::extraDown) {
        if (self.onExtraTouchDown) self.onExtraTouchDown(_edges.extraX, _edges.extraY);
        return;
    }
    if (edge == opd_kbd_hid::TouchEdge::none || !self.onTouchScreenEdge) return;
    self.onTouchScreenEdge(edge == opd_kbd_hid::TouchEdge::down, _edges.normX, _edges.normY, _edges.moved);
}

- (BOOL)hasExternalHardwareKeyboard { return _typed.hasTyped(); }

- (void)externalKeyboard:(IOHIDDeviceRef)dev added:(BOOL)added {
    NSValue *key = [NSValue valueWithPointer:dev];
    [_senderDevices removeAllObjects];
    if (added) {
        const uint64_t id = isExternalKeyboard(dev) ? registryID(dev) : 0;
        if (id == 0) return;
        _keyboardIds[key] = @(id);
        _typed.matched(id);
    } else {
        NSNumber *id = _keyboardIds[key];
        if (!id) return;
        [_keyboardIds removeObjectForKey:key];
        if (_typed.removed(id.unsignedLongLongValue) && self.onExternalKeyboardChanged) self.onExternalKeyboardChanged(NO);
    }
    [self updateKeyTap];
}

/// A listen-only tap on key-downs while a keyboard has not typed yet. Accessibility covers listening, so the
/// tap asks for no other permission; without Accessibility no tap is made, since that would ask for Input
/// Monitoring.
- (void)updateKeyTap {
    const BOOL wanted = _typed.awaitsTyping() && AXIsProcessTrusted();
    if (wanted == (_keyTap != NULL)) return;
    if (!wanted) {
        [self removeKeyTap];
        return;
    }
    _keyTap = CGEventTapCreate(kCGSessionEventTap, kCGTailAppendEventTap, kCGEventTapOptionListenOnly,
                               CGEventMaskBit(kCGEventKeyDown), onKeyEvent, (__bridge void *)self);
    if (!_keyTap) {
        NSLog(@"[kbd-hid] key tap failed ax=1");
        return;
    }
    _keyTapSource = CFMachPortCreateRunLoopSource(kCFAllocatorDefault, _keyTap, 0);
    CFRunLoopAddSource(CFRunLoopGetMain(), _keyTapSource, kCFRunLoopCommonModes);
    NSLog(@"[kbd-hid] key tap created ax=1 keyboards=%zu", _typed.count());
}

- (void)removeKeyTap {
    if (!_keyTap) return;
    CGEventTapEnable(_keyTap, false);
    CFRunLoopRemoveSource(CFRunLoopGetMain(), _keyTapSource, kCFRunLoopCommonModes);
    CFRelease(_keyTapSource);
    _keyTapSource = NULL;
    CFMachPortInvalidate(_keyTap);
    CFRelease(_keyTap);
    _keyTap = NULL;
    NSLog(@"[kbd-hid] key tap removed");
}

- (void)handleKeyEvent:(CGEventRef)event type:(CGEventType)type {
    if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
        if (_keyTap) CGEventTapEnable(_keyTap, true);
        return;
    }
    if (type != kCGEventKeyDown) return;
    const uint16_t keyCode = (uint16_t)CGEventGetIntegerValueField(event, kCGKeyboardEventKeycode);
    const uint64_t flags = CGEventGetFlags(event);
    if (!opd_kbd_hid::isTypingKeyDown(keyCode, flags)) return;
    NSNumber *sender = @(hidSenderOf(event));
    NSNumber *device = _senderDevices[sender];
    if (!device) {
        device = @(hidDeviceAbove(sender.unsignedLongLongValue));
        _senderDevices[sender] = device;
    }
    const BOOL before = _typed.hasTyped();
    if (!_typed.keyDown(device.unsignedLongLongValue, keyCode, flags)) return;
    [self logTypedKeyboard:device.unsignedLongLongValue];
    if (!before && self.onExternalKeyboardChanged) self.onExternalKeyboardChanged(YES);
    // The tap goes once every keyboard typed; it is not torn down inside its own callback.
    if (!_typed.awaitsTyping()) dispatch_async(dispatch_get_main_queue(), ^{ [self updateKeyTap]; });
}

- (void)logTypedKeyboard:(uint64_t)device {
    for (NSValue *key in _keyboardIds) {
        if (_keyboardIds[key].unsignedLongLongValue != device) continue;
        IOHIDDeviceRef dev = (IOHIDDeviceRef)key.pointerValue;
        NSLog(@"[kbd-hid] keyboard typed: %@ %04x:%04x id=0x%llx",
              (__bridge id)IOHIDDeviceGetProperty(dev, CFSTR(kIOHIDProductKey)) ?: @"?",
              intProperty(dev, CFSTR(kIOHIDVendorIDKey)), intProperty(dev, CFSTR(kIOHIDProductIDKey)), device);
        return;
    }
}

@end
