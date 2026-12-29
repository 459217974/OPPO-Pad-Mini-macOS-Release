// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * Host harness for the CDC-ECM queue of sm8845_usbcon.c (kern.opd2515.usbnet_depth).
 * tests/test_unixnu_kernel_patches.py puts bsd/dev/sm8845_usbcon.c together from the patch series, cuts the
 * ring and queue declarations, xfer_start()/xfer_end(), the queue functions, bulk_complete(), the network part of
 * pump() and the en1 ring API out of it and puts them at the SOURCE marker below.
 *
 * The controller model follows the DWC3 TRB fields as Linux drivers/usb/dwc3/core.h names them: HWO (the core
 * owns the TRB, cleared when it retires it), LST (last TRB of the transfer), CSP (an OUT short packet retires the
 * TRB and the core goes on with the next one; without CSP it ends the transfer), BUFSIZ (bytes left in the buffer
 * after the core retired the TRB). The host follows the frame rule of CDC ECM 1.2, 3.3.1: a frame ends with a short
 * packet, with a zero-length packet after a frame of a multiple of wMaxPacketSize (512 B at high speed).
 */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define os_atomic_inc(p, order) (++*(p))
#define os_atomic_load(p, order) (*(p))
#define os_atomic_store(p, v, order) (*(p) = (v))

#define TRB_HWO     (1u << 0)
#define TRB_LST     (1u << 1)
#define TRB_CHN     (1u << 2)
#define TRB_CSP     (1u << 3)
#define TRB_ISP_IMI (1u << 10)
#define TRB_IOC     (1u << 11)
#define FORCERM     (1u << 11)
enum { C_START = 6, C_END = 8 };
enum { T_NORMAL = 1 };
enum { S_OFF = 0, S_UP, S_RUN };

#define NPHYS         10u
#define P_OUT         4u
#define P_IN          5u
#define P_ECM_OUT     8u
#define P_ECM_IN      9u
#define DMA_BYTES     0x10000u
#define TRB_OFF(p)    (0x1000u + 128u * (p))
#define ZERO_OFF      0x1880u
#define OUT_OFF       0x3000u
#define OUT_BYTES     0x1000u
#define ECM_OUT_OFF   0x9000u
#define ECM_IN_OFF    0xa000u
#define ECM_BUF_BYTES 2048u
#define MPS           512u

static struct {
	uint32_t state;
	uint8_t configured, high_speed, ecm_enabled, ecm_alt;
	uint8_t *dma;
	uint64_t dma_pa;
	uint32_t line;
	struct { uint8_t busy, res, zlp; uint32_t posted; uint64_t since; } ep[NPHYS];
	uint32_t stale, cmd_errors;
	uint64_t in_bytes, out_bytes;
} u;

static uint64_t clock_us;
static int notes;
static uint64_t now_us(void) { return clock_us; }
static void dsb(void) {}
static void dma_sync(uint32_t off, uint32_t len) { (void)off; (void)len; }
#define ecmq_sync(off, len) ((void)(off), (void)(len))
static void monitor_byte(uint8_t c) { (void)c; }
static void note(const char *fmt, ...) { (void)fmt; notes++; }
static bool cmd(uint32_t phys, uint32_t command, uint32_t p0, uint32_t p1, uint32_t p2, uint32_t *result);

/* ---- the code under test ---- */
/* @SOURCE@ */

/* ---- the controller ---- */
static struct {
	bool active;
	uint64_t trb;      /* the TRB the core works on */
	uint32_t filled;   /* OUT: bytes already in it */
} sim[NPHYS];
static bool sim_no_csp;          /* a core that ends an OUT transfer at every short packet */
static uint32_t events[8192], nev;
static uint32_t trb_errors, cut_frames;
static uint32_t end_window;      /* OUT frames the host completes while an End Transfer runs */
static void sim_end_window(void);

static bool
cmd(uint32_t phys, uint32_t command, uint32_t p0, uint32_t p1, uint32_t p2, uint32_t *result)
{
	(void)p2;
	if ((command & 0xfu) == C_START) {
		if (sim[phys].active) {
			u.cmd_errors++;
			return false;
		}
		sim[phys].active = true;
		sim[phys].trb = ((uint64_t)p0 << 32) | p1;
		sim[phys].filled = 0;
		if (result != NULL) {
			*result = (phys + 1u) << 16;
		}
	} else if ((command & 0xfu) == C_END) {
		if (phys == P_ECM_OUT) {
			sim_end_window();
		}
		sim[phys].active = false;
	}
	return true;
}

