/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Gate C real-source Mac host ASan+UBSan unit test for the iris core (IrisCore.c) with its sessions, queues and system messages,
 * against a firmware model that reads the command queue and answers through the message queue: closing a session releases its
 * buffers only when the firmware is done with them, with the hardware powered, and a session of a firmware that is gone sends
 * nothing to the next one. */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "QcomIrisCore.h"

enum { UcAddress = 0x25800000u, IntrStatus = 0xb000cu, CtrlStatus = 0xa004cu, SoftInterrupt = 0xa0150u, MaxIds = 64 };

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
    bool loaded;                    /* the firmware runs (or sleeps in a power collapse with its sessions kept) */
    bool powered;                   /* its hardware */
    bool power_fails;
    bool pc_ready;                  /* the firmware is idle: a suspend power-collapses the hardware */
    bool open[MaxIds];              /* the sessions the firmware has: their buffers are its own, from OPEN until it says closed */
    unsigned stops, closes, starts; /* STOP and CLOSE commands it got, times it was loaded */
    unsigned unloads;               /* shutdowns asked of the secure world: one per load at most */
    unsigned buffers[MaxIds];       /* internal buffers allocated and not released, by session */
    unsigned signals;               /* wakes of a waiting session */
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

/* Reads the commands. */
static void commands(void) {
    volatile struct qcom_iris_queue_header *h = queue(QcomIrisCmdQ);
    while (h->read_idx != h->write_idx) {
        uint8_t message[4096];
        uint32_t size;
        memcpy(&size, queue_bytes(QcomIrisCmdQ) + h->read_idx * 4, 4);
        assert(size <= sizeof message && h->read_idx * 4 + size < QCOM_IRIS_IFACEQ_QUEUE_SIZE);
        memcpy(message, queue_bytes(QcomIrisCmdQ) + h->read_idx * 4, size);
        h->read_idx += size / 4;
        assert(R.loaded);
        for (const struct qcom_iris_hfi_packet *p = qcom_iris_hfi_next(message, NULL); p; p = qcom_iris_hfi_next(message, p)) {
            if (p->type == HFI_CMD_OPEN) {assert(p->payload[0] < MaxIds); R.open[p->payload[0]] = true;}
            else if (p->type == HFI_CMD_STOP) R.stops++;
            else if (p->type == HFI_CMD_CLOSE) R.closes++;
        }
    }
}
static bool in_use(uint32_t session) { return R.loaded && R.open[session]; }

/* ---- the platform ---- */
static uint32_t vpu_read(void *c, uint32_t at) {
    (void)c;
    return at == IntrStatus ? R.intr : at == CtrlStatus ? (R.pc_ready ? 0x101u : 1u) : 0u;
}
static void vpu_write(void *c, uint32_t at, uint32_t v) { (void)c; (void)v; if (at == SoftInterrupt) commands(); }
static void vpu_delay(void *c, unsigned us) { (void)c; (void)us; }
static int ok(void *c) { (void)c; return 0; }
static void nothing(void *c) { (void)c; }
static int power_on(void *c) { (void)c; if (R.power_fails) return -EIO; R.powered = true; return 0; }
static void power_off(void *c) { (void)c; R.powered = false; }
static int load(void *c) { (void)c; R.loaded = true; memset(R.open, 0, sizeof R.open); R.starts++; return 0; }
static void unload(void *c) { (void)c; assert(R.loaded); R.loaded = false; R.unloads++; }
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
    .context = NULL, .power_on_controller = power_on, .power_on_hardware = ok, .set_hwmode = ok, .clear_hwmode = nothing,
    .power_off_hardware = nothing, .power_off_controller = power_off, .load_firmware = load, .unload_firmware = unload,
    .set_remote_state = remote_state, .enable_irq = enable_irq, .disable_irq = disable_irq, .wait_init = wait_init,
    .signal_init = nothing, .schedule_recovery = schedule_recovery, .schedule_suspend = schedule_suspend, .now_ms = now_ms,
    .log = log_line,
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
    R.buffers[((struct qcom_iris_session *)c)->session_id]++;
    return 0;
}
/* The unmapping: never of a buffer the firmware has, and with the hardware powered (the SMMU's invalidation needs it) unless it
 * cannot be powered at all. */
