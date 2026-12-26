// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): 67W Fast Charging Driver (Phase C0-S1 + C1 + C2 SuperVOOC v5).
//
// Hardware topology (verified live on Boot S1 & from capture/live.dts):
//   - Master SC8547D (0x6A, id=0x49): i2c@1988000 (TLMM GPIO 80 SDA / 81 SCL, IRQ GPIO 61)
//   - Slave  SC8547D (0x6A, id=0x49): i2c@a8c000  (TLMM GPIO 44 SDA / 45 SCL, IRQ GPIO 28; VBAT floating!)
//   - WAS4783 Switch (0x42, id=0x31): i2c@1990000 (TLMM GPIO 52 SDA / 53 SCL, shared w/ TFA9866)
//   - SOCCP PMIC-GLINK:               PMIC_RTR_SOCCP_APPS (owner=0x800a, via Opd2515Battery.cpp)
//
// Safety discipline (AGENTS.md):
//   - Default OFF at boot (enable via `s6 chg svooc on [10..61]`, `sysctl -w kern.opd2515_fastchg=20`,
//     or boot-arg `opd-fastchg=20`).
//   - NEVER switches WAS4783 away from USB(DP1/DN1) when attached to SDP/CDP (USB data host).
//   - Hardware OVP/OCP + 1s SC8547D watchdog (REG 0x09=0x13) armed before CHG_EN=1 on both CPs.
//   - Slave VBAT ADC reads ~7mV (floating pin on OPD2515); closed-loop uses master VBAT + SOCCP VBAT only.
//   - A session needs battery values that are fresh and make sense (Opd2515BatteryWatch.h), and ends before the system sleeps.
//   - Lockless emergencyRestoreSync() registered on sm8845_usbcon_register_reset_hook().
//   - Gunyah EL2 ISV=1 compliant: explicit noinline ldr/str MMIO helpers.

#ifndef OPD2515_FASTCHG_HOST_TEST // tests/fastchg_worker_host_test.cpp brings a model of the kernel, the wires and the battery driver
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <stdarg.h>
#include <string.h>

#include "Opd2515PowerProto.h"
#include "Opd2515FastChgProto.h"
#include "Opd2515ChargeRules.h"
#include "Opd2515DpProto.h"
#include "Opd2515BatteryWatch.h"

extern "C" {
#include "Opd2515FastChg.h"
#include "Opd2515Usb.h"
#include "Opd2515Dp.h"
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
void sm8845_usbcon_register_reset_hook(void (*fn)(void));
void opd2515_battery_get_telemetry(Opd2515BatteryTelemetry *out);
int  opd2515_buttons_is_screen_off(void);
uint8_t opd2515_thermal_get_pressure(void);
uint8_t opd2515_thermal_get_heat(int32_t *dieDeciC, int32_t *caseDeciC, uint8_t *profile);
bool opd2515_sys_dark(void);
}
#endif

namespace {

using namespace opd2515_fastchg;

#ifndef OPD2515_FASTCHG_HOST_TEST
// ---- Gunyah EL2 ISV=1 Safe MMIO ----
__attribute__((noinline))
uint32_t mmioRd32(volatile uint8_t *base, uint64_t off) {
    uint32_t v = 0;
    uintptr_t a = reinterpret_cast<uintptr_t>(base) + static_cast<uintptr_t>(off);
    __asm__ volatile("ldr %w0, [%1]\n\tdsb ld" : "=r"(v) : "r"(a) : "memory");
    return v;
}

__attribute__((noinline))
void mmioWr32(volatile uint8_t *base, uint64_t off, uint32_t v) {
    uintptr_t a = reinterpret_cast<uintptr_t>(base) + static_cast<uintptr_t>(off);
    __asm__ volatile("dsb st\n\tstr %w0, [%1]\n\tdsb sy" : : "r"(v), "r"(a) : "memory");
}

struct Window {
    IOMemoryMap *map = nullptr;
    volatile uint8_t *va = nullptr;
    bool open(uint64_t phys, uint64_t size) {
        if (va) return true;
        IODeviceMemory *mem = IODeviceMemory::withRange(phys, size);
        if (!mem) return false;
        map = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
        mem->release();
        va = map ? reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress()) : nullptr;
        return va != nullptr;
    }
    void close() {
        if (map) { map->release(); map = nullptr; }
        va = nullptr;
    }
};

// ---- Open-Drain TLMM Bit-Bang I2C (100 kHz default; 400 kHz for VOOCPHY TX window) ----
struct BbI2cBus {
    Window wSda, wScl;
    uint32_t savedSda = 0u, savedScl = 0u;
    uint32_t halfTicks = 1u, msTicks = 1000u;
    bool active = false;

    static constexpr uint32_t kOeBit     = 1u << 9;
    static constexpr uint32_t kEgpioPres = 1u << 11;
    static constexpr uint32_t kEgpioEn   = 1u << 12;

    void waitHalf() const {
        const uint64_t end = mach_absolute_time() + halfTicks;
        while (mach_absolute_time() < end) {}
    }
    void pinInit(volatile uint8_t *va) const {
        uint32_t v = mmioRd32(va, 0x00u) & ~0x3ffu;
        mmioWr32(va, 0x04u, 0u);
        v |= 3u;
        if (v & kEgpioPres) v |= kEgpioEn;
        mmioWr32(va, 0x00u, v);
    }
    void low(volatile uint8_t *va) const { mmioWr32(va, 0x00u, mmioRd32(va, 0x00u) | kOeBit); }
    void rel(volatile uint8_t *va) const { mmioWr32(va, 0x00u, mmioRd32(va, 0x00u) & ~kOeBit); }
    uint32_t lvl(volatile uint8_t *va) const { return mmioRd32(va, 0x04u) & 1u; }

    bool sclHigh() const {
        rel(wScl.va);
        const uint64_t end = mach_absolute_time() + msTicks;
        while (!lvl(wScl.va)) {
            if (mach_absolute_time() > end) return false;
        }
        waitHalf();
        return true;
    }
    void start() const {
        rel(wSda.va); (void)sclHigh();
        low(wSda.va); waitHalf();
        low(wScl.va); waitHalf();
    }
    void stop() const {
        low(wSda.va); waitHalf();
        (void)sclHigh();
        rel(wSda.va); waitHalf();
    }
    void busClear() const {
        rel(wSda.va); waitHalf();
        for (int i = 0; i < 9; ++i) {
            low(wScl.va); waitHalf();
            (void)sclHigh();
        }
        low(wScl.va); waitHalf();
        stop();
    }
    bool outByte(uint8_t b) const {
        for (int i = 7; i >= 0; --i) {
            if ((b >> i) & 1u) rel(wSda.va); else low(wSda.va);
            waitHalf();
            if (!sclHigh()) return false;
            low(wScl.va); waitHalf();
        }
        rel(wSda.va); waitHalf();
        if (!sclHigh()) return false;
        const bool ack = (lvl(wSda.va) == 0u);
        low(wScl.va); waitHalf();
        return ack;
    }
    uint8_t inByte(bool sendAck) const {
        uint8_t b = 0u;
        rel(wSda.va);
        for (int i = 7; i >= 0; --i) {
            waitHalf();
            (void)sclHigh();
            b |= static_cast<uint8_t>(lvl(wSda.va) << i);
            low(wScl.va);
        }
        if (sendAck) low(wSda.va);
        waitHalf();
        (void)sclHigh();
        low(wScl.va);
        rel(wSda.va);
        waitHalf();
        return b;
    }

    __attribute__((noinline))
    bool begin(uint32_t gpioSda, uint32_t gpioScl, uint32_t halfNs = 5000u) {
        uint64_t t = 0ULL;
        nanoseconds_to_absolutetime(halfNs, &t);
        halfTicks = t ? static_cast<uint32_t>(t) : 1u;
        nanoseconds_to_absolutetime(1000000ULL, &t);
        msTicks = t ? static_cast<uint32_t>(t) : 1000u;
        if (!wSda.open(kTlmmPhys + static_cast<uint64_t>(gpioSda) * kTlmmStride, 0x1000ULL) ||
            !wScl.open(kTlmmPhys + static_cast<uint64_t>(gpioScl) * kTlmmStride, 0x1000ULL)) {
            wSda.close(); wScl.close();
            return false;
        }
        savedSda = mmioRd32(wSda.va, 0x00u);
        savedScl = mmioRd32(wScl.va, 0x00u);
        pinInit(wSda.va);
        pinInit(wScl.va);
        waitHalf(); waitHalf();
        active = true;
        if (!lvl(wSda.va) || !lvl(wScl.va)) busClear();
        return lvl(wSda.va) && lvl(wScl.va);
    }

    __attribute__((noinline))
    void end() {
        if (!active) return;
        mmioWr32(wSda.va, 0x00u, savedSda);
        mmioWr32(wScl.va, 0x00u, savedScl);
        wSda.close(); wScl.close();
        active = false;
    }

    __attribute__((noinline))
    int readReg8(uint8_t addr, uint8_t reg, uint8_t *outVal) const {
        for (int tries = 0; tries < 3; ++tries) {
            start();
            if (!outByte(static_cast<uint8_t>(addr << 1)) || !outByte(reg)) {
                stop(); busClear(); continue;
            }
            start();
            if (!outByte(static_cast<uint8_t>((addr << 1) | 1u))) {
                stop(); busClear(); continue;
            }
            *outVal = inByte(false);
            stop();
            return 0;
        }
        return -1;
    }

    __attribute__((noinline))
    int readBlock(uint8_t addr, uint8_t startReg, uint8_t *outBuf, uint32_t len) const {
        if (!outBuf || len == 0u) return -1;
        for (int tries = 0; tries < 3; ++tries) {
            start();
            if (!outByte(static_cast<uint8_t>(addr << 1)) || !outByte(startReg)) {
                stop(); busClear(); continue;
            }
            start();
            if (!outByte(static_cast<uint8_t>((addr << 1) | 1u))) {
                stop(); busClear(); continue;
            }
            for (uint32_t i = 0u; i < len; ++i) {
                outBuf[i] = inByte((i + 1u) < len);
            }
            stop();
            return 0;
        }
        return -1;
    }

    __attribute__((noinline))
    int writeReg8(uint8_t addr, uint8_t reg, uint8_t val) const {
        for (int tries = 0; tries < 3; ++tries) {
            start();
            const bool ok = outByte(static_cast<uint8_t>(addr << 1)) &&
                            outByte(reg) && outByte(val);
            stop();
            if (ok) return 0;
            busClear();
        }
        return -1;
    }

    __attribute__((noinline))
    int writeReg16Pair(uint8_t addr, uint8_t reg, uint8_t b0, uint8_t b1) const {
        for (int tries = 0; tries < 2; ++tries) {
            start();
            const bool ok = outByte(static_cast<uint8_t>(addr << 1)) &&
                            outByte(reg) && outByte(b0) && outByte(b1);
            stop();
            if (ok) return 0;
            busClear();
        }
        return -1;
    }
};
#endif

constexpr uint32_t kTraceCap = 8192u;

struct FastChgState {
    IOLock *lock = nullptr;
    IOLock *soccpLock = nullptr;
    IOLock *wasLock = nullptr;
    IOSimpleLock *logLock = nullptr;
    bool inited = false;
    bool resetHooked = false;
    bool sysctlRegistered = false;
    volatile uint32_t workerRunning = 0u;
    volatile uint32_t armedLevel = 0u;    // 0 = OFF, 10..61 = max 100 mA/unit
    volatile uint32_t activeMode = kFcModeIdle;
    volatile uint32_t pdOverrideMv = 0u;
    volatile uint32_t ppsOverrideActive = 0u;
    volatile uint32_t hwTouched = 0u;     // 1 if WAS4783 switched or CP armed/enabled
    volatile uint32_t sessionActive = 0u; // 1 while in SuperVOOC or PPS CP session
    volatile uint32_t busUser = kBusFree; // BusUser: a session or a console command on the pumps' wires
    volatile uint32_t asleep = 0u;        // from just before the CPUs stop until they run again: no session
    volatile uint32_t revoked = 0u;       // the thread was found hanging: it does nothing any more until a restart
    volatile uint32_t rescue = 0u;        // kern.opd2515.charge_rescue
    volatile uint32_t sw[kOpdChargeSwitches] = { 1u };   // OpdChargeSwitch
    volatile uint32_t inputHeld = 0u;     // a session has the charger's input off
    volatile uint32_t beat = 0u;          // the thread's signs of life, see alive()
    Quiet quiet = {};                     // the battery driver's loop only
    uint32_t hangs = 0u;
    thread_t worker = THREAD_NULL;
    uint8_t masterId = kScId8547D;
    uint8_t slaveId  = kScId8547D;
    bool masterCpOn = false;
    bool slaveCpOn  = false;
    bool buckSuspended = false;
    bool cpWorkNotified = false;
    bool wasSwitched = false;
    bool pdProbedThisPlug = false;
    bool pdNearFull = false;               // the battery had 4.5 V: pdNearFullStep()
    bool buckChargingEnabled = false;
    uint64_t inputAskMs = 0u, inputHeldMs = 0u;   // the input was told to go off: last time, first time in this session
    bool inputOwed = false;    // the input was given back and the firmware has not confirmed it
    bool plugged = false;      // see plugged()
    bool pdUnsure = false;     // a fixed PD voltage was asked for and nobody has answered: it counts, and is asked for again
    bool startChecks = true;   // what a kernel that died in a session may have left behind, see inputAtStart() and routeAtStart()
    bool routeDue = true;
    bool ucpOn = false;
    uint8_t noTempRounds = 0u;
    bool statRead = false;     // statBuf is from the last look
    uint8_t noHsStreak = 0u;
    uint8_t ppsFailStreak = 0u;
    bool cableBad = false;     // the adapter has said so in this supply of power
    uint32_t ppsReqMv = 0u;
    uint32_t ppsReqMa = 0u;
    int32_t lastAppliedIclUa = -1;
    uint32_t hostIclWait = 0u; // worker loops until the next applyPdHostLimits()
    int32_t hostIclUa = 0;     // input limit written for a computer; kept until another port type is seen
    int32_t lastLoggedP12 = -9999;
    int32_t lastLoggedP67 = -9999;
    PdSelection pdSel = {};
    PpsHandoffGate ppsHandoff = {};
    DualCpState dualCp = {};
    SvoocFsm fsm = {};
    CgclState cgcl = {};
    opd2515_charge::ChargeHeat heat = {};
    opd2515_charge::PlainBoost plain = { 0, false, 0u, opd2515_charge::kPlainTop, 0u, 0u, 0u, 0u, 0u, 0u, 0u };
    bool plainPoll = false;    // the battery driver reads fast for the plain charger
    SvoocCurveState curve = {};
    SvoocThermalGate gate = {};
    PumpLook masterLook = {}, slaveLook = {};
    DirectOver over = {};
    opd2515_watch::BatterySample bat = {}; // the thread's last look
    opd2515_watch::SampleRest rest = {};
    volatile uint32_t fvTestMv = 0u; // s6 chg fv: a lower charging voltage for tests, 0 = none
    BuckLimits buck;
    Sc8547Adc masterAdc = {};
    Sc8547Adc slaveAdc  = {};
    uint8_t dumpBuf[64];
    uint8_t adcBuf[10];
    uint8_t statBuf[10];
    uint32_t pdoBuf[kPpsMaxPdos];
    char traceBuf[kTraceCap];
    uint32_t traceLen = 0u;
    char traceOut[kTraceCap];
    char diagBuf[2048];
    struct sysctl_oid oidCtrl;
    struct sysctl_oid oidLog;
    struct sysctl_oid oidDiag;
};

FastChgState gFc;

