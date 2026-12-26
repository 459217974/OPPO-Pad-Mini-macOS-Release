// SPDX-License-Identifier: BSD-2-Clause-Patent
// The hypervisor's watchdog and the memory dump that its bite can end in: call sequences and decisions only, shared by Opd2515Lpm.cpp and
// tests/sleep_guard_host_test.cpp.
//
// The boot firmware leaves the memory dump switched on. With it, a reset by a watchdog can stop in the dump mode (USB
// 05c6:900e) with a dark screen instead of restarting the tablet.
#ifndef OPD2515_SLEEP_GUARD_H
#define OPD2515_SLEEP_GUARD_H
#include <stdint.h>

namespace opd2515_sleep_dog {

// ---- The hypervisor's watchdog ----
// SMC calls and control values as in Linux drivers/watchdog/gunyah_wdt.c.
constexpr uint32_t kControl = 0x86000005u, kStatus = 0x86000006u, kPing = 0x86000007u, kSetTime = 0x86000008u;
constexpr uint64_t kOn = 3u, kOff = 2u;
constexpr uint32_t kBiteMs = 30000u;   // the hypervisor takes 32.768 s at the most
constexpr int32_t kDoesNotRun = -101;  // our own answer, next to the hypervisor's

struct Answer { int32_t rc; uint64_t r1, r2; };   // kStatus: r1 = the control value, r2 = ms since the last ping

// Bit 0 of the control value, as it is written with kOn and kOff.
template <typename Smc>
bool running(Smc &&smc) {
    const Answer now = smc(kStatus, 0u, 0u);
    return now.rc == 0 && (now.r1 & 1u) != 0u;
}

// Is it off for certain? "Off" is refused when it is off already, so what the state says counts first.
template <typename Smc>
bool stop(Smc &&smc) {
    const int32_t rc = smc(kControl, kOff, 0u).rc;
    const Answer now = smc(kStatus, 0u, 0u);
    if (now.rc == 0) return (now.r1 & 1u) == 0u;
    return rc == 0 || (rc == -1 && now.rc == -1);   // -1 to both: this hypervisor has none
}

// On, with a full kBiteMs from now. 0 = it runs. Otherwise it was switched off again.
template <typename Smc>
int32_t arm(Smc &&smc) {
    (void)stop(smc);
    int32_t rc = smc(kSetTime, kBiteMs, kBiteMs).rc;
    if (rc == 0) rc = smc(kControl, kOn, 0u).rc;
    if (rc == 0) (void)smc(kPing, 0u, 0u);
    if (rc == 0 && !running(smc)) rc = kDoesNotRun;
    if (rc != 0) (void)stop(smc);
    return rc;
}

// ---- Taking turns ----
// One timer for the time awake, for a freeze and for a deep sleep. While a freeze has it, nobody feeds it, so a hang on the way up still
// ends in a restart. A deep sleep holds it from its first step to its last and feeds it between the steps.
enum Round : uint32_t { kLeave = 0u, kFeed = 1u, kStart = 2u };
inline Round awakeRound(bool wanted, bool taken, bool runs) {
    return !wanted || taken ? kLeave : runs ? kFeed : kStart;
}

// The feeder, a freeze, the switch and a deep sleep come from different threads: every call is made under one lock, or the timer could be
// started behind the back of a freeze that has just stopped it, or after it was switched off.
// Dog: start() (with a full period), stop(), feed(), runs().
struct Turns {
    bool wanted;       // `lpm wdt on`: it guards the time awake and short freezes
    bool taken;        // a freeze has it
    bool held;         // a deep sleep has it, freezes included

    template <typename Dog>
    void want(Dog &&dog, bool on) {
        wanted = on;
        if (taken || held) return;      // giveBack() or release() does it
        if (on) dog.start();
        else dog.stop();
    }
    // False: there is no next round.
    template <typename Dog>
    bool round(Dog &&dog) {
        if (!wanted) return false;
        const Round r = awakeRound(true, taken || held, dog.runs());
        if (r == kFeed) dog.feed();
        if (r == kStart) dog.start();
        return true;
    }
    template <typename Dog>
    void take(Dog &&dog, bool fits) {   // fits: the freeze is shorter than the period
        taken = true;
        if (held || !wanted) return;
        if (fits) dog.start();
        else dog.stop();
    }
    template <typename Dog>
    void giveBack(Dog &&dog) {
        taken = false;
        if (wanted && !held) dog.start();
    }
    // True: it runs, and stands when told to (*canStop).
    template <typename Dog>
    bool hold(Dog &&dog, bool *canStop) {
        held = true;
        dog.start();
        dog.stop();
        *canStop = !dog.runs();
        dog.start();
        if (dog.runs()) return true;
        release(dog);
        return false;
    }
    template <typename Dog>
    void release(Dog &&dog) {
        held = false;
        if (wanted) dog.start();
        else dog.stop();
    }
};

// ---- The cores stop and run again ----
// One freeze can stop the cores more than once: an interrupt that ends nothing, or a held power key that is looked at every 50 ms. lie() is the
// last thing before each stop, up() the first thing after it, before any register of the board: a load behind a rail that has not come back
// never ends, and then only a running timer helps.
constexpr uint64_t kFedMs = 20000u;     // a stop up to this long fits between two meals
struct Nap {
    bool down;         // the cores were told to stop and up() has not been called since
    bool stopped;      // the timer stands

