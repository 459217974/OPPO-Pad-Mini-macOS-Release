// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// Compare the generated attachStore fragment to the pinned overlay implementation.
// Only the header and bitmap blocks are accessible to this store.
namespace original {
#include "original_overlay.h"
}

namespace {
struct OpenStore {
  std::vector<uint8_t> bytes;
  std::vector<uint32_t> calls;
  unsigned fail;

  bool issue(unsigned type, uint64_t block, uint32_t count) {
    assert(block + count <= bytes.size() / persist::kBlock);
    calls.push_back(type << 16 | uint32_t(block) << 8 | count);
    return calls.size() != fail;
  }
  bool read(uint64_t block, uint32_t count, void *dst) {
    if (!issue(1, block, count)) return false;
    memcpy(dst, bytes.data() + block * persist::kBlock, count * persist::kBlock);
    return true;
  }
  bool write(uint64_t block, uint32_t count, const void *src) {
    if (!issue(2, block, count)) return false;
    memcpy(bytes.data() + block * persist::kBlock, src, count * persist::kBlock);
    return true;
  }
  bool sync() { return issue(3, 0, 0); }
};

persist::Open attach(OpenStore &ops, persist::Overlay &overlay, uint64_t pages, const uint8_t *seedHash,
                     unsigned mode, uint8_t *overlayBits, bool reset, uint8_t *stage) {
  auto discardRequested = [reset] { return reset; };
#include "ram_block_open.inc"
  return result;
}

void testOverlayOpen() {
  constexpr unsigned block = persist::kBlock;
  const uint8_t seed[32] = {7};
  unsigned checked = 0;
  for (unsigned pages : {1u, block * 8 - 1, block * 8, block * 8 + 1}) {
    const size_t bb = persist::bitmapBlocks(pages);
    for (unsigned kind = 0; kind < 5; ++kind) {
      std::vector<uint8_t> medium((1 + bb) * block);
      if (kind) persist::encodeHeader(medium.data(), pages + (kind == 2), seed, 17);
      if (kind == 3) medium[60] ^= 1;
      medium[block] = 1;
      medium.back() = kind == 4 ? 0x80 : 0;
      for (unsigned mode : {1u, 2u}) for (bool reset : {false, true}) {
        unsigned calls = 0;
        for (unsigned fail = 0; fail <= calls; ++fail) {
          OpenStore expected{medium, {}, fail}, actual = expected;
          original::persist::Overlay ref;
          persist::Overlay target;
          std::vector<uint8_t> a(bb * block, 0xad), b = a, stage(2 * block, 0xd5);
          const auto want = ref.open(expected, pages, seed, mode == 1, a.data(), reset);
          const auto got = attach(actual, target, pages, seed, mode, b.data(), reset, stage.data());
          if (!fail) calls = unsigned(expected.calls.size());
          assert(int(got) == int(want));
          assert(actual.calls == expected.calls && actual.bytes == expected.bytes && a == b);
          assert(target.pages == ref.pages && target.generation == ref.generation && target.present == ref.present);
          assert(target.active == ref.active && target.header == ref.header && target.readOnly == ref.readOnly);
          assert(target.bitmap == b.data());
          for (unsigned i = 0; i < stage.size(); ++i) assert(stage[i] == (i < block ? 0 : 0xd5));
          ++checked;
        }
      }
    }
  }
  OpenStore empty{{}, {}, 0};
  persist::Overlay target;
  std::vector<uint8_t> page(block);
  assert(attach(empty, target, 1, seed, 2, page.data(), true, nullptr) == persist::Open::Failed);
  assert(attach(empty, target, 1, seed, 2, nullptr, true, page.data()) == persist::Open::Failed);
  assert(target.open(empty, 1, seed, false, page.data(), true, nullptr) == persist::Open::Failed);
  assert(empty.calls.empty() && !target.active);
  printf("PASS: %u overlay comparisons and missing buffers\n", checked);
}
}  // namespace
