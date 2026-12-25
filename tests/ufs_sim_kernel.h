// SPDX-License-Identifier: BSD-2-Clause-Patent
// The part of the XNU kernel interface that bsd/dev/sm8845_ufs.c uses, for tests/ufs_driver_host_test.cpp. Included before the
// driver, whose own kernel headers are empty files in this test.
#pragma once
#include <pthread.h>
#include <sched.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#ifdef __cplusplus
extern "C" {
#endif

#undef PAGE_SIZE
#undef MIN
#undef MAX
#define PAGE_SIZE 4096u
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#undef __unused
#define __unused __attribute__((unused))
#undef TRUE
#undef FALSE
#define TRUE 1
#define FALSE 0

typedef uintptr_t sim_vm_offset_t;
typedef int sim_boolean_t;
#define vm_offset_t sim_vm_offset_t
#define vm_size_t size_t
#define boolean_t sim_boolean_t
#define kern_return_t int
#define wait_result_t int
#define thread_t void *
#define THREAD_NULL NULL
#define KERN_SUCCESS 0
#define VM_WIMG_IO 0
#define KMA_KOBJECT 0
#define KMA_ZERO 0
#define KMA_DATA 0
#define VM_KERN_MEMORY_IOKIT 0
#define kernel_map 0
#define THREAD_UNINT 0
#define THREAD_CONTINUE_NULL 0
#ifndef NSEC_PER_USEC
#define NSEC_PER_USEC 1000ull
#endif
#ifndef NSEC_PER_MSEC
#define NSEC_PER_MSEC 1000000ull
#endif

#define LCK_GRP_DECLARE(g, n) int g __unused
#define LCK_MTX_DECLARE(m, g) pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER
#define LCK_SPIN_DECLARE(m, g) pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER
#define lck_mtx_lock(m) sim_mtx_lock(m)
#define lck_mtx_unlock(m) sim_mtx_unlock(m)
#define lck_spin_lock(m) sim_spin_lock(m)
#define lck_spin_unlock(m) sim_spin_unlock(m)
#define assert_wait_timeout(ev, how, n, unit) sim_assert_wait((const void *)(ev), (uint64_t)(n) * (unit))
#define thread_block(c) sim_block()
#define thread_wakeup(ev) sim_wakeup((const void *)(ev), 0)
#define thread_wakeup_one(ev) sim_wakeup((const void *)(ev), 1)
#define delay_for_interval(n, unit) sim_delay((uint64_t)(n) * (unit))
#define mach_absolute_time() sim_time_ns()
#define absolutetime_to_nanoseconds(t, out) (*(out) = (t))
#define current_thread() sim_self()
#define kernel_thread_start(fn, arg, th) sim_thread_start((void (*)(void *, int))(fn), (arg), (th))
#define thread_deallocate(th) ((void)(th))
#define kmem_alloc(map, out, size, flags, tag) sim_alloc((out), (size))
#define kmem_alloc_contig(map, out, size, a, b, c, flags, tag) sim_alloc((out), (size))
#define kmem_free(map, va, size) sim_free(va)

void sim_mtx_lock(pthread_mutex_t *m);
void sim_mtx_unlock(pthread_mutex_t *m);
void sim_spin_lock(pthread_mutex_t *m);
void sim_spin_unlock(pthread_mutex_t *m);
void sim_assert_wait(const void *ev, uint64_t ns);
void sim_block(void);
void sim_wakeup(const void *ev, int one);
void sim_delay(uint64_t ns);
uint64_t sim_time_ns(void);
void *sim_self(void);
int sim_thread_start(void (*fn)(void *, int), void *arg, void **out);
int sim_alloc(sim_vm_offset_t *out, size_t size);
void sim_free(sim_vm_offset_t va);
int sim_printf(const char *fmt, ...) __attribute__((__format__(__printf__, 1, 2)));
int PE_parse_boot_argn(const char *name, void *out, int size);
uint32_t sim_rd32(sim_vm_offset_t a);
void sim_wr32(sim_vm_offset_t a, uint32_t v);

#ifdef __cplusplus
}
#else
#undef strlcpy
#define printf sim_printf
#define strlcpy(d, s, n) ((void)snprintf((d), (n), "%s", (s)))
#endif
