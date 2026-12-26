// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
#pragma once

#include <IOKit/IOUserClient.h>

// aks_set_configuration (30), the lock and unlock selectors (8, 9, 12, 32) in Opd2515KeyStoreLock.h, and the selectors of
// opd-unlockd in Opd2515KeyStoreGraceProto.h.
extern "C" IOReturn opd2515_grace_external_method(uint32_t selector, IOExternalMethodArguments *args);
// Seconds for the calling user; 0 without a value.
extern "C" uint32_t opd2515_grace_seconds(void);
// Whether 7, 17 and 35 report the keybag handle of this call as locked.
extern "C" bool opd2515_lock_reported(const IOExternalMethodArguments *args);
// Reads aks-lock and adds kern.opd2515_screen_lock and kern.opd2515_screen_lock_state. `service` is AppleKeyStore, whose
// clients hear of every change of what 7, 17 and 35 report.
extern "C" void opd2515_lock_publish(IOService *service);
