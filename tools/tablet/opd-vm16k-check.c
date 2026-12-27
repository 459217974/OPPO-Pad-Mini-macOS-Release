// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * opd-vm16k-check: checks what XNU patches 0080-0083 change for the 16 KiB pages of 64-bit processes on a kernel
 * of 4 KiB pages. A Mac gives the same answers.
 *
 *   opd-vm16k-check DIR          a mapped file reads zeros past its end up to its 16 KiB page end and SIGBUS after,
 *                                and what a shared map stores there never reaches the file (0080); out-of-line
 *                                message memory carries none of the sender's memory around it (0081)
 *   opd-vm16k-check --shm        64 System V segments of 5000 bytes made and removed, then one more (0082); on a
 *                                kernel without 0082 this leaves shmget() failing with ENOMEM until restart
 *   opd-vm16k-check --pages      every page size user space sees is 16 KiB, counts of pages are in such pages
 *                                (host statistics, vm.pages, vm.page_free_count), and a region or memory entry
 *                                reports a 16 KiB page once for any of its 4 KiB pages (vm_region, proc_pidinfo,
 *                                mach_vm_page_range_query, mach_vm_page_query, mach_memory_entry_get_page_counts)
 *                                (0083). It only reads, apart from memory of its own.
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
#include <libproc.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach/memory_entry.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <sys/sysctl.h>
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

// A shared writable map of a 5000-byte file stores past its end in its last 16 KiB page. msync() succeeds and writes
// the file up to its end only, and its size stays. A Mac keeps the stored bytes in its cache until the page goes
// (MS_INVALIDATE) and then reads zeros there, also when the file grows. A kernel of 4 KiB pages writes the 4 KiB page
// with the end the same way, so 6000 reads zero; the pages wholly past the end (8192, 12288) stay dirty in the cache
// (0080), so there a map shows the stored bytes after MS_INVALIDATE and a file that grows over them gets them, as on a
// Mac whose file grows before the page is written. Either is a PASS there; the line says which.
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
	int kept = d == 'W' && e == 'W';
	expect(!st && !ms && size == 5000 && tail == 5 && buf[4] == 'B' && !past && a == 'B' && !c &&
	    ((!d && !e) || kept),
	    grow ? (kept ? "stores past the end of a shared map, msync, the file grows: zeros at 6000, the stores kept "
	                   "at 8192 and 12288"
	                 : "stores past the end of a shared map, msync, the file grows: zeros there")
	         : (kept ? "stores past the end of a shared map, msync: file unchanged past its end, zeros at 6000 once "
	                   "dropped, the stores kept in the cache at 8192 and 12288"
	                 : "stores past the end of a shared map, msync: file unchanged past its end, zeros there once "
	                   "dropped"));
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

static uint64_t sysctl_u64(const char *name) {
	uint64_t v = 0;
	size_t len = sizeof(v);
	if (sysctlbyname(name, &v, &len, NULL, 0) != 0) {
		printf("  %s: not available\n", name);
		return 0;
	}
	return len == sizeof(uint32_t) ? (uint32_t)v : v;
}

// a over b within [lo, hi]
static int ratio_in(double a, double b, double lo, double hi) { return b > 0 && a / b >= lo && a / b <= hi; }

static void page_sizes(void) {
	vm_size_t host = 0;
	host_page_size(mach_host_self(), &host);
	uint64_t vm = sysctl_u64("vm.pagesize"), hw = sysctl_u64("hw.pagesize");
	printf("  getpagesize %d vm_page_size %lu vm_kernel_page_size %lu host_page_size %lu vm.pagesize %llu "
	    "hw.pagesize %llu\n", getpagesize(), (unsigned long)vm_page_size, (unsigned long)vm_kernel_page_size,
	    (unsigned long)host, vm, hw);
	expect(getpagesize() == 0x4000 && vm_page_size == 0x4000 && vm_kernel_page_size == 0x4000 && host == 0x4000 &&
	    vm == 0x4000 && hw == 0x4000, "every page size user space sees is 16 KiB");
}

