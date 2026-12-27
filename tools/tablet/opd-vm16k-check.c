// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * opd-vm16k-check: checks what XNU patches 0080-0082 change for the 16 KiB pages of 64-bit processes on a kernel
 * of 4 KiB pages. A Mac gives the same answers.
 *
 *   opd-vm16k-check DIR          a mapped file reads zeros past its end up to its 16 KiB page end and SIGBUS after,
 *                                and what a shared map stores there never reaches the file (0080); out-of-line
 *                                message memory carries none of the sender's memory around it (0081)
 *   opd-vm16k-check --shm        64 System V segments of 5000 bytes made and removed, then one more (0082); on a
 *                                kernel without 0082 this leaves shmget() failing with ENOMEM until restart
 *   opd-vm16k-check --kleak N    N calls that send 128 KiB of properties out of line to the kernel (0081); on a kernel
 *                                without 0081 each loses up to 24 KiB of kernel address space and a map entry.
 *                                Compare the in-use count of `sudo zprint | grep VM.map.entries` before and after.
 *
 * Build on a Mac: clang -O2 -arch arm64 -o opd-vm16k-check opd-vm16k-check.c -framework IOKit -framework CoreFoundation
 * It needs no privileges. Exit status: 0 all PASS, 1 a FAIL.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <unistd.h>

static sigjmp_buf jb;
static volatile int got_sig;
static int failures;
static void on_sig(int s) { got_sig = s; siglongjmp(jb, 1); }

// -1: signal, else the byte
static int probe(volatile char *p) {
	got_sig = 0;
	if (sigsetjmp(jb, 1) == 0) return (unsigned char)*p;
	return -1;
}

static void expect(int ok, const char *what) {
	printf("%s %s\n", ok ? "PASS" : "FAIL", what);
	failures += !ok;
}

static int make_file(const char *path, size_t size, char fill) {
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) { perror(path); exit(2); }
	char *buf = malloc(size ? size : 1);
	memset(buf, fill, size);
	if (write(fd, buf, size) != (ssize_t)size) { perror("write"); exit(2); }
	free(buf);
	fsync(fd);
	return fd;
}

static void eof_case(const char *dir, size_t size, int flags, int prot) {
	char path[512], what[256];
	snprintf(path, sizeof(path), "%s/vm16k2-%zu.bin", dir, size);
	int fd = make_file(path, size, 'A');
	char *m = mmap(NULL, 0x8000, prot, flags, fd, 0);
	if (m == MAP_FAILED) { perror("mmap"); exit(2); }
	size_t page_end = (size + 0x3fff) & ~(size_t)0x3fff;
	int ok = 1;
	for (size_t off = 0; off < 0x8000; off += 0x1000) {
		size_t at = off < size && size < off + 0x1000 ? size : off;   // first byte past the end in this 4 KiB
		int v = probe(m + at);
		int want = at < size ? 'A' : (at < page_end ? 0 : -1);
		if (v != want) {
			printf("  [%zu] = %d, want %d\n", at, v, want);
			ok = 0;
		}
	}
	snprintf(what, sizeof(what), "file of %zu bytes (%s%s): zeros to its 16 KiB page end, SIGBUS after", size,
	    flags & MAP_SHARED ? "shared" : "private", prot & PROT_WRITE ? " rw" : " ro");
	expect(ok, what);
	munmap(m, 0x8000);
	close(fd);
	unlink(path);
}

static void eof_resize(const char *dir) {
	char path[512];
	snprintf(path, sizeof(path), "%s/vm16k2-resize.bin", dir);
	int fd = make_file(path, 12000, 'A');
	char *m = mmap(NULL, 0x4000, PROT_READ, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED) { perror("mmap"); exit(2); }
	int z = probe(m + 12288);                          // the zero page past the end
	ftruncate(fd, 5000);
	int a = probe(m + 4999), b = probe(m + 5000), c = probe(m + 8192), d = probe(m + 12288);
	ftruncate(fd, 20000);
	int e = probe(m + 12288);
	char B = 'B';
	pwrite(fd, &B, 1, 12288);
	int f = probe(m + 12288);
	printf("  12000 bytes: [12288]=%d; to 5000: [4999]=%d [5000]=%d [8192]=%d [12288]=%d; to 20000: [12288]=%d; "
	    "pwrite B there: %d\n", z, a, b, c, d, e, f);
	expect(z == 0 && a == 'A' && b == 0 && c == 0 && d == 0 && e == 0 && f == 'B',
	    "a file that shrinks and grows reads zeros past its end and its own data after a write");
	munmap(m, 0x4000);
	close(fd);
	unlink(path);
}

