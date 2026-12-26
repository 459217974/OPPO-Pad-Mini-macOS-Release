// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): Unified Kernel Telemetry & Pluggable
// Hardware Subsystem Registry (`hw.opd2515.*` sysctl + `sys health` console).
//
// Strictly read-only, non-blocking, and zero-observer-effect:
//   - Never performs blocking I2C/SPI/QMI/GLINK waits inside sysctl callbacks.
//   - Never wakes sleeping GPU (IFPC) or Bluetooth (IBS) hardware.
//   - Throttles TSENS-v2 MMIO reads to >= 500 ms (unless forceTsens != 0).
//   - Keeps all large structs in static BSS (never on kernel stack, Gate A <= 512 B).

#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IORegistryEntry.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSString.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
}

#include "Opd2515AuxProto.h"
#include "Opd2515HwMon.h"
#include "Opd2515IdleDisplay.h"
#include "Opd2515Flash.h"
#include "Opd2515PowerProto.h"
#include "Opd2515Rproc.h"
#include "Opd2515RprocProto.h"
#include "Opd2515Sensors.h"
#include "Opd2515Usb.h"
#include "Opd2515Dp.h"
#include "Opd2515FastChg.h"
#include "Opd2515Wifi.h"
#include "Opd2515WifiDiagProto.h"
#include "Opd2515WifiAwdlBridge.h"
#include "Opd2515UfsQueue.h"

extern "C" {
void     sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
uint64_t sm8845_usbcon_klog_info(uint32_t *out_cap);
uint32_t sm8845_usbcon_klog_copy_at(uint64_t start_off, char *dst, uint32_t len, uint64_t *out_next);

uint32_t opd2515_thermal_get_tsens_flat(int16_t out[49], uint32_t maxAgeMs);
void     opd2515_thermal_get_cpu_state(uint32_t *outPerfMhz, uint32_t *outPrimeMhz,
                                       uint8_t *outGovOn, uint8_t *outPressure,
                                       uint32_t *outDdrKbps);
uint32_t opd2515_thermal_get_profile(void);
int      opd2515_thermal_set_profile(uint32_t p);
uint32_t opd2515_thermal_get_reported_level(void);
bool     opd2515_low_power_active(void);
void     opd2515_low_power_set(bool on);
extern volatile uint32_t opd2515_dark_busy_boost;
extern volatile uint32_t opd2515_cpu_disk;
uint32_t opd2515_cpu_wall_get(void);
int      opd2515_cpu_wall_set(uint32_t mode);
void     opd2515_cpu_wall_format(char *buf, uint32_t cap);
extern volatile uint32_t opd2515_sleep_charge_retry;
extern volatile uint32_t opd2515_sleep_battery_settle;
extern volatile uint32_t opd2515_sleep_battery_mute;
void     opd2515_wakes_format(char *buf, uint32_t cap);
extern volatile uint32_t opd2515_disp_cold;
int      opd2515_dispcold_test(uint32_t cycles, uint32_t holdMs);
void     opd2515_dispcold_format(char *buf, uint32_t cap);
extern volatile uint32_t opd2515_wifi_sleep_dtim;
extern volatile uint32_t opd2515_deep_sleep_parts, opd2515_deep_sleep_guard, opd2515_deep_sleep_net;
int      opd2515_deep_sleep_get(void);
int      opd2515_deep_sleep_set(uint32_t on);
void     opd2515_deep_format(char *buf, uint32_t cap);
extern volatile uint32_t opd2515_poll_grid;
extern volatile uint32_t opd2515_poll_grid_enters;
extern volatile uint32_t opd2515_thermal_blind;
extern volatile uint32_t opd2515_thermal_blind_seen;
uint32_t opd2515_ddr_get_auto(void);
int      opd2515_ddr_set_auto(uint32_t on);
uint32_t opd2515_psci_idle_get_mode(void);
void     opd2515_psci_idle_get_stats(uint64_t *wfi_cnt, uint64_t *c4_cnt, uint64_t *cl5_cnt, uint64_t *ss3_cnt,
                                     uint64_t *wfi_ns, uint64_t *c4_ns, uint64_t *cl5_ns, uint64_t *ss3_ns,
                                     uint64_t *fails, uint64_t *ui_skips, int32_t *last_err, uint32_t *osi);

void     opd2515_gpu_get_telemetry(Opd2515GpuTelemetry *out);
uint32_t opd2515_gpu_recover_get(void);
int      opd2515_gpu_recover_set(uint32_t on);
uint32_t opd2515_gpu_share_get(void);
bool     opd2515_gpu_share_set(uint32_t jobs);
bool     opd2515_gpu_frame_fence_get(void);
void     opd2515_gpu_frame_fence_set(bool on);
void     opd2515_gpu_share_format(char *buf, size_t cap);
int      opd2515_gpu_recover_inject(uint32_t what);
void     opd2515_gpu_recover_format(char *buf, size_t cap);
uint32_t opd2515_agx_lazy_mb(void);
void     opd2515_agx_set_lazy_mb(uint32_t mb);
int      opd2515_agx_nm_set(const char *names);
void     opd2515_agx_nm_get(char *buf, size_t cap);
void     opd2515_agx_nm_status(char *buf, size_t cap);
void     opd2515_agx_cpulock_status(char *buf, size_t cap);
extern volatile uint32_t vt_host_encoder_props;
extern volatile uint32_t vt_host_size_change;
extern volatile uint32_t vt_host_lost_frame;
extern volatile uint32_t vt_host_keep;
void     opd2515_dpu_get_telemetry(Opd2515DpuTelemetry *out);
uint32_t opd2515_dpu_get_fps(void);
uint32_t opd2515_dpu_get_panel_fps(void);
uint32_t opd2515_dpu_auto_refresh_get(void);
bool     opd2515_dpu_auto_refresh_set(uint32_t mode);
uint32_t opd2515_dpu_auto_refresh_get_idle_ms(void);
bool     opd2515_dpu_auto_refresh_set_idle_ms(uint32_t ms);
void     opd2515_dpu_auto_refresh_format(char *buf, uint32_t cap);
bool     opd2515_dpu_fps_check_run(void);
uint32_t opd2515_dpu_fps_check_get(void);
void     opd2515_dpu_fps_check_format(char *buf, uint32_t cap);
bool     opd2515_dpu_fault_keep_get(void);
void     opd2515_dpu_fault_keep_set(bool on);
bool     opd2515_dpu_fault_inject(uint32_t flips, bool external);
void     opd2515_dpu_fault_format(char *buf, uint32_t cap);
bool     opd2515_dpu_panel_mask_get(void);
int      opd2515_dpu_panel_mask_set(bool on);
void     opd2515_dpu_panel_mask_format(char *buf, uint32_t cap);
uint32_t opd2515_fb_perf_get_snapshot(uint16_t *outFpsX10, uint16_t *outDistinctFpsX10,
                                      uint32_t *outP50Us, uint32_t *outP99Us,
                                      uint32_t *outIn2p95Us, uint32_t *outScanOvl);
uint32_t opd2515_fb_perf_get_mode(void);
void     opd2515_fb_perf_set_mode(uint32_t mode);
extern volatile uint32_t opd2515_touch_rotation;

void     opd2515_battery_get_telemetry(Opd2515BatteryTelemetry *out);
void     opd2515_battery_get_charge_limit(uint8_t *outOn, uint8_t *outPct, uint8_t *outPaused);
void     opd2515_battery_set_charge_limit(int enable, uint32_t limitPct);
uint32_t opd2515_battery_get_charge_gap(void);
int      opd2515_lpm_watchdog(int want);
void     opd2515_battery_set_charge_gap(uint32_t pct);

int      opd2515_sensors_get_telemetry(int32_t outAccelMmS2[3], int8_t *outOrient,
                                       uint8_t *outAlsOn, int32_t *outAlsLux,
                                       uint8_t *outHallOn, uint8_t *outHallClosed);
int      opd2515_sensors_set_als_enable(int enable);
int      opd2515_sensors_set_hall_enable(int enable);
uint32_t opd2515_idle_sleep_get_mode(void);
bool     opd2515_idle_sleep_set_mode(uint32_t mode);
int32_t  opd2515_idle_sleep_display_state(void);
void     opd2515_idle_sleep_on_display(bool on);
uint32_t opd2515_sleep_alarm_get(void);
void     opd2515_sleep_alarm_set(uint32_t sec);
uint32_t opd2515_buttons_get_long_press(void);
void     opd2515_buttons_set_long_press(uint32_t on);
int      opd2515_touch_pen_get_hold(void);
int      opd2515_touch_pen_set_hold(int on);
void     opd2515_touch_pen_format(char *buf, uint32_t size);

uint32_t opd2515_wifi_get_cb_fsr(void);
uint32_t opd2515_apps_smmu_read_cb_fsr(uint32_t bank);
void     opd2515_wifi_get_err_stats(uint64_t *outTxDrop, uint64_t *outRxErr);
bool     opd2515_wifi_get_auto_rejoin(void);
void     opd2515_wifi_set_auto_rejoin(bool on);
int      opd2515_wifi_get_link_quality(void);
void     opd2515_wifi_set_link_quality(int on);
int      opd2515_bt_get_le_reset(void);
void     opd2515_bt_set_le_reset(int on);
extern volatile uint32_t opd2515_usbnet_lazy;
extern "C" uint32_t sm8845_usbnet_get_depth(void);
extern "C" int sm8845_usbnet_set_depth(uint32_t depth);

void     opd2515_bt_get_hwmon(uint8_t *outUp, uint8_t *outOpen, uint8_t *outFailed,
                              uint8_t *outIbsOn, uint32_t *outIbsSleepPct,
                              uint32_t *outHostCmds, uint32_t *outChipEvts,
                              uint32_t *outDrops, uint32_t *outScoTx, uint32_t *outScoRx);

void     opd2515_video_get_hwmon(uint8_t *outReady, uint8_t *outPowered, uint8_t *outSuspended,
                                 uint32_t *outDecSessions, uint32_t *outEncSessions,
                                 uint64_t *outFramesOut, uint64_t *outErrors, uint32_t *outCbFsr);
uint32_t opd2515_video_get_cb_faults(void);

void     opd2515_audio_get_hwmon(uint32_t *outClients, uint32_t *outRunning,
                                 uint8_t *outSpkActive, uint8_t *outMicActive,
                                 uint32_t *outRate, uint64_t *outBadSel);

void     opd2515_touch_get_hwmon(uint8_t *outReady, uint32_t *outMode,
                                 uint32_t *outFrames, uint32_t *outSpiErr,
                                 uint32_t *outSpiKhz, uint32_t *outPalmRejects);

extern volatile uint64_t opd2515_ufs_iokit_reads;
extern volatile uint64_t opd2515_ufs_iokit_bytes;
extern volatile uint32_t opd2515_ufs_iokit_read_errors;
void     sm8845_ufs_store_stats(uint64_t *writes, uint64_t *blocks, uint64_t *syncs);
void     sm8845_ufs_get_io_stats(OpdUfsIoStats *out);
extern volatile uint32_t native_data_write_latched;
extern volatile uint64_t native_data_persist_errors;
int      sm8845_ufs_esp_get_info(uint64_t *first_lba, uint64_t *blocks, int *rw_active, uint32_t *lease_rem_sec);
int      sm8845_ufs_esp_set_lease(uint32_t seconds);
int      sm8845_ufs_auto_hibern8_set(uint32_t ms);
uint32_t sm8845_ufs_auto_hibern8_get(void);
int      sm8845_ufs_write_booster_set(int on);
int      sm8845_ufs_write_booster_get(void);
int      sm8845_ufs_spin_set(uint32_t us);
uint32_t sm8845_ufs_spin_get(void);
void     opd2515_esp_notify_rw_changed(void);
uint32_t opd2515_root_read_get(void);
int      opd2515_root_read_set(uint32_t level);
void     opd2515_root_read_format(char *buf, uint32_t cap);
extern volatile uint32_t opd2515_root_volname;
void     opd2515_root_volname_format(char *buf, uint32_t cap);
const char *opd2515_root_policies_get_sha256(void);
const char *opd2515_root_policies_get_content_sha256(void);

void     opd2515_rtc_get_hwmon(uint8_t *outValid, uint64_t *outWallSec,
                               uint32_t *outReadOk, uint32_t *outReadMiss);

void     opd2515_spmi_format_plug(char *out, uint32_t size);
uint32_t opd2515_fastchg_rescue_get(void);
void     opd2515_fastchg_rescue_set(uint32_t on);
void     opd2515_fastchg_get_hwmon(uint32_t *outArmed, uint8_t *outActive,
                                   uint8_t *outMasterOn, uint8_t *outSlaveOn,
                                   int32_t *outVbusMv, int32_t *outIbusMa);

void     opd2515_boot_guard_format_status(char *buf, size_t cap);
const char *opd2515_boot_guard_slot_name(void);
int      opd2515_boot_guard_is_confirmed(void);
int      opd2515_boot_guard_ctl(int op);
const char *opd2515_fw_active_slot_name(void);
}

