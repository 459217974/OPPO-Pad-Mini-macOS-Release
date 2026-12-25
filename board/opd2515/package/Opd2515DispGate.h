// SPDX-License-Identifier: BSD-2-Clause-Patent
// Who may touch the display's registers. A load or store there while its power domains are off never ends, so every path that may run while the
// tablet goes to sleep enters this gate first. Either it finds the gate shut and keeps out, or the side that takes the power away finds it
// inside and waits. No lock: the vertical blanking interrupt comes through here too. Compiled by the driver and by tests/disp_cold_host_test.cpp.
#pragma once
#include <stdint.h>

namespace opd2515_dispgate {

struct Gate {
    volatile uint32_t closed, users;
};

inline bool isClosed(const Gate &g) { return __atomic_load_n(&g.closed, __ATOMIC_SEQ_CST) != 0u; }
inline bool isEmpty(const Gate &g) { return __atomic_load_n(&g.users, __ATOMIC_SEQ_CST) == 0u; }
inline void close(Gate &g) { __atomic_store_n(&g.closed, 1u, __ATOMIC_SEQ_CST); }   // the power may go once isEmpty()
inline void open(Gate &g) { __atomic_store_n(&g.closed, 0u, __ATOMIC_SEQ_CST); }

// Around the accesses: from "is it there?" to the last one.
struct Use {
    Gate &gate;
    bool ok;
    explicit Use(Gate &g) : gate(g), ok(false) {
        __atomic_fetch_add(&gate.users, 1u, __ATOMIC_SEQ_CST);   // counted before it looks: the other side closes first and counts then
        ok = !isClosed(gate);
    }
    ~Use() { __atomic_fetch_sub(&gate.users, 1u, __ATOMIC_SEQ_CST); }
    Use(const Use &) = delete;
    Use &operator=(const Use &) = delete;
};

// The newest picture of the panel. macOS keeps handing over pictures while the display has no power; they are remembered here and the
// rebuild shows the last one. show() programs one picture into the pipes. No lock: the flip runs on macOS's display thread.
struct Picture {
    volatile uint64_t last;   // stride << 32 | address; 0: none yet

    // A flip: remembered first, so that a rebuild running at the same time cannot end with an older one. False: no power, only remembered.
    template <class Show> bool flip(Gate &g, uint32_t iova, uint32_t stride, Show show) {
        __atomic_store_n(&last, static_cast<uint64_t>(stride) << 32 | iova, __ATOMIC_SEQ_CST);
        const Use use(g);
        if (use.ok) show(iova, stride);
        return use.ok;
    }

    // The rebuild, once the gate is open: until no newer picture came in between.
    template <class Show> void again(Show show) const {
        for (uint64_t now = __atomic_load_n(&last, __ATOMIC_SEQ_CST), shown = 0u; now != shown; now = __atomic_load_n(&last, __ATOMIC_SEQ_CST)) {
            show(static_cast<uint32_t>(now), static_cast<uint32_t>(now >> 32));
            shown = now;
        }
    }
};

}  // namespace opd2515_dispgate