uint64_t nowMs() {
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

__attribute__((noinline))
void traceAppendLine(const char *fmt, ...) __printflike(1, 2);

__attribute__((noinline))
void traceAppendLine(const char *fmt, ...) {
    char line[160];
    va_list ap;
    va_start(ap, fmt);
    const uint64_t ms = nowMs();
    int n0 = snprintf(line, sizeof(line), "[%llu.%03llu] ",
                      static_cast<unsigned long long>(ms / 1000ULL),
                      static_cast<unsigned long long>(ms % 1000ULL));
    if (n0 < 0) n0 = 0;
    int n1 = vsnprintf(line + n0, sizeof(line) - static_cast<size_t>(n0), fmt, ap);
    va_end(ap);
    if (n1 < 0) n1 = 0;
    size_t total = static_cast<size_t>(n0 + n1);
    if (total + 2u >= sizeof(line)) total = sizeof(line) - 2u;
    line[total++] = '\n';
    line[total] = '\0';

    if (gFc.logLock) IOSimpleLockLock(gFc.logLock);
    if (gFc.traceLen + total >= kTraceCap) {
        const size_t drop = (kTraceCap / 2u);
        if (gFc.traceLen > drop) {
            memmove(gFc.traceBuf, gFc.traceBuf + drop, gFc.traceLen - drop);
            gFc.traceLen -= static_cast<uint32_t>(drop);
        } else {
            gFc.traceLen = 0u;
        }
    }
    memcpy(gFc.traceBuf + gFc.traceLen, line, total);
    gFc.traceLen += static_cast<uint32_t>(total);
    gFc.traceBuf[gFc.traceLen] = '\0';
    if (gFc.logLock) IOSimpleLockUnlock(gFc.logLock);
}

uint32_t readGpioInputLevel(uint32_t gpio) {
    Window w;
    if (!w.open(kTlmmPhys + static_cast<uint64_t>(gpio) * kTlmmStride, 0x1000ULL)) return 9u;
    const uint32_t lvl = mmioRd32(w.va, 0x04u) & 1u;
    w.close();
    return lvl;
}

uint32_t parseU32(const char *&p) {
    while (*p == ' ') p++;
    uint32_t v = 0u;
    while (*p >= '0' && *p <= '9') {
        v = v * 10u + static_cast<uint32_t>(*p - '0');
        p++;
    }
    return v;
}

// A sign of life, once in every round of whatever may take longer. Only from the worker: the console asks the firmware through the same
// functions, and that says nothing about the worker.
void alive() {
    if (current_thread() == gFc.worker) (void)__atomic_add_fetch(&gFc.beat, 1u, __ATOMIC_RELEASE);
}
bool revoked() { return __atomic_load_n(&gFc.revoked, __ATOMIC_SEQ_CST) != 0u; }

bool switchOn(OpdChargeSwitch which) { return __atomic_load_n(&gFc.sw[which], __ATOMIC_ACQUIRE) != 0u; }
bool guards() { return switchOn(kOpdChargeGuards); }

// The thermal pressure a session goes by.
__attribute__((noinline))
uint8_t chargePressure() {
    int32_t dieDeciC = 0, caseDeciC = 0;
    uint8_t profile = 0u;
    const uint8_t now = opd2515_thermal_get_heat(&dieDeciC, &caseDeciC, &profile);
    return guards() ? opd2515_charge::chargeHeatStep(gFc.heat, now, profile, dieDeciC, caseDeciC) : now;
}

// What a session may have. 0 also while the system sleeps, in a dark wake, and once the charger was taken away from this thread.
uint32_t armedNow() {
    if (revoked() || __atomic_load_n(&gFc.asleep, __ATOMIC_SEQ_CST) != 0u || opd2515_sys_dark()) return 0u;
    return __atomic_load_n(&gFc.armedLevel, __ATOMIC_ACQUIRE);
}
const char *whyDisarmed() {
    return revoked() ? "revoked" : __atomic_load_n(&gFc.armedLevel, __ATOMIC_ACQUIRE) == 0u ? "user-off" : "sleep";
}

// One question to the firmware at a time. A worker that hangs may never give this back: then the console gets no answer instead of hanging too.
bool soccpTake() {
    if (revoked() && __atomic_load_n(&gFc.workerRunning, __ATOMIC_ACQUIRE) != 0u && current_thread() != gFc.worker) return false;
    if (gFc.soccpLock) IOLockLock(gFc.soccpLock);
    alive();
    return true;
}

__attribute__((noinline))
bool fetchSoccpPropRoEx(uint32_t prop, int32_t *outVal, int32_t *outRes) {
    if (outRes) *outRes = -16;
    if (!soccpTake()) return false;
    uint32_t seq0 = 0u;
    opd2515_battery_get_soccp_seqs(&seq0, nullptr, nullptr, nullptr, nullptr);
    if (opd2515_battery_soccp_get_ro(prop) != 0) {
        if (gFc.soccpLock) IOLockUnlock(gFc.soccpLock);
        if (outRes) *outRes = -19;
        return false;
    }
    bool ok = false;
    int32_t val = 0, res = -110;
    for (int i = 0; i < 25; ++i) {
        IOSleep(10);
        alive();
        uint32_t seq1 = 0u;
        opd2515_battery_get_soccp_seqs(&seq1, nullptr, nullptr, nullptr, nullptr);
        if (seq1 == seq0) continue;
        int32_t v = 0, r = -1;
        if (opd2515_battery_get_soccp_last(prop, &v, &r) == 0) {
            val = v;
            res = r;
            ok = (r == 0);
            break;
        }
    }
    if (gFc.soccpLock) IOLockUnlock(gFc.soccpLock);
    if (outVal) *outVal = val;
    if (outRes) *outRes = res;
    return ok;
}

__attribute__((noinline))
bool fetchSoccpPropRo(uint32_t prop, int32_t *outVal) {
    return fetchSoccpPropRoEx(prop, outVal, nullptr);
}

constexpr int kSetNoAnswer = -110; // sent, and nobody has answered yet: the firmware may have taken it all the same

// Waits 300 ms at most: under running pumps nobody may be away for long, and a sleep waits for the end of a session.
__attribute__((noinline))
int sendSoccpSetSync(uint32_t prop, int32_t val, int32_t *outRes, uint32_t *outLen) {
    if (!soccpTake()) return -16;
    // Once the charger was taken away from the worker it asks an adapter for nothing more than 5 V.
    if (revoked() && (prop == kPropPpsVoltMv || prop == kPropPpsCurrMa || (prop == kPropFixedPdMv && val > 5000))) {
        if (gFc.soccpLock) IOLockUnlock(gFc.soccpLock);
        if (outRes) *outRes = -16;
        return -16;
    }
    const uint32_t seq0 = opd2515_battery_expect_set(prop);
    int ret = opd2515_battery_soccp_set(prop, val);
    int32_t res = ret;
    uint32_t slen = 0u;
    if (ret == 0) {
        ret = kSetNoAnswer;
        for (int i = 0; i < 30; ++i) {
            IOSleep(10);
            alive();
            uint32_t seq1 = 0u;
            opd2515_battery_get_soccp_seqs(nullptr, &seq1, &res, &slen, nullptr);
            if (seq1 != seq0) {
                ret = 0;
                break;
            }
        }
        if (ret != 0) res = kSetNoAnswer; // what was read is the answer before
    }
    if (ret != 0) (void)opd2515_battery_expect_set(kNoSetProp); // too late it must not pass for the answer to the next one
    if (gFc.soccpLock) IOLockUnlock(gFc.soccpLock);
    if (outRes) *outRes = res;
    if (outLen) *outLen = slen;
    return ret;
}

__attribute__((noinline))
bool fetchPdosFresh(uint32_t outPdos[kPpsMaxPdos], uint32_t *outCnt,
                    uint32_t *outVmax, uint32_t *outImax) {
    if (!soccpTake()) return false;
    uint32_t seq0 = 0u;
    opd2515_battery_get_soccp_seqs(nullptr, nullptr, nullptr, nullptr, &seq0);
    if (opd2515_battery_req_pdo_ro() != 0) {
        if (gFc.soccpLock) IOLockUnlock(gFc.soccpLock);
        return false;
    }
    bool ok = false;
    for (int i = 0; i < 30; ++i) {
        IOSleep(10);
        alive();
        uint32_t seq1 = 0u;
        opd2515_battery_get_soccp_seqs(nullptr, nullptr, nullptr, nullptr, &seq1);
        if (seq1 != seq0) {
            ok = (opd2515_battery_get_pdo_cache(outPdos, outCnt, outVmax, outImax) == 0);
            break;
        }
    }
    if (gFc.soccpLock) IOLockUnlock(gFc.soccpLock);
    return ok;
}

// Verified live on OPD2515 SOCCP: kPropPpsVoltMv (29) MUST be written BEFORE kPropPpsCurrMa (30)
// because SOCCP triggers the USB-PD PPS Request packet upon receiving kPropPpsCurrMa.
__attribute__((noinline))
bool sendPpsReqSync(uint32_t mv, uint32_t ma) {
    int32_t rV = -1, rI = -1;
    gFc.ppsReqMv = mv; // counts from now on: the adapter may follow long before the answer is here
    gFc.ppsReqMa = ma;
    const int rcV = sendSoccpSetSync(kPropPpsVoltMv, static_cast<int32_t>(mv), &rV, nullptr);
    const int rcI = sendSoccpSetSync(kPropPpsCurrMa, static_cast<int32_t>(ma), &rI, nullptr);
    return rcV == 0 && rV == 0 && rcI == 0 && rI == 0;
}

// ---- Low-level WAS4783 & SC8547D helpers (aligned with oplus_chg_v2.ko & oplus_typec_switch_i2c.ko) ----
// Shared mutex-protected bit-masked RMW: FastChg exclusively owns 0x04/0x05 mask 0x98,
// preserving DP AUX SBU bits [6:5] (mask 0x60) at all times.
__attribute__((noinline))
bool was4783SetFastChg(bool toFastChg) {
    if (gFc.wasLock) IOLockLock(gFc.wasLock);
    BbI2cBus bus;
    if (!bus.begin(kGpioSwSda, kGpioSwScl, 2500u)) {
        bus.end();
        if (gFc.wasLock) IOLockUnlock(gFc.wasLock);
        return false;
    }
    uint8_t st0 = 0u, cur04 = kWasEnDefault, cur05 = kWasSelUsb;
    if (bus.readReg8(kI2cAddrWas4783, kWasRegSwStatus0, &st0) != 0 ||
        bus.readReg8(kI2cAddrWas4783, kWasRegSwEnable, &cur04) != 0 ||
        bus.readReg8(kI2cAddrWas4783, kWasRegSwSelect, &cur05) != 0) {
        bus.end();
        if (gFc.wasLock) IOLockUnlock(gFc.wasLock);
        return false;
    }
    if (decodeWas4783Route(st0) == kWasRouteAudio) {
        bus.end();
        if (gFc.wasLock) IOLockUnlock(gFc.wasLock);
        return false;
    }
    uint8_t new04 = 0u, new05 = 0u;
    opd2515_dp::planWas4783FastChg(cur04, cur05, toFastChg, &new04, &new05);
    const bool ok = (bus.writeReg8(kI2cAddrWas4783, kWasRegSwSelect, new05) == 0) &&
                    (bus.writeReg8(kI2cAddrWas4783, kWasRegSwEnable, new04) == 0);
    if (ok && toFastChg) IOSleep(10);
    uint8_t rb = 0u;
    if (ok) (void)bus.readReg8(kI2cAddrWas4783, kWasRegSwStatus0, &rb);
    bus.end();
    if (gFc.wasLock) IOLockUnlock(gFc.wasLock);
    const uint8_t want = toFastChg ? 0x0fu : 0x05u;
    if (ok && (rb & 0x0fu) == want) {
        gFc.wasSwitched = toFastChg;
        return true;
    }
    return false;
}

static inline bool isFastChgBlockedByUsbOrDp() {
    return (opd2515_usb_is_host_active() != 0) ||
           (opd2515_usb_is_own_bus() != 0) ||
           (opd2515_usb_is_ufp_or_dp_active() != 0) ||
           (opd2515_dp_is_active() != 0);
}

__attribute__((noinline))
void sc8547InitDevice(BbI2cBus &bus, bool isSlave) {
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegAdcCtrl, 0x00u);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVacOvp, 0x01u);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVbusOvp, kScDtVbusOvp);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVbatOvp, kScDtVbatOvp);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegIbusOcp, isSlave ? kScDtIbusOcpSlave : kScDtIbusOcpMaster);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVbatOvpAlm, 0xbfu);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVoocCtrl, 0x00u);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVoocMisc, 0x60u);
    uint8_t r09 = 0u;
    if (bus.readReg8(kI2cAddrSc8547, kScRegCtrl2Wdt, &r09) == 0) {
        (void)bus.writeReg8(kI2cAddrSc8547, kScRegCtrl2Wdt, static_cast<uint8_t>(r09 | 0x10u));
    }
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegIntMask, 0x02u);
    if (!isSlave) {
        uint8_t r3b = 0u;
        if (bus.readReg8(kI2cAddrSc8547, kScRegOtgCtrl, &r3b) == 0) {
            (void)bus.writeReg8(kI2cAddrSc8547, kScRegOtgCtrl, static_cast<uint8_t>(r3b | 0x04u));
        }
    }
}

// The master pump's under-current protection.
__attribute__((noinline))
void setUcp(BbI2cBus &bus, bool on) {
    uint8_t r05 = 0u, r08 = 0u;
    if (bus.readReg8(kI2cAddrSc8547, kScRegIbusOcp, &r05) == 0) {
        (void)bus.writeReg8(kI2cAddrSc8547, kScRegIbusOcp, ucpReg05(r05, on));
    }
    if (bus.readReg8(kI2cAddrSc8547, kScRegSsTimeout, &r08) == 0) {
        (void)bus.writeReg8(kI2cAddrSc8547, kScRegSsTimeout, ucpReg08(r08, on));
    }
    gFc.ucpOn = false;
    if (!on || bus.readReg8(kI2cAddrSc8547, kScRegIbusOcp, &r05) != 0 || (r05 & 0x80u) != 0u) return;
    gFc.ucpOn = true;
    traceAppendLine("UCP on (05=%02x)", r05);
}

__attribute__((noinline))
void sc8547SvoocHwSetting(BbI2cBus &bus, bool isSlave) {
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVacOvp, 0x01u);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVbusOvp, kScDtVbusOvp);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegIbusOcp, isSlave ? kScDtIbusOcpSlave : kScDtIbusOcpMaster);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegCtrl2Wdt, 0x13u); // 2:1 mode + 1s hardware WDT!
    uint8_t r11 = 0u;
    if (bus.readReg8(kI2cAddrSc8547, kScRegAdcCtrl, &r11) == 0) {
        (void)bus.writeReg8(kI2cAddrSc8547, kScRegAdcCtrl, static_cast<uint8_t>(r11 | 0x80u));
    }
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegPmid2Out1, 0x70u);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVoocCfg, 0xd1u);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVoocMisc, 0x60u);
    if (!isSlave) {
        setUcp(bus, false); // sc8547d_cp_set_sstimeout_ucp_enable(0), until the current flows
    }
}

// Stops a pump. True once its enable bit is read back as 0. False: it may go on, and nobody touches it any more: every read of this register
// feeds its watchdog, which is on in every session and stops it a second after the last one.
constexpr int kPumpStopTries = 3;
__attribute__((noinline))
bool pumpStop(BbI2cBus &bus, uint8_t devId, bool isSlave) {
    uint8_t r07 = 0xffu;
    int rc = -1;
    for (int i = 0; i < kPumpStopTries; ++i) {
        (void)bus.writeReg8(kI2cAddrSc8547, kScRegChgCtrl, sc8547ChgCtrlVal(devId, isSlave, false));
        if (!guards()) return true;
        rc = bus.readReg8(kI2cAddrSc8547, kScRegChgCtrl, &r07);
        if (rc == 0 && (r07 & 0x80u) == 0u) return true;
    }
    traceAppendLine("%s PUMP NOT CONFIRMED as off (rc=%d 07=%02x), left to its watchdog", isSlave ? "SLAVE" : "MASTER", rc, r07);
    return false;
}

// False: pumpStop() was not confirmed, and the pump keeps its watchdog and all its limits.
__attribute__((noinline))
bool sc8547ResetVoocphy(BbI2cBus &bus, uint8_t devId, bool isSlave) {
    if (!pumpStop(bus, devId, isSlave)) return false;
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVbatOvp, kScDtVbatOvp);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVacOvp, 0x01u);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVbusOvp, kScDtVbusOvp);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegIbusOcp, isSlave ? kScDtIbusOcpSlave : kScDtIbusOcpMaster);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegCtrl2Wdt, 0x10u); // 2:1 mode, disable WDT while idle
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegAdcCtrl, 0x00u);
    if (!isSlave) {
        (void)bus.writeReg16Pair(kI2cAddrSc8547, kScRegVoocTxHi, 0x00u, 0x00u);
        (void)bus.writeReg8(kI2cAddrSc8547, kScRegVoocIntMask, 0x7fu);
        (void)bus.writeReg8(kI2cAddrSc8547, kScRegDpdmCtrl, 0xc0u);
        (void)bus.writeReg8(kI2cAddrSc8547, kScRegVoocCtrl, 0x00u);
        (void)bus.writeReg16Pair(kI2cAddrSc8547, kScRegVoocPreHi, 0x00u, 0x00u);
    }
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegIntMask, 0x02u);
    return true;
}

__attribute__((noinline))
void sc8547PpsHwSetting(BbI2cBus &bus, bool isSlave) {
    sc8547InitDevice(bus, isSlave);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVacOvp, 0x01u);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVbusOvp, kScDtVbusOvp);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVbatOvp, kScDtVbatOvp);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegIbusOcp, isSlave ? kScDtIbusOcpSlave : kScDtIbusOcpMaster);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegCtrl2Wdt, 0x13u); // 2:1 mode + 1s hardware WDT!
    uint8_t r11 = 0u;
    if (bus.readReg8(kI2cAddrSc8547, kScRegAdcCtrl, &r11) == 0) {
        (void)bus.writeReg8(kI2cAddrSc8547, kScRegAdcCtrl, static_cast<uint8_t>(r11 | 0x80u));
    }
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegPmid2Out1, 0x70u);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVoocCtrl, 0x00u); // VOOCPHY strictly OFF for PPS
    if (!isSlave) {
        setUcp(bus, false);
    }
}

__attribute__((noinline))
bool sc8547StartVoocphy(BbI2cBus &bus) {
    uint8_t r07 = 0u;
    if (bus.readReg8(kI2cAddrSc8547, kScRegChgCtrl, &r07) != 0) return false;
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegChgCtrl, static_cast<uint8_t>(r07 | 0x40u)); // REG_RST
    IOSleep(10);
    sc8547InitDevice(bus, false);
    (void)bus.writeReg16Pair(kI2cAddrSc8547, kScRegVoocPreHi, 0x00u, 0x00u);
    uint8_t r34 = 0u;
    if (bus.readReg8(kI2cAddrSc8547, kScRegVoocMisc, &r34) == 0) {
        (void)bus.writeReg8(kI2cAddrSc8547, kScRegVoocMisc, static_cast<uint8_t>(r34 | 0x40u));
    }
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegDpdmCtrl, 0x21u);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVoocCtrl0, 0x00u);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVoocCfg, 0xd1u);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVoocIntMask, 0x05u);
    // Enable VOOCPHY & trigger handshake pulse
    return bus.writeReg8(kI2cAddrSc8547, kScRegVoocCtrl, 0x81u) == 0;
}

// One unanswered question is not an unplug: what the firmware said last counts until it says something else.
bool plugged(const Opd2515BatteryTelemetry &t) {
    if (t.onlineValid != 0u) gFc.plugged = t.usbOnline != 0u;
    return gFc.plugged;
}

const opd2515_watch::BatterySample &look() {
    opd2515_battery_get_sample(&gFc.bat);
    return gFc.bat;
}

// For the limits of the ordinary charger, which hold with any reading: the hotter sensor even when the two contradict each other. A session
// goes by batteryFit() instead.
constexpr uint32_t kBuckTempAgeMs = 30000u;
__attribute__((noinline))
bool readEffectiveBatTemp(int32_t *outTemp) {
    using namespace opd2515_watch;
    const BatterySample &s = look();
    Opd2515BatteryTelemetry t = {};
    opd2515_battery_get_telemetry(&t);
    int32_t p67 = 0;
    const bool hasP12 = s.up && t.tempValid != 0u && s.ageMs[kTemp] <= kBuckTempAgeMs;
    const bool hasP67 = s.up && s.ageMs[kOemTemp] <= kBuckTempAgeMs && opd2515_battery_get_soccp_temp(&p67) == 0;
    if (!hasP12 && !hasP67) return false;
    *outTemp = !hasP67 || (hasP12 && t.batCentiC > p67) ? t.batCentiC : p67;
    if (s.tempOk && s.centiC > *outTemp) *outTemp = s.centiC;
    return true;
}

// Fresh and plausible values are the condition for every session. False: the log says why, and there is a pause of a minute, three times
// per plug.
__attribute__((noinline))
bool batteryFit(const char *what) {
    using namespace opd2515_watch;
    const BatterySample &s = look();
    const Fault fault = judge(s);
    if (fault == kFine) return true;
    restAfterFault(gFc.rest, nowMs());
    traceAppendLine("BATTERY %s: %s #%u (soc=%u/%u v=%d/%u i=%d/%u", what, faultName(fault), gFc.rest.times,
                    s.socPct, s.ageMs[kSoc], s.vbatMv, s.ageMs[kVolt], s.ibatMa, s.ageMs[kCurr]);
    traceAppendLine("  t=%d/%u/%u p67=%d ms old)", s.centiC, s.ageMs[kTemp], s.ageMs[kOemTemp], s.oemCentiC);
    return false;
}

__attribute__((noinline))
void traceBatTemp() {
    const opd2515_watch::BatterySample &s = gFc.bat;
    if (s.centiC == gFc.lastLoggedP12 && s.oemCentiC == gFc.lastLoggedP67) return;
    gFc.lastLoggedP12 = s.centiC;
    gFc.lastLoggedP67 = s.oemCentiC;
    traceAppendLine("TEMP %d (p67=%d, +%d)", s.centiC, s.oemCentiC, s.hidden);
}

// A raised PD voltage back to 5 V. It counts as there until the firmware has confirmed that it is gone, and
// applyFixedPdBuck() asks again.
__attribute__((noinline))
bool dropPdVoltage(const char *why) {
    int32_t res = -1;
    const int rc = sendSoccpSetSync(kPropFixedPdMv, 5000, &res, nullptr);
    const uint32_t was = __atomic_load_n(&gFc.pdOverrideMv, __ATOMIC_ACQUIRE);
    const bool ok = rc == 0 && res == 0;
    if (ok) {
        __atomic_store_n(&gFc.pdOverrideMv, 0u, __ATOMIC_RELEASE);
        gFc.pdUnsure = false;
    }
    traceAppendLine("PD %umV -> 5000mV: %s rc=%d res=%d", was, why, rc, res);
    return ok;
}

// The firmware was told that the pumps work: it hears of their end, twice if need be, before the charger gets its input back.
__attribute__((noinline))
void pumpsAreOver() {
    int32_t res = -1;
    int rc = sendSoccpSetSync(kPropCpWorkStart, 0, &res, nullptr);
    if (rc != 0 || res != 0) rc = sendSoccpSetSync(kPropCpWorkStart, 0, &res, nullptr);
    if (rc != 0 || res != 0) traceAppendLine("cpWorkStart=0 NOT CONFIRMED rc=%d res=%d", rc, res);
    gFc.cpWorkNotified = false;
}

// Somebody has switched the charger's input off (`batt suspend`). It stays off, and no session goes around that.
__attribute__((noinline))
bool inputSuspended() {
    Opd2515BatteryTelemetry t = {};
    opd2515_battery_get_telemetry(&t);
    return t.chgSusp != 0u;
}

__attribute__((noinline))
void giveInput() {
    gFc.inputOwed = false;
    gFc.lastAppliedIclUa = -1;
    if (inputSuspended()) return;
    int32_t res = -1;
    int rc = sendSoccpSetSync(kPropIclOrSusp, -1, &res, nullptr);
    if (rc != 0 || res != 0) rc = sendSoccpSetSync(kPropIclOrSusp, -1, &res, nullptr);
    gFc.inputOwed = rc != 0 || res != 0;
    if (gFc.inputOwed) traceAppendLine("input back NOT CONFIRMED rc=%d res=%d", rc, res);
}

void askInputOff() {
    gFc.inputAskMs = nowMs();
    if (!revoked()) (void)opd2515_battery_soccp_set(kPropIclOrSusp, 0);
}