namespace {

static IOLock                 *gHwMonLock = nullptr;
static bool                    gHwMonInited = false;
static bool                    gSysctlRegistered = false;
static Opd2515HwMonRegistry    gRegistry = {};

// Static BSS scratch buffers (serialized by gHwMonLock) to stay well under Gate A 512 B stack limit.
static Opd2515CoreTelemetryV1  gCoreBuf = {};
static Opd2515SubsysSnapshotV1 gSnapBuf = {};
static Opd2515WifiStatus       gWifiStBuf = {};
static opd_awdl_status         gAwdlStBuf = {};
static Opd2515CoreTelemetryV1  gHealthCore = {};
static char                    gBootSourceCached[16] = {};

static struct sysctl_oid_list  gOpd2515Children = SLIST_HEAD_INITIALIZER(gOpd2515Children);
static struct sysctl_oid       gOidNode = {};
static struct sysctl_oid       gOidTelemetry = {};
static struct sysctl_oid       gOidSubsystems = {};
static struct sysctl_oid       gOidAlsEnable = {};
static struct sysctl_oid       gOidChargeLimit = {};
static struct sysctl_oid       gOidChargeGap = {};
static struct sysctl_oid       gOidWatchdog = {};
static struct sysctl_oid       gOidUfsWb = {};
static struct sysctl_oid       gOidHallEnable = {};
static struct sysctl_oid       gOidIdleSleep = {};
static struct sysctl_oid       gOidMacDisplay = {};
static struct sysctl_oid       gOidSleepAlarm = {};
static struct sysctl_oid       gOidPowerLongPress = {};
static struct sysctl_oid       gOidPenHold = {};
static struct sysctl_oid       gOidPenStatus = {};
static struct sysctl_oid       gOidPlugTemp = {};
static struct sysctl_oid       gOidUfsAh8 = {};
static struct sysctl_oid       gOidUfsSpin = {}, gOidRootRead = {}, gOidRootReadStatus = {};
static struct sysctl_oid       gOidRootVolname = {}, gOidRootVolnameStatus = {};
static struct sysctl_oid       gOidDarkBusy = {};
static struct sysctl_oid       gOidPollGrid = {};
static struct sysctl_oid       gOidPollGridEnters = {};
static struct sysctl_oid       gOidBlind = {};
static struct sysctl_oid       gOidCpuDisk = {};
static struct sysctl_oid       gOidChargeRetry = {};
static struct sysctl_oid       gOidCpuWall = {};
static struct sysctl_oid       gOidCpuWallStatus = {};
static struct sysctl_oid       gOidBlindSeen = {};
static struct sysctl_oid       gOidChargeRescue = {};
static struct sysctl_oid       gOidChargeSwitch[kOpdChargeSwitches] = {};
static struct sysctl_oid       gOidFbPerf = {};
static struct sysctl_oid       gOidRefreshHz = {};
static struct sysctl_oid       gOidAutoRefresh = {};
static struct sysctl_oid       gOidAutoRefreshIdleMs = {};
static struct sysctl_oid       gOidAutoRefreshStatus = {};
static struct sysctl_oid       gOidFpsCheck = {};
static struct sysctl_oid       gOidFpsCheckStatus = {};
static struct sysctl_oid       gOidDpuFaultKeep = {};
static struct sysctl_oid       gOidDpuFaultInject = {};
static struct sysctl_oid       gOidDpuFaultStatus = {};
static struct sysctl_oid       gOidPanelMask = {}, gOidPanelMaskStatus = {};
static struct sysctl_oid       gOidDispCold = {}, gOidDispColdTest = {}, gOidDispColdStatus = {};
static struct sysctl_oid       gOidDeep = {}, gOidDeepParts = {}, gOidDeepGuard = {}, gOidDeepNet = {}, gOidDeepStatus = {}, gOidWifiDtim = {};
static struct sysctl_oid       gOidSleepWakes = {}, gOidBatterySettle = {}, gOidBatteryMute = {};
static struct sysctl_oid       gOidThermalProfile = {};
static struct sysctl_oid       gOidThermalLevel = {};
static struct sysctl_oid       gOidLowPower = {};
static struct sysctl_oid       gOidDdrAuto = {};
static struct sysctl_oid       gOidWifiDiag = {};
static struct sysctl_oid       gOidWifiFault = {};
static struct sysctl_oid       gOidWifiAutoRejoin = {};
static struct sysctl_oid       gOidWifiLinkQuality = {}, gOidBtLeReset = {}, gOidUsbNetLazy = {}, gOidUsbNetDepth = {};
static struct sysctl_oid       gOidUsbOtg = {};
static struct sysctl_oid       gOidUsbIdleTimeout = {};
static struct sysctl_oid       gOidUsbVbusMa = {};
static struct sysctl_oid       gOidUsbStatus = {};
static struct sysctl_oid       gOidBatteryDiag = {};
static struct sysctl_oid       gOidKlogHead = {};
static struct sysctl_oid       gOidKlogSize = {};
static struct sysctl_oid       gOidKlog = {};
static struct sysctl_oid       gOidBuildInfo = {};
static struct sysctl_oid       gOidEspRwLease = {};
static struct sysctl_oid       gOidBootGuard = {};
static struct sysctl_oid       gOidBootGuardConfirm = {};
static struct sysctl_oid       gOidTorchLevel = {};
static struct sysctl_oid       gOidTorchMa = {};
static struct sysctl_oid       gOidTorchStatus = {};
static struct sysctl_oid       gOidDpEnable = {};
static struct sysctl_oid       gOidDpStatus = {};
static struct sysctl_oid       gOidGpuRecover = {}, gOidGpuInject = {}, gOidGpuRecStatus = {}, gOidGpuLazy = {};
static struct sysctl_oid       gOidGpuShare = {};
static struct sysctl_oid       gOidGpuFrameFence = {};
static struct sysctl_oid       gOidGpuShareStatus = {};
static struct sysctl_oid       gOidNmList = {}, gOidNmStatus = {}, gOidCpuLockStatus = {};
static struct sysctl_oid       gOidVtEncProps = {}, gOidVtSizeChange = {}, gOidVtLostFrame = {}, gOidVtKeep = {};
static struct sysctl_oid       gOidIdleEnable = {}, gOidIdleRequest = {}, gOidIdleStatus = {};
static IOLock                 *gIdleStatusLock = nullptr;

static uint64_t hwmonNowMs() {
    uint64_t abstime = mach_absolute_time();
    uint64_t ns = 0u;
    absolutetime_to_nanoseconds(abstime, &ns);
    return ns / 1000000ULL;
}

static void addKvU32(Opd2515SubsysEntryV1 *e, const char *k, uint32_t v, const char *u) {
    char buf[20];
    snprintf(buf, sizeof(buf), "%u", v);
    opd_subsys_add_kv(e, k, buf, u);
}

static void addKvI32(Opd2515SubsysEntryV1 *e, const char *k, int32_t v, const char *u) {
    char buf[20];
    snprintf(buf, sizeof(buf), "%d", v);
    opd_subsys_add_kv(e, k, buf, u);
}

static void addKvU64(Opd2515SubsysEntryV1 *e, const char *k, uint64_t v, const char *u) {
    char buf[20];
    snprintf(buf, sizeof(buf), "%llu", (unsigned long long)v);
    opd_subsys_add_kv(e, k, buf, u);
}

static void addKvDeci(Opd2515SubsysEntryV1 *e, const char *k, int32_t deci, const char *u) {
    char buf[20];
    int32_t a = (deci < 0) ? -deci : deci;
    snprintf(buf, sizeof(buf), "%s%d.%d", (deci < 0) ? "-" : "", a / 10, a % 10);
    opd_subsys_add_kv(e, k, buf, u);
}

// ----------------------------------------------------------------------------
// Built-in 13 Subsystem Read-Only Samplers (all noinline, tiny stack frames)
// ----------------------------------------------------------------------------

__attribute__((noinline))
static void sampleCompute(void *, Opd2515SubsysEntryV1 *e) {
    uint32_t perf = 0, prime = 0, ddr = 0;
    uint8_t gov = 0, press = 0;
    opd2515_thermal_get_cpu_state(&perf, &prime, &gov, &press, &ddr);
    uint32_t idleMode = opd2515_psci_idle_get_mode();
    e->health = (press >= 3u) ? OPD_SUBSYS_HEALTH_WARN : OPD_SUBSYS_HEALTH_OK;
    snprintf(e->summary, sizeof(e->summary), "P %u / X %u MHz · gov=%u p=%u", perf, prime, gov, press);
    addKvU32(e, "perf", perf, "MHz");
    addKvU32(e, "prime", prime, "MHz");
    addKvU32(e, "ddr", ddr / 1000u, "MB/s");
    addKvU32(e, "gov", gov, "");
    addKvU32(e, "pressure", press, "");
    addKvU32(e, "idle_mode", idleMode, "");
}

__attribute__((noinline))
static void sampleGpu(void *, Opd2515SubsysEntryV1 *e) {
    Opd2515GpuTelemetry gt = {};
    opd2515_gpu_get_telemetry(&gt);
    e->smmuFsr = gt.up ? gt.cb0Fsr : OPD_SMMU_FSR_UNAVAILABLE;
    if (!gt.up) e->health = OPD_SUBSYS_HEALTH_OFF;
    else if (!gt.gxOn && gt.ifpcOn) e->health = OPD_SUBSYS_HEALTH_SLEEP;
    else e->health = OPD_SUBSYS_HEALTH_OK;
    snprintf(e->summary, sizeof(e->summary), "%s %u MHz · busy %u%% · IFPC %u%%",
             gt.up ? (gt.gxOn ? "GX ON" : "IFPC") : "OFF", gt.gpuMhz, gt.busyPct, gt.ifpcPct);
    addKvU32(e, "freq", gt.gpuMhz, "MHz");
    addKvU32(e, "busy", gt.busyPct, "%");
    addKvU32(e, "opp", gt.oppIdx, "");
    addKvU32(e, "ifpc", gt.ifpcPct, "%");
    addKvU32(e, "dcvs", gt.dcvsOn, "");
    addKvU32(e, "gx", gt.gxOn, "");
}

__attribute__((noinline))
static void sampleDisplay(void *, Opd2515SubsysEntryV1 *e) {
    Opd2515DpuTelemetry dt = {};
    opd2515_dpu_get_telemetry(&dt);
    uint32_t hz = opd2515_dpu_get_panel_fps();
    uint32_t rot = (__atomic_load_n(&opd2515_touch_rotation, __ATOMIC_ACQUIRE) & 3u) * 90u;
    e->smmuFsr = dt.directLive ? dt.cb3Fsr : OPD_SMMU_FSR_UNAVAILABLE;
    e->health = dt.directLive ? (dt.faults ? OPD_SUBSYS_HEALTH_WARN : OPD_SUBSYS_HEALTH_OK) : OPD_SUBSYS_HEALTH_OFF;
    snprintf(e->summary, sizeof(e->summary), "BOE 1680x2520 @ %uHz · BL %u%% · %u°", hz, dt.blPct, rot);
    addKvU32(e, "refresh", hz, "Hz");
    addKvU32(e, "backlight", dt.blPct, "%");
    addKvU32(e, "rotation", rot, "deg");
    addKvU32(e, "intf", dt.intfFrame, "");
    addKvU32(e, "flips", dt.flips, "");
    addKvU32(e, "faults", dt.faults, "");
}

__attribute__((noinline))
static void sampleBattery(void *, Opd2515SubsysEntryV1 *e) {
    Opd2515BatteryTelemetry bt = {};
    opd2515_battery_get_telemetry(&bt);
    uint8_t limOn = 0, limPct = 80, limPaused = 0;
    opd2515_battery_get_charge_limit(&limOn, &limPct, &limPaused);
    e->health = bt.valid ? (bt.socPct <= 10u ? OPD_SUBSYS_HEALTH_WARN : OPD_SUBSYS_HEALTH_OK) : OPD_SUBSYS_HEALTH_OFF;
    snprintf(e->summary, sizeof(e->summary), "%u%% · %d mW · %d mV · %s",
             bt.socPct, bt.powerMw, bt.vbatMv,
             limPaused ? "限充暂停" : (bt.usbOnline ? (bt.dischg ? "USB 放电" : "充电中") : "电池供电"));
    addKvU32(e, "soc", bt.socPct, "%");
    addKvI32(e, "power", bt.powerMw, "mW");
    addKvI32(e, "vbat", bt.vbatMv, "mV");
    addKvI32(e, "ibat", bt.ibatMa, "mA");
    addKvDeci(e, "temp", bt.batCentiC / 10, "C");
    addKvU32(e, "limit", limOn ? limPct : 0u, "%");
}

__attribute__((noinline))
static void sampleWifi(void *, Opd2515SubsysEntryV1 *e) {
    memset(&gWifiStBuf, 0, sizeof(gWifiStBuf));
    memset(&gAwdlStBuf, 0, sizeof(gAwdlStBuf));
    opd2515_wifi_get_status(&gWifiStBuf);
    opd2515_wifi_awdl_status_get(&gAwdlStBuf);
    uint64_t txDrop = 0, rxErr = 0;
    opd2515_wifi_get_err_stats(&txDrop, &rxErr);
    e->smmuFsr = opd2515_wifi_get_cb_fsr();
    const bool linked = (gWifiStBuf.state == OPD_STA_UP);
    if (!gWifiStBuf.inMission) e->health = OPD_SUBSYS_HEALTH_OFF;
    else if (linked) e->health = OPD_SUBSYS_HEALTH_OK;
    else e->health = OPD_SUBSYS_HEALTH_WARN;
    if (linked) {
        snprintf(e->summary, sizeof(e->summary), "已连接 %u MHz · %d dBm · BW%u · AWDL %u",
                 gWifiStBuf.freqMhz, gWifiStBuf.rssiDbm, gWifiStBuf.bwMhz, gAwdlStBuf.peer_count);
    } else {
        snprintf(e->summary, sizeof(e->summary), "%s · APs %d · AWDL %u",
                 gWifiStBuf.inMission ? "未连接" : "OFF", opd2515_wifi_bss_count(), gAwdlStBuf.peer_count);
    }
    addKvU32(e, "freq", gWifiStBuf.freqMhz, "MHz");
    addKvI32(e, "rssi", gWifiStBuf.rssiDbm, "dBm");
    addKvU32(e, "bw", gWifiStBuf.bwMhz, "MHz");
    addKvU64(e, "tx_drop", txDrop, "");
    addKvU64(e, "rx_err", rxErr, "");
    addKvU32(e, "awdl_peers", gAwdlStBuf.peer_count, "");
}

__attribute__((noinline))
static void sampleBluetooth(void *, Opd2515SubsysEntryV1 *e) {
    uint8_t up = 0, open = 0, fail = 0, ibsOn = 0;
    uint32_t ibsPct = 0, cmds = 0, evts = 0, drops = 0, scoTx = 0, scoRx = 0;
    opd2515_bt_get_hwmon(&up, &open, &fail, &ibsOn, &ibsPct, &cmds, &evts, &drops, &scoTx, &scoRx);
    if (fail) e->health = OPD_SUBSYS_HEALTH_FAULT;
    else if (!up) e->health = OPD_SUBSYS_HEALTH_OFF;
    else if (ibsOn && !open) e->health = OPD_SUBSYS_HEALTH_SLEEP;
    else e->health = OPD_SUBSYS_HEALTH_OK;
    snprintf(e->summary, sizeof(e->summary), "%s · open=%u · IBS %u%% · drop=%u",
             up ? "WCN7750 UP" : "OFF", open, ibsPct, drops);
    addKvU32(e, "ibs_sleep", ibsPct, "%");
    addKvU32(e, "cmds", cmds, "");
    addKvU32(e, "evts", evts, "");
    addKvU32(e, "drop", drops, "");
    addKvU32(e, "sco_tx", scoTx, "");
    addKvU32(e, "sco_rx", scoRx, "");
}

__attribute__((noinline))
static void sampleVideo(void *, Opd2515SubsysEntryV1 *e) {
    uint8_t ready = 0, powered = 0, susp = 0;
    uint32_t dec = 0, enc = 0, fsr = OPD_SMMU_FSR_UNAVAILABLE;
    uint64_t fOut = 0, errs = 0;
    opd2515_video_get_hwmon(&ready, &powered, &susp, &dec, &enc, &fOut, &errs, &fsr);
    e->smmuFsr = fsr;
    const char *st = "空闲";
    if (!ready) { e->health = OPD_SUBSYS_HEALTH_OFF; st = "未就绪"; }
    else if (dec > 0u && enc > 0u) { e->health = OPD_SUBSYS_HEALTH_OK; st = "编解活跃"; }
    else if (dec > 0u) { e->health = OPD_SUBSYS_HEALTH_OK; st = "硬解中"; }
    else if (enc > 0u) { e->health = OPD_SUBSYS_HEALTH_OK; st = "硬编中"; }
    else if (susp || !powered) { e->health = OPD_SUBSYS_HEALTH_SLEEP; st = "休眠空闲"; }
    else { e->health = OPD_SUBSYS_HEALTH_OK; st = "就绪空闲"; }
    // smmuFsr says whether the context bank faults now; faults says that it did since boot
    const uint32_t faults = opd2515_video_get_cb_faults();
    if (faults != 0u) {
        snprintf(e->summary, sizeof(e->summary), "%s · dec=%u enc=%u · frames=%llu · smmu=%u",
                 st, dec, enc, (unsigned long long)fOut, faults);
    } else {
        snprintf(e->summary, sizeof(e->summary), "%s · dec=%u enc=%u · frames=%llu",
                 st, dec, enc, (unsigned long long)fOut);
    }
    opd_subsys_add_kv(e, "state", st, "");
    addKvU32(e, "dec", dec, "");
    addKvU32(e, "enc", enc, "");
    addKvU64(e, "frames", fOut, "");
    addKvU64(e, "errors", errs, "");
    addKvU32(e, "smmu_faults", faults, "");
}

__attribute__((noinline))
static void sampleAudio(void *, Opd2515SubsysEntryV1 *e) {
    uint32_t clients = 0, running = 0, rate = 48000;
    uint8_t spk = 0, mic = 0;
    uint64_t bad = 0;
    opd2515_audio_get_hwmon(&clients, &running, &spk, &mic, &rate, &bad);
    uint8_t glinkBroken = 0, audRun = 0;
    uint32_t inFlight = 0, glinkDrop = 0;
    uint64_t lastDoneMs = 0, overruns = 0;
    opd2515_adsp_get_health(nullptr, &glinkBroken, &audRun, &inFlight,
                            nullptr, &lastDoneMs, &overruns, &glinkDrop);
    uint64_t stallMs = 0ULL;
    const bool stalled = opd2515_rproc::isAudioStalled(
        audRun != 0u, inFlight, 4u, lastDoneMs, hwmonNowMs(),
        opd2515_rproc::kAudioStallThreshMs, &stallMs);
    e->smmuFsr = opd2515_adsp_get_cb7_fsr();
    if (glinkBroken) {
        e->health = OPD_SUBSYS_HEALTH_FAULT;
        snprintf(e->summary, sizeof(e->summary), "ADSP GLINK 异常 · drop=%u · overrun=%llu",
                 glinkDrop, (unsigned long long)overruns);
    } else if (stalled && opd2515_adsp_sound_why() == 2u) {
        e->health = OPD_SUBSYS_HEALTH_FAULT;
        snprintf(e->summary, sizeof(e->summary), "ADSP 无应答 %llus · 重启平板后恢复声音", (unsigned long long)(stallMs / 1000ULL));
    } else if (stalled) {
        e->health = OPD_SUBSYS_HEALTH_WARN;
        snprintf(e->summary, sizeof(e->summary), "ADSP 音频停流 %llus · inflight=%u · overrun=%llu",
                 (unsigned long long)(stallMs / 1000ULL), inFlight, (unsigned long long)overruns);
    } else {
        e->health = (clients > 0u || spk || mic) ? OPD_SUBSYS_HEALTH_OK : OPD_SUBSYS_HEALTH_SLEEP;
        snprintf(e->summary, sizeof(e->summary), "扬声器=%s · 麦克风=%s · %u Hz",
                 spk ? "活跃" : "空闲", mic ? "活跃" : "空闲", rate);
    }
    addKvU32(e, "spk", spk, "");
    addKvU32(e, "mic", mic, "");
    addKvU32(e, "clients", clients, "");
    addKvU32(e, "running", running, "");
    addKvU32(e, "rate", rate, "Hz");
    if (stalled || glinkBroken) addKvU64(e, "stall", stallMs, "ms");
    else addKvU64(e, "bad", bad, "");
}

__attribute__((noinline))
static void sampleTouch(void *, Opd2515SubsysEntryV1 *e) {
    uint8_t ready = 0;
    uint32_t mode = 1, frames = 0, spiErr = 0, khz = 0, palm = 0;
    opd2515_touch_get_hwmon(&ready, &mode, &frames, &spiErr, &khz, &palm);
    e->smmuFsr = opd2515_apps_smmu_read_cb_fsr(79u);
    const char *ms = (mode == 4u) ? "触控板" : ((mode == 2u) ? "鼠标" : "直触");
    e->health = !ready ? OPD_SUBSYS_HEALTH_OFF : (spiErr ? OPD_SUBSYS_HEALTH_WARN : OPD_SUBSYS_HEALTH_OK);
    snprintf(e->summary, sizeof(e->summary), "%s · %u kHz · err=%u · palm=%u", ms, khz, spiErr, palm);
    opd_subsys_add_kv(e, "mode", ms, "");
    addKvU32(e, "spi", khz, "kHz");
    addKvU32(e, "frames", frames, "");
    addKvU32(e, "spi_err", spiErr, "");
    addKvU32(e, "palm", palm, "");
}

__attribute__((noinline))
static void sampleSensors(void *, Opd2515SubsysEntryV1 *e) {
    int32_t acc[3] = {0, 0, 0}, lux = -1;
    int8_t orient = -1;
    uint8_t alsOn = 0, hallOn = 0, hallClosed = 0;
    int ok = opd2515_sensors_get_telemetry(acc, &orient, &alsOn, &lux, &hallOn, &hallClosed);
    uint8_t accActive = 0, sleeping = 0, glinkBroken = 0;
    uint32_t accSamples = 0;
    uint64_t lastSampleMs = 0ULL;
    opd2515_sensors_get_health(nullptr, &accActive, &sleeping, &accSamples, &lastSampleMs, nullptr);
    opd2515_adsp_get_health(nullptr, &glinkBroken, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    uint64_t staleMs = 0ULL;
    const bool stalled = opd2515_rproc::isSensorStalled(
        accActive != 0u, sleeping != 0u, accSamples, lastSampleMs, hwmonNowMs(),
        opd2515_rproc::kSensorStallThreshMs, &staleMs);
    e->smmuFsr = opd2515_sensors_get_cb_fsr();
    if (!ok) {
        e->health = OPD_SUBSYS_HEALTH_OFF;
        snprintf(e->summary, sizeof(e->summary), "传感器未就绪");
    } else if (glinkBroken) {
        e->health = OPD_SUBSYS_HEALTH_FAULT;
        snprintf(e->summary, sizeof(e->summary), "ADSP GLINK 异常 · ALS=%s · orient=%d",
                 alsOn ? "ON" : "OFF", orient);
    } else if (stalled) {
        e->health = OPD_SUBSYS_HEALTH_WARN;
        snprintf(e->summary, sizeof(e->summary), "传感器停流 %llus · ALS=%s · orient=%d",
                 (unsigned long long)(staleMs / 1000ULL), alsOn ? "ON" : "OFF", orient);
    } else {
        e->health = OPD_SUBSYS_HEALTH_OK;
        snprintf(e->summary, sizeof(e->summary), "ALS=%s(%d lux) · Hall=%s · orient=%d",
                 alsOn ? "ON" : "OFF", lux, hallClosed ? "合盖" : "展开", orient);
    }
    addKvU32(e, "als", alsOn, "");
    addKvI32(e, "lux", lux, "lux");
    addKvU32(e, "hall_en", hallOn, "");
    addKvU32(e, "hall_closed", hallClosed, "");
    addKvI32(e, "orient", orient, "");
    addKvU64(e, "stale_ms", staleMs, "ms");
}

__attribute__((noinline))
static void sampleUfs(void *, Opd2515SubsysEntryV1 *e) {
    uint64_t rBytes = __atomic_load_n(&opd2515_ufs_iokit_bytes, __ATOMIC_RELAXED);
    uint32_t rErr = __atomic_load_n(&opd2515_ufs_iokit_read_errors, __ATOMIC_RELAXED);
    uint64_t wOps = 0, wBlks = 0, syncs = 0;
    sm8845_ufs_store_stats(&wOps, &wBlks, &syncs);
    OpdUfsIoStats io = {};
    sm8845_ufs_get_io_stats(&io);
    const uint32_t latched = __atomic_load_n(&native_data_write_latched, __ATOMIC_ACQUIRE);
    const uint64_t pErr = __atomic_load_n(&native_data_persist_errors, __ATOMIC_RELAXED);
    const unsigned long long rMiB = rBytes / (1024ULL * 1024ULL);
    const unsigned long long wMiB = (wBlks * 4096ULL) / (1024ULL * 1024ULL);
    e->health = opd_ufs_health(latched, io.dead, static_cast<uint64_t>(rErr) + pErr + io.failures + io.timeouts);
    if (latched) {
        snprintf(e->summary, sizeof(e->summary), "数据写入已停止，请重启");
    } else if (io.dead) {
        snprintf(e->summary, sizeof(e->summary), "UFS 控制器已停用，请重启");
    } else {
        snprintf(e->summary, sizeof(e->summary), "UFS 4.0 QD=16 · R %llu / W %llu MiB · err=%u", rMiB, wMiB, rErr);
    }
    // Pairs, since an entry has OPD_SUBSYS_MAX_KV values: writes (W) and SYNCs (S), or both numbers in the order of the key.
    char buf[OPD_SUBSYS_KV_VAL_LEN];
    snprintf(buf, sizeof(buf), "R%llu/W%llu", rMiB, wMiB);
    opd_subsys_add_kv(e, "data", buf, "MiB");
    snprintf(buf, sizeof(buf), "W%llu/S%llu", (unsigned long long)wOps, (unsigned long long)syncs);
    opd_subsys_add_kv(e, "ops", buf, "");
    snprintf(buf, sizeof(buf), "W%u/S%u", io.write_max_us / 1000u, io.sync_max_us / 1000u);
    opd_subsys_add_kv(e, "max", buf, "ms");
    snprintf(buf, sizeof(buf), "W%u/S%u", io.write_slow, io.sync_slow);
    opd_subsys_add_kv(e, "over_1s", buf, "");
    snprintf(buf, sizeof(buf), "%u/%u", io.retries, io.timeouts);
    opd_subsys_add_kv(e, "retry/timeout", buf, "");
    snprintf(buf, sizeof(buf), "%u/%llu", latched, (unsigned long long)pErr);
    opd_subsys_add_kv(e, "latch/errors", buf, "");
}

__attribute__((noinline))
static void sampleRtc(void *, Opd2515SubsysEntryV1 *e) {
    uint8_t valid = 0;
    uint64_t wall = 0;
    uint32_t rOk = 0, rMiss = 0;
    opd2515_rtc_get_hwmon(&valid, &wall, &rOk, &rMiss);
    e->health = valid ? OPD_SUBSYS_HEALTH_OK : OPD_SUBSYS_HEALTH_WARN;
    snprintf(e->summary, sizeof(e->summary), "%s · wall=%llu · ok=%u",
             valid ? "已校时" : "未校时", (unsigned long long)wall, rOk);
    addKvU32(e, "valid", valid, "");
    addKvU64(e, "wall", wall, "s");
    addKvU32(e, "read_ok", rOk, "");
    addKvU32(e, "read_miss", rMiss, "");
}

__attribute__((noinline))
static void sampleFastChg(void *, Opd2515SubsysEntryV1 *e) {
    uint32_t armed = 0;
    uint8_t active = 0, mOn = 0, sOn = 0;
    int32_t vbus = 0, ibus = 0;
    opd2515_fastchg_get_hwmon(&armed, &active, &mOn, &sOn, &vbus, &ibus);
    if (active == 2u && (vbus <= 0 || ibus <= 0)) {
        Opd2515BatteryTelemetry bt = {};
        opd2515_battery_get_telemetry(&bt);
        if (bt.usbOnline) {
            vbus = bt.vbusMv;
            ibus = bt.ibusMa;
        }
    }
    int32_t mw = (vbus > 0 && ibus > 0) ? static_cast<int32_t>((static_cast<int64_t>(vbus) * ibus) / 1000LL) : 0;
    if (active) e->health = OPD_SUBSYS_HEALTH_OK;
    else if (armed > 0u) e->health = OPD_SUBSYS_HEALTH_SLEEP;
    else e->health = OPD_SUBSYS_HEALTH_OFF;
    const char *label = (active == 1u) ? "SuperVOOC 活跃"
                      : (active == 2u) ? "PD 快充 活跃"
                      : (active == 3u) ? "PD-PPS 活跃"
                      : (armed ? "待命" : "OFF");
    snprintf(e->summary, sizeof(e->summary), "%s · armed=%u.%uA · %d.%dW",
             label, armed / 10u, armed % 10u, mw / 1000, (mw % 1000) / 100);
    addKvU32(e, "active", active, "");
    addKvDeci(e, "armed", static_cast<int32_t>(armed), "A");
    addKvI32(e, "power", mw, "mW");
    addKvU32(e, "master_cp", mOn, "");
    addKvU32(e, "slave_cp", sOn, "");
}

__attribute__((noinline))
static void fillCoreLocked(Opd2515CoreTelemetryV1 *out, int forceTsens) {
    memset(out, 0, sizeof(*out));
    out->abiVersion = OPD_TELEMETRY_ABI_VERSION;
    out->structSize = static_cast<uint32_t>(sizeof(*out));
    out->uptimeMs   = hwmonNowMs();
    out->alsLux     = -1;
    out->imuOrient  = -1;
    out->tsensHotIdx = 0xFFu;
    out->tsensMaxDeciC = OPD_TSENS_INVALID_DECI_C;
    for (uint32_t i = 0u; i < OPD_SMMU_LED_COUNT; ++i) {
        out->smmuCbFsr[i] = OPD_SMMU_FSR_UNAVAILABLE;
    }

    // CPU & Thermal (500 ms TSENS cache throttle unless forceTsens != 0)
    uint32_t tValid = opd2515_thermal_get_tsens_flat(out->tsensDeciC, forceTsens ? 0u : 500u);
    if (tValid > 0u) {
        out->flags |= OPD_TELEM_FLAG_TSENS;
        Opd2515TsensZones z = {};
        opd_tsens_zone_summary(out->tsensDeciC, &z);
        out->tsensMaxDeciC = z.maxDeciC;
        out->tsensHotIdx = z.hotIdx;
        out->tsensValidCount = z.validCount;
    }
    opd2515_thermal_get_cpu_state(&out->cpuPerfMhz, &out->cpuPrimeMhz,
                                  &out->freqGovOn, &out->thermalPressure, nullptr);

    // PSCI idle residency
    uint64_t wfiC = 0, c4C = 0, cl5C = 0, ss3C = 0;
    uint64_t wfiNs = 0, c4Ns = 0, cl5Ns = 0, ss3Ns = 0, fails = 0;
    opd2515_psci_idle_get_stats(&wfiC, &c4C, &cl5C, &ss3C,
                                &wfiNs, &c4Ns, &cl5Ns, &ss3Ns,
                                &fails, nullptr, nullptr, nullptr);
    out->idleMode = opd2515_psci_idle_get_mode();
    out->idleFailCnt = static_cast<uint32_t>(fails);
    uint64_t totNs = wfiNs + c4Ns + cl5Ns + ss3Ns;
    opd_psci_residency_pct(wfiNs, c4Ns, cl5Ns, ss3Ns, totNs,
                           &out->wfiPct, &out->c4Pct, &out->cl5Pct, &out->ss3Pct);
    out->flags |= OPD_TELEM_FLAG_PSCI;

    // GPU
    Opd2515GpuTelemetry gt = {};
    opd2515_gpu_get_telemetry(&gt);
    out->gpuUp      = gt.up;
    out->gpuGxOn    = gt.gxOn;
    out->gpuOppIdx  = gt.oppIdx;
    out->gpuBusyPct = gt.busyPct;
    out->gpuDcvsOn  = gt.dcvsOn;
    out->gpuIfpcOn  = gt.ifpcOn;
    out->gpuIfpcPct = gt.ifpcPct;
    out->gpuMhz     = gt.gpuMhz;
    out->gpuCb0Fsr  = gt.cb0Fsr;
    if (gt.up) out->flags |= OPD_TELEM_FLAG_GPU;

    // Display & Frame pacing
    Opd2515DpuTelemetry dt = {};
    opd2515_dpu_get_telemetry(&dt);
    out->dpuDirectLive = dt.directLive;
    out->blPct         = dt.blPct;
    out->intfFrame     = dt.intfFrame;
    out->dpuCb3Fsr     = dt.cb3Fsr;
    out->dpuRefreshHz  = static_cast<uint8_t>(opd2515_dpu_get_panel_fps());
    out->displayRotDeg = static_cast<uint16_t>((__atomic_load_n(&opd2515_touch_rotation, __ATOMIC_ACQUIRE) & 3u) * 90u);
    if (dt.directLive) out->flags |= OPD_TELEM_FLAG_DPU;

    const uint32_t fbPerfMode = opd2515_fb_perf_get_snapshot(&out->fpsX10, &out->distinctFpsX10,
                                                             &out->frameP50Us, &out->frameP99Us,
                                                             &out->in2photonP95Us, &out->scanOvl);
    if (fbPerfMode >= 1u) {
        out->flags |= OPD_TELEM_FLAG_FB_PERF;
    }
    if (fbPerfMode >= 2u) {
        out->flags |= OPD_TELEM_FLAG_FB_PERF_FULL;
    }

    // Battery & Charge limit
    Opd2515BatteryTelemetry bt = {};
    opd2515_battery_get_telemetry(&bt);
    out->batValid  = bt.valid;
    out->socPct    = bt.socPct;
    out->dischg    = bt.dischg;
    out->usbOnline = bt.usbOnline;
    out->chgSusp   = bt.chgSusp;
    out->vbatMv    = bt.vbatMv;
    out->ibatMa    = bt.ibatMa;
    out->powerMw   = bt.powerMw;
    out->batCentiC = bt.batCentiC;
    out->vbusMv    = bt.vbusMv;
    out->ibusMa    = bt.ibusMa;
    opd2515_battery_get_charge_limit(&out->chgLimitOn, &out->chgLimitPct, &out->chgLimitPaused);
    if (bt.valid) out->flags |= OPD_TELEM_FLAG_BATTERY;

    // Sensors & RTC
    if (opd2515_sensors_get_telemetry(out->accelMmS2, &out->imuOrient,
                                      &out->alsAutoOn, &out->alsLux,
                                      &out->hallEnable, &out->hallClosed)) {
        out->flags |= OPD_TELEM_FLAG_SENSORS;
    }
    opd2515_rtc_get_hwmon(&out->rtcValid, nullptr, nullptr, nullptr);

    // 7-channel SMMU LED ledger (CB0, CB3, CB7, CB8, CB9, CB78, CB79)
    uint32_t cb8 = OPD_SMMU_FSR_UNAVAILABLE;
    opd2515_video_get_hwmon(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &cb8);
    out->smmuCbFsr[OPD_SMMU_IDX_CB0]  = gt.up ? gt.cb0Fsr : OPD_SMMU_FSR_UNAVAILABLE;
    out->smmuCbFsr[OPD_SMMU_IDX_CB3]  = dt.directLive ? dt.cb3Fsr : OPD_SMMU_FSR_UNAVAILABLE;
    out->smmuCbFsr[OPD_SMMU_IDX_CB7]  = opd2515_adsp_get_cb7_fsr();
    out->smmuCbFsr[OPD_SMMU_IDX_CB8]  = cb8;
    out->smmuCbFsr[OPD_SMMU_IDX_CB9]  = opd2515_sensors_get_cb_fsr();
    out->smmuCbFsr[OPD_SMMU_IDX_CB78] = opd2515_wifi_get_cb_fsr();
    out->smmuCbFsr[OPD_SMMU_IDX_CB79] = opd2515_apps_smmu_read_cb_fsr(79u);

    uint32_t errCnt = 0u;
    for (uint32_t i = 0u; i < OPD_SMMU_LED_COUNT; ++i) {
        if (opd_smmu_cb_fsr_is_fault(opd_smmu_led_cb_number(i), out->smmuCbFsr[i])) {
            errCnt++;
        }
    }
    out->smmuErrCount = errCnt;
    out->subsysCount  = gRegistry.count;
    out->subsysFaultMask = gSnapBuf.faultMask;
}

// ----------------------------------------------------------------------------
// Sysctl Handlers (`hw.opd2515.*`)
// ----------------------------------------------------------------------------

static int sysctlTelemetry(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    if (!gHwMonLock) return ENXIO;
    IOLockLock(gHwMonLock);
    fillCoreLocked(&gCoreBuf, 0);
    int err = SYSCTL_OUT(req, &gCoreBuf, sizeof(gCoreBuf));
    IOLockUnlock(gHwMonLock);
    return err;
}

static int sysctlSubsystems(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    if (!gHwMonLock) return ENXIO;
    IOLockLock(gHwMonLock);
    opd_hwmon_reg_snapshot(&gRegistry, hwmonNowMs(), &gSnapBuf);
    int err = SYSCTL_OUT(req, &gSnapBuf, sizeof(gSnapBuf));
    IOLockUnlock(gHwMonLock);
    return err;
}

static int sysctlThermalProfile(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t val = static_cast<int32_t>(opd2515_thermal_get_profile());
    int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        if (val < 0 || val > 2) return EINVAL;
        if (opd2515_thermal_set_profile(static_cast<uint32_t>(val)) != 0) return EINVAL;
    }
    return err;
}

static int sysctlThermalLevel(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    const int32_t val = static_cast<int32_t>(opd2515_thermal_get_reported_level());
    return SYSCTL_OUT(req, &val, sizeof(val));
}

static int sysctlLowPower(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t val = opd2515_low_power_active() ? 1 : 0;
    int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        if (val != 0 && val != 1) return EINVAL;
        opd2515_low_power_set(val == 1);
    }
    return err;
}

