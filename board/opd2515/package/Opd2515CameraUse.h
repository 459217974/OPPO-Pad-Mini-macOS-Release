// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): who may use the cameras. No kernel dependency: the driver and
// tests/camera_use_host_test.cpp build the same code.
#ifndef OPD2515_CAMERA_USE_H
#define OPD2515_CAMERA_USE_H

#include <stdint.h>

namespace opd2515_cam_use {

// ---- Who may open the driver ----
// macOS asks the person before a program gets pictures, and CoreMediaIO keeps to the answer. The driver does not know it, so
// it serves only the camera extension behind CoreMediaIO. That one has had both of these rights since its first release: an
// installed one goes on working with a new kernel.
//
// The first cannot be claimed by just any program: macOS does not start one that has a right of this name and is neither
// Apple's nor in the trust record. The second says that this driver is meant. Without the first it proves nothing, any
// program may have it. Being root is no right either: the person was not asked then.
constexpr char kRightExtension[] = "com.apple.private.cmio.extension.configuration";
constexpr char kRightClasses[]   = "com.apple.security.exception.iokit-user-client-class";
constexpr char kClientClass[]    = "Opd2515CameraUserClient";

// rights.isTrue(name); rights.lists(name, text): it is a list and has this text
template <class Rights>
static inline bool mayOpen(const Rights &rights) {
    return rights.isTrue(kRightExtension) && rights.lists(kRightClasses, kClientClass);
}

} // namespace opd2515_cam_use

#endif // OPD2515_CAMERA_USE_H
