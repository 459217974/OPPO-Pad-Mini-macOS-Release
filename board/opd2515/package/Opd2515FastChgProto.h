// SPDX-License-Identifier: BSD-2-Clause-Patent
// Zero-kernel-dependency protocol, register & safety-guard core for OPD2515 67W Fast Charging:
//   - SOCCP PMIC-GLINK (PMIC_RTR_SOCCP_APPS, owner=0x800a) OEM & PPS/PDO framing
//   - Dual SouthChip SC8547D (0x6A) 2:1 charge-pump constants, ADC LSB math, WDT & fault decoder
//   - WAS4783 (0x42) USB D+/D- analog switch state decoder
//   - SuperVOOC v5 (VOOCPHY) 10-bit frame encoder/decoder, cmd 0x0c 14-bit permutation,
//     42-bit svooc_batt_sys_curve framing, voltage/current encoding
//   - Dual-CP hysteresis & strict hardware safety guardrails
//
// Shared directly between Opd2515FastChg.cpp (kernel) and tests/fastchg_host_test.cpp (Gate C).
// Every constant & bitfield below is verified against capture/live.dts, oplus_chg_v2.ko, and
// oplus_typec_switch_i2c.ko (see docs/27-OPD2515-67W快充协议签收与实施方案.md).

#ifndef OPD2515_FASTCHG_PROTO_H
#define OPD2515_FASTCHG_PROTO_H

#include <stdbool.h>
#include <stdint.h>

namespace opd2515_fastchg {

// ============================================================================
// 1. Hardware Bus & GPIO Constants (capture/live.dts)
// ============================================================================
constexpr uint64_t kTlmmPhys          = 0x0f100000ULL;
constexpr uint64_t kTlmmStride        = 0x1000ULL;

// Master SC8547D (i2c@1988000 / i2c18)
constexpr uint32_t kGpioMasterSda     = 80u;
constexpr uint32_t kGpioMasterScl     = 81u;
constexpr uint32_t kGpioMasterIrq     = 61u; // 0x3d

// Slave SC8547D (i2c@a8c000 / i2c3)
constexpr uint32_t kGpioSlaveSda      = 44u;
constexpr uint32_t kGpioSlaveScl      = 45u;
constexpr uint32_t kGpioSlaveIrq      = 28u; // 0x1c

// WAS4783 Type-C D+/D- switch (i2c@1990000 / i2c20, shared with TFA9866@34/35)
constexpr uint32_t kGpioSwSda         = 52u;
constexpr uint32_t kGpioSwScl         = 53u;

constexpr uint8_t  kI2cAddrSc8547     = 0x6au;
constexpr uint8_t  kI2cAddrWas4783    = 0x42u;

// ============================================================================
// 2. SOCCP PMIC-GLINK Constants & Framing (owner=0x800a)
// ============================================================================
constexpr uint32_t kBattmgrOwner      = 0x800au;
constexpr uint32_t kMsgTypeReqResp    = 1u;
constexpr uint32_t kMsgTypeNotify     = 2u;

constexpr uint32_t kOpUsbGet          = 0x32u;
constexpr uint32_t kOpSoccpSet        = 0x300u;
constexpr uint32_t kOpSoccpGet        = 0x301u;
constexpr uint32_t kOpPpsReadBuf      = 0x10004u;
constexpr uint32_t kPpsBufMaxBytes    = 512u; // 0x200
constexpr uint32_t kPpsMaxPdos        = 7u;

// SOCCP OEM property IDs (oplus,soccp_support == 1)
constexpr uint32_t kPropIclOrSusp     = 5u;    // uA (0=input_suspend, -1=resume)
constexpr uint32_t kPropChgType       = 7u;
constexpr uint32_t kPropChgSubType    = 8u;
constexpr uint32_t kPropVbusCollapse  = 9u;
constexpr uint32_t kPropCcOrient      = 15u;
constexpr uint32_t kPropTypecMode     = 17u;
constexpr uint32_t kPropPpsStatus     = 28u;   // 0x1c (PPSDB)
constexpr uint32_t kPropPpsVoltMv     = 29u;   // 0x1d (mV)
constexpr uint32_t kPropPpsCurrMa     = 30u;   // 0x1e (mA)
constexpr uint32_t kPropCpWorkStart   = 34u;   // 0x22 (0/1)
constexpr uint32_t kPropPpsAuth       = 37u;   // 0x25
constexpr uint32_t kPropInputPresent  = 45u;   // 0x2d
constexpr uint32_t kPropAiclRerun     = 62u;   // 0x3e
constexpr uint32_t kPropFcc           = 66u;   // 0x42 (uA)
constexpr uint32_t kPropBattTempOem   = 67u;   // 0x43 (centi-C, oplus_sm8350_get_batt_temp)
constexpr uint32_t kPropOutputSusp    = 70u;   // 0x46 (0=pause, 1=resume)
constexpr uint32_t kPropFixedPdMv     = 71u;   // 0x47 (mV: 5000/9000/12000 only)
constexpr uint32_t kPropQcMv          = 72u;   // 0x48 (mV: 5000/9000/12000 only)
constexpr uint32_t kPropFvMv          = 104u;  // 0x68 (mV)
constexpr uint32_t kPropPdSvooc       = 121u;  // 0x79
constexpr uint32_t kPropPowerRole     = 126u;  // 0x7e

// Charger type mapping (oplus_chg_8350_get_charger_type)
static inline uint32_t mapChargerType(uint32_t prop7, uint32_t prop8, bool *needProp8 = nullptr) {
    uint32_t t = prop7;
    if (t == 9u) t = 2u;
    else if (t == 17u) t = 9u;
    const bool isPd = (t >= 6u && t <= 8u);
    if (needProp8) *needProp8 = !isPd;
    if (!isPd) {
        if (prop8 == 1u) t = 13u;
        else if (prop8 == 2u) t = 14u;
        else if (prop8 == 4u) t = 11u;
    }
    return t;
}

// Fail-closed guard: ONLY allow switching WAS4783 away from SoC USB (or >5V PD) when SOCCP
// explicitly returned prop7 (valid=true) AND the type is a confirmed non-host wall charger.
// Unknown/unfetched (0 or valid=false), SDP (1), CDP (3) and PD_SDP (9) are strictly rejected!
// PD_SDP is the stock name of a computer port with USB-PD; a Mac reports it (prop7 = 17). PD chargers are 6..8,
// a SuperVOOC charger is DCP (2) or, by prop8, 13/14. A plain charger seen as SDP has no D+/D- short and so no
// SuperVOOC to lose.
constexpr uint32_t kChgTypePdSdp = 9u;

static inline bool isUsbDataHostType(uint32_t chgType) {
    return chgType == 0u || chgType == 1u || chgType == 3u || chgType == kChgTypePdSdp;
}

static inline bool isConfirmedWallCharger(bool prop7Valid, uint32_t chgType) {
    if (!prop7Valid) return false;
    return !isUsbDataHostType(chgType) && chgType <= 14u;
}

// A computer for sure: it is asked for nothing that a wall charger is asked for.
static inline bool isComputerPort(bool prop7Valid, uint32_t chgType) {
    return prop7Valid && chgType != 0u && isUsbDataHostType(chgType);
}

static inline bool isValidFixedPdMv(uint32_t mv) {
    return mv == 5000u || mv == 9000u || mv == 12000u;
}

static inline bool isPdChargerType(uint32_t chgType) {
    return chgType >= 6u && chgType <= 8u;
}

enum FastChgMode : uint8_t {
    kFcModeIdle    = 0,
    kFcModeSvooc   = 1,
    kFcModeFixedPd = 2,
    kFcModePps     = 3,
};

static inline void putLe32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
    p[2] = static_cast<uint8_t>(v >> 16);
    p[3] = static_cast<uint8_t>(v >> 24);
}

static inline uint32_t getLe32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

static inline void buildSoccpPropGetPkt(uint8_t out[24], uint32_t prop) {
    putLe32(out + 0,  kBattmgrOwner);
    putLe32(out + 4,  kMsgTypeReqResp);
    putLe32(out + 8,  kOpSoccpGet);
    putLe32(out + 12, 0u); // battery_id
    putLe32(out + 16, prop);
    putLe32(out + 20, 0u);
}

static inline void buildSoccpPropSetPkt(uint8_t out[24], uint32_t prop, int32_t val) {
    putLe32(out + 0,  kBattmgrOwner);
    putLe32(out + 4,  kMsgTypeReqResp);
    putLe32(out + 8,  kOpSoccpSet);
    putLe32(out + 12, 0u); // battery_id
    putLe32(out + 16, prop);
    putLe32(out + 20, static_cast<uint32_t>(val));
}

// The answer to a setting names its property (battery_charger_resp_msg, oplus_hal_adsp.c:3095). The settings of the battery driver and
// of the charging thread cross, so the thread names the one it waits for. A short answer (prop 0) names nothing: it is the thread's
// unless the battery driver waits for one of its own.
constexpr uint32_t kNoSetProp = 0xffffffffu;
static inline bool setAnswerFor(uint32_t waiting, uint32_t prop, bool driverWaits) {
    return waiting != kNoSetProp && (prop != 0u ? prop == waiting : !driverWaits);
}

static inline void buildPpsReadBufReqPkt(uint8_t out[16]) {
    putLe32(out + 0,  kBattmgrOwner);
    putLe32(out + 4,  kMsgTypeReqResp);
    putLe32(out + 8,  kOpPpsReadBuf);
    putLe32(out + 12, kPpsBufMaxBytes); // 0x200
}

struct PdoInfo {
    uint32_t raw;
    uint8_t  type;   // 0=Fixed, 3=PPS APDO
    uint16_t minMv;
    uint16_t maxMv;
    uint16_t maxMa;
};

static inline PdoInfo decodePdo(uint32_t raw) {
    PdoInfo info = {};
    info.raw = raw;
    info.type = static_cast<uint8_t>((raw >> 30) & 0x3u);
    if (info.type == 0u) {
        const uint32_t mv = ((raw >> 10) & 0x3ffu) * 50u;
        const uint32_t ma = (raw & 0x3ffu) * 10u;
        info.minMv = static_cast<uint16_t>(mv);
        info.maxMv = static_cast<uint16_t>(mv);
        info.maxMa = static_cast<uint16_t>(ma);
    } else if (info.type == 3u) {
        info.minMv = static_cast<uint16_t>(((raw >> 8) & 0xffu) * 100u);
        info.maxMv = static_cast<uint16_t>(((raw >> 17) & 0xffu) * 100u);
        info.maxMa = static_cast<uint16_t>((raw & 0xffu) * 50u);
    }
    return info;
}