// The input goes off for a session. From here on the battery driver watches this thread.
void holdInput() {
    gFc.buckSuspended = true;
    __atomic_store_n(&gFc.inputHeld, 1u, __ATOMIC_SEQ_CST);
    askInputOff();
    gFc.inputHeldMs = gFc.inputAskMs;
}

// May a pump start? Input and pump must not both charge the battery. False: the firmware has not confirmed yet that the input is off. It is
// told again every second; the caller gives up after kInputOffMs.
constexpr uint64_t kInputOffMs = 5000u;
__attribute__((noinline))
bool inputOffNow() {
    if (!guards() || opd2515_battery_input_is_off() != 0u) return true;
    if (nowMs() - gFc.inputAskMs >= opd2515_charge::kInputAgainMs) askInputOff();
    return false;
}
bool inputOffLate() { return nowMs() - gFc.inputHeldMs >= kInputOffMs; }

// For PPS, where the adapter waits for nothing. False also when the session has to end.
__attribute__((noinline))
bool inputOffWait() {
    while (!inputOffNow()) {
        if (armedNow() == 0u) return false;
        if (inputOffLate()) {
            opd2515_watch::restAfterFault(gFc.rest, nowMs());
            traceAppendLine("INPUT NOT CONFIRMED as off");
            return false;
        }
        IOSleep(20);
        alive();
    }
    return true;
}

// A pump begins to charge. Not any more once the charger was taken away from this thread, also when that happens at this very moment.
__attribute__((noinline))
bool pumpStart(BbI2cBus &bus, uint8_t devId, bool isSlave) {
    if (revoked()) return false;
    opd2515_battery_set_pumps(1u);
    const bool ok = bus.writeReg8(kI2cAddrSc8547, kScRegChgCtrl, sc8547ChgCtrlVal(devId, isSlave, true)) == 0;
    if (!revoked()) return ok;
    (void)pumpStop(bus, devId, isSlave);
    return false;
}

void leaveSession() {
    opd2515_battery_set_pumps(0u);
    opd2515_battery_set_fast_poll(0u);
    gFc.masterLook = gFc.slaveLook = {};
    __atomic_store_n(&gFc.activeMode, kFcModeIdle, __ATOMIC_RELEASE);
    __atomic_store_n(&gFc.hwTouched, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gFc.sessionActive, 0u, __ATOMIC_SEQ_CST);
    busGive(gFc.busUser, kBusSession);
}

// The order matters: the thread says that a session begins and looks whether it may, opd2515_fastchg_sleep() forbids it and looks whether one
// is under way. The values are read afresh first: until now they were asked for every 5 s only.
__attribute__((noinline))
bool enterSession(uint32_t mode) {
    bool have = false;
    for (int i = 0; i < 100 && !(have = busTake(gFc.busUser, kBusSession)); ++i) { // a console command reads the pumps
        IOSleep(20);
        alive();
    }
    if (!have) {
        traceAppendLine("session not started: a console command holds the pumps' wires");
        return false;
    }
    __atomic_store_n(&gFc.sessionActive, 1u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gFc.activeMode, mode, __ATOMIC_RELEASE);
    __atomic_store_n(&gFc.hwTouched, 1u, __ATOMIC_RELEASE);
    opd2515_battery_set_fast_poll(1u);
    for (int i = 0; i < 25 && armedNow() != 0u && opd2515_watch::judge(look(), 1000u) != opd2515_watch::kFine; ++i) {
        IOSleep(100);
        alive();
    }
    if (armedNow() != 0u && batteryFit("start")) {
        gFc.over = {};
        return true;
    }
    leaveSession();
    return false;
}

// Up to 300 ms for each value when the firmware does not answer.
__attribute__((noinline))
void writeBuckLimits(int32_t batCentiC) {
    const uint32_t due = buckLimitsDue(gFc.buck);
    for (uint32_t w = kBuckWriteFv; w <= kBuckWriteFcc; w <<= 1) {
        if ((due & w) == 0u) continue;
        const bool fv = w == kBuckWriteFv;
        const int32_t val = fv ? gFc.buck.wantFvMv : gFc.buck.wantFccUa;
        int32_t sres = -1;
        const int rc = sendSoccpSetSync(fv ? kPropFvMv : kPropFcc, val, &sres, nullptr);
        buckLimitsDone(gFc.buck, w, rc == 0 && sres == 0);
        traceAppendLine("buck %s=%d t=%d port=%u cap=%u rc=%d res=%d", fv ? "fv" : "fcc", val, batCentiC,
                        gFc.buck.port, gFc.buck.capped ? 1u : 0u, rc, sres);
    }
}

// A session that is being torn down does not wait for the answers: the limits stay unconfirmed and the next round writes them
// again.
__attribute__((noinline))
void applyBuckThermalCap(bool tempValid, int32_t batCentiC, bool screenOn, bool teardown) {
    if (!tempValid) return;
    buckLimitsPlan(gFc.buck, batCentiC, screenOn);
    const int32_t testMv = static_cast<int32_t>(__atomic_load_n(&gFc.fvTestMv, __ATOMIC_ACQUIRE));
    if (testMv != 0 && testMv < gFc.buck.wantFvMv) buckLimitsWant(gFc.buck, gFc.buck.wantFccUa, testMv);
    if (!teardown) {
        writeBuckLimits(batCentiC);
        return;
    }
    if (gFc.buck.wantFvMv >= 0) (void)opd2515_battery_soccp_set(kPropFvMv, gFc.buck.wantFvMv);
    if (gFc.buck.wantFccUa >= 0) (void)opd2515_battery_soccp_set(kPropFcc, gFc.buck.wantFccUa);
    buckLimitsUnknown(gFc.buck);
}

// The slave pump goes off in the middle of a session. False: nobody knows whether it did, and the session has to end.
__attribute__((noinline))
bool slaveStop(BbI2cBus &sb) {
    gFc.slaveCpOn = !pumpStop(sb, gFc.slaveId, true);
    if (!gFc.slaveCpOn) return true;
    opd2515_watch::restAfterFault(gFc.rest, nowMs());
    return false;
}

// A pump that may still run stops by itself a second after the last read; until then the charger's input stays off.
__attribute__((noinline))
void pumpWatchdogWait() {
    traceAppendLine("waiting for the pumps' watchdog");
    for (int i = 0; i < 6; ++i) {
        IOSleep(200);
        alive();
    }
}

__attribute__((noinline))
void safeTeardownSession(const char *reason) {
    alive();
    traceAppendLine("teardown: %s (mOn=%u sOn=%u sw=%u buck=%u)",
                    reason, gFc.masterCpOn ? 1u : 0u, gFc.slaveCpOn ? 1u : 0u,
                    gFc.wasSwitched ? 1u : 0u, gFc.buckSuspended ? 1u : 0u);
    const bool ran = gFc.masterCpOn || gFc.slaveCpOn || gFc.cpWorkNotified;
    bool off = false;
    {
        BbI2cBus sb;
        off = sb.begin(kGpioSlaveSda, kGpioSlaveScl, 2500u) && sc8547ResetVoocphy(sb, gFc.slaveId, true);
        sb.end();
    }
    {
        BbI2cBus mb;
        off = mb.begin(kGpioMasterSda, kGpioMasterScl, 2500u) && sc8547ResetVoocphy(mb, gFc.masterId, false) && off;
        mb.end();
    }
    if (ran && !off && guards()) pumpWatchdogWait();
    gFc.slaveCpOn = gFc.masterCpOn = false;
    opd2515_battery_set_pumps(0u);
    if (gFc.wasSwitched) {
        (void)was4783SetFastChg(false);
    }
    if (__atomic_exchange_n(&gFc.ppsOverrideActive, 0u, __ATOMIC_ACQ_REL) != 0u) {
        // What the adapter was at counts until it is back at 5 V.
        if (gFc.ppsReqMv > 5000u) __atomic_store_n(&gFc.pdOverrideMv, gFc.ppsReqMv, __ATOMIC_RELEASE);
        (void)dropPdVoltage("PPS is over");
        gFc.ppsReqMv = 0u;
        gFc.ppsReqMa = 0u;
        IOSleep(120); // let PD source return to 5V before re-enabling main PMIC buck
    }
    if (gFc.cpWorkNotified) pumpsAreOver();
    if (gFc.buckSuspended) {
        giveInput();
        gFc.buckSuspended = false;
        __atomic_store_n(&gFc.inputHeld, 0u, __ATOMIC_SEQ_CST);
        gFc.buckChargingEnabled = false;
        int32_t effT = 0;
        const bool tOk = readEffectiveBatTemp(&effT);
        applyBuckThermalCap(tOk, effT, opd2515_buttons_is_screen_off() == 0, true);
    }
    opd2515_battery_set_fastchg_info(0u, 0u, 0u);
    gFc.dualCp = {};
    gFc.masterAdc = {};
    gFc.slaveAdc = {};
    leaveSession();
}

// No faults when the read fails: statRead tells, and pumpStopped() counts such looks.
__attribute__((noinline))
uint32_t readCpStatusAndAdc(BbI2cBus &bus, Sc8547Adc &outAdc, bool readAdc) {
    uint32_t faults = 0u;
    gFc.statRead = bus.readBlock(kI2cAddrSc8547, kScRegConvStat, gFc.statBuf, 10u) == 0;
    if (gFc.statRead) {
        // Block read 0x06..0x0f also reads 0x07 (resets 1s WDT!)
        faults = decodeSc8547Faults(gFc.statBuf[0], gFc.statBuf[3], gFc.statBuf[7], gFc.statBuf[9]);
    }
    if (readAdc) {
        uint8_t r11 = 0u;
        if (bus.readReg8(kI2cAddrSc8547, kScRegAdcCtrl, &r11) == 0 && (r11 & 0x80u)) {
            (void)bus.writeReg8(kI2cAddrSc8547, kScRegAdcCtrl, static_cast<uint8_t>(r11 | 0x20u));
            if (bus.readBlock(kI2cAddrSc8547, kScRegAdcIbusHi, gFc.adcBuf, 10u) == 0) {
                outAdc = decodeSc8547Adc10(gFc.adcBuf);
            }
            (void)bus.writeReg8(kI2cAddrSc8547, kScRegAdcCtrl, static_cast<uint8_t>(r11 & ~0x20u));
        }
    }
    return faults;
}

// Reading the flags clears them, so whoever reads them in a SuperVOOC session looks here. True: the session ends.
__attribute__((noinline))
bool masterFault(uint32_t faults) {
    if (faults == 0u || !gFc.masterCpOn || !guards()) return false;
    traceAppendLine("MASTER FAULT=0x%x", faults);
    return true;
}

struct SvoocRun { uint8_t sessionCap, thermalCap, pumpOver; };

// Every 400 ms of a SuperVOOC session: the pumps, the battery, the limits. Not null: why the session ends.
__attribute__((noinline))
const char *svoocSlowTick(BbI2cBus &mb, SvoocRun &run, uint32_t dtMs) {
    uint8_t &sessionCap = run.sessionCap, &thermalCap = run.thermalCap;
    // Feed master WDT even between heartbeats
    if (masterFault(readCpStatusAndAdc(mb, gFc.masterAdc, gFc.masterCpOn))) return "master-fault";
    if (pumpStopped(gFc.masterLook, gFc.masterCpOn, gFc.statRead, gFc.statBuf[0])) {
        traceAppendLine("MASTER STOPPED 06=%02x read=%u", gFc.statBuf[0], gFc.statRead ? 1u : 0u);
        return "pump-stopped";
    }
    if (!batteryFit("in a session")) return "battery-data";
    if (inputSuspended()) return "input-suspended";
    const opd2515_watch::BatterySample &t = gFc.bat;
    const int32_t effTemp = t.centiC;
    const uint32_t refVbat = opd2515_watch::cellMv(t, gFc.masterAdc.vbatMv);
    if (gFc.masterCpOn) {
        traceBatTemp();
        if (directOverStep(gFc.over, 0u, 0u, t.ibatMa, kSvoocMaxIbatMa, dtMs) != kOverNone) {
            opd2515_watch::restAfterFault(gFc.rest, nowMs());
            traceAppendLine("BATTERY CURRENT %dmA", t.ibatMa);
            return "battery-current";
        }
    }
    const bool limPaused = (opd2515_battery_get_chg_limit_paused() != 0u);
    if (gFc.masterCpOn && (limPaused || effTemp > kSafeMaxTempCentiC ||
                           effTemp < kSafeMinTempCentiC || refVbat > kSafeMaxVbatMv || t.socPct >= kSafeMaxSocPct)) {
        thermalGateOnTrip(gFc.gate, effTemp);
        traceAppendLine("SAFETY TRIP temp=%d vbat=%u soc=%u lim=%u",
                        effTemp, refVbat, t.socPct, limPaused ? 1u : 0u);
        return limPaused ? "chg-limit-80" : "safety-trip";
    }
    if (gFc.masterCpOn && sessionCap > kPumpOverLevel &&
        pumpOverloaded(run.pumpOver, gFc.masterAdc.ibusMa, gFc.slaveCpOn ? gFc.slaveAdc.ibusMa : 0u)) {
        traceAppendLine("TOO MUCH THROUGH ONE PUMP: %u+%umA, %u00mA from here on", gFc.masterAdc.ibusMa,
                        gFc.slaveCpOn ? gFc.slaveAdc.ibusMa : 0u, kPumpOverLevel);
        sessionCap = kPumpOverLevel; // the curve below only lowers it
    }
    // 1. Monotonic cell curve (SOC x temp + time-limited peak tiers + duplicate-voltage steps)
    const uint8_t curveMax = svoocCurveMaxLevel(t.socPct, effTemp, refVbat);
    const uint8_t curveRow = gFc.masterCpOn
        ? svoocCurveStep(gFc.curve, refVbat, dtMs, effTemp >= 3500)
        : sessionCap;
    const uint8_t curve = (curveMax == 0u || curveRow == 0u) ? 0u
                        : (curveMax < curveRow) ? curveMax : curveRow;
    if (curve == 0u && gFc.masterCpOn) {
        if (effTemp >= 4400) thermalGateOnTrip(gFc.gate, kSafeMaxTempCentiC);
        traceAppendLine("CURVE STOP temp=%d vbat=%u soc=%u", effTemp, refVbat, t.socPct);
        return "curve-stop";
    }
    if (curve > 0u && curve < sessionCap) {
        traceAppendLine("TAPER curve %u->%u (row=%u soc=%u%% t=%d vb=%u)",
                        sessionCap, curve, gFc.curve.idx, t.socPct, effTemp, refVbat);
        sessionCap = curve;
    }
    // 2. Hysteresis thermal cap: stock cgcl shell-temp table (38..44 C) x Stage 7 thermal pressure
    {
        const int32_t shellDeci = estimateShellDeciC(effTemp);
        const uint8_t newCgcl = evalSvoocCgcl(gFc.cgcl, shellDeci);
        const uint8_t press = chargePressure();
        const uint8_t newPressCap = thermalPressureMaxLevel(press);
        const uint8_t newTherm = (newCgcl < newPressCap) ? newCgcl : newPressCap;
        if (newTherm != thermalCap) {
            traceAppendLine("THERM cap %u->%u (cgcl[%u]=%u p=%u shell=%d.%dC)",
                            thermalCap, newTherm, gFc.cgcl.idx, newCgcl, press,
                            shellDeci / 10, (shellDeci < 0 ? -shellDeci : shellDeci) % 10);
            thermalCap = newTherm;
        }
    }
    if (gFc.masterCpOn) {
        const uint32_t totIbPre = gFc.masterAdc.ibusMa + (gFc.slaveCpOn ? gFc.slaveAdc.ibusMa : 0u);
        if (ucpDue(gFc.ucpOn, totIbPre)) setUcp(mb, true);
        bool taperStuck = false;
        if (svoocFsmPollCurrWatchdog(gFc.fsm, totIbPre, &taperStuck)) {
            traceAppendLine("CURR WDOG rearm 0x7f (sent=%u tgt=%u ib=%umA fail=%u)",
                            gFc.fsm.sentCurrLevel, gFc.fsm.targetCurrLevel, totIbPre, gFc.fsm.adjustFailCnt);
        } else if (taperStuck) {
            if (effTemp >= 4100) thermalGateOnTrip(gFc.gate, kSafeMaxTempCentiC);
            traceAppendLine("TAPER STUCK abort (sent=%u tgt=%u ib=%umA)",
                            gFc.fsm.sentCurrLevel, gFc.fsm.targetCurrLevel, totIbPre);
            return "taper-stuck";
        }
        BbI2cBus sb;
        bool slaveOk = true;
        if (sb.begin(kGpioSlaveSda, kGpioSlaveScl, 1250u)) {
            const uint32_t sf = readCpStatusAndAdc(sb, gFc.slaveAdc, gFc.slaveCpOn);
            if (gFc.slaveCpOn && (sf != 0u || pumpStopped(gFc.slaveLook, true, gFc.statRead, gFc.statBuf[0]))) {
                traceAppendLine("SLAVE FAULT=0x%x -> disable slave", sf);
                slaveOk = slaveStop(sb);
            } else {
                const uint32_t totIb = gFc.masterAdc.ibusMa + (gFc.slaveCpOn ? gFc.slaveAdc.ibusMa : 0u);
                const bool wantSlave = evalSlaveCpHyst(gFc.dualCp, totIb, 1400u, 1100u, 3u);
                if (wantSlave && !gFc.slaveCpOn) {
                    sc8547SvoocHwSetting(sb, true);
                    if (pumpStart(sb, gFc.slaveId, true)) {
                        gFc.slaveCpOn = true;
                        gFc.slaveLook = {};
                        traceAppendLine("SLAVE CP ON (totIb=%umA)", totIb);
                    }
                } else if (!wantSlave && gFc.slaveCpOn) {
                    slaveOk = slaveStop(sb);
                    traceAppendLine("SLAVE CP OFF (totIb=%umA)", totIb);
                }
            }
        }
        sb.end();
        if (!slaveOk) return "slave-not-stopped";
        const uint32_t totIb = gFc.masterAdc.ibusMa + (gFc.slaveCpOn ? gFc.slaveAdc.ibusMa : 0u);
        opd2515_battery_set_fastchg_info(1u, gFc.masterAdc.vbusMv, totIb);
    }
    return nullptr;
}

