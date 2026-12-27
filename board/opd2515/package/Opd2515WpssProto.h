// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

enum class OpdWpssState { Waiting, Ready, Failed };

// Check the same condition on the last poll. Until bring-up completes, the
// observed fatal bit and QRTR endpoint may still belong to the old firmware.
inline OpdWpssState opdWpssState(uint32_t ticket, uint32_t issued, uint32_t done,
                                 bool up, uint32_t node, uint32_t port, bool fatal, bool bringupOk) {
    if (ticket != issued) return OpdWpssState::Failed;
    if (ticket != done) return OpdWpssState::Waiting;
    if (!bringupOk || fatal) return OpdWpssState::Failed;
    return up && node && port ? OpdWpssState::Ready : OpdWpssState::Waiting;
}

// slave-kernel bits: 0 fatal, 1 ready, 2 handover. The word in shared memory keeps the stopped firmware's value until the new
// firmware clears it, so nothing in it counts before that. The new firmware sets handover soon after clearing the word, and a
// poll can miss the zero in between, so any other value than the old one also comes from the new firmware. missedClear: the
// value that made the word fresh already has bits set, so the zero was missed and that value is the new firmware's first news.
struct OpdWpssBootBits {
    static constexpr uint32_t kMask = 7u;
    uint32_t before;
    bool fresh;
    bool missedClear = false;

    explicit OpdWpssBootBits(uint32_t beforeReset) : before(beforeReset), fresh((beforeReset & kMask) == 0u) {}
    bool update(uint32_t bits) {
        if (fresh) return true;
        fresh = bits != before;
        missedClear = fresh && (bits & kMask) != 0u;
        return fresh;
    }
};

// Whether WPSS holds its CE0, cx and mx votes. CE0 is counted together with the ADSP's vote, so WPSS adds one at most and only
// takes back its own. Used by the rproc thread only.
struct OpdWpssVotes {
    bool held = false;

    bool take() { return !held && (held = true); }
    bool drop() { const bool was = held; held = false; return was; }
};

// The longest the rproc thread may wait for an event. The ADSP holds 40 ms of sound and this thread refills it, so while a
// WPSS start or restart keeps the thread away from its main loop, every wait refills first and stays short. Otherwise nothing
// is written here: the waits of the audio start and stop sequences must not feed a graph that is being closed.
template <typename Pump>
uint32_t opdRestartWaitMs(bool starting, bool playing, Pump pump) {
    if (!starting || !playing) return 50u;
    pump();
    return 5u;
}

// AWDL has to stop: Wi-Fi goes off or the system goes to sleep. During a WPSS restart no AWDL interface is up, but its start
// may be queued or running, so the stop always goes to the configure slot, where the latest request wins. Returns whether
// there is an interface to wait for.
template <typename Configure>
bool opdAwdlQuiesce(bool up, Configure configure) {
    configure(0, 0u);
    return up;
}

// enqueueCmd issues tickets under the ring lock. The sole FIFO consumer
// publishes the result before advancing done, even on early bring-up errors.
struct OpdWpssTickets {
    uint32_t issued = 0, done = 0;
    bool ok = false;

    uint32_t issue() { return __atomic_add_fetch(&issued, 1u, __ATOMIC_RELEASE); }
    uint32_t generation() const { return __atomic_load_n(&issued, __ATOMIC_ACQUIRE); }
    void complete(bool success) {
        __atomic_store_n(&ok, success, __ATOMIC_RELAXED);
        __atomic_add_fetch(&done, 1u, __ATOMIC_RELEASE);
    }
    uint32_t completed() const { return __atomic_load_n(&done, __ATOMIC_ACQUIRE); }
    OpdWpssState state(uint32_t ticket, uint32_t observedDone, bool up,
                       uint32_t node, uint32_t port, bool fatal) const {
        const bool success = __atomic_load_n(&ok, __ATOMIC_RELAXED);
        return opdWpssState(ticket, generation(), observedDone, up, node, port, fatal, success);
    }
};

struct OpdWlfwEndpoint {
    uint32_t generation, node, port;

    bool matches(uint32_t epoch, uint32_t srcNode, uint32_t srcPort) const {
        return generation == epoch && node == srcNode && port == srcPort;
    }
};

inline bool opdWlfwReply(uint8_t ctrl, uint16_t msg, uint16_t txn, uint16_t wantMsg, uint16_t wantTxn) {
    return ctrl == 2 && msg == wantMsg && txn == wantTxn;
}

enum class OpdWlfwResult { Aborted, Timeout, Done };

// One step consumes at most one datagram or sleeps one poll interval. The
// deadline advances even if the queue never empties.
template <typename Healthy, typename Expired, typename Step>
OpdWlfwResult opdWlfwWait(Healthy healthy, Expired expired, Step step) {
    while (healthy()) {
        if (expired()) return OpdWlfwResult::Timeout;
        if (step()) return healthy() ? OpdWlfwResult::Done : OpdWlfwResult::Aborted;
    }
    return OpdWlfwResult::Aborted;
}