static void session_release(void *c, void *handle) {
    const uint32_t id = ((struct qcom_iris_session *)c)->session_id;
    assert(c == handle && R.buffers[id]);
    assert(!in_use(id));
    assert(R.powered || R.power_fails);
    R.buffers[id]--;
}
/* The kernel's wait: until the answer is no longer pending, or the time is over. */
static bool session_wait(void *c, struct qcom_iris_session *s, unsigned ms) {
    assert(c == s && ms == 1000);
    if (qcom_iris_core_answer_pending(&R.core, s) && R.while_waiting) R.while_waiting();
    if (qcom_iris_core_answer_pending(&R.core, s)) R.now += ms;
    return s->responded;
}
static void session_signal(void *c, struct qcom_iris_session *s) { assert(c == s); R.signals++; }
static struct qcom_iris_session_ops session_ops[8];
static void open_session(struct qcom_iris_session *s, enum qcom_iris_codec codec) {
    struct qcom_iris_session_ops *ops = NULL;
    for (unsigned i = 0; i < 8 && !ops; ++i) if (!session_ops[i].context || session_ops[i].context == s) ops = &session_ops[i];
    assert(ops);
    *ops = (struct qcom_iris_session_ops){.context = s, .send = session_send, .allocate = session_allocate,
                                          .release = session_release, .wait = session_wait, .signal = session_signal};
    qcom_iris_session_init(s, ops, &R.core.header_id, &R.core.packet_id, qcom_iris_core_session_id(&R.core), false, codec, 1);
    assert(s->session_id < MaxIds);
    assert(qcom_iris_core_add_session(&R.core, s) == 0);
    assert(qcom_iris_session_open(s) == 0);
}

/* ---- closing ---- */
static struct qcom_iris_session A, B;
static uint32_t answer_flags;

static void answer_close(void) {
    R.open[A.session_id] = false;   /* any answer ends the session, without the success flag too */
    deliver(A.session_id, HFI_CMD_CLOSE, answer_flags, HFI_PORT_NONE);
}
static void forget_session(void) { R.open[A.session_id] = false; deliver(A.session_id, HFI_ERROR_UNKNOWN_SESSION, 0, HFI_PORT_NONE); }
static void crash(void) { deliver(0, HFI_SYS_ERROR_WD_TIMEOUT + 1, 0, HFI_PORT_NONE); }
static void crash_and_recover(void) { crash(); qcom_iris_core_recover(&R.core); }
/* One message: the firmware does not know the session, and answers its CLOSE without the success flag. */
static void forget_and_refuse(void) {
    uint8_t message[128];
    struct qcom_iris_hfi_writer w;
    R.open[A.session_id] = false;
    qcom_iris_hfi_begin(&w, message, sizeof message, A.session_id, ++R.message_id);
    qcom_iris_hfi_add(&w, HFI_ERROR_UNKNOWN_SESSION, 0, HFI_PAYLOAD_NONE, HFI_PORT_NONE, R.message_id, NULL, 0);
    qcom_iris_hfi_add(&w, HFI_CMD_CLOSE, 0, HFI_PAYLOAD_NONE, HFI_PORT_NONE, R.message_id, NULL, 0);
    const uint32_t size = qcom_iris_hfi_size(&w);
    volatile struct qcom_iris_queue_header *h = queue(QcomIrisMsgQ);
    memcpy(queue_bytes(QcomIrisMsgQ) + h->write_idx * 4, message, size);
    h->write_idx += size / 4;
    qcom_iris_core_thread(&R.core);
}
/* Idle long enough: the autosuspend power-collapses the hardware. */
static void collapse(void) {
    R.now += 100000;
    R.pc_ready = true;
    qcom_iris_core_autosuspend(&R.core);
    R.pc_ready = false;
    assert(R.core.suspended && !R.powered);
}
static void late_stop_answer(void) { deliver(A.session_id, HFI_CMD_STOP, HFI_FW_FLAGS_SUCCESS, HFI_PORT_BITSTREAM); }