// A setting that a driver thread reads by itself: oid_arg1 is the variable, oid_arg2 its highest value.
static int sysctlSetting(struct sysctl_oid *, void *var, int maxVal, struct sysctl_req *req) {
    volatile uint32_t *v = static_cast<volatile uint32_t *>(var);
    int32_t val = static_cast<int32_t>(__atomic_load_n(v, __ATOMIC_ACQUIRE));
    int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        if (val < 0 || val > maxVal) return EINVAL;
        __atomic_store_n(v, static_cast<uint32_t>(val), __ATOMIC_RELEASE);
    }
    return err;
}

static int sysctlDdrAuto(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t val = opd2515_ddr_get_auto() ? 1 : 0;
    int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        if (val != 0 && val != 1) return EINVAL;
        if (opd2515_ddr_set_auto(static_cast<uint32_t>(val)) != 0) return ENXIO;
    }
    return err;
}

static int sysctlAlsEnable(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    uint8_t on = 0u;
    (void)opd2515_sensors_get_telemetry(nullptr, nullptr, &on, nullptr, nullptr, nullptr);
    int32_t val = on ? 1 : 0;
    int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        if (val != 0 && val != 1) return EINVAL;
        if (!opd2515_sensors_set_als_enable(val)) return ENXIO;
    }
    return err;
}

