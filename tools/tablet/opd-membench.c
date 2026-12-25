// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * opd-membench: measures and checks what the opd_ssbs=1 and opd_ish=1 kernel boot arguments change.
 *
 *   opd-membench ssbs              time a store-then-load loop with PSTATE.SSBS clear and set (a few seconds)
 *   opd-membench mem               random access latency and core-to-core round trip (under 30 s)
 *   opd-membench verify DIR [MiB]  pass data between cores, then write, read back and compare a file (default 512 MiB)
 *
 * Build on the tablet or a Mac: clang -O2 -arch arm64 -o opd-membench opd-membench.c
 * It needs no privileges. Exit status: 0 good, 1 data mismatch or I/O error, 2 usage.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#define ROUNDS 5

static uint64_t now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

static uint64_t next_random(uint64_t *s) {
	*s ^= *s << 13;
	*s ^= *s >> 7;
	*s ^= *s << 17;
	return *s;
}

static int by_value(const void *a, const void *b) {
	const double x = *(const double *)a, y = *(const double *)b;
	return (x > y) - (x < y);
}

static double median(double *v) {
	qsort(v, ROUNDS, sizeof(*v), by_value);
	return v[ROUNDS / 2];
}

static void print_sysctl(const char *name) {
	uint64_t value = 0;
	size_t size = sizeof(value);
	if (sysctlbyname(name, &value, &size, NULL, 0) == 0) printf("%s = %llu\n", name, value);
	else printf("%s: not in this kernel\n", name);
}

/* ---- ssbs ---- */

static sigjmp_buf no_ssbs;
static void on_sigill(int sig) { siglongjmp(no_ssbs, sig); }

/* S3_3_C4_C2_6 is SSBS; EL0 may access it when ID_AA64PFR1_EL1.SSBS is 2 or more. The bit is bit 12. */
static int read_ssbs(void) {
	uint64_t v;
	__asm__ volatile("mrs %0, S3_3_C4_C2_6" : "=r"(v));
	return (v >> 12) & 1;
}
static void write_ssbs(int on) {
	__asm__ volatile("msr S3_3_C4_C2_6, %0\n\tisb" : : "r"((uint64_t)on << 12));
}

/* A histogram: every store goes to an address that depends on data, and later loads have to pass it. */
static double histogram_ms(const uint8_t *data, size_t n) {
	uint32_t count[256] = {0};
	const uint64_t t0 = now_ns();
	for (int pass = 0; pass < 8; pass++) {
		for (size_t i = 0; i < n; i++) count[data[i]]++;
		__asm__ volatile("" : : "r"(count) : "memory");
	}
	return (double)(now_ns() - t0) / 1e6;
}

static int run_ssbs(void) {
	print_sysctl("hw.optional.arm.FEAT_SSBS");
	print_sysctl("machdep.opd_ssbs");

	const size_t n = 4u << 20;
	uint8_t *data = malloc(n);
	if (!data) return 1;
	uint64_t seed = 0x9e3779b97f4a7c15ull;
	for (size_t i = 0; i < n; i++) data[i] = (uint8_t)(next_random(&seed) >> 32);

	double off[ROUNDS], on[ROUNDS];
	signal(SIGILL, on_sigill);
	if (sigsetjmp(no_ssbs, 1) != 0) {
		for (int r = 0; r < ROUNDS; r++) off[r] = histogram_ms(data, n);
		printf("EL0 cannot access SSBS on this CPU; as started: %.2f ms\n", median(off));
		free(data);
		return 0;
	}
	const int initial = read_ssbs();
	printf("this process started with SSBS = %d\n", initial);
	for (int r = 0; r < ROUNDS; r++) {
		write_ssbs(0);
		off[r] = histogram_ms(data, n);
		write_ssbs(1);
		on[r] = histogram_ms(data, n);
	}
	write_ssbs(initial);
	const double m0 = median(off), m1 = median(on);
	printf("histogram, median of %d: SSBS=0 %.2f ms, SSBS=1 %.2f ms, ratio %.2f\n", ROUNDS, m0, m1, m0 / m1);
	free(data);
	return 0;
}

/* ---- mem ---- */

