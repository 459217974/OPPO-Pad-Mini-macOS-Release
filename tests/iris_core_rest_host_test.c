/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Gate C real-source Mac host ASan+UBSan unit test: the iris core (IrisCore.c) before and after the tablet's sleep, against a firmware model
 * that reads the command queue and answers through the message queue. A core at rest is powered off with its sessions kept; one at work keeps
 * its power; answers that came meanwhile are read. */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "QcomIrisCore.h"

enum { TzCpuStatus = 0xc0010u, UcAddress = 0x25800000u, IntrStatus = 0xb000cu, CtrlStatus = 0xa004cu, SoftInterrupt = 0xa0150u, CorePowerStatus = 0xb0080u, MaxIds = 64 };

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
    bool own_control;               /* the hardware switches its codec half off by itself between pictures */
    bool masked;                    /* the interrupt line */
    bool pc_ready;                  /* the firmware is idle: a suspend power-collapses the hardware */
    bool idle;                      /* idle, but it has to be told to prepare for that */
    bool runs;                      /* what the secure firmware was told: the core may run */
    unsigned suspends_asked;
    unsigned touched_without_power; /* reads and writes of the core's registers with its supply off */
    bool open[MaxIds];              /* the sessions the firmware has: their buffers are its own, from OPEN until it says closed */
    unsigned stops, closes, starts; /* STOP and CLOSE commands it got, times it was loaded */
    unsigned buffers[MaxIds];       /* internal buffers allocated and not released, by session */
    unsigned signals;               /* wakes of a waiting session */
    void (*while_waiting)(void);    /* what happens during a wait for an answer; none: the wait times out */
} R;

/* ---- the firmware's side of the queues ---- */
static volatile struct qcom_iris_queue_header *queue(unsigned id) {
    return &((volatile struct qcom_iris_queue_table *)R.uc)->q_hdr[id];
}
static uint8_t *queue_bytes(unsigned id) {
    return R.uc + sizeof(struct qcom_iris_queue_table) + (size_t)id * QCOM_IRIS_IFACEQ_QUEUE_SIZE;
}
/* The interrupt, with the primary handler's mask before it and what irqThread does after it. None comes while the line is masked. */
static bool interrupt(void) {
    if (R.masked) return false;
    R.masked = true;
    if (qcom_iris_core_thread(&R.core)) R.masked = false;
    return true;
}
static void irq_enable(void *c) { (void)c; R.masked = false; }
static void irq_disable(void *c) { (void)c; R.masked = true; }
static bool deliver(uint32_t session, uint32_t type, uint32_t flags, uint32_t port) {
    uint8_t message[128];
    struct qcom_iris_hfi_writer w;
    qcom_iris_hfi_begin(&w, message, sizeof message, session, ++R.message_id);
    qcom_iris_hfi_add(&w, type, flags, HFI_PAYLOAD_NONE, port, R.message_id, NULL, 0);
    const uint32_t size = qcom_iris_hfi_size(&w);
    volatile struct qcom_iris_queue_header *h = queue(QcomIrisMsgQ);
    assert(size && h->write_idx * 4 + size < QCOM_IRIS_IFACEQ_QUEUE_SIZE);
    memcpy(queue_bytes(QcomIrisMsgQ) + h->write_idx * 4, message, size);
    h->write_idx += size / 4;
    return interrupt();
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
            else if (p->type == HFI_CMD_POWER_COLLAPSE) R.pc_ready = R.idle;
            else if (p->type == HFI_CMD_STOP) R.stops++;
            else if (p->type == HFI_CMD_CLOSE) R.closes++;
        }
    }
}
static bool in_use(uint32_t session) { return R.loaded && R.open[session]; }