/* Two decoders that stream their input, A and B, each with internal buffers of its own. */
static void streaming(void) {
    boot();
    open_session(&B, QcomIrisCodecHevc);
    open_session(&A, QcomIrisCodecH264);
    assert(qcom_iris_decoder_set_format(&B, 1280, 720) == 0 && qcom_iris_decoder_start_input(&B) == 0);
    assert(qcom_iris_decoder_set_format(&A, 1920, 1080) == 0 && qcom_iris_decoder_start_input(&A) == 0);
    assert(R.buffers[A.session_id] && R.buffers[B.session_id] && in_use(A.session_id) && in_use(B.session_id));
    assert(A.state == QcomIrisInputStreaming && B.state == QcomIrisInputStreaming);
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
    assert(!in_use(A.session_id) && !R.buffers[A.session_id] && A.state == QcomIrisDeinit);
    for (unsigned i = 0; i < QcomIrisMaxSessions; ++i) assert(R.core.sessions[i] != &A);
    return (unsigned)(R.now - from);
}
static void firmware_kept(void) {
    assert(R.starts == 1 && R.loaded && R.core.state == QcomIrisCoreInit && B.state == QcomIrisInputStreaming);
}
/* Stopped once, its hardware left powered for the client's unmapping (when it could be powered), the other session told; a new
 * session waits for the recovery, which powers the hardware off and starts the firmware again. */
static void firmware_stopped(bool powered) {
    assert(R.starts == 1 && !R.loaded && R.powered == powered && R.core.state == QcomIrisCoreError && R.recoveries_asked);
    assert(B.state == QcomIrisError);
    assert(qcom_iris_core_init(&R.core) == -EINVAL);
    R.power_fails = false;
    qcom_iris_core_recover(&R.core);
    assert(R.starts == 2 && R.loaded && R.powered && R.core.state == QcomIrisCoreInit && !R.core.usage);
    qcom_iris_core_recover(&R.core);   /* a recovery asked for twice does nothing to the firmware that runs */
    assert(R.starts == 2);
    /* the other session belongs to the firmware that is gone: nothing to ask the new one */
    const unsigned closes = R.closes;
    const uint64_t from = R.now;
    assert(qcom_iris_core_close_session(&R.core, &B) == -EIO);
    assert(R.closes == closes && R.now == from && !R.buffers[B.session_id] && R.starts == 2 && R.loaded);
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

    streaming(); /* nor when it says so and answers the CLOSE without the success flag in the same message */
    R.while_waiting = forget_and_refuse;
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
    firmware_stopped(true);

    streaming(); /* the command cannot be sent: the core sleeps and does not wake */
    R.core.powered = false;
    R.core.suspended = true;
    R.power_fails = true;
    R.powered = false;
    assert(close_a(-EBUSY) == 0);
    firmware_stopped(false);
}

static void test_close_and_system_error(void) {
    streaming(); /* failed already, still powered until the recovery: stopped at once */
    crash();
    assert(R.loaded && R.recoveries_asked == 1);
    assert(close_a(-EINVAL) == 0 && R.closes == 0);
    firmware_stopped(true);

    streaming(); /* fails during the wait */
    session_error();
    R.while_waiting = crash;
    assert(close_a(-ETIMEDOUT) == 0);
    firmware_stopped(true);

    streaming(); /* fails and is started again during the wait: the new one is left alone */
    session_error();
    R.while_waiting = crash_and_recover;
    assert(close_a(-ETIMEDOUT) == 0);
    assert(R.starts == 2 && R.loaded && R.core.state == QcomIrisCoreInit);
}

