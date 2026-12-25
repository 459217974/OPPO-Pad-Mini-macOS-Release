// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): what NativeRamBlock keeps about the first store failure that stops its writes. No kernel
// dependency, shared with tests/ufs_queue_host_test.cpp and tests/ram_block_latch_host_test.cpp.
#pragma once

#include <stdint.h>

// The first failed store command of one request or flush. Blocks are relative to the store window.
struct Opd2515StoreFault {
  enum Op : uint8_t { kNone, kRead, kWrite, kSync };
  uint64_t block = 0;
  uint32_t count = 0;
  Op op = kNone;

  bool note(bool ok, Op what, uint64_t b, uint32_t n) {
    if (!ok && op == kNone) {
      op = what;
      block = b;
      count = n;
    }
    return ok;
  }

  // Which of the three ways into the latch this was. A read inside a write fetches the old page of a partial one.
  const char *entry(bool flush) const { return flush ? "flush" : (op == kRead ? "rmw-read" : "write"); }
};

// Stops the writes for good. True only for the caller that did it, which logs the reason.
static inline bool opd2515_write_latch(bool *latched) {
  return !__atomic_exchange_n(latched, true, __ATOMIC_ACQ_REL);
}