static volatile uint32_t *
sim_trb(uint32_t phys)
{
	return (volatile uint32_t *)(uintptr_t)sim[phys].trb;
}

static uint8_t *
sim_buf(volatile uint32_t *t)
{
	return (uint8_t *)(uintptr_t)(((uint64_t)t[1] << 32) | t[0]);
}

static void
sim_retire(uint32_t phys, uint32_t left, bool short_pkt)
{
	volatile uint32_t *t = sim_trb(phys);
	uint32_t ctl = t[3];
	t[2] = (t[2] & ~0xffffffu) | left;
	t[3] = ctl & ~TRB_HWO;
	if ((ctl & TRB_LST) || (short_pkt && (!(ctl & TRB_CSP) || sim_no_csp))) {
		sim[phys].active = false;
		events[nev++] = phys; /* XferComplete */
	} else {
		sim[phys].trb += 16u;
	}
}

/* The host reads one frame from bulk IN: its length, -1 for a NAK before the first packet, -2 for a cut frame. */
static int
host_in_frame(uint8_t *out, uint32_t cap)
{
	uint32_t got = 0;
	for (;;) {
		if (!sim[P_ECM_IN].active) {
			if (got) {
				cut_frames++;
				return -2;
			}
			return -1;
		}
		volatile uint32_t *t = sim_trb(P_ECM_IN);
		if (!(t[3] & TRB_HWO)) {
			trb_errors++;
			sim[P_ECM_IN].active = false;
			return -2;
		}
		uint32_t len = t[2] & 0xffffffu, off = 0;
		bool shortp = false;
		do {
			uint32_t pk = len - off < MPS ? len - off : MPS;
			if (got + pk > cap) {
				return -3;
			}
			memcpy(out + got, sim_buf(t) + off, pk);
			got += pk;
			off += pk;
			shortp = pk < MPS;
		} while (off < len);
		sim_retire(P_ECM_IN, 0, false);
		if (shortp) {
			return (int)got;
		}
	}
}

/* The host sends one frame on bulk OUT: false for a NAK of its first packet. */
static bool
host_out_frame(const uint8_t *f, uint32_t len)
{
	uint32_t off = 0;
	if (!sim[P_ECM_OUT].active || !(sim_trb(P_ECM_OUT)[3] & TRB_HWO)) {
		return false;
	}
	for (;;) {
		uint32_t pk = len - off < MPS ? len - off : MPS;
		if (!sim[P_ECM_OUT].active) {
			cut_frames++;
			return true;
		}
		volatile uint32_t *t = sim_trb(P_ECM_OUT);
		if (!(t[3] & TRB_HWO)) {
			trb_errors++;
			return true;
		}
		uint32_t size = t[2] & 0xffffffu;
		if (sim[P_ECM_OUT].filled + pk > size) {
			trb_errors++;
			return true;
		}
		memcpy(sim_buf(t) + sim[P_ECM_OUT].filled, f + off, pk);
		sim[P_ECM_OUT].filled += pk;
		off += pk;
		if (pk < MPS) {
			uint32_t left = size - sim[P_ECM_OUT].filled;
			sim[P_ECM_OUT].filled = 0;
			sim_retire(P_ECM_OUT, left, true);
			return true;
		}
		if (sim[P_ECM_OUT].filled == size) {
			sim[P_ECM_OUT].filled = 0;
			sim_retire(P_ECM_OUT, 0, false);
		}
	}
}

