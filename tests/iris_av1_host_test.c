/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Gate C real-source Mac host ASan+UBSan unit test for AV1 decoding (QcomIrisAv1.h): the temporal unit given to the firmware, the
 * frames it never answers, the serial switches; and what IrisSession.c reports of an AV1 buffer and tells of its COMV buffers.
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "QcomIrisAv1.h"
#include "QcomIrisHfi.h"
#include "QcomIrisSession.h"

static const uint8_t Delimiter[] = {0x12, 0x00};
static const uint8_t Config[] = {0x0a, 0x03, 0xc1, 0xc2, 0xc3};           /* av1C's sequence header */
static const uint8_t Sequence[] = {0x0a, 0x02, 0x51, 0x52};               /* a sample's own */
static const uint8_t Frame[] = {0x32, 0x04, 1, 2, 3, 4};                  /* OBU_FRAME */
static const uint8_t ShowExisting[] = {0x1a, 0x01, 0x88};                 /* OBU_FRAME_HEADER, show_existing_frame */

struct bytes {uint8_t at[64]; uint32_t size;};
static struct bytes join(const uint8_t *a, uint32_t an, const uint8_t *b, uint32_t bn, const uint8_t *c, uint32_t cn) {
    struct bytes r = {.size = 0};
    if (an) memcpy(r.at, a, an);
    if (bn) memcpy(r.at + an, b, bn);
    if (cn) memcpy(r.at + an + bn, c, cn);
    r.size = an + bn + cn;
    return r;
}
#define JOIN2(a, b) join(a, sizeof a, b, sizeof b, NULL, 0)
#define JOIN3(a, b, c) join(a, sizeof a, b, sizeof b, c, sizeof c)

/* Built into a heap block of exactly the size the header asks for, so that ASan sees a byte too many. */
static void expect(struct bytes sample, bool config, bool delimiter, struct bytes want) {
    const uint32_t configBytes = config ? sizeof Config : 0;
    uint8_t *in = malloc(sample.size), *out = malloc(sample.size + configBytes + QCOM_IRIS_AV1_DELIMITER_BYTES);
    assert(in && out);
    memcpy(in, sample.at, sample.size);
    const uint32_t n = qcom_iris_av1_build(out, in, sample.size, config ? Config : NULL, configBytes, delimiter);
    assert(n == want.size && !memcmp(out, want.at, n));
    free(in);
    free(out);
}

static void test_temporal_unit(void) {
    const struct bytes frame = join(Frame, sizeof Frame, NULL, 0, NULL, 0);
    const struct bytes shown = join(ShowExisting, sizeof ShowExisting, NULL, 0, NULL, 0);
    /* mp4's samples have no delimiter: one goes first, on every one, a three byte show_existing_frame included */
    expect(frame, false, true, JOIN2(Delimiter, Frame));
    expect(shown, false, true, JOIN2(Delimiter, ShowExisting));
    expect(frame, true, true, JOIN3(Delimiter, Config, Frame));
    /* a sample's own sequence header wins over av1C's */
    expect(JOIN2(Sequence, Frame), true, true, JOIN3(Delimiter, Sequence, Frame));
    /* never two delimiters, and av1C's OBUs behind the sample's own */
    expect(JOIN2(Delimiter, Frame), false, true, JOIN2(Delimiter, Frame));
    expect(JOIN2(Delimiter, Frame), true, true, JOIN3(Delimiter, Config, Frame));
    expect(JOIN2(Delimiter, Frame), true, false, JOIN3(Delimiter, Config, Frame));
    expect(JOIN3(Delimiter, Sequence, Frame), true, true, JOIN3(Delimiter, Sequence, Frame));
    /* the switch off: the sample as it is */
    expect(frame, false, false, frame);
    expect(frame, true, false, JOIN2(Config, Frame));
}