static void test_close_after_stop(void) {
    streaming(); /* STOP not answered: CLOSE goes out then, once, and STOP's late answer is not CLOSE's */
    R.while_waiting = NULL;
    assert(qcom_iris_session_stop(&A, true) == -ETIMEDOUT && R.stops == 1 && R.closes == 1);
    R.while_waiting = late_stop_answer;
    assert(close_a(-ETIMEDOUT) == 1000 && R.closes == 1);
    firmware_stopped(true);

    streaming(); /* STOP and the CLOSE after it not answered, and the hardware power-collapsed since: woken to be unmapped */
    R.while_waiting = NULL;
    assert(qcom_iris_session_stop(&A, true) == -ETIMEDOUT && R.closes == 1);
    collapse();
    assert(close_a(-ETIMEDOUT) == 1000 && R.closes == 1);
    firmware_stopped(true);

    streaming(); /* CLOSE's answer came before the client closed */
    R.while_waiting = NULL;
    assert(qcom_iris_session_stop(&A, true) == -ETIMEDOUT);
    answer_close();
    assert(close_a(0) == 0 && R.closes == 1);
    firmware_kept();

    streaming(); /* a session error ends the wait for STOP's answer (the waiter is woken), not the one for CLOSE's */
    R.while_waiting = session_error;
    const uint64_t from = R.now;
    const unsigned signals = R.signals;
    assert(qcom_iris_session_stop(&A, true) == -ETIMEDOUT && R.now == from && R.signals > signals);
    R.while_waiting = answer_close;
    assert(close_a(0) == 0 && R.closes == 1);
    firmware_kept();
}

/* While A waits for STOP with the lock dropped, B's close is not answered and stops the firmware, and the firmware is started again
 * (by the recovery, or by a client's open where the core is left down). */
static unsigned commands_at_restart;
static void b_not_closed_then_restart(void) {
    R.while_waiting = NULL;
    assert(qcom_iris_core_close_session(&R.core, &B) == -ETIMEDOUT);
    if (R.core.state == QcomIrisCoreError) qcom_iris_core_recover(&R.core);
    else {assert(qcom_iris_core_get(&R.core) == 0 && qcom_iris_core_init(&R.core) == 0); qcom_iris_core_put(&R.core);}
    assert(R.starts == 2 && R.loaded);
    commands_at_restart = R.stops + R.closes;
}
static void test_stale_session(void) {
    streaming();
    R.while_waiting = b_not_closed_then_restart;
    assert(qcom_iris_session_stop(&A, true) != 0 && A.state == QcomIrisError);
    assert(R.stops + R.closes == commands_at_restart);   /* nothing of A's reached the new firmware */
    close_a(-EIO);
    assert(R.stops + R.closes == commands_at_restart && R.starts == 2 && R.loaded);
}

/* B is left from the stopped firmware; the recovery started it again and it power-collapsed since: B's close sends nothing and
 * unmaps with the hardware woken. Where the recovery could not power the hardware, nothing can. */
static void test_stale_session_later(void) {
    streaming();
    session_error();
    R.while_waiting = NULL;
    assert(close_a(-ETIMEDOUT) == 1000);
    qcom_iris_core_recover(&R.core);
    assert(R.starts == 2 && R.core.state == QcomIrisCoreInit && !R.core.usage);
    collapse();
    unsigned commands = R.stops + R.closes;
    assert(qcom_iris_core_close_session(&R.core, &B) == -EIO);
    assert(!R.buffers[B.session_id] && R.stops + R.closes == commands && !R.core.usage);

    streaming(); /* the recovery fails */
    session_error();
    R.while_waiting = NULL;
    assert(close_a(-ETIMEDOUT) == 1000);
    R.power_fails = true;
    qcom_iris_core_recover(&R.core);
    assert(R.core.state == QcomIrisCoreDeinit && !R.powered && !R.core.usage);
    commands = R.stops + R.closes;
    assert(qcom_iris_core_close_session(&R.core, &B) == -EIO);
    assert(!R.buffers[B.session_id] && R.stops + R.closes == commands && !R.core.usage);
    R.power_fails = false;
    assert(qcom_iris_core_get(&R.core) == 0 && qcom_iris_core_init(&R.core) == 0);   /* the next open starts it */
    qcom_iris_core_put(&R.core);
    assert(R.starts == 2 && R.loaded && R.powered);
}

/* The interrupt line is open while the hardware is powered and the firmware lives, and closed otherwise: after a watchdog the recovery
 * hears the new firmware's answer to the system init, also where a session's close stopped the failed firmware first. */