static int sysctlChargeLimit(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    uint8_t on = 0u, pct = OPD_CHG_LIMIT_DEFAULT_PCT;
    opd2515_battery_get_charge_limit(&on, &pct, nullptr);
    int32_t val = on ? static_cast<int32_t>(pct) : 0;
    int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        uint8_t en = 0u, newPct = OPD_CHG_LIMIT_DEFAULT_PCT;
        if (!opd_charge_limit_validate(val, &en, &newPct)) return EINVAL;
        opd2515_battery_set_charge_limit(en ? 1 : 0, newPct);
    }
    return err;
}

static int sysctlChargeGap(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t val = static_cast<int32_t>(opd2515_battery_get_charge_gap());
    int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        if (!opd2515_aux::chargeLimitGapValid(val)) return EINVAL;
        opd2515_battery_set_charge_gap(static_cast<uint32_t>(val));
    }
    return err;
}

static int sysctlWatchdog(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t val = opd2515_lpm_watchdog(-1);
    int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        if (val != 0 && val != 1) return EINVAL;
        if (opd2515_lpm_watchdog(val) < 0) return EIO; // the memory dump could not be switched off
    }
    return err;
}

static int sysctlUfsWb(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t val = sm8845_ufs_write_booster_get();
    int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        if (val != 0 && val != 1) return EINVAL;
        if (sm8845_ufs_write_booster_set(val) != 0) return EIO;
    }
    return err;
}

static int sysctlHallEnable(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    uint8_t on = 0u;
    (void)opd2515_sensors_get_telemetry(nullptr, nullptr, nullptr, nullptr, &on, nullptr);
    int32_t val = on ? 1 : 0;
    int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        if (val != 0 && val != 1) return EINVAL;
        if (!opd2515_sensors_set_hall_enable(val)) return ENXIO;
    }
    return err;
}

static int sysctlIdleSleep(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t val = static_cast<int32_t>(opd2515_idle_sleep_get_mode());
    int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        if (val < 0 || !opd2515_idle_sleep_set_mode(static_cast<uint32_t>(val))) return EINVAL;
    }
    return err;
}