static void page_counts(void) {
	uint64_t mem = sysctl_u64("hw.memsize"), pagesize = sysctl_u64("vm.pagesize");
	uint64_t pages = sysctl_u64("vm.pages");
	printf("  hw.memsize %llu, vm.pages %llu x vm.pagesize %llu = %llu\n", mem, pages, pagesize, pages * pagesize);
	expect(ratio_in((double)(pages * pagesize), (double)mem, 0.8, 1.0), "vm.pages x vm.pagesize is the memory");

	vm_statistics64_data_t s64;
	mach_msg_type_number_t n = HOST_VM_INFO64_COUNT;
	kern_return_t kr = host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&s64, &n);
	uint64_t sum = (uint64_t)s64.free_count + s64.active_count + s64.inactive_count + s64.wire_count +
	    s64.throttled_count + s64.compressor_page_count;
	printf("  host_statistics64: free %u active %u inactive %u wired %u throttled %u compressor %u; "
	    "x vm_kernel_page_size = %llu\n", s64.free_count, s64.active_count, s64.inactive_count, s64.wire_count,
	    s64.throttled_count, s64.compressor_page_count, sum * vm_kernel_page_size);
	expect(kr == KERN_SUCCESS && ratio_in((double)(sum * vm_kernel_page_size), (double)mem, 0.8, 1.05),
	    "host_statistics64 pages x vm_kernel_page_size is the memory");

	vm_statistics_data_t s32;
	n = HOST_VM_INFO_COUNT;
	kr = host_statistics(mach_host_self(), HOST_VM_INFO, (host_info_t)&s32, &n);
	uint64_t wired32 = s32.wire_count, wired64 = s64.wire_count;
	uint64_t free_sysctl = sysctl_u64("vm.page_free_count") + sysctl_u64("vm.page_speculative_count");
	uint64_t internal = sysctl_u64("vm.page_pageable_internal_count");
	printf("  host_statistics wired %llu; vm.page_free_count + vm.page_speculative_count %llu; "
	    "vm.page_pageable_internal_count %llu, internal_page_count %u\n", wired32, free_sysctl, internal,
	    s64.internal_page_count);
	// the counts move between the reads; a count in 4 KiB pages is 4 times the others
	expect(kr == KERN_SUCCESS && ratio_in((double)wired32, (double)wired64, 0.5, 2.0) &&
	    ratio_in((double)internal, (double)s64.internal_page_count, 0.5, 2.0) &&
	    (free_sysctl + s64.free_count < 0x4000 || ratio_in((double)free_sysctl, (double)s64.free_count, 0.25, 4.0)),
	    "host_statistics and the vm.page_*_count sysctls count in the same pages");
}

// A region of 4 pages of 16 KiB, of its own (its tag keeps it from joining a neighbour), with the 4 KiB parts in
// `touched` written: what vm_region, proc_pidinfo and mach_vm_page_range_query report for it. VM_REGION_TOP_INFO
// counts the resident pages of the whole object; on a kernel of 4 KiB pages that is their number in 16 KiB, rounded
// up, which can be less than the pages they are in (top_min).
static void region_case(const char *what, const int *touched, int ntouched, unsigned want, unsigned top_min) {
	mach_vm_address_t a = 0;
	mach_vm_size_t size = 0x10000;
	if (mach_vm_allocate(mach_task_self(), &a, size, VM_FLAGS_ANYWHERE | VM_MAKE_TAG(VM_MEMORY_APPLICATION_SPECIFIC_16))) {
		printf("mach_vm_allocate failed\n");
		exit(2);
	}
	for (int i = 0; i < ntouched; i++) ((volatile char *)a)[touched[i] * 0x1000] = 1;

	mach_vm_address_t ra = a;
	mach_vm_size_t rsize = 0;
	mach_port_t obj = MACH_PORT_NULL;
	vm_region_extended_info_data_t ext = {0};
	mach_msg_type_number_t n = VM_REGION_EXTENDED_INFO_COUNT;
	kern_return_t kr = mach_vm_region(mach_task_self(), &ra, &rsize, VM_REGION_EXTENDED_INFO, (vm_region_info_t)&ext,
	    &n, &obj);
	vm_region_top_info_data_t top = {0};
	mach_vm_address_t ta = a;
	mach_vm_size_t tsize = 0;
	n = VM_REGION_TOP_INFO_COUNT;
	kr |= mach_vm_region(mach_task_self(), &ta, &tsize, VM_REGION_TOP_INFO, (vm_region_info_t)&top, &n, &obj);
	struct proc_regioninfo pri = {0};
	int got = proc_pidinfo(getpid(), PROC_PIDREGIONINFO, a, &pri, sizeof(pri));
	int disp[16] = {0};
	mach_vm_size_t ndisp = 16;
	kr |= mach_vm_page_range_query(mach_task_self(), a, size, (mach_vm_address_t)disp, &ndisp);
	unsigned present = 0, queried = 0;
	for (mach_vm_size_t i = 0; i < ndisp && i < 16; i++) present += (disp[i] & VM_PAGE_QUERY_PAGE_PRESENT) != 0;
	// one query at the start of each page of vm_kernel_page_size
	for (mach_vm_address_t p = a; p < a + size; p += vm_kernel_page_size) {
		int d = 0, ref = 0;
		kr |= mach_vm_page_query(mach_task_self(), p, &d, &ref);
		queried += (d & VM_PAGE_QUERY_PAGE_PRESENT) != 0;
	}
	printf("  %s: region 0x%llx+0x%llx resident %u dirtied %u; top private %u; pidinfo resident %u; "
	    "page_range_query %llu pages, %u present; page_query %u present\n", what, ra, rsize, ext.pages_resident,
	    ext.pages_dirtied, top.private_pages_resident, got == sizeof(pri) ? pri.pri_pages_resident : 0u, ndisp, present,
	    queried);
	char line[200];
	snprintf(line, sizeof(line), "region of 4 x 16 KiB, %s: %u pages resident everywhere", what, want);
	expect(kr == KERN_SUCCESS && ra == a && rsize == size && ext.pages_resident == want && ext.pages_dirtied == want &&
	    top.private_pages_resident >= top_min && top.private_pages_resident <= want && got == sizeof(pri) &&
	    pri.pri_pages_resident == want && ndisp == 4 && present == want && queried == want, line);
	mach_vm_deallocate(mach_task_self(), a, size);
}