/* ---- the driver around it ---- */
static uint32_t
pump_ecm(void)
{
	uint32_t n = 0, mps = MPS;
	if (1) {
		/* @NET_PUMP@ */
	return n;
}

static void
round_once(void)
{
	uint32_t k = nev;
	nev = 0;
	for (uint32_t i = 0; i < k; i++) {
		bulk_complete(events[i]);
	}
	(void)pump_ecm();
	clock_us += 1000u;
}

/* Frame i: a length out of a list that has every case of the short packet rule, and bytes made of i. */
static const uint32_t kLens[] = { 14, 60, 511, 512, 513, 1023, 1024, 1025, 1514, 1536, 64, 1500 };
static uint32_t
frame_len(uint32_t i)
{
	return kLens[i % (sizeof(kLens) / sizeof(kLens[0]))];
}

static void
frame_fill(uint32_t i, uint8_t *b)
{
	uint32_t len = frame_len(i);
	for (uint32_t k = 0; k < len; k++) {
		b[k] = (uint8_t)(i * 131u + k * 7u + (k >> 8));
	}
	b[0] = (uint8_t)i;
	b[1] = (uint8_t)(i >> 8);
}

static bool
frame_is(uint32_t i, const uint8_t *b, uint32_t len)
{
	uint8_t want[ECM_FRAME_CAP];
	if (len != frame_len(i)) {
		return false;
	}
	frame_fill(i, want);
	return memcmp(want, b, len) == 0;
}

struct traffic {
	uint32_t total;            /* frames each way */
	uint32_t tx_next, tx_seen; /* pad to Mac: queued, read by the host */
	uint32_t rx_next, rx_seen; /* Mac to pad: sent by the host, taken by en1 */
	uint32_t take_per_round;   /* en1 frames per round, 0 for all */
	bool host_reads;
	uint32_t bad;
	uint64_t refused;          /* the host model retries a refused submission on its next round */
};

static void
traffic_round(struct traffic *tr)
{
	uint8_t b[ECM_FRAME_CAP + 512];
	while (tr->tx_next < tr->total) { /* en1 sends until the ring is full, as outputPacket() does */
		frame_fill(tr->tx_next, b);
		if (!sm8845_usbnet_tx(b, frame_len(tr->tx_next))) {
			tr->refused++;
			break;
		}
		tr->tx_next++;
	}
	while (tr->host_reads) {
		int len = host_in_frame(b, sizeof(b));
		if (len == -1) {
			break;
		}
		if (len < 0 || !frame_is(tr->tx_seen, b, (uint32_t)len)) {
			tr->bad++;
		}
		tr->tx_seen++;
	}
	while (tr->rx_next < tr->total) {
		frame_fill(tr->rx_next, b);
		if (!host_out_frame(b, frame_len(tr->rx_next))) {
			break;
		}
		tr->rx_next++;
	}
	round_once();
	for (uint32_t k = 0; tr->take_per_round == 0 || k < tr->take_per_round; k++) {
		uint32_t len = sm8845_usbnet_rx(b, ECM_FRAME_CAP);
		if (len == 0) {
			break;
		}
		if (!frame_is(tr->rx_seen, b, len)) {
			tr->bad++;
		}
		tr->rx_seen++;
	}
}

static struct traffic *end_tr;

/* With end_window set, the host goes on sending into the OUT transfer until End Transfer has taken effect. */
static void
sim_end_window(void)
{
	uint8_t b[ECM_FRAME_CAP];
	for (uint32_t k = 0; end_tr != NULL && k < end_window && end_tr->rx_next < end_tr->total; k++) {
		frame_fill(end_tr->rx_next, b);
		if (!host_out_frame(b, frame_len(end_tr->rx_next))) {
			break;
		}
		end_tr->rx_next++;
	}
}

static bool
traffic_done(const struct traffic *tr)
{
	return tr->tx_seen >= tr->total && tr->rx_seen >= tr->total;
}

static uint8_t dma_area[DMA_BYTES] __attribute__((aligned(4096)));
static uint8_t q_area[ECMQ_BYTES] __attribute__((aligned(4096)));
static struct ecm_slot tx_slots[ECM_RING_SLOTS], rx_slots[ECM_RING_SLOTS];
static int failed;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); failed = 1; } } while (0)