static void test_obu_parser(void) {
    uint32_t size = 0;
    assert(qcom_iris_av1_obu(NULL, 0, &size) == -1);
    assert(qcom_iris_av1_obu(Frame, sizeof Frame, &size) == 6 && size == sizeof Frame);
    assert(qcom_iris_av1_obu(Frame, sizeof Frame - 1, &size) == -1);   /* cut short */
    const uint8_t unsized[] = {0x30, 9, 9};                            /* no size field: to the end */
    assert(qcom_iris_av1_obu(unsized, sizeof unsized, &size) == 6 && size == 3);
    const uint8_t extended[] = {0x36, 0x08, 0x01, 7};                  /* an extension byte */
    assert(qcom_iris_av1_obu(extended, sizeof extended, &size) == 6 && size == 4);
    const uint8_t open[] = {0x32, 0x80, 0x80}, bare[] = {0x36};        /* a size that never ends, no extension byte */
    assert(qcom_iris_av1_obu(open, sizeof open, &size) == -1 && qcom_iris_av1_obu(bare, 1, &size) == -1);
    const uint8_t endless[] = {0x32, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x01};
    assert(qcom_iris_av1_obu(endless, sizeof endless, &size) == -1);
    const struct bytes behind = JOIN3(Delimiter, Frame, Sequence);
    assert(qcom_iris_av1_has_sequence_header(behind.at, behind.size));
    assert(!qcom_iris_av1_has_sequence_header(Frame, sizeof Frame) && !qcom_iris_av1_has_sequence_header(NULL, 0));
}

static void test_unanswered(void) {
    struct qcom_iris_av1_wait w = {.outstanding = 3};
    assert(qcom_iris_av1_judge(&w, QCOM_IRIS_AV1_WAIT_MS - 1) == QcomIrisAv1Waiting);
    assert(qcom_iris_av1_judge(&w, QCOM_IRIS_AV1_WAIT_MS) == QcomIrisAv1Drop);
    w.untaken = 1;   /* the device takes no more input */
    assert(qcom_iris_av1_judge(&w, QCOM_IRIS_AV1_WAIT_MS) == QcomIrisAv1Restart);
    w = (struct qcom_iris_av1_wait){.outstanding = 3, .draining = true};
    assert(qcom_iris_av1_judge(&w, QCOM_IRIS_AV1_WAIT_MS) == QcomIrisAv1Restart);
    w = (struct qcom_iris_av1_wait){.outstanding = 3, .stalls = 1};   /* again */
    assert(qcom_iris_av1_judge(&w, QCOM_IRIS_AV1_WAIT_MS) == QcomIrisAv1Restart);
    /* paused, or fed slowly: nothing waits, however long */
    w = (struct qcom_iris_av1_wait){.outstanding = 0, .stalls = 1};
    assert(qcom_iris_av1_judge(&w, UINT64_MAX) == QcomIrisAv1Waiting);
    /* the finish request's own deadline */
    w = (struct qcom_iris_av1_wait){.outstanding = 3, .untaken = 2, .finishing = true, .draining = true};
    assert(qcom_iris_av1_judge(&w, UINT64_MAX) == QcomIrisAv1Waiting);
    /* every picture buffer with the player: longer, and the session kept the first time */
    w = (struct qcom_iris_av1_wait){.outstanding = 3, .untaken = 2, .starved = true};
    assert(qcom_iris_av1_judge(&w, QCOM_IRIS_AV1_WAIT_STARVED_MS - 1) == QcomIrisAv1Waiting);
    assert(qcom_iris_av1_judge(&w, QCOM_IRIS_AV1_WAIT_STARVED_MS) == QcomIrisAv1Drop);
    w.stalls = 1;
    assert(qcom_iris_av1_judge(&w, QCOM_IRIS_AV1_WAIT_STARVED_MS) == QcomIrisAv1Restart);
    /* picture buffers missing, all or some: tried first, whatever the verdict without them, and never before the time */
    for (unsigned i = 0; i < 8; ++i) {
        w = (struct qcom_iris_av1_wait){.outstanding = 3, .untaken = i & 1, .starved = i & 2, .stalls = i >> 2, .missing = 2};
        const uint32_t limit = i & 2 ? QCOM_IRIS_AV1_WAIT_STARVED_MS : QCOM_IRIS_AV1_WAIT_MS;
        assert(qcom_iris_av1_judge(&w, limit - 1) == QcomIrisAv1Waiting && qcom_iris_av1_judge(&w, limit) == QcomIrisAv1Refill);
        w.missing = 0;
        const enum qcom_iris_av1_verdict verdict = qcom_iris_av1_judge(&w, limit);
        assert(verdict == (w.stalls || (w.untaken && !w.starved) ? QcomIrisAv1Restart : QcomIrisAv1Drop));
    }
    w = (struct qcom_iris_av1_wait){.outstanding = 3, .finishing = true, .missing = 2};
    assert(qcom_iris_av1_judge(&w, UINT64_MAX) == QcomIrisAv1Waiting);

    assert(qcom_iris_av1_superseded(4, 5) && !qcom_iris_av1_superseded(5, 5) && !qcom_iris_av1_superseded(6, 5));
    assert(qcom_iris_av1_superseded(UINT32_MAX, 1) && !qcom_iris_av1_superseded(1, UINT32_MAX));
}

