// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
#pragma once

#include <IOKit/IOUserClient.h>

// aks_set_configuration (30), and the selectors of opd-unlockd in Opd2515KeyStoreGraceProto.h.
extern "C" IOReturn opd2515_grace_external_method(uint32_t selector, IOExternalMethodArguments *args);
// Seconds for the calling user; 0 without a value.
extern "C" uint32_t opd2515_grace_seconds(void);