static void
reset_all(void)
{
	memset(&u, 0, sizeof(u));
	memset(sim, 0, sizeof(sim));
	memset(&ecmq, 0, sizeof(ecmq));
	ecm_tx_precondition = ecm_tx_ring_full = 0;
	ecmq.depth = 1u;
	ecmq.va = q_area;
	ecmq.pa = (uint64_t)(uintptr_t)q_area;
	u.dma = dma_area;
	u.dma_pa = (uint64_t)(uintptr_t)dma_area;
	u.state = S_RUN;
	u.configured = u.high_speed = u.ecm_enabled = u.ecm_alt = 1;
	u.line = 64;
	ecm_tx_ring = tx_slots;
	ecm_rx_ring = rx_slots;
	ecm_tx_head = ecm_tx_tail = ecm_rx_head = ecm_rx_tail = 0;
	ecm_tx_ok = ecm_tx_drop = ecm_tx_bytes = ecm_rx_ok = ecm_rx_drop = ecm_rx_bytes = 0;
	sim_no_csp = false;
	nev = trb_errors = cut_frames = 0;
	end_tr = NULL;
	end_window = 0;
	clock_us = 1000000u;
}

static uint32_t
run_traffic(struct traffic *tr, uint32_t max_rounds)
{
	uint32_t r = 0;
	while (!traffic_done(tr) && r < max_rounds) {
		traffic_round(tr);
		r++;
	}
	return r;
}

static void
check_refusals(uint64_t precondition, uint64_t full)
{
	uint64_t counters[3] = { UINT64_MAX, UINT64_MAX, 23 };
	sm8845_usbnet_get_tx_refused(counters);
	CHECK(counters[0] == precondition && counters[1] == full && counters[2] == 23);
}

static void
tx_refusals(void)
{
	uint8_t b[64] = { 0 };
	reset_all();
	check_refusals(0, 0);
	CHECK(sm8845_usbnet_set_depth(32) == 0);
	u.ecm_alt = 0;
	CHECK(!sm8845_usbnet_tx(b, sizeof(b)));
	u.ecm_alt = 1;
	CHECK(!sm8845_usbnet_tx(NULL, sizeof(b)));
	CHECK(!sm8845_usbnet_tx(b, 13));
	CHECK(!sm8845_usbnet_tx(b, ECM_FRAME_CAP + 1u));
	check_refusals(4, 0);
	for (unsigned i = 0; i < 128u; i++) {
		CHECK(sm8845_usbnet_tx(b, sizeof(b)));
	}
	check_refusals(4, 0);
	CHECK(!sm8845_usbnet_tx(b, sizeof(b)));
	check_refusals(4, 1);
	CHECK(ecm_tx_drop == 5 && ecm_tx_head - ecm_tx_tail == 128u);
	CHECK(sm8845_usbnet_set_depth(1) == 0);
	CHECK(!sm8845_usbnet_tx(b, sizeof(b)));
	check_refusals(4, 2);
	CHECK(ecm_tx_drop == 6);
	reset_all();
	check_refusals(0, 0);
}