// Parse RX packet of opcode 0x10004 (up to 528 bytes):
//   +0x00..+0x08 hdr, +0x0c data[512] (u32 words: [0]=imax, [1]=vmax, [2..8]=PDOs), +0x20c size.
static inline bool parsePpsReadBufResp(const uint8_t *msg, uint32_t len,
                                       uint32_t outPdos[kPpsMaxPdos], uint32_t *outCount,
                                       uint32_t *outVmax, uint32_t *outImax) {
    if (!msg || len < 16u || len > 12u + kPpsBufMaxBytes + 4u) return false;
    if (getLe32(msg + 0) != kBattmgrOwner || getLe32(msg + 8) != kOpPpsReadBuf) return false;
    uint32_t dataBytes = len - 12u;
    if (len >= 12u + kPpsBufMaxBytes + 4u) {
        const uint32_t declared = getLe32(msg + 12u + kPpsBufMaxBytes);
        if (declared == 0u || declared > kPpsBufMaxBytes) return false;
        dataBytes = declared;
    } else if (dataBytes > kPpsBufMaxBytes) {
        dataBytes = kPpsBufMaxBytes;
    }
    const uint32_t words = dataBytes / 4u;
    if (outImax) *outImax = (words >= 1u) ? getLe32(msg + 12u) : 0u;
    if (outVmax) *outVmax = (words >= 2u) ? getLe32(msg + 16u) : 0u;
    uint32_t cnt = 0u;
    for (uint32_t i = 0u; i < kPpsMaxPdos; ++i) {
        uint32_t w = (words > 2u + i) ? getLe32(msg + 20u + i * 4u) : 0u;
        if (outPdos) outPdos[i] = w;
        if (w != 0u) cnt = i + 1u;
    }
    if (outCount) *outCount = cnt;
    return true;
}

// ============================================================================
// 3. WAS4783 USB D+/D- Switch Constants (oplus_typec_switch_i2c.ko)
// ============================================================================
constexpr uint8_t kWasRegDeviceId     = 0x00u;
constexpr uint8_t kWasRegSwEnable     = 0x04u;
constexpr uint8_t kWasRegSwSelect     = 0x05u;
constexpr uint8_t kWasRegSwStatus0    = 0x06u;

constexpr uint8_t kWasIdWas4783       = 0x31u;
constexpr uint8_t kWasSelUsb          = 0x18u; // DP1/DN1 -> AP USB 2.0
constexpr uint8_t kWasSelFastChg      = 0x80u; // DP2/DN2 -> SC8547D VOOCPHY/UFCS
constexpr uint8_t kWasEnDefault       = 0x98u;
constexpr uint8_t kWasEnOpen          = 0x80u;

enum WasRoute : uint8_t {
    kWasRouteOpen    = 0,
    kWasRouteUsb     = 1, // (status0 & 0x0f) == 0x05
    kWasRouteAudio   = 2, // (dn==2 || dp==2)
    kWasRouteFastChg = 3, // (status0 & 0x0f) == 0x0f
    kWasRouteMixed   = 4,
};

static inline WasRoute decodeWas4783Route(uint8_t status0) {
    const uint8_t dn = status0 & 0x03u;
    const uint8_t dp = (status0 >> 2) & 0x03u;
    if (dn == 2u || dp == 2u) return kWasRouteAudio;
    if (dn == 1u && dp == 1u) return kWasRouteUsb;
    if (dn == 3u && dp == 3u) return kWasRouteFastChg;
    if (dn == 0u && dp == 0u) return kWasRouteOpen;
    return kWasRouteMixed;
}

static inline const char *wasRouteStr(WasRoute r) {
    switch (r) {
    case kWasRouteOpen:    return "OPEN";
    case kWasRouteUsb:     return "USB(DP1/DN1)";
    case kWasRouteAudio:   return "AUDIO";
    case kWasRouteFastChg: return "FASTCHG(DP2/DN2)";
    default:               return "MIXED";
    }
}

// ============================================================================
// 4. SC8547D Charge Pump Constants, ADC, Watchdog & Faults (oplus_chg_v2.ko)
// ============================================================================
constexpr uint8_t kScRegVbatOvp       = 0x00u;
constexpr uint8_t kScRegVbatOvpAlm    = 0x01u;
constexpr uint8_t kScRegVacOvp        = 0x02u;
constexpr uint8_t kScRegVbusOvp       = 0x04u;
constexpr uint8_t kScRegIbusOcp       = 0x05u;
constexpr uint8_t kScRegConvStat      = 0x06u; // bit2=CP_SWITCHING_STAT, bit7=TSD, bit3=SS_TO, bit0=PIN_DIAG
constexpr uint8_t kScRegChgCtrl       = 0x07u; // bit7=CHG_EN, bit6=REG_RST; read resets WDT
constexpr uint8_t kScRegSsTimeout     = 0x08u; // bits[7:5]
constexpr uint8_t kScRegCtrl2Wdt      = 0x09u; // bit7=1:1 bypass (0=2:1), bit3=WDT_FLAG, bits[2:0]=WDT_TIME
constexpr uint8_t kScRegPmid2Out0     = 0x0cu;
constexpr uint8_t kScRegPmid2Out1     = 0x0du; // bit3=UVP, bit2=OVP
constexpr uint8_t kScRegIntStat       = 0x0eu;
constexpr uint8_t kScRegIntFlag       = 0x0fu; // bit7=VOUT_OVP,6=VBAT_OVP,5=IBAT_OCP,4=VBUS_OVP,3=IBUS_OCP
constexpr uint8_t kScRegIntMask       = 0x10u;
constexpr uint8_t kScRegAdcCtrl       = 0x11u; // bit7=ADC_EN, bit5=ADC_FREEZE
constexpr uint8_t kScRegAdcIbusHi     = 0x13u; // 0x13..0x1c: 10 bytes (5 × 12-bit BE)
constexpr uint8_t kScRegDpdmCtrl      = 0x21u;
constexpr uint8_t kScRegVoocCtrl0     = 0x22u;
constexpr uint8_t kScRegVoocCtrl      = 0x2bu; // 0x81 = VOOC_EN | HANDSHAKE_EN
constexpr uint8_t kScRegVoocTxHi      = 0x2cu;
constexpr uint8_t kScRegVoocTxLo      = 0x2du;
constexpr uint8_t kScRegVoocRxData    = 0x2eu;
constexpr uint8_t kScRegVoocFlag      = 0x2fu; // bit0=RX_START, bit1=RX_DONE, bit2=TX_DONE, bit3=TX_FAIL
constexpr uint8_t kScRegVoocIntMask   = 0x30u;
constexpr uint8_t kScRegVoocPreHi     = 0x31u;
constexpr uint8_t kScRegVoocPreLo     = 0x32u;
constexpr uint8_t kScRegVoocCfg       = 0x33u; // 0xd1
constexpr uint8_t kScRegVoocMisc      = 0x34u; // 0x60
constexpr uint8_t kScRegDeviceId      = 0x36u; // 0x49 = SC8547D, 0x4a = SC8547G
constexpr uint8_t kScRegOtgCtrl       = 0x3bu; // bit2 = always_otg_en
constexpr uint8_t kScRegAuxCtrl       = 0x3cu; // 0x60

constexpr uint8_t kScId8547D          = 0x49u;
constexpr uint8_t kScId8547G          = 0x4au;

// Stock DT protection encodings for OPD2515
constexpr uint8_t kScDtVbatOvp        = 0x36u; // 0x20 | (0x36 & 0x1f)
constexpr uint8_t kScDtVbusOvp        = 0x5au;
constexpr uint8_t kScDtIbusOcpMaster  = 0x2fu; // 0x20 | 0x0f
constexpr uint8_t kScDtIbusOcpSlave   = 0x2eu; // 0x20 | 0x0e

// Fault bitmask synthesized from 4 bytes: reg 0x06, 0x09, 0x0d, 0x0f
enum ScFaultBit : uint32_t {
    kScFaultTsd          = 1u << 0,
    kScFaultSsTimeout    = 1u << 1,
    kScFaultPinDiag      = 1u << 2,
    kScFaultWdt          = 1u << 3,
    kScFaultPmidUvp      = 1u << 4,
    kScFaultPmidOvp      = 1u << 5,
    kScFaultVoutOvp      = 1u << 6,
    kScFaultVbatOvp      = 1u << 7,
    kScFaultIbatOcp      = 1u << 8,
    kScFaultVbusOvp      = 1u << 9,
    kScFaultIbusOcp      = 1u << 10,
};

static inline uint32_t decodeSc8547Faults(uint8_t r06, uint8_t r09, uint8_t r0d, uint8_t r0f) {
    uint32_t f = 0u;
    if (r06 & 0x80u) f |= kScFaultTsd;
    if (r06 & 0x08u) f |= kScFaultSsTimeout;
    if (r06 & 0x01u) f |= kScFaultPinDiag;
    if (r09 & 0x08u) f |= kScFaultWdt;
    if (r0d & 0x08u) f |= kScFaultPmidUvp;
    if (r0d & 0x04u) f |= kScFaultPmidOvp;
    if (r0f & 0x80u) f |= kScFaultVoutOvp;
    if (r0f & 0x40u) f |= kScFaultVbatOvp;
    if (r0f & 0x20u) f |= kScFaultIbatOcp;
    if (r0f & 0x10u) f |= kScFaultVbusOvp;
    if (r0f & 0x08u) f |= kScFaultIbusOcp;
    return f;
}

// Under-current protection of the master pump: it stops by itself when the current ends, so that the battery does not push it back into
// the cable. Off only while a session starts, on again above 600 mA with the longest start time, 81.92 s (oplus_ap_voocphy.c:1809-1811,
// oplus_chg_ufcs.c:4511 and 4528-4531; bits: oplus_hal_sc8547d.c:3287-3322).
constexpr uint32_t kUcpFromMa = 600u;
static inline bool ucpDue(bool on, uint32_t ibusMa) { return !on && ibusMa > kUcpFromMa; }
static inline uint8_t ucpReg05(uint8_t r05, bool on) { return static_cast<uint8_t>(on ? r05 & 0x7fu : r05 | 0x80u); }
static inline uint8_t ucpReg08(uint8_t r08, bool on) { return static_cast<uint8_t>((r08 & 0x1fu) | (on ? 0xe0u : 0u)); }

// Has the pump stopped by itself? Bit 2 of register 0x06: it switches. Three looks that say no. A look that failed says neither yes nor
// no; after five of those in a row, a second and more, the pump has stopped as well: its watchdog is fed by the same reads.
struct PumpLook { uint8_t still, unread; };
constexpr uint8_t kPumpStillLooks = 3u, kPumpUnreadLooks = 5u;
static inline bool pumpStopped(PumpLook &p, bool running, bool read, uint8_t r06) {
    if (!running) { p = {}; return false; }
    if (!read) return ++p.unread >= kPumpUnreadLooks;
    p.unread = 0u;
    p.still = ((r06 >> 2) & 1u) != 0u ? static_cast<uint8_t>(0u) : static_cast<uint8_t>(p.still + 1u);
    return p.still >= kPumpStillLooks;
}

// More than this through one pump, three looks in a row: 3 A for the rest of a SuperVOOC session ("oplus_spec,voocphy_cp_max_ibus"
// of this tablet's device tree; oplus_ap_voocphy.c:6412-6437). Levels are 100 mA.
constexpr uint32_t kPumpMaxMa = 5300u;
constexpr uint8_t  kPumpOverLooks = 3u, kPumpOverLevel = 30u;
static inline bool pumpOverloaded(uint8_t &looks, uint32_t masterMa, uint32_t slaveMa) {
    if (looks >= kPumpOverLooks) return true;
    looks = (masterMa > kPumpMaxMa || slaveMa > kPumpMaxMa) ? static_cast<uint8_t>(looks + 1u) : static_cast<uint8_t>(0u);
    return looks >= kPumpOverLooks;
}

