// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
#pragma once

#include <IOKit/IOUserClient.h>

extern "C" IOReturn opd2515_fv_external_method(uint32_t selector, IOExternalMethodArguments *args);
