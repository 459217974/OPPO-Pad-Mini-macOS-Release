// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): ADSP SSC Sensor Hub (IPCRTR QRTR + FastRPC + QMI SNS_CLIENT_SVC 0x190).
#ifndef OPD2515_SENSORS_H
#define OPD2515_SENSORS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void opd2515_sensors_init(void);
int  opd2515_sensors_handle_s6_cmd(const char *arg);

// Orientation & telemetry hooks for TouchHid (Phase R2) and Stage 7D sleep (Phase R3.3)
void     opd2515_sensors_set_orient_cb(void (*cb)(int32_t orient, uint32_t seq));
int32_t  opd2515_sensors_get_orient(uint32_t *out_seq);
void     opd2515_sensors_set_sleep(int sleeping);
uint32_t opd2515_sensors_get_cb_fsr(void);
void     opd2515_sensors_get_health(uint8_t *out_ipcrtr_up, uint8_t *out_accel_active,
                                    uint8_t *out_sleeping, uint32_t *out_accel_samples,
                                    uint64_t *out_last_sample_ms, uint32_t *out_resume_drops);
// Queues the RESUME_TX replies to the ADSP that found the send queue full. The rproc thread calls it when the queue has room.
void     opd2515_sensors_flush_resume_tx(void);

#ifdef __cplusplus
}
#endif

#endif // OPD2515_SENSORS_H