static void test_interrupt_line(void) {
    static struct qcom_iris_session s;
    boot();
    assert(!R.masked && !R.line_count.disabled);
    for (unsigned round = 0; round < 2; ++round) {
        open_session(&s, QcomIrisCodecH264);
        R.intr = 1u << 3;
        assert(!interrupt() && R.masked && R.core.state == QcomIrisCoreError);
        R.intr = 0;
        if (round == 1) assert(qcom_iris_core_close_session(&R.core, &s) == -EINVAL);
        qcom_iris_core_recover(&R.core);
        assert(R.core.state == QcomIrisCoreInit && !R.masked && !R.line_count.disabled);
        if (round == 0) assert(qcom_iris_core_close_session(&R.core, &s) == -EIO);
        /* any other error leaves the line open until the power goes */
        deliver(0, HFI_SYS_ERROR_WD_TIMEOUT + 1, 0, HFI_PORT_NONE);
        assert(!R.masked && R.core.state == QcomIrisCoreError);
        qcom_iris_core_recover(&R.core);
        assert(R.core.state == QcomIrisCoreInit && !R.masked && !R.line_count.disabled);
    }
}

/* The firmware is stopped by a close that is not answered and by the tablet's sleep with the core failed, in either order, and by the
 * deinit of the recovery after them: it is unloaded once per load and its run ends once. */
static void crash_and_sleep(void) {
    crash();
    assert(qcom_iris_core_rest(&R.core) == 0 && !R.powered && !R.loaded);
    qcom_iris_core_rest_over(&R.core);
}
static void test_stopped_once(void) {
    streaming(); /* not closed: stopped with the hardware powered; the sleep comes before the recovery */
    session_error();
    R.while_waiting = NULL;
    unsigned run = R.core.firmware_run;
    assert(close_a(-ETIMEDOUT) == 1000 && R.unloads == 1 && R.core.firmware_run == run + 1 && R.powered);
    assert(qcom_iris_core_rest(&R.core) == 0 && !R.powered && R.unloads == 1 && R.core.firmware_run == run + 1);
    assert(qcom_iris_core_rest(&R.core) == 0 && R.unloads == 1);   /* asked twice */
    qcom_iris_core_rest_over(&R.core);
    assert(R.core.state == QcomIrisCoreInit && R.starts == 2 && R.loaded && R.unloads == 1 && R.core.firmware_run == run + 1);
    assert(qcom_iris_core_close_session(&R.core, &B) == -EIO && R.unloads == 1 && R.loaded);
    open_session(&A, QcomIrisCodecH264);   /* the firmware loaded by the recovery is stopped in its turn */
    session_error();
    assert(close_a(-ETIMEDOUT) == 1000 && R.unloads == 2 && !R.loaded && R.core.firmware_run == run + 2);

    streaming(); /* failed, and the sleep stops it: the next close finds its session's run ended and stops nothing */
    crash();
    run = R.core.firmware_run;
    assert(qcom_iris_core_rest(&R.core) == 0 && !R.powered && R.unloads == 1 && R.core.firmware_run == run + 1);
    assert(qcom_iris_core_rest(&R.core) == 0 && R.unloads == 1 && R.core.firmware_run == run + 1);   /* asked twice */
    qcom_iris_core_rest_over(&R.core);
    assert(R.core.state == QcomIrisCoreInit && R.starts == 2 && R.loaded && R.unloads == 1 && R.core.firmware_run == run + 1);
    close_a(-EIO);
    assert(R.unloads == 1 && R.loaded && R.starts == 2 && R.core.state == QcomIrisCoreInit);

    streaming(); /* the same during a close's wait: after it the session's run has ended, and the new firmware is left alone */
    session_error();
    R.while_waiting = crash_and_sleep;
    run = R.core.firmware_run;
    assert(close_a(-ETIMEDOUT) == 0);
    assert(R.core.state == QcomIrisCoreInit && R.starts == 2 && R.loaded && R.unloads == 1 && R.core.firmware_run == run + 1);
    assert(qcom_iris_core_close_session(&R.core, &B) == -EIO && R.unloads == 1 && R.loaded);
}

int main(void) {
    test_close_answered();
    test_close_not_answered();
    test_close_and_system_error();
    test_close_after_stop();
    test_stale_session();
    test_stale_session_later();
    test_interrupt_line();
    test_stopped_once();
    free(R.uc);
    printf("PASS: iris_core_host_test (buffers released only when the firmware is done, powered; no command from a stale session; interrupt line after a watchdog; stopped once per load)\n");
    return 0;
}
