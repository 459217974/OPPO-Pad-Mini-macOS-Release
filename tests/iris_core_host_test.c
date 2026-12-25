/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Gate C real-source Mac host ASan+UBSan unit test for the iris core (IrisCore.c) with its sessions, queues and system messages,
 * against a firmware model that reads the command queue and answers through the message queue. */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "QcomIrisCore.h"

enum { UcAddress = 0x25800000u, IntrStatus = 0xb000cu, CtrlStatus = 0xa004cu };

static struct rig {
    struct qcom_iris_core core;
    struct qcom_iris_queues queues;
    volatile uint32_t *sfr;
    uint8_t *uc;
    uint64_t now;
    uint32_t intr, message_id;
    unsigned recoveries_asked;
    unsigned lines;
    char line[256];
} R;

/* ---- the firmware's side of the queues ---- */
static volatile struct qcom_iris_queue_header *queue(unsigned id) {
    return &((volatile struct qcom_iris_queue_table *)R.uc)->q_hdr[id];
}
static uint8_t *queue_bytes(unsigned id) {
    return R.uc + sizeof(struct qcom_iris_queue_table) + (size_t)id * QCOM_IRIS_IFACEQ_QUEUE_SIZE;
}
static void deliver(uint32_t session, uint32_t type, uint32_t flags, uint32_t port) {
    uint8_t message[128];
    struct qcom_iris_hfi_writer w;
    qcom_iris_hfi_begin(&w, message, sizeof message, session, ++R.message_id);
    qcom_iris_hfi_add(&w, type, flags, HFI_PAYLOAD_NONE, port, R.message_id, NULL, 0);
    const uint32_t size = qcom_iris_hfi_size(&w);
    volatile struct qcom_iris_queue_header *h = queue(QcomIrisMsgQ);
    assert(size && h->write_idx * 4 + size < QCOM_IRIS_IFACEQ_QUEUE_SIZE);
    memcpy(queue_bytes(QcomIrisMsgQ) + h->write_idx * 4, message, size);
    h->write_idx += size / 4;
    qcom_iris_core_thread(&R.core);
}

/* ---- the platform ---- */
static uint32_t vpu_read(void *c, uint32_t at) {
    (void)c;
    return at == IntrStatus ? R.intr : at == CtrlStatus ? 1u : 0u;
}
static void vpu_write(void *c, uint32_t at, uint32_t v) { (void)c; (void)at; (void)v; }
static void vpu_delay(void *c, unsigned us) { (void)c; (void)us; }
static int ok(void *c) { (void)c; return 0; }
static void nothing(void *c) { (void)c; }
static int remote_state(void *c, bool resume) { (void)c; (void)resume; return 0; }
static bool wait_init(void *c, unsigned ms) {
    (void)c; (void)ms;
    deliver(0, HFI_CMD_INIT, HFI_FW_FLAGS_SUCCESS, HFI_PORT_NONE);
    return true;
}
static void schedule_recovery(void *c, unsigned ms) { (void)c; (void)ms; R.recoveries_asked++; }
static void schedule_suspend(void *c, unsigned ms) { (void)c; (void)ms; }
static uint64_t now_ms(void *c) { (void)c; return R.now; }
static void log_line(void *c, const char *text) {
    (void)c;
    assert(strlen(text) < sizeof R.line);
    strcpy(R.line, text);
    R.lines++;
}
static const struct qcom_iris_core_ops kOps = {
    NULL, ok, ok, ok, nothing, nothing, ok, nothing, remote_state, nothing, nothing, wait_init, nothing,
    schedule_recovery, schedule_suspend, now_ms, log_line,
};

static void boot(void) {
    free(R.uc);
    memset(&R, 0, sizeof R);
    R.uc = calloc(1, qcom_iris_uc_region_size());
    assert(R.uc);
    R.now = 100000;
    R.queues = (struct qcom_iris_queues){R.uc, UcAddress};
    R.sfr = (volatile uint32_t *)(R.uc + QCOM_IRIS_QUEUE_BYTES);
    const struct qcom_iris_vpu_io io = {NULL, vpu_read, vpu_write, vpu_delay};
    qcom_iris_core_setup(&R.core, &kOps, &io, &R.queues, R.sfr, UcAddress + (uint32_t)QCOM_IRIS_QUEUE_BYTES, 1);
    assert(qcom_iris_core_get(&R.core) == 0 && qcom_iris_core_init(&R.core) == 0);
    qcom_iris_core_put(&R.core);
    assert(R.core.state == QcomIrisCoreInit);
    R.lines = 0;
}

