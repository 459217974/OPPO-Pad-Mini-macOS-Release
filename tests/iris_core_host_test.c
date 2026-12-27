/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Gate C real-source Mac host ASan+UBSan unit test for the iris core (IrisCore.c) with its sessions, queues and system messages,
 * against a firmware model that reads the command queue and answers through the message queue. */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "QcomIrisCore.h"

enum { UcAddress = 0x25800000u, IntrStatus = 0xb000cu, CtrlStatus = 0xa004cu, SoftInterrupt = 0xa0150u };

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
    bool running;                   /* the firmware: loaded, and its hardware powered */
    bool power_fails;
    uint32_t open_id;               /* the session whose buffers the firmware uses, 0 none */
    unsigned stops, closes, starts; /* STOP and CLOSE commands it got, times it was loaded */
    unsigned buffers;               /* internal buffers allocated and not released */
    struct qcom_iris_irq_line line_count;
    bool masked;                    /* the interrupt line */
    void (*while_waiting)(void);    /* what happens during a wait for an answer; none: the wait times out */
} R;

/* ---- the interrupt line, as the platform drives it: a masked line leaves the message in the queue ---- */
static bool interrupt(void) {
    if (R.masked) return false;
    R.masked = true;
    const bool again = qcom_iris_core_thread(&R.core);
    if (qcom_iris_irq_thread_done(&R.line_count, again)) R.masked = false;
    return again;
}
static void enable_irq(void *c) { (void)c; if (qcom_iris_irq_enable(&R.line_count)) R.masked = false; }
static void disable_irq(void *c) { (void)c; if (qcom_iris_irq_disable(&R.line_count)) R.masked = true; }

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
    interrupt();
}

/* Reads the commands. A session's buffers are the firmware's from OPEN until it says that the session is closed. */
static void commands(void) {
    volatile struct qcom_iris_queue_header *h = queue(QcomIrisCmdQ);
    while (h->read_idx != h->write_idx) {
        uint8_t message[4096];
        uint32_t size;
        memcpy(&size, queue_bytes(QcomIrisCmdQ) + h->read_idx * 4, 4);
        assert(size <= sizeof message && h->read_idx * 4 + size < QCOM_IRIS_IFACEQ_QUEUE_SIZE);
        memcpy(message, queue_bytes(QcomIrisCmdQ) + h->read_idx * 4, size);
        h->read_idx += size / 4;
        for (const struct qcom_iris_hfi_packet *p = qcom_iris_hfi_next(message, NULL); p; p = qcom_iris_hfi_next(message, p)) {
            if (p->type == HFI_CMD_OPEN) R.open_id = p->payload[0];
            else if (p->type == HFI_CMD_STOP) R.stops++;
            else if (p->type == HFI_CMD_CLOSE) R.closes++;
        }
    }
}
static bool in_use(uint32_t session) { return R.running && R.open_id == session; }

/* ---- the platform ---- */
static uint32_t vpu_read(void *c, uint32_t at) {
    (void)c;
    return at == IntrStatus ? R.intr : at == CtrlStatus ? 1u : 0u;
}
static void vpu_write(void *c, uint32_t at, uint32_t v) { (void)c; (void)v; if (at == SoftInterrupt) commands(); }
static void vpu_delay(void *c, unsigned us) { (void)c; (void)us; }
static int ok(void *c) { (void)c; return 0; }
static void nothing(void *c) { (void)c; }
static int power_on(void *c) { (void)c; return R.power_fails ? -EIO : 0; }
static int load(void *c) { (void)c; R.running = true; R.open_id = 0; R.starts++; return 0; }
static void power_off(void *c) { (void)c; R.running = false; }
static int remote_state(void *c, bool resume) { (void)c; (void)resume; return 0; }
static bool wait_init(void *c, unsigned ms) {
    (void)c; (void)ms;
    const bool heard = !R.masked;
    deliver(0, HFI_CMD_INIT, HFI_FW_FLAGS_SUCCESS, HFI_PORT_NONE);
    return heard;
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
    NULL, power_on, ok, ok, nothing, power_off, load, nothing, remote_state, enable_irq, disable_irq, wait_init, nothing,
    schedule_recovery, schedule_suspend, now_ms, log_line,
};