__attribute__((noinline))
void runSvoocSession(uint8_t initLevel) {
    if (!enterSession(kFcModeSvooc)) return;
    SvoocRun run = {};
    const int32_t initTemp = gFc.bat.centiC;
    uint8_t &sessionCap = run.sessionCap, &thermalCap = run.thermalCap;
    sessionCap = svoocCurveMaxLevel(gFc.bat.socPct, initTemp, static_cast<uint32_t>(gFc.bat.vbatMv));
    if (sessionCap == 0u) {
        leaveSession();
        return;
    }
    svoocCurveInit(gFc.curve, sessionCap);
    gFc.cgcl.idx = 0u;
    gFc.lastLoggedP12 = -9999;
    gFc.lastLoggedP67 = -9999;
    const uint8_t initCgcl = evalSvoocCgcl(gFc.cgcl, estimateShellDeciC(initTemp));
    const uint8_t initPressCap = thermalPressureMaxLevel(chargePressure());
    thermalCap = (initCgcl < initPressCap) ? initCgcl : initPressCap;
    uint8_t effInit = (initLevel < sessionCap) ? initLevel : sessionCap;
    if (thermalCap < effInit) effInit = thermalCap;
    uint8_t lastEffTarget = effInit;
    svoocFsmInit(gFc.fsm, effInit);
    gFc.fsm.badUnanswered = guards();
    gFc.dualCp = {};
    gFc.masterAdc = {};
    gFc.slaveAdc = {};
    traceAppendLine("session start: arm=%u00mA curve=%u00mA cgcl=%u00mA eff=%u00mA soc=%u%% t=%d",
                    initLevel, sessionCap, initCgcl, effInit, gFc.bat.socPct, initTemp);

    if (!was4783SetFastChg(true)) {
        safeTeardownSession("was4783-switch-fail");
        return;
    }

    BbI2cBus mb;
    Window wIrq;
    if (!mb.begin(kGpioMasterSda, kGpioMasterScl, 1250u) || // ~400 kHz for <0.2ms TX
        !wIrq.open(kTlmmPhys + static_cast<uint64_t>(kGpioMasterIrq) * kTlmmStride, 0x1000ULL)) {
        wIrq.close(); mb.end();
        safeTeardownSession("master-bus-open-fail");
        return;
    }
    if (!sc8547StartVoocphy(mb)) {
        wIrq.close(); mb.end();
        safeTeardownSession("voocphy-init-fail");
        return;
    }
    traceAppendLine("voocphy armed (0x2b=0x81), waiting 0xa8...");

    uint64_t lastRxMs = nowMs();
    uint64_t lastSlowMs = lastRxMs;
    uint32_t txFailCnt = 0u;
    uint32_t shiftedLogCnt = 0u;
    uint32_t lastSig = 0xffffffffu;
    uint32_t repCnt = 0u;
    bool vbusOk = false;                       // the adapter was told so
    const char *exitReason = "stopped";

    while (true) {
        alive();
        const uint32_t arm = armedNow();
        if (arm == 0u) { exitReason = whyDisarmed(); break; }
        uint8_t effTarget = (arm < sessionCap) ? static_cast<uint8_t>(arm) : sessionCap;
        if (thermalCap < effTarget) effTarget = thermalCap;
        if (effTarget != lastEffTarget) {
            traceAppendLine("TARGET %u->%u (arm=%u curve=%u therm=%u)",
                            lastEffTarget, effTarget, arm, sessionCap, thermalCap);
            lastEffTarget = effTarget;
        }
        svoocFsmSetTargetCurr(gFc.fsm, effTarget);

        const uint64_t lookMs = nowMs();       // a frame that has come by now is seen below, however late this thread is
        // Poll GPIO61 active-low IRQ or VOOC_FLAG
        bool justAnsweredRx = false;
        const bool irqLow = ((mmioRd32(wIrq.va, 0x04u) & 1u) == 0u);
        if (irqLow) {
            uint8_t pair[2] = { 0u, 0u };
            if (mb.readBlock(kI2cAddrSc8547, kScRegVoocRxData, pair, 2u) == 0) {
                const uint8_t rx = pair[0];
                const uint8_t flag = pair[1];
                if (flag & kVoocFlagTxFail) {
                    const bool rearmed = svoocFsmOnTxFail(gFc.fsm);
                    txFailCnt++;
                    traceAppendLine("TX_FAIL rx=%02x fl=%02x cnt=%u rearm=%u",
                                    rx, flag, txFailCnt, rearmed ? 1u : 0u);
                    if (flag == 0x0fu || txFailCnt >= 4u) { exitReason = "tx-fail"; break; }
                }
                if ((flag & kVoocFlagRxDone) && flag != 0x0fu) {
                    lastRxMs = nowMs();
                    const opd2515_watch::BatterySample &bat = look();
                    const uint32_t totalIbus = gFc.masterAdc.ibusMa + (gFc.slaveCpOn ? gFc.slaveAdc.ibusMa : 0u);
                    const bool limPaused = (opd2515_battery_get_chg_limit_paused() != 0u);
                    const bool safeOk = opd2515_watch::judge(bat) == opd2515_watch::kFine &&
                                        (checkFastChgSafety(true, 2u, bat.centiC, opd2515_watch::cellMv(bat, gFc.masterAdc.vbatMv),
                                                            bat.socPct, 0u, limPaused, true) == kSafeOk);
                    const uint16_t rng = static_cast<uint16_t>(mach_absolute_time() ^ 0x5a3cu);
                    const SvoocStepOut step = svoocFsmOnRx(
                        gFc.fsm, rx, rng,
                        gFc.masterAdc.vbusMv, gFc.masterAdc.vsysMv,
                        bat.vbatMv, totalIbus, safeOk);
                    int txRc = 0;
                    if (step.sendTx) {
                        txRc = mb.writeReg16Pair(kI2cAddrSc8547, kScRegVoocTxHi, step.reg2c, step.reg2d);
                        if (step.writePredataSame) {
                            (void)mb.writeReg16Pair(kI2cAddrSc8547, kScRegVoocPreHi, step.reg2c, step.reg2d);
                        }
                        justAnsweredRx = true;
                    }
                    if (step.apAllowFastchg) {
                        traceAppendLine("ALLOW_FASTCHG! model=0x%02x suspBuck+cpStart+hwSet", gFc.fsm.adapterModel);
                        holdInput();
                        if (!revoked()) (void)opd2515_battery_soccp_set(kPropCpWorkStart, 1);
                        gFc.cpWorkNotified = true;
                        (void)mb.writeReg16Pair(kI2cAddrSc8547, kScRegVoocPreHi, 0x02u, 0x20u); // 0x2002 LE
                        sc8547SvoocHwSetting(mb, false);
                        BbI2cBus sb;
                        if (sb.begin(kGpioSlaveSda, kGpioSlaveScl, 2500u)) {
                            sc8547SvoocHwSetting(sb, true);
                        }
                        sb.end();
                        IOSleep(15); // let ADC settle before first cmd 0x02
                    }
                    if (step.enableMasterCp) vbusOk = true;
                    // The adapter asks for this only once, so a later frame starts the pump if the input was not off yet.
                    if (vbusOk && !gFc.masterCpOn && (step.enableMasterCp || guards())) {
                        if (inputOffNow()) {
                            traceAppendLine("VBUS_OK! master CHG_EN=1 (vbus=%u vbat=%u)",
                                            gFc.masterAdc.vbusMv, gFc.masterAdc.vbatMv);
                            gFc.masterCpOn = pumpStart(mb, gFc.masterId, false);
                        } else if (inputOffLate()) {
                            opd2515_watch::restAfterFault(gFc.rest, nowMs());
                            exitReason = "input-not-off";
                            break;
                        }
                    }
                    // Refresh status (resets 1s WDT) + ADC after TX window is satisfied
                    const uint32_t mf = readCpStatusAndAdc(mb, gFc.masterAdc, gFc.fsm.fastchgAllowedTx);
                    if (mf != 0u && gFc.masterCpOn) {
                        traceAppendLine("MASTER FAULT=0x%x", mf);
                        exitReason = "master-fault";
                        break;
                    }
                    if (step.abortSession) {
                        traceAppendLine("FSM abort rx=%02x c=%02x loc=%04x far=%04x",
                                        rx, step.cmdHandled, gFc.fsm.codeIdLocal, gFc.fsm.codeIdFar);
                        exitReason = "fsm-abort";
                        if (step.cmdHandled == 0x09u) gFc.cableBad = true;
                        break;
                    }
                    const bool shiftedRx = ((rx >> 5) != 4u && (rx >> 5) != 5u && (rx >> 5) != 3u);
                    const uint32_t sig = (static_cast<uint32_t>(rx) << 24) |
                                         (static_cast<uint32_t>(step.cmdHandled) << 16) |
                                         (static_cast<uint32_t>(step.reg2c) << 8) | step.reg2d;
                    if (sig == lastSig && txRc == 0 && step.cmdHandled != 0x01u) {
                        repCnt++;
                        if (repCnt == 1u || (repCnt % 20u) == 0u) {
                            traceAppendLine("  ...repeat rx=%02x tx=%02x%02x x%u", rx, step.reg2c, step.reg2d, repCnt);
                        }
                    } else {
                        if (repCnt > 1u) {
                            traceAppendLine("  ...repeated x%u total", repCnt);
                        }
                        lastSig = sig;
                        repCnt = 0u;
                        if (gFc.fsm.rxFrames <= 30u || (gFc.fsm.rxFrames % 10u) == 0u ||
                            step.cmdHandled != 0x01u || (shiftedRx && shiftedLogCnt < 5u) || txRc != 0) {
                            if (shiftedRx) shiftedLogCnt++;
                            traceAppendLine("rx=%02x fl=%02x c=%02x p=%u h=%u tx=%02x%02x(%d) vb=%u vs=%u ib=%u+%u",
                                            rx, flag, step.cmdHandled,
                                            static_cast<unsigned>(gFc.fsm.protoType),
                                            static_cast<unsigned>(gFc.fsm.replyHead),
                                            step.reg2c, step.reg2d, txRc,
                                            gFc.masterAdc.vbusMv, gFc.masterAdc.vbatMv,
                                            gFc.masterAdc.ibusMa, gFc.slaveCpOn ? gFc.slaveAdc.ibusMa : 0u);
                        }
                    }
                } else {
                    if (masterFault(readCpStatusAndAdc(mb, gFc.masterAdc, false))) { exitReason = "master-fault"; break; }
                }
            }
        }

        const uint64_t tNow = nowMs();
        const uint64_t idleMs = tNow - lastRxMs;
        if (!gFc.fsm.firstFrameOk && idleMs > 2500ULL) { exitReason = "no-handshake"; break; }
        if (gFc.fsm.firstFrameOk && idleMs > 3000ULL) { exitReason = "rx-timeout"; break; }
        if (gFc.masterCpOn && guards() && lookMs > lastRxMs + kSvoocSilenceMs) { exitReason = "silence"; break; }

        // Phase-lock slow-path I2C (slave CP reads/toggles) right after answering an RX frame
        // so it lands in the ~40 ms quiet window between heartbeats instead of colliding with
        // the 1.536 ms TX window. Fall back if idle >= 400 ms so WDT stays fed.
        const bool slowDue = ((tNow - lastSlowMs) >= 400ULL) &&
                             (justAnsweredRx || !gFc.fsm.firstFrameOk || idleMs >= 400ULL);
        if (slowDue) {
            const uint32_t dtMs = (tNow > lastSlowMs) ? static_cast<uint32_t>(tNow - lastSlowMs) : 400u;
            lastSlowMs = tNow;
            if (const char *why = svoocSlowTick(mb, run, dtMs)) { exitReason = why; break; }
        }

        // Steady-state heartbeat period is 44..48 ms; sleep the first 32 ms of the quiet window
        // so the CPU core can enter C4 instead of hitting a 6.67 kHz timer storm, leaving >=12 ms
        // of tight 150 us polling before the next <1.536 ms TX window.
        const uint64_t afterMs = nowMs();
        const uint64_t sinceRx = (afterMs >= lastRxMs) ? (afterMs - lastRxMs) : 0ULL;
        if (gFc.masterCpOn && gFc.fsm.rxFrames > 20u &&
            gFc.fsm.currChangeReq == 0u && gFc.fsm.adjustState == 0u &&
            (!irqLow || justAnsweredRx) && sinceRx < 28ULL) {
            IOSleep(static_cast<uint32_t>(28ULL - sinceRx));
        } else {
            IODelay(150u);
        }
    }

    // Snapshot master/slave fault status before tearing down for post-mortem diagnostics
    if (gFc.masterCpOn || gFc.slaveCpOn) {
        const uint32_t mf = readCpStatusAndAdc(mb, gFc.masterAdc, false);
        const uint8_t m06 = gFc.statBuf[0], m09 = gFc.statBuf[3], m0d = gFc.statBuf[7], m0f = gFc.statBuf[9];
        uint32_t sf = 0u;
        uint8_t s06 = 0u, s0f = 0u;
        BbI2cBus sb;
        if (sb.begin(kGpioSlaveSda, kGpioSlaveScl, 1250u)) {
            sf = readCpStatusAndAdc(sb, gFc.slaveAdc, false);
            s06 = gFc.statBuf[0]; s0f = gFc.statBuf[9];
        }
        sb.end();
        traceAppendLine("pre-td n=%u m(06=%02x 09=%02x 0d=%02x 0f=%02x f=%x) s(06=%02x 0f=%02x f=%x)",
                        gFc.fsm.rxFrames, m06, m09, m0d, m0f, mf, s06, s0f, sf);
    }

    if (gFc.fsm.firstFrameOk) {
        gFc.noHsStreak = 0u;
    } else if (strcmp(exitReason, "no-handshake") == 0 && gFc.noHsStreak < 255u) {
        gFc.noHsStreak++;
        if (gFc.noHsStreak >= kMaxNoHandshakeRetries) {
            traceAppendLine("no-handshake limit (%u) reached; pausing until unplug", gFc.noHsStreak);
        }
    }
    wIrq.close();
    mb.end();
    safeTeardownSession(exitReason);
}

// ---- USB-PD PPS Direct Charge (Dual SC8547D 2:1 CP) & Fixed PD Buck Control ----

__attribute__((noinline))
bool ppsInitMasterAndSlave(BbI2cBus &mb) {
    uint8_t id = 0u, r07 = 0u;
    if (mb.readReg8(kI2cAddrSc8547, kScRegDeviceId, &id) != 0) return false;
    if (id == kScId8547D || id == kScId8547G) gFc.masterId = id;
    if (mb.readReg8(kI2cAddrSc8547, kScRegChgCtrl, &r07) == 0) {
        (void)mb.writeReg8(kI2cAddrSc8547, kScRegChgCtrl, static_cast<uint8_t>(r07 | 0x40u));
        IOSleep(10);
    }
    sc8547PpsHwSetting(mb, false);

    BbI2cBus sb;
    if (sb.begin(kGpioSlaveSda, kGpioSlaveScl, 2500u)) {
        uint8_t sid = 0u;
        if (sb.readReg8(kI2cAddrSc8547, kScRegDeviceId, &sid) == 0 &&
            (sid == kScId8547D || sid == kScId8547G)) {
            gFc.slaveId = sid;
        }
        sc8547PpsHwSetting(sb, true);
    }
    sb.end();
    IOSleep(40); // allow SC8547D ADC first conversion
    return true;
}

// False: the slave pump was told to stop and nobody knows whether it did.
__attribute__((noinline))
bool ppsUpdateSlaveCp(uint32_t masterIbusMa) {
    BbI2cBus sb;
    bool ok = true;
    if (sb.begin(kGpioSlaveSda, kGpioSlaveScl, 2500u)) {
        const uint32_t sf = readCpStatusAndAdc(sb, gFc.slaveAdc, gFc.slaveCpOn);
        if (gFc.slaveCpOn && (sf != 0u || pumpStopped(gFc.slaveLook, true, gFc.statRead, gFc.statBuf[0]))) {
            traceAppendLine("PPS SLAVE FAULT=0x%x -> disable slave", sf);
            ok = slaveStop(sb);
        } else {
            const uint32_t totIb = masterIbusMa + (gFc.slaveCpOn ? gFc.slaveAdc.ibusMa : 0u);
            const bool wantSlave = evalSlaveCpHyst(gFc.dualCp, totIb, 1400u, 1100u, 3u);
            if (wantSlave && !gFc.slaveCpOn) {
                sc8547PpsHwSetting(sb, true);
                if (pumpStart(sb, gFc.slaveId, true)) {
                    gFc.slaveCpOn = true;
                    gFc.slaveLook = {};
                    traceAppendLine("PPS SLAVE CP ON (totIb=%umA)", totIb);
                }
            } else if (!wantSlave && gFc.slaveCpOn) {
                ok = slaveStop(sb);
                traceAppendLine("PPS SLAVE CP OFF (totIb=%umA)", totIb);
            }
        }
    }
    sb.end();
    return ok;
}

