// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
#pragma once

#include <IOKit/IOUserClient.h>

// Adds the read-only sysctl kern.opd2515_aks_fv (always 1) when the credential selectors are answered. Call it once
// AppleKeyStore has started. opd-unlockd takes a missing sysctl as "not answered" and falls back to password hashes.
extern "C" void opd2515_fv_publish(void);
extern "C" IOReturn opd2515_fv_external_method(uint32_t selector, IOExternalMethodArguments *args);
