// SPDX-License-Identifier: BSD-2-Clause-Patent
// HID access of the standalone keyboard: key injection, the direct-touch zones of the panel, the
// five-finger toggle, touch edges and external keyboard detection. Gesture settings and display
// rotation belong to OPDTouchControl and are never written here.

#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

@interface OPDKeyboardHIDDevice : NSObject

/// 1 = direct touch, 2 = absolute mouse, 4 = trackpad.
@property (nonatomic, readonly) uint32_t mode;
/// True once a keyboard other than the tablet's own typed a letter or digit without a shortcut modifier; false
/// again when that keyboard goes away. Needs Accessibility; without it no keyboard counts.
@property (nonatomic, readonly) BOOL hasExternalHardwareKeyboard;

@property (nonatomic, copy, nullable) void (^onTouchScreenEdge)(BOOL isDown, double normX, double normY, BOOL moved);
@property (nonatomic, copy, nullable) void (^onExtraTouchDown)(double normX, double normY);
@property (nonatomic, readonly) BOOL isTouchScreenReadable;
@property (nonatomic, readonly) BOOL isTouchScreenTouched;
@property (nonatomic, copy, nullable) void (^onToggleKeyboardRequested)(void);
/// Reports each change of hasExternalHardwareKeyboard: YES on the first typed key, NO when the last keyboard
/// that typed goes away.
@property (nonatomic, copy, nullable) void (^onExternalKeyboardChanged)(BOOL connected);

- (void)start;
/// Returns after every queued report has reached the driver.
- (void)stop;

- (void)forgetTouches;
- (void)setTouchMode:(uint32_t)newMode;
- (BOOL)sendKeyStateMods:(uint8_t)mods keys:(nullable const uint8_t *)keys count:(uint32_t)count;
- (BOOL)sendConsumerTap:(uint16_t)usage;
- (BOOL)clearAllKeys;
- (BOOL)syncLogicalPanelFrame:(NSRect)panelFrame inScreenFrame:(NSRect)screenFrame rotationDeg:(int32_t)rotationDeg;
- (BOOL)syncSecondaryLogicalPanelFrame:(NSRect)panelFrame inScreenFrame:(NSRect)screenFrame rotationDeg:(int32_t)rotationDeg;
- (BOOL)clearDirectTouchRect;

@end

NS_ASSUME_NONNULL_END