static int sysctlMacDisplay(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t val = opd2515_idle_sleep_display_state();
    int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        if (val != 0 && val != 1) return EINVAL;
        opd2515_idle_sleep_on_display(val == 1);
    }
    return err;
}

static int sysctlCpuWall(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t val = static_cast<int32_t>(opd2515_cpu_wall_get());
    int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        if (val < 0 || opd2515_cpu_wall_set(static_cast<uint32_t>(val)) != 0) return EINVAL;
    }
    return err;
}

static int sysctlSleepAlarm(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t val = static_cast<int32_t>(opd2515_sleep_alarm_get());
    int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        if (val < 0 || val > 86400) return EINVAL;
        opd2515_sleep_alarm_set(static_cast<uint32_t>(val));
    }
    return err;
}

static int sysctlPowerLongPress(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t val = static_cast<int32_t>(opd2515_buttons_get_long_press());
    int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        if (val != 0 && val != 1) return EINVAL;
        opd2515_buttons_set_long_press(static_cast<uint32_t>(val));
    }
    return err;
}

static int sysctlChargeRescue(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t val = static_cast<int32_t>(opd2515_fastchg_rescue_get());
    const int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        if (val != 0 && val != 1) return EINVAL;
        opd2515_fastchg_rescue_set(static_cast<uint32_t>(val));
    }
    return err;
}

template <uint32_t Which>
static int sysctlChargeSwitch(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t val = static_cast<int32_t>(opd2515_fastchg_switch_get(Which));
    const int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        if (val != 0 && val != 1) return EINVAL;
        opd2515_fastchg_switch_set(Which, static_cast<uint32_t>(val));
    }
    return err;
}

static int sysctlUfsAh8(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t val = static_cast<int32_t>(sm8845_ufs_auto_hibern8_get());
    int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        if (val < 0) return EINVAL;
        const int rc = sm8845_ufs_auto_hibern8_set(static_cast<uint32_t>(val));
        if (rc != 0) return rc == -22 ? EINVAL : rc == -16 ? EBUSY : EIO;
    }
    return err;
}

static int sysctlUfsSpin(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t val = static_cast<int32_t>(sm8845_ufs_spin_get());
    const int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        if (val < 0 || sm8845_ufs_spin_set(static_cast<uint32_t>(val)) != 0) return EINVAL;
    }
    return err;
}

static int sysctlFbPerf(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t val = static_cast<int32_t>(opd2515_fb_perf_get_mode());
    int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        if (val < 0 || val > 2) return EINVAL;
        opd2515_fb_perf_set_mode(static_cast<uint32_t>(val));
    }
    return err;
}

static int sysctlRootRead(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t val = static_cast<int32_t>(opd2515_root_read_get());
    const int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        const int rc = val < 0 ? -22 : opd2515_root_read_set(static_cast<uint32_t>(val));
        if (rc != 0) return rc == -22 ? EINVAL : EBUSY;
    }
    return err;
}

template <typename Formatter>
static int sysctlDiagString(struct sysctl_req *req, IOLock *lock, uint32_t cap, Formatter format) {
    if (!lock) return ENXIO;
    auto *buf = static_cast<char *>(IOMallocData(cap));
    if (!buf) return ENOMEM;
    memset(buf, 0, cap);

    // Formatters can use shared state (e.g. Wi-Fi scratch), but copyout is per request.
    IOLockLock(lock);
    format(buf, cap);
    IOLockUnlock(lock);

    buf[cap - 1u] = '\0';
    const int err = SYSCTL_OUT(req, buf, strlen(buf) + 1u);
    IOFreeData(buf, cap);
    return err;
}

static int sysctlCpuWallStatus(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    return sysctlDiagString(req, gHwMonLock, 192u, opd2515_cpu_wall_format);
}

static int sysctlPenHold(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int val = opd2515_touch_pen_get_hold();
    const int err = sysctl_handle_int(nullptr, &val, 0, req);
    if (err || req->newptr == USER_ADDR_NULL) return err;
    if (val != 0 && val != 1) return EINVAL;
    return opd2515_touch_pen_set_hold(val) == 0 ? 0 : ENXIO;
}

static int sysctlPenStatus(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    return sysctlDiagString(req, gHwMonLock, 1024u, opd2515_touch_pen_format);
}

static int sysctlPlugTemp(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    return sysctlDiagString(req, gHwMonLock, 512u, opd2515_spmi_format_plug);
}

static int sysctlWifiDiag(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    return sysctlDiagString(req, gHwMonLock, 1024u, opd2515_wifi_format_diag);
}

static int sysctlWifiFault(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    constexpr uint32_t cap = 8192u;
    auto *buf = static_cast<char *>(IOMallocData(cap));
    if (!buf) return ENOMEM;
    int err = opd_wifi_format_fault(buf, cap);
    if (!err) err = SYSCTL_OUT(req, buf, strlen(buf) + 1u);
    IOFreeData(buf, cap);
    return err;
}

static int sysctlRefreshHz(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    const int32_t val = static_cast<int32_t>(opd2515_dpu_get_fps());
    return SYSCTL_OUT(req, &val, sizeof(val));
}

static int sysctlAutoRefresh(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t val = static_cast<int32_t>(opd2515_dpu_auto_refresh_get());
    int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        if (val < 0 || !opd2515_dpu_auto_refresh_set(static_cast<uint32_t>(val))) return EINVAL;
    }
    return err;
}

static int sysctlAutoRefreshIdleMs(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t val = static_cast<int32_t>(opd2515_dpu_auto_refresh_get_idle_ms());
    int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        if (val < 0 || !opd2515_dpu_auto_refresh_set_idle_ms(static_cast<uint32_t>(val))) return EINVAL;
    }
    return err;
}

static int sysctlAutoRefreshStatus(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    return sysctlDiagString(req, gHwMonLock, 512u, opd2515_dpu_auto_refresh_format);
}

static int sysctlFpsCheck(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t val = static_cast<int32_t>(opd2515_dpu_fps_check_get());
    int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        if (val != 1) return EINVAL;
        if (!opd2515_dpu_fps_check_run()) return EBUSY; // the panel shows no picture
    }
    return err;
}

static int sysctlRootReadStatus(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    return sysctlDiagString(req, gHwMonLock, 256u, opd2515_root_read_format);
}

static int sysctlRootVolnameStatus(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    return sysctlDiagString(req, gHwMonLock, 128u, opd2515_root_volname_format);
}

static int sysctlFpsCheckStatus(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    return sysctlDiagString(req, gHwMonLock, 256u, opd2515_dpu_fps_check_format);
}

static int sysctlPanelMask(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t val = opd2515_dpu_panel_mask_get() ? 1 : 0;
    const int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err != 0 || req->newptr == USER_ADDR_NULL) return err;
    if (val != 0 && val != 1) return EINVAL;
    const int rc = opd2515_dpu_panel_mask_set(val != 0);
    return rc == 0 ? 0 : rc == -1 ? ENXIO : rc == -2 ? EBUSY : EIO;
}

static int sysctlPanelMaskStatus(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    return sysctlDiagString(req, gHwMonLock, 512u, opd2515_dpu_panel_mask_format);
}

static int sysctlDpuFaultKeep(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t val = opd2515_dpu_fault_keep_get() ? 1 : 0;
    const int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        if (val != 0 && val != 1) return EINVAL;
        opd2515_dpu_fault_keep_set(val != 0);
    }
    return err;
}

static int sysctlDpuFaultInject(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t val = 0;
    const int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        if (val < -100 || val > 100) return EINVAL;
        // dpu_fault_keep is 0, or no external display is on
        if (!opd2515_dpu_fault_inject(static_cast<uint32_t>(val < 0 ? -val : val), val < 0)) return EPERM;
    }
    return err;
}

static int sysctlDpuFaultStatus(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    return sysctlDiagString(req, gHwMonLock, 256u, opd2515_dpu_fault_format);
}

static int sysctlDispColdTest(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t val = 0;
    const int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err != 0 || req->newptr == USER_ADDR_NULL) return err;
    const int rc = val > 0 ? opd2515_dispcold_test(static_cast<uint32_t>(val), 1000u) : -1;
    return rc == 0 ? 0 : rc == -1 ? EINVAL : EBUSY;
}

static int sysctlDispColdStatus(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    return sysctlDiagString(req, gHwMonLock, 640u, opd2515_dispcold_format);
}

static int sysctlDeepSleep(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t val = opd2515_deep_sleep_get();
    const int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err != 0 || req->newptr == USER_ADDR_NULL) return err;
    if (val != 0 && val != 1) return EINVAL;
    return opd2515_deep_sleep_set(static_cast<uint32_t>(val)) == 0 ? 0 : ENOMEM;
}

static int sysctlDeepStatus(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    return sysctlDiagString(req, gHwMonLock, 3072u, opd2515_deep_format);
}

static int sysctlSleepWakes(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    return sysctlDiagString(req, gHwMonLock, 1024u, opd2515_wakes_format);
}

static int sysctlWifiAutoRejoin(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int val = opd2515_wifi_get_auto_rejoin() ? 1 : 0;
    const int err = sysctl_handle_int(nullptr, &val, 0, req);
    if (err || req->newptr == USER_ADDR_NULL) return err;
    if (val != 0 && val != 1) return EINVAL;
    opd2515_wifi_set_auto_rejoin(val == 1);
    return 0;
}

static int sysctlSwitch(struct sysctl_req *req, int val, void (*set)(int)) {
    const int err = sysctl_handle_int(nullptr, &val, 0, req);
    if (err || req->newptr == USER_ADDR_NULL) return err;
    if (val != 0 && val != 1) return EINVAL;
    set(val);
    return 0;
}

static int sysctlWifiLinkQuality(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    return sysctlSwitch(req, opd2515_wifi_get_link_quality(), opd2515_wifi_set_link_quality);
}

static int sysctlBtLeReset(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    return sysctlSwitch(req, opd2515_bt_get_le_reset(), opd2515_bt_set_le_reset);
}

static int sysctlUsbNetLazy(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    return sysctlSwitch(req, static_cast<int>(opd2515_usbnet_lazy), [](int on) { opd2515_usbnet_lazy = static_cast<uint32_t>(on); });
}

static int sysctlUsbNetDepth(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int val = static_cast<int>(sm8845_usbnet_get_depth());
    const int err = sysctl_handle_int(nullptr, &val, 0, req);
    if (err || req->newptr == USER_ADDR_NULL) return err;
    if (val < 1) return EINVAL;
    return sm8845_usbnet_set_depth(static_cast<uint32_t>(val));
}

static int sysctlUsbOtg(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t val = static_cast<int32_t>(opd2515_usb_get_otg_mode());
    int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        if (val < 0 || val > 2) return EINVAL;
        if (opd2515_usb_set_otg_mode(val) != 0) return ENXIO;
    }
    return err;
}

static int sysctlUsbIdleTimeout(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t val = static_cast<int32_t>(opd2515_usb_get_idle_timeout_sec());
    int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        if (val < 0 || val > 3600) return EINVAL;
        if (opd2515_usb_set_idle_timeout_sec(static_cast<uint32_t>(val)) != 0) return ENXIO;
    }
    return err;
}

static int sysctlUsbVbusMa(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t val = static_cast<int32_t>(opd2515_usb_get_vbus_ma());
    int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        if (val < 100 || val > 1500) return EINVAL;
        if (opd2515_usb_set_vbus_ma(static_cast<uint32_t>(val)) != 0) return ENXIO;
    }
    return err;
}

static int sysctlUsbStatus(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    return sysctlDiagString(req, gHwMonLock, 512u, opd2515_usb_format_status);
}

static int sysctlBatteryDiag(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    return sysctlDiagString(req, gHwMonLock, 640u, opd2515_battery_format_diag);
}

static int sysctlKlogHead(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    uint64_t total = sm8845_usbcon_klog_info(nullptr);
    return SYSCTL_OUT(req, &total, sizeof(total));
}

static int sysctlKlogSize(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    uint32_t cap = 0u;
    (void)sm8845_usbcon_klog_info(&cap);
    int32_t val = static_cast<int32_t>(cap);
    return SYSCTL_OUT(req, &val, sizeof(val));
}

static int sysctlKlog(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    if (!gHwMonLock) return ENXIO;
    // The ring helpers lock internally. Only data reads need a private slice.
    uint32_t cap = 0u;
    uint64_t total = sm8845_usbcon_klog_info(&cap);
    uint64_t avail64 = (total > static_cast<uint64_t>(cap)) ? static_cast<uint64_t>(cap) : total;
    uint32_t avail = static_cast<uint32_t>(avail64);
    if (req->oldptr == USER_ADDR_NULL) {
        // SYSCTL_OUT only advances oldidx on a size probe. Count the final NUL too.
        uint32_t rem = avail + 1u;
        int err = 0;
        while (rem > 0u && err == 0) {
            uint32_t chunk = (rem > OPD_KLOG_SLICE_BYTES) ? OPD_KLOG_SLICE_BYTES : rem;
            err = SYSCTL_OUT(req, nullptr, chunk);
            rem -= chunk;
        }
        return err;
    }
    if (req->oldlen == 0u) return ENOMEM;
    const char nul = '\0';
    if (req->oldlen == 1u || avail == 0u) return SYSCTL_OUT(req, &nul, 1u);

    auto *buf = static_cast<char *>(IOMallocData(OPD_KLOG_SLICE_BYTES));
    if (!buf) return ENOMEM;
    uint32_t maxBytes = (req->oldlen > static_cast<size_t>(cap) + 1u)
                            ? cap
                            : static_cast<uint32_t>(req->oldlen - 1u);
    uint64_t start = 0ull;
    uint32_t want = 0u;
    opd_klog_ring_window(total, cap, maxBytes, &start, &want);
    uint64_t cur = start;
    uint32_t rem = want;
    int err = 0;
    while (rem > 0u && err == 0) {
        uint32_t ask = (rem > OPD_KLOG_SLICE_BYTES) ? OPD_KLOG_SLICE_BYTES : rem;
        uint64_t next = cur;
        uint32_t got = sm8845_usbcon_klog_copy_at(cur, buf, ask, &next);
        if (got == 0u) break;
        err = SYSCTL_OUT(req, buf, got);
        cur = next;
        rem -= got;
    }
    IOFreeData(buf, OPD_KLOG_SLICE_BYTES);
    return err ? err : SYSCTL_OUT(req, &nul, 1u);
}