static void test_switches(void) {
    static const uint32_t defaults[QcomIrisAv1Switches] = QCOM_IRIS_AV1_DEFAULTS;
    assert(defaults[QcomIrisAv1Td] && defaults[QcomIrisAv1Order] && defaults[QcomIrisAv1Wait]);
    assert(!defaults[QcomIrisAv1Match] && !defaults[QcomIrisAv1Capture] && !defaults[QcomIrisAv1Comv] && !defaults[QcomIrisAv1FwLog]);
    for (int i = 0; i < QcomIrisAv1Switches; ++i)
        for (uint32_t v = 0; v < 2; ++v) {
            char text[32];
            uint32_t value = 9;
            snprintf(text, sizeof text, "%s %u", qcom_iris_av1_switch_name((unsigned)i), v);
            assert(qcom_iris_av1_parse_switch(text, &value) == i && value == v);
        }
    static const char *const bad[] = {"", "td", "td ", "td 2", "td 10", "td1", "tdx 1", "clear", " td 1", "TD 1"};
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        uint32_t value = 9;
        assert(qcom_iris_av1_parse_switch(bad[i], &value) == -1 && value == 9);
    }
    assert(!*qcom_iris_av1_switch_name(QcomIrisAv1Switches));
    assert(qcom_iris_av1_fw_text("<VFW_H:AV1D> x") && qcom_iris_av1_fw_text("obu_error") && !qcom_iris_av1_fw_text("<VFW_H:HEVC> x"));
    assert(!qcom_iris_av1_fw_text(""));
}

/* ---- IrisSession.c ---- */
static struct {struct qcom_iris_frame frame; unsigned outputs; uint32_t comv; uint64_t next;} M;
static void output_done(void *c, struct qcom_iris_session *s, const struct qcom_iris_frame *f) {(void)c; (void)s; M.frame = *f; ++M.outputs;}
static int send_message(void *c, const void *message, uint32_t size) {
    (void)c; (void)size;
    for (const struct qcom_iris_hfi_packet *p = qcom_iris_hfi_next(message, NULL); p; p = qcom_iris_hfi_next(message, p))
        if (p->type == HFI_PROP_COMV_BUFFER_COUNT) M.comv = p->payload[0];
    return 0;
}
static int allocate(void *c, uint32_t bytes, uint64_t *address, void **handle) {
    (void)c;
    *address = M.next;
    *handle = (void *)(uintptr_t)M.next;
    M.next += (bytes + UINT64_C(4095)) & ~UINT64_C(4095);
    return 0;
}
static void release_memory(void *c, void *handle) {(void)c; (void)handle;}
static bool wait_answer(void *c, struct qcom_iris_session *s, unsigned ms) {(void)c; (void)ms; s->responded = true; return true;}
static const struct qcom_iris_session_ops Ops = {.send = send_message, .allocate = allocate, .release = release_memory,
                                                 .wait = wait_answer, .output_done = output_done};

