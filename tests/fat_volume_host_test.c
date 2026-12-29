// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
//
// Read-only FAT traversal with a sparse memory callback and synthetic directory entries.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static unsigned allocated, released, live, peak;
static int fail_next;

static void *allocate_block(size_t n)
{
    CHECK(n == 512u);
    if (fail_next) { fail_next = 0; return NULL; }
    void *block = malloc(n);
    CHECK(block);
    ++allocated;
    if (++live > peak) peak = live;
    return block;
}

static void release_block(void *block)
{
    CHECK(block && live);
    --live;
    ++released;
    free(block);
}

#define malloc allocate_block
#define free release_block
#include "../board/opd2515/package/qcom/FatVolume.c"
#undef free
#undef malloc

static struct {
    FatVolume vol;
    uint8_t prefix[384 * 1024], data[2 * 8192], out[2 * 8192];
    uint64_t length, file_at, root_at;
    uint32_t bits, bps, first, bytes, seen, child;
    int fail, interleave;
    char lookup[256], display[256];
} disk;

static void store16(uint8_t *p, unsigned n) { p[0] = (uint8_t)n; p[1] = (uint8_t)(n >> 8); }
static void store32(uint8_t *p, unsigned n) { store16(p, n); store16(p + 2, n >> 16); }

static int memory_read(void *ctx, uint64_t at, void *dst, size_t n)
{
    CHECK(ctx == &disk && at <= disk.length && n <= disk.length - at);
    if ((disk.fail == 1 && at == disk.root_at) || (disk.fail == 2 && at >= disk.bps && at < disk.root_at)) {
        memset(dst, 0, n);
        return 1;
    }
    if (at >= disk.file_at && at - disk.file_at < disk.bytes) {
        CHECK(n <= disk.bytes - (at - disk.file_at));
        memcpy(dst, disk.data + (at - disk.file_at), n);
    } else {
        CHECK(at <= sizeof disk.prefix && n <= sizeof disk.prefix - at);
        memcpy(dst, disk.prefix + at, n);
    }
    if (disk.interleave && at == disk.root_at) {
        FatFile nested;
        disk.interleave = 0;
        CHECK(fat_open(&disk.vol, "subdir/inside.bin", &nested) == FatOk && nested.size == disk.bytes);
    }
    return 0;
}

static void link_cluster(uint32_t c, uint32_t next)
{
    uint8_t *p = disk.prefix + disk.bps + (c * disk.bits) / 8;
    if (disk.bits == 32) store32(p, next);
    else if (disk.bits == 16) store16(p, next);
    else if (c & 1) store16(p, (p[0] & 15u) | (next << 4));
    else store16(p, (p[1] & 0xf0u) << 8 | (next & 0xfffu));
}

static void entry(uint8_t *p, const char *name, uint32_t first, uint32_t bytes, int dir)
{
    memcpy(p, name, 11);
    p[11] = dir ? 0x10 : 0x20;
    store16(p + 26, first);
    store32(p + 28, bytes);
}

static void make_disk(unsigned bits, unsigned bps, unsigned spc, unsigned len, int unicode)
{
    memset(&disk, 0, sizeof disk);
    disk.bits = bits;
    disk.bps = bps;
    const unsigned clusters = bits == 12 ? 128 : bits == 16 ? 4096 : 65536;
    const unsigned table = ((clusters + 2) * bits + bps * 8 - 1) / (bps * 8);
    const unsigned root_entries = bits == 32 ? 0 : 64;
    const unsigned data = 1 + table + (root_entries * 32 + bps - 1) / bps;
    const unsigned total = data + clusters * spc;
    const unsigned block = bps * spc;
    disk.length = (uint64_t)total * bps;
    disk.root_at = (1 + table) * bps;
    disk.first = bps == 4096 && bits != 12 ? 3712 / (bits / 8) : 12;
    disk.file_at = (uint64_t)data * bps + (uint64_t)(disk.first - 2) * block;
    disk.bytes = block + 17;
    for (unsigned i = 0; i < disk.bytes; ++i) disk.data[i] = (uint8_t)(i * 13 + 7);

    uint8_t *m = disk.prefix;
    store16(m + 11, bps); m[13] = (uint8_t)spc; store16(m + 14, 1); m[16] = 1;
    store16(m + 17, root_entries); store32(m + 32, total);
    if (bits == 32) { store32(m + 36, table); store32(m + 44, 2); }
    else store16(m + 22, table);
    m[510] = 0x55; m[511] = 0xaa;
    if (bits == 32) for (unsigned c = 2; c <= 5; ++c) link_cluster(c, c < 5 ? c + 1 : 0x0fffffff);
    link_cluster(8, 0x0fffffff);
    link_cluster(disk.first, disk.first + 1);
    link_cluster(disk.first + 1, 0x0fffffff);

    uint8_t *root = m + disk.root_at;
    entry(root, "SUBDIR     ", 8, 0, 1);
    entry(root + 32, "FIRST   BIN", disk.first, disk.bytes, 0);
    entry(root + 64, "LAST    BIN", disk.first, 7, 0);
    for (unsigned i = 3; i < 15; ++i) root[32 * i] = 0xe5;
    uint8_t *child = m + data * bps + 6 * block;
    entry(child, ".          ", 8, 0, 1);
    entry(child + 32, "..         ", 0, 0, 1);
    entry(child + 64, "INSIDE  BIN", disk.first, disk.bytes, 0);

    static const uint8_t slots[13] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
    const unsigned parts = (len + 12) / 13;
    uint8_t *alias = root + (15 + parts) * 32;
    entry(alias, "ALIAS   TXT", disk.first, disk.bytes, 0);
    for (unsigned i = 0; i < len; ++i) {
        disk.lookup[i] = (char)('a' + i % 26);
        disk.display[i] = (char)('A' + i % 26);
    }
    if (unicode) disk.lookup[len / 2] = disk.display[len / 2] = '?';
    for (unsigned part = 1; part <= parts; ++part) {
        uint8_t *d = alias - part * 32;
        d[0] = (uint8_t)(part | (part == parts ? 0x40 : 0));
        d[11] = 0x0f;
        d[13] = 25;  /* checksum of the eleven bytes of ALIAS   TXT */
        for (unsigned j = 0; j < 13; ++j) {
            const unsigned i = 13 * (part - 1) + j;
            const unsigned c = i > len ? 0xffffu : unicode && i == len / 2 ? 0x4e2du : (uint8_t)disk.display[i];
            store16(d + slots[j], c);
        }
    }
}

