// SPDX-License-Identifier: BSD-2-Clause-Patent
// Keeps the keyboard windows in one SkyLight space above everything else on screen, so that the
// keyboard can be shown wherever text is typed: on the desktop, over full-screen apps, over the stock
// lock screen and the login window.
//
// loginwindow draws the lock screen in its own SkyLight space at absolute level 300
// (kSLSSpaceAbsoluteLevelScreenLock). NSWindow.level only orders windows inside one space, so no
// window level makes an ordinary window visible there. Apple's Accessibility Keyboard keeps its
// windows in a space of a higher absolute level all the time, and this file does the same for ours.
//
// SkyLight is resolved at run time. If a symbol is missing or the level is refused, `raise`
// returns false and the windows stay in the normal spaces.

import AppKit

@MainActor
final class OPDKeyboardSpace {
    private typealias MainConnectionFn = @convention(c) () -> Int32
    private typealias SpaceCreateFn = @convention(c) (Int32, Int32, CFDictionary?) -> UInt64
    private typealias SpaceDestroyFn = @convention(c) (Int32, UInt64) -> Int32
    private typealias SpaceSetLevelFn = @convention(c) (Int32, UInt64, Int32) -> Int32
    private typealias SpaceGetLevelFn = @convention(c) (Int32, UInt64) -> Int32
    private typealias SpacesFn = @convention(c) (Int32, CFArray) -> Void
    private typealias SpaceAddWindowsFn = @convention(c) (Int32, UInt64, CFArray, Int32) -> Void

    private struct API {
        let connection: Int32
        let create: SpaceCreateFn
        let destroy: SpaceDestroyFn
        let setLevel: SpaceSetLevelFn
        let getLevel: SpaceGetLevelFn
        let show: SpacesFn
        let addWindows: SpaceAddWindowsFn
        let raisedLevel: Int32

        init?() {
            guard let lib = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY) else {
                return nil
            }
            func symbol<T>(_ name: String, _: T.Type) -> T? {
                dlsym(lib, name).map { unsafeBitCast($0, to: T.self) }
            }
            guard let main = symbol("SLSMainConnectionID", MainConnectionFn.self),
                  let create = symbol("SLSSpaceCreate", SpaceCreateFn.self),
                  let destroy = symbol("SLSSpaceDestroy", SpaceDestroyFn.self),
                  let setLevel = symbol("SLSSpaceSetAbsoluteLevel", SpaceSetLevelFn.self),
                  let getLevel = symbol("SLSSpaceGetAbsoluteLevel", SpaceGetLevelFn.self),
                  let show = symbol("SLSShowSpaces", SpacesFn.self),
                  let add = symbol("SLSSpaceAddWindowsAndRemoveFromSpaces", SpaceAddWindowsFn.self),
                  let level = dlsym(lib, "kSLSSpaceAbsoluteLevelNotificationCenterAtScreenLock")
            else { return nil }
            self.connection = main()
            self.create = create
            self.destroy = destroy
            self.setLevel = setLevel
            self.getLevel = getLevel
            self.show = show
            self.addWindows = add
            // The level macOS itself uses for interactive content on top of the lock screen.
            self.raisedLevel = level.assumingMemoryBound(to: Int32.self).pointee
        }
    }

    /// kCGSAllSpacesMask: detach the windows from every other space they belong to.
    private static let allSpacesMask: Int32 = 7

    private lazy var api: API? = API()
    private var spaceID: UInt64 = 0
    private var members: Set<Int> = []

    var isRaised: Bool { spaceID != 0 }

    /// Moves `windows` into the space. Safe to call again with more windows. `again` also moves windows that
    /// are members already, in case macOS put them back into a desktop space.
    @discardableResult
    func raise(_ windows: [NSWindow], again: Bool = false) -> Bool {
        guard let api else { return false }
        if spaceID == 0 {
            let id = api.create(api.connection, 1, nil)
            guard id != 0 else { return false }
            guard api.setLevel(api.connection, id, api.raisedLevel) == 0,
                  api.getLevel(api.connection, id) == api.raisedLevel else {
                _ = api.destroy(api.connection, id)
                return false
            }
            api.show(api.connection, [NSNumber(value: id)] as CFArray)
            spaceID = id
        }
        let added = windows.map(\.windowNumber).filter { $0 > 0 && (again || !members.contains($0)) }
        if !added.isEmpty {
            api.addWindows(api.connection, spaceID, added.map { NSNumber(value: $0) } as CFArray, Self.allSpacesMask)
            members.formUnion(added)
        }
        return true
    }
}