/* Follows one random cycle through all 64-byte lines of the buffer: every load waits for the one before. */
static int chase_ns(size_t bytes, double *result) {
	const size_t lines = bytes / 64;
	uint64_t *buf = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
	uint32_t *order = malloc(lines * sizeof(*order));
	if (buf == MAP_FAILED || !order) {
		free(order);
		return 1;
	}
	uint64_t seed = 88172645463325252ull;
	for (size_t i = 0; i < lines; i++) order[i] = (uint32_t)i;
	for (size_t i = lines - 1; i > 0; i--) {
		const size_t j = next_random(&seed) % (i + 1);
		const uint32_t t = order[i];
		order[i] = order[j];
		order[j] = t;
	}
	for (size_t i = 0; i < lines; i++) buf[order[i] * 8ull] = order[(i + 1) % lines] * 8ull;
	free(order);

	double v[ROUNDS];
	const size_t steps = 8u << 20;
	uint64_t at = 0;
	for (size_t i = 0; i < lines && i < steps; i++) at = buf[at];
	for (int r = 0; r < ROUNDS; r++) {
		const uint64_t t0 = now_ns();
		for (size_t i = 0; i < steps; i++) at = buf[at];
		__asm__ volatile("" : : "r"(at));
		v[r] = (double)(now_ns() - t0) / (double)steps;
	}
	munmap(buf, bytes);
	*result = median(v);
	return 0;
}

static _Alignas(128) _Atomic uint32_t ball;
#define TRIPS 2000000u

static void *pong(void *arg) {
	(void)arg;
	for (uint32_t i = 0; i < TRIPS; i++) {
		while (atomic_load_explicit(&ball, memory_order_acquire) != 2 * i + 1) {}
		atomic_store_explicit(&ball, 2 * i + 2, memory_order_release);
	}
	return NULL;
}

static int run_mem(void) {
	print_sysctl("machdep.opd_sh");
	static const size_t mib[] = {1, 8, 256};
	for (unsigned i = 0; i < sizeof(mib) / sizeof(mib[0]); i++) {
		double ns;
		if (chase_ns(mib[i] << 20, &ns)) return 1;
		printf("random access, %3zu MiB: %6.2f ns\n", mib[i], ns);
	}
	double v[ROUNDS];
	for (int r = 0; r < ROUNDS; r++) {
		pthread_t t;
		atomic_store(&ball, 0);
		if (pthread_create(&t, NULL, pong, NULL)) return 1;
		const uint64_t t0 = now_ns();
		for (uint32_t i = 0; i < TRIPS; i++) {
			atomic_store_explicit(&ball, 2 * i + 1, memory_order_release);
			while (atomic_load_explicit(&ball, memory_order_acquire) != 2 * i + 2) {}
		}
		v[r] = (double)(now_ns() - t0) / TRIPS;
		pthread_join(t, NULL);
	}
	printf("core to core round trip: %6.2f ns\n", median(v));
	return 0;
}

/* ---- verify ---- */

#define PAIRS 4
#define SLOTS 256u
#define SLOT_WORDS 64u
#define MESSAGES 1000000u

struct ring {
	_Alignas(128) _Atomic uint32_t head;
	_Alignas(128) _Atomic uint32_t tail;
	_Alignas(128) uint64_t slot[SLOTS][SLOT_WORDS];
	uint64_t bad;
};
static _Alignas(128) _Atomic uint64_t shared_count;

static uint64_t pattern(uint64_t seed, uint64_t index) {
	uint64_t x = seed + index * 0x9e3779b97f4a7c15ull;
	x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
	x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
	return x ^ (x >> 31);
}

static void *producer(void *arg) {
	struct ring *q = arg;
	for (uint32_t m = 0; m < MESSAGES; m++) {
		while (m - atomic_load_explicit(&q->tail, memory_order_acquire) >= SLOTS) sched_yield();
		for (uint32_t w = 0; w < SLOT_WORDS; w++) q->slot[m % SLOTS][w] = pattern(m, w);
		atomic_store_explicit(&q->head, m + 1, memory_order_release);
		atomic_fetch_add_explicit(&shared_count, 1, memory_order_relaxed);
	}
	return NULL;
}

