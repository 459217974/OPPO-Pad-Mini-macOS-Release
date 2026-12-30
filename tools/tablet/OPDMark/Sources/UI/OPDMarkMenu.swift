// SPDX-License-Identifier: BSD-2-Clause-Patent
import AppKit

@MainActor
enum OPDMarkMenu {
    static func make(for application: NSResponder) -> NSMenu {
        let menu = NSMenu()
        let appMenu = NSMenu(title: "OPDMark")
        let quit = appMenu.addItem(withTitle: "Quit OPDMark",
                                   action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q")
        quit.target = application
        menu.addItem(withTitle: appMenu.title, action: nil, keyEquivalent: "").submenu = appMenu

        let fileMenu = NSMenu(title: "File")
        fileMenu.addItem(withTitle: "Close", action: #selector(NSWindow.performClose(_:)), keyEquivalent: "w")
        menu.addItem(withTitle: fileMenu.title, action: nil, keyEquivalent: "").submenu = fileMenu
        return menu
    }
}