/* ---- a session whose firmware side is quiet ---- */
static int session_send(void *c, const void *m, uint32_t n) { (void)c; return qcom_iris_core_send(&R.core, m, n); }
static int session_allocate(void *c, uint32_t bytes, uint64_t *address, void **handle) {
    (void)c; (void)bytes; (void)address; (void)handle;
    return -ENOMEM;
}
static void session_release(void *c, void *handle) { (void)c; (void)handle; }
static bool session_wait(void *c, struct qcom_iris_session *s, unsigned ms) { (void)c; (void)ms; return s->responded; }
static const struct qcom_iris_session_ops kSessionOps = {
    .send = session_send, .allocate = session_allocate, .release = session_release, .wait = session_wait,
};
static void open_session(struct qcom_iris_session *s, enum qcom_iris_codec codec) {
    qcom_iris_session_init(s, &kSessionOps, &R.core.header_id, &R.core.packet_id, qcom_iris_core_session_id(&R.core), false, codec, 1);
    assert(qcom_iris_core_add_session(&R.core, s) == 0);
    assert(qcom_iris_session_open(s) == 0);
}

static void test_system_error_line(void) {
    char *text;

    boot();
    text = (char *)(uintptr_t)(R.sfr + 1);
    strcpy(text, "Fault: 0x1234\nat \x01 vdec.c:77\r\n");
    deliver(0, HFI_SYS_ERROR_WD_TIMEOUT + 1, 0, HFI_PORT_NONE);
    assert(!strcmp(R.line, "iris: system error 0x05000002: Fault: 0x1234 at   vdec.c:77"));
    assert(R.lines == 1 && R.core.system_errors == 1 && R.recoveries_asked == 1);
    assert(R.core.state == QcomIrisCoreError);

    /* the next run of the firmware does not show the text of this one */
    qcom_iris_core_recover(&R.core);
    assert(R.core.state == QcomIrisCoreInit);
    deliver(0, HFI_SYS_ERROR_WD_TIMEOUT + 1, 0, HFI_PORT_NONE);
    assert(!strcmp(R.line, "iris: system error 0x05000002: no reason given"));

    /* no terminator anywhere in the buffer, and a size word the firmware overwrote */
    boot();
    memset((void *)(uintptr_t)R.sfr, 'x', QCOM_IRIS_SFR_SIZE);
    deliver(0, HFI_SYS_ERROR_WD_TIMEOUT + 1, 0, HFI_PORT_NONE);
    assert(strlen(R.line) == strlen("iris: system error 0x05000002: ") + 127);

    /* the watchdog comes without a message */
    boot();
    strcpy((char *)(uintptr_t)(R.sfr + 1), "hung");
    R.intr = 1u << 3;
    assert(!qcom_iris_core_thread(&R.core));
    assert(!strcmp(R.line, "iris: system error 0x05000001: hung"));
}

static void test_session_error_line(void) {
    static struct qcom_iris_session s[4];
    boot();
    for (unsigned i = 0; i < 4; ++i) open_session(&s[i], i ? QcomIrisCodecAv1 : QcomIrisCodecHevc);
    deliver(s[0].session_id, HFI_ERROR_STREAM_UNSUPPORTED, 0, HFI_PORT_NONE);
    assert(s[0].state == QcomIrisError && R.core.state == QcomIrisCoreInit);
    assert(!strcmp(R.line, "iris: session 1 (decoder, codec 1) error 0x04000008, 1 since boot"));
    /* one line per session, however often it repeats; at most one line a second for all; the count goes on */
    deliver(s[0].session_id, HFI_ERROR_STREAM_UNSUPPORTED, 0, HFI_PORT_NONE);
    assert(R.lines == 1 && R.core.session_errors == 1);
    R.now += QCOM_IRIS_SESSION_LOG_MS - 1;
    deliver(s[1].session_id, HFI_ERROR_FATAL, 0, HFI_PORT_NONE);
    assert(R.lines == 1 && R.core.session_errors == 2);
    R.now += 1;
    deliver(s[2].session_id, HFI_ERROR_FATAL, 0, HFI_PORT_NONE);
    assert(R.lines == 2 && !strcmp(R.line, "iris: session 3 (decoder, codec 3) error 0x04000003, 3 since boot"));
    /* a system error fails the sessions with one line of its own */
    R.now += QCOM_IRIS_SESSION_LOG_MS;
    deliver(0, HFI_SYS_ERROR_WD_TIMEOUT + 1, 0, HFI_PORT_NONE);
    assert(R.lines == 3 && s[3].state == QcomIrisError && R.core.session_errors == 3);
}

int main(void) {
    test_system_error_line();
    test_session_error_line();
    free(R.uc);
    printf("PASS: iris_core_host_test (system error reason, session error lines)\n");
    return 0;
}
