// SPDX-License-Identifier: BSD-2-Clause-Patent
// Places keyboard windows above the stock macOS lock screen.
//
// loginwindow draws the lock screen in its own SkyLight space at absolute level 300
// (kSLSSpaceAbsoluteLevelScreenLock). NSWindow.level only orders windows inside one space, so no
// window level makes an ordinary window visible there. Apple's Accessibility Keyboard solves this
// with a space of a higher absolute level, and this file does the same for our panels.
//
// SkyLight is resolved at run time. If a symbol is missing or the level is refused, `raise`
// returns false, the windows stay where they are, and the lock screen is left untouched.

import AppKit

@MainActor
final class OPDLockScreenSpace {
    private typealias MainConnectionFn = @convention(c) () -> Int32
    private typealias SpaceCreateFn = @convention(c) (Int32, Int32, CFDictionary?) -> UInt64
    private typealias SpaceDestroyFn = @convention(c) (Int32, UInt64) -> Int32
    private typealias SpaceSetLevelFn = @convention(c) (Int32, UInt64, Int32) -> Int32
    private typealias SpaceGetLevelFn = @convention(c) (Int32, UInt64) -> Int32
    private typealias SpacesFn = @convention(c) (Int32, CFArray) -> Void
    private typealias SpaceAddWindowsFn = @convention(c) (Int32, UInt64, CFArray, Int32) -> Void
    private typealias RemoveWindowsFn = @convention(c) (Int32, CFArray, CFArray) -> Void

    private struct API {
        let connection: Int32
        let create: SpaceCreateFn
        let destroy: SpaceDestroyFn
        let setLevel: SpaceSetLevelFn
        let getLevel: SpaceGetLevelFn
        let show: SpacesFn
        let hide: SpacesFn
        let addWindows: SpaceAddWindowsFn
        let removeWindows: RemoveWindowsFn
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
                  let hide = symbol("SLSHideSpaces", SpacesFn.self),
                  let add = symbol("SLSSpaceAddWindowsAndRemoveFromSpaces", SpaceAddWindowsFn.self),
                  let remove = symbol("SLSRemoveWindowsFromSpaces", RemoveWindowsFn.self),
                  let level = dlsym(lib, "kSLSSpaceAbsoluteLevelNotificationCenterAtScreenLock")
            else { return nil }
            self.connection = main()
            self.create = create
            self.destroy = destroy
            self.setLevel = setLevel
            self.getLevel = getLevel
            self.show = show
            self.hide = hide
            self.addWindows = add
            self.removeWindows = remove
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

    /// Moves `windows` above the lock screen. Safe to call again with more windows.
    @discardableResult
    func raise(_ windows: [NSWindow]) -> Bool {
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
        let added = windows.map(\.windowNumber).filter { $0 > 0 && !members.contains($0) }
        if !added.isEmpty {
            api.addWindows(api.connection, spaceID, added.map { NSNumber(value: $0) } as CFArray, Self.allSpacesMask)
            members.formUnion(added)
        }
        return true
    }

    /// Returns the windows to the user's desktop spaces.
    func lower() {
        guard let api, spaceID != 0 else { return }
        let space = [NSNumber(value: spaceID)] as CFArray
        if !members.isEmpty {
            api.removeWindows(api.connection, members.map { NSNumber(value: $0) } as CFArray, space)
        }
        api.hide(api.connection, space)
        _ = api.destroy(api.connection, spaceID)
        members.removeAll()
        spaceID = 0
    }
}