/* ---- the platform ---- */
static uint32_t vpu_read(void *c, uint32_t at) {
    (void)c;
    if (!R.powered || (R.own_control && at == CorePowerStatus)) R.touched_without_power++;
    return at == IntrStatus ? R.intr : at == CtrlStatus ? (R.pc_ready ? 0x101u : R.idle ? 0x40000001u : 1u) : at == TzCpuStatus ? R.idle : 0u;
}
static void vpu_write(void *c, uint32_t at, uint32_t v) {
    (void)c; (void)v;
    if (!R.powered) R.touched_without_power++;
    if (at == SoftInterrupt) commands();
}
static void vpu_delay(void *c, unsigned us) { (void)c; (void)us; }
static int ok(void *c) { (void)c; return 0; }
static int hwmode(void *c) { (void)c; R.own_control = true; return 0; }
static void no_hwmode(void *c) { (void)c; assert(R.powered); R.own_control = false; }
static void nothing(void *c) { (void)c; }
static int power_on(void *c) { (void)c; if (R.power_fails) return -EIO; R.powered = true; return 0; }
/* A firmware that stays loaded: the secure one has to know before its supply goes. */
static void power_off(void *c) { (void)c; assert(!R.own_control && !(R.loaded && R.runs)); R.powered = false; }
static int load(void *c) { (void)c; R.loaded = R.runs = true; memset(R.open, 0, sizeof R.open); R.starts++; return 0; }
static void unload(void *c) { (void)c; R.loaded = false; }
static int remote_state(void *c, bool resume) { (void)c; R.runs = resume; return 0; }
static bool wait_init(void *c, unsigned ms) {
    (void)c; (void)ms;
    return deliver(0, HFI_CMD_INIT, HFI_FW_FLAGS_SUCCESS, HFI_PORT_NONE);
}
static void schedule_recovery(void *c, unsigned ms) { (void)c; (void)ms; R.recoveries_asked++; }
static void schedule_suspend(void *c, unsigned ms) { (void)c; (void)ms; R.suspends_asked++; }
static uint64_t now_ms(void *c) { (void)c; return R.now; }
static void log_line(void *c, const char *text) {
    (void)c;
    assert(strlen(text) < sizeof R.line);
    strcpy(R.line, text);
    R.lines++;
}
static const struct qcom_iris_core_ops kOps = {
    NULL, power_on, ok, hwmode, no_hwmode, nothing, power_off, load, unload, remote_state, irq_enable, irq_disable, wait_init, nothing,
    schedule_recovery, schedule_suspend, now_ms, log_line,
};