// 0: stored, -1: signal
static int poke(volatile char *p, char v) {
	got_sig = 0;
	if (sigsetjmp(jb, 1) == 0) { *p = v; return 0; }
	return -1;
}

// A shared writable map of a 5000-byte file stores past its end in its last 16 KiB page. msync() writes the file up
// to its end only, and its size stays. A Mac keeps the stored bytes in its cache until the page goes (MS_INVALIDATE)
// and they never reach the file; a kernel of 4 KiB pages drops the pages wholly past the end at the msync() (0080).
static void eof_write(const char *dir, int grow) {
	char path[512], buf[16];
	snprintf(path, sizeof(path), "%s/vm16k2-write.bin", dir);
	int fd = make_file(path, 5000, 'A');
	char *m = mmap(NULL, 0x4000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED) { perror("mmap"); exit(2); }
	int st = poke(m + 4999, 'B') | poke(m + 6000, 'W') | poke(m + 8192, 'W') | poke(m + 12288, 'W');
	int ms = msync(m, 0x4000, MS_SYNC);
	off_t size = lseek(fd, 0, SEEK_END);
	ssize_t tail = pread(fd, buf, sizeof(buf), 4995), past = pread(fd, buf + 8, 1, 8192);
	int a = probe(m + 4999), b = probe(m + 8192);
	munmap(m, 0x4000);
	int c, d, e;
	if (grow) {
		// the file grows over what the map stored: it reads zeros there
		ftruncate(fd, 20000);
		char x = 1, y = 1, z = 1;
		pread(fd, &x, 1, 6000), pread(fd, &y, 1, 8192), pread(fd, &z, 1, 12288);
		c = x, d = y, e = z;
	} else {
		m = mmap(NULL, 0x4000, PROT_READ, MAP_SHARED, fd, 0);
		ms |= msync(m, 0x4000, MS_INVALIDATE);
		munmap(m, 0x4000);
		m = mmap(NULL, 0x4000, PROT_READ, MAP_SHARED, fd, 0);
		c = probe(m + 6000), d = probe(m + 8192), e = probe(m + 12288);
		munmap(m, 0x4000);
	}
	printf("  stores %d msync %d size %lld pread(4995)=%zd pread(8192)=%zd; map [4999]=%d [8192]=%d (cache); "
	    "%s: [6000]=%d [8192]=%d [12288]=%d\n", st, ms, (long long)size, tail, past, a, b,
	    grow ? "grown to 20000" : "after MS_INVALIDATE", c, d, e);
	expect(!st && !ms && size == 5000 && tail == 5 && buf[4] == 'B' && !past && a == 'B' && !c && !d && !e,
	    grow ? "stores past the end of a shared map, msync, the file grows: zeros there"
	         : "stores past the end of a shared map, msync: file unchanged past its end, zeros there once dropped");
	close(fd);
	unlink(path);
}

typedef struct {
	mach_msg_header_t h;
	mach_msg_body_t b;
	mach_msg_ool_descriptor_t d;
} ool_msg_t;

static void ool(size_t off, size_t len) {
	mach_port_t port;
	mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port);
	mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND);
	char *p = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
	memset(p, 'S', 1 << 20);
	memset(p + off, 'D', len);
	ool_msg_t s = {0};
	s.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0) | MACH_MSGH_BITS_COMPLEX;
	s.h.msgh_size = sizeof(s);
	s.h.msgh_remote_port = port;
	s.b.msgh_descriptor_count = 1;
	s.d.address = p + off;
	s.d.size = (mach_msg_size_t)len;
	s.d.copy = MACH_MSG_VIRTUAL_COPY;
	s.d.type = MACH_MSG_OOL_DESCRIPTOR;
	struct { ool_msg_t m; mach_msg_trailer_t t; } r = {0};
	kern_return_t kr = mach_msg(&s.h, MACH_SEND_MSG, sizeof(s), 0, MACH_PORT_NULL, 0, 0);
	kr |= mach_msg(&r.m.h, MACH_RCV_MSG, 0, sizeof(r), port, 0, 0);
	unsigned char *a = r.m.d.address;
	unsigned char *pg = (unsigned char *)((uintptr_t)a & ~(uintptr_t)0x3fff);
	unsigned char *end = (unsigned char *)(((uintptr_t)a + len + 0x3fff) & ~(uintptr_t)0x3fff);
	int before = 0, after = 0;
	for (unsigned char *q = pg; q < a; q++) before += *q == 'S';
	for (unsigned char *q = a + len; q < end; q++) after += *q == 'S';
	char what[160];
	snprintf(what, sizeof(what), "OOL off=0x%zx len=0x%zx: data intact, sender bytes around it %d + %d", off, len,
	    before, after);
	expect(kr == KERN_SUCCESS && a[0] == 'D' && a[len - 1] == 'D' && !before && !after, what);
	vm_deallocate(mach_task_self(), (vm_address_t)a, len);
	munmap(p, 1 << 20);
	mach_port_destruct(mach_task_self(), port, -1, 0);
}

