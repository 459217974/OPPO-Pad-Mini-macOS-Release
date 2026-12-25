/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved. */
/* AV1 decoding: the bitstream the firmware is given, the frames it never answers, the serial switches and the record of what it
 * returned. No kernel dependency. Shared by:
 *   - board/opd2515/package/qcom_iris/kernel/IrisMedia.cpp (owns the switches and the record)
 *   - board/opd2515/package/qcom_iris/kernel/VtHost.cpp
 *   - board/opd2515/package/Opd2515VideoProbe.cpp ("video av1")
 *   - tests/iris_av1_host_test.c (Gate C host unit tests) */
#ifndef QCOM_IRIS_AV1_H
#define QCOM_IRIS_AV1_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- the switches: "video av1 <name> 0|1"; order, capture, comv and fwlog take effect when a session starts ---- */
enum qcom_iris_av1_switch {
    QcomIrisAv1Td,        /* a temporal delimiter put before a sample that has none */
    QcomIrisAv1Order,     /* the pictures asked for in decode order, as for the other codecs */
    QcomIrisAv1Wait,      /* frames the device never answers handed back as dropped */
    QcomIrisAv1Match,     /* a picture whose timestamp names no waiting frame goes to the oldest one */
    QcomIrisAv1Capture,   /* 14 picture buffers instead of 6 */
    QcomIrisAv1Comv,      /* the firmware told of the three motion vector buffers the allocation adds */
    QcomIrisAv1FwLog,     /* the firmware's own messages about AV1 kept */
    QcomIrisAv1Switches
};
/* td: an OBU stream's temporal unit starts with a temporal delimiter (AV1 7.5), which mp4 leaves out; the firmware's parser clears
 *   its "frame header seen" mark there.
 * order, capture: what the other codecs decode with. match, comv: off, no evidence that either is needed. */
#define QCOM_IRIS_AV1_DEFAULTS {1, 1, 1, 0, 0, 0, 0}
static inline const char *qcom_iris_av1_switch_name(unsigned at)
{
    static const char *const names[QcomIrisAv1Switches] = {"td", "order", "wait", "match", "capture", "comv", "fwlog"};
    return at < QcomIrisAv1Switches ? names[at] : "";
}
/* "<name> 0" or "<name> 1": the switch, its value in *value; -1 for anything else. */
static inline int qcom_iris_av1_parse_switch(const char *text, uint32_t *value)
{
    for (unsigned i = 0; i < QcomIrisAv1Switches; ++i) {
        const char *name = qcom_iris_av1_switch_name(i);
        const size_t n = strlen(name);
        if (strncmp(text, name, n) || text[n] != ' ' || (text[n + 1] != '0' && text[n + 1] != '1') || text[n + 2]) continue;
        *value = (uint32_t)(text[n + 1] - '0');
        return (int)i;
    }
    return -1;
}

/* ---- the bitstream ---- */
enum {QcomIrisObuSequenceHeader = 1, QcomIrisObuTemporalDelimiter = 2};
/* The OBU at `p`: its type, and its size with the header in *size; -1 when it does not fit. One without a size field runs to the end. */
static inline int qcom_iris_av1_obu(const uint8_t *p, uint32_t n, uint32_t *size)
{
    if (!n) return -1;
    const int type = (p[0] >> 3) & 15;
    uint32_t at = 1u + ((p[0] >> 2) & 1u);
    if (at > n) return -1;
    if (!(p[0] & 2)) {*size = n; return type;}
    uint64_t length = 0;
    for (unsigned shift = 0; ; shift += 7) {
        if (at >= n || shift >= 56) return -1;
        const uint8_t byte = p[at++];
        length |= (uint64_t)(byte & 0x7f) << shift;
        if (!(byte & 0x80)) break;
    }
    if (length > n - at) return -1;
    *size = at + (uint32_t)length;
    return type;
}
static inline bool qcom_iris_av1_has_sequence_header(const uint8_t *p, uint32_t n)
{
    for (uint32_t size = 0; n; p += size, n -= size) {
        const int type = qcom_iris_av1_obu(p, n, &size);
        if (type < 0) return false;
        if (type == QcomIrisObuSequenceHeader) return true;
    }
    return false;
}
/* The most a sample grows by in qcom_iris_av1_build, besides the configuration. */
#define QCOM_IRIS_AV1_DELIMITER_BYTES 2u
/* The temporal unit for the firmware, at `to`: the sample, with a temporal delimiter first (its own, or with `delimiter` a new one)
 * and `config` (av1C's OBUs) after it when the sample has no sequence header of its own; some muxers write an av1C that does not
 * match the stream. `to` holds sampleBytes + configBytes + QCOM_IRIS_AV1_DELIMITER_BYTES. Its size. */
static inline uint32_t qcom_iris_av1_build(uint8_t *to, const uint8_t *sample, uint32_t sampleBytes, const uint8_t *config,
                                           uint32_t configBytes, bool delimiter)
{
    uint32_t at = 0, own = 0;
    if (qcom_iris_av1_obu(sample, sampleBytes, &own) != QcomIrisObuTemporalDelimiter) own = 0;
    if (own) {
        memcpy(to, sample, own);
        at = own;
    } else if (delimiter) {
        to[at++] = QcomIrisObuTemporalDelimiter << 3 | 2;
        to[at++] = 0;
    }
    if (configBytes && !qcom_iris_av1_has_sequence_header(sample, sampleBytes)) {
        memcpy(to + at, config, configBytes);
        at += configBytes;
    }
    if (sampleBytes > own) memcpy(to + at, sample + own, sampleBytes - own);
    return at + sampleBytes - own;
}