    template <typename Dog>
    void lie(Dog &&dog, bool held, bool mayStop, uint64_t ms) {
        down = true;
        if (!held) return;
        if (mayStop && ms > kFedMs) {
            dog.stop();
            stopped = true;
        } else if (stopped) {
            dog.start();
            stopped = false;
        } else {
            dog.feed();
        }
    }
    // True once after each lie().
    template <typename Dog>
    bool up(Dog &&dog, bool held) {
        if (!down) return false;
        down = false;
        if (held && stopped) dog.start();
        else if (held) dog.feed();
        stopped = false;
        return true;
    }
};

// ---- The memory dump ----
// Two switches, both behind the secure world: the download mode in a register of the TCSR block (qcom,dload-mode =
// <&tcsr 0x19000>), and SDI, the boot code that keeps the memory after a watchdog's reset. Linux:
// qcom_scm_set_download_mode(), qcom_scm_disable_sdi(). The register is only read and written through the secure world.
constexpr uint32_t kSvcBoot = 0x01u, kBootSdiConfig = 0x09u, kSvcIo = 0x05u, kIoRead = 0x01u, kIoWrite = 0x02u;
constexpr uint64_t kDloadMode = 0x01fd9000ULL;
constexpr uint64_t kDloadBits = 0x31u;   // 0x01 emergency download, 0x10 full dump, 0x20 minidump
struct Secure { int64_t x0; uint64_t x1; };

template <typename Scm>
Secure dumpMode(Scm &&scm) {
    return scm(kSvcIo, kIoRead, 1u, kDloadMode, 0u);
}

enum DumpOff : uint32_t {
    kDumpIsOff = 0u, kDumpReadFailed = 1u, kDumpWriteFailed = 2u, kDumpStillOn = 3u, kDumpSdiFailed = 4u,
};
// scm(service, command, count, a, b): `count` plain numbers. kDumpIsOff only when every call was answered with success and the
// mode was read back as off.
template <typename Scm>
DumpOff dumpOff(Scm &&scm) {
    const Secure before = dumpMode(scm);
    if (before.x0 != 0) return kDumpReadFailed;
    if (scm(kSvcIo, kIoWrite, 2u, kDloadMode, before.x1 & ~kDloadBits).x0 != 0) return kDumpWriteFailed;
    const Secure after = dumpMode(scm);
    if (after.x0 != 0 || (after.x1 & kDloadBits) != 0u) return kDumpStillOn;
    const Secure sdi = scm(kSvcBoot, kBootSdiConfig, 2u, 1u, 0u);   // the watchdog's debug mode off, SDI off
    return sdi.x0 == 0 && sdi.x1 == 0u ? kDumpIsOff : kDumpSdiFailed;
}
inline const char *dumpOffName(uint32_t r) {
    return r == kDumpIsOff ? "off, read back" : r == kDumpReadFailed ? "the mode cannot be read" :
           r == kDumpWriteFailed ? "the write was refused" : r == kDumpStillOn ? "still on after the write" : "mode off, but SDI refused";
}

// ---- Awake ----
// The watchdog for the time awake is off by default. The boot argument opd-dog=1 switches it on by itself kAwakeAfterS after the start (the
// start counts as good then, Opd2515BootGuardProto.h), unless somebody has switched it by hand before; kern.opd2515.watchdog=1 switches it on
// at once. The default becomes on once a tablet has passed, with the watchdog on, three system sleeps by `pm sys` and a night of idle sleep:
// ordinary sleep lets it run through freezes of up to 25 s, which no tablet has done yet. It is armed only after the memory dump was switched
// off and read back: otherwise a bite may end in the dump mode with a dark screen.
constexpr uint32_t kAwakeDefault = 0u;
constexpr uint32_t kAwakeAfterS = 180u;
inline bool awakeAutoDue(uint32_t bootArg, bool touched) { return bootArg != 0u && !touched; }
inline bool awakeMayArm(uint32_t dumpRc) { return dumpRc == kDumpIsOff; }

}  // namespace opd2515_sleep_dog
#endif