static uint32_t comv_told(enum qcom_iris_codec codec, uint32_t width, uint32_t height, bool margin) {
    struct qcom_iris_session s;
    uint32_t header = 1, packet = 1;
    memset(&M, 0, sizeof M);
    M.next = 0x10000000;
    qcom_iris_session_init(&s, &Ops, &header, &packet, 1, false, codec, 1);
    s.comv_margin_told = margin;
    assert(!qcom_iris_session_open(&s) && !qcom_iris_decoder_set_format(&s, width, height));
    assert(!qcom_iris_decoder_start_input(&s) && !qcom_iris_decoder_start_output(&s, width, height));
    assert(!qcom_iris_session_close(&s));
    return M.comv;
}
static void test_comv_count(void) {
    const uint32_t count = comv_told(QcomIrisCodecAv1, 1920, 1080, false);
    assert(count && comv_told(QcomIrisCodecAv1, 1920, 1080, true) == count + 3);
    /* no margin allocated above 4K, nor for another codec: none told */
    assert(comv_told(QcomIrisCodecAv1, 7680, 4320, true) == comv_told(QcomIrisCodecAv1, 7680, 4320, false));
    assert(comv_told(QcomIrisCodecHevc, 1920, 1080, true) == comv_told(QcomIrisCodecHevc, 1920, 1080, false));
}

static void test_frame_report(void) {
    struct qcom_iris_session s;
    uint32_t header = 1, packet = 1, one = 1, type = HFI_GEN2_PICTURE_NOSHOW;
    memset(&M, 0, sizeof M);
    qcom_iris_session_init(&s, &Ops, &header, &packet, 20, false, QcomIrisCodecAv1, 1);
    s.state = QcomIrisStreaming;
    uint8_t message[256];
    struct qcom_iris_hfi_writer w;
    struct qcom_iris_hfi_buffer b = {.type = HFI_BUFFER_RAW, .index = 2, .base_address = 0x40000000, .buffer_size = 4096, .timestamp = 7};
    qcom_iris_hfi_begin(&w, message, sizeof message, 20, 1);
    qcom_iris_hfi_add(&w, HFI_PROP_PICTURE_TYPE, HFI_FW_FLAGS_SUCCESS, HFI_PAYLOAD_U32, HFI_PORT_RAW, 1, &type, 4);
    qcom_iris_hfi_add(&w, HFI_PROP_NO_OUTPUT, HFI_FW_FLAGS_SUCCESS, HFI_PAYLOAD_U32, HFI_PORT_RAW, 2, &one, 4);
    qcom_iris_hfi_add(&w, HFI_CMD_BUFFER, HFI_FW_FLAGS_SUCCESS, HFI_PAYLOAD_STRUCTURE, HFI_PORT_RAW, 3, &b, sizeof b);
    assert(w.ok);
    qcom_iris_session_handle(&s, message);
    assert(M.outputs == 1 && M.frame.no_output && !M.frame.data_corrupt && !M.frame.overflow && !M.frame.error);
    assert(M.frame.index == 2 && M.frame.timestamp == 7 && M.frame.picture_type == HFI_GEN2_PICTURE_NOSHOW);
    /* the next message's buffer starts from nothing */
    b.data_size = 4096;
    qcom_iris_hfi_begin(&w, message, sizeof message, 20, 2);
    qcom_iris_hfi_add(&w, HFI_INFO_DATA_CORRUPT, HFI_FW_FLAGS_SUCCESS, HFI_PAYLOAD_NONE, HFI_PORT_RAW, 4, NULL, 0);
    qcom_iris_hfi_add(&w, HFI_CMD_BUFFER, HFI_FW_FLAGS_SUCCESS, HFI_PAYLOAD_STRUCTURE, HFI_PORT_RAW, 5, &b, sizeof b);
    assert(w.ok);
    qcom_iris_session_handle(&s, message);
    assert(M.outputs == 2 && !M.frame.no_output && M.frame.data_corrupt && M.frame.error && !M.frame.picture_type);
}

int main(void) {
    test_temporal_unit();
    test_obu_parser();
    test_unanswered();
    test_switches();
    test_comv_count();
    test_frame_report();
    printf("PASS: iris_av1_host_test (temporal units, frames without an answer, serial switches, COMV count, buffer report)\n");
    return 0;
}