/* ---- the frames the device never answers ----
 * A temporal unit has one shown frame, and the device returns a stream's in the order given. So a picture says that the frames given
 * before its own never come (superseded), and no picture at all for QCOM_IRIS_AV1_WAIT_MS while frames wait says that of all of them.
 * A paused, slow or seeking player has no frame waiting for that long: the device answers one within milliseconds. */
#define QCOM_IRIS_AV1_WAIT_MS 1000u
/* The same while the device holds no picture buffer: it can return nothing then, whatever it decoded, and a paused player may keep
 * them all. */
#define QCOM_IRIS_AV1_WAIT_STARVED_MS 5000u
enum qcom_iris_av1_verdict {
    QcomIrisAv1Waiting,   /* nothing to do yet */
    QcomIrisAv1Refill,    /* try the picture buffers the device lacks first; none to be had, judge again with `missing` 0 */
    QcomIrisAv1Drop,      /* hand the waiting frames back as dropped, the device session goes on */
    QcomIrisAv1Restart    /* also let the device session go, a new one from the next sequence header */
};
struct qcom_iris_av1_wait {
    unsigned outstanding;   /* frames the player waits for */
    unsigned untaken;       /* of those, not taken by the device yet */
    bool finishing;         /* the player's finish request is open: it has a deadline of its own */
    bool draining;          /* the device takes no frame until its drain ends */
    bool starved;           /* the device streams pictures and holds no buffer for one */
    unsigned missing;       /* picture buffers it lacks, untried: a few left may be too few to decode with, and only its answers
                             * have them refilled otherwise */
    unsigned stalls;        /* Drop and Restart verdicts since the device last gave pictures steadily */
};
static inline uint32_t qcom_iris_av1_wait_limit(const struct qcom_iris_av1_wait *w)
{
    return w->starved ? QCOM_IRIS_AV1_WAIT_STARVED_MS : QCOM_IRIS_AV1_WAIT_MS;
}
/* `quietMs`: since the later of the last picture and the first of the waiting frames. */
static inline enum qcom_iris_av1_verdict qcom_iris_av1_judge(const struct qcom_iris_av1_wait *w, uint64_t quietMs)
{
    if (!w->outstanding || w->finishing || quietMs < qcom_iris_av1_wait_limit(w)) return QcomIrisAv1Waiting;
    if (w->missing) return QcomIrisAv1Refill;
    if (w->stalls) return QcomIrisAv1Restart;
    /* Without a picture buffer the device is not at fault, and what it still takes in later frames refer to. */
    return !w->starved && (w->untaken || w->draining) ? QcomIrisAv1Restart : QcomIrisAv1Drop;
}
/* Whether a frame given `sequence`-th is behind the picture of the one given `picture`-th (counters that wrap). */
static inline bool qcom_iris_av1_superseded(uint32_t sequence, uint32_t picture) {return (int32_t)(picture - sequence) > 0;}

/* ---- the record: the first QCOM_IRIS_AV1_SESSION_RECORDS events of each session, in a ring ---- */
#define QCOM_IRIS_AV1_RECORDS 96u
#define QCOM_IRIS_AV1_SESSION_RECORDS 48u
enum {QcomIrisAv1RecordNone, QcomIrisAv1RecordInput, QcomIrisAv1RecordOutput, QcomIrisAv1RecordFormat};
enum {QcomIrisAv1MatchUnknown, QcomIrisAv1Matched, QcomIrisAv1Unmatched, QcomIrisAv1MatchedOldest};
struct qcom_iris_av1_record {
    uint8_t kind, match;
    bool error, no_output, corrupt, overflow;
    uint32_t session, index;
    uint32_t bytes;          /* an output's bytesused; a format's coded width << 16 | height */
    uint32_t flags;          /* the firmware's buffer flags; a format's bit depth word */
    uint32_t picture_type;   /* a format's: the firmware's minimum buffer count << 16 | the one asked of the client */
    uint64_t timestamp;
};
/* Firmware text worth keeping with `fwlog`. */
static inline bool qcom_iris_av1_fw_text(const char *text)
{
    static const char *const words[] = {"AV1", "av1", "OBU", "obu", "error_flag"};
    for (; *text; ++text)
        for (unsigned i = 0; i < sizeof words / sizeof words[0]; ++i)
            if (!strncmp(text, words[i], strlen(words[i]))) return true;
    return false;
}

/* IrisMedia.cpp */
extern volatile uint32_t qcom_iris_av1_switches[QcomIrisAv1Switches];
extern struct qcom_iris_av1_record qcom_iris_av1_records[QCOM_IRIS_AV1_RECORDS];
extern volatile uint32_t qcom_iris_av1_record_count;    /* ever made; number n (from 1) is at (n - 1) % QCOM_IRIS_AV1_RECORDS */
extern volatile uint32_t qcom_iris_av1_input_errors;    /* bitstream buffers the firmware returned flagged as bad */
/* VtHost.cpp: frames handed back by a later picture, by the time limit, and device sessions let go for it */
extern volatile uint32_t qcom_iris_av1_superseded_frames, qcom_iris_av1_timed_out_frames, qcom_iris_av1_restarts;

#ifdef __cplusplus
}
#endif
#endif