#ifndef OPD2515_BUILD_RELEASE
#define OPD2515_BUILD_RELEASE "v0.2.3"
#endif
#ifndef OPD2515_BUILD_SHA
#define OPD2515_BUILD_SHA "unknown"
#endif
#ifndef OPD2515_BUILD_ID
#define OPD2515_BUILD_ID OPD2515_BUILD_SHA
#endif

__attribute__((noinline))
static const char *detectBootSource() {
    if (gBootSourceCached[0] != '\0') {
        return gBootSourceCached;
    }
    char overrideArg[16] = {};
    if (PE_parse_boot_argn("opd-boot-src", overrideArg, sizeof(overrideArg))) {
        if (strcmp(overrideArg, "esp") == 0 || strcmp(overrideArg, "ramdisk") == 0) {
            strlcpy(gBootSourceCached, overrideArg, sizeof(gBootSourceCached));
            return gBootSourceCached;
        }
    }
    bool isEsp = false;
    if (IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
        OSObject *prop = chosen->getProperty("darwinboot-identity-source");
        if (OSData *d = OSDynamicCast(OSData, prop)) {
            const char *s = static_cast<const char *>(d->getBytesNoCopy());
            const unsigned len = d->getLength();
            if (s && len >= 3u && s[0] == 'E' && s[1] == 'S' && s[2] == 'P' &&
                (len == 3u || s[3] == '\0')) {
                isEsp = true;
            }
        } else if (OSString *str = OSDynamicCast(OSString, prop)) {
            if (strcmp(str->getCStringNoCopy(), "ESP") == 0) {
                isEsp = true;
            }
        }
        chosen->release();
    }
    strlcpy(gBootSourceCached, isEsp ? "esp" : "ramdisk", sizeof(gBootSourceCached));
    return gBootSourceCached;
}

static const char *detectBootSlot(const char *bootSrc) {
    if (bootSrc && strcmp(bootSrc, "ramdisk") == 0) {
        return "ramdisk";
    }
    return opd2515_boot_guard_slot_name();
}

static void formatBuildInfo(char *buf, uint32_t size) {
    uint32_t cap = 0u;
    (void)sm8845_usbcon_klog_info(&cap);
    int espRw = 0;
    const int espFound = sm8845_ufs_esp_get_info(nullptr, nullptr, &espRw, nullptr) ? 1 : 0;
    const char *vrootSha = opd2515_root_policies_get_sha256();
    if (!vrootSha || vrootSha[0] == '\0') vrootSha = "none";
    const char *vrootContentSha = opd2515_root_policies_get_content_sha256();
    if (!vrootContentSha || vrootContentSha[0] == '\0') vrootContentSha = "none";
    const char *bootSrc = detectBootSource();
    const char *bootSlot = detectBootSlot(bootSrc);
    const char *fwSlot = opd2515_fw_active_slot_name();
    snprintf(buf, size,
             "release=%s git=%s sha=%s abi=v%u boot=%s vroot=%s vroot_content=%s esp_found=%d esp_rw=%d built=%s_%s model=OPD2515 klog_ring=%u build_id=%s slot=%s fw_slot=%s",
             OPD2515_BUILD_RELEASE, OPD2515_BUILD_SHA, OPD2515_BUILD_SHA,
             OPD_TELEMETRY_ABI_VERSION, bootSrc, vrootSha, vrootContentSha, espFound, espRw ? 1 : 0,
             __DATE__, __TIME__, cap, OPD2515_BUILD_ID, bootSlot, fwSlot);
}

static int sysctlBuildInfo(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    return sysctlDiagString(req, gHwMonLock, 768u, formatBuildInfo);
}

static int sysctlEspRwLease(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    uint32_t rem = 0u;
    int rw = 0;
    const int found = sm8845_ufs_esp_get_info(nullptr, nullptr, &rw, &rem);
    int32_t val = (found && rw) ? static_cast<int32_t>(rem) : 0;
    int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        if (val < 0 || val > 180) return EINVAL;
        int rc = sm8845_ufs_esp_set_lease(static_cast<uint32_t>(val));
        if (rc == -2) return EINVAL;
        if (rc != 0) return ENXIO;
        opd2515_esp_notify_rw_changed();
    }
    return err;
}

static int sysctlBootGuard(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    return sysctlDiagString(req, gHwMonLock, 256u, opd2515_boot_guard_format_status);
}

static int sysctlBootGuardConfirm(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int val = opd2515_boot_guard_is_confirmed();
    int err = sysctl_handle_int(nullptr, &val, 0, req);
    if (err != 0 || req->newptr == USER_ADDR_NULL) return err;
    if (val != 1 && val != 2) return EINVAL;
    return (opd2515_boot_guard_ctl(val) == 0) ? 0 : EIO;
}

static int sysctlTorchLevel(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t val = static_cast<int32_t>(opd2515_flash_get_torch_level());
    int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        if (val < 0 || val > 4) return EINVAL;
        if (opd2515_flash_set_torch_level(static_cast<uint32_t>(val)) != 0) return EIO;
    }
    return err;
}

static int sysctlTorchMa(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t val = static_cast<int32_t>(opd2515_flash_get_torch_ma());
    int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        if (val < 0 || val > 250) return EINVAL;
        if (opd2515_flash_set_torch_ma(static_cast<uint32_t>(val), 0u) != 0) return EIO;
    }
    return err;
}

static int sysctlTorchStatus(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    return sysctlDiagString(req, gHwMonLock, 256u, opd2515_flash_format_status);
}

static int sysctlDpEnable(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t val = static_cast<int32_t>(opd2515_dp_get_enable_mode());
    int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        if (val < 0 || val > 4) return EINVAL;
        if (opd2515_dp_set_enable_mode(static_cast<int>(val)) != 0) return EIO;
    }
    return err;
}

static int sysctlDpStatus(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    return sysctlDiagString(req, gHwMonLock, 384u, opd2515_dp_format_status);
}

static int sysctlGpuRecover(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int val = static_cast<int>(opd2515_gpu_recover_get());
    const int err = sysctl_handle_int(nullptr, &val, 0, req);
    if (err || req->newptr == USER_ADDR_NULL) return err;
    return val < 0 ? EINVAL : opd2515_gpu_recover_set(static_cast<uint32_t>(val));
}

static int sysctlGpuInject(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int val = 0;
    const int err = sysctl_handle_int(nullptr, &val, 0, req);
    if (err || req->newptr == USER_ADDR_NULL) return err;
    return val < 0 ? EINVAL : opd2515_gpu_recover_inject(static_cast<uint32_t>(val));
}

static int sysctlGpuLazy(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int val = static_cast<int>(opd2515_agx_lazy_mb());
    const int err = sysctl_handle_int(nullptr, &val, 0, req);
    if (err || req->newptr == USER_ADDR_NULL) return err;
    if (val < 0) return EINVAL;
    opd2515_agx_set_lazy_mb(static_cast<uint32_t>(val));
    return 0;
}

static int sysctlGpuShare(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int val = static_cast<int>(opd2515_gpu_share_get());
    const int err = sysctl_handle_int(nullptr, &val, 0, req);
    if (err || req->newptr == USER_ADDR_NULL) return err;
    return val >= 0 && opd2515_gpu_share_set(static_cast<uint32_t>(val)) ? 0 : EINVAL;
}

static int sysctlGpuFrameFence(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int val = opd2515_gpu_frame_fence_get() ? 1 : 0;
    const int err = sysctl_handle_int(nullptr, &val, 0, req);
    if (err || req->newptr == USER_ADDR_NULL) return err;
    if (val != 0 && val != 1) return EINVAL;
    opd2515_gpu_frame_fence_set(val != 0);
    return 0;
}

static int sysctlGpuShareStatus(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    return sysctlDiagString(req, gHwMonLock, 192u, opd2515_gpu_share_format);
}

static int sysctlNmList(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    constexpr size_t kCap = 160u;
    auto *names = static_cast<char *>(IOMallocZeroData(kCap));
    if (!names) return ENOMEM;
    opd2515_agx_nm_get(names, kCap);
    int err = sysctl_handle_string(nullptr, names, static_cast<int>(kCap), req);
    if (err == 0 && req->newptr != USER_ADDR_NULL && opd2515_agx_nm_set(names) != 0) err = EINVAL;
    IOFreeData(names, kCap);
    return err;
}

static int sysctlNmStatus(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    return sysctlDiagString(req, gHwMonLock, 384u, opd2515_agx_nm_status);
}

static int sysctlCpuLockStatus(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    return sysctlDiagString(req, gHwMonLock, 320u, opd2515_agx_cpulock_status);
}

static int sysctlVtEncProps(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int val = static_cast<int>(vt_host_encoder_props);
    const int err = sysctl_handle_int(nullptr, &val, 0, req);
    if (err || req->newptr == USER_ADDR_NULL) return err;
    if (val < 0 || val > 2) return EINVAL;
    vt_host_encoder_props = static_cast<uint32_t>(val);
    return 0;
}

static int sysctlVtSizeChange(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int val = static_cast<int>(vt_host_size_change);
    const int err = sysctl_handle_int(nullptr, &val, 0, req);
    if (err || req->newptr == USER_ADDR_NULL) return err;
    if (val < 0 || val > 1) return EINVAL;
    vt_host_size_change = static_cast<uint32_t>(val);
    return 0;
}

static int sysctlVtLostFrame(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int val = static_cast<int>(vt_host_lost_frame);
    const int err = sysctl_handle_int(nullptr, &val, 0, req);
    if (err || req->newptr == USER_ADDR_NULL) return err;
    if (val < 0 || val > 1) return EINVAL;
    vt_host_lost_frame = static_cast<uint32_t>(val);
    return 0;
}

static int sysctlVtKeep(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int val = static_cast<int>(vt_host_keep);
    const int err = sysctl_handle_int(nullptr, &val, 0, req);
    if (err || req->newptr == USER_ADDR_NULL) return err;
    if (val < 0 || val > 1) return EINVAL;
    vt_host_keep = static_cast<uint32_t>(val);
    return 0;
}

static int sysctlGpuRecStatus(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    return sysctlDiagString(req, gHwMonLock, 1024u, opd2515_gpu_recover_format);
}

static int sysctlIdleEnable(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int val = static_cast<int>(opd2515_idle_mode());
    const int err = sysctl_handle_int(nullptr, &val, 0, req);
    if (err || req->newptr == USER_ADDR_NULL) return err;
    if (val < 0 || val > 2) return EINVAL;
    opd2515_idle_set_mode(static_cast<uint32_t>(val));
    return 0;
}

static int sysctlIdleRequest(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    opd_idle::Request request{};
    if (req->newptr == USER_ADDR_NULL || req->newlen != sizeof(request)) return EINVAL;
    const int err = SYSCTL_IN(req, &request, sizeof(request));
    return err ? err : opd2515_idle_enqueue(&request);
}

static int sysctlIdleStatus(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    // Camera sampling must stay independent of gHwMonLock.
    return sysctlDiagString(req, gIdleStatusLock, 768u, opd2515_idle_status);
}