// Who drives the pumps' two wires. A console command in the middle of a session would garble a frame or read away a pump's fault
// flags, and a session must not start while a console command reads.
enum BusUser : uint32_t { kBusFree = 0u, kBusConsole = 1u, kBusSession = 2u };
static inline bool busTake(volatile uint32_t &who, uint32_t user) {
    uint32_t none = kBusFree;
    return __atomic_compare_exchange_n(&who, &none, user, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
static inline void busGive(volatile uint32_t &who, uint32_t user) {
    uint32_t mine = user;
    (void)__atomic_compare_exchange_n(&who, &mine, static_cast<uint32_t>(kBusFree), false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

// Returns WDT code (0..5) for REG 0x09 bits[2:0], or -1 if > 30000 ms.
static inline int encodeSc8547Wdt(uint32_t ms) {
    if (ms == 0u) return 0;
    if (ms <= 200u) return 1;
    if (ms <= 500u) return 2;
    if (ms <= 1000u) return 3;
    if (ms <= 5000u) return 4;
    if (ms <= 30000u) return 5;
    return -1;
}

struct Sc8547Adc {
    uint32_t ibusMa;
    uint32_t vbusMv;
    uint32_t vacMv;
    uint32_t vsysMv;
    uint32_t vbatMv;
};

static inline uint16_t raw12Be(uint8_t hi, uint8_t lo) {
    return static_cast<uint16_t>(((static_cast<uint16_t>(hi) & 0x0fu) << 8) | lo);
}

static inline Sc8547Adc decodeSc8547Adc10(const uint8_t buf[10]) {
    Sc8547Adc a = {};
    a.ibusMa = (static_cast<uint32_t>(raw12Be(buf[0], buf[1])) * 1875u) / 1000u;
    a.vbusMv = (static_cast<uint32_t>(raw12Be(buf[2], buf[3])) * 375u) / 100u;
    a.vacMv  = static_cast<uint32_t>(raw12Be(buf[4], buf[5])) * 5u;
    a.vsysMv = (static_cast<uint32_t>(raw12Be(buf[6], buf[7])) * 125u) / 100u;
    a.vbatMv = (static_cast<uint32_t>(raw12Be(buf[8], buf[9])) * 125u) / 100u;
    return a;
}

static inline uint8_t sc8547ChgCtrlVal(uint8_t devId, bool isSlave, bool enable) {
    const bool isG = (devId == kScId8547G);
    uint8_t base = isSlave ? (isG ? 0x04u : 0x01u) : (isG ? 0x03u : 0x00u);
    return enable ? static_cast<uint8_t>(base | 0x80u) : base;
}

// ============================================================================
// 5. SuperVOOC v5 (VOOCPHY) Frame Codec (oplus_chg_v2.ko verified)
// ============================================================================
constexpr uint8_t kVoocFlagRxStart    = 0x01u;
constexpr uint8_t kVoocFlagRxDone     = 0x02u;
constexpr uint8_t kVoocFlagTxDone     = 0x04u;
constexpr uint8_t kVoocFlagTxFail     = 0x08u;

enum VoocProtoType : uint8_t {
    kVoocUnknown = 0xff,
    kVooc20      = 0,
    kVooc30      = 1,
    kVoocSvooc   = 2,
};

struct VoocRxFrame {
    VoocProtoType type;
    uint8_t       replyHead; // 3-bit: 0x1=SVOOC, 0x6=VOOC30, 0x5=VOOC20
    uint8_t       mesg;      // 4-bit adapter command
    bool          moveHead;
    bool          valid;
};

static inline VoocRxFrame decodeVoocRx(uint8_t rx) {
    VoocRxFrame f = {};
    f.type = kVoocUnknown;
    const uint8_t head = static_cast<uint8_t>(rx >> 5);
    const uint8_t mhead = static_cast<uint8_t>((rx >> 4) & 0x7u);
    if (head == 5u && mhead == 3u) {
        f.type = kVooc20; f.replyHead = 0x5u; f.moveHead = false; f.valid = true;
    } else if (head == 4u) {
        f.type = kVoocSvooc; f.replyHead = 0x1u; f.moveHead = false; f.valid = true;
    } else if (head == 3u) {
        f.type = kVooc30; f.replyHead = 0x6u; f.moveHead = false; f.valid = true;
    } else if (head == 5u) {
        f.type = kVooc20; f.replyHead = 0x5u; f.moveHead = false; f.valid = true;
    } else if (mhead == 4u) {
        f.type = kVoocSvooc; f.replyHead = 0x1u; f.moveHead = true; f.valid = true;
    } else if (mhead == 3u) {
        f.type = kVooc30; f.replyHead = 0x6u; f.moveHead = true; f.valid = true;
    } else if (mhead == 5u) {
        f.type = kVooc20; f.replyHead = 0x5u; f.moveHead = true; f.valid = true;
    }
    if (f.valid) {
        f.mesg = static_cast<uint8_t>((rx >> (f.moveHead ? 0u : 1u)) & 0x0fu);
    }
    return f;
}

static inline uint8_t rbitN(uint32_t v, unsigned bits) {
    uint32_t r = 0u;
    for (unsigned i = 0u; i < bits; ++i) {
        r = (r << 1) | ((v >> i) & 1u);
    }
    return static_cast<uint8_t>(r);
}

static inline uint16_t rbit10(uint16_t v) {
    uint16_t r = 0u;
    for (unsigned i = 0u; i < 10u; ++i) {
        r = static_cast<uint16_t>((r << 1) | ((v >> i) & 1u));
    }
    return r;
}

// Encodes (replyHead[2:0], payload[6:0]) into SC8547D reg[0x2c] (outHi) and reg[0x2d] (outLo).
// Verified bit-exact against oplus_voocphy_send_mesg_to_adapter (0x200b48..0x200b8c) + set_txbuff.
static inline void encodeVoocTx(uint8_t replyHead, uint8_t payload7, bool moveHead,
                                uint8_t *outReg2c, uint8_t *outReg2d) {
    const uint8_t txL = static_cast<uint8_t>((replyHead & 0x07u) | ((payload7 & 0x1fu) << 3));
    const uint8_t txH = static_cast<uint8_t>((payload7 >> 5) & 0x03u);
    const uint16_t w9 = static_cast<uint16_t>(static_cast<uint16_t>(rbitN(txL, 8u)) << 2);
    uint8_t newH = 0u, newL = 0u;
    if (moveHead) {
        newH = static_cast<uint8_t>((w9 >> 9) & 0xffu);
        newL = static_cast<uint8_t>(((w9 | static_cast<uint16_t>((txH & 1u) << 1)) >> 1) & 0xffu);
    } else {
        newH = static_cast<uint8_t>((w9 >> 8) & 0xffu);
        newL = static_cast<uint8_t>((w9 | rbitN(txH, 2u)) & 0xffu);
    }
    if (outReg2c) *outReg2c = newH;
    if (outReg2d) *outReg2d = newL;
}

// Exact 14-bit permutation for SuperVOOC cmd 0x0c (verified from ARM64 @ 0x1ff4a0..0x1ff544).
static inline void svoocEncodeIdent(uint8_t randL7, uint8_t randH7,
                                    uint8_t *outPayload1, uint8_t *outPayload2,
                                    uint16_t *outCodeIdLocal) {
    const uint8_t w2 = randL7 & 0x7fu;
    const uint8_t w3 = randH7 & 0x7fu;
    const uint8_t p1 = static_cast<uint8_t>(
        (((w2 >> 6) & 1u) << 0) |
        (((w2 >> 4) & 1u) << 1) |
        (((w3 >> 6) & 1u) << 2) |
        (((w2 >> 0) & 1u) << 3) |
        (((w3 >> 0) & 1u) << 4) |
        (((w3 >> 4) & 1u) << 5) |
        (((w2 >> 2) & 1u) << 6));
    const uint8_t p2 = static_cast<uint8_t>(
        (((w2 >> 3) & 1u) << 0) |
        (((w3 >> 5) & 1u) << 1) |
        (((w2 >> 5) & 1u) << 2) |
        (((w3 >> 1) & 1u) << 3) |
        (((w3 >> 2) & 1u) << 4) |
        (((w2 >> 1) & 1u) << 5) |
        (((w3 >> 3) & 1u) << 6));
    if (outPayload1) *outPayload1 = p1;
    if (outPayload2) *outPayload2 = p2;
    if (outCodeIdLocal) {
        *outCodeIdLocal = static_cast<uint16_t>((static_cast<uint16_t>(w3) << 9) |
                                                (static_cast<uint16_t>(w2) << 1));
    }
}

static inline bool svoocVerifyIdent(uint16_t codeIdFar, uint16_t codeIdLocal) {
    return (codeIdFar & 0xfefeu) == codeIdLocal;
}

static inline uint8_t svoocEncodeVbatPayload(int32_t vbatMv) {
    int32_t step = (vbatMv - 3404) / 10;
    if (step < 0) step = 0;
    if (step > 125) step = 125;
    return rbitN(static_cast<uint32_t>(step), 7u);
}

static inline uint8_t svoocEncodeCurrPayload(uint8_t currLevel100mA) {
    uint8_t clamped = (currLevel100mA > 61u) ? 61u : currLevel100mA; // OPD2515 max 6.1A (67W)
    return rbitN(clamped, 7u);
}

// OPD2515 svooc_batt_sys_curve (capture/live.dts:24427), 42 bits packed into 6 × 7-bit payloads
// indexed by (step - 1) for 0xf3 step 6..1 (LSB first: bit k = curve[(step-1)*7 + k]).
constexpr uint8_t kSvoocBattCurvePayload[6] = {
    0x5eu, // step 1: curve[0..6]   = 0,1,1,1,1,0,1 -> [2c]=0x02, [2d]=0x3d
    0x40u, // step 2: curve[7..13]  = 0,0,0,0,0,0,1 -> [2c]=0x02, [2d]=0x01
    0x2cu, // step 3: curve[14..20] = 0,0,1,1,0,1,0 -> [2c]=0x02, [2d]=0x1a
    0x3fu, // step 4: curve[21..27] = 1,1,1,1,1,1,0 -> [2c]=0x02, [2d]=0x7e
    0x50u, // step 5: curve[28..34] = 0,0,0,0,1,0,1 -> [2c]=0x02, [2d]=0x05
    0x3fu, // step 6: curve[35..41] = 1,1,1,1,1,1,0 -> [2c]=0x02, [2d]=0x7e
};

// SVOOC compensated vbat (mV) for cmd 0x01 (oplus_chg_v2.ko @ 0x200784, bidirect=0, parallel=0).
static inline int32_t svoocComputeCompVbatMv(uint32_t cpVbusMv, uint32_t cpVsysMv,
                                             int32_t gaugeVbatMv, uint32_t cpIchgMa) {
    const int32_t halfVbus = static_cast<int32_t>(cpVbusMv >> 1);
    const int32_t diff = static_cast<int32_t>(cpVsysMv) - gaugeVbatMv;
    return halfVbus - (diff / 4) - static_cast<int32_t>((cpIchgMa * 75u) / 1000u);
}

// ============================================================================
// 5b. SuperVOOC v5 Protocol State Machine (zero-kernel-dependency, bit-exact)
// ============================================================================
struct SvoocFsm {
    bool     firstFrameOk;
    uint8_t  firstFrameTries;
    bool     cmd04Seen;
    bool     idOk;
    bool     fastchgAllow;     // set when 0xf3 step 1 completes
    bool     fastchgAllowedTx; // set after cmd 0x04 replied allow
    bool     needPredata;
    uint8_t  askCmd;           // 0xff = idle, or 0xf1/0xf2/0xf3
    uint8_t  identStep;        // [0xa6]: 6 -> 5..1
    uint8_t  modelStep;        // [0x123]: 3 -> 2..1
    uint8_t  curveStep;        // [0x124]: 7 -> 6..1
    uint8_t  identNextPayload;
    uint16_t codeIdLocal;
    uint16_t codeIdFar;
    uint8_t  adapterModel;
    uint8_t  targetCurrLevel;  // 100 mA/unit (10..61)
    uint8_t  sentCurrLevel;
    uint8_t  currChangeReq;
    uint8_t  adjustState;      // 0=idle, 1=0x7f_sent, 2=cmd03_replied (matches oplus_chg_v2 chip+0x161)
    uint8_t  adjustFailCnt;    // retries exhausted / TX_FAIL count (chip+0x162, max 3)
    uint8_t  overCurrStreak;   // consecutive slow ticks where actual/sent > target
    uint8_t  lastCmdHandled;   // previous adapter cmd (for TX_FAIL retry on cmd 0x03)
    uint8_t  errCount;
    bool     badUnanswered;    // set by the caller: a command that does not exist gets no answer
    uint8_t  replyHead;        // [0x163]: starts 0x1 (SVOOC), falls back 0x6 (VOOC30) -> 0x5 (VOOC20)
    uint8_t  headRetry;        // [0xa1]: starts 3; keeps replyHead across 3 head=5 frames before fallback
    bool     triedVooc30;      // [0x208]: 0 -> try VOOC30 next, 1 -> fall back to VOOC20
    VoocProtoType protoType;   // [0x238]: starts kVoocSvooc (2)
    uint32_t rxFrames;
};

struct SvoocStepOut {
    bool    sendTx;
    uint8_t reg2c;
    uint8_t reg2d;
    bool    writePredataSame; // cmd 0x01: mirror reg2c/2d into reg31/32
    bool    apAllowFastchg;   // suspend buck, predata=0x2002, master/slave hw_setting(2)
    bool    enableMasterCp;   // cmd 0x02 OK: set master CHG_EN=1
    bool    abortSession;     // fatal error / usb bad / 7 non-0xa8 frames
    uint8_t cmdHandled;
};

static inline void svoocFsmInit(SvoocFsm &s, uint8_t targetLevel100mA) {
    s = {};
    s.askCmd = 0xffu;
    // Matches oplus_voocphy_reset_variables (0x20729c..0x20735c):
    // Adapters begin by advertising VOOC 2.0 header 0xa8; phone replies with SVOOC
    // replyHead=0x1 for 3 frames to upgrade them before falling back to VOOC30/VOOC20.
    s.protoType = kVoocSvooc;
    s.replyHead = 0x1u;
    s.headRetry = 3u;
    s.triedVooc30 = false;
    s.targetCurrLevel = (targetLevel100mA < 10u) ? 10u
                      : (targetLevel100mA > 61u) ? 61u : targetLevel100mA;
}

constexpr uint8_t  kSvoocCurrChangeRetries = 5u;   // oplus_voocphy_set_fastchg_current @ 0x201e18
constexpr uint8_t  kSvoocMaxAdjustFails    = 3u;   // oplus_voocphy_svooc_commu_with_voocphy chip+0x162
constexpr uint32_t kSvoocOverCurrMarginMa  = 300u; // expect*100 + 300 mA watchdog @ 0x1ff7a8

static inline void svoocFsmSetTargetCurr(SvoocFsm &s, uint8_t targetLevel100mA) {
    const uint8_t c = (targetLevel100mA < 10u) ? 10u
                    : (targetLevel100mA > 61u) ? 61u : targetLevel100mA;
    if (c != s.targetCurrLevel) {
        s.targetCurrLevel = c;
        s.adjustFailCnt = 0u;
        s.overCurrStreak = 0u;
        if (s.sentCurrLevel != 0u && s.sentCurrLevel != c) {
            s.currChangeReq = kSvoocCurrChangeRetries;
            s.adjustState = 0u;
        }
    }
}

// Frames come every 44..48 ms. After this long without one while the pumps run the stock driver stops them (VOOC_COMMU_EVENT_TIME).
constexpr uint64_t kSvoocSilenceMs = 200u;

// Called when SC8547D VOOC_FLAG reports TX_FAIL (0x08). Mirrors oplus_voocphy_interrupt_handler
// (0x1fcae8..0x1fcb9c): re-arm 0x7f if the failed TX was our cmd 0x03 reply.
static inline bool svoocFsmOnTxFail(SvoocFsm &s) {
    if (s.lastCmdHandled == 0x03u && s.adjustState == 2u) {
        s.adjustState = 0u;
        if (s.adjustFailCnt <= kSvoocMaxAdjustFails) {
            s.adjustFailCnt++;
            if (s.adjustFailCnt <= kSvoocMaxAdjustFails) {
                s.currChangeReq = kSvoocCurrChangeRetries;
                return true;
            }
        }
    }
    return false;
}

// Closed-loop current-change watchdog (call on 400 ms slow tick while masterCpOn).
// Re-arms 0x7f if the adapter ignored previous retries or measured IBUS stays > target + 300 mA.
// Returns true when 0x7f was re-armed; sets *outStuck=true if retries are exhausted while
// trying to taper DOWN (caller should safely teardown to prevent overheating).
static inline bool svoocFsmPollCurrWatchdog(SvoocFsm &s, uint32_t totalIbusMa, bool *outStuck = nullptr) {
    if (outStuck) *outStuck = false;
    if (s.sentCurrLevel == 0u) return false;
    if (s.currChangeReq > 0u) {
        s.overCurrStreak = 0u;
        return false;
    }
    const bool levelMismatch = (s.sentCurrLevel != s.targetCurrLevel);
    const uint32_t maxAllowedMa = static_cast<uint32_t>(s.targetCurrLevel) * 100u + kSvoocOverCurrMarginMa;
    const bool overCurr = (totalIbusMa > maxAllowedMa);
    if (!levelMismatch && !overCurr) {
        s.overCurrStreak = 0u;
        if (s.adjustState == 1u) s.adjustState = 0u;
        return false;
    }
    if (s.overCurrStreak < 255u) s.overCurrStreak++;
    if (s.overCurrStreak < 3u) return false;
    s.overCurrStreak = 0u;
    if (s.adjustState == 1u || overCurr) {
        if (s.adjustFailCnt <= kSvoocMaxAdjustFails) s.adjustFailCnt++;
    }
    if (s.adjustFailCnt <= kSvoocMaxAdjustFails) {
        s.currChangeReq = kSvoocCurrChangeRetries;
        s.adjustState = 0u;
        return true;
    }
    if (outStuck && (s.sentCurrLevel > s.targetCurrLevel || overCurr)) {
        *outStuck = true;
    }
    return false;
}

static inline SvoocStepOut svoocFsmOnRx(SvoocFsm &s, uint8_t rx, uint16_t rand16,
                                        uint32_t cpVbusMv, uint32_t cpVsysMv,
                                        int32_t gaugeVbatMv, uint32_t cpIchgMa,
                                        bool hostAllowFastchg) {
    SvoocStepOut out = {};
    if (!s.firstFrameOk) {
        s.firstFrameTries++;
        if (rx != 0xa8u && rx != 0x54u && rx != 0x88u && rx != 0x44u) {
            if (s.firstFrameTries >= 7u) out.abortSession = true;
            return out;
        }
        s.firstFrameOk = true;
    }

    // Exact header/fallback state machine (oplus_voocphy_svooc_commu_with_voocphy @ 0x1feb34..0x1ff080)
    const uint8_t head = static_cast<uint8_t>(rx >> 5);
    uint8_t mhead = static_cast<uint8_t>((rx >> 4) & 0x7u);
    if (head == 5u && mhead == 3u) mhead = 0u;
    bool moveHead = false;
    if (head == 4u || mhead == 4u) {
        moveHead = (head != 4u);
        s.replyHead = 0x1u;
        s.protoType = kVoocSvooc;
    } else if (head == 3u || mhead == 3u) {
        moveHead = (head != 3u);
        s.replyHead = 0x6u;
        s.protoType = kVooc30;
    } else if (head == 5u || mhead == 5u) {
        moveHead = (mhead == 5u);
        if (s.headRetry > 0u) {
            s.headRetry--;
            // Keep current protoType & replyHead (SVOOC 0x1 initially) to negotiate upgrade
        } else if (!s.triedVooc30) {
            s.triedVooc30 = true;
            s.fastchgAllow = false;
            s.headRetry = 3u;
            s.protoType = kVooc30;
            s.replyHead = 0x6u;
        } else {
            s.fastchgAllow = false;
            s.protoType = kVooc20;
            s.replyHead = 0x5u;
        }
    } else {
        return out;
    }
    const uint8_t mesg = static_cast<uint8_t>((rx >> (moveHead ? 0u : 1u)) & 0x0fu);
    s.rxFrames++;
    if (s.lastCmdHandled == 0x03u && s.adjustState == 2u) {
        // Adapter answered next frame without TX_FAIL after cmd 0x03: adjustment succeeded.
        s.adjustState = 0u;
        s.adjustFailCnt = 0u;
    }

    if (s.askCmd != 0xf1u && s.askCmd != 0xf2u && s.askCmd != 0xf3u) {
        s.askCmd = mesg;
    }
    out.cmdHandled = s.askCmd;

    uint8_t payload7 = 0x00u;
    bool doSend = true;
    const uint8_t cmd = s.askCmd;

    if (cmd == 0x04u) { // ASK_FASTCHG_ORNOT (0x1ff0f4..0x200988, bidirect=0, parallel=0)
        s.cmd04Seen = true;
        if (s.protoType == kVoocSvooc) {
            const bool allow = s.fastchgAllow && hostAllowFastchg;
            payload7 = allow ? 0x07u : 0x06u; // 0x38>>3 / 0x30>>3
            if (allow && !s.fastchgAllowedTx) {
                s.fastchgAllowedTx = true;
                out.apAllowFastchg = true;
                s.needPredata = false;
            }
        } else if (s.protoType == kVooc30) {
            payload7 = 0x0cu; // 0x60>>3 deny (1:1 bypass VOOC30 not enabled)
        } else {
            payload7 = 0x04u; // 0x20>>3 deny (VOOC20)
        }
    } else if (cmd == 0x0cu) { // IDENTIFICATION
        s.identStep = 6u;
        s.askCmd = 0xf1u;
        uint8_t p1 = 0u, p2 = 0u;
        uint16_t loc = 0u;
        svoocEncodeIdent(static_cast<uint8_t>(rand16 & 0x7fu),
                         static_cast<uint8_t>((rand16 >> 8) & 0x7fu), &p1, &p2, &loc);
        payload7 = p1;
        s.identNextPayload = p2;
        s.codeIdLocal = loc;
        s.codeIdFar = 0u;
    } else if (cmd == 0xf1u) {
        if (s.identStep == 5u) {
            payload7 = s.identNextPayload;
        } else if (s.identStep == 4u) {
            s.codeIdFar = static_cast<uint16_t>(static_cast<uint16_t>(mesg) << 12);
            payload7 = 0x04u;
        } else if (s.identStep == 3u) {
            s.codeIdFar |= static_cast<uint16_t>(static_cast<uint16_t>(mesg) << 8);
            payload7 = 0x04u;
        } else if (s.identStep == 2u) {
            s.codeIdFar |= static_cast<uint16_t>(static_cast<uint16_t>(mesg) << 4);
            payload7 = 0x04u;
        } else if (s.identStep == 1u) {
            s.codeIdFar = static_cast<uint16_t>((s.codeIdFar | mesg) & 0xfefeu);
            s.idOk = svoocVerifyIdent(s.codeIdFar, s.codeIdLocal);
            s.askCmd = 0xffu;
            payload7 = 0x04u;
            if (!s.idOk) out.abortSession = true;
        }
    } else if (cmd == 0x05u) { // TELL_MODEL
        s.modelStep = 3u;
        s.askCmd = 0xf2u;
        s.adapterModel = 0u;
        payload7 = 0x0au;
    } else if (cmd == 0xf2u) {
        if (s.modelStep == 2u) {
            s.adapterModel = static_cast<uint8_t>(mesg << 4);
            payload7 = 0x04u;
        } else if (s.modelStep == 1u) {
            s.adapterModel = static_cast<uint8_t>((s.adapterModel | mesg) & 0x7fu);
            s.askCmd = 0xffu;
            payload7 = 0x04u;
        }
    } else if (cmd == 0x0du) { // ASK_BAT_MODEL
        s.curveStep = 7u;
        s.askCmd = 0xf3u;
        payload7 = 0x0cu;
    } else if (cmd == 0xf3u) {
        if (s.curveStep >= 1u && s.curveStep <= 6u) {
            payload7 = kSvoocBattCurvePayload[s.curveStep - 1u];
            if (s.curveStep == 1u) {
                s.fastchgAllow = (s.adapterModel != 0u && hostAllowFastchg);
                s.needPredata = true;
                s.askCmd = 0xffu;
            }
        }
    } else if (cmd == 0x02u) { // IS_VBUS_OK (delta = cpVbus - 2*vbat, OK = [100, 200] mV)
        const int32_t vbat = (gaugeVbatMv > 0) ? gaugeVbatMv : 4000;
        const int32_t delta = static_cast<int32_t>(cpVbusMv) - (2 * vbat);
        if (delta < 100) {
            payload7 = 0x04u; // LOW
        } else if (delta > 200) {
            payload7 = 0x02u; // HIGH
        } else {
            payload7 = 0x06u; // OK
            out.enableMasterCp = true;
        }
    } else if (cmd == 0x03u) { // ASK_CURRENT_LEVEL
        s.sentCurrLevel = s.targetCurrLevel;
        s.currChangeReq = 0u;
        if (s.adjustState == 1u) s.adjustState = 2u;
        payload7 = svoocEncodeCurrPayload(s.targetCurrLevel);
    } else if (cmd == 0x01u) { // GET_BATT_VOL (heartbeat)
        if (s.currChangeReq > 0u && s.adjustFailCnt <= kSvoocMaxAdjustFails) {
            s.currChangeReq--;
            s.adjustState = 1u;
            payload7 = 0x7fu; // request adapter to re-send cmd 0x03
        } else {
            const int32_t comp = (cpVbusMv > 0u && cpVsysMv > 0u)
                               ? svoocComputeCompVbatMv(cpVbusMv, cpVsysMv, gaugeVbatMv, cpIchgMa)
                               : gaugeVbatMv;
            payload7 = svoocEncodeVbatPayload(comp);
        }
        out.writePredataSame = true;
    } else if (cmd == 0x09u) { // TELL_USB_BAD
        out.abortSession = true;
        payload7 = 0x00u;
    } else if (cmd == 0x0au) { // NOP
        s.errCount = 0u;
        payload7 = 0x00u;
    } else if (cmd == 0x00u || cmd == 0x0eu || cmd == 0x0fu) {
        s.errCount++;
        if (s.errCount >= 3u) out.abortSession = true;
        payload7 = 0x00u;
        // No answer: the chip then sends the last voltage by itself. 0x00 would say "3.4 V", from which the adapter concludes that the cable is bad.
        doSend = !s.badUnanswered;
    }

    // Mutually exclusive step decrement before sending (oplus_voocphy_send_mesg_to_adapter @ 0x200b18)
    if (s.identStep > 0u) s.identStep--;
    else if (s.modelStep > 0u) s.modelStep--;
    else if (s.curveStep > 0u) s.curveStep--;

    s.lastCmdHandled = cmd;
    if (doSend) {
        out.sendTx = true;
        // SC8547D + OPPO 67W (model=0x24) wire-verified: even when SC8547D RX is shifted
        // right by 1 bit (e.g. 0x4c/0x41), the adapter samples our TX unshifted (moveHead=false).
        encodeVoocTx(s.replyHead, payload7, false, &out.reg2c, &out.reg2d);
    }
    return out;
}

// ============================================================================
// 6. Dual-CP Hysteresis & Safety Guardrails
// ============================================================================
struct DualCpState {
    bool    slaveEnabled;
    uint8_t lowStreak; // requires 3 consecutive hits < closeThrMa to turn off (VOOCPHY)
};

static inline bool evalSlaveCpHyst(DualCpState &st, uint32_t totalIbusMa,
                                   uint32_t openThrMa, uint32_t closeThrMa,
                                   uint8_t closeDebounce = 1u) {
    if (!st.slaveEnabled) {
        st.lowStreak = 0u;
        if (totalIbusMa >= openThrMa) st.slaveEnabled = true;
    } else {
        if (totalIbusMa <= closeThrMa) {
            if (st.lowStreak < 255u) st.lowStreak++;
            if (st.lowStreak >= closeDebounce) {
                st.slaveEnabled = false;
                st.lowStreak = 0u;
            }
        } else {
            st.lowStreak = 0u;
        }
    }
    return st.slaveEnabled;
}

// Conservative hard safety envelope for high-power fast charging on OPD2515 (1S cell).
constexpr int32_t  kSafeMinTempCentiC        = 500;   //  5.00 C
constexpr int32_t  kSafeMaxTempCentiC        = 4500;  // 45.00 C
constexpr int32_t  kSafeReenterMinTempCentiC = 700;   //  7.00 C (2.0 C hysteresis)
constexpr int32_t  kSafeReenterMaxTempCentiC = 4000;  // 40.00 C (5.0 C hysteresis)
constexpr uint32_t kSafeMinVbatMv            = 3200u;
constexpr uint32_t kSafeMaxVbatMv            = 4560u;
constexpr uint32_t kSafeMaxSocPct            = 90u;
constexpr uint8_t  kMaxNoHandshakeRetries    = 3u;

enum SafetyReject : uint8_t {
    kSafeOk = 0,
    kSafeRejectUnplugged,
    kSafeRejectUsbHost,
    kSafeRejectTemp,
    kSafeRejectVbat,
    kSafeRejectSoc,
    kSafeRejectCpFault,
    kSafeRejectLimitPaused,
};

// Re-entry hysteresis gate: prevents 3s bounce loop after over/under-temp shutdown.
struct SvoocThermalGate {
    bool overTempLocked;
    bool underTempLocked;
};

static inline void thermalGateOnTrip(SvoocThermalGate &g, int32_t batCentiC) {
    if (batCentiC >= kSafeMaxTempCentiC) g.overTempLocked = true;
    else if (batCentiC <= kSafeMinTempCentiC) g.underTempLocked = true;
}

static inline bool thermalGateAllows(SvoocThermalGate &g, bool tempValid, int32_t batCentiC) {
    if (!tempValid) return false;
    if (g.overTempLocked) {
        if (batCentiC <= kSafeReenterMaxTempCentiC) g.overTempLocked = false;
        else return false;
    }
    if (g.underTempLocked) {
        if (batCentiC >= kSafeReenterMinTempCentiC) g.underTempLocked = false;
        else return false;
    }
    return batCentiC >= kSafeMinTempCentiC && batCentiC <= kSafeMaxTempCentiC;
}

// Stock OPD2515 oplus,vooc "cgcl" shell-temp throttling table (capture/live.dts:38368).
// Verified against oplus_chg_v2.ko cgcl_strategy_get_data (0x194de0) & cp_curr_table (2:1 IBUS = IBAT/2).
struct CgclEntry {
    int16_t minDeciC;
    int16_t maxDeciC;
    uint8_t ibusLevel; // 100 mA/unit (clamped to 61)
    uint8_t upIdx;
    uint8_t downIdx;
};

constexpr uint8_t kCgclCount = 5u;
static constexpr CgclEntry kSvoocCgclTable[kCgclCount] = {
    {   0, 380, 61u, 1u, 0u }, // [0] 0.0..38.0 C -> lvl 19 (12600/2=6300 mA, capped 6.1A)
    { 370, 400, 35u, 2u, 0u }, // [1] 37.0..40.0 C -> lvl 12 (7000/2=3500 mA)
    { 390, 420, 25u, 3u, 1u }, // [2] 39.0..42.0 C -> lvl  8 (5000/2=2500 mA)
    { 410, 430, 20u, 4u, 2u }, // [3] 41.0..43.0 C -> lvl  6 (4000/2=2000 mA)
    { 420, 440, 15u, 4u, 3u }, // [4] 42.0..44.0 C -> lvl  4 (3000/2=1500 mA)
};

struct CgclState {
    uint8_t idx;
};

// Matches Opd2515ThermalPower.cpp:694 shell estimate (battery + 2.0 C bias).
static inline int32_t estimateShellDeciC(int32_t batCentiC) {
    return (batCentiC / 10) + 20;
}

static inline uint8_t evalSvoocCgcl(CgclState &st, int32_t shellDeciC) {
    if (st.idx >= kCgclCount) st.idx = 0u;
    for (uint8_t step = 0u; step < kCgclCount; ++step) {
        const CgclEntry &e = kSvoocCgclTable[st.idx];
        if (shellDeciC > e.maxDeciC && e.upIdx != st.idx) {
            st.idx = e.upIdx;
        } else if (shellDeciC < e.minDeciC && e.downIdx != st.idx) {
            st.idx = e.downIdx;
        } else {
            break;
        }
    }
    return kSvoocCgclTable[st.idx].ibusLevel;
}

// Cap SuperVOOC current under elevated SoC/shell thermal pressure (0..3 from Opd2515ThermalPower).
// Aligns with oplus_spec,cool_down_vooc_curr_ma (live.dts:38272: 1200..3000 mA).
static inline uint8_t thermalPressureMaxLevel(uint8_t pressure) {
    if (pressure >= 3u) return 15u;
    if (pressure == 2u) return 20u;
    if (pressure == 1u) return 30u;
    return 61u;
}

// Stock OPD2515 svooc_charge_strategy 5-tuple table (capture/live.dts:24452-24453, normal_low/high).
// Captures time-limited peak burst tiers (60/60/120/240s) and duplicate-voltage monotonic step-downs.
struct SvoocCurveRow {
    uint16_t vbatMv;
    uint8_t  ibusLevel; // 100 mA/unit
    uint8_t  exitFlag;
    uint16_t timeSec;   // 0 = unlimited (step by voltage only)
};

constexpr uint8_t kSvoocCurveRows = 14u;
static constexpr SvoocCurveRow kSvoocNormalCurve[kSvoocCurveRows] = {
    { 4150u, 61u, 0u,  60u }, // 0x1036, 0x3d, 60s
    { 4150u, 60u, 0u,  60u }, // 0x1036, 0x3c, 60s
    { 4230u, 56u, 0u, 120u }, // 0x1086, 0x38, 120s
    { 4230u, 55u, 0u, 240u }, // 0x1086, 0x37, 240s
    { 4230u, 50u, 0u,   0u }, // 0x1086, 0x32
    { 4510u, 45u, 0u,   0u }, // 0x119e, 0x2d
    { 4510u, 40u, 0u,   0u }, // 0x119e, 0x28
    { 4510u, 35u, 0u,   0u }, // 0x119e, 0x23
    { 4510u, 30u, 0u,   0u }, // 0x119e, 0x1e
    { 4540u, 29u, 0u,   0u }, // 0x11bc, 0x1d
    { 4540u, 25u, 0u,   0u }, // 0x11bc, 0x19
    { 4540u, 20u, 0u,   0u }, // 0x11bc, 0x14
    { 4540u, 15u, 0u,   0u }, // 0x11bc, 0x0f
    { 4550u, 10u, 1u,   0u }, // 0x11c6, 0x0a (exit)
};

struct SvoocCurveState {
    uint8_t  idx;
    uint8_t  trigStreak; // 4 consecutive triggers before stepping down (oplus_chg_v2 @ 0x202228)
    uint32_t rowElapsedMs;
};

static inline void svoocCurveInit(SvoocCurveState &st, uint8_t initMaxLevel) {
    st = {};
    while (st.idx + 1u < kSvoocCurveRows && kSvoocNormalCurve[st.idx].ibusLevel > initMaxLevel) {
        st.idx++;
    }
}

// Advance monotonic cell voltage/time curve. Returns current limit (100 mA/unit), or 0 on exit.
static inline uint8_t svoocCurveStep(SvoocCurveState &st, uint32_t vbatMv,
                                     uint32_t dtMs, bool normalHigh) {
    const uint8_t lastIdx = normalHigh ? (kSvoocCurveRows - 2u) : (kSvoocCurveRows - 1u);
    if (st.idx > lastIdx) st.idx = lastIdx;
    const SvoocCurveRow &r = kSvoocNormalCurve[st.idx];
    if (r.timeSec > 0u) {
        st.rowElapsedMs += dtMs;
    }
    const uint16_t cutoffVbat = (st.idx == lastIdx) ? 4550u : r.vbatMv;
    const bool voltHit = (vbatMv > cutoffVbat);
    const bool timeHit = (r.timeSec > 0u && st.rowElapsedMs >= static_cast<uint32_t>(r.timeSec) * 1000u);
    if (voltHit || timeHit) {
        if (st.trigStreak < 255u) st.trigStreak++;
        if (st.trigStreak >= 4u) {
            st.trigStreak = 0u;
            st.rowElapsedMs = 0u;
            if (st.idx >= lastIdx) return 0u;
            st.idx++;
        }
    } else {
        st.trigStreak = 0u;
    }
    return kSvoocNormalCurve[st.idx].ibusLevel;
}

// Stock OPD2515 svooc_charge_strategy (capture/live.dts:24402-24506).
// Returns max SuperVOOC input current level (100 mA/unit, 10..61), or 0 if out of envelope.
// SOC bands: <35, 35..54, 55..74, 75..84, 85..89 (oplus_spec,soc_range = 0,20,35,55,75,85,90).
// Temp bands (centi-C, exclusive upper bounds verified in oplus_voocphy_get_soc_and_temp @ 0x1fc768):
//   [500,1200) cool, [1200,1600) little_cool, [1600,2100) little_cool_high,
//   [2100,3500) normal_low, [3500,4400) normal_high, [4400,4500] warm (capped at kSafeMaxTempCentiC).
static inline uint8_t svoocCurveMaxLevel(uint32_t socPct, int32_t batCentiC, uint32_t vbatMv) {
    if (socPct >= kSafeMaxSocPct) return 0u;
    if (batCentiC < kSafeMinTempCentiC || batCentiC > kSafeMaxTempCentiC) return 0u;
    if (vbatMv >= kSafeMaxVbatMv) return 0u;

    // 1. Base ceiling from SOC x temperature band (live.dts strategy_soc_*_to_*)
    uint8_t lvl = 10u;
    if (batCentiC < 1200) { // cool (5..12 C)
        lvl = (socPct < 35u) ? 29u : (socPct < 55u) ? 25u : (socPct < 85u) ? 15u : 10u;
    } else if (batCentiC < 1600) { // little_cool (12..16 C)
        lvl = (socPct < 55u) ? 37u : (socPct < 75u) ? 25u : (socPct < 85u) ? 20u : 15u;
    } else if (batCentiC < 2100) { // little_cool_high (16..21 C)
        lvl = (socPct < 35u) ? 61u : (socPct < 55u) ? 40u : (socPct < 75u) ? 30u : (socPct < 85u) ? 25u : 20u;
    } else if (batCentiC < 3500) { // normal_low (21..35 C)
        lvl = (socPct < 55u) ? 61u : (socPct < 85u) ? 30u : 20u;
    } else if (batCentiC < 4400) { // normal_high (35..44 C; thermal throttling handled by cgcl above 38 C shell)
        lvl = (socPct < 55u) ? 61u : (socPct < 75u) ? 35u : (socPct < 85u) ? 30u : 25u;
    } else { // warm (44..45 C)
        lvl = (socPct < 55u) ? 20u : 10u;
    }

    // 2. Voltage taper thresholds (0x1036=4150, 0x1086=4230, 0x119e=4510, 0x11bc=4540, 0x11c6=4550 mV)
    uint8_t vCap = 61u;
    if (batCentiC >= 4400) {
        if (vbatMv > 4130u) return 0u;       // 0x1022
        if (vbatMv > 4120u) vCap = 10u;      // 0x1018
    } else if (vbatMv > 4550u) {
        return 0u;                           // 0x11c6 cutoff -> hand back to PMIC trickle
    } else if (vbatMv > 4540u) {
        vCap = (batCentiC >= 3500) ? 15u : 10u;
    } else if (vbatMv > 4510u) {
        vCap = 29u;                          // 0x119e..0x11bc
    } else if (vbatMv > 4230u) {
        vCap = 45u;                          // 0x1086..0x119e (0x2d = 4.5A)
    } else if (vbatMv > 4150u) {
        vCap = 56u;                          // 0x1036..0x1086 (0x38 = 5.6A)
    }
    return (lvl < vCap) ? lvl : vCap;
}

// Main PMIC buck thermal cap (capture/live.dts:38265-38291, oplus,wired & oplus,comm).
// Only engages when warm (>=41.0 C) or extreme cold (<0 C), and restores once cooled to <=39.0 C,
// so cool normal charging (including USB host SDP) is left untouched.
struct BuckThermalLimit {
    bool    apply; // true = send fccUa & fvMv to SOCCP
    bool    capped;
    int32_t fccUa;
    int32_t fvMv;
};

// fccmax-ma-lv (0..5 C) and led_on-fccmax-ma; fv-mv from 35 C, left at 33 C.
static inline int32_t buckNormalFccUa(int32_t batCentiC) {
    return batCentiC < 500 ? 700000 : 3300000;
}
static inline int32_t buckNormalFvMv(int32_t batCentiC, int32_t lastFvMv) {
    return batCentiC >= 3500 || (batCentiC >= 3300 && lastFvMv == 4470) ? 4470 : 4490;
}

static inline BuckThermalLimit computeBuckThermalLimit(int32_t batCentiC, bool screenOn,
                                                       bool currentlyCapped) {
    BuckThermalLimit lim = {};
    if (batCentiC < 0 || batCentiC >= 5300) {
        lim.apply = true; lim.capped = true; lim.fccUa = 0; lim.fvMv = 4130;
    } else if (batCentiC >= 4500) {
        // Warm (45..53 C): fv-mv=4130 (0x1022), led_on-fccmax-ma=1000 (0x3e8)
        lim.apply = true; lim.capped = true;
        lim.fccUa = screenOn ? 1000000 : 2000000;
        lim.fvMv = 4130;
    } else if (batCentiC >= 4300) {
        lim.apply = true; lim.capped = true;
        lim.fccUa = screenOn ? 1500000 : 2000000;
        lim.fvMv = 4470;
    } else if (batCentiC >= 4100) {
        lim.apply = true; lim.capped = true;
        lim.fccUa = screenOn ? 2000000 : 2500000;
        lim.fvMv = 4470;
    } else if (currentlyCapped && batCentiC <= 3900) {
        // Cooled back down with 2.0 C hysteresis -> restore stock defaults
        lim.apply = true; lim.capped = false;
        lim.fccUa = buckNormalFccUa(batCentiC);
        lim.fvMv = buckNormalFvMv(batCentiC, 0);
    } else if (currentlyCapped) {
        // Hold current cap inside 39..41 C hysteresis band
        lim.apply = false; lim.capped = true;
    }
    return lim;
}

static inline SafetyReject checkFastChgSafety(bool usbOnline, uint32_t chgType,
                                              int32_t batCentiC, uint32_t vbatMv,
                                              uint32_t socPct, uint32_t cpFaultMask,
                                              bool limitPaused, bool requiresDpdmSwitch) {
    if (!usbOnline) return kSafeRejectUnplugged;
    if (requiresDpdmSwitch && isUsbDataHostType(chgType)) return kSafeRejectUsbHost;
    if (batCentiC < kSafeMinTempCentiC || batCentiC > kSafeMaxTempCentiC) return kSafeRejectTemp;
    if (vbatMv < kSafeMinVbatMv || vbatMv > kSafeMaxVbatMv) return kSafeRejectVbat;
    if (socPct >= kSafeMaxSocPct) return kSafeRejectSoc;
    if (cpFaultMask != 0u) return kSafeRejectCpFault;
    if (limitPaused) return kSafeRejectLimitPaused;
    return kSafeOk;
}

// ============================================================================
// 7. USB-PD Fixed (9V/12V Buck) & PPS Direct-Charge (Dual SC8547D 2:1 CP) Policy
// ============================================================================
constexpr uint32_t kPpsStepMv         = 20u;
constexpr uint32_t kPpsStepMa         = 50u;
constexpr uint32_t kPpsHardMaxMv      = 10500u; // >= 2.0V below SC8547D VBUS_OVP (~12.5V)
constexpr uint32_t kPpsHardMaxMa      = 5000u;  // OPD2515 55W PPS ceiling
constexpr uint32_t kPpsMinTargetMa    = 1000u;  // below 1.0A IBUS hand back to PMIC buck
constexpr uint32_t kPpsExitVbatMv     = 4520u;  // CV handoff ceiling to PMIC buck
constexpr uint32_t kPpsReenterVbatMv  = 4300u;  // re-enter PPS only after real discharge
constexpr uint32_t kPpsReenterSocPct  = 80u;

// Prevents 3s PPS <-> Fixed-PD bounce loops when OCV relaxes below kPpsExitVbatMv after CV handoff.
struct PpsHandoffGate {
    bool latched;
};

static inline void ppsHandoffOnExit(PpsHandoffGate &g) {
    g.latched = true;
}

static inline bool ppsHandoffAllows(PpsHandoffGate &g, uint32_t vbatMv, uint32_t socPct) {
    if (!g.latched) return true;
    if (vbatMv <= kPpsReenterVbatMv && socPct < kPpsReenterSocPct) {
        g.latched = false;
        return true;
    }
    return false;
}

struct PdSelection {
    bool     hasPps;
    uint8_t  ppsIdx;
    uint16_t ppsMinMv;
    uint16_t ppsMaxMv;
    uint16_t ppsMaxMa;
    bool     hasFixedHv;
    uint16_t fixedMv;     // 9000 preferred over 12000 for 1S PMIC buck efficiency
    uint16_t fixedMaxMa;
};

// A computer with USB-PD. The firmware takes 500 mA there although the port offers more at 5 V, and gives the battery about
// 340 mA. The stock limit for PD at 5 V is 2 A (pd-iclmax-ma).
constexpr uint32_t kHostMinMa = 500u;
constexpr uint32_t kPdHostMaxMa = 2000u;
static inline uint32_t pdHostOfferMa(const uint32_t *pdos, uint32_t count) {
    uint32_t ma = 0u;
    for (uint32_t i = 0u; pdos && i < count && i < kPpsMaxPdos; ++i) {
        if (pdos[i] == 0u) continue;
        const PdoInfo p = decodePdo(pdos[i]);
        if (p.type == 0u && p.maxMv == 5000u && p.maxMa > ma) ma = p.maxMa;
    }
    return ma;
}

// The input limit to write, uA, or 0 for none. `cur` is what the firmware reports, 0 when the input was turned off on
// purpose, and `last` what this driver wrote here. A read-back between 500 mA and `last` is the adapter-limited value and
// gets no second write.
static inline int32_t pdHostIclPlan(int32_t cur, uint32_t offerMa, int32_t last) {
    if (cur <= 0 || offerMa == 0u) return 0;
    const uint32_t offer = (offerMa < kHostMinMa) ? kHostMinMa : offerMa;
    const int32_t want = static_cast<int32_t>((offer > kPdHostMaxMa ? kPdHostMaxMa : offer) * 1000u);
    if (cur > static_cast<int32_t>(offer * 1000u)) return want;
    if (cur >= want || (last == want && cur > static_cast<int32_t>(kHostMinMa * 1000u))) return 0;
    return want;
}

// Battery current for a computer port, uA, from fccmax-ma-lv; 0 leaves it alone. Above 39 C computeBuckThermalLimit() sets it.
static inline int32_t pdHostFccUa(int32_t batCentiC) {
    if (batCentiC < 0 || batCentiC > 3900) return 0;
    return (batCentiC < 500) ? 700000 : 2200000;
}

// The firmware has gone back to its own limits: it reports 500 mA or less although more was written here.
static inline bool pdHostWasReset(int32_t cur, int32_t last) {
    return cur > 0 && cur <= static_cast<int32_t>(kHostMinMa * 1000u) && last > static_cast<int32_t>(kHostMinMa * 1000u);
}

enum HostIclDrop : uint8_t {
    kHostIclKeep = 0,   // not known: look again in the next round
    kHostIclLower = 1,  // write 500 mA, then forget
    kHostIclForget = 2,
};
// What becomes of the input limit written for a computer once another port type is seen. A wall charger gets its own.
static inline HostIclDrop hostIclDrop(bool lower, bool readOk, int32_t cur) {
    if (!lower) return kHostIclForget;
    if (!readOk) return kHostIclKeep;
    return cur > static_cast<int32_t>(kHostMinMa * 1000u) ? kHostIclLower : kHostIclForget;
}

// Battery current and voltage limit of the main charger. What the firmware has is known only after it accepted a write, and no
// longer after an unplug, a change of the port type or a reset. A limit written once is kept up from then on, so that no value for
// a computer or for the heat stays behind on the next charger.
constexpr uint32_t kBuckRetryRounds = 20u; // worker rounds of 500 ms or more after a refused write
enum : uint32_t { kBuckWriteFv = 1u, kBuckWriteFcc = 2u };

struct BuckLimits {
    bool     capped = false;
    uint32_t port = 0u;        // last known charger type
    int32_t  wantFccUa = -1;   // -1 = never written here: the firmware's own value stands
    int32_t  wantFvMv = -1;
    int32_t  fccUa = -1;       // accepted by the firmware, -1 = not known
    int32_t  fvMv = -1;
    uint32_t wait = 0u;
};

static inline void buckLimitsUnknown(BuckLimits &b) {
    b.fccUa = b.fvMv = -1;
    b.wait = 0u;
}

static inline void buckLimitsUnplug(BuckLimits &b) {
    b.capped = false;
    b.port = 0u;
    buckLimitsUnknown(b);
}

static inline void buckLimitsPort(BuckLimits &b, uint32_t chgType) {
    if (chgType == b.port) return;
    b.port = chgType;
    buckLimitsUnknown(b);
}

static inline void buckLimitsWant(BuckLimits &b, int32_t fccUa, int32_t fvMv) {
    if (fccUa != b.wantFccUa || fvMv != b.wantFvMv) b.wait = 0u;
    b.wantFccUa = fccUa;
    b.wantFvMv = fvMv;
}

// For every port but a PD charger, which has computePdBuckPlan(). The voltage is always written: left alone, the firmware goes
// above 4500 mV. The battery driver takes its own reduction off this value before it goes out.
static inline void buckLimitsPlan(BuckLimits &b, int32_t batCentiC, bool screenOn) {
    BuckThermalLimit lim = computeBuckThermalLimit(batCentiC, screenOn, b.capped);
    // From 39 to 41 C a cap goes on with the values of 41 C: a jump from the heat or the cold must not keep 0 A here.
    if (lim.capped && !lim.apply) lim = computeBuckThermalLimit(4100, screenOn, true);
    int32_t fcc = b.wantFccUa, fv = b.wantFvMv;
    b.capped = lim.capped;
    if (lim.capped) {
        fcc = lim.fccUa;
        fv = lim.fvMv;
    } else {
        // Without a cap the current of 39 C is good up to 41 C.
        if (b.port == kChgTypePdSdp) fcc = pdHostFccUa(batCentiC > 3900 ? 3900 : batCentiC);
        else if (fcc >= 0) fcc = buckNormalFccUa(batCentiC);
        if (fv >= 0 || b.port != 0u || batCentiC >= 3500) fv = buckNormalFvMv(batCentiC, fv);
    }
    buckLimitsWant(b, fcc, fv);
}

// Nothing raises 0 A again without the worker. The charging switch keeps the battery safe at the temperatures that need it.
static inline bool buckLimitsRelease(BuckLimits &b) {
    if (b.wantFccUa != 0) return false;
    buckLimitsWant(b, buckNormalFccUa(0), b.wantFvMv);
    return true;
}

// The writes that are due in this round, voltage first.
static inline uint32_t buckLimitsDue(BuckLimits &b) {
    const uint32_t due = (b.wantFvMv >= 0 && b.wantFvMv != b.fvMv ? kBuckWriteFv : 0u) |
                         (b.wantFccUa >= 0 && b.wantFccUa != b.fccUa ? kBuckWriteFcc : 0u);
    if (due != 0u && b.wait != 0u) {
        --b.wait;
        return 0u;
    }
    return due;
}

static inline void buckLimitsDone(BuckLimits &b, uint32_t write, bool ok) {
    int32_t &has = (write == kBuckWriteFv) ? b.fvMv : b.fccUa;
    has = !ok ? -1 : (write == kBuckWriteFv) ? b.wantFvMv : b.wantFccUa;
    if (!ok) b.wait = kBuckRetryRounds;
}

// The worker thread. `armed` is set before `running` is taken and looked at again after it is given back, so that a level set
// while the old worker leaves is served by one of the two.
static inline bool workerTake(volatile uint32_t *running) {
    return __atomic_exchange_n(running, 1u, __ATOMIC_SEQ_CST) == 0u;
}
static inline bool workerLeave(volatile uint32_t *running, const volatile uint32_t *armed) {
    __atomic_store_n(running, 0u, __ATOMIC_SEQ_CST);
    return __atomic_load_n(armed, __ATOMIC_SEQ_CST) == 0u || !workerTake(running);
}

static inline PdSelection selectBestPdProfile(const uint32_t pdos[kPpsMaxPdos], uint32_t count) {
    PdSelection sel = {};
    sel.fixedMv = 5000u;
    if (!pdos || count == 0u) return sel;
    const uint32_t n = (count > kPpsMaxPdos) ? kPpsMaxPdos : count;
    uint16_t best5vMa = 0u, best9vMa = 0u, best12vMa = 0u;
    bool bestPpsIs11v = false;
    for (uint32_t i = 0u; i < n; ++i) {
        if (pdos[i] == 0u) continue;
        const PdoInfo p = decodePdo(pdos[i]);
        if (p.type == 0u && p.maxMa >= 1000u) {
            if (p.maxMv == 5000u && p.maxMa > best5vMa) best5vMa = p.maxMa;
            else if (p.maxMv == 9000u && p.maxMa > best9vMa) best9vMa = p.maxMa;
            else if (p.maxMv == 12000u && p.maxMa > best12vMa) best12vMa = p.maxMa;
        } else if (p.type == 3u && p.minMv <= 5000u && p.maxMv >= 10000u && p.maxMa >= 2000u) {
            // Prefer 11V-class PPS APDO (<= 11.5V hardware cap) over 20V-class APDO.
            const bool is11v = (p.maxMv <= 11500u);
            const uint16_t cappedMa = (p.maxMa > kPpsHardMaxMa)
                ? static_cast<uint16_t>(kPpsHardMaxMa) : p.maxMa;
            const bool better = !sel.hasPps ||
                                (is11v && !bestPpsIs11v) ||
                                (is11v == bestPpsIs11v && cappedMa > sel.ppsMaxMa);
            if (better) {
                sel.hasPps = true;
                sel.ppsIdx = static_cast<uint8_t>(i);
                sel.ppsMinMv = p.minMv;
                sel.ppsMaxMv = p.maxMv;
                sel.ppsMaxMa = cappedMa;
                bestPpsIs11v = is11v;
            }
        }
    }
    if (best9vMa > 0u) {
        sel.hasFixedHv = true;
        sel.fixedMv = 9000u;
        sel.fixedMaxMa = (best9vMa > 3000u) ? 3000u : best9vMa;
    } else if (best12vMa > 0u) {
        sel.hasFixedHv = true;
        sel.fixedMv = 12000u;
        sel.fixedMaxMa = (best12vMa > 3000u) ? 3000u : best12vMa;
    } else if (best5vMa > 0u) {
        sel.fixedMv = 5000u;
        sel.fixedMaxMa = (best5vMa > 3000u) ? 3000u : best5vMa;
    }
    return sel;
}

// A PD charger with fixed voltages, the stock driver's rules: 13.5 W and never more than 2 A from the charger ("oplus_spec,input-power-mw",
// "oplus_spec,pd-iclmax-ma", oplus_chg_wired.c:655-664): 2 A at 5 V, 1.5 A at 9 V, 1.125 A at 12 V.
constexpr uint32_t kPdInputMw = 13500u, kPdMaxMa = 2000u;
// The input limit, uA, for the voltage the charger was asked for (`busMv`, 0 for 5 V).
static inline int32_t pdFixedIclUa(int32_t iclUa, uint32_t busMv) {
    const uint32_t mv = busMv >= 5000u ? busMv : 5000u;
    const uint32_t byPower = kPdInputMw * 1000u / mv;
    const int32_t cap = static_cast<int32_t>((byPower < kPdMaxMa ? byPower : kPdMaxMa) * 1000u);
    return iclUa > cap ? cap : iclUa;
}

// 5 V as soon as the battery has 4.5 V ("oplus_spec,vbatt_pdqc_to_5v_thr", oplus_chg_wired.c:1488-1499). The stock driver raises the voltage
// again only for another reason; here the battery has to be below 4.3 V first. nearFull: the battery had 4.5 V; 0 = no reading, as before.
constexpr uint32_t kPdFullMv = 4500u, kPdAgainMv = 4300u;
static inline bool pdNearFullStep(bool &nearFull, uint32_t vbatMv) {
    if (vbatMv != 0u) nearFull = vbatMv >= (nearFull ? kPdAgainMv : kPdFullMv);
    return nearFull;
}

struct PdBuckPlan {
    bool     enableCharging; // true -> ensure kPropOutputSusp = 1
    uint16_t fixedPdMv;      // 5000, 9000, or 12000
    int32_t  iclUa;          // 1000000..3000000
    int32_t  fccUa;          // 0..3300000
    int32_t  fvMv;           // 4130..4490
};

static inline PdBuckPlan computePdBuckPlan(const PdSelection &sel, int32_t batCentiC,
                                           bool screenOn, uint32_t armedLevel,
                                           bool limitPaused, int32_t lastFvMv = 0) {
    PdBuckPlan p = {};
    if (limitPaused || batCentiC < 0 || batCentiC >= 5300) {
        p.enableCharging = false;
        p.fixedPdMv = 5000u;
        p.iclUa = 2000000;
        p.fccUa = 0;
        p.fvMv = 4130;
        return p;
    }
    p.enableCharging = true;
    uint32_t iclMa = (sel.fixedMaxMa >= 1000u) ? sel.fixedMaxMa : 2000u;
    if (iclMa > 3000u) iclMa = 3000u;
    if (armedLevel > 0u && armedLevel * 100u < iclMa) {
        iclMa = (armedLevel * 100u < 1000u) ? 1000u : (armedLevel * 100u);
    }
    if (batCentiC >= 4500) {
        p.fixedPdMv = 5000u;
        p.iclUa = static_cast<int32_t>((iclMa > 2000u ? 2000u : iclMa) * 1000u);
        p.fccUa = screenOn ? 1000000 : 2000000;
        p.fvMv = 4130;
    } else if (batCentiC >= 4300) {
        p.fixedPdMv = (armedLevel > 0u && sel.hasFixedHv) ? sel.fixedMv : 5000u;
        p.iclUa = static_cast<int32_t>(iclMa * 1000u);
        p.fccUa = screenOn ? 1500000 : 2000000;
        p.fvMv = 4470;
    } else if (batCentiC >= 4100) {
        p.fixedPdMv = (armedLevel > 0u && sel.hasFixedHv) ? sel.fixedMv : 5000u;
        p.iclUa = static_cast<int32_t>(iclMa * 1000u);
        p.fccUa = screenOn ? 2000000 : 2500000;
        p.fvMv = 4470;
    } else {
        p.fixedPdMv = (armedLevel > 0u && sel.hasFixedHv) ? sel.fixedMv : 5000u;
        p.iclUa = static_cast<int32_t>(iclMa * 1000u);
        p.fccUa = buckNormalFccUa(batCentiC);
        p.fvMv = buckNormalFvMv(batCentiC, lastFvMv);
    }
    return p;
}

static inline uint32_t ppsAlignMv(uint32_t mv) {
    return (mv / kPpsStepMv) * kPpsStepMv;
}

static inline uint32_t ppsAlignMa(uint32_t ma) {
    return (ma / kPpsStepMa) * kPpsStepMa;
}

static inline uint32_t ppsClampMv(uint32_t mv, uint32_t floorMv, uint16_t ppsMinMv, uint16_t ppsMaxMv) {
    uint32_t lo = (ppsMinMv > floorMv) ? static_cast<uint32_t>(ppsMinMv) : floorMv;
    uint32_t hi = (ppsMaxMv < kPpsHardMaxMv) ? static_cast<uint32_t>(ppsMaxMv) : kPpsHardMaxMv;
    if (lo > hi) lo = hi;
    if (mv < lo) mv = lo;
    if (mv > hi) mv = hi;
    return ppsAlignMv(mv);
}

static inline uint32_t ppsComputePrePosMv(uint32_t vbatMv, uint16_t ppsMinMv, uint16_t ppsMaxMv) {
    const uint32_t want = 2u * vbatMv + 200u;
    const uint32_t floorMv = (2u * vbatMv > 6400u) ? (2u * vbatMv) : 6400u;
    return ppsClampMv(want, floorMv, ppsMinMv, ppsMaxMv);
}

static inline bool ppsIsPrePosReady(uint32_t cpVbusMv, uint32_t vbatMv) {
    const uint32_t twoVbat = 2u * vbatMv;
    return cpVbusMv >= (twoVbat + 80u) && cpVbusMv <= (twoVbat + 450u);
}

static inline uint32_t ppsAdjustPrePosMv(uint32_t curReqMv, uint32_t cpVbusMv, uint32_t vbatMv,
                                         uint16_t ppsMinMv, uint16_t ppsMaxMv) {
    const uint32_t targetVbus = 2u * vbatMv + 220u;
    uint32_t next = curReqMv;
    if (cpVbusMv < 2u * vbatMv + 80u) {
        uint32_t diff = targetVbus - cpVbusMv;
        if (diff > 200u) diff = 200u;
        if (diff < 40u) diff = 40u;
        next = curReqMv + diff;
    } else if (cpVbusMv > 2u * vbatMv + 450u) {
        uint32_t diff = cpVbusMv - targetVbus;
        if (diff > 200u) diff = 200u;
        if (diff < 40u) diff = 40u;
        next = (curReqMv > diff) ? (curReqMv - diff) : 0u;
    }
    return ppsClampMv(next, 6400u, ppsMinMv, ppsMaxMv);
}

static inline void ppsRegStep(uint32_t curReqMv, uint32_t totalIbusMa, uint32_t targetIbusMa,
                              uint32_t vbatMv, uint32_t vbatCutoffMv,
                              uint16_t ppsMinMv, uint16_t ppsMaxMv, uint16_t pdoMaxMa,
                              uint32_t *outNewReqMv, uint32_t *outNewReqMa) {
    uint32_t nextMv = curReqMv;
    if (vbatMv >= vbatCutoffMv) {
        nextMv = (curReqMv > 40u) ? (curReqMv - 40u) : 0u;
    } else if (totalIbusMa > targetIbusMa + 350u) {
        nextMv = (curReqMv > 80u) ? (curReqMv - 80u) : 0u;
    } else if (totalIbusMa > targetIbusMa + 120u) {
        nextMv = (curReqMv > 20u) ? (curReqMv - 20u) : 0u;
    } else if (totalIbusMa + 400u < targetIbusMa && vbatMv + 30u < vbatCutoffMv) {
        nextMv = curReqMv + 60u;
    } else if (totalIbusMa + 120u < targetIbusMa && vbatMv + 20u < vbatCutoffMv) {
        nextMv = curReqMv + 20u;
    }
    const uint32_t floorMv = (2u * vbatMv > 6400u) ? (2u * vbatMv) : 6400u;
    nextMv = ppsClampMv(nextMv, floorMv, ppsMinMv, ppsMaxMv);

    uint32_t maxCap = (pdoMaxMa < kPpsHardMaxMa) ? static_cast<uint32_t>(pdoMaxMa) : kPpsHardMaxMa;
    uint32_t nextMa = targetIbusMa + 300u;
    if (nextMa < 1500u) nextMa = 1500u;
    if (nextMa > maxCap) nextMa = maxCap;
    nextMa = ppsAlignMa(nextMa);
    if (nextMa < 1500u && maxCap >= 1500u) nextMa = 1500u;

    if (outNewReqMv) *outNewReqMv = nextMv;
    if (outNewReqMa) *outNewReqMa = nextMa;
}

// ---- Too much current ----
// The PPS regulator takes an answer for granted; an adapter that does not follow keeps its current. The limits for the battery current are
// the stock ones: "oplus,pps_ibat_over_third" 11400 mA, and 13600 mA for the maker's own charger, looked at once
// a second, eight times in a row (oplus_chg_ufcs.c:4521, 4547-4560). A battery that is emptied by 3 A while it should charge: the same (4565).
constexpr int32_t  kPpsMaxIbatMa       = 11400;
constexpr int32_t  kSvoocMaxIbatMa     = 13600;
constexpr int32_t  kDirectMinIbatMa    = -3000;
constexpr uint32_t kDirectOverMs       = 8000u;
constexpr uint32_t kDirectOverMarginMa = 500u;

struct DirectOver { uint32_t busMs, battMs; };
enum DirectOverWhat : uint8_t { kOverNone = 0, kOverBus, kOverBattery };

// targetMa 0: the adapter sets the input current, only the battery's is looked at.
static inline DirectOverWhat directOverStep(DirectOver &o, uint32_t ibusMa, uint32_t targetMa, int32_t ibatMa, int32_t maxIbatMa, uint32_t dtMs) {
    if (dtMs > 1000u) dtMs = 1000u;       // one look counts for a second at most
    o.busMs  = targetMa != 0u && ibusMa > targetMa + kDirectOverMarginMa ? o.busMs + dtMs : 0u;
    o.battMs = ibatMa > maxIbatMa || ibatMa < kDirectMinIbatMa ? o.battMs + dtMs : 0u;
    return o.battMs >= kDirectOverMs ? kOverBattery : o.busMs >= kDirectOverMs ? kOverBus : kOverNone;
}

// ---- Does the charging thread still live? ----
// It takes the charger's input away for a session and gives it back. The battery driver's loop counts how long the thread has shown no sign
// of life meanwhile. A look counts two seconds at most: a clock that has jumped over a sleep is no silence.
constexpr uint32_t kQuietMs = 10000u, kQuietLookMs = 2000u;
struct Quiet {
    uint64_t lookAt;
    uint32_t beat, ms;
    uint32_t most;         // the longest silence so far
    bool     on;
};
// watch: only now it matters. True after ten seconds, and again after every further ten.
static inline bool quietTooLong(Quiet &q, bool watch, uint32_t beat, uint64_t now) {
    const uint64_t gap = now - q.lookAt;
    const bool begins = watch && !q.on;
    q.lookAt = now;
    q.on = watch;
    if (!watch || begins || beat != q.beat) {
        q.beat = beat;
        q.ms = 0u;
        return false;
    }
    q.ms += gap < kQuietLookMs ? static_cast<uint32_t>(gap) : kQuietLookMs;
    if (q.ms > q.most) q.most = q.ms;
    if (q.ms < kQuietMs) return false;
    q.ms = 0u;
    return true;
}

// The charger of a thread that hangs, put in order by the battery driver: the firmware hears that the pumps are over (their own watchdog has
// stopped them), a raised PD voltage goes back to 5 V, and the input returns last, once VBUS is seen below 6 V or after two seconds.
constexpr int32_t  kHandBackLowMv  = 6000;
constexpr uint32_t kHandBackWaitMs = 2000u;
struct HandBack {
    bool     due;
    bool     raised;       // the thread has asked for more than 5 V
    uint8_t  inputs;       // the input is given back in three looks in a row: a message can be lost
    uint64_t toldAt;       // 0 = not yet
};
enum HandBackStep : uint8_t { kHandBackNone = 0, kHandBackTell, kHandBackWait, kHandBackInput };
static inline HandBackStep handBackStep(HandBack &h, int32_t vbusMv, uint64_t vbusAt, uint64_t now) {
    if (!h.due) return kHandBackNone;
    if (h.toldAt == 0u) {
        h.toldAt = now != 0u ? now : 1u;
        return kHandBackTell;
    }
    if (h.inputs == 0u && h.raised && now - h.toldAt < kHandBackWaitMs && !(vbusAt > h.toldAt && vbusMv < kHandBackLowMv)) return kHandBackWait;
    if (++h.inputs >= 3u) h = {};
    return kHandBackInput;
}

} // namespace opd2515_fastchg

#endif // OPD2515_FASTCHG_PROTO_H
