// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// Makes and opens a Data window in a file with the kernel's own PersistOverlay.h, for tests/test_android_partition.py.
//   make <file> <first block> <pages> <page>...   a new window; each named page is filled with a pattern of its index
//   open <file> <first block> <pages>             prints "<result> <pages in use> <crc of the pages in use>"
#include "PersistOverlay.h"

#include <cstdio>
#include <cstdlib>
#include <vector>

struct FileOps {
  FILE *file; uint64_t first;
  bool seek(uint64_t block) { return !fseeko(file, off_t((first + block) * persist::kBlock), SEEK_SET); }
  bool read(uint64_t block, uint32_t n, void *dst) { return seek(block) && fread(dst, persist::kBlock, n, file) == n; }
  bool write(uint64_t block, uint32_t n, const void *src) { return seek(block) && fwrite(src, persist::kBlock, n, file) == n; }
  bool sync() { return !fflush(file); }
};

int main(int argc, char **argv) {
  if (argc < 5) return 2;
  const bool make = !strcmp(argv[1], "make");
  FileOps ops = {fopen(argv[2], "r+b"), strtoull(argv[3], nullptr, 10)};
  if (!ops.file) return 2;
  const uint64_t pages = strtoull(argv[4], nullptr, 10);
  uint8_t seed[32];
  for (unsigned i = 0; i < 32; ++i) seed[i] = uint8_t(i + 1);
  std::vector<uint8_t> bits(persist::bitmapBlocks(pages) * persist::kBlock), scratch(16 * persist::kBlock);
  persist::Overlay ov;
  const persist::Open result = ov.open(ops, pages, seed, !make, bits.data(), make);
  if (make) {
    if (result != persist::Open::Fresh) return 1;
    for (int a = 5; a < argc; ++a) {
      const uint64_t page = strtoull(argv[a], nullptr, 10);
      uint8_t data[persist::kBlock];
      for (unsigned i = 0; i < sizeof data; ++i) data[i] = uint8_t(page * 31 + i * 7 + (i >> 8));
      if (!ov.writePage(ops, page, data)) return 1;
    }
    return fclose(ops.file) != 0;
  }
  uint32_t crc = 0;
  auto load = [&](uint64_t index, const uint8_t *page) {
    crc = crc * 33 + uint32_t(index) + persist::crc32(page, persist::kBlock);
    return true;
  };
  if (result == persist::Open::Resumed && !ov.forEachPresent(ops, load, scratch.data(), 16)) return 1;
  printf("%d %llu %u\n", int(result), (unsigned long long)ov.present, crc);
  return 0;
}