static void child_entry(const char *name, uint32_t size, int dir, void *ctx)
{
    CHECK(ctx == &disk && !strcmp(name, "INSIDE.BIN") && !dir && size == disk.bytes);
    ++disk.child;
}

static void root_entry(const char *name, uint32_t size, int dir, void *ctx)
{
    const char *expected[] = {"SUBDIR", "FIRST.BIN", "LAST.BIN", disk.display};
    const uint32_t sizes[] = {0, disk.bytes, 7, disk.bytes};
    const unsigned i = disk.seen++;
    CHECK(i < 4 && ctx == &disk && !strcmp(name, expected[i]) && dir == (i == 0) && size == sizes[i]);
    if (i == 0) {
        FatFile f;
        CHECK(fat_list_dir(&disk.vol, "/subdir", child_entry, ctx) == FatOk);
        CHECK(fat_open(&disk.vol, "/subdir/inside.bin", &f) == FatOk);
        CHECK(fat_read(&disk.vol, &f, 0, disk.out, disk.bytes) == FatOk);
        CHECK(!memcmp(disk.out, disk.data, disk.bytes) && !strcmp(name, expected[i]));
    } else if (i == 1) {
        const FatFile f = {disk.first, disk.bytes, 0};
        memset(disk.out, 0, sizeof disk.out);
        CHECK(fat_read(&disk.vol, &f, 0, disk.out, disk.bytes) == FatOk);
        CHECK(!memcmp(disk.out, disk.data, disk.bytes));
    }
}

int main(void)
{
    unsigned cases = 0;
    const unsigned formats[] = {12, 16, 32}, lengths[] = {1, 12, 13, 14, 26, 127, 254, 255};
    for (unsigned i = 0; i < 3; ++i)
    for (unsigned bps = 512; bps <= 4096; bps *= 2)
    for (unsigned spc = 1; spc <= 2; ++spc)
    for (unsigned j = 0; j < sizeof lengths / sizeof lengths[0]; ++j)
    for (int wide = 0; wide <= 1; ++wide) {
        make_disk(formats[i], bps, spc, lengths[j], wide);
        FatVolume *v = &disk.vol;
        FatFile f;
        CHECK(fat_mount(v, disk.length, memory_read, &disk) == FatOk);
        fail_next = 1;
        CHECK(fat_open(v, "///", &f) == FatOk && f.directory && fail_next);
        CHECK(fat_open(v, "first.bin", &f) == FatReadError && !fail_next && !live);
        fail_next = 1;
        CHECK(fat_list_dir(v, "subdir", child_entry, &disk) == FatReadError && !fail_next && !disk.child);
        const unsigned start = allocated;
        disk.interleave = 1;
        CHECK(fat_open(v, "last.bin", &f) == FatOk && f.size == 7 && !disk.interleave);
        CHECK(allocated == start + 2 && !live);
        CHECK(fat_list_dir(v, "/", root_entry, &disk) == FatOk);
        CHECK(disk.seen == 4 && disk.child == 1);
        CHECK(fat_open(v, disk.lookup, &f) == (wide ? FatNotFound : FatOk));
        CHECK(fat_open(v, "alias.txt", &f) == FatOk && f.first_cluster == disk.first && f.size == disk.bytes);
        CHECK(fat_read(v, &f, 0, disk.out, disk.bytes) == FatOk && !memcmp(disk.out, disk.data, disk.bytes));
        disk.fail = 1;
        CHECK(fat_open(v, "first.bin", &f) == FatReadError);
        CHECK(fat_list_dir(v, "/", root_entry, &disk) == FatReadError);
        disk.fail = 0;
        memset(disk.out, 0, sizeof disk.out);
        CHECK(fat_read(v, &f, 0, disk.out, disk.bytes) == FatOk && !memcmp(disk.out, disk.data, disk.bytes));
        v->cached_sector = UINT64_MAX;
        disk.fail = 2;
        CHECK(fat_read(v, &f, 0, disk.out, disk.bytes) == FatReadError && v->cached_sector == UINT64_MAX);
        disk.fail = 0;
        CHECK(fat_read(v, &f, 0, disk.out, disk.bytes) == FatOk && !memcmp(disk.out, disk.data, disk.bytes));
        CHECK(fat_open(v, "/first.bin/subdir", &f) == FatNotDirectory);
        CHECK(fat_open(v, "absent.bin", &f) == FatNotFound);
        CHECK(!live && peak == 2 && allocated == released);
        ++cases;
    }
    printf("PASS: fat_volume_host_test (%u FAT12/16/32 memory volumes)\n", cases);
    return 0;
}