static void boot(void) {
    free(R.uc);
    memset(&R, 0, sizeof R);
    R.uc = calloc(1, qcom_iris_uc_region_size());
    assert(R.uc);
    R.now = 100000;
    R.line_count.disabled = 1;
    R.masked = true;
    R.queues = (struct qcom_iris_queues){R.uc, UcAddress};
    R.sfr = (volatile uint32_t *)(R.uc + QCOM_IRIS_QUEUE_BYTES);
    const struct qcom_iris_vpu_io io = {NULL, vpu_read, vpu_write, vpu_delay};
    qcom_iris_core_setup(&R.core, &kOps, &io, &R.queues, R.sfr, UcAddress + (uint32_t)QCOM_IRIS_QUEUE_BYTES, 1);
    assert(qcom_iris_core_get(&R.core) == 0 && qcom_iris_core_init(&R.core) == 0);
    qcom_iris_core_put(&R.core);
    assert(R.core.state == QcomIrisCoreInit);
    R.lines = 0;
}

/* ---- the sessions' platform ---- */
static int session_send(void *c, const void *m, uint32_t n) { (void)c; return qcom_iris_core_send(&R.core, m, n); }
static int session_allocate(void *c, uint32_t bytes, uint64_t *address, void **handle) {
    static uint64_t next = 0x30000000u;
    assert(bytes);
    *address = next;
    next += 0x1000;
    *handle = c;
    R.buffers++;
    return 0;
}
static void session_release(void *c, void *handle) {
    assert(c == handle && R.buffers);
    assert(!in_use(((struct qcom_iris_session *)c)->session_id));
    R.buffers--;
}
/* The kernel's wait: until the answer is no longer pending, or the time is over. */
static bool session_wait(void *c, struct qcom_iris_session *s, unsigned ms) {
    assert(c == s && ms == 1000);
    if (qcom_iris_core_answer_pending(&R.core, s) && R.while_waiting) R.while_waiting();
    if (qcom_iris_core_answer_pending(&R.core, s)) R.now += ms;
    return s->responded;
}
static struct qcom_iris_session_ops session_ops[8];
static void open_session(struct qcom_iris_session *s, enum qcom_iris_codec codec) {
    struct qcom_iris_session_ops *ops = NULL;
    for (unsigned i = 0; i < 8 && !ops; ++i) if (!session_ops[i].context || session_ops[i].context == s) ops = &session_ops[i];
    assert(ops);
    *ops = (struct qcom_iris_session_ops){.context = s, .send = session_send, .allocate = session_allocate,
                                          .release = session_release, .wait = session_wait};
    qcom_iris_session_init(s, ops, &R.core.header_id, &R.core.packet_id, qcom_iris_core_session_id(&R.core), false, codec, 1);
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
    assert(!interrupt());
    assert(!strcmp(R.line, "iris: system error 0x05000001: hung"));
}

