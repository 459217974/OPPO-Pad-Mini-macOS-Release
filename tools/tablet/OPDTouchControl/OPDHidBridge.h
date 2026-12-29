// SPDX-License-Identifier: BSD-2-Clause-Patent
// Objective-C bridging interface between SwiftUI Liquid Glass UI and
// C++ Opd2515TouchGesture.h / IOKit HID Feature Report kernel bridge.

#import <Foundation/Foundation.h>
#import "OPDTelemetryBridge.h"

NS_ASSUME_NONNULL_BEGIN

// Sends one JSON request to opd-unlockd and returns its JSON answer, or nil. Blocks for up to `timeout` seconds.
FOUNDATION_EXPORT NSData *_Nullable OPDUnlockServiceRequest(NSData *request, NSTimeInterval timeout);

@interface OPDTouchBridge : NSObject

@property (nonatomic, readonly) uint32_t mode; // 1=touch, 2=mouse, 4=trackpad
@property (nonatomic, readonly) uint32_t modeSeq;
@property (nonatomic, readonly) BOOL hidConnected;
@property (nonatomic, readonly) BOOL hasExternalHardwareKeyboard;

// Touchscreen-specific choices
@property (nonatomic, readonly) BOOL tapDrag;
@property (nonatomic, readonly) BOOL fourFingerToggle;
@property (nonatomic, readonly) BOOL edgeFilter;
@property (nonatomic, readonly) BOOL fourFingerSingleTapToggle;

// Phase R2/R3: 4-way Auto-Rotation, Rotation Lock & Dynamic Volume Keys
@property (nonatomic, readonly) int32_t displayRotationDeg; // 0, 90, 180, 270 (built-in OLED)
@property (nonatomic, readonly) BOOL hasExternalDisplay;
@property (nonatomic, readonly) int32_t externalDisplayRotationDeg; // 0, 90, 180, 270
@property (nonatomic, readonly) BOOL autoRotateEnable;
@property (nonatomic, readonly) BOOL autoRotateLandscapeOnly; // automatic rotation uses 90 and 270 degrees only
@property (nonatomic, readonly) BOOL rotationLocked;
@property (nonatomic, readonly) BOOL dynamicVolumeKeys;
@property (nonatomic, readonly) BOOL rotationAnimation;
@property (nonatomic, readonly) int32_t imuOrient; // -1 unknown, or 0..3
@property (nonatomic, readonly) uint32_t imuOrientSeq;

@property (nonatomic, copy, nullable) void (^onStateChanged)(void);
@property (nonatomic, copy, nullable) void (^onModeSwitched)(uint32_t newMode);
@property (nonatomic, copy, nullable) void (^onTogglePanelRequested)(void);
@property (nonatomic, copy, nullable) void (^onExternalKeyboardChanged)(BOOL connected);
@property (nonatomic, copy, nullable) void (^onToggleKeyboardRequested)(void);
@property (nonatomic, copy, nullable) void (^onLockScreenRequested)(void);
@property (nonatomic, copy, nullable) void (^onBeforeDisplayRotation)(int32_t targetDeg);
@property (nonatomic, copy, nullable) void (^onRotationWillChange)(int32_t targetDeg, void (^commit)(void));
@property (nonatomic, copy, nullable) void (^onOrientationHUD)(int32_t deg, BOOL locked, BOOL lockToggleOnly);
@property (nonatomic, copy, nullable) void (^onControlAction)(NSString *action, NSString *value);

- (void)start;
- (void)stop;
- (void)refreshNow;

- (void)setTouchMode:(uint32_t)newMode;
- (void)toggleTouchTrackpadMode;

- (void)setTapDragValue:(BOOL)v;
- (void)setFourFingerToggleValue:(BOOL)v;
- (void)setEdgeFilterValue:(BOOL)v;
- (void)setFourFingerSingleTapToggleValue:(BOOL)v;
// System gestures, speed, input mode and display settings stay unchanged.
- (void)resetTouchDefaults;

// Phase R2/R3: 4-way Auto-Rotation controls (SLSSetDisplayRotation + Report ID 6 sync)
- (void)setDisplayRotationDeg:(int32_t)deg fromUser:(BOOL)fromUser;
- (void)setAutoRotateEnableValue:(BOOL)v;
- (void)setAutoRotateLandscapeOnlyValue:(BOOL)v;
- (void)setRotationLockedValue:(BOOL)v;
- (void)toggleRotationLock;
- (void)setDynamicVolumeKeysValue:(BOOL)v;
- (void)setRotationAnimationValue:(BOOL)v;
- (void)resetExternalDisplaysToUpright;

// Zero-TCC 0->1 / 1->0 single-finger touch edge observer for OPD2515 GT9966 TouchScreen (0x27c6:0x9966).
// Coordinates are normalized [0, 1] in upright display-logical space (top-left origin, rotation-aware).
// `moved` tells, on the lift, that the touch was no tap (TouchEdgeTracker::moved).
@property (nonatomic, copy, nullable) void (^onTouchScreenEdge)(BOOL isDown, double normX, double normY, BOOL moved);
@property (nonatomic, copy, nullable) void (^onExtraTouchDown)(double normX, double normY);
@property (nonatomic, readonly) BOOL isTouchScreenReadable;
@property (nonatomic, readonly) BOOL isTouchScreenTouched;
- (void)forgetTouches;

// Virtual Keyboard zero-TCC Feature Report ID 7 injection & 2D physical sensor direct-touch rect
- (BOOL)sendKeyStateMods:(uint8_t)mods keys:(nullable const uint8_t *)keys count:(uint32_t)count;
- (BOOL)sendConsumerTap:(uint16_t)usage;
- (BOOL)clearAllKeys;
// Tells the kernel that an external pointer is in use, so the CPU/GPU governors keep the UI responsive.
- (BOOL)sendUserInputPing;
- (BOOL)setDirectTouchRectX0:(uint16_t)x0 y0:(uint16_t)y0 x1:(uint16_t)x1 y1:(uint16_t)y1 flags:(uint8_t)flags;
- (BOOL)syncLogicalPanelFrame:(NSRect)panelFrame inScreenFrame:(NSRect)screenFrame rotationDeg:(int32_t)rotationDeg;
- (BOOL)syncSecondaryLogicalPanelFrame:(NSRect)panelFrame inScreenFrame:(NSRect)screenFrame rotationDeg:(int32_t)rotationDeg;
- (BOOL)clearDirectTouchRect;

+ (void)postRemoteCommand:(NSString *)notificationName object:(nullable NSString *)obj;
- (void)syncControlWidgetStateWithKeyboardVisible:(BOOL)kbdVis
                                    chargeLimitOn:(BOOL)chgOn
                                   chargeLimitPct:(int32_t)chgPct;

@end

NS_ASSUME_NONNULL_END
