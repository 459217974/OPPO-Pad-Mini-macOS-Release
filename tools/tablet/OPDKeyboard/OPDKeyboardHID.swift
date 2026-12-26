// SPDX-License-Identifier: BSD-2-Clause-Patent
// What the keyboard UI needs from the touch panel driver. OPDTouchControl and the standalone
// OPDKeyboard app each provide their own implementation.

import Foundation

protocol OPDKeyboardHID: AnyObject {
    /// 1 = direct touch, 2 = absolute mouse, 4 = trackpad.
    var mode: UInt32 { get }
    /// True while a keyboard other than the tablet's own is attached that typed a letter or digit without a shortcut
    /// modifier, now or in an earlier connection. Mice and remotes that declare a keyboard do not count until they type.
    var hasExternalHardwareKeyboard: Bool { get }
    /// Reports the first finger down and the last finger up, with where the first finger went down. Coordinates are
    /// normalized to the upright display with a top-left origin. The last value tells, on the lift, that the touch
    /// was no tap: its finger moved more than a tap allows or other fingers joined it. It is false on the way down.
    var onTouchScreenEdge: ((Bool, Double, Double, Bool) -> Void)? { get set }
    /// Reports a finger that goes down while others are on the glass, in the same coordinates.
    var onExtraTouchDown: ((Double, Double) -> Void)? { get set }
    /// False when the touch screen could not be opened, so none of the touches above are reported.
    var isTouchScreenReadable: Bool { get }
    /// True while a finger is on the glass, also when several landed together and no edge was reported.
    var isTouchScreenTouched: Bool { get }

    /// Treats every finger as lifted.
    func forgetTouches()
    func setTouchMode(_ newMode: UInt32)
    @discardableResult func sendKeyStateMods(_ mods: UInt8, keys: UnsafePointer<UInt8>?, count: UInt32) -> Bool
    @discardableResult func sendConsumerTap(_ usage: UInt16) -> Bool
    @discardableResult func clearAllKeys() -> Bool
    @discardableResult func syncLogicalPanelFrame(_ panelFrame: NSRect, inScreenFrame screenFrame: NSRect, rotationDeg: Int32) -> Bool
    @discardableResult func syncSecondaryLogicalPanelFrame(_ panelFrame: NSRect, inScreenFrame screenFrame: NSRect, rotationDeg: Int32) -> Bool
    @discardableResult func clearDirectTouchRect() -> Bool
}