/* The interrupt line is open while the hardware is powered and the firmware lives, and closed otherwise. */
static void test_interrupt_line(void) {
    static struct qcom_iris_session s;
    boot();
    assert(!R.masked && !R.line_count.disabled);
    for (unsigned round = 0; round < 3; ++round) {
        /* a watchdog, then the recovery (rounds 0 and 2) or a session's close that stops the firmware and the next open */
        open_session(&s, QcomIrisCodecH264);
        R.intr = 1u << 3;
        assert(!interrupt() && R.masked && R.line_count.disabled == 1);
        R.intr = 0;
        if (round != 1) {
            qcom_iris_core_recover(&R.core);
            assert(qcom_iris_core_close_session(&R.core, &s) == -EIO);
        } else {
            assert(qcom_iris_core_close_session(&R.core, &s) != 0);
            assert(!R.core.powered && R.masked);
            assert(qcom_iris_core_get(&R.core) == 0 && qcom_iris_core_init(&R.core) == 0);
            qcom_iris_core_put(&R.core);
        }
        assert(R.core.state == QcomIrisCoreInit && !R.masked && !R.line_count.disabled);
        /* any other error leaves the line open until the power goes */
        deliver(0, HFI_SYS_ERROR_WD_TIMEOUT + 1, 0, HFI_PORT_NONE);
        assert(!R.masked);
        qcom_iris_core_deinit(&R.core);
        assert(R.masked && R.line_count.disabled == 1);
        assert(qcom_iris_core_get(&R.core) == 0 && qcom_iris_core_init(&R.core) == 0);
        qcom_iris_core_put(&R.core);
        assert(!R.masked && !R.line_count.disabled);
    }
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

/* ---- closing ---- */
static struct qcom_iris_session A, B;
static uint32_t answer_flags;

static void answer_close(void) {
    R.open_id = 0;   /* any answer ends the session, without the success flag too */
    deliver(A.session_id, HFI_CMD_CLOSE, answer_flags, HFI_PORT_NONE);
}
static void forget_session(void) { R.open_id = 0; deliver(A.session_id, HFI_ERROR_UNKNOWN_SESSION, 0, HFI_PORT_NONE); }
static void crash(void) { deliver(0, HFI_SYS_ERROR_WD_TIMEOUT + 1, 0, HFI_PORT_NONE); }
static void crash_and_recover(void) { crash(); qcom_iris_core_recover(&R.core); }
static void late_stop_answer(void) { deliver(A.session_id, HFI_CMD_STOP, HFI_FW_FLAGS_SUCCESS, HFI_PORT_BITSTREAM); }

/* A decoder that streams its input, with B open beside it. */
static void streaming(void) {
    boot();
    open_session(&B, QcomIrisCodecHevc);
    open_session(&A, QcomIrisCodecH264);
    assert(qcom_iris_decoder_set_format(&A, 1920, 1080) == 0 && qcom_iris_decoder_start_input(&A) == 0);
    assert(R.buffers && in_use(A.session_id) && A.state == QcomIrisInputStreaming);
    answer_flags = HFI_FW_FLAGS_SUCCESS;
    R.while_waiting = answer_close;
}
static void session_error(void) {
    deliver(A.session_id, HFI_ERROR_STREAM_UNSUPPORTED, 0, HFI_PORT_NONE);
    assert(A.state == QcomIrisError);
}
/* Returns the milliseconds waited for nothing. The client unmaps its buffers after it. */
static unsigned close_a(int expected) {
    const uint64_t from = R.now;
    assert(qcom_iris_core_close_session(&R.core, &A) == expected);
    assert(!in_use(A.session_id) && !R.buffers && A.state == QcomIrisDeinit);
    for (unsigned i = 0; i < QcomIrisMaxSessions; ++i) assert(R.core.sessions[i] != &A);
    return (unsigned)(R.now - from);
}
static void firmware_kept(void) {
    assert(R.starts == 1 && R.running && R.core.state == QcomIrisCoreInit && B.state == QcomIrisInit);
}
/* Stopped once, the other session told, and a new session starts it again whatever recovery was still scheduled. */
static void firmware_stopped(void) {
    assert(R.starts == 1 && !R.running && !R.core.powered && R.core.state == QcomIrisCoreDeinit && !R.core.usage);
    assert(B.state == QcomIrisError);
    qcom_iris_core_recover(&R.core);
    assert(R.starts == 1);
    assert(qcom_iris_core_get(&R.core) == 0 && qcom_iris_core_init(&R.core) == 0);
    qcom_iris_core_put(&R.core);
    qcom_iris_core_recover(&R.core);
    assert(R.starts == 2 && R.running && R.core.state == QcomIrisCoreInit);
    /* the other session belongs to the firmware that is gone: nothing to ask the new one */
    const unsigned closes = R.closes;
    const uint64_t from = R.now;
    qcom_iris_core_close_session(&R.core, &B);
    assert(R.closes == closes && R.now == from && R.starts == 2 && R.running);
    open_session(&A, QcomIrisCodecH264);
    R.while_waiting = answer_close;
    answer_flags = HFI_FW_FLAGS_SUCCESS;
    close_a(0);
}

static void test_close_answered(void) {
    streaming();
    assert(close_a(0) == 0 && R.closes == 1);
    firmware_kept();

    streaming(); /* a session error does not end the wait */
    session_error();
    assert(close_a(0) == 0 && R.closes == 1);
    firmware_kept();

    streaming(); /* the firmware does not have the session any more */
    session_error();
    R.while_waiting = forget_session;
    assert(close_a(0) == 0);
    firmware_kept();

    streaming(); /* answered without the success flag: the session is over all the same, the other one goes on */
    answer_flags = 0;
    assert(close_a(0) == 0 && R.closes == 1);
    firmware_kept();
}

static void test_close_not_answered(void) {
    streaming();
    session_error();
    R.while_waiting = NULL;
    assert(close_a(-ETIMEDOUT) == 1000);
    assert(strstr(R.line, "not closed") && B.last_error == QCOM_IRIS_ERROR_STOPPED);
    firmware_stopped();

    streaming(); /* the command cannot be sent: the core sleeps and does not wake */
    R.core.powered = false;
    R.core.suspended = true;
    R.power_fails = true;
    R.running = false;
    assert(close_a(-EBUSY) == 0);
    R.power_fails = false;
    firmware_stopped();
}

static void test_close_and_system_error(void) {
    streaming(); /* failed already, still powered until the recovery: stopped at once */
    crash();
    assert(R.running && R.recoveries_asked == 1);
    assert(close_a(-EINVAL) == 0 && R.closes == 0);
    firmware_stopped();

    streaming(); /* fails during the wait */
    session_error();
    R.while_waiting = crash;
    assert(close_a(-ETIMEDOUT) == 0);
    firmware_stopped();

    streaming(); /* fails and is started again during the wait: the new one is left alone */
    session_error();
    R.while_waiting = crash_and_recover;
    assert(close_a(-ETIMEDOUT) == 0);
    assert(R.starts == 2 && R.running && R.core.state == QcomIrisCoreInit);
}

static void test_close_after_stop(void) {
    streaming(); /* STOP not answered: CLOSE goes out then, once, and STOP's late answer is not CLOSE's */
    R.while_waiting = NULL;
    assert(qcom_iris_session_stop(&A, true) == -ETIMEDOUT && R.stops == 1 && R.closes == 1);
    R.while_waiting = late_stop_answer;
    assert(close_a(-ETIMEDOUT) == 1000 && R.closes == 1);
    firmware_stopped();

    streaming(); /* CLOSE's answer came before the client closed */
    R.while_waiting = NULL;
    assert(qcom_iris_session_stop(&A, true) == -ETIMEDOUT);
    answer_close();
    assert(close_a(0) == 0 && R.closes == 1);
    firmware_kept();

    streaming(); /* a session error ends the wait for STOP's answer, not the one for CLOSE's */
    R.while_waiting = session_error;
    const uint64_t from = R.now;
    assert(qcom_iris_session_stop(&A, true) == -ETIMEDOUT && R.now == from);
    R.while_waiting = answer_close;
    assert(close_a(0) == 0 && R.closes == 1);
    firmware_kept();
}

int main(void) {
    test_close_answered();
    test_close_not_answered();
    test_close_and_system_error();
    test_close_after_stop();
    test_system_error_line();
    test_session_error_line();
    test_interrupt_line();
    free(R.uc);
    printf("PASS: iris_core_host_test (system error reason, session error lines, buffers released only when the firmware is done, interrupt line after a watchdog)\n");
    return 0;
}
