/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved. */
/* A thread call: a thread of its own that runs the function once its deadline has come. Cancelling and freeing behave as the kernel's for
 * a call made without THREAD_CALL_OPTIONS_ONCE: thread_call_cancel_wait waits for a running one only if it cancelled none. */
#ifndef OPD_VT_HOST_THREAD_CALL_H
#define OPD_VT_HOST_THREAD_CALL_H
#include "VtHostKernel.h"

typedef void *thread_call_param_t;
struct OpdThreadCall {
    void (*run)(thread_call_param_t, thread_call_param_t);
    void *argument;
    IOLock lock;
    uint64_t deadline = 0;   /* 0: not entered */
    bool running = false, freed = false;
};
typedef OpdThreadCall *thread_call_t;
inline void *opdThreadCallMain(void *p) {
    thread_call_t c = static_cast<thread_call_t>(p);
    IOLockLock(&c->lock);
    while (!c->freed) {
        if (!c->deadline) { IOLockSleep(&c->lock, nullptr, THREAD_UNINT); continue; }
        if (mach_absolute_time() < c->deadline) { IOLockSleepDeadline(&c->lock, nullptr, c->deadline, THREAD_UNINT); continue; }
        c->deadline = 0;
        c->running = true;
        IOLockUnlock(&c->lock);
        c->run(c->argument, nullptr);
        IOLockLock(&c->lock);
        c->running = false;
        IOLockWakeup(&c->lock, nullptr, false);
    }
    IOLockUnlock(&c->lock);
    delete c;
    return nullptr;
}
inline thread_call_t thread_call_allocate(void (*run)(thread_call_param_t, thread_call_param_t), void *argument) {
    pthread_t made;
    thread_call_t c = new OpdThreadCall{run, argument, {}};
    if (pthread_create(&made, nullptr, opdThreadCallMain, c)) { delete c; return nullptr; }
    pthread_detach(made);
    return c;
}
inline bool thread_call_enter_delayed(thread_call_t c, uint64_t deadline) {
    IOLockLock(&c->lock);
    const bool was = c->deadline;
    c->deadline = deadline;
    IOLockWakeup(&c->lock, nullptr, false);
    IOLockUnlock(&c->lock);
    return was;
}
inline bool thread_call_cancel_wait(thread_call_t c) {
    IOLockLock(&c->lock);
    const bool was = c->deadline;
    c->deadline = 0;
    while (!was && c->running) IOLockSleep(&c->lock, nullptr, THREAD_UNINT);
    IOLockUnlock(&c->lock);
    return was;
}
inline bool thread_call_free(thread_call_t c) {   /* as the kernel's: not one that is entered */
    IOLockLock(&c->lock);
    const bool free = !c->deadline;
    c->freed = free;
    IOLockWakeup(&c->lock, nullptr, false);
    IOLockUnlock(&c->lock);
    return free;
}
#endif