__attribute__((noinline))
void runPpsSession(uint8_t initLevel, const PdSelection &sel) {
    if (!sel.hasPps || isFastChgBlockedByUsbOrDp()) return;
    if (!enterSession(kFcModePps)) return;

    const int32_t initTemp = gFc.bat.centiC;
    const uint32_t initVbat = static_cast<uint32_t>(gFc.bat.vbatMv);
    uint8_t sessionCap = svoocCurveMaxLevel(gFc.bat.socPct, initTemp, initVbat);
    if (sessionCap == 0u || initVbat >= kPpsExitVbatMv) {
        leaveSession();
        return;
    }

    svoocCurveInit(gFc.curve, sessionCap);
    gFc.cgcl.idx = 0u;
    gFc.lastLoggedP12 = -9999;
    gFc.lastLoggedP67 = -9999;
    const uint8_t initCgcl = evalSvoocCgcl(gFc.cgcl, estimateShellDeciC(initTemp));
    const uint8_t initPressCap = thermalPressureMaxLevel(chargePressure());
    uint8_t thermalCap = (initCgcl < initPressCap) ? initCgcl : initPressCap;
    const uint32_t pdoMaxMa = (sel.ppsMaxMa < kPpsHardMaxMa) ? sel.ppsMaxMa : kPpsHardMaxMa;
    uint32_t targetMa = static_cast<uint32_t>(initLevel) * 100u;
    if (static_cast<uint32_t>(sessionCap) * 100u < targetMa) targetMa = static_cast<uint32_t>(sessionCap) * 100u;
    if (static_cast<uint32_t>(thermalCap) * 100u < targetMa) targetMa = static_cast<uint32_t>(thermalCap) * 100u;
    if (pdoMaxMa < targetMa) targetMa = pdoMaxMa;
    if (targetMa < kPpsMinTargetMa) {
        leaveSession();
        return;
    }

    gFc.dualCp = {};
    gFc.masterAdc = {};
    gFc.slaveAdc = {};
    traceAppendLine("PPS start: pdo[%u]=%u..%umV/%umA arm=%u00 curve=%u00 cgcl=%u00 tgt=%umA soc=%u%% t=%d",
                    sel.ppsIdx, sel.ppsMinMv, sel.ppsMaxMv, sel.ppsMaxMa,
                    initLevel, sessionCap, initCgcl, targetMa, gFc.bat.socPct, initTemp);

    BbI2cBus mb;
    if (!mb.begin(kGpioMasterSda, kGpioMasterScl, 2500u) || !ppsInitMasterAndSlave(mb)) {
        mb.end();
        gFc.ppsFailStreak++;
        safeTeardownSession("pps-cp-init-fail");
        return;
    }

    const uint32_t f0 = readCpStatusAndAdc(mb, gFc.masterAdc, true);
    uint32_t refVbat = (gFc.masterAdc.vbatMv >= kSafeMinVbatMv && gFc.masterAdc.vbatMv <= kSafeMaxVbatMv)
                     ? gFc.masterAdc.vbatMv : initVbat;
    if (!gFc.statRead || f0 != 0u || refVbat < kSafeMinVbatMv || refVbat >= kPpsExitVbatMv) {
        mb.end();
        gFc.ppsFailStreak++;
        traceAppendLine("PPS pre-check fail f=0x%x vbat=%u", f0, refVbat);
        safeTeardownSession("pps-precheck-fail");
        return;
    }

    // Suspend PMIC buck + notify SOCCP CP start, then pre-position PPS voltage to 2*VBAT+200mV
    holdInput();
    if (!revoked()) (void)opd2515_battery_soccp_set(kPropCpWorkStart, 1);
    gFc.cpWorkNotified = true;
    __atomic_store_n(&gFc.ppsOverrideActive, 1u, __ATOMIC_RELEASE);

    uint32_t reqMv = ppsComputePrePosMv(refVbat, sel.ppsMinMv, sel.ppsMaxMv);
    uint32_t reqMa = ppsAlignMa((targetMa + 300u > pdoMaxMa) ? pdoMaxMa : (targetMa + 300u));
    if (reqMa < 1500u) reqMa = 1500u;
    if (!sendPpsReqSync(reqMv, reqMa)) {
        mb.end();
        gFc.ppsFailStreak++;
        safeTeardownSession("pps-req-fail");
        return;
    }

    bool preReady = false;
    for (int step = 0; step < 12; ++step) {
        IOSleep(150);
        alive();
        if (armedNow() == 0u) break;
        const uint32_t mf = readCpStatusAndAdc(mb, gFc.masterAdc, true);
        if (mf != 0u) {
            traceAppendLine("PPS pre-pos fault=0x%x", mf);
            break;
        }
        if (gFc.masterAdc.vbatMv >= kSafeMinVbatMv && gFc.masterAdc.vbatMv <= kSafeMaxVbatMv) {
            refVbat = gFc.masterAdc.vbatMv;
        }
        if (ppsIsPrePosReady(gFc.masterAdc.vbusMv, refVbat)) {
            preReady = true;
            break;
        }
        if (step == 2 || step == 5 || step == 8) {
            const uint32_t adjMv = ppsAdjustPrePosMv(reqMv, gFc.masterAdc.vbusMv, refVbat,
                                                     sel.ppsMinMv, sel.ppsMaxMv);
            if (adjMv != reqMv) {
                reqMv = adjMv;
                (void)sendPpsReqSync(reqMv, reqMa);
            }
        }
    }
    if (!preReady) {
        traceAppendLine("PPS pre-pos timeout: req=%umV vbus=%umV vbat=%umV",
                        reqMv, gFc.masterAdc.vbusMv, refVbat);
        mb.end();
        if (armedNow() != 0u) gFc.ppsFailStreak++;
        safeTeardownSession("pps-prepos-timeout");
        return;
    }

    if (!inputOffWait()) {
        mb.end();
        safeTeardownSession("pps-input-not-off");
        return;
    }

    // Enable Master SC8547D 2:1 charge pump
    traceAppendLine("PPS VBUS_OK! master CHG_EN=1 (req=%umV/%umA vbus=%umV vbat=%umV)",
                    reqMv, reqMa, gFc.masterAdc.vbusMv, refVbat);
    if (!pumpStart(mb, gFc.masterId, false)) {
        mb.end();
        gFc.ppsFailStreak++;
        safeTeardownSession("pps-master-en-fail");
        return;
    }
    gFc.masterCpOn = true;

    const char *exitReason = "stopped";
    uint64_t lastTickMs = nowMs();
    uint64_t lastPpsTxMs = lastTickMs;
    uint64_t lastLogMs = lastTickMs;
    const uint64_t cpStartMs = lastTickMs;
    uint32_t lastLoggedTgt = targetMa;
    uint8_t lowIbusStreak = 0u;
    bool everCharged = false;

    while (true) {
        IOSleep(200);
        const uint64_t tNow = nowMs();
        const uint32_t dtMs = (tNow > lastTickMs) ? static_cast<uint32_t>(tNow - lastTickMs) : 200u;
        lastTickMs = tNow;

        alive();
        const uint32_t arm = armedNow();
        if (arm == 0u) { exitReason = whyDisarmed(); break; }

        const uint32_t mf = readCpStatusAndAdc(mb, gFc.masterAdc, true);
        if (mf != 0u) {
            traceAppendLine("PPS MASTER FAULT=0x%x (06=%02x 09=%02x 0d=%02x 0f=%02x)",
                            mf, gFc.statBuf[0], gFc.statBuf[3], gFc.statBuf[7], gFc.statBuf[9]);
            exitReason = "pps-master-fault";
            break;
        }
        if (pumpStopped(gFc.masterLook, true, gFc.statRead, gFc.statBuf[0])) {
            traceAppendLine("PPS master not switching (vbus=%u vbat=%u read=%u)",
                            gFc.masterAdc.vbusMv, gFc.masterAdc.vbatMv, gFc.statRead ? 1u : 0u);
            exitReason = "pps-not-switching";
            break;
        }
        if (gFc.masterAdc.vbusMv > 11200u) {
            traceAppendLine("PPS SW VBUS OVP (%umV)", gFc.masterAdc.vbusMv);
            exitReason = "pps-vbus-ovp";
            break;
        }

        if (!ppsUpdateSlaveCp(gFc.masterAdc.ibusMa)) { exitReason = "pps-slave-not-stopped"; break; }
        const uint32_t totIb = gFc.masterAdc.ibusMa + (gFc.slaveCpOn ? gFc.slaveAdc.ibusMa : 0u);
        if (totIb >= 800u) everCharged = true;
        if (ucpDue(gFc.ucpOn, totIb)) setUcp(mb, true);
        opd2515_battery_set_fastchg_info(1u, gFc.masterAdc.vbusMv, totIb);

        Opd2515BatteryTelemetry t = {};
        opd2515_battery_get_telemetry(&t);
        if (!t.up || !plugged(t)) { exitReason = "unplugged"; break; }
        if (!batteryFit("in a session")) { exitReason = "battery-data"; break; }
        if (inputSuspended()) { exitReason = "input-suspended"; break; }
        traceBatTemp();
        const opd2515_watch::BatterySample &bat = gFc.bat;
        const int32_t effTemp = bat.centiC;
        refVbat = opd2515_watch::cellMv(bat, gFc.masterAdc.vbatMv);
        const bool limPaused = (opd2515_battery_get_chg_limit_paused() != 0u);

        if (limPaused || effTemp > kSafeMaxTempCentiC ||
            effTemp < kSafeMinTempCentiC || refVbat >= kPpsExitVbatMv ||
            t.socPct >= kSafeMaxSocPct) {
            thermalGateOnTrip(gFc.gate, effTemp);
            traceAppendLine("PPS EXIT safety/handoff temp=%d vbat=%u soc=%u lim=%u",
                            effTemp, refVbat, t.socPct, limPaused ? 1u : 0u);
            exitReason = limPaused ? "chg-limit" : (refVbat >= kPpsExitVbatMv ? "cv-handoff" : "safety-trip");
            break;
        }

        // Low-current stall detection (after 3s startup grace)
        if ((tNow - cpStartMs) > 3000ULL) {
            if (totIb < 250u) {
                if (++lowIbusStreak >= 10u) {
                    exitReason = "pps-low-ibus";
                    break;
                }
            } else {
                lowIbusStreak = 0u;
            }
        }

        // Compute monotonic cell curve + CGCL shell temp + Stage 7 thermal pressure target
        const uint8_t curveMax = svoocCurveMaxLevel(t.socPct, effTemp, refVbat);
        const uint8_t curveRow = svoocCurveStep(gFc.curve, refVbat, dtMs, effTemp >= 3500);
        const uint8_t curve = (curveMax == 0u || curveRow == 0u) ? 0u
                            : (curveMax < curveRow) ? curveMax : curveRow;
        if (curve == 0u) {
            if (effTemp >= 4400) thermalGateOnTrip(gFc.gate, kSafeMaxTempCentiC);
            exitReason = "curve-handoff";
            break;
        }
        if (curve < sessionCap) {
            traceAppendLine("PPS TAPER curve %u->%u (row=%u soc=%u%% t=%d vb=%u)",
                            sessionCap, curve, gFc.curve.idx, t.socPct, effTemp, refVbat);
            sessionCap = curve;
        }
        const int32_t shellDeci = estimateShellDeciC(effTemp);
        const uint8_t newCgcl = evalSvoocCgcl(gFc.cgcl, shellDeci);
        const uint8_t press = chargePressure();
        const uint8_t newPressCap = thermalPressureMaxLevel(press);
        const uint8_t newTherm = (newCgcl < newPressCap) ? newCgcl : newPressCap;
        if (newTherm != thermalCap) {
            traceAppendLine("PPS THERM cap %u->%u (cgcl[%u]=%u p=%u shell=%d.%dC)",
                            thermalCap, newTherm, gFc.cgcl.idx, newCgcl, press,
                            shellDeci / 10, (shellDeci < 0 ? -shellDeci : shellDeci) % 10);
            thermalCap = newTherm;
        }

        uint32_t curTgt = arm * 100u;
        if (static_cast<uint32_t>(sessionCap) * 100u < curTgt) curTgt = static_cast<uint32_t>(sessionCap) * 100u;
        if (static_cast<uint32_t>(thermalCap) * 100u < curTgt) curTgt = static_cast<uint32_t>(thermalCap) * 100u;
        if (pdoMaxMa < curTgt) curTgt = pdoMaxMa;
        if (curTgt < kPpsMinTargetMa) { exitReason = "target-handoff"; break; }
        if (curTgt != lastLoggedTgt) {
            traceAppendLine("PPS TARGET %u->%umA (arm=%u curve=%u therm=%u)",
                            lastLoggedTgt, curTgt, arm, sessionCap, thermalCap);
            lastLoggedTgt = curTgt;
        }

        if (const DirectOverWhat over = directOverStep(gFc.over, totIb, curTgt, bat.ibatMa, kPpsMaxIbatMa, dtMs)) {
            opd2515_watch::restAfterFault(gFc.rest, tNow);
            traceAppendLine("PPS OVER %u: ib=%u/%umA ibat=%dmA", over, totIb, curTgt, bat.ibatMa);
            exitReason = "pps-over-current";
            break;
        }

        uint32_t newMv = reqMv, newMa = reqMa;
        ppsRegStep(reqMv, totIb, curTgt, refVbat, kPpsExitVbatMv,
                   sel.ppsMinMv, sel.ppsMaxMv, sel.ppsMaxMa, &newMv, &newMa);
        if (newMv != reqMv || newMa != reqMa || (tNow - lastPpsTxMs) >= 4000ULL) {
            if (sendPpsReqSync(newMv, newMa)) {
                reqMv = newMv;
                reqMa = newMa;
                lastPpsTxMs = tNow;
            }
        }
        if ((tNow - lastLogMs) >= 4000ULL) {
            lastLogMs = tNow;
            traceAppendLine("PPS run: req=%umV/%umA vbus=%umV vbat=%umV ib=%u+%u/%umA soc=%u%% t=%d",
                            reqMv, reqMa, gFc.masterAdc.vbusMv, refVbat,
                            gFc.masterAdc.ibusMa, gFc.slaveCpOn ? gFc.slaveAdc.ibusMa : 0u,
                            curTgt, t.socPct, effTemp);
        }
    }

    if (strcmp(exitReason, "cv-handoff") == 0 ||
        strcmp(exitReason, "curve-handoff") == 0 ||
        strcmp(exitReason, "target-handoff") == 0) {
        ppsHandoffOnExit(gFc.ppsHandoff);
    }
    if (everCharged) {
        gFc.ppsFailStreak = 0u;
    } else if (armedNow() != 0u && strcmp(exitReason, "battery-data") != 0 && strcmp(exitReason, "unplugged") != 0 &&
               strcmp(exitReason, "input-suspended") != 0 && strcmp(exitReason, "chg-limit") != 0 && gFc.ppsFailStreak < 255u) {
        gFc.ppsFailStreak++;
    }
    mb.end();
    safeTeardownSession(exitReason);
}

__attribute__((noinline))
void applyFixedPdBuck(const Opd2515BatteryTelemetry &t, bool tOk, int32_t effTemp,
                      bool screenOn, bool limPaused, uint32_t armedLevel) {
    // The battery driver ends the charging without a temperature. A raised voltage has nobody to look after it then; right after a sleep the
    // first readings take a moment.
    if (!tOk) {
        if (gFc.noTempRounds < 10u) {
            gFc.noTempRounds++;
        } else if (__atomic_load_n(&gFc.pdOverrideMv, __ATOMIC_ACQUIRE) != 0u && dropPdVoltage("no temperature")) {
            gFc.lastAppliedIclUa = -1;
        }
        return;
    }
    gFc.noTempRounds = 0u;
    const int32_t tempUse = effTemp;
    const PdBuckPlan plan = computePdBuckPlan(gFc.pdSel, tempUse, screenOn, armedLevel, limPaused,
                                              gFc.buck.wantFvMv);
    if (!plan.enableCharging) {
        if (__atomic_load_n(&gFc.pdOverrideMv, __ATOMIC_ACQUIRE) != 0u) {
            (void)dropPdVoltage(limPaused ? "charging is paused" : "too cold or too hot");
        }
        if (tempUse < 0 || tempUse >= 5300) {
            buckLimitsWant(gFc.buck, 0, plan.fvMv);
            writeBuckLimits(tempUse);
        }
        gFc.buckChargingEnabled = false;
        gFc.lastAppliedIclUa = -1;
        __atomic_store_n(&gFc.activeMode, kFcModeIdle, __ATOMIC_RELEASE);
        opd2515_battery_set_fastchg_info(0u, 0u, 0u);
        return;
    }

    if (!gFc.buckChargingEnabled) {
        int32_t osVal = 0;
        const bool okOs = fetchSoccpPropRo(kPropOutputSusp, &osVal);
        if (!okOs || osVal == 0) {
            (void)sendSoccpSetSync(kPropOutputSusp, 1, nullptr, nullptr);
        }
        gFc.buckChargingEnabled = true;
    }
    buckLimitsWant(gFc.buck, plan.fccUa, plan.fvMv);
    writeBuckLimits(tempUse);
    const uint32_t curPdMv = __atomic_load_n(&gFc.pdOverrideMv, __ATOMIC_ACQUIRE);
    const bool nearFull = pdNearFullStep(gFc.pdNearFull, t.vbatMv > 0 ? static_cast<uint32_t>(t.vbatMv) : 0u);
    uint32_t wantPdOvr = (plan.fixedPdMv > 5000u && !nearFull) ? plan.fixedPdMv : 0u;
    // Nothing is raised on the way into a sleep or in a dark wake. The input gets its limit all the same: the firmware's own is 500 mA.
    const bool mayRaise = armedNow() != 0u;
    if (!mayRaise && wantPdOvr > curPdMv) wantPdOvr = curPdMv;
    if (wantPdOvr == 0u && curPdMv != 0u) {
        (void)dropPdVoltage("the plan");
    } else if (wantPdOvr != curPdMv || (mayRaise && wantPdOvr != 0u && gFc.pdUnsure)) {
        int32_t sres = -1;
        // It counts before the answer is here: the charger may be up already, and the way down must not be forgotten.
        __atomic_store_n(&gFc.pdOverrideMv, wantPdOvr, __ATOMIC_RELEASE);
        const int rc = sendSoccpSetSync(kPropFixedPdMv, static_cast<int32_t>(wantPdOvr), &sres, nullptr);
        gFc.pdUnsure = rc != 0;
        if (rc == 0 && sres != 0) __atomic_store_n(&gFc.pdOverrideMv, curPdMv, __ATOMIC_RELEASE);
        else if (wantPdOvr != curPdMv) gFc.lastAppliedIclUa = -1; // the limit is written after the voltage
        traceAppendLine("PD fixed: %umV rc=%d res=%d (vbus=%dmV ibus=%dmA ibat=%dmA)",
                        wantPdOvr, rc, sres, t.vbusMv, t.ibusMa, t.ibatMa);
    }
    const int32_t iclUa = pdFixedIclUa(plan.iclUa, __atomic_load_n(&gFc.pdOverrideMv, __ATOMIC_ACQUIRE));
    if (t.chgSusp != 0u) {
        gFc.lastAppliedIclUa = -1; // the input is switched off; it gets its limit when it is back
    } else if (iclUa != gFc.lastAppliedIclUa) {
        int32_t sres = -1;
        const int rc = sendSoccpSetSync(kPropIclOrSusp, iclUa, &sres, nullptr);
        if (rc == 0 && sres == 0) {
            gFc.lastAppliedIclUa = iclUa;
            traceAppendLine("PD icl: %duA -> OK", iclUa);
        }
    }
    if (__atomic_load_n(&gFc.pdOverrideMv, __ATOMIC_ACQUIRE) > 5000u) {
        __atomic_store_n(&gFc.activeMode, kFcModeFixedPd, __ATOMIC_RELEASE);
        opd2515_battery_set_fastchg_info(1u, 0u, 0u);
    } else {
        __atomic_store_n(&gFc.activeMode, kFcModeIdle, __ATOMIC_RELEASE);
        opd2515_battery_set_fastchg_info(0u, 0u, 0u);
    }
}

// The input limit, once per plug and then every 30 s, since a computer offers less when it shares its power with other ports.
__attribute__((noinline))
void applyPdHostLimits() {
    if (gFc.hostIclWait != 0u) {
        --gFc.hostIclWait;
        return;
    }
    gFc.hostIclWait = 60u;
    int32_t cur = 0;
    uint32_t cnt = 0u, vmax = 0u, imax = 0u;
    if (!fetchPdosFresh(gFc.pdoBuf, &cnt, &vmax, &imax) || !fetchSoccpPropRo(kPropIclOrSusp, &cur)) return;
    if (pdHostWasReset(cur, gFc.hostIclUa)) buckLimitsUnknown(gFc.buck);
    const int32_t want = pdHostIclPlan(cur, pdHostOfferMa(gFc.pdoBuf, cnt), gFc.hostIclUa);
    if (want != 0) {
        int32_t sres = -1;
        const int rc = sendSoccpSetSync(kPropIclOrSusp, want, &sres, nullptr);
        gFc.hostIclUa = want;
        gFc.lastAppliedIclUa = -1;
        traceAppendLine("PD host icl: %d -> %duA rc=%d res=%d", cur, want, rc, sres);
    }
}

// The limit written for a computer must not stay on a weaker port. A wall charger gets its own limit.
__attribute__((noinline))
void dropPdHostLimits(bool lower) {
    gFc.hostIclWait = 0u;
    if (gFc.hostIclUa == 0) return;
    int32_t cur = 0;
    const bool readOk = lower && fetchSoccpPropRo(kPropIclOrSusp, &cur);
    const HostIclDrop drop = hostIclDrop(lower, readOk, cur);
    if (drop == kHostIclKeep) return;
    if (drop == kHostIclLower) {
        int32_t sres = -1;
        const int rc = sendSoccpSetSync(kPropIclOrSusp, static_cast<int32_t>(kHostMinMa * 1000u), &sres, nullptr);
        traceAppendLine("host icl: %d -> %uuA rc=%d res=%d", cur, kHostMinMa * 1000u, rc, sres);
        if (rc != 0 || sres != 0) return;
    }
    gFc.hostIclUa = 0;
    gFc.lastAppliedIclUa = -1;
}

__attribute__((noinline))
void resetPerPlugState() {
    gFc.cableBad = false;
    gFc.hostIclWait = 0u;
    buckLimitsUnplug(gFc.buck);
    gFc.lastAppliedIclUa = -1;
    gFc.noHsStreak = 0u;
    gFc.ppsFailStreak = 0u;
    gFc.pdProbedThisPlug = false;
    gFc.ppsHandoff = {};
    gFc.buckChargingEnabled = false;
    gFc.pdSel = {};
    gFc.pdNearFull = false;
    gFc.ppsHandoff = {};
    gFc.rest = {};
    gFc.pdUnsure = false;
    gFc.ppsReqMv = 0u;
    gFc.ppsReqMa = 0u;
    __atomic_store_n(&gFc.pdOverrideMv, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gFc.ppsOverrideActive, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gFc.activeMode, kFcModeIdle, __ATOMIC_RELEASE);
    opd2515_battery_set_fastchg_info(0u, 0u, 0u);
}

// A kernel that died in a SuperVOOC session has left D+/D- at the pump, and the switch keeps that through a restart: no data over USB and
// no recognition of a charger. A computer in the port is left alone: then this waits until the plug is pulled.
__attribute__((noinline))
void routeAtStart(bool computer) {
    if (!gFc.routeDue || computer) return;
    uint8_t st0 = 0u;
    if (opd2515_was4783_read_regs(nullptr, nullptr, nullptr, &st0, nullptr) != 0) return;
    gFc.routeDue = false;
    if (decodeWas4783Route(st0) != kWasRouteFastChg) return;
    gFc.routeDue = !was4783SetFastChg(false);
    traceAppendLine("D+/D- were left at the pump: %s", gFc.routeDue ? "STILL THERE" : "back to USB");
}

__attribute__((noinline))
int32_t busMv() {
    Opd2515BatteryTelemetry t = {};
    opd2515_battery_get_telemetry(&t);
    return t.vbusMv;
}

// And its firmware still has the input off, believes that pumps charge the battery (property 34) and may hold a PD charger at the voltage of
// the session. In this order: the pumps are over, 5 V from a PD charger, the input. Once, at the first wall charger; an input that somebody
// has switched off (`batt suspend`) stays off.
__attribute__((noinline))
void inputAtStart(uint32_t ctype, const Opd2515BatteryTelemetry &t) {
    int32_t icl = 0;
    if (!gFc.startChecks || t.chgSusp != 0u || !fetchSoccpPropRo(kPropIclOrSusp, &icl)) return;
    gFc.startChecks = false;
    if (icl != 0) return;
    traceAppendLine("the input was left off (vbus=%dmV)", t.vbusMv);
    pumpsAreOver();
    if (isPdChargerType(ctype)) {
        (void)dropPdVoltage("left there by the last kernel");
        opd2515_battery_set_fast_poll(1u);
        for (uint32_t ms = 0u; ms < kHandBackWaitMs && (ms < 300u || busMv() >= kHandBackLowMv); ms += 100u) {
            IOSleep(100);
            alive();
        }
        opd2515_battery_set_fast_poll(0u);
    }
    giveInput();
}