static void shm(void) {
	int ok = 1;
	for (int i = 0; i < 64 && ok; i++) {
		int id = shmget(IPC_PRIVATE, 5000, IPC_CREAT | 0600);
		ok = id >= 0 && shmctl(id, IPC_RMID, NULL) == 0;
	}
	int id = shmget(IPC_PRIVATE, 0x10000, IPC_CREAT | 0600);
	expect(ok && id >= 0, "64 segments of 5000 bytes made and removed, then a 64 KiB segment");
	if (id >= 0) shmctl(id, IPC_RMID, NULL);
}

// IORegistryEntrySetCFProperties() sends the serialized properties out of line; the kernel copies them out to
// kernel_map (is_io_registry_entry_set_properties) and frees the 4 KiB pages of the data. 128 KiB of data is well
// past the size the kernel copies into a buffer of its own; the serialized buffer lies wherever malloc() put it.
static void kleak(long n) {
	io_registry_entry_t root = IORegistryGetRootEntry(kIOMainPortDefault);
	const CFIndex len = 0x20000;
	UInt8 *bytes = malloc((size_t)len);
	memset(bytes, 'x', (size_t)len);
	CFDataRef data = CFDataCreate(NULL, bytes, len);
	free(bytes);
	CFStringRef key = CFSTR("vm16k2check");
	CFDictionaryRef dict = CFDictionaryCreate(NULL, (const void **)&key, (const void **)&data, 1,
	    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	long answered = 0;
	for (long i = 0; i < n; i++) {
		kern_return_t kr = IORegistryEntrySetCFProperties(root, dict);
		answered += kr != MACH_SEND_INVALID_DEST && kr != MACH_RCV_INVALID_NAME && kr != KERN_RESOURCE_SHORTAGE;
		if (i == 0) printf("kleak: first call returned 0x%x\n", kr);
	}
	printf("kleak: %ld of %ld calls answered by the kernel\n", answered, n);
	expect(answered == n, "every call reached the kernel; compare VM.map.entries in use before and after");
	CFRelease(dict);
	CFRelease(data);
	IOObjectRelease(root);
}

int main(int argc, char **argv) {
	setvbuf(stdout, NULL, _IONBF, 0);
	struct sigaction sa = {0};
	sa.sa_handler = on_sig;
	sigaction(SIGBUS, &sa, NULL);
	sigaction(SIGSEGV, &sa, NULL);
	printf("getpagesize=%d vm_kernel_page_size=%lu\n", getpagesize(), (unsigned long)vm_kernel_page_size);
	if (argc > 1 && !strcmp(argv[1], "--shm")) {
		shm();
	} else if (argc > 2 && !strcmp(argv[1], "--kleak")) {
		kleak(atol(argv[2]));
	} else {
		const char *dir = argc > 1 ? argv[1] : "/tmp";
		eof_case(dir, 5000, MAP_SHARED, PROT_READ);
		eof_case(dir, 100, MAP_SHARED, PROT_READ);
		eof_case(dir, 100, MAP_PRIVATE, PROT_READ | PROT_WRITE);
		eof_case(dir, 12288, MAP_SHARED, PROT_READ);
		eof_case(dir, 16384, MAP_SHARED, PROT_READ);
		eof_resize(dir);
		eof_write(dir, 0);
		eof_write(dir, 1);
		ool(0x1000, 0x40000);
		ool(0x2000, 0x40000);
		ool(0x1000, 0x41000);
		ool(0x4000, 0x40000);
		ool(0x4100, 0x40000);
	}
	printf("%s\n", failures ? "FAILED" : "OK");
	return failures != 0;
}