static void boot(void) {
    free(R.uc);
    memset(&R, 0, sizeof R);
    R.uc = calloc(1, qcom_iris_uc_region_size());
    assert(R.uc);
    R.now = 100000;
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
static void session_release(void *c, void *handle) {
    const uint32_t id = ((struct qcom_iris_session *)c)->session_id;
    assert(c == handle && R.buffers[id]);
    R.buffers[id]--;
}
/* The kernel's wait: until the answer is no longer pending, or the time is over. */
static bool session_wait(void *c, struct qcom_iris_session *s, unsigned ms) {
    assert(c == s && ms == 1000);
    if (!s->responded && R.while_waiting) R.while_waiting();
    if (!s->responded) R.now += ms;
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

static struct qcom_iris_session A, B;

static void answer_close(void) {
    R.open[A.session_id] = false;
    deliver(A.session_id, HFI_CMD_CLOSE, HFI_FW_FLAGS_SUCCESS, HFI_PORT_NONE);
}
static void crash(void) { deliver(0, HFI_SYS_ERROR_WD_TIMEOUT + 1, 0, HFI_PORT_NONE); }

/* Two decoders that stream their input, A and B, each with internal buffers of its own. */
static void streaming(void) {
    boot();
    open_session(&B, QcomIrisCodecHevc);
    open_session(&A, QcomIrisCodecH264);
    assert(qcom_iris_decoder_set_format(&B, 1280, 720) == 0 && qcom_iris_decoder_start_input(&B) == 0);
    assert(qcom_iris_decoder_set_format(&A, 1920, 1080) == 0 && qcom_iris_decoder_start_input(&A) == 0);
    assert(R.buffers[A.session_id] && R.buffers[B.session_id] && in_use(A.session_id) && in_use(B.session_id));
    assert(A.state == QcomIrisInputStreaming && B.state == QcomIrisInputStreaming);
    R.while_waiting = answer_close;
}
/* The next command after a sleep, as IrisMedia.cpp sends one: with the core taken for it. */
static int close_a(void) {
    const int ret = qcom_iris_core_get(&R.core);
    if (ret) return ret;
    const int closed = qcom_iris_session_close(&A);
    qcom_iris_core_put(&R.core);
    return closed;
}

/* Without a session and never powered: nothing to do, before the sleep and after it. */
static void test_rest_never_used(void) {
    boot();
    R.now += 100000;
    R.pc_ready = true;
    qcom_iris_core_autosuspend(&R.core);
    R.pc_ready = false;
    assert(R.core.suspended && !R.powered);
    assert(qcom_iris_core_rest(&R.core) == 0);
    qcom_iris_core_rest_over(&R.core);
    assert(!R.powered && R.core.state == QcomIrisCoreInit && R.starts == 1 && R.touched_without_power == 0);
}
/* The tablet's sleep takes the supply away while two sessions are open and decode: off before it, with the sessions kept. */
static void test_rest_idle(void) {
    streaming();
    assert(R.powered && !R.core.suspended && qcom_iris_core_rest(&R.core) == -EAGAIN && R.powered && R.lines == 0);   /* a picture is at work */
    R.pc_ready = true;
    assert(qcom_iris_core_rest(&R.core) == 0 && !R.powered && R.core.suspended && R.loaded);
    assert(qcom_iris_core_rest(&R.core) == 0);   /* already */
    R.pc_ready = false;
    qcom_iris_core_rest_over(&R.core);
    assert(!R.powered && R.core.state == QcomIrisCoreInit && in_use(A.session_id) && in_use(B.session_id) && R.starts == 1);   /* nobody wants it yet */
    assert(close_a() == 0 && R.powered && !in_use(A.session_id) && in_use(B.session_id));   /* the next command does */
    assert(R.touched_without_power == 0);
}
/* An idle firmware that is not ready yet is told to prepare, as before an autosuspend. */
static void test_rest_prepares(void) {
    streaming();
    R.idle = true;
    assert(qcom_iris_core_rest(&R.core) == 0 && !R.powered && R.core.suspended && R.loaded && R.pc_ready);
    R.idle = R.pc_ready = false;
    qcom_iris_core_rest_over(&R.core);
    assert(close_a() == 0 && R.starts == 1 && R.touched_without_power == 0);
}
/* Somebody waits for an answer meanwhile, and it came just before the supply went. */
static void test_rest_with_a_waiter(void) {
    streaming();
    assert(qcom_iris_core_get(&R.core) == 0 && R.core.usage == 1);
    R.masked = true;   /* the interrupt thread has not run */
    A.responded = false;
    A.awaited = HFI_CMD_STOP;   /* the waiter waits for STOP's answer */
    assert(!deliver(A.session_id, HFI_CMD_STOP, HFI_FW_FLAGS_SUCCESS, HFI_PORT_BITSTREAM));
    R.pc_ready = true;
    assert(qcom_iris_core_rest(&R.core) == 0 && !R.powered);
    R.pc_ready = false;
    const unsigned signals = R.signals;
    qcom_iris_core_rest_over(&R.core);
    assert(R.powered && !R.core.suspended && R.core.usage == 1 && R.signals > signals && R.starts == 1);
    qcom_iris_core_put(&R.core);
    assert(R.core.usage == 0 && R.touched_without_power == 0);
}
/* A firmware that is still at work keeps its power, its sessions and its interrupt, however often it is asked. */
static void test_rest_refused(void) {
    streaming();
    for (int i = 0; i < 100; ++i) assert(qcom_iris_core_rest(&R.core) == -EAGAIN);
    /* An answer comes while it is asked, and the interrupt thread waits for the lock: the waiter must not run out of time. */
    R.masked = true;
    A.responded = false;
    A.awaited = HFI_CMD_STOP;   /* the waiter waits for STOP's answer */
    assert(!deliver(A.session_id, HFI_CMD_STOP, HFI_FW_FLAGS_SUCCESS, HFI_PORT_BITSTREAM));
    assert(!A.responded && qcom_iris_core_rest(&R.core) == -EAGAIN && A.responded);
    R.masked = false;
    assert(R.powered && R.loaded && !R.core.suspended && R.core.state == QcomIrisCoreInit && in_use(A.session_id) && in_use(B.session_id));
    qcom_iris_core_rest_over(&R.core);   /* the sleep was a lighter one: nothing to bring back */
    assert(R.powered && R.starts == 1 && close_a() == 0 && R.touched_without_power == 0);
}
/* One in its error state is of no use to anybody: without power for the sleep, and started anew after it. */
static void test_rest_broken(void) {
    streaming();
    crash();
    assert(R.powered && qcom_iris_core_rest(&R.core) == 0);
    assert(!R.powered && !R.loaded && A.state == QcomIrisError && B.state == QcomIrisError && R.core.usage == 0);
    assert(qcom_iris_core_rest(&R.core) == 0);   /* already */
    const unsigned asked = R.suspends_asked;
    qcom_iris_core_rest_over(&R.core);
    assert(R.suspends_asked > asked);   /* nobody uses it: its idle time begins */
    assert(R.powered && R.loaded && R.core.state == QcomIrisCoreInit && R.starts == 2 && R.touched_without_power == 0);
}
/* It cannot be powered on again for the waiter: an error, and the recovery follows. */
static void test_rest_without_a_return(void) {
    streaming();
    assert(qcom_iris_core_get(&R.core) == 0);
    R.pc_ready = true;
    assert(qcom_iris_core_rest(&R.core) == 0);
    R.pc_ready = false;
    R.power_fails = true;
    const unsigned asked = R.recoveries_asked;
    qcom_iris_core_rest_over(&R.core);
    assert(R.core.state == QcomIrisCoreError && R.recoveries_asked == asked + 1 && !R.powered);
    R.power_fails = false;
    qcom_iris_core_put(&R.core);
    qcom_iris_core_recover(&R.core);
    assert(R.core.state == QcomIrisCoreInit && R.powered && R.touched_without_power == 0);
}

int main(void) {
    test_rest_never_used();
    test_rest_idle();
    test_rest_prepares();
    test_rest_with_a_waiter();
    test_rest_refused();
    test_rest_broken();
    test_rest_without_a_return();
    free(R.uc);
    printf("PASS: iris_core_rest_host_test (off before the tablet sleeps, never while at work, answers read, sessions kept)\n");
    return 0;
}