// What the firmware has not confirmed is asked for again. Never of a computer, which was never asked for more than 5 V.
__attribute__((noinline))
void settleDebts(bool computer) {
    if (computer) {
        gFc.inputOwed = false;
        __atomic_store_n(&gFc.pdOverrideMv, 0u, __ATOMIC_RELEASE);
        return;
    }
    if (gFc.inputOwed) giveInput();
}

void plainPoll(bool on) {
    if (gFc.plainPoll == on) return;
    gFc.plainPoll = on;
    opd2515_battery_set_fast_poll(on ? 1u : 0u);
}

// Back to 0.5 A, if more was given: another port, the switch is off, nothing is plugged in. Asked for in every round until it is confirmed or
// the firmware is found to have no more by itself, as after an unplug. An input that somebody has switched off is left alone.
__attribute__((noinline))
void plainLower(const char *why) {
    gFc.plain.on = false;
    plainPoll(false);
    if (!opd2515_charge::plainRaised(gFc.plain) || inputSuspended()) return;
    int32_t ua = 0, res = -1;
    if (fetchSoccpPropRo(kPropIclOrSusp, &ua) && ua > 0 && ua <= opd2515_charge::kPlainMa[0] * 1000) {
        opd2515_charge::plainSaid(gFc.plain, opd2515_charge::kPlainMa[0], nowMs());
        gFc.hostIclWait = 0u;
        return;
    }
    const int rc = sendSoccpSetSync(kPropIclOrSusp, opd2515_charge::kPlainMa[0] * 1000, &res, nullptr);
    traceAppendLine("plain icl: %d -> %umA: %s rc=%d res=%d", gFc.plain.haveMa, opd2515_charge::kPlainMa[0], why, rc, res);
    if (rc == 0 && res == 0) {
        opd2515_charge::plainSaid(gFc.plain, opd2515_charge::kPlainMa[0], nowMs());
        gFc.hostIclWait = 0u;
    }
}

// Every round with power. ok7, p7, ctype: what the firmware calls the charger right now.
__attribute__((noinline))
void plainRound(bool ok7, int32_t p7, uint32_t ctype, bool limPaused, const Opd2515BatteryTelemetry &t) {
    using namespace opd2515_charge;
    PlainBoost &p = gFc.plain;
    if (!switchOn(kOpdPlainBoost)) {
        plainLower("switched off");
        return;
    }
    const uint64_t now = nowMs();
    plainBack(p, now);
    if (ok7 && isPdChargerType(ctype)) {        // it gets its own limit
        if (p.on || p.haveMa != 0) gFc.lastAppliedIclUa = -1;
        p.on = false;
        p.haveMa = 0;
        plainPoll(false);
        return;
    }
    if (!ok7) {
        if (p.mute < kPlainMute && ++p.mute == kPlainMute) plainLower("no answer");
        return;
    }
    p.mute = 0u;
    if (p7 != 2 || ctype != 2u) {
        plainLower("not a plain charger");
        return;
    }
    if (t.chgSusp != 0u || gFc.inputOwed || armedNow() == 0u) {   // off, or a sleep: the limit is read again after that
        p.on = false;
        plainPoll(false);
        return;
    }
    if (!p.on || now - p.lookedAt >= kPlainLookMs) {
        int32_t ua = 0;
        if (!fetchSoccpPropRo(kPropIclOrSusp, &ua) || !plainRead(p, ua, now)) return;
    }
    const opd2515_watch::BatterySample &s = look();
    const uint64_t seen = nowMs();                           // the question above may have taken 250 ms
    const uint64_t vbusAt = s.vbusAgeMs < seen ? seen - s.vbusAgeMs : 0u;
    const int32_t was = p.haveMa, want = plainStep(p, !limPaused, s.vbusMv, vbusAt, t.vbatMv, now);
    plainPoll(plainWatches(p, !limPaused, now));
    if (want == was) return;
    int32_t res = -1;
    const int rc = sendSoccpSetSync(kPropIclOrSusp, want * 1000, &res, nullptr);
    if (rc == 0 && res == 0) {
        plainSaid(p, want, nowMs());
    } else {
        p.on = false;                                        // read it again
        if (want > was && rc == 0) plainFell(p);             // refused
        if (want > was && rc != 0) p.haveMa = want;          // without an answer it may hold, and has to be undone later
    }
    traceAppendLine("plain icl: %d -> %dmA rc=%d res=%d (vbus=%dmV ibat=%dmA)", was, want, rc, res, s.vbusMv, t.ibatMa);
}

// A session has the input now, and what it does to VBUS says nothing about the charger.
void plainPause() {
    opd2515_charge::plainBack(gFc.plain, nowMs());
    gFc.plain.on = false;
    gFc.plain.step = 0u;
    gFc.plain.raisedAt = 0u;
    plainPoll(false);
}

// SuperVOOC is not tried again on a cable that the adapter has called bad.
bool cableOk() { return !gFc.cableBad || !switchOn(kOpdBadCableHold); }

bool mayBegin() { return armedNow() != 0u && !inputSuspended() && opd2515_watch::restOver(gFc.rest, nowMs()); }

void pauseAfterSession() {
    const int steps = (gFc.gate.overTempLocked || gFc.gate.underTempLocked) ? 150 : 30;
    for (int i = 0; i < steps && __atomic_load_n(&gFc.armedLevel, __ATOMIC_ACQUIRE) != 0u && !revoked(); ++i) {
        IOSleep(100);
        alive();
    }
}

__attribute__((noinline))
void svoocWorkerRun() {
    traceAppendLine("worker started");
    // The charger may have been changed while no worker ran.
    buckLimitsUnplug(gFc.buck);
    gFc.hostIclWait = 0u;
    gFc.lastAppliedIclUa = -1;
    gFc.buckChargingEnabled = false;
    gFc.plugged = false;
    gFc.cableBad = false;
    gFc.plain.top = opd2515_charge::kPlainTop;
    gFc.plain.step = 0u;
    gFc.plain.goneAt = 0u;
    while (__atomic_load_n(&gFc.armedLevel, __ATOMIC_ACQUIRE) != 0u && !revoked()) {
        alive();
        const uint32_t arm = __atomic_load_n(&gFc.armedLevel, __ATOMIC_ACQUIRE);
        if (arm == 0u) break;

        Opd2515BatteryTelemetry t = {};
        opd2515_battery_get_telemetry(&t);
        if (t.up && plugged(t) && !isFastChgBlockedByUsbOrDp()) {
            int32_t effTemp = t.batCentiC;
            const bool tOk = readEffectiveBatTemp(&effTemp);
            const bool screenOn = (opd2515_buttons_is_screen_off() == 0);
            const uint32_t vbat = static_cast<uint32_t>(t.vbatMv > 0 ? t.vbatMv : 0);
            const bool limPaused = (opd2515_battery_get_chg_limit_paused() != 0u);
            const bool gateOk = thermalGateAllows(gFc.gate, tOk, effTemp);
            const bool curveOk = gateOk && (svoocCurveMaxLevel(t.socPct, effTemp, vbat > 0u ? vbat : 4000u) > 0u);

            int32_t p7 = 0, p8 = 0, p121 = 0;
            const bool ok7 = fetchSoccpPropRo(kPropChgType, &p7);
            const bool ok8 = fetchSoccpPropRo(kPropChgSubType, &p8);
            const uint32_t ctype = mapChargerType(ok7 ? static_cast<uint32_t>(p7) : 0u,
                                                  ok8 ? static_cast<uint32_t>(p8) : 0u);
            const bool wallOk = isConfirmedWallCharger(ok7, ctype);
            if (ok7) {
                routeAtStart(isComputerPort(ok7, ctype));
                settleDebts(isComputerPort(ok7, ctype));
            }
            if (wallOk) inputAtStart(ctype, t);
            if (ok7 && ctype != 0u && ctype != kChgTypePdSdp) dropPdHostLimits(!wallOk);
            if (ok7 && ctype != 0u) buckLimitsPort(gFc.buck, ctype);
            if (!wallOk || isPdChargerType(ctype)) plainRound(ok7, p7, ctype, limPaused, t);

            if (wallOk && isPdChargerType(ctype)) {
                const bool ok121 = fetchSoccpPropRo(kPropPdSvooc, &p121);
                if (!gFc.pdProbedThisPlug) {
                    uint32_t cnt = 0u, vmax = 0u, imax = 0u;
                    if (fetchPdosFresh(gFc.pdoBuf, &cnt, &vmax, &imax) && cnt > 0u) {
                        gFc.pdSel = selectBestPdProfile(gFc.pdoBuf, cnt);
                        gFc.pdProbedThisPlug = true;
                        traceAppendLine("PD probed: p7=%d ctype=%u pdSv=%d cnt=%u pps=%u(%u..%umV/%umA) fix=%umV/%umA",
                                        p7, ctype, ok121 ? p121 : -1, cnt,
                                        gFc.pdSel.hasPps ? 1u : 0u, gFc.pdSel.ppsMinMv,
                                        gFc.pdSel.ppsMaxMv, gFc.pdSel.ppsMaxMa,
                                        gFc.pdSel.fixedMv, gFc.pdSel.fixedMaxMa);
                    }
                }

                // 1) OPPO PD+SuperVOOC combo charger: try SuperVOOC first
                if (ok121 && p121 != 0 && gateOk && curveOk && !limPaused && cableOk() && mayBegin() &&
                    gFc.noHsStreak < kMaxNoHandshakeRetries) {
                    runSvoocSession(static_cast<uint8_t>(arm));
                    pauseAfterSession();
                    continue;
                }

                // 2) Standard USB-PD PPS Direct Charge (dual SC8547D 2:1 CP, up to 55W)
                if (gFc.pdSel.hasPps && gFc.ppsFailStreak < 2u && gateOk && curveOk && mayBegin() &&
                    !limPaused && vbat >= kSafeMinVbatMv && vbat < kPpsExitVbatMv &&
                    ppsHandoffAllows(gFc.ppsHandoff, vbat, t.socPct)) {
                    runPpsSession(static_cast<uint8_t>(arm), gFc.pdSel);
                    // After PPS exits (handoff/temp/limit/fault), immediately apply Fixed PD buck
                    opd2515_battery_get_telemetry(&t);
                    if (t.up && plugged(t) && !isFastChgBlockedByUsbOrDp()) {
                        const bool tOk2 = readEffectiveBatTemp(&effTemp);
                        applyFixedPdBuck(t, tOk2, effTemp, opd2515_buttons_is_screen_off() == 0,
                                         opd2515_battery_get_chg_limit_paused() != 0u,
                                         __atomic_load_n(&gFc.armedLevel, __ATOMIC_ACQUIRE));
                    }
                    pauseAfterSession();
                    continue;
                }

                // 3) Fixed USB-PD (9V/12V PMIC Buck, 18W+) or CV/thermal handoff
                applyFixedPdBuck(t, tOk, effTemp, screenOn, limPaused, arm);
            } else {
                // Non-PD path: SuperVOOC on DCP/wall chargers + buck thermal cap
                applyBuckThermalCap(tOk, effTemp, screenOn, false);
                if (ok7 && ctype == kChgTypePdSdp) applyPdHostLimits();
                if (wallOk && gateOk && curveOk && gFc.noHsStreak < kMaxNoHandshakeRetries && cableOk() && mayBegin()) {
                    const SafetyReject rej = checkFastChgSafety(true, ctype, effTemp, vbat, t.socPct, 0u, limPaused, true);
                    if (rej == kSafeOk) {
                        plainPause();
                        runSvoocSession(static_cast<uint8_t>(arm));
                        pauseAfterSession();
                        continue;
                    }
                } else if (wallOk && ctype == 2u && !limPaused && !gFc.buckChargingEnabled) {
                    // Standard 5V DCP fallback: ensure SOCCP output_suspend is resumed
                    int32_t osVal = 0;
                    if (fetchSoccpPropRo(kPropOutputSusp, &osVal) && osVal == 0) {
                        (void)sendSoccpSetSync(kPropOutputSusp, 1, nullptr, nullptr);
                        // Both are written in the next round, for the temperature it finds.
                        if (!gFc.buck.capped) buckLimitsWant(gFc.buck, buckNormalFccUa(effTemp), buckNormalFvMv(effTemp, 0));
                        buckLimitsUnknown(gFc.buck);
                        traceAppendLine("DCP buck resumed (outSusp=1)");
                    }
                    gFc.buckChargingEnabled = true;
                }
                if (wallOk) plainRound(ok7, p7, ctype, limPaused, t);
            }
        } else if (t.up && plugged(t)) {
            plainLower("the port is in use");
        } else if (t.up && t.onlineValid != 0u && !t.usbOnline) { // an answer, not the lack of one
            routeAtStart(false);
            if (gFc.inputOwed) giveInput();
            opd2515_charge::plainGone(gFc.plain, nowMs());
            plainLower("unplugged");
            resetPerPlugState();
        }
        IOSleep(500);
    }
    if (__atomic_load_n(&gFc.hwTouched, __ATOMIC_ACQUIRE)) {
        safeTeardownSession("worker-exit");
    }
    dropPdHostLimits(true);
    plainLower("the thread ends");
    for (int i = 0; i < 2 && opd2515_charge::plainRaised(gFc.plain); ++i) plainLower("the thread ends");
    if (buckLimitsRelease(gFc.buck)) (void)opd2515_battery_soccp_set(kPropFcc, gFc.buck.wantFccUa);
    // Nobody is there any more to change what was agreed with the charger, at 5 V either.
    bool raised = __atomic_load_n(&gFc.pdOverrideMv, __ATOMIC_ACQUIRE) != 0u ||
                        __atomic_exchange_n(&gFc.ppsOverrideActive, 0u, __ATOMIC_ACQ_REL) != 0u;
    if (raised || gFc.inputOwed) {
        int32_t p7 = 0, p8 = 0;
        const bool ok7 = fetchSoccpPropRo(kPropChgType, &p7);
        const bool ok8 = fetchSoccpPropRo(kPropChgSubType, &p8);
        if (isComputerPort(ok7, mapChargerType(ok7 ? static_cast<uint32_t>(p7) : 0u, ok8 ? static_cast<uint32_t>(p8) : 0u))) {
            settleDebts(true); // plugged in since
            raised = false;
        }
    }
    for (int i = 0; raised && i < 3 && !dropPdVoltage("the thread ends"); ++i) IOSleep(200);
    if (raised || gFc.inputOwed || gFc.lastAppliedIclUa > 0) giveInput();
    __atomic_store_n(&gFc.activeMode, kFcModeIdle, __ATOMIC_RELEASE);
    opd2515_battery_set_fastchg_info(0u, 0u, 0u);
    traceAppendLine("worker exited");
}

volatile uint32_t kNotArmed = 0u;

void svoocWorkerEntry(void *, wait_result_t) {
    gFc.worker = current_thread();
    do {
        svoocWorkerRun();
    } while (!workerLeave(&gFc.workerRunning, revoked() ? &kNotArmed : &gFc.armedLevel));
    thread_terminate(current_thread());
}

__attribute__((noinline))
void setArmedLevel(uint32_t level) {
    if (level > 0u) {
        if (level < 10u) level = 10u;
        if (level > 61u) level = 61u;
    }
    __atomic_store_n(&gFc.armedLevel, level, __ATOMIC_SEQ_CST);
    gFc.noHsStreak = 0u;
    gFc.ppsFailStreak = 0u;
    gFc.pdProbedThisPlug = false;
    gFc.ppsHandoff = {};
    gFc.rest = {};
    traceAppendLine("armedLevel=%u%s", level, revoked() ? ", nothing until a restart" : "");
    if (level > 0u && !revoked() && workerTake(&gFc.workerRunning)) {
        thread_t th = THREAD_NULL;
        if (kernel_thread_start(svoocWorkerEntry, nullptr, &th) == KERN_SUCCESS && th != THREAD_NULL) {
            thread_deallocate(th);
        } else {
            __atomic_store_n(&gFc.workerRunning, 0u, __ATOMIC_RELEASE);
        }
    }
}

// ---- Sysctl handlers (Wi-Fi SSH remote observability & control without USB serial) ----
int sysctlFastChgCtrl(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t val = static_cast<int32_t>(__atomic_load_n(&gFc.armedLevel, __ATOMIC_ACQUIRE));
    int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        setArmedLevel((val <= 0) ? 0u : static_cast<uint32_t>(val));
    }
    return err;
}

int sysctlFastChgLog(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    uint32_t n = 0u;
    if (gFc.logLock) IOSimpleLockLock(gFc.logLock);
    n = gFc.traceLen;
    if (n >= kTraceCap) n = kTraceCap - 1u;
    memcpy(gFc.traceOut, gFc.traceBuf, n);
    gFc.traceOut[n] = '\0';
    if (gFc.logLock) IOSimpleLockUnlock(gFc.logLock);
    return SYSCTL_OUT(req, gFc.traceOut, n + 1u);
}

__attribute__((noinline))
void diagAppend(uint32_t *pos, const char *fmt, ...) __printflike(2, 3);

__attribute__((noinline))
void diagAppend(uint32_t *pos, const char *fmt, ...) {
    if (!pos || *pos + 1u >= sizeof(gFc.diagBuf)) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(gFc.diagBuf + *pos, sizeof(gFc.diagBuf) - *pos, fmt, ap);
    va_end(ap);
    if (n > 0) {
        const size_t rem = sizeof(gFc.diagBuf) - 1u - *pos;
        *pos += static_cast<uint32_t>((static_cast<size_t>(n) < rem) ? static_cast<size_t>(n) : rem);
        gFc.diagBuf[*pos] = '\0';
    }
}

__attribute__((noinline))
void diagAppendWasAndCp(uint32_t *pos) {
    {
        BbI2cBus bus;
        if (bus.begin(kGpioSwSda, kGpioSwScl)) {
            uint8_t id = 0u, r04 = 0u, r05 = 0u, r06 = 0u;
            if (bus.readReg8(kI2cAddrWas4783, kWasRegDeviceId, &id) == 0) {
                (void)bus.readReg8(kI2cAddrWas4783, kWasRegSwEnable, &r04);
                (void)bus.readReg8(kI2cAddrWas4783, kWasRegSwSelect, &r05);
                (void)bus.readReg8(kI2cAddrWas4783, kWasRegSwStatus0, &r06);
                diagAppend(pos, "was4783: id=0x%02x en=0x%02x sel=0x%02x st0=0x%02x route=%s\n",
                           id, r04, r05, r06, wasRouteStr(decodeWas4783Route(r06)));
            } else {
                diagAppend(pos, "was4783: NO_ACK\n");
            }
        } else {
            diagAppend(pos, "was4783: BUS_BUSY\n");
        }
        bus.end();
    }
    struct CpBusSpec { const char *name; uint32_t sda, scl, irq; };
    static constexpr CpBusSpec kCps[2] = {
        { "master_cp", kGpioMasterSda, kGpioMasterScl, kGpioMasterIrq },
        { "slave_cp",  kGpioSlaveSda,  kGpioSlaveScl,  kGpioSlaveIrq  },
    };
    for (unsigned i = 0u; i < 2u; ++i) {
        BbI2cBus bus;
        const uint32_t irqLvl = readGpioInputLevel(kCps[i].irq);
        if (bus.begin(kCps[i].sda, kCps[i].scl)) {
            uint8_t id = 0u, r06 = 0u, r07 = 0u, r09 = 0u, r0d = 0u, r0f = 0u, r2b = 0u;
            if (bus.readReg8(kI2cAddrSc8547, kScRegDeviceId, &id) == 0) {
                (void)bus.readReg8(kI2cAddrSc8547, kScRegConvStat, &r06);
                (void)bus.readReg8(kI2cAddrSc8547, kScRegChgCtrl, &r07);
                (void)bus.readReg8(kI2cAddrSc8547, kScRegCtrl2Wdt, &r09);
                (void)bus.readReg8(kI2cAddrSc8547, kScRegPmid2Out1, &r0d);
                (void)bus.readReg8(kI2cAddrSc8547, kScRegIntFlag, &r0f);
                (void)bus.readReg8(kI2cAddrSc8547, kScRegVoocCtrl, &r2b);
                const uint32_t f = decodeSc8547Faults(r06, r09, r0d, r0f);
                diagAppend(pos, "%s: id=0x%02x en=%u sw=%u mode=%s wdt=%u vooc=0x%02x f=0x%x irq=%u\n",
                           kCps[i].name, id, (r07 >> 7) & 1u, (r06 >> 2) & 1u,
                           (r09 & 0x80u) ? "1:1" : "2:1", r09 & 7u, r2b, f, irqLvl);
            } else {
                diagAppend(pos, "%s: NO_ACK irq=%u\n", kCps[i].name, irqLvl);
            }
        } else {
            diagAppend(pos, "%s: BUS_BUSY irq=%u\n", kCps[i].name, irqLvl);
        }
        bus.end();
    }
}

