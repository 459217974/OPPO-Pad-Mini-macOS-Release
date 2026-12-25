// SPDX-License-Identifier: BSD-2-Clause-Patent
// Deep sleep (the core rail and the crystal off during a system sleep): decisions only, shared by Opd2515DeepSleep.cpp, Opd2515Lpm.cpp
// and tests/deep_sleep_host_test.cpp.
#ifndef OPD2515_DEEP_SLEEP_PROTO_H
#define OPD2515_DEEP_SLEEP_PROTO_H
#include <stdint.h>

namespace opd2515_deep {

// kern.opd2515.deep_sleep_parts. kPcieSm, kAopCx and, once a sleep used it, kBuses cannot be taken back before a restart.
enum Part : uint32_t {
    kPcieSm  = 1u << 0, // the PCIe power state manager gives up its vote for CX
    kAopCx   = 1u << 1, // the AOP is told that CX may collapse
    kGpu     = 1u << 2, // the GPU has no power
    kBuses   = 1u << 3, // SN1, SN5 and IP0 withdrawn
    kNsp2    = 1u << 4, // nsp2.lvl withdrawn
    kDisplay = 1u << 5, // the display is switched off in order and built up again
    kMmcx    = 1u << 6, // mmcx.lvl withdrawn, only with kDisplay done
    kWait    = 1u << 7, // each wake vote completes before the next one starts
    kAdsp    = 1u << 8, // only when the audio processor sleeps
};
constexpr uint32_t kAllParts = 0x1ffu;
constexpr uint32_t kStickyParts = kPcieSm | kAopCx;

// The display's rail goes only with the display off, and only with ordered wake votes: its registers must not be read before the rail stands.
constexpr uint32_t usableParts(uint32_t asked) {
    asked &= kAllParts;
    return (asked & (kDisplay | kWait)) == (kDisplay | kWait) ? asked : asked & ~uint32_t(kMmcx);
}

enum Why : uint32_t {
    kDeep = 0u, kNoGiveUp, kNoIsland, kNoCharge, kNoUsb, kNoVideo, kNoCamera, kNoNet, kNoShort, kNoGuard, kNoPrepare, kNoAdsp, kNoGpu, kGpuLost,
    kNoDisplay, kHalfOff, kNoRails, kNoDump, kWhys,
};
constexpr const char *kWhyNames[kWhys] = {
    "deep", "given up until deep_sleep is written again", "the audio processor's memory has no cache slice", "the charging session did not end",
    "the USB controller runs", "video is in use", "the camera is in use", "the network may wake it", "too short", "no watchdog",
    "a part could not be prepared", "the audio processor is awake", "the GPU is busy", "the GPU did not answer", "the display stays on",
    "the display is half off", "the votes were refused", "the memory dump is on, a watchdog would not restart the tablet",
};
inline const char *whyName(uint32_t w) { return w < kWhys ? kWhyNames[w] : "?"; }

constexpr int kStayAwake = -100;       // next to the answers of opd2515_dispcold_sleep()
constexpr uint32_t kMinSec = 30u;      // building up the display and the GPU costs more than a shorter sleep saves (estimate)
struct Ask {
    bool givenUp, island, chargeEnded, usbHalted, videoIdle, cameraIdle, net, netAllowed;
    bool test;                          // a sleep with a length set by hand
    uint32_t sec;                       // until the next alarm, 0: none
};
constexpr Why decide(const Ask &a) {
    return a.givenUp ? kNoGiveUp : !a.island ? kNoIsland : !a.chargeEnded ? kNoCharge : !a.usbHalted ? kNoUsb : !a.videoIdle ? kNoVideo :
           !a.cameraIdle ? kNoCamera : a.net && !a.netAllowed ? kNoNet : !a.test && a.sec != 0u && a.sec < kMinSec ? kNoShort : kDeep;
}

// kern.opd2515.deep_sleep_guard. The hypervisor's watchdog bites kBiteMs after its last meal and nobody feeds it while the cores stand
// still. So either the sleep is cut into pieces that fit, each of which wakes the SoC once, or the timer is stopped for the piece and a
// hang in the deepest state lasts until the power key is held down.
enum Guard : uint32_t { kGuardNone = 0u, kGuardAuto = 1u, kGuardAlways = 2u, kGuards = 3u };
constexpr uint32_t kPieceSec = 20u;     // with the timer running
constexpr uint32_t kProvenSleeps = 3u;  // kGuardAuto: so many deep sleeps of this boot in pieces first, see proven()
struct Piece {
    uint32_t sec;
    bool stop;                          // the timer stands during this piece
};
constexpr Piece piece(uint32_t sec, uint32_t guard, uint32_t done, bool canStop) {
    if (guard == kGuardNone) return { sec, false };
    if (sec <= kPieceSec) return { sec, false };
    if (guard == kGuardAuto && done >= kProvenSleeps && canStop) return { sec, true };
    return { kPieceSec, false };
}

// Deep sleeps that carried out everything they were asked for and in which CX still stayed on. Each costs a rebuild of the display and the GPU for nothing.
constexpr uint32_t kGiveUpAfter = 3u;
constexpr uint64_t kCountsFromMs = 15000u;
struct Misses {
    uint32_t count;
    bool givenUp;
    // adspKnown: the audio processor left a sleep record. Without one, kAdsp cannot be told and does not count as left out.
    void note(uint32_t asked, uint32_t done, bool adspKnown, uint64_t sleptMs, uint64_t cxsdMs) {
        if (!adspKnown) asked &= ~uint32_t(kAdsp);
        if (cxsdMs != 0u) count = 0u;
        else if ((asked & ~done) == 0u && sleptMs >= kCountsFromMs && ++count >= kGiveUpAfter) givenUp = true;
    }
};

// The commands of the wake set after the cores run again. Masks over the commands; doneBefore was read before the cores stopped. When that
// is not 0 the words still tell of an earlier sleep and prove nothing: the votes for the rails are then sent once more, as after a
// pending set. The highest value of a sleep is the one that is kept.
// This SoC reports neither a sleep nor a wake command: the words read 0 after a sleep with CX off as well. The votes for the rails are then sent
// from here, and their answer shows that the rails stand.
enum Votes : uint32_t { kVotesNotSent = 0u, kVotesAnswered, kVotesStale, kVotesDone, kVotesPending, kVotesRepaired, kVotesStates };
constexpr Votes votesState(uint32_t doneBefore, uint32_t sleepSent, uint32_t wakeDone, uint32_t all) {
    return (sleepSent & all) == 0u ? kVotesNotSent : (doneBefore & all) != 0u ? kVotesStale : (wakeDone & all) == all ? kVotesDone : kVotesPending;
}
constexpr const char *kVotesNames[kVotesStates] = { "not sent", "not reported, answered directly", "stale, sent again", "done", "pending", "repeated" };
inline const char *votesName(uint32_t v) { return v < kVotesStates ? kVotesNames[v] : "?"; }

// Whether a sleep shows that this tablet comes back from the deepest state: CX was off, and the rails answered.
constexpr bool proven(uint32_t pieces, uint32_t votes, uint64_t cxsdMs) { return pieces != 0u && (votes == kVotesDone || votes == kVotesAnswered) && cxsdMs != 0u; }

// The audio processor's own sleep record: the times of its last entry and exit.
constexpr bool sleeps(uint64_t entry, uint64_t exit) { return entry > exit; }

}  // namespace opd2515_deep
#endif