static void registerSysctls() {
    if (gSysctlRegistered) return;
    gSysctlRegistered = true;

    // Note: On XNU 25.5 (macOS 27.3), CTL_HW is plain __security_const_late SYSCTL_NODE
    // (no OID_MUTABLE_ANCHOR -> data-abort on dynamic sysctl_register_oid), whereas CTL_KERN
    // is SYSCTL_EXTENSIBLE_NODE. Attach under kern.opd2515.* (zero XNU patches required).
    memset(&gOidNode, 0, sizeof(gOidNode));
    gOidNode.oid_parent  = &sysctl__kern_children;
    gOidNode.oid_number  = OID_AUTO;
    gOidNode.oid_kind    = static_cast<int>(CTLTYPE_NODE | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
    gOidNode.oid_arg1    = &gOpd2515Children;
    gOidNode.oid_name    = "opd2515";
    gOidNode.oid_fmt     = "N";
    gOidNode.oid_descr   = "OPD2515 hardware telemetry and safe controls";
    gOidNode.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gOidNode);

    auto regChild = [](struct sysctl_oid *oid, const char *name, int kind,
                       int (*fn)(struct sysctl_oid *, void *, int, struct sysctl_req *),
                       const char *fmt, const char *descr, void *arg1 = nullptr, int arg2 = 0) {
        memset(oid, 0, sizeof(*oid));
        oid->oid_arg1    = arg1;
        oid->oid_arg2    = arg2;
        oid->oid_parent  = &gOpd2515Children;
        oid->oid_number  = OID_AUTO;
        oid->oid_kind    = kind;
        oid->oid_name    = name;
        oid->oid_handler = fn;
        oid->oid_fmt     = fmt;
        oid->oid_descr   = descr;
        oid->oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(oid);
    };
    auto regSetting = [&regChild](struct sysctl_oid *oid, const char *name, volatile uint32_t *var, int maxVal, const char *descr) {
        regChild(oid, name, static_cast<int>(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2), sysctlSetting, "I", descr,
                 const_cast<uint32_t *>(var), maxVal);
    };

    const int kRoOpaque = static_cast<int>(CTLTYPE_STRUCT | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_OID2);
    const int kRoString = static_cast<int>(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_OID2);
    const int kRoInt    = static_cast<int>(CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_OID2);
    const int kRoQuad   = static_cast<int>(CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_OID2);
    const int kRwInt    = static_cast<int>(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_OID2);
    const int kRwIntRoot = static_cast<int>(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);

    const int kRwStringRoot = static_cast<int>(CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
    const int kWoStructRoot = static_cast<int>(CTLTYPE_STRUCT | CTLFLAG_WR | CTLFLAG_LOCKED | CTLFLAG_OID2);
    regChild(&gOidIdleEnable, "idle_display_enable", kRwIntRoot, sysctlIdleEnable, "I", "Idle display policy (0=off 1=observe 2=enforce)");
    regChild(&gOidIdleRequest, "idle_display_request", kWoStructRoot, sysctlIdleRequest, "S,OpdIdleRequestV1", "Enqueue confirmed idle sleep only");
    regChild(&gOidIdleStatus, "idle_display_status", kRoString, sysctlIdleStatus, "A", "Idle guards and cached panel transition results");
    regChild(&gOidTelemetry,   "telemetry",    kRoOpaque, sysctlTelemetry,   "S,Opd2515CoreTelemetryV1",   "OPD2515 core telemetry snapshot");
    regChild(&gOidSubsystems,  "subsystems",   kRoOpaque, sysctlSubsystems,  "S,Opd2515SubsysSnapshotV1",  "OPD2515 subsystem registry snapshot");
    regChild(&gOidAlsEnable,   "als_enable",   kRwInt,    sysctlAlsEnable,   "I", "tcs3720 auto-brightness enable (0/1)");
    regChild(&gOidChargeLimit, "charge_limit", kRwInt,    sysctlChargeLimit, "I", "Battery charge limit (0=off, 60..95)");
    regChild(&gOidChargeGap,   "charge_limit_gap", kRwInt, sysctlChargeGap,  "I", "A limited charge starts again so many percent below the limit (0 = 5, 2..30)");
    regChild(&gOidHallEnable,  "hall_enable",  kRwInt,    sysctlHallEnable,  "I", "Hall magnetic cover enable (0/1)");
    regChild(&gOidIdleSleep,   "idle_sleep",   kRwIntRoot, sysctlIdleSleep,  "I", "When idle: 0=stay awake, 1=screen off, 2=screen off and system sleep");
    regChild(&gOidWatchdog,    "watchdog",     kRwIntRoot, sysctlWatchdog,   "I", "A kernel that hangs restarts within 30 s (0=off 1=on; off by default, on by itself 180 s after the start with opd-dog=1)");
    regChild(&gOidMacDisplay,  "mac_display",  kRwIntRoot, sysctlMacDisplay, "I", "powerd's display state, written by opd-unlockd (0=off 1=on, -1=not yet)");
    regChild(&gOidSleepAlarm,  "sleep_alarm",  kRwIntRoot, sysctlSleepAlarm, "I", "Test: seconds until a screen-off wake (0=none)");
    regChild(&gOidPowerLongPress, "power_long_press", kRwIntRoot, sysctlPowerLongPress, "I", "Power key held 2.5 s with the screen on shuts down (0=off, 1=on)");
    regChild(&gOidPenHold,     "pen_hold",     kRwIntRoot, sysctlPenHold,    "I", "Short gaps in the pen signal do not end a line, lifts are 12-25 ms later (0/1)");
    regChild(&gOidPenStatus,   "pen_status",   kRoString, sysctlPenStatus,   "A", "Pen lines that ended or were bridged, by reason");
    regChild(&gOidUfsAh8, "ufs_auto_hibern8", kRwIntRoot, sysctlUfsAh8, "I", "Storage link sleeps after this many idle ms (0=off, 5..1023)");
    regChild(&gOidUfsWb, "ufs_wb", kRwIntRoot, sysctlUfsWb, "I", "The flash's fast write buffer (WriteBooster): 1 on, 0 off, -1 refused by the device");
    regChild(&gOidUfsSpin, "ufs_spin_us", kRwIntRoot, sysctlUfsSpin, "I", "Storage requests of up to 32 KB wait awake for this many us before they sleep (0=off, 1..200; writes at most 30)");
    regChild(&gOidRootRead, "root_read", kRwIntRoot, sysctlRootRead, "I", "System volume: 0=pieces of 256 KB, 1=up to 1 MB (needs boot argument root-read), 2=and large requests on threads of their own");
    regChild(&gOidRootReadStatus, "root_read_status", kRoString, sysctlRootReadStatus, "A", "System volume reads: setting, requests, and blocks that failed the check");
    regChild(&gOidRootVolname, "root_volname", kRoInt, sysctlSetting, "I", "System volume superblock read with the name Macintosh HD on pinned builds (1=on, 0=Apple's name; set at boot, boot argument root-volname=0)",
             const_cast<uint32_t *>(&opd2515_root_volname));
    regChild(&gOidRootVolnameStatus, "root_volname_status", kRoString, sysctlRootVolnameStatus, "A", "Volume name: setting, pinned windows, superblocks changed, left alone while off, left alone for another SHA-256");
    regChild(&gOidChargeRescue, "charge_rescue", kRwIntRoot, sysctlChargeRescue, "I", "Ordinary charging returns when the charging thread hangs for 10 s (0=only log it)");
    regChild(&gOidChargeSwitch[kOpdChargeGuards], "charge_guards", kRwIntRoot, sysctlChargeSwitch<kOpdChargeGuards>, "I", "Charging: pumps and input are looked at after every command, stricter limits (0=off, 1=on)");
    regChild(&gOidChargeSwitch[kOpdBadCableHold], "bad_cable_hold", kRwIntRoot, sysctlChargeSwitch<kOpdBadCableHold>, "I", "No SuperVOOC after the adapter has called the cable bad, until its power goes away (0=try again, 1=on)");
    regChild(&gOidChargeSwitch[kOpdPlainBoost], "plain_charger_boost", kRwIntRoot, sysctlChargeSwitch<kOpdPlainBoost>, "I", "Up to 2 A from a plain 5 V wall charger, in steps; never from a computer (0=firmware's 0.5 A, 1=on)");
    regChild(&gOidPlugTemp,    "plug_temp",    kRoString, sysctlPlugTemp,    "A", "Temperature of the USB socket's contacts, the USB board's and the battery's connector; nothing acts on it");
    regChild(&gOidFbPerf,      "fb_perf",      kRwInt,    sysctlFbPerf,      "I", "120Hz frame pacing sampler (0=off, 1=light, 2=full)");
    regChild(&gOidRefreshHz,   "refresh_hz",   kRoInt,    sysctlRefreshHz,   "I", "Refresh rate of the current macOS display mode");
    regChild(&gOidAutoRefresh, "auto_refresh", kRwIntRoot, sysctlAutoRefresh, "I", "Panel at 60 Hz while the picture is still (0=off, 1=on, 2=measure only)");
    regChild(&gOidAutoRefreshIdleMs, "auto_refresh_idle_ms", kRwIntRoot, sysctlAutoRefreshIdleMs, "I", "Time without input or moving picture before 60 Hz (500..10000)");
    regChild(&gOidAutoRefreshStatus, "auto_refresh_status", kRoString, sysctlAutoRefreshStatus, "A", "Automatic refresh rate: current rates, switch and failure counts, timings");
    regChild(&gOidFpsCheck, "fps_check", kRwIntRoot, sysctlFpsCheck, "I", "Write 1: compare panel registers after merged and separate rate commands (1=match, 2=mismatch, 3=unreadable, 4=failed)");
    regChild(&gOidFpsCheckStatus, "fps_check_status", kRoString, sysctlFpsCheckStatus, "A", "Panel registers read by fps_check");
    regChild(&gOidDpuFaultKeep, "dpu_fault_keep", kRwIntRoot, sysctlDpuFaultKeep, "I", "1: a display SMMU fault costs one picture; 0: it ends direct scan-out until restart");
    regChild(&gOidDpuFaultInject, "dpu_fault_inject", kRwIntRoot, sysctlDpuFaultInject, "I", "Test: the next 0..100 flips count a fault of the panel, -1..-100 of the external display");
    regChild(&gOidDpuFaultStatus, "dpu_fault_status", kRoString, sysctlDpuFaultStatus, "A", "Display SMMU faults and direct scan-out state");
    regChild(&gOidPanelMask, "panel_mask", kRwIntRoot, sysctlPanelMask, "I", "1: the display controller blacks out the panel's corners and the ring around the front camera, 0: it does not");
    regChild(&gOidPanelMaskStatus, "panel_mask_status", kRoString, sysctlPanelMaskStatus, "A", "Black corners: state, the register that spoke against them, times written");
    regSetting(&gOidDispCold, "disp_cold", &opd2515_disp_cold, 1, "System sleep: 1=the display controller is switched off and built up again after it, 0=it keeps its power");
    regChild(&gOidDispColdTest, "disp_cold_test", kRwIntRoot, sysctlDispColdTest, "I", "Write 1..100: so many times panel off, display off for 1 s and on, panel on; no system sleep");
    regChild(&gOidDispColdStatus, "disp_cold_status", kRoString, sysctlDispColdStatus, "A", "The display without power: switch, counts, last step and error, last test");
    regChild(&gOidDeep, "deep_sleep", kRwIntRoot, sysctlDeepSleep, "I", "System sleep: 1=the core rail and the crystal go off when nothing needs them, 0=they stay on");
    regSetting(&gOidDeepParts, "deep_sleep_parts", &opd2515_deep_sleep_parts, 511, "Of a deep sleep: 1=PCIe manager 2=AOP 4=GPU 8=SN1/SN5/IP0 16=nsp2 32=display 64=mmcx (needs 32 and 128) 128=ordered wake votes 256=audio processor asleep");
    regSetting(&gOidDeepGuard, "deep_sleep_guard", &opd2515_deep_sleep_guard, 2, "Watchdog in a deep sleep: 0=none, 1=pieces of 20 s until three have come back with CX off, then stopped while the cores are, 2=always pieces of 20 s");
    regSetting(&gOidDeepNet, "deep_sleep_net", &opd2515_deep_sleep_net, 1, "1=deep sleep also with wake for network access in effect, 0=not then");
    regSetting(&gOidWifiDtim, "wifi_sleep_dtim", &opd2515_wifi_sleep_dtim, 3, "asleep, Wi-Fi wakes for one DTIM beacon out of this many (1 to 3), 0=3 without network wake, else 1");
    regChild(&gOidDeepStatus, "deep_sleep_status", kRoString, sysctlDeepStatus, "A", "The last system sleeps with deep_sleep on: why not deep, parts, times");
    regChild(&gOidThermalProfile, "thermal_profile", kRwInt, sysctlThermalProfile, "I", "Thermal profile (0=balanced, 1=perf, 2=legacy)");
    regChild(&gOidThermalLevel, "thermal_level", kRoInt, sysctlThermalLevel, "I", "Thermal level told to macOS (0=nominal 1=fair 2=serious 3=critical)");
    regChild(&gOidLowPower,    "low_power",    kRwIntRoot, sysctlLowPower,   "I", "Low Power Mode clock limits in effect (0/1); written by opd-unlockd, `freq lowpower on|off` overrides it");
    regSetting(&gOidBlind, "thermal_blind", &opd2515_thermal_blind, 2, "No die temperature: 0=only report, 1=lowest CPU and GPU clocks, 2=and off after a minute, counted from when 2 is set");
    regChild(&gOidBlindSeen, "thermal_blind_seen", kRoInt, sysctlSetting, "I", "Times the die had no temperature, since boot",
             const_cast<uint32_t *>(&opd2515_thermal_blind_seen));
    regSetting(&gOidPollGrid, "poll_grid", &opd2515_poll_grid, 2, "Pollers wake together: 0=off, 1=while the picture is still, 2=and with the screen off");
    regChild(&gOidPollGridEnters, "poll_grid_enters", kRoInt, sysctlSetting, "I", "Times the pollers went to the common grid",
             const_cast<uint32_t *>(&opd2515_poll_grid_enters));
    regSetting(&gOidDarkBusy, "dark_busy_boost", &opd2515_dark_busy_boost, 1, "Up to 2.0/2.5 GHz for lasting work with the screen off (0/1)");
    regChild(&gOidCpuWall, "cpu_wall", kRwIntRoot, sysctlCpuWall, "I", "Hardware thermal limit of the CPU: 0=leave it alone, 1=ask for it once, 2=set 95 C as Android does and read it back");
    regChild(&gOidCpuWallStatus, "cpu_wall_status", kRoString, sysctlCpuWallStatus, "A", "The last answers about the CPU's hardware thermal limit");
    regSetting(&gOidChargeRetry, "sleep_charge_retry", &opd2515_sleep_charge_retry, 2, "Charging session that does not end before a sleep: 0=sleep on, 1=screen-off wake after a minute to try again, 2=test, every sleep");
    regSetting(&gOidBatterySettle, "sleep_battery_settle", &opd2515_sleep_battery_settle, 1, "System sleep: 1=the CPUs stop again only when the charging firmware has answered our questions (200 ms at most), 0=at once");
    regSetting(&gOidBatteryMute, "sleep_battery_mute", &opd2515_sleep_battery_mute, 1, "System sleep without a charger: 1=the charging firmware's battery reports (about every 30 s) are switched off and a charger is asked for instead, 0=they stay on");
    regChild(&gOidSleepWakes, "sleep_wakes", kRoString, sysctlSleepWakes, "A", "Messages of other processors that woke the CPUs in a system sleep, as wakes/doorbells by source: the last sleep, since boot");
    regSetting(&gOidCpuDisk, "cpu_disk", &opd2515_cpu_disk, 1, "While the storage works: CPU at 1.7 GHz or more, and only light idle with the screen on (0/1)");
    regChild(&gOidDdrAuto,     "ddr_auto",     kRwInt,    sysctlDdrAuto,     "I", "CPU-only decoupled DDR auto-scaling (0=off, 1=on)");
    regChild(&gOidWifiDiag,    "wifi_diag",    kRoString, sysctlWifiDiag,    "A", "WCN7750 Wi-Fi boot health & join history summary");
    regChild(&gOidWifiFault,   "wifi_fault",   kRoString, sysctlWifiFault,   "A", "WCN7750 first fault and recovery timeline");
    regChild(&gOidWifiAutoRejoin, "wifi_auto_rejoin", kRwIntRoot, sysctlWifiAutoRejoin, "I", "Join again when the AP disowns us (0/1)");
    regChild(&gOidWifiLinkQuality, "wifi_link_quality", kRwIntRoot, sysctlWifiLinkQuality, "I", "Report en0's link quality to macOS (0/1)");
    regChild(&gOidBtLeReset,   "bt_le_reset",  kRwIntRoot, sysctlBtLeReset,   "I", "Reset a Bluetooth chip that refuses all legacy LE commands (0/1)");
    regChild(&gOidUsbNetLazy,  "usbnet_lazy",  kRwIntRoot, sysctlUsbNetLazy,  "I", "en1 looks for frames less often without traffic (0/1)");
    regChild(&gOidUsbNetDepth, "usbnet_depth", kRwIntRoot, sysctlUsbNetDepth, "I", "USB-C network: frames per transfer on each bulk endpoint (32 by default, 1=one per round)");
    regChild(&gOidUsbOtg,      "usb_otg",      kRwInt,    sysctlUsbOtg,      "I", "USB-C OTG mode (0=off, 1=USB 2.0 + 5V VBUS, 2=USB 3.x exp)");
    regChild(&gOidUsbIdleTimeout, "usb_idle_timeout", kRwInt, sysctlUsbIdleTimeout, "I", "USB-C OTG idle auto-off timeout in seconds (0=off, 30..3600)");
    regChild(&gOidUsbVbusMa,   "usb_vbus_ma",  kRwInt,    sysctlUsbVbusMa,   "I", "USB-C OTG 5V VBUS current limit in mA (100..1500, <10C clamped 500)");
    regChild(&gOidUsbStatus,   "usb_status",   kRoString, sysctlUsbStatus,   "A", "USB-C OTG live role, VBUS telemetry, idle countdown, and deny mask");
    regChild(&gOidBatteryDiag, "battery_diag", kRoString, sysctlBatteryDiag, "A", "Battery poll progress and PMIC GLINK TX queue counters");
    regChild(&gOidKlogHead,    "klog_head",    kRoQuad,   sysctlKlogHead,    "Q", "Monotonic sm8845_usbcon kernel log byte offset");
    regChild(&gOidKlogSize,    "klog_size",    kRoInt,    sysctlKlogSize,    "I", "Active sm8845_usbcon kernel log ring capacity (bytes)");
    regChild(&gOidKlog,        "klog",         kRoString, sysctlKlog,        "A", "Newest tail of sm8845_usbcon kernel log ring");
    regChild(&gOidBuildInfo,   "build_info",   kRoString, sysctlBuildInfo,   "A", "OPD2515 release, git SHA, ABI, boot source, vroot SHA-256, and ESP window state");
    regChild(&gOidEspRwLease,  "esp_rw_lease", kRwIntRoot, sysctlEspRwLease, "I", "Root-only p17 unixnu_esp RW lease timer (0=lock RO, 1..180s timed RW)");
    regChild(&gOidBootGuard,   "boot_guard",   kRoString, sysctlBootGuard,   "A", "OPD2515 Dual-Slot Boot Guard status (PMK8550 sdam@7100@0xb8)");
    regChild(&gOidBootGuardConfirm, "boot_guard_confirm", kRwInt, sysctlBootGuardConfirm, "I", "OPD2515 Dual-Slot Boot Guard control (1=confirm healthy, 2=reset cell)");
    regChild(&gOidTorchLevel,  "torch_level",  kRwInt,    sysctlTorchLevel,  "I", "PM8550 rear torch brightness level (0=off, 1..4 = 50..250mA)");
    regChild(&gOidTorchMa,     "torch_ma",     kRwInt,    sysctlTorchMa,     "I", "PM8550 rear torch current in mA (0=off, 10..250mA)");
    regChild(&gOidTorchStatus, "torch_status", kRoString, sysctlTorchStatus, "A", "PM8550 rear flash/torch live status and safety counters");
    regChild(&gOidDpEnable,    "dp_enable",    kRwInt,    sysctlDpEnable,    "I", "USB-C DisplayPort Alt-Mode hot-toggle (0=off, 1=S1, 2=S2a TPG, 3=S2b DPU bars, 4=S3 macOS)");
    regChild(&gOidGpuRecover,  "gpu_recover",  kRwIntRoot, sysctlGpuRecover, "I", "Restart a hung GPU so that the other applications go on (0=off, 1=on)");
    regChild(&gOidGpuInject,   "gpu_recover_inject", kRwIntRoot, sysctlGpuInject, "I", "Test: 0=end a test hang, hang in 1=the driver 2=an application 3=the window server, 4=restart an idle GPU, 5=switch it off as lost: the tablet restarts");
    regChild(&gOidGpuLazy,     "gpu_lazy_mb",  kRwIntRoot, sysctlGpuLazy, "I", "GPU buffers of this many MiB or more get their pages at first use (0=off)");
    regChild(&gOidGpuShare,    "gpu_share",    kRwIntRoot, sysctlGpuShare, "I", "Unfinished GPU jobs a program may have while the window server draws (0=any, 1..7, 8=by their length)");
    regChild(&gOidGpuFrameFence, "gpu_frame_fence", kRwIntRoot, sysctlGpuFrameFence, "I", "1: a frame waits only for the GPU jobs queued when it was handed over");
    regChild(&gOidGpuShareStatus, "gpu_share_status", kRoString, sysctlGpuShareStatus, "A", "GPU submissions held and frames that waited for less");
    regChild(&gOidNmList,      "nm_list",      kRwStringRoot, sysctlNmList, "A", "Processes that get NativeMetal when they start: NAME,NAME | / | /,-NAME | off | boot=the boot arguments decide");
    regChild(&gOidNmStatus,    "nm_status",    kRoString, sysctlNmStatus, "A", "NativeMetal list in effect and the fallback's strikes");
    regChild(&gOidCpuLockStatus, "gpu_cpulock_status", kRoString, sysctlCpuLockStatus, "A", "IOSurfaceLock waiting for the GPU: switch, surfaces, names refused by reason, waits");
    regChild(&gOidVtEncProps,  "vt_enc_props", kRwIntRoot, sysctlVtEncProps, "I", "Video encoder: 1=start at the first frame, with the app's settings, 2=and tell changes while encoding (0=off)");
    regChild(&gOidVtSizeChange,"vt_size_change", kRwIntRoot, sysctlVtSizeChange, "I", "Video decoder: follow a stream that changes its size inside it (0=off)");
    regChild(&gOidVtLostFrame, "vt_lost_frame", kRwIntRoot, sysctlVtLostFrame, "I", "Video decoder: 1=a frame that did not get to the device ends what later frames may refer to (0=off)");
    regChild(&gOidVtKeep,      "vt_keep", kRwIntRoot, sysctlVtKeep, "I", "Video decoder: 1=the player's picture buffers stay wired and mapped between pictures, while memory is not short (0=off)");
    regChild(&gOidGpuRecStatus, "gpu_recover_status", kRoString, sysctlGpuRecStatus, "A", "GPU restarts and the registers of the last hang");
    regChild(&gOidDpStatus,    "dp_status",    kRoString, sysctlDpStatus,    "A", "USB-C DisplayPort Alt-Mode PAN, WAS4783 SBU, DPCD, and EDID status");
}

static void registerBuiltins() {
    static const Opd2515HwMonProvider kBuiltins[] = {
        { "compute",  "Oryon CPU & 温控",   OPD_SUBSYS_CAT_COMPUTE,  -1, nullptr, sampleCompute },
        { "gpu",      "Adreno 829 GPU",     OPD_SUBSYS_CAT_DISPLAY,   0, nullptr, sampleGpu },
        { "display",  "DPU13 OLED 显示",    OPD_SUBSYS_CAT_DISPLAY,   3, nullptr, sampleDisplay },
        { "battery",  "电池与电源",         OPD_SUBSYS_CAT_POWER,    -1, nullptr, sampleBattery },
        { "fastchg",  "SuperVOOC / PD 快充", OPD_SUBSYS_CAT_POWER,    -1, nullptr, sampleFastChg },
        { "wifi",     "WCN7750 Wi-Fi/AWDL", OPD_SUBSYS_CAT_WIRELESS, 78, nullptr, sampleWifi },
        { "bt",       "WCN7750 蓝牙",       OPD_SUBSYS_CAT_WIRELESS, -1, nullptr, sampleBluetooth },
        { "video",    "Iris 4 视频引擎",    OPD_SUBSYS_CAT_MEDIA,     8, nullptr, sampleVideo },
        { "audio",    "ADSP 音频 (双扬/麦)", OPD_SUBSYS_CAT_MEDIA,    7, nullptr, sampleAudio },
        { "touch",    "Goodix GT9966 触控", OPD_SUBSYS_CAT_SENSOR,   79, nullptr, sampleTouch },
        { "sensors",  "ADSP 传感器中枢",    OPD_SUBSYS_CAT_SENSOR,    9, nullptr, sampleSensors },
        { "ufs",      "UFS 4.0 存储",       OPD_SUBSYS_CAT_STORAGE,  -1, nullptr, sampleUfs },
        { "rtc",      "PMK8550 硬件 RTC",   OPD_SUBSYS_CAT_BUS,      -1, nullptr, sampleRtc },
    };
    for (size_t i = 0u; i < sizeof(kBuiltins) / sizeof(kBuiltins[0]); ++i) {
        (void)opd_hwmon_reg_upsert(&gRegistry, &kBuiltins[i]);
    }
}

} // namespace