__attribute__((noinline))
void buildDiagBuf() {
    uint32_t pos = 0u;
    gFc.diagBuf[0] = '\0';
    Opd2515BatteryTelemetry t = {};
    opd2515_battery_get_telemetry(&t);
    int32_t batSt = -1, rawUsbT = -1;
    uint32_t vm = 0u;
    opd2515_battery_get_raw_status(&batSt, &rawUsbT, &vm);
    int32_t oemT = 0;
    const bool hasOemT = (opd2515_battery_get_soccp_temp(&oemT) == 0);
    diagAppend(&pos, "bat: up=%u valid=%u st=%d soc=%u%% vbat=%dmV ibat=%dmA dischg=%u p12=%d(%u) p67=%d(%u) usb=%u(%dmV/%dmA rawT=%d) limP=%u vm=0x%x\n",
               t.up, t.valid, batSt, t.socPct, t.vbatMv, t.ibatMa, t.dischg,
               t.batCentiC, t.tempValid, oemT, hasOemT ? 1u : 0u,
               t.usbOnline, t.vbusMv, t.ibusMa, rawUsbT,
               opd2515_battery_get_chg_limit_paused(), vm);
    diagAppend(&pos, "fc: armed=%u mode=%u act=%u pdOvr=%umV ppsReq=%umV/%umA mCp=%u(%umV/%umA) sCp=%u(%umA) noHs=%u ppsFail=%u\n",
               __atomic_load_n(&gFc.armedLevel, __ATOMIC_ACQUIRE),
               __atomic_load_n(&gFc.activeMode, __ATOMIC_ACQUIRE),
               __atomic_load_n(&gFc.sessionActive, __ATOMIC_ACQUIRE),
               __atomic_load_n(&gFc.pdOverrideMv, __ATOMIC_ACQUIRE),
               gFc.ppsReqMv, gFc.ppsReqMa,
               gFc.masterCpOn ? 1u : 0u, gFc.masterAdc.vbusMv, gFc.masterAdc.ibusMa,
               gFc.slaveCpOn ? 1u : 0u, gFc.slaveAdc.ibusMa,
               gFc.noHsStreak, gFc.ppsFailStreak);

    diagAppend(&pos, "guard: rest=%u start=%u/%u owed=%u silent<=%ums hangs=%u revoked=%u rescue=%u guards=%u cableBad=%u plain=%d/%umA\n",
               gFc.rest.times, gFc.startChecks ? 1u : 0u, gFc.routeDue ? 1u : 0u, gFc.inputOwed ? 1u : 0u,
               gFc.quiet.most, gFc.hangs, gFc.revoked, gFc.rescue, guards() ? 1u : 0u, gFc.cableBad ? 1u : 0u,
               gFc.plain.haveMa, opd2515_charge::kPlainMa[gFc.plain.top]);

    struct PropSpec { uint32_t id; const char *name; };
    static constexpr PropSpec kProps[] = {
        { kPropIclOrSusp,    "icl" },
        { kPropChgType,      "type" },
        { kPropChgSubType,   "sub" },
        { kPropVbusCollapse, "vcoll" },
        { kPropCcOrient,     "cc" },
        { kPropTypecMode,    "tcm" },
        { kPropPpsStatus,    "ppsSt" },
        { kPropPpsVoltMv,    "ppsV" },
        { kPropPpsCurrMa,    "ppsI" },
        { kPropCpWorkStart,  "cpWrk" },
        { kPropPpsAuth,      "ppsAuth" },
        { kPropInputPresent, "inPres" },
        { kPropFcc,          "fcc" },
        { kPropOutputSusp,   "outSusp" },
        { kPropFixedPdMv,    "fixPd" },
        { kPropQcMv,         "qc" },
        { kPropFvMv,         "fv" },
        { kPropPdSvooc,      "pdSvooc" },
        { kPropPowerRole,    "pRole" },
    };
    int32_t p7 = 0, p8 = 0;
    bool ok7 = false, ok8 = false;
    diagAppend(&pos, "soccp:");
    for (unsigned i = 0u; i < sizeof(kProps) / sizeof(kProps[0]); ++i) {
        int32_t v = 0, r = -1;
        const bool ok = fetchSoccpPropRoEx(kProps[i].id, &v, &r);
        if (kProps[i].id == kPropChgType) { p7 = v; ok7 = ok; }
        if (kProps[i].id == kPropChgSubType) { p8 = v; ok8 = ok; }
        if (ok) diagAppend(&pos, " %s(%u)=%d", kProps[i].name, kProps[i].id, v);
        else    diagAppend(&pos, " %s(%u)=ERR(%d)", kProps[i].name, kProps[i].id, r);
        if ((i % 6u) == 5u && i + 1u < sizeof(kProps) / sizeof(kProps[0])) diagAppend(&pos, "\n      ");
    }
    const uint32_t mapped = mapChargerType(ok7 ? static_cast<uint32_t>(p7) : 0u,
                                           ok8 ? static_cast<uint32_t>(p8) : 0u);
    diagAppend(&pos, "\nmappedType=%u wall=%u host=%u\n",
               mapped, isConfirmedWallCharger(ok7, mapped) ? 1u : 0u,
               isUsbDataHostType(mapped) ? 1u : 0u);

    uint32_t cnt = 0u, vmax = 0u, imax = 0u;
    if (fetchPdosFresh(gFc.pdoBuf, &cnt, &vmax, &imax)) {
        diagAppend(&pos, "pdo: cnt=%u vmax=%u imax=%u\n", cnt, vmax, imax);
        for (uint32_t i = 0u; i < kPpsMaxPdos; ++i) {
            if (gFc.pdoBuf[i] == 0u) continue;
            const PdoInfo p = decodePdo(gFc.pdoBuf[i]);
            diagAppend(&pos, "  PDO[%u]=0x%08x %s %u..%umV max=%umA\n",
                       i, p.raw, (p.type == 0u) ? "FIXED" : (p.type == 3u) ? "PPS" : "OTHER",
                       p.minMv, p.maxMv, p.maxMa);
        }
    } else {
        diagAppend(&pos, "pdo: TIMEOUT_OR_ERR\n");
    }
    if (busTake(gFc.busUser, kBusConsole)) {
        diagAppendWasAndCp(&pos);
        busGive(gFc.busUser, kBusConsole);
    }
}

int sysctlFastChgDiag(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    if (req->oldptr == USER_ADDR_NULL) {
        return SYSCTL_OUT(req, nullptr, sizeof(gFc.diagBuf));
    }
    if (gFc.lock) IOLockLock(gFc.lock);
    buildDiagBuf();
    const size_t len = strlen(gFc.diagBuf) + 1u;
    const int err = SYSCTL_OUT(req, gFc.diagBuf, len);
    if (gFc.lock) IOLockUnlock(gFc.lock);
    return err;
}

// ---- Phase C0-S1 Read-Only Probes & Phase C1 Fixed PD ----
__attribute__((noinline))
void probeSc8547Ro(const char *tag, uint32_t sda, uint32_t scl, uint32_t irqGpio, uint8_t *outId) {
    BbI2cBus bus;
    const uint32_t irqLvl = readGpioInputLevel(irqGpio);
    if (!bus.begin(sda, scl)) {
        sm8845_usbcon_printf("[chg] %s (GPIO %u/%u @0x%02x): bus NOT idle (irqG%u=%u)\r\n",
                             tag, sda, scl, kI2cAddrSc8547, irqGpio, irqLvl);
        bus.end();
        return;
    }
    uint8_t id = 0u, r00 = 0u, r04 = 0u, r05 = 0u, r06 = 0u, r07 = 0u, r09 = 0u, r0d = 0u, r0f = 0u, r11 = 0u, r2b = 0u;
    if (bus.readReg8(kI2cAddrSc8547, kScRegDeviceId, &id) != 0) {
        sm8845_usbcon_printf("[chg] %s (GPIO %u/%u @0x%02x): NO ACK (irqG%u=%u)\r\n",
                             tag, sda, scl, kI2cAddrSc8547, irqGpio, irqLvl);
        bus.end();
        return;
    }
    if (outId && (id == kScId8547D || id == kScId8547G)) *outId = id;
    (void)bus.readReg8(kI2cAddrSc8547, kScRegVbatOvp, &r00);
    (void)bus.readReg8(kI2cAddrSc8547, kScRegVbusOvp, &r04);
    (void)bus.readReg8(kI2cAddrSc8547, kScRegIbusOcp, &r05);
    (void)bus.readReg8(kI2cAddrSc8547, kScRegConvStat, &r06);
    (void)bus.readReg8(kI2cAddrSc8547, kScRegChgCtrl, &r07);
    (void)bus.readReg8(kI2cAddrSc8547, kScRegCtrl2Wdt, &r09);
    (void)bus.readReg8(kI2cAddrSc8547, kScRegPmid2Out1, &r0d);
    (void)bus.readReg8(kI2cAddrSc8547, kScRegIntFlag, &r0f);
    (void)bus.readReg8(kI2cAddrSc8547, kScRegAdcCtrl, &r11);
    (void)bus.readReg8(kI2cAddrSc8547, kScRegVoocCtrl, &r2b);
    bus.end();

    const uint32_t faults = decodeSc8547Faults(r06, r09, r0d, r0f);
    const char *chipName = (id == kScId8547D) ? "SC8547D" : (id == kScId8547G) ? "SC8547G" : "UNKNOWN";
    sm8845_usbcon_printf(
        "[chg] %s: id=0x%02x(%s) chgEn=%u sw=%u mode=%s wdt=%u adcEn=%u voocCtrl=0x%02x irqG%u=%u\r\n"
        "[chg]   prot: vbatOvp=0x%02x vbusOvp=0x%02x ibusOcp=0x%02x | stat(06=%02x 09=%02x 0d=%02x 0f=%02x) faults=0x%x\r\n",
        tag, id, chipName, (r07 >> 7) & 1u, (r06 >> 2) & 1u,
        (r09 & 0x80u) ? "1:1" : "2:1", r09 & 7u, (r11 >> 7) & 1u, r2b, irqGpio, irqLvl,
        r00, r04, r05, r06, r09, r0d, r0f, faults);
}

__attribute__((noinline))
void probeWas4783Ro() {
    BbI2cBus bus;
    if (!bus.begin(kGpioSwSda, kGpioSwScl)) {
        sm8845_usbcon_printf("[chg] was4783 (GPIO 52/53 @0x42): bus NOT idle\r\n");
        bus.end();
        return;
    }
    uint8_t id = 0u, r04 = 0u, r05 = 0u, r06 = 0u;
    if (bus.readReg8(kI2cAddrWas4783, kWasRegDeviceId, &id) != 0) {
        sm8845_usbcon_printf("[chg] was4783 (GPIO 52/53 @0x42): NO ACK\r\n");
        bus.end();
        return;
    }
    (void)bus.readReg8(kI2cAddrWas4783, kWasRegSwEnable, &r04);
    (void)bus.readReg8(kI2cAddrWas4783, kWasRegSwSelect, &r05);
    (void)bus.readReg8(kI2cAddrWas4783, kWasRegSwStatus0, &r06);
    bus.end();
    sm8845_usbcon_printf("[chg] was4783: id=0x%02x(%s) en(04)=0x%02x sel(05)=0x%02x st0(06)=0x%02x route=%s\r\n",
                         id, (id == kWasIdWas4783) ? "WAS4783" : "OTHER",
                         r04, r05, r06, wasRouteStr(decodeWas4783Route(r06)));
}

__attribute__((noinline))
void readSc8547AdcSafe(const char *tag, uint32_t sda, uint32_t scl) {
    BbI2cBus bus;
    if (!bus.begin(sda, scl)) { sm8845_usbcon_printf("[chg] %s adc: bus NOT idle\r\n", tag); bus.end(); return; }
    uint8_t orig11 = 0u;
    if (bus.readReg8(kI2cAddrSc8547, kScRegAdcCtrl, &orig11) != 0) {
        sm8845_usbcon_printf("[chg] %s adc: NO ACK\r\n", tag); bus.end(); return;
    }
    if ((orig11 & 0x80u) == 0u) {
        (void)bus.writeReg8(kI2cAddrSc8547, kScRegAdcCtrl, static_cast<uint8_t>(orig11 | 0x80u));
        IOSleep(40);
    }
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegAdcCtrl, static_cast<uint8_t>(orig11 | 0xa0u));
    const int rc = bus.readBlock(kI2cAddrSc8547, kScRegAdcIbusHi, gFc.adcBuf, 10u);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegAdcCtrl, orig11);
    bus.end();
    if (rc != 0) { sm8845_usbcon_printf("[chg] %s adc: readBlock failed\r\n", tag); return; }
    const Sc8547Adc a = decodeSc8547Adc10(gFc.adcBuf);
    sm8845_usbcon_printf("[chg] %s adc (orig11=0x%02x): vbus=%umV ibus=%umA vac=%umV vsys=%umV vbat=%umV\r\n",
                         tag, orig11, a.vbusMv, a.ibusMa, a.vacMv, a.vsysMv, a.vbatMv);
}

__attribute__((noinline))
void dumpSc8547RegsRo(const char *tag, uint32_t sda, uint32_t scl, uint32_t count) {
    if (count > sizeof(gFc.dumpBuf)) count = sizeof(gFc.dumpBuf);
    BbI2cBus bus;
    if (!bus.begin(sda, scl)) { sm8845_usbcon_printf("[chg] %s dump: bus NOT idle\r\n", tag); bus.end(); return; }
    const int rc = bus.readBlock(kI2cAddrSc8547, 0x00u, gFc.dumpBuf, count);
    bus.end();
    if (rc != 0) { sm8845_usbcon_printf("[chg] %s dump: readBlock failed\r\n", tag); return; }
    sm8845_usbcon_printf("[chg] %s regs 0x00..0x%02x:\r\n", tag, count - 1u);
    for (uint32_t i = 0u; i < count; i += 16u) {
        sm8845_usbcon_printf("[chg]   %02x:", i);
        for (uint32_t j = 0u; j < 16u && (i + j) < count; ++j) {
            sm8845_usbcon_printf(" %02x", gFc.dumpBuf[i + j]);
        }
        sm8845_usbcon_printf("\r\n");
    }
}

__attribute__((noinline))
void querySoccpSummaryRo() {
    Opd2515BatteryTelemetry t = {};
    opd2515_battery_get_telemetry(&t);
    sm8845_usbcon_printf("[chg] soccp: up=%u valid=%u tValid=%u soc=%u%% vbat=%dmV ibat=%dmA temp=%d.%02dC usb=%u(%dmV/%dmA) pdOvr=%umV armed=%u act=%u\r\n",
                         t.up, t.valid, t.tempValid, t.socPct, t.vbatMv, t.ibatMa,
                         t.batCentiC / 100, (t.batCentiC < 0 ? -t.batCentiC : t.batCentiC) % 100,
                         t.usbOnline, t.vbusMv, t.ibusMa,
                         __atomic_load_n(&gFc.pdOverrideMv, __ATOMIC_ACQUIRE),
                         __atomic_load_n(&gFc.armedLevel, __ATOMIC_ACQUIRE),
                         __atomic_load_n(&gFc.sessionActive, __ATOMIC_ACQUIRE));
    sm8845_usbcon_printf("[chg] therm: cgcl=%u gate(hi=%u lo=%u) buckCap=%u(fv=%d fcc=%d) press=%u scr=%u\r\n",
                         gFc.cgcl.idx, gFc.gate.overTempLocked ? 1u : 0u, gFc.gate.underTempLocked ? 1u : 0u,
                         gFc.buck.capped ? 1u : 0u, gFc.buck.fvMv, gFc.buck.fccUa,
                         opd2515_thermal_get_pressure(), (opd2515_buttons_is_screen_off() == 0) ? 1u : 0u);
    int32_t icl = 0, p7 = 0, p8 = 0, pres = 0, pdsv = 0, cc = 0, tcm = 0;
    const bool okIcl  = fetchSoccpPropRo(kPropIclOrSusp, &icl);
    const bool ok7    = fetchSoccpPropRo(kPropChgType, &p7);
    const bool ok8    = fetchSoccpPropRo(kPropChgSubType, &p8);
    const bool okPres = fetchSoccpPropRo(kPropInputPresent, &pres);
    const bool okPdsv = fetchSoccpPropRo(kPropPdSvooc, &pdsv);
    const bool okCc   = fetchSoccpPropRo(kPropCcOrient, &cc);
    const bool okTcm  = fetchSoccpPropRo(kPropTypecMode, &tcm);
    const uint32_t mapped = mapChargerType(ok7 ? static_cast<uint32_t>(p7) : 0u,
                                           ok8 ? static_cast<uint32_t>(p8) : 0u);
    sm8845_usbcon_printf("[chg] soccp_ro: icl=%duA(%u) p7=%d p8=%d mappedType=%u(host=%u) present=%d(%u) pd_svooc=%d(%u) cc=%d(%u) mode=%d(%u)\r\n",
                         icl, okIcl ? 1u : 0u, p7, p8, mapped, isUsbDataHostType(mapped) ? 1u : 0u,
                         pres, okPres ? 1u : 0u, pdsv, okPdsv ? 1u : 0u, cc, okCc ? 1u : 0u, tcm, okTcm ? 1u : 0u);
}

__attribute__((noinline))
void queryPdoRo() {
    const int rc = opd2515_battery_req_pdo_ro();
    sm8845_usbcon_printf("[chg] pdo: req 0x10004 send_rc=%d\r\n", rc);
    if (rc != 0) return;
    IOSleep(200);
    uint32_t cnt = 0u, vmax = 0u, imax = 0u;
    if (opd2515_battery_get_pdo_cache(gFc.pdoBuf, &cnt, &vmax, &imax) != 0) {
        sm8845_usbcon_printf("[chg] pdo: no cached response yet\r\n");
        return;
    }
    sm8845_usbcon_printf("[chg] pdo: cnt=%u vmax=%u imax=%u\r\n", cnt, vmax, imax);
    for (uint32_t i = 0u; i < kPpsMaxPdos; ++i) {
        if (gFc.pdoBuf[i] == 0u) continue;
        const PdoInfo p = decodePdo(gFc.pdoBuf[i]);
        sm8845_usbcon_printf("[chg]   PDO[%u]=0x%08x type=%u(%s) %u..%umV max=%umA\r\n",
                             i, p.raw, p.type,
                             (p.type == 0u) ? "FIXED" : (p.type == 3u) ? "PPS" : "OTHER",
                             p.minMv, p.maxMv, p.maxMa);
    }
}