static void *consumer(void *arg) {
	struct ring *q = arg;
	for (uint32_t m = 0; m < MESSAGES; m++) {
		while (atomic_load_explicit(&q->head, memory_order_acquire) == m) sched_yield();
		for (uint32_t w = 0; w < SLOT_WORDS; w++) q->bad += q->slot[m % SLOTS][w] != pattern(m, w);
		atomic_store_explicit(&q->tail, m + 1, memory_order_release);
		atomic_fetch_add_explicit(&shared_count, 1, memory_order_relaxed);
	}
	return NULL;
}

static int verify_cores(void) {
	struct ring *q = NULL;
	if (posix_memalign((void **)&q, 128, PAIRS * sizeof(*q))) return 1;
	memset(q, 0, PAIRS * sizeof(*q));
	pthread_t t[2 * PAIRS];
	for (int i = 0; i < PAIRS; i++) {
		if (pthread_create(&t[2 * i], NULL, producer, &q[i]) || pthread_create(&t[2 * i + 1], NULL, consumer, &q[i])) {
			exit(1);
		}
	}
	uint64_t bad = 0;
	for (int i = 0; i < 2 * PAIRS; i++) pthread_join(t[i], NULL);
	for (int i = 0; i < PAIRS; i++) bad += q[i].bad;
	const uint64_t want = 2ull * PAIRS * MESSAGES, got = atomic_load(&shared_count);
	printf("between cores: %llu wrong words, atomic count %llu of %llu\n", bad, got, want);
	free(q);
	return bad != 0 || got != want;
}

static int verify_file(const char *dir, uint64_t mib) {
	char path[1024];
	if (snprintf(path, sizeof(path), "%s/opd-membench.XXXXXX", dir) >= (int)sizeof(path)) return 1;
	const size_t chunk = 1u << 20, words = chunk / sizeof(uint64_t);
	uint64_t *buf = NULL;
	const int fd = mkstemp(path);
	if (fd < 0 || posix_memalign((void **)&buf, 16384, chunk)) {
		printf("%s: %s\n", path, strerror(errno));
		return 1;
	}
	unlink(path);
	/* F_NOCACHE: the reads below come from the storage device by DMA, not from the pages just written. */
	int failed = fcntl(fd, F_NOCACHE, 1) != 0;
	const uint64_t seed = now_ns(), t0 = now_ns();
	for (uint64_t m = 0; m < mib && !failed; m++) {
		for (size_t w = 0; w < words; w++) buf[w] = pattern(seed, m * words + w);
		failed = pwrite(fd, buf, chunk, (off_t)(m * chunk)) != (ssize_t)chunk;
	}
	if (!failed) failed = fcntl(fd, F_FULLFSYNC) != 0;
	uint64_t bad = 0, first = 0;
	for (uint64_t m = 0; m < mib && !failed; m++) {
		memset(buf, 0xa5, chunk);
		failed = pread(fd, buf, chunk, (off_t)(m * chunk)) != (ssize_t)chunk;
		for (size_t w = 0; w < words && !failed; w++) {
			if (buf[w] != pattern(seed, m * words + w) && bad++ == 0) first = (m * words + w) * 8;
		}
	}
	if (failed) printf("file: %s\n", strerror(errno));
	printf("file: %llu MiB, %llu wrong words", mib, bad);
	if (bad) printf(", the first at byte 0x%llx", first);
	printf(", %.1f s\n", (double)(now_ns() - t0) / 1e9);
	close(fd);
	free(buf);
	return failed || bad;
}

int main(int argc, char **argv) {
	if (argc == 2 && strcmp(argv[1], "ssbs") == 0) return run_ssbs();
	if (argc == 2 && strcmp(argv[1], "mem") == 0) return run_mem();
	if ((argc == 3 || argc == 4) && strcmp(argv[1], "verify") == 0) {
		const uint64_t mib = argc == 4 ? strtoull(argv[3], NULL, 10) : 512;
		if (mib > 0 && mib <= 16384) {
			print_sysctl("machdep.opd_sh");
			const int cores = verify_cores(), file = verify_file(argv[2], mib);
			printf("%s\n", cores || file ? "FAIL" : "PASS");
			return cores || file;
		}
	}
	fprintf(stderr, "usage: opd-membench ssbs | mem | verify DIR [MiB]\n");
	return 2;
}