extern "C" void opd2515_hwmon_init(void) {
    if (gHwMonInited) return;
    gHwMonInited = true;
    gHwMonLock = IOLockAlloc();
    if (!gHwMonLock) return;
    // Allocate once before publishing the OIDs. Failure only disables idle status.
    gIdleStatusLock = IOLockAlloc();
    IOLockLock(gHwMonLock);
    registerBuiltins();
    IOLockUnlock(gHwMonLock);
    registerSysctls();
    sm8845_usbcon_printf("[hwmon] ready: abi=v%u core=%uB snap=%uB subsys=%u sysctl=kern.opd2515.*\r\n",
                         OPD_TELEMETRY_ABI_VERSION,
                         static_cast<unsigned>(sizeof(Opd2515CoreTelemetryV1)),
                         static_cast<unsigned>(sizeof(Opd2515SubsysSnapshotV1)),
                         gRegistry.count);
    opd2515_hwmon_dump_build_id();
}

extern "C" int opd2515_hwmon_register(const Opd2515HwMonProvider *prov) {
    if (gHwMonLock) IOLockLock(gHwMonLock);
    int rc = opd_hwmon_reg_upsert(&gRegistry, prov);
    if (gHwMonLock) IOLockUnlock(gHwMonLock);
    return rc;
}

extern "C" void opd2515_hwmon_sample_core(Opd2515CoreTelemetryV1 *out, int forceTsens) {
    if (!out) return;
    if (gHwMonLock) IOLockLock(gHwMonLock);
    fillCoreLocked(out, forceTsens);
    if (gHwMonLock) IOLockUnlock(gHwMonLock);
}

extern "C" __attribute__((noinline))
void opd2515_hwmon_dump_build_id(void) {
    const char *bootSrc = detectBootSource();
    const char *bootSlot = detectBootSlot(bootSrc);
    sm8845_usbcon_printf(
        "[opd-id] build_id=%s release=%s git=%s boot=%s slot=%s built=%s_%s\r\n",
        OPD2515_BUILD_ID, OPD2515_BUILD_RELEASE, OPD2515_BUILD_SHA,
        bootSrc, bootSlot, __DATE__, __TIME__);
}

extern "C" __attribute__((noinline))
void opd2515_hwmon_dump_health(void) {
    if (!gHwMonLock) return;
    opd2515_hwmon_dump_build_id();
    IOLockLock(gHwMonLock);
    opd_hwmon_reg_snapshot(&gRegistry, hwmonNowMs(), &gSnapBuf);
    fillCoreLocked(&gHealthCore, 1);
    IOLockUnlock(gHwMonLock);

    static const char *const kHealthNames[] = { "OK", "WARN", "FAULT", "SLEEP", "OFF" };
    sm8845_usbcon_printf(
        "\r\n[sys] health: uptime=%llums subsys=%u fault_mask=0x%x smmu_err=%u "
        "cb=[0:0x%x 3:0x%x 7:0x%x 8:0x%x 9:0x%x 78:0x%x 79:0x%x]\r\n",
        (unsigned long long)gHealthCore.uptimeMs,
        gHealthCore.subsysCount, gSnapBuf.faultMask, gHealthCore.smmuErrCount,
        gHealthCore.smmuCbFsr[0], gHealthCore.smmuCbFsr[1], gHealthCore.smmuCbFsr[2],
        gHealthCore.smmuCbFsr[3], gHealthCore.smmuCbFsr[4], gHealthCore.smmuCbFsr[5],
        gHealthCore.smmuCbFsr[6]);
    for (uint32_t i = 0u; i < gSnapBuf.count; ++i) {
        const Opd2515SubsysEntryV1 *e = &gSnapBuf.entries[i];
        const char *hn = (e->health <= OPD_SUBSYS_HEALTH_OFF) ? kHealthNames[e->health] : "?";
        sm8845_usbcon_printf("  [%02u] %-10s %-5s cb=%-2d fsr=0x%-8x %s\r\n",
                             i, e->id, hn, e->smmuCb, e->smmuFsr, e->summary);
    }
}