int
main(void)
{
	tx_refusals();
	/* 1. Depth 1 sends one frame each way per round with 32 places in the send ring. */
	reset_all();
	CHECK(sm8845_usbnet_get_depth() == 1u);
	{
		struct traffic tr = { .total = 40, .host_reads = true };
		uint32_t rounds = run_traffic(&tr, 1000);
		CHECK(traffic_done(&tr) && tr.bad == 0);
		CHECK(rounds >= 40u && rounds <= 42u);
		CHECK(ecm_tx_drop == tr.refused && ecm_rx_drop == 0 && ecmq.in_lists == 0 && ecmq.out_lists == 0);
		uint8_t b[64] = { 0 };
		uint32_t ok = 0;
		uint64_t drop0 = ecm_tx_drop;
		for (int i = 0; i < 40; i++) {
			ok += (uint32_t)sm8845_usbnet_tx(b, 60);
		}
		CHECK(ok == 32u && ecm_tx_drop - drop0 == 8u);
		check_refusals(0, tr.refused + 8u);
	}

	/* 2. Depth 32: both ways at once, 32 frames per round, every frame whole and in order. */
	reset_all();
	CHECK(sm8845_usbnet_set_depth(32) == 0 && sm8845_usbnet_get_depth() == 32u);
	{
		struct traffic tr = { .total = 3000, .host_reads = true };
		uint32_t rounds = run_traffic(&tr, 10000);
		CHECK(traffic_done(&tr) && tr.bad == 0);
		CHECK(rounds <= 3000u / 32u + 4u);
		CHECK(ecm_tx_drop == tr.refused && ecm_rx_drop == 0 && ecmq.rx_full == 0 && ecmq.bad_len == 0);
		CHECK(ecmq.early == 0 && ecmq.timeouts == 0 && ecmq.fallbacks == 0 && u.cmd_errors == 0);
		CHECK(trb_errors == 0 && cut_frames == 0);
		CHECK(ecmq.out_frames == 3000u && ecmq.in_frames_sent == 3000u);
		printf("depth 32: 3000 frames each way in %u rounds\n", rounds);
	}

	/* 3. en1 takes 5 frames per round: the host waits (NAK), nothing is dropped, the ring never overflows. */
	reset_all();
	CHECK(sm8845_usbnet_set_depth(32) == 0);
	{
		struct traffic tr = { .total = 1000, .host_reads = true, .take_per_round = 5 };
		uint32_t rounds = run_traffic(&tr, 10000);
		CHECK(traffic_done(&tr) && tr.bad == 0);
		CHECK(rounds >= 1000u / 5u && rounds <= 1000u / 5u + 30u);
		CHECK(ecm_rx_drop == 0 && ecmq.rx_full == 0 && trb_errors == 0 && cut_frames == 0);
	}

	/* 4. Switching back and forth under traffic: no frame lost, doubled or cut, no Start Transfer refused. */
	reset_all();
	{
		static const uint32_t kDepths[] = { 32, 1, 8, 1, 2, 32, 1, 17, 32, 1 };
		struct traffic tr = { .total = 1500, .host_reads = true };
		uint32_t r = 0;
		while (!traffic_done(&tr) && r < 20000u) {
			if (r % 7u == 0) {
				CHECK(sm8845_usbnet_set_depth(kDepths[(r / 7u) % 10u]) == 0);
			}
			traffic_round(&tr);
			r++;
		}
		CHECK(traffic_done(&tr) && tr.bad == 0);
		CHECK(ecm_tx_drop == tr.refused && ecm_rx_drop == 0 && u.cmd_errors == 0 && trb_errors == 0 && cut_frames == 0);
		CHECK(ecmq.fallbacks == 0);
	}

	/* 5. A late XferComplete after a switch ends the new list once; the queue stays on, no frame is lost. */
	reset_all();
	{
		struct traffic tr = { .total = 600, .host_reads = true };
		for (int i = 0; i < 5; i++) {
			traffic_round(&tr);
		}
		CHECK(sm8845_usbnet_set_depth(32) == 0);
		traffic_round(&tr);
		CHECK(u.ep[P_ECM_OUT].busy && ecmq.out_q && ecmq.out_seen == 0);
		events[nev++] = P_ECM_OUT; /* the host has sent nothing into this list yet */
		round_once();
		uint32_t rounds = run_traffic(&tr, 5000);
		CHECK(traffic_done(&tr) && tr.bad == 0 && rounds < 600u);
		CHECK(ecmq.early == 1u && ecmq.fallbacks == 0 && sm8845_usbnet_get_depth() == 32u);
		CHECK(ecm_rx_drop == 0 && u.cmd_errors == 0);
	}

	/* 6. A core that ends OUT lists at every short packet: three such lists turn the queue off, traffic goes on. */
	reset_all();
	sim_no_csp = true;
	CHECK(sm8845_usbnet_set_depth(32) == 0);
	{
		struct traffic tr = { .total = 300, .host_reads = true };
		uint32_t rounds = run_traffic(&tr, 5000);
		CHECK(traffic_done(&tr) && tr.bad == 0);
		CHECK(rounds >= 300u);
		CHECK(ecmq.fallbacks == 1u && sm8845_usbnet_get_depth() == 1u && ecmq.early == ECMQ_ROW_LIMIT);
		CHECK(ecmq.why != NULL && strcmp(ecmq.why, "OUT lists end early") == 0);
		CHECK(ecm_rx_drop == 0 && cut_frames == 0 && notes > 0);
	}

	/* 7. A host that stops reading: three IN lists time out (500 ms each), then the queue is off. */
	reset_all();
	CHECK(sm8845_usbnet_set_depth(32) == 0);
	{
		struct traffic tr = { .total = 200, .host_reads = false };
		for (int i = 0; i < 3; i++) {
			traffic_round(&tr);
			clock_us += 600000u;
			traffic_round(&tr);
		}
		CHECK(ecmq.timeouts == ECMQ_ROW_LIMIT && ecmq.fallbacks == 1u && sm8845_usbnet_get_depth() == 1u);
		CHECK(ecm_tx_drop - tr.refused == 3u * 32u);
		check_refusals(0, tr.refused);
		CHECK(u.ep[P_ECM_IN].busy && !ecmq.in_q); /* the next frame went out the old way */
		CHECK(strcmp(ecmq.why, "IN lists time out") == 0);
	}

	/* 8. A bus reset in the middle of a list (unconfigure, or resume from host mode clears the endpoints). */
	reset_all();
	CHECK(sm8845_usbnet_set_depth(32) == 0);
	{
		struct traffic tr = { .total = 400, .host_reads = true };
		for (int i = 0; i < 3; i++) {
			traffic_round(&tr);
		}
		xfer_end(P_ECM_IN);
		xfer_end(P_ECM_OUT);
		memset(u.ep, 0, sizeof(u.ep));
		events[nev++] = P_ECM_IN; /* late events of the ended lists */
		events[nev++] = P_ECM_OUT;
		round_once();
		CHECK(u.ep[P_ECM_OUT].busy && sim[P_ECM_OUT].active && u.cmd_errors == 0);
	}

	/* 9. With the host silent on OUT, a switch takes effect in the next round: depth 1 is the old single TRB again. */
	reset_all();
	CHECK(sm8845_usbnet_set_depth(32) == 0);
	round_once();
	CHECK(u.ep[P_ECM_OUT].busy && ecmq.out_q && ecmq.out_n == 32u);
	CHECK(sm8845_usbnet_set_depth(1) == 0);
	round_once();
	CHECK(u.ep[P_ECM_OUT].busy && !ecmq.out_q && sim_trb(P_ECM_OUT) == (volatile uint32_t *)(void *)(u.dma + TRB_OFF(P_ECM_OUT)));
	CHECK(sm8845_usbnet_set_depth(16) == 0);
	round_once();
	CHECK(u.ep[P_ECM_OUT].busy && ecmq.out_q && ecmq.out_n == 16u && u.cmd_errors == 0);

	/* 10. The switch takes 1 to 32 only, and a queue without its DMA area stays off. */
	reset_all();
	CHECK(sm8845_usbnet_set_depth(0) == EINVAL && sm8845_usbnet_set_depth(33) == EINVAL);
	CHECK(sm8845_usbnet_set_depth(1) == 0 && sm8845_usbnet_set_depth(32) == 0);
	ecmq.va = NULL;
	CHECK(sm8845_usbnet_get_depth() == 1u && sm8845_usbnet_set_depth(2) == ENODEV && sm8845_usbnet_set_depth(1) == 0);
	u.ecm_enabled = 0;
	ecmq.va = q_area;
	CHECK(sm8845_usbnet_set_depth(2) == ENODEV);

	/* 11. Frames the host completes while End Transfer runs reach en1: a list ended at a switch, a list ended after a
	 * late XferComplete, the single TRB ended at a switch to the queue. */
	for (int c = 0; c < 3; c++) {
		reset_all();
		struct traffic tr = { .total = 400, .host_reads = true };
		CHECK(sm8845_usbnet_set_depth(c == 2 ? 1u : 32u) == 0);
		for (int i = 0; i < 3; i++) {
			traffic_round(&tr);
		}
		CHECK(u.ep[P_ECM_OUT].busy && (ecmq.out_q != 0) == (c != 2));
		end_tr = &tr;
		end_window = c == 2 ? 1u : 5u;
		uint32_t sent = tr.rx_next;
		if (c == 1) {
			events[nev++] = P_ECM_OUT;
		} else {
			CHECK(sm8845_usbnet_set_depth(c == 0 ? 1u : 32u) == 0);
		}
		round_once();
		CHECK(tr.rx_next == sent + end_window);
		end_tr = NULL;
		uint32_t rounds = run_traffic(&tr, 5000);
		CHECK(traffic_done(&tr) && tr.bad == 0 && rounds < 1000u);
		CHECK(ecm_rx_drop == 0 && u.cmd_errors == 0 && trb_errors == 0 && cut_frames == 0);
	}

	return failed;
}