__attribute__((noinline))
void setFixedPdSafe(uint32_t mv) {
    if (!isValidFixedPdMv(mv)) {
        sm8845_usbcon_printf("[chg] pd: REFUSED invalid voltage %umV (allowed: 5000|9000|12000)\r\n", mv);
        return;
    }
    Opd2515BatteryTelemetry t = {};
    opd2515_battery_get_telemetry(&t);
    if (!t.up || !t.usbOnline) {
        sm8845_usbcon_printf("[chg] pd: REFUSED soccp_up=%u usbOnline=%u\r\n", t.up, t.usbOnline);
        return;
    }
    int32_t p7 = 0, p8 = 0;
    const bool ok7 = fetchSoccpPropRo(kPropChgType, &p7);
    const bool ok8 = fetchSoccpPropRo(kPropChgSubType, &p8);
    const uint32_t ctype = mapChargerType(ok7 ? static_cast<uint32_t>(p7) : 0u,
                                          ok8 ? static_cast<uint32_t>(p8) : 0u);
    if (isFastChgBlockedByUsbOrDp()) {
        sm8845_usbcon_printf("[chg] pd: REFUSED while USB host/own-bus/UFP/DP active\r\n");
        return;
    }
    if (mv > 5000u && !isConfirmedWallCharger(ok7, ctype)) {
        sm8845_usbcon_printf("[chg] pd: REFUSED >5V on USB data host (ok7=%u type=%u)\r\n",
                             ok7 ? 1u : 0u, ctype);
        return;
    }
    if (mv > 5000u) __atomic_store_n(&gFc.pdOverrideMv, mv, __ATOMIC_RELEASE);
    int32_t res = -1;
    const int rc = sendSoccpSetSync(kPropFixedPdMv, static_cast<int32_t>(mv), &res, nullptr);
    if (rc == 0 && res == 0 && mv == 5000u) __atomic_store_n(&gFc.pdOverrideMv, 0u, __ATOMIC_RELEASE);
    sm8845_usbcon_printf("[chg] pd: SET prop=0x47 val=%umV rc=%d res=%d (ctype=%u)\r\n", mv, rc, res, ctype);
}

__attribute__((noinline))
void dumpTraceLog() {
    if (gFc.logLock) IOSimpleLockLock(gFc.logLock);
    const uint32_t n = gFc.traceLen;
    memcpy(gFc.traceOut, gFc.traceBuf, n);
    gFc.traceOut[n] = '\0';
    if (gFc.logLock) IOSimpleLockUnlock(gFc.logLock);
    sm8845_usbcon_printf("\r\n[chg] === FastChg Trace (%u B) ===\r\n", n);
    // Print line-by-line to stay well below sm8845_usbcon_printf's single-call buffer (~512 B)
    uint32_t pos = 0u;
    while (pos < n) {
        uint32_t end = pos;
        while (end < n && gFc.traceOut[end] != '\n' && (end - pos) < 160u) end++;
        const char saved = gFc.traceOut[end];
        gFc.traceOut[end] = '\0';
        sm8845_usbcon_printf("%s\r\n", gFc.traceOut + pos);
        gFc.traceOut[end] = saved;
        pos = (saved == '\n') ? (end + 1u) : end;
    }
    sm8845_usbcon_printf("[chg] === End ===\r\n");
}

void fastChgResetHook(void) {
    opd2515_fastchg_emergency_restore();
}

} // namespace

extern "C" void opd2515_fastchg_get_hwmon(uint32_t *outArmed, uint8_t *outActive,
                                          uint8_t *outMasterOn, uint8_t *outSlaveOn,
                                          int32_t *outVbusMv, int32_t *outIbusMa) {
    const uint32_t mode = __atomic_load_n(&gFc.activeMode, __ATOMIC_ACQUIRE);
    if (outArmed) *outArmed = __atomic_load_n(&gFc.armedLevel, __ATOMIC_ACQUIRE);
    if (outActive) *outActive = static_cast<uint8_t>(mode);
    if (outMasterOn) *outMasterOn = gFc.masterCpOn ? 1u : 0u;
    if (outSlaveOn) *outSlaveOn = gFc.slaveCpOn ? 1u : 0u;
    if (mode == kFcModeSvooc || mode == kFcModePps) {
        if (outVbusMv) *outVbusMv = static_cast<int32_t>(gFc.masterAdc.vbusMv);
        if (outIbusMa) *outIbusMa = static_cast<int32_t>(gFc.masterAdc.ibusMa + (gFc.slaveCpOn ? gFc.slaveAdc.ibusMa : 0u));
    } else {
        if (outVbusMv) *outVbusMv = 0;
        if (outIbusMa) *outIbusMa = 0;
    }
}

extern "C" void opd2515_fastchg_init(void) {
    if (gFc.inited) return;
    gFc.inited = true;
    gFc.lock = IOLockAlloc();
    gFc.soccpLock = IOLockAlloc();
    gFc.wasLock = IOLockAlloc();
    gFc.logLock = IOSimpleLockAlloc();
    if (!gFc.resetHooked) {
        sm8845_usbcon_register_reset_hook(fastChgResetHook);
        gFc.resetHooked = true;
    }
    if (!gFc.sysctlRegistered) {
        memset(&gFc.oidCtrl, 0, sizeof(gFc.oidCtrl));
        gFc.oidCtrl.oid_parent  = &sysctl__kern_children;
        gFc.oidCtrl.oid_number  = OID_AUTO;
        gFc.oidCtrl.oid_kind    = static_cast<int>(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gFc.oidCtrl.oid_name    = "opd2515_fastchg";
        gFc.oidCtrl.oid_handler = sysctlFastChgCtrl;
        gFc.oidCtrl.oid_fmt     = "I";
        gFc.oidCtrl.oid_descr   = "OPD2515 SuperVOOC/PD max current (0=OFF, 10..61 x100mA)";
        gFc.oidCtrl.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&gFc.oidCtrl);

        memset(&gFc.oidLog, 0, sizeof(gFc.oidLog));
        gFc.oidLog.oid_parent  = &sysctl__kern_children;
        gFc.oidLog.oid_number  = OID_AUTO;
        gFc.oidLog.oid_kind    = static_cast<int>(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gFc.oidLog.oid_name    = "opd2515_fastchg_log";
        gFc.oidLog.oid_handler = sysctlFastChgLog;
        gFc.oidLog.oid_fmt     = "A";
        gFc.oidLog.oid_descr   = "OPD2515 SuperVOOC/PD trace ring buffer";
        gFc.oidLog.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&gFc.oidLog);

        memset(&gFc.oidDiag, 0, sizeof(gFc.oidDiag));
        gFc.oidDiag.oid_parent  = &sysctl__kern_children;
        gFc.oidDiag.oid_number  = OID_AUTO;
        gFc.oidDiag.oid_kind    = static_cast<int>(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gFc.oidDiag.oid_name    = "opd2515_fastchg_diag";
        gFc.oidDiag.oid_handler = sysctlFastChgDiag;
        gFc.oidDiag.oid_fmt     = "A";
        gFc.oidDiag.oid_descr   = "OPD2515 FastChg read-only SOCCP/PDO/CP diagnostics";
        gFc.oidDiag.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&gFc.oidDiag);
        gFc.sysctlRegistered = true;
    }
    uint32_t bootLvl = 0u;
    if (PE_parse_boot_argn("opd-fastchg", &bootLvl, sizeof(bootLvl)) && bootLvl > 0u) {
        setArmedLevel(bootLvl);
    }
}

extern "C" int opd2515_fastchg_sleep(int on) {
    __atomic_store_n(&gFc.asleep, on != 0 ? 1u : 0u, __ATOMIC_SEQ_CST);
    if (on == 0) return 0;
    const auto busy = [] { return __atomic_load_n(&gFc.sessionActive, __ATOMIC_SEQ_CST) != 0u && !revoked(); };
    for (unsigned i = 0u; i < 250u && busy(); ++i) IOSleep(20);
    return busy() ? -1 : 0;
}

extern "C" uint32_t opd2515_fastchg_watch(void) {
    if (!quietTooLong(gFc.quiet, __atomic_load_n(&gFc.inputHeld, __ATOMIC_ACQUIRE) != 0u && !revoked(),
                      __atomic_load_n(&gFc.beat, __ATOMIC_ACQUIRE), nowMs())) return 0u;
    const bool act = __atomic_load_n(&gFc.rescue, __ATOMIC_ACQUIRE) != 0u;
    if (gFc.hangs++ == 0u || act) traceAppendLine("THE CHARGING THREAD HANGS%s", act ? ": the charger is taken back" : "");
    if (!act) return 0u;
    __atomic_store_n(&gFc.revoked, 1u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gFc.activeMode, kFcModeIdle, __ATOMIC_RELEASE);
    return __atomic_load_n(&gFc.pdOverrideMv, __ATOMIC_ACQUIRE) != 0u || __atomic_load_n(&gFc.ppsOverrideActive, __ATOMIC_ACQUIRE) != 0u ? 2u : 1u;
}
extern "C" uint32_t opd2515_fastchg_rescue_get(void) { return __atomic_load_n(&gFc.rescue, __ATOMIC_ACQUIRE); }
extern "C" void opd2515_fastchg_rescue_set(uint32_t on) { __atomic_store_n(&gFc.rescue, on, __ATOMIC_RELEASE); }

extern "C" uint32_t opd2515_fastchg_switch_get(uint32_t which) {
    return which < kOpdChargeSwitches ? __atomic_load_n(&gFc.sw[which], __ATOMIC_ACQUIRE) : 0u;
}
extern "C" void opd2515_fastchg_switch_set(uint32_t which, uint32_t on) {
    if (which >= kOpdChargeSwitches) return;
    __atomic_store_n(&gFc.sw[which], on != 0u ? 1u : 0u, __ATOMIC_RELEASE);
}

extern "C" void opd2515_fastchg_emergency_restore(void) {
    // Panic/reset-safe (lockless): stop worker, disable both CPs FIRST, then drop PD->5V,
    // restore WAS4783 to USB, clear cpWorkStart, and resume main buck.
    __atomic_store_n(&gFc.armedLevel, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gFc.activeMode, kFcModeIdle, __ATOMIC_RELEASE);
    const uint32_t hadHw  = __atomic_exchange_n(&gFc.hwTouched, 0u, __ATOMIC_ACQ_REL);
    const uint32_t hadPd  = __atomic_exchange_n(&gFc.pdOverrideMv, 0u, __ATOMIC_ACQ_REL);
    const uint32_t hadPps = __atomic_exchange_n(&gFc.ppsOverrideActive, 0u, __ATOMIC_ACQ_REL);
    if (hadHw != 0u) {
        BbI2cBus bus;
        if (bus.begin(kGpioSlaveSda, kGpioSlaveScl, 2500u)) {
            (void)bus.writeReg8(kI2cAddrSc8547, kScRegChgCtrl, 0x01u);
        }
        bus.end();
        if (bus.begin(kGpioMasterSda, kGpioMasterScl, 2500u)) {
            (void)bus.writeReg8(kI2cAddrSc8547, kScRegChgCtrl, 0x00u);
            (void)bus.writeReg8(kI2cAddrSc8547, kScRegVoocCtrl, 0x00u);
        }
        bus.end();
        if (bus.begin(kGpioSwSda, kGpioSwScl, 2500u)) {
            uint8_t c04 = kWasEnDefault, c05 = kWasSelUsb, n04 = kWasEnDefault, n05 = kWasSelUsb;
            if (bus.readReg8(kI2cAddrWas4783, kWasRegSwEnable, &c04) == 0 &&
                bus.readReg8(kI2cAddrWas4783, kWasRegSwSelect, &c05) == 0) {
                opd2515_dp::planWas4783FastChg(c04, c05, false, &n04, &n05);
            }
            (void)bus.writeReg8(kI2cAddrWas4783, kWasRegSwSelect, n05);
            (void)bus.writeReg8(kI2cAddrWas4783, kWasRegSwEnable, n04);
        }
        bus.end();
    }
    if (hadPd != 0u || hadPps != 0u) {
        (void)opd2515_battery_soccp_set(kPropFixedPdMv, 5000);
    }
    if (gFc.buck.wantFccUa == 0) (void)opd2515_battery_soccp_set(kPropFcc, buckNormalFccUa(0));
    if (hadHw != 0u || hadPps != 0u) {
        (void)opd2515_battery_soccp_set(kPropCpWorkStart, 0);
        (void)opd2515_battery_soccp_set(kPropIclOrSusp, -1);
    }
}

extern "C" __attribute__((noinline))
int opd2515_was4783_read_regs(uint8_t *r00, uint8_t *r04, uint8_t *r05,
                              uint8_t *r06, uint8_t *r07) {
    opd2515_fastchg_init();
    if (gFc.wasLock) IOLockLock(gFc.wasLock);
    BbI2cBus bus;
    int rc = -1;
    if (bus.begin(kGpioSwSda, kGpioSwScl, 2500u)) {
        uint8_t v00 = 0, v04 = 0, v05 = 0, v06 = 0, v07 = 0;
        rc = bus.readReg8(kI2cAddrWas4783, 0x00u, &v00) |
             bus.readReg8(kI2cAddrWas4783, kWasRegSwEnable, &v04) |
             bus.readReg8(kI2cAddrWas4783, kWasRegSwSelect, &v05) |
             bus.readReg8(kI2cAddrWas4783, kWasRegSwStatus0, &v06) |
             bus.readReg8(kI2cAddrWas4783, 0x07u, &v07);
        if (r00) *r00 = v00;
        if (r04) *r04 = v04;
        if (r05) *r05 = v05;
        if (r06) *r06 = v06;
        if (r07) *r07 = v07;
    }
    bus.end();
    if (gFc.wasLock) IOLockUnlock(gFc.wasLock);
    return rc;
}

extern "C" __attribute__((noinline))
int opd2515_was4783_set_dp_aux(int enable, int reverseOrient, uint8_t *outSt1) {
    opd2515_fastchg_init();
    if (gFc.wasLock) IOLockLock(gFc.wasLock);
    BbI2cBus bus;
    int rc = -1;
    uint8_t st1 = 0u;
    if (bus.begin(kGpioSwSda, kGpioSwScl, 2500u)) {
        uint8_t c04 = 0u, c05 = 0u;
        if (bus.readReg8(kI2cAddrWas4783, kWasRegSwEnable, &c04) == 0 &&
            bus.readReg8(kI2cAddrWas4783, kWasRegSwSelect, &c05) == 0) {
            const opd2515_dp::Was4783Plan plan =
                opd2515_dp::planWas4783DpAux(c04, c05, enable != 0, reverseOrient != 0);
            rc = 0;
            if (plan.changed) {
                // Break-before-make ONLY on SBU bits [6:5] — NEVER drops USB 2.0 D+/D- bits [4:3]!
                rc |= bus.writeReg8(kI2cAddrWas4783, kWasRegSwEnable, plan.breakEn);
                rc |= bus.writeReg8(kI2cAddrWas4783, kWasRegSwSelect, plan.targetSel);
                IODelay(55);
                rc |= bus.writeReg8(kI2cAddrWas4783, kWasRegSwEnable, plan.targetEn);
                IOSleep(2);
            }
            if (rc == 0) {
                rc = bus.readReg8(kI2cAddrWas4783, 0x07u, &st1);
                if (rc == 0 && enable != 0 && !opd2515_dp::isWas4783AuxStatusValid(st1)) {
                    rc = -5; // -EIO: SBU switch did not close onto AUX1/2
                }
            }
        }
    }
    bus.end();
    if (gFc.wasLock) IOLockUnlock(gFc.wasLock);
    if (outSt1) *outSt1 = st1;
    return rc;
}

extern "C" __attribute__((noinline))
void opd2515_fastchg_log_charge_end(uint32_t stop, int32_t loweredMv, int32_t fvMv, int32_t vbatMv, int32_t ibatMa,
                                    int32_t inputMa, int32_t inputLimitMa, int32_t centiC, uint32_t socPct, uint32_t asleep) {
    traceAppendLine("charge end: %s fv=%d (-%d) vbat=%d ibat=%d in=%d/%d t=%d soc=%u sleep=%u",
                    stop == 1u ? "FULL" : stop == 2u ? "OVER" : "on", fvMv, loweredMv, vbatMv, ibatMa, inputMa, inputLimitMa,
                    centiC, socPct, asleep);
}

extern "C" int opd2515_fastchg_handle_s6_cmd(const char *arg) {
    if (!arg) return 0;
    if (strcmp(arg, "chg") != 0 && strncmp(arg, "chg ", 4) != 0) return 0;

    opd2515_fastchg_init();
    if (gFc.lock) IOLockLock(gFc.lock);

    const char *sub = (arg[3] == ' ') ? (arg + 4) : "status";
    while (*sub == ' ') sub++;
    const bool probe = *sub == '\0' || strcmp(sub, "status") == 0 || strcmp(sub, "probe") == 0;
    const bool wires = probe || strcmp(sub, "adc") == 0 || strcmp(sub, "dump") == 0 || strncmp(sub, "pd ", 3) == 0;
    const bool mine = wires && busTake(gFc.busUser, kBusConsole);

    if (wires && !mine) {
        sm8845_usbcon_printf("\r\n[chg] %s: REFUSED while a session charges through the pumps, see `s6 chg log`\r\n",
                             *sub != '\0' ? sub : "status");
    } else if (probe) {
        sm8845_usbcon_printf("\r\n[chg] === OPD2515 FastChg Hardware Probe ===\r\n");
        probeWas4783Ro();
        probeSc8547Ro("master_cp", kGpioMasterSda, kGpioMasterScl, kGpioMasterIrq, &gFc.masterId);
        probeSc8547Ro("slave_cp",  kGpioSlaveSda,  kGpioSlaveScl,  kGpioSlaveIrq,  &gFc.slaveId);
        querySoccpSummaryRo();
    } else if (strcmp(sub, "adc") == 0) {
        sm8845_usbcon_printf("\r\n[chg] === SC8547D ADC Read ===\r\n");
        readSc8547AdcSafe("master_cp", kGpioMasterSda, kGpioMasterScl);
        readSc8547AdcSafe("slave_cp",  kGpioSlaveSda,  kGpioSlaveScl);
    } else if (strcmp(sub, "dump") == 0) {
        sm8845_usbcon_printf("\r\n[chg] === SC8547D Full RO Register Dump ===\r\n");
        dumpSc8547RegsRo("master_cp", kGpioMasterSda, kGpioMasterScl, 0x3du);
        dumpSc8547RegsRo("slave_cp",  kGpioSlaveSda,  kGpioSlaveScl,  0x3du);
    } else if (strcmp(sub, "pdo") == 0) {
        sm8845_usbcon_printf("\r\n[chg] === SOCCP USB-PD / PPS PDO Read (0x10004) ===\r\n");
        queryPdoRo();
    } else if (strcmp(sub, "log") == 0) {
        dumpTraceLog();
    } else if (strcmp(sub, "svooc off") == 0) {
        setArmedLevel(0u);
        sm8845_usbcon_printf("\r\n[chg] svooc: OFF (disarmed)\r\n");
    } else if (strcmp(sub, "svooc on") == 0 || strncmp(sub, "svooc on ", 9) == 0) {
        uint32_t lvl = 20u; // Safe default: 2.0A (~20W)
        if (sub[8] == ' ') {
            const char *p = sub + 9;
            const uint32_t v = parseU32(p);
            if (v > 0u) lvl = v;
        }
        setArmedLevel(lvl);
        sm8845_usbcon_printf("\r\n[chg] svooc: ARMED max=%u00mA (will activate only on non-host charger)\r\n",
                             __atomic_load_n(&gFc.armedLevel, __ATOMIC_ACQUIRE));
    } else if (strncmp(sub, "soccp ", 6) == 0) {
        const char *p = sub + 6;
        const uint32_t prop = parseU32(p);
        const int rc = opd2515_battery_soccp_get_ro(prop);
        sm8845_usbcon_printf("\r\n[chg] soccp RO GET prop=%u (0x%x) send_rc=%d\r\n", prop, prop, rc);
    } else if (strncmp(sub, "fv ", 3) == 0) {
        const char *p = sub + 3;
        const uint32_t mv = parseU32(p);
        const bool ok = mv == 0u || (mv >= 4000u && mv <= 4490u);
        if (ok) __atomic_store_n(&gFc.fvTestMv, mv, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("\r\n[chg] fv test: %u mV%s\r\n", __atomic_load_n(&gFc.fvTestMv, __ATOMIC_ACQUIRE),
                             ok ? "" : " (0 or 4000..4490)");
    } else if (strncmp(sub, "pd ", 3) == 0) {
        const char *p = sub + 3;
        setFixedPdSafe(parseU32(p));
    } else {
        sm8845_usbcon_printf(
            "\r\n[chg] usage: s6 chg <probe|adc|dump|pdo|log|svooc on [10..61]|svooc off|soccp <prop>|fv <0|4000..4490>|pd <5000|9000|12000>>\r\n");
    }

    if (mine) busGive(gFc.busUser, kBusConsole);
    if (gFc.lock) IOLockUnlock(gFc.lock);
    return 1;
}
