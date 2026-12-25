// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// How often each AppleKeyStore selector was called and failed, for sysctl kern.opd2515_aks_calls. It keeps the last error
// code and nothing about callers or arguments. Without IOKit, so that it also builds on a host.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "Opd2515KeyStoreGraceProto.h"

namespace opd2515_aks {

struct CallCounts {
    static constexpr uint32_t kSelectors = 176;  // AppleKeyStore uses 0...172
    static constexpr uint32_t kPrivate = 4;      // from opd2515_grace::kSelGraceTake on
    static constexpr uint32_t kSlots = kSelectors + kPrivate + 1;  // the last one: any other number
    struct Slot {
        uint32_t calls, failures;
        int32_t lastError;
    } slots[kSlots];

    static uint32_t index(uint32_t selector) {
        if (selector < kSelectors) return selector;
        const uint32_t own = selector - opd2515_grace::kSelGraceTake;
        return own < kPrivate ? kSelectors + own : kSlots - 1;
    }

    void add(uint32_t selector, int32_t result) {
        Slot &s = slots[index(selector)];
        __atomic_add_fetch(&s.calls, 1u, __ATOMIC_RELAXED);
        if (!result) return;
        __atomic_store_n(&s.lastError, result, __ATOMIC_RELAXED);
        __atomic_add_fetch(&s.failures, 1u, __ATOMIC_RELAXED);
    }
};

// One line per selector that was called: "selector calls failures last-error". `print` is snprintf.
constexpr size_t kCallLine = 48;
constexpr size_t kCallText = CallCounts::kSlots * kCallLine + 1;

template <typename Print>
size_t formatCalls(const CallCounts &counts, char *out, size_t capacity, Print print) {
    size_t used = 0;
    if (capacity) out[0] = 0;
    for (uint32_t i = 0; i < CallCounts::kSlots; ++i) {
        const CallCounts::Slot &s = counts.slots[i];
        const uint32_t calls = __atomic_load_n(&s.calls, __ATOMIC_RELAXED);
        if (!calls || capacity - used <= kCallLine) continue;
        char name[12];
        if (i < CallCounts::kSelectors) print(name, sizeof(name), "%u", i);
        else if (i + 1 < CallCounts::kSlots) print(name, sizeof(name), "opd%u", i - CallCounts::kSelectors + 1);
        else print(name, sizeof(name), "other");
        const int n = print(out + used, capacity - used, "%s %u %u 0x%x\n", name, calls,
                            __atomic_load_n(&s.failures, __ATOMIC_RELAXED),
                            static_cast<uint32_t>(__atomic_load_n(&s.lastError, __ATOMIC_RELAXED)));
        if (n > 0) used += static_cast<size_t>(n);
    }
    return used;
}

} // namespace opd2515_aks