// A named memory entry of 4 pages of 16 KiB with the 4 KiB parts in `touched` written:
// mach_memory_entry_get_page_counts() counts a page once for any of its 4 KiB pages.
static void entry_case(const char *what, const int *touched, int ntouched, uint64_t want) {
	memory_object_size_t size = 0x10000;
	mach_port_t entry = MACH_PORT_NULL;
	kern_return_t kr = mach_make_memory_entry_64(mach_task_self(), &size, 0, MAP_MEM_NAMED_CREATE | VM_PROT_DEFAULT,
	    &entry, MACH_PORT_NULL);
	mach_vm_address_t a = 0;
	if (kr == KERN_SUCCESS)
		kr = mach_vm_map(mach_task_self(), &a, size, 0, VM_FLAGS_ANYWHERE, entry, 0, FALSE, VM_PROT_DEFAULT,
		    VM_PROT_DEFAULT, VM_INHERIT_NONE);
	if (kr != KERN_SUCCESS) {
		printf("memory entry: 0x%x\n", kr);
		exit(2);
	}
	for (int i = 0; i < ntouched; i++) ((volatile char *)a)[touched[i] * 0x1000] = 1;
	uint64_t resident = 0, dirty = 0, swapped = 0;
	kr = mach_memory_entry_get_page_counts(entry, &resident, &dirty, &swapped);
	printf("  entry of 0x%llx, %s: resident %llu dirty %llu swapped %llu\n", size, what, resident, dirty, swapped);
	char line[200];
	snprintf(line, sizeof(line), "memory entry of 4 x 16 KiB, %s: %llu pages resident and dirty", what, want);
	expect(kr == KERN_SUCCESS && size == 0x10000 && resident == want && dirty == want && !swapped, line);
	mach_vm_deallocate(mach_task_self(), a, size);
	mach_port_deallocate(mach_task_self(), entry);
}

static void pages(void) {
	page_sizes();
	page_counts();
	static const int first_page[] = {0, 1, 2, 3};
	static const int each_page[] = {1, 5, 9, 13};
	static const int one[] = {6};
	region_case("all 4 KiB of the first 16 KiB written", first_page, 4, 1, 1);
	region_case("one 4 KiB of each 16 KiB written", each_page, 4, 4, 1);
	region_case("one 4 KiB written", one, 1, 1, 1);
	static const int all[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
	entry_case("all written", all, 16, 4);
	entry_case("one 4 KiB of each 16 KiB written", each_page, 4, 4);
	entry_case("one 4 KiB written", one, 1, 1);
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
	} else if (argc > 1 && !strcmp(argv[1], "--pages")) {
		pages();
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
