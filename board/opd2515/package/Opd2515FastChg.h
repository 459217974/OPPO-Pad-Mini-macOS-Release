// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): Public C hooks for Fast Charging driver
// (Phase C0-S1 read-only probe + Phase C1 Fixed PD + future S2 SuperVOOC 67W / PPS 55W).
#ifndef OPD2515_FASTCHG_H
#define OPD2515_FASTCHG_H

#include <stdint.h>

#ifdef __cplusplus
namespace opd2515_watch { struct BatterySample; }
extern "C" void opd2515_battery_get_sample(opd2515_watch::BatterySample *out);
#endif

#ifdef __cplusplus
extern "C" {
#endif

// Register reset hook and initialize static state (strictly zero boot-time MMIO/I2C writes).
void opd2515_fastchg_init(void);

// Handle `s6 chg ...` subcommands. Returns 1 if handled, 0 otherwise.
int opd2515_fastchg_handle_s6_cmd(const char *arg);

// Synchronous emergency restore called on reboot/shutdown/panic.
void opd2515_fastchg_emergency_restore(void);

// 1: the system goes to sleep. Ends a charging session, waits for that up to 5 s, and none begins any more. 0 when all is at rest, -1 when not.
// 0: the sleep is over. In a dark wake none begins either.
int opd2515_fastchg_sleep(int on);

// Called by the battery driver's loop. Not 0: the charging thread hangs with the charger's input off, and from now on it does nothing any more;
// 2: it had also asked a PD charger for more than 5 V. Always 0 unless kern.opd2515.charge_rescue is 1.
uint32_t opd2515_fastchg_watch(void);
uint32_t opd2515_fastchg_rescue_get(void);
void opd2515_fastchg_rescue_set(uint32_t on);

// The switches of the charging code under kern.opd2515, 0 or 1 each.
enum OpdChargeSwitch {
    kOpdChargeGuards = 0,   // charge_guards, 1 unless somebody writes 0: what the driver has told the pumps and the firmware counts once it is seen
    kOpdBadCableHold,       // bad_cable_hold, 0: after an adapter has called the cable bad, no SuperVOOC until its power goes away
    kOpdPlainBoost,         // plain_charger_boost, 0: up to 2 A from a plain 5 V wall charger
    kOpdChargeSwitches
};
uint32_t opd2515_fastchg_switch_get(uint32_t which);
void opd2515_fastchg_switch_set(uint32_t which, uint32_t on);

// The battery driver lowered or restored the voltage limit, or ended charging (stop: 1 full, 2 over-voltage). Goes to the log.
void opd2515_fastchg_log_charge_end(uint32_t stop, int32_t loweredMv, int32_t fvMv, int32_t vbatMv, int32_t ibatMa,
                                    int32_t inputMa, int32_t inputLimitMa, int32_t centiC, uint32_t socPct, uint32_t asleep);

// Shared mutex-protected WAS4783@0x42 I2C arbiter (TLMM GPIO 52/53).
// FastChg exclusively owns 0x04/0x05 mask 0x98 (USB/VOOC D+/D-);
// DisplayPort AUX exclusively owns 0x04/0x05 mask 0x60 (SBU1/SBU2, OPD2515 0x6548 flipped).
int opd2515_was4783_read_regs(uint8_t *r00, uint8_t *r04, uint8_t *r05,
                              uint8_t *r06, uint8_t *r07);
int opd2515_was4783_set_dp_aux(int enable, int reverseOrient, uint8_t *outSt1);

// Bridge hooks exposed by Opd2515Battery.cpp (SOCCP PMIC_RTR_SOCCP_APPS).
int  opd2515_battery_soccp_get_ro(uint32_t prop);
int  opd2515_battery_soccp_set(uint32_t prop, int32_t val);
// The next answer to a setting of `prop` counts in outSetSeq below, no other one. Returns that count as it is now.
uint32_t opd2515_battery_expect_set(uint32_t prop);
// 1 once the firmware has confirmed that the charger's input is off, and nothing else was said to it since.
uint32_t opd2515_battery_input_is_off(void);
int  opd2515_battery_req_pdo_ro(void);
int  opd2515_battery_get_soccp_last(uint32_t prop, int32_t *outVal, int32_t *outRes);
void opd2515_battery_get_soccp_seqs(uint32_t *outGetSeq, uint32_t *outSetSeq,
                                    int32_t *outSetRes, uint32_t *outSetLen,
                                    uint32_t *outPdoSeq);
void opd2515_battery_get_raw_status(int32_t *outBatStatus, int32_t *outRawUsbType,
                                    uint32_t *outValidMask);
int  opd2515_battery_get_pdo_cache(uint32_t outPdos[7], uint32_t *outCount,
                                   uint32_t *outVmax, uint32_t *outImax);
void opd2515_battery_set_fastchg_info(uint32_t active, uint32_t vbusMv, uint32_t ibusMa);
uint32_t opd2515_battery_get_chg_limit_paused(void);
int  opd2515_battery_get_soccp_temp(int32_t *outCentiC);
// While on, everything a session goes by is read every 500 ms instead of every 5 s.
void opd2515_battery_set_fast_poll(uint32_t on);
void opd2515_battery_set_pumps(uint32_t on);

#ifdef __cplusplus
}
#endif

#endif // OPD2515_FASTCHG_H
