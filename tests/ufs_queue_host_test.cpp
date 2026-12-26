// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C Mac host ASan+UBSan unit test for shared production Opd2515UfsQueue.h.

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <vector>

#include "../board/opd2515/package/Opd2515RamLatch.h"
#include "../board/opd2515/package/Opd2515UfsQueue.h"

namespace {

void putBe32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

void buildRead16(uint8_t u[32], uint8_t lun, uint8_t slot, uint64_t lba, uint32_t blocks) {
    memset(u, 0, 32);
    u[0] = 0x01;
    u[1] = 0x40;
    u[2] = lun;
    u[3] = slot;
    putBe32(u + 12, blocks * OPD_UFS_BLOCK_SIZE);
    u[16] = 0x88; // READ(16)
    putBe32(u + 18, (uint32_t)(lba >> 32));
    putBe32(u + 22, (uint32_t)lba);
    putBe32(u + 26, blocks);
}

void buildWrite16(uint8_t u[32], uint8_t lun, uint8_t slot, uint64_t lba, uint32_t blocks, bool fua) {
    memset(u, 0, 32);
    u[0] = 0x01;
    u[1] = 0x20;
    u[2] = lun;
    u[3] = slot;
    putBe32(u + 12, blocks * OPD_UFS_BLOCK_SIZE);
    u[16] = 0x8a; // WRITE(16)
    u[17] = fua ? 0x08u : 0x00u;
    putBe32(u + 18, (uint32_t)(lba >> 32));
    putBe32(u + 22, (uint32_t)lba);
    putBe32(u + 26, blocks);
}

void testWhitelistSecurity() {
    OpdUfsPolicy pol = {};
    pol.data_win_set = true;
    pol.data_win_rw = true;
    pol.max_write_blocks = OPD_UFS_SLOT_BLOCKS;
    pol.data_win_first = 50000000ULL;
    pol.data_win_last  = 120000000ULL;

    uint8_t u[32] = {};
    // 0. UFSHCI UTRD DW0 bit 24 (I=1 / UTP_REQ_DESC_INT_CMD) MUST be set so IS.UTRCS fires
    assert((opd_ufs_utrd_dw0(true, false)  & (1u << 24)) != 0u);
    assert((opd_ufs_utrd_dw0(false, true)  & (1u << 24)) != 0u);
    assert((opd_ufs_utrd_dw0(false, false) & (1u << 24)) != 0u);

    // 1. READ(16) allowed on slots 0..31 and LUNs 0..5
    for (uint32_t s = 0; s < 32; ++s) {
        buildRead16(u, (uint8_t)(s % 6), (uint8_t)s, 1000 + s, 8);
        assert(opd_ufs_permitted(u, opd_ufs_utrd_dw0(true, false), s, &pol));
        // Wrong task tag MUST be rejected
        assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(true, false), (s + 1) & 31u, &pol));
    }

    // 2. WRITE(16) allowed strictly inside [data_win_first, data_win_last) on LUN 0
    buildWrite16(u, 0, 7, 50000000ULL, 16, false);
    assert(opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 7, &pol));
    buildWrite16(u, 0, 15, 119999999ULL, 1, true);
    assert(opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 15, &pol));

    // 3. Out-of-bounds WRITE(16) MUST be rejected
    buildWrite16(u, 0, 3, 49999999ULL, 1, false);
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 3, &pol));
    buildWrite16(u, 0, 3, 119999999ULL, 2, false);
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 3, &pol));
    // Non-zero LUN write MUST be rejected
    buildWrite16(u, 4, 3, 50000000ULL, 1, false);
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 3, &pol));
    // Oversized write (> OPD_UFS_SLOT_BLOCKS) MUST be rejected
    buildWrite16(u, 0, 3, 50000000ULL, OPD_UFS_SLOT_BLOCKS + 1, false);
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 3, &pol));
    // Disallowed CDB flags (anything besides FUA 0x08) MUST be rejected
    buildWrite16(u, 0, 3, 50000000ULL, 1, false);
    u[17] = 0x10;
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 3, &pol));

    // 4. Forbidden SCSI opcodes: WRITE(10), UNMAP, FORMAT, MODE SELECT
    const uint8_t badOps[] = { 0x2a, 0x42, 0x04, 0x15, 0x55, 0x8f };
    for (uint8_t op : badOps) {
        buildRead16(u, 0, 2, 50000000ULL, 1);
        u[16] = op;
        assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 2, &pol));
        assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(true, false), 2, &pol));
        assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, false), 2, &pol));
    }

    // 5. RO mode rejects WRITE(16) and SYNC(10)
    OpdUfsPolicy roPol = pol;
    roPol.data_win_rw = false;
    buildWrite16(u, 0, 0, 50000000ULL, 1, false);
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 0, &roPol));
    memset(u, 0, 32);
    u[0] = 0x01; u[3] = 1; u[16] = 0x35; // SYNC(10)
    assert(opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, false), 1, &pol));
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, false), 1, &roPol));

    // 6. NOP OUT slot 0 only, SSU waking only
    memset(u, 0, 32);
    assert(opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, false), 0, &roPol));
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, false), 1, &roPol));
}

void buildValidFat32Bpb(uint8_t blk0[512], uint16_t bytsPerSec) {
    memset(blk0, 0, 512);
    blk0[0] = 0xeb; blk0[1] = 0x58; blk0[2] = 0x90;
    blk0[11] = (uint8_t)(bytsPerSec & 0xffu);
    blk0[12] = (uint8_t)(bytsPerSec >> 8);
    blk0[13] = 1; // 1 sector/cluster (4K)
    blk0[14] = 32; blk0[15] = 0; // reserved sectors
    blk0[16] = 2; // 2 FATs
    // root_ent_cnt = 0, tot_sec16 = 0, fat_sz16 = 0
    uint32_t totSec = 131072; // 512 MiB @ 4K
    uint32_t fatSz = 1024;
    blk0[32] = (uint8_t)(totSec); blk0[33] = (uint8_t)(totSec >> 8);
    blk0[34] = (uint8_t)(totSec >> 16); blk0[35] = (uint8_t)(totSec >> 24);
    blk0[36] = (uint8_t)(fatSz); blk0[37] = (uint8_t)(fatSz >> 8);
    blk0[38] = (uint8_t)(fatSz >> 16); blk0[39] = (uint8_t)(fatSz >> 24);
    memcpy(blk0 + 82, "FAT32   ", 8);
    blk0[510] = 0x55; blk0[511] = 0xaa;
}

void testEspWriteWindowSecurity() {
    // 1. GPT Type GUID 0700 (Microsoft Basic Data) exact match vs EFI System Partition (EF00) reject
    const uint8_t basicDataGuid[16] = {
        0xa2, 0xa0, 0xd0, 0xeb, 0xe5, 0xb9, 0x33, 0x44,
        0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7
    };
    const uint8_t efiSystemGuid[16] = {
        0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11,
        0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b
    };
    assert(opd_ufs_is_gpt_basic_data_guid(basicDataGuid));
    assert(!opd_ufs_is_gpt_basic_data_guid(efiSystemGuid));
    assert(!opd_ufs_is_gpt_basic_data_guid(nullptr));

    // 2. FAT32 BPB validator (4096 B and 512 B sectors, fail-closed on corruption)
    uint8_t bpb[512];
    buildValidFat32Bpb(bpb, 4096);
    assert(opd_ufs_validate_fat32_bpb(bpb));
    buildValidFat32Bpb(bpb, 512);
    assert(opd_ufs_validate_fat32_bpb(bpb));
    // Bad boot signature
    bpb[511] = 0x00;
    assert(!opd_ufs_validate_fat32_bpb(bpb));
    // Bad jump opcode
    buildValidFat32Bpb(bpb, 4096);
    bpb[0] = 0x00;
    assert(!opd_ufs_validate_fat32_bpb(bpb));
    // Unsupported sector size (1024)
    buildValidFat32Bpb(bpb, 1024);
    assert(!opd_ufs_validate_fat32_bpb(bpb));
    // Non-power-of-two sectors/cluster
    buildValidFat32Bpb(bpb, 4096);
    bpb[13] = 3;
    assert(!opd_ufs_validate_fat32_bpb(bpb));
    // FAT16 masquerading (fat_sz16 != 0)
    buildValidFat32Bpb(bpb, 4096);
    bpb[22] = 16;
    assert(!opd_ufs_validate_fat32_bpb(bpb));
    // Wrong filesystem label (NTFS/exFAT/ext4)
    buildValidFat32Bpb(bpb, 4096);
    memcpy(bpb + 82, "EXFAT   ", 8);
    assert(!opd_ufs_validate_fat32_bpb(bpb));

    // 3. Geometry validation: 256 MiB .. 1 GiB, disjoint from GPT headers & unixnu
    const uint64_t lun0Blocks = 125000000ULL; // ~476 GiB
    const uint64_t unixnuFirst = 39000000ULL;
    const uint64_t unixnuLast  = 124800000ULL;
    const uint64_t espFirst    = 124800001ULL;
    const uint64_t espLast512M = espFirst + 131072ULL - 1ULL; // 512 MiB
    assert(opd_ufs_validate_esp_geometry(espFirst, espLast512M, lun0Blocks, true, unixnuFirst, unixnuLast));
    // Exact lower bound 256 MiB and upper bound 1 GiB
    assert(opd_ufs_validate_esp_geometry(1000ULL, 1000ULL + OPD_UFS_ESP_MIN_BLOCKS - 1ULL, lun0Blocks, true, unixnuFirst, unixnuLast));
    assert(opd_ufs_validate_esp_geometry(1000ULL, 1000ULL + OPD_UFS_ESP_MAX_BLOCKS - 1ULL, lun0Blocks, true, unixnuFirst, unixnuLast));
    // Too small (< 256 MiB) or too large (> 1 GiB)
    assert(!opd_ufs_validate_esp_geometry(1000ULL, 1000ULL + OPD_UFS_ESP_MIN_BLOCKS - 2ULL, lun0Blocks, true, unixnuFirst, unixnuLast));
    assert(!opd_ufs_validate_esp_geometry(1000ULL, 1000ULL + OPD_UFS_ESP_MAX_BLOCKS, lun0Blocks, true, unixnuFirst, unixnuLast));
    // Overlaps primary GPT (first < 34) or backup GPT (last > lun0 - 35)
    assert(!opd_ufs_validate_esp_geometry(33ULL, 33ULL + OPD_UFS_ESP_MIN_BLOCKS - 1ULL, lun0Blocks, false, 0, 0));
    assert(!opd_ufs_validate_esp_geometry(lun0Blocks - OPD_UFS_ESP_MIN_BLOCKS, lun0Blocks - 1ULL, lun0Blocks, false, 0, 0));
    // Overlaps unixnu by even 1 block
    assert(!opd_ufs_validate_esp_geometry(unixnuLast, unixnuLast + OPD_UFS_ESP_MIN_BLOCKS - 1ULL, lun0Blocks, true, unixnuFirst, unixnuLast));

    // 4. Policy enforcement: independent ESP window, default RO, lease-gated RW, zero cross-window leak
    OpdUfsPolicy pol = {};
    pol.data_win_set   = true;
    pol.data_win_rw    = false; // Data RO
    pol.data_win_first = 50000000ULL;
    pol.data_win_last  = 120000000ULL;
    pol.esp_win_set    = true;
    pol.esp_win_rw     = false; // ESP default RO (fail-closed)
    pol.esp_win_first  = espFirst;
    pol.esp_win_last   = espLast512M + 1ULL;
    pol.max_write_blocks = OPD_UFS_SLOT_BLOCKS;

    uint8_t u[32] = {};
    // Default RO: WRITE(16) and SYNC(10) to ESP MUST be refused
    buildWrite16(u, 0, 2, espFirst, 1, false);
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 2, &pol));
    memset(u, 0, 32);
    u[0] = 0x01; u[3] = 2; u[16] = 0x35; // SYNC(10)
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, false), 2, &pol));

    // Open ESP RW lease (Data remains RO): writes inside ESP allowed, Data & out-of-bounds refused
    pol.esp_win_rw = true;
    buildWrite16(u, 0, 4, espFirst, 64, false);
    assert(opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 4, &pol));
    buildWrite16(u, 0, 5, espLast512M, 1, true);
    assert(opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 5, &pol));
    // SYNC(10) allowed while ESP lease is open
    memset(u, 0, 32);
    u[0] = 0x01; u[3] = 6; u[16] = 0x35;
    assert(opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, false), 6, &pol));

    // 1 block before ESP, 1 block past ESP, spanning past end, LBA 0/1 (GPT), Data window, non-LUN0 -> ALL REFUSED
    buildWrite16(u, 0, 4, espFirst - 1ULL, 1, false);
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 4, &pol));
    buildWrite16(u, 0, 4, espFirst - 1ULL, 2, false);
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 4, &pol));
    buildWrite16(u, 0, 4, espLast512M, 2, false);
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 4, &pol));
    buildWrite16(u, 0, 4, 0ULL, 1, false); // protective MBR
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 4, &pol));
    buildWrite16(u, 0, 4, 1ULL, 1, false); // GPT header
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 4, &pol));
    buildWrite16(u, 0, 4, 50000000ULL, 1, false); // Data window is RO
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 4, &pol));
    buildWrite16(u, 4, 4, espFirst, 1, false); // LUN4 (efisp/boot_a) MUST be refused
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 4, &pol));

    // Even if Data window and ESP window were artificially adjacent & both RW, cross-window write MUST be refused
    OpdUfsPolicy adj = pol;
    adj.data_win_rw = true;
    adj.data_win_last = espFirst;
    buildWrite16(u, 0, 4, espFirst - 1ULL, 2, false);
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 4, &adj));

    // Close ESP lease -> immediately fail-closed again
    pol.esp_win_rw = false;
    buildWrite16(u, 0, 4, espFirst, 1, false);
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 4, &pol));
}

void testMultiSlotQueueAndOutOfOrderReap() {
    OpdUfsQueueState q = {};
    opd_ufs_q_init(&q, 32);
    assert(q.max_slots == 32);

    // Fill all 32 slots concurrently
    uint32_t slots[32] = {};
    for (uint32_t i = 0; i < 32; ++i) {
        assert(opd_ufs_q_alloc_slot(&q, &slots[i]));
        assert(slots[i] == i);
        assert(opd_ufs_q_mark_inflight(&q, slots[i]));
    }
    assert(q.peak_inflight == 32);
    uint32_t extra = 99;
    assert(!opd_ufs_q_alloc_slot(&q, &extra));

    // Out-of-order hardware completion: slots 3, 17, 31 clear first
    uint32_t hwDbr = 0xffffffffu ^ ((1u << 3) | (1u << 17) | (1u << 31));
    uint32_t done = opd_ufs_q_reap_hw_dbr(&q, hwDbr, true);
    assert(done == ((1u << 3) | (1u << 17) | (1u << 31)));
    assert(opd_ufs_q_is_done(&q, 3));
    assert(opd_ufs_q_is_done(&q, 17));
    assert(opd_ufs_q_is_done(&q, 31));
    assert(!opd_ufs_q_is_done(&q, 0));
    assert(q.cur_inflight == 29);
    assert(q.total_irq_reaps == 3);

    // Free slot 17 and reallocate immediately
    opd_ufs_q_free_slot(&q, 17);
    uint32_t reused = 99;
    assert(opd_ufs_q_alloc_slot(&q, &reused));
    assert(reused == 17);
    assert(opd_ufs_q_mark_inflight(&q, reused));

    // Simulate timeout on slot 5 -> quarantined in err_mask (never reallocated!)
    opd_ufs_q_mark_timeout(&q, 5);
    opd_ufs_q_free_slot(&q, 5);
    assert((q.err_mask & (1u << 5)) != 0u);
    assert(!opd_ufs_q_alloc_slot(&q, &extra));

    // Drain remaining via poll reap
    uint32_t rem = opd_ufs_q_reap_hw_dbr(&q, 0u, false);
    assert(rem != 0u);
    assert(q.cur_inflight == 0u);
    assert(q.total_timeouts == 1u);
}

void testQd1FallbackAndDescriptors() {
    OpdUfsQueueState q = {};
    opd_ufs_q_init(&q, 1);
    uint32_t s = 99;
    assert(opd_ufs_q_alloc_slot(&q, &s) && s == 0);
    assert(!opd_ufs_q_alloc_slot(&q, &s));
    assert(opd_ufs_q_mark_inflight(&q, 0));
    assert(opd_ufs_q_reap_hw_dbr(&q, 0u, false) == 1u);
    assert(opd_ufs_q_is_done(&q, 0));
    opd_ufs_q_free_slot(&q, 0);
    assert(opd_ufs_q_alloc_slot(&q, &s) && s == 0);

    assert(opd_ufs_utrd_dw0(true, false) == ((1u << 28) | (2u << 25) | (1u << 24)));
    assert(opd_ufs_utrd_dw0(false, true) == ((1u << 28) | (1u << 25) | (1u << 24)));
    assert(opd_ufs_utrd_dw6() == (((512u / 4u) << 16) | (512u / 4u)));
    assert(opd_ufs_utrd_dw7(64u) == (((1024u / 4u) << 16) | 64u));
}

OpdUfsResult answer(uint8_t ocs, uint8_t response, uint8_t scsi, uint8_t trans = OPD_UFS_UPIU_RESPONSE) {
    uint8_t resp[64] = {};
    resp[0] = trans;
    resp[6] = response;
    resp[7] = scsi;
    OpdUfsResult r = {};
    r.us = 77u;
    opd_ufs_classify(ocs, resp, &r);
    assert(r.us == 77u);
    return r;
}

void testAnswersAndRetry() {
    assert(answer(0, 0, 0).end == OPD_UFS_END_OK);
    assert(answer(5, 0, 8).end == OPD_UFS_END_OCS && answer(5, 0, 8).scsi == 0); // the UPIU is not valid then
    assert(answer(0, 1, 0).end == OPD_UFS_END_STATUS);
    // Nothing from the device: the cleared response area, or another kind of UPIU
    assert(answer(0, 0, 0, 0).end == OPD_UFS_END_STATUS && answer(0, 0, 0, 0x20).end == OPD_UFS_END_STATUS);

    // CHECK CONDITION with fixed-format sense: UNIT ATTENTION, power on or reset
    uint8_t resp[64] = {};
    resp[0] = OPD_UFS_UPIU_RESPONSE;
    resp[7] = OPD_UFS_SCSI_CHECK;
    resp[33] = 18;
    resp[34] = 0x70;
    resp[36] = 0x06;
    resp[46] = 0x29;
    resp[47] = 0x01;
    OpdUfsResult ua = {};
    opd_ufs_classify(0, resp, &ua);
    assert(ua.end == OPD_UFS_END_STATUS && ua.sense_key == 6 && ua.asc == 0x29 && ua.ascq == 1);
    resp[33] = 0; // no sense data
    opd_ufs_classify(0, resp, &ua);
    assert(ua.end == OPD_UFS_END_STATUS && ua.sense_key == 0 && ua.asc == 0);

    // Only BUSY and TASK SET FULL are sent again: 5 times, 10..200 ms, growing
    const uint8_t again[] = {OPD_UFS_SCSI_BUSY, OPD_UFS_SCSI_TSF};
    for (uint8_t scsi : again) {
        const OpdUfsResult busy = answer(0, 0, scsi);
        uint32_t used = 0, last = 0, n = 0;
        while (uint32_t ms = opd_ufs_retry_next(&used, &busy, false)) {
            assert(ms >= 10 && ms <= 200 && ms > last);
            last = ms;
            n++;
        }
        assert(n == 5 && used == OPD_UFS_RETRY_MAX && last == 200);
    }
    for (unsigned scsi = 0; scsi < 256; ++scsi) {
        const OpdUfsResult r = answer(0, 0, (uint8_t)scsi);
        assert(opd_ufs_is_busy(&r) == (scsi == 0x08 || scsi == 0x28));
    }
    uint32_t used = 0;
    OpdUfsResult r = answer(5, 0, 8);
    assert(opd_ufs_retry_next(&used, &r, false) == 0);
    r = answer(0, 1, 8); // target failure
    assert(opd_ufs_retry_next(&used, &r, false) == 0);
    r = answer(0, 0, 8, 0x3f); // not a Response UPIU
    assert(opd_ufs_retry_next(&used, &r, false) == 0);
    r = answer(0, 0, 8);
    r.end = OPD_UFS_END_TIMEOUT; // a timed-out command may still run
    assert(opd_ufs_retry_next(&used, &r, false) == 0 && used == 0);
}

void testInjectedBusyCannotFail() {
    static_assert(OPD_UFS_INJECT_MAX < OPD_UFS_RETRY_MAX, "a test must stay below the retry limit");
    OpdUfsIoStats st = {};
    OpdUfsResult r = {};
    assert(!opd_ufs_inject_take(&st, &r)); // off by default
    assert(!opd_ufs_inject_set(&st, 3) && !opd_ufs_inject_set(&st, 0xffffffffu) && st.inject_pending == 0);
    assert(opd_ufs_inject_set(&st, 2));

    // Two test answers, then a device that is really busy 5 times: the command still succeeds.
    uint32_t used = 0, sent = 0, tries = 0;
    for (;;) {
        const bool injected = opd_ufs_inject_take(&st, &r);
        if (!injected) r = answer(0, 0, ++sent <= 5 ? 8 : 0);
        tries++;
        if (r.end == OPD_UFS_END_OK) break;
        assert(opd_ufs_retry_next(&used, &r, injected) != 0);
    }
    assert(sent == 6 && tries == 8 && used == 5);
    assert(st.inject_pending == 0 && st.injected == 2 && !opd_ufs_inject_take(&st, &r)); // back to off
    assert(opd_ufs_inject_set(&st, 1) && opd_ufs_inject_set(&st, 0) && !opd_ufs_inject_take(&st, &r));
}

OpdUfsResult sense(uint8_t code, uint8_t key) {
    uint8_t resp[64] = {};
    resp[0] = OPD_UFS_UPIU_RESPONSE;
    resp[7] = OPD_UFS_SCSI_CHECK;
    resp[33] = 18;
    resp[34] = code;
    resp[36] = key;
    OpdUfsResult r = {};
    opd_ufs_classify(0, resp, &r);
    return r;
}

void testLostCachedWrites() {
    const uint8_t kRead = 0x88, kWrite = 0x8a;
    const OpdUfsResult ua = sense(0x70, 6), late = sense(0x71, 3), medium = sense(0x70, 3), busy = answer(0, 0, 8);
    assert(late.deferred == 1 && medium.deferred == 0);
    for (uint8_t op : {kRead, kWrite, (uint8_t)OPD_UFS_SCSI_SYNC10}) {
        assert(opd_ufs_loses_cache(0, op, &ua) && opd_ufs_loses_cache(0, op, &late));
        assert(!opd_ufs_loses_cache(4, op, &ua)); // another LUN
        const OpdUfsResult ok = answer(0, 0, 0);
        assert(!opd_ufs_loses_cache(0, op, &ok) && !opd_ufs_loses_cache(0, op, &busy));
        assert(opd_ufs_loses_cache(0, op, &medium) == (op == OPD_UFS_SCSI_SYNC10));
    }
    OpdUfsResult r = answer(5, 0, 0);
    assert(opd_ufs_loses_cache(0, OPD_UFS_SCSI_SYNC10, &r) && !opd_ufs_loses_cache(0, kRead, &r));
    r.end = OPD_UFS_END_TIMEOUT;
    assert(opd_ufs_loses_cache(0, OPD_UFS_SCSI_SYNC10, &r) && !opd_ufs_loses_cache(0, kRead, &r));
    r.end = OPD_UFS_END_REFUSED; // never sent
    assert(!opd_ufs_loses_cache(0, OPD_UFS_SCSI_SYNC10, &r));

    // A read that the device answered before the SYNC keeps its slot until its answer was looked at.
    OpdUfsQueueState q = {};
    opd_ufs_q_init(&q, 4);
    uint32_t a = 0, b = 0, c = 0;
    assert(opd_ufs_q_alloc_slot(&q, &a) && opd_ufs_q_alloc_slot(&q, &b) && opd_ufs_q_alloc_slot(&q, &c));
    assert(opd_ufs_q_mark_inflight(&q, a) && opd_ufs_q_mark_inflight(&q, b)); // c is not sent yet
    assert(opd_ufs_q_answered(&q, 3u) == 0u && opd_ufs_q_answered(&q, 2u) == 1u);
    (void)opd_ufs_q_reap_hw_dbr(&q, 2u, true);
    assert(opd_ufs_q_answered(&q, 2u) == 1u);
    opd_ufs_q_free_slot(&q, a);
    assert(opd_ufs_q_answered(&q, 2u) == 0u);
}

void testStallsAndTimeouts() {
    static_assert(OPD_UFS_READ_TIMEOUT_US >= OPD_UFS_WRITE_TIMEOUT_US, "a write reads the old page first");
    static_assert(OPD_UFS_SYNC_TIMEOUT_US >= OPD_UFS_WRITE_TIMEOUT_US, "a SYNC writes out the cache");
    OpdUfsQueueState q = {};
    opd_ufs_q_init(&q, 32);
    // Eight commands caught by one stall count once.
    for (uint32_t s = 0; s < 8; ++s) {
        opd_ufs_q_mark_timeout(&q, s);
        assert(!opd_ufs_q_count_stall(&q, 1000u + s, 31000u + s));
    }
    assert(q.total_stalls == 1 && q.total_timeouts == 8);
    // Commands sent after that time out in new stalls; the fourth one ends it.
    for (uint32_t n = 2; n <= OPD_UFS_DEAD_STALLS; ++n) {
        opd_ufs_q_mark_timeout(&q, 6u + n);
        assert(opd_ufs_q_count_stall(&q, 40000u * n, 40000u * n + 30000u) == (n == OPD_UFS_DEAD_STALLS));
    }
    // One stall that takes every slot ends it too.
    opd_ufs_q_init(&q, 2);
    assert(q.total_stalls == 0 && q.last_stall_us == 0);
    opd_ufs_q_mark_timeout(&q, 0);
    assert(!opd_ufs_q_count_stall(&q, 1, 100));
    opd_ufs_q_mark_timeout(&q, 1);
    assert(opd_ufs_q_count_stall(&q, 2, 101));
}

void testFailureRecordsSurviveOtherFailures() {
    static OpdUfsFailRing rings[OPD_UFS_RINGS];
    int me = 0, other = 0;
    OpdUfsFailure f = {}, got = {};
    assert(!opd_ufs_fail_find(rings, nullptr, 0, &got) && !opd_ufs_fail_find(rings, &me, 0, &got));
    uint64_t now = 100;
    auto add = [&](const void *owner, uint8_t op, uint32_t tries, uint64_t lba) {
        f.owner = owner;
        f.op = op;
        f.tries = tries;
        f.lba = lba;
        f.when = ++now;
        opd_ufs_fail_add(rings, &f);
    };
    add(&me, OPD_UFS_OP_WRITE, 1, 77);
    for (int i = 0; i < 200; ++i) add(&other, OPD_UFS_OP_READ, i & 1, 5);
    assert(opd_ufs_fail_find(rings, &me, 101, &got) && got.lba == 77 && got.op == OPD_UFS_OP_WRITE);
    assert(!opd_ufs_fail_find(rings, &me, 102, &got)); // older than the request
    // The old page of a partial write, then reads refused after the controller was given up
    add(&me, OPD_UFS_OP_READ, 1, 78);
    for (int i = 0; i < 200; ++i) add(&other, OPD_UFS_OP_READ, 0, 6);
    assert(opd_ufs_fail_find(rings, &me, 101, &got) && got.lba == 78);
    assert(opd_ufs_fail_find(rings, nullptr, 0, &got) && got.lba == 78); // what the device failed, not what followed
    add(&me, OPD_UFS_OP_SYNC, 0, 79);
    assert(opd_ufs_fail_find(rings, &me, 101, &got) && got.lba == 79);
}

void testSlotOutOfServiceEndsTheWait() {
    OpdUfsQueueState q = {};
    opd_ufs_q_init(&q, 2);
    uint32_t s = 99;
    assert(opd_ufs_q_alloc_slot(&q, &s) && s == 0);
    assert(opd_ufs_q_can_alloc(&q, true)); // in use: worth waiting for
    assert(opd_ufs_q_mark_inflight(&q, 0));
    opd_ufs_q_mark_timeout(&q, 0);
    opd_ufs_q_free_slot(&q, 0);
    assert(!opd_ufs_q_can_alloc(&q, true) && opd_ufs_q_can_alloc(&q, false));
    assert(opd_ufs_q_alloc_slot(&q, &s) && s == 1);
    assert(opd_ufs_q_can_alloc(&q, false));
    opd_ufs_q_mark_timeout(&q, 1);
    opd_ufs_q_free_slot(&q, 1);
    assert(!opd_ufs_q_can_alloc(&q, false));
}

void testStatisticsAndLogLimit() {
    OpdUfsIoStats st = {};
    opd_ufs_stat_time(&st, OPD_UFS_OP_WRITE, 1000000u); // exactly 1 s is not over 1 s
    opd_ufs_stat_time(&st, OPD_UFS_OP_WRITE, 2500000u);
    opd_ufs_stat_time(&st, OPD_UFS_OP_WRITE, 10u);
    opd_ufs_stat_time(&st, OPD_UFS_OP_SYNC, 6000000u);
    opd_ufs_stat_time(&st, OPD_UFS_OP_READ, 9000000u);
    assert(st.write_max_us == 2500000u && st.write_slow == 1 && st.sync_max_us == 6000000u && st.sync_slow == 1);

    OpdUfsLogLimit l = {};
    uint32_t dropped = 99;
    for (uint32_t i = 0; i < OPD_UFS_LOG_BURST; ++i) assert(opd_ufs_log_allow(&l, 1000 + i, &dropped) && dropped == 0);
    for (uint32_t i = 0; i < 50; ++i) assert(!opd_ufs_log_allow(&l, 2000 + i, &dropped));
    assert(opd_ufs_log_allow(&l, 2000 + OPD_UFS_LOG_GAP_US, &dropped) && dropped == 50);
    assert(!opd_ufs_log_allow(&l, 2001 + OPD_UFS_LOG_GAP_US, &dropped));
}

void testWriteLatch() {
    bool latched = false;
    assert(opd2515_write_latch(&latched) && latched);
    assert(!opd2515_write_latch(&latched) && !opd2515_write_latch(&latched) && latched);

    Opd2515StoreFault f;
    assert(f.note(true, Opd2515StoreFault::kRead, 1, 1) && f.op == Opd2515StoreFault::kNone);
    assert(!f.note(false, Opd2515StoreFault::kRead, 42, 1));
    assert(!f.note(false, Opd2515StoreFault::kWrite, 43, 2)); // the first failure stays
    assert(f.block == 42 && f.count == 1 && strcmp(f.entry(false), "rmw-read") == 0 && strcmp(f.entry(true), "flush") == 0);
    Opd2515StoreFault w;
    assert(!w.note(false, Opd2515StoreFault::kWrite, 7, 64) && strcmp(w.entry(false), "write") == 0);
}

// Write booster, Linux include/ufs/ufs.h: flags 0x0e enable, 0x0f flush, 0x10 flush during hibernate; attributes 0x1c..0x1f describe the buffer.
// Query opcodes there: 3 read attribute, 4 write attribute, 5 read flag, 6 set, 7 clear, 8 toggle; function 0x01 reads, 0x81 writes.
void testWriteBoosterQueries() {
    const OpdUfsPolicy pol = {};
    const uint32_t dw0 = opd_ufs_utrd_dw0(false, false);
    for (uint32_t fn = 0; fn < 256u; ++fn) for (uint32_t op = 0; op < 16u; ++op) for (uint32_t idn = 0; idn < 256u; ++idn) {
        uint8_t u[32] = {};
        u[0] = 0x16; u[3] = 3; u[5] = static_cast<uint8_t>(fn); u[12] = static_cast<uint8_t>(op); u[13] = static_cast<uint8_t>(idn);
        const bool flag = idn == 0x0eu || idn == 0x0fu || idn == 0x10u;
        const bool want = (fn == 0x01u && op == 3u && (idn == 0x02u || (idn >= 0x1cu && idn <= 0x1fu))) || (fn == 0x01u && op == 5u && flag) ||
                          (fn == 0x81u && (op == 6u || op == 7u) && flag);
        assert(opd_ufs_permitted(u, dw0, 3u, &pol) == want);
        u[14] = 1;                                                              // another index of the same flag
        assert(!opd_ufs_permitted(u, dw0, 3u, &pol));
        u[14] = 0; u[3] = 4;                                                    // another slot
        assert(!opd_ufs_permitted(u, dw0, 3u, &pol));
    }
}

void testResetWhitelist() {
    const uint32_t dw0 = opd_ufs_utrd_dw0(false, false);
    uint8_t u[32] = {};
    assert(opd_ufs_reset_permitted(u, dw0) && !opd_ufs_reset_permitted(u, opd_ufs_utrd_dw0(true, false)));
    u[31] = 1;
    assert(!opd_ufs_reset_permitted(u, dw0));

    const auto query = [&](uint8_t fn, uint8_t op, uint8_t idn) {
        uint8_t q[32] = {0x16};
        q[5] = fn; q[12] = op; q[13] = idn;
        return opd_ufs_reset_permitted(q, dw0);
    };
    assert(query(0x81, 0x06, 1) && query(0x01, 0x05, 1) && query(0x01, 0x03, 2));
    assert(!query(0x81, 0x04, 1) && !query(0x81, 0x06, 3) && !query(0x81, 0x08, 1) && !query(0x01, 0x05, 6) && !query(0x01, 0x01, 0));
    // The reset sets the write booster's flags again, and does nothing else with them.
    assert(query(0x81, 0x06, 0x0e) && query(0x81, 0x06, 0x0f) && query(0x81, 0x06, 0x10));
    assert(!query(0x81, 0x06, 0x0d) && !query(0x81, 0x06, 0x11) && !query(0x81, 0x07, 0x0e) && !query(0x01, 0x05, 0x0e));

    for (unsigned op = 0; op < 256; ++op) {
        for (unsigned lun = 0; lun < 256; ++lun) {
            uint8_t s[32] = {0x01, 0, uint8_t(lun)};
            s[16] = uint8_t(op);
            assert(opd_ufs_reset_permitted(s, dw0) == (op == 0 && lun <= 5));
        }
    }
    uint8_t ssu[32] = {0x01, 0, OPD_UFS_WLUN_DEVICE};
    ssu[16] = 0x1b;
    assert(!opd_ufs_reset_permitted(ssu, dw0));     // no power condition: that would be a stop
    ssu[20] = 0x10;
    assert(opd_ufs_reset_permitted(ssu, dw0));
    ssu[20] = 0x20;
    assert(!opd_ufs_reset_permitted(ssu, dw0));     // sleep
    ssu[20] = 0x10; ssu[1] = 0x20;
    assert(!opd_ufs_reset_permitted(ssu, dw0));     // data out
}

void testResetTakesTheCommandsAway() {
    OpdUfsQueueState q = {};
    opd_ufs_q_init(&q, 4);
    uint32_t s[3];
    for (uint32_t &x : s) assert(opd_ufs_q_alloc_slot(&q, &x));
    opd_ufs_q_mark_inflight(&q, 0);
    opd_ufs_q_mark_inflight(&q, 1);
    assert(opd_ufs_q_reap_hw_dbr(&q, 1u << 1, false) == 1u);    // the device had answered slot 0
    q.resetting = true;
    assert(opd_ufs_q_reap_hw_dbr(&q, 0, false) == 0);           // an empty doorbell says nothing now
    const uint32_t gen = q.reset_gen;
    assert(opd_ufs_q_reset_end(&q, true, true) == 1u << 1 && !q.resetting && q.reset_gen != gen);
    assert(opd_ufs_q_is_done(&q, 0) && opd_ufs_q_lost(&q, 0) == OPD_UFS_END_OK);
    assert(opd_ufs_q_is_done(&q, 1) && opd_ufs_q_lost(&q, 1) == OPD_UFS_END_RESET);
    assert(!opd_ufs_q_is_done(&q, 2) && opd_ufs_q_lost(&q, 2) == OPD_UFS_END_OK); // allocated, not sent yet
    opd_ufs_q_free_slot(&q, 1);
    assert(opd_ufs_q_lost(&q, 1) == OPD_UFS_END_OK);
    // A reset without success leaves the timed-out slot out of service.
    opd_ufs_q_mark_inflight(&q, 2);
    opd_ufs_q_mark_timeout(&q, 0);
    opd_ufs_q_free_slot(&q, 0);
    q.resetting = true;
    assert(opd_ufs_q_reset_end(&q, false, false) == 1u << 2 && opd_ufs_q_lost(&q, 2) == OPD_UFS_END_RESET_OPEN && q.err_mask == 1u);
}

void testResendAfterReset() {
    OpdUfsResult gone = {}, open = {}, other = {};
    gone.end = OPD_UFS_END_RESET;
    open.end = OPD_UFS_END_RESET_OPEN;
    other.end = OPD_UFS_END_TIMEOUT;
    for (uint8_t op : {OPD_UFS_OP_READ, OPD_UFS_OP_WRITE, OPD_UFS_OP_SYNC}) {
        uint32_t used = 0;
        assert(!opd_ufs_resend(&used, op, &other) && used == 0);
        assert(opd_ufs_resend(&used, op, &open) == (op != OPD_UFS_OP_WRITE));
        used = 0;
        for (uint32_t i = 0; i < OPD_UFS_RESEND_MAX; ++i) assert(opd_ufs_resend(&used, op, &gone));
        assert(!opd_ufs_resend(&used, op, &gone));
        assert(!opd_ufs_is_busy(&gone) && !opd_ufs_is_busy(&open));
    }
    assert(strcmp(opd_ufs_end_name(OPD_UFS_END_RESET), "reset") == 0 && strcmp(opd_ufs_end_name(OPD_UFS_END_RESET_OPEN), "reset-open") == 0);
}

void testPieces() {
    static uint8_t mem[65 * 4096];
    OpdUfsRun r[3] = {{100, 64, mem}, {500, 65, mem}, {900, 1, mem}};
    assert(opd_ufs_pieces(r, 3, 100, 901) == 4 && opd_ufs_pieces(r, 3, 100, 900) == 0 && opd_ufs_pieces(r, 3, 101, 901) == 0);
    assert(opd_ufs_pieces(r, 0, 0, 901) == 0 && opd_ufs_pieces(r, OPD_UFS_RUNS_MAX + 1, 0, 901) == 0 && opd_ufs_pieces(nullptr, 1, 0, 901) == 0);
    const uint64_t lba[4] = {100, 500, 564, 900};
    const uint32_t blocks[4] = {64, 64, 1, 1};
    for (uint32_t i = 0; i < 4; ++i) assert(opd_ufs_piece(r, i).lba == lba[i] && opd_ufs_piece(r, i).blocks == blocks[i]);
    assert(opd_ufs_piece(r, 2).buf == mem + 64 * 4096);
    r[1].blocks = 0;
    assert(opd_ufs_pieces(r, 3, 0, 1000) == 0);
    r[1] = {~0ull - 3, 8, mem};
    assert(opd_ufs_pieces(r, 3, 0, ~0ull) == 0);
}

// Every combination of what the first commands of a request can meet, on every depth and with few or no free slots.
struct PipeModel {
    std::vector<int> sendAs, waitAs;
    int runFails = -1;
    uint32_t inFlight = 0, peak = 0, slots = 0;
    std::vector<int> state;     // 0 not sent, 1 in flight, 2 ended well, 3 to be repeated, 4 failed
    bool failed = false;

    static int send(void *ctx, uint32_t piece, bool holding, OpdUfsSent *out) {
        PipeModel &m = *static_cast<PipeModel *>(ctx);
        assert(m.state[piece] == 0 && !m.failed && holding == (m.inFlight != 0));
        const int k = m.sendAs[piece];
        if (k == OPD_UFS_PIPE_FAILED) { m.failed = true; m.state[piece] = 4; return k; }
        if (k == OPD_UFS_PIPE_ALONE) return k;
        if (holding && m.inFlight >= m.slots) return OPD_UFS_PIPE_LATER;
        out->slot = piece;
        m.state[piece] = 1;
        m.peak = std::max(m.peak, ++m.inFlight);
        return OPD_UFS_PIPE_OK;
    }
    static int wait(void *ctx, uint32_t piece, const OpdUfsSent *sent) {
        PipeModel &m = *static_cast<PipeModel *>(ctx);
        assert(m.state[piece] == 1 && sent->slot == piece);
        --m.inFlight;
        const int k = m.waitAs[piece];
        m.state[piece] = k == OPD_UFS_PIPE_OK ? 2 : k == OPD_UFS_PIPE_FAILED ? 4 : 3;
        m.failed = m.failed || k == OPD_UFS_PIPE_FAILED;
        return k;
    }
    static bool run(void *ctx, uint32_t piece, uint32_t how) {
        PipeModel &m = *static_cast<PipeModel *>(ctx);
        assert(m.inFlight == 0 && !m.failed); // it may wait for a slot, so the request must not hold any
        assert(m.state[piece] == (how == OPD_UFS_TRY_FIRST ? 0 : 3));
        if (how != OPD_UFS_TRY_FIRST) assert((how == OPD_UFS_TRY_BUSY) == (m.waitAs[piece] == OPD_UFS_PIPE_BUSY));
        if (int(piece) == m.runFails) { m.failed = true; m.state[piece] = 4; return false; }
        m.state[piece] = 2;
        return true;
    }
};

void testPipeEndsWithNothingInFlight() {
    static const OpdUfsPipeOps ops = {PipeModel::send, PipeModel::wait, PipeModel::run};
    const int kSend[] = {OPD_UFS_PIPE_OK, OPD_UFS_PIPE_ALONE, OPD_UFS_PIPE_FAILED};
    const int kWait[] = {OPD_UFS_PIPE_OK, OPD_UFS_PIPE_BUSY, OPD_UFS_PIPE_RESET, OPD_UFS_PIPE_FAILED};
    for (uint32_t pieces = 1; pieces <= 4; ++pieces) {
        uint32_t cases = 1;
        for (uint32_t i = 0; i < pieces; ++i) cases *= 6;
        for (uint32_t depth : {0u, 1u, 2u, 3u, 4u, 99u}) for (uint32_t slots : {1u, 2u, 8u}) for (int runFails = -1; runFails < int(pieces); ++runFails) {
            for (uint32_t c = 0; c < cases; ++c) {
                PipeModel m;
                m.slots = slots;
                m.runFails = runFails;
                m.state.assign(pieces, 0);
                uint32_t v = c;
                for (uint32_t i = 0; i < pieces; ++i, v /= 6) {
                    m.sendAs.push_back(v % 6 < 4 ? OPD_UFS_PIPE_OK : kSend[v % 6 - 3]);
                    m.waitAs.push_back(v % 6 < 4 ? kWait[v % 6] : OPD_UFS_PIPE_OK);
                }
                const bool ok = opd_ufs_pipe_run(&ops, &m, pieces, depth);
                assert(m.inFlight == 0 && ok == !m.failed);
                assert(m.peak <= std::min(std::max(1u, std::min(depth, OPD_UFS_PIPE_MAX)), slots));
                for (int s : m.state) assert(ok ? s == 2 : s != 1);
            }
        }
    }
}

} // namespace

int main() {
    testWhitelistSecurity();
    testEspWriteWindowSecurity();
    testMultiSlotQueueAndOutOfOrderReap();
    testQd1FallbackAndDescriptors();
    testAnswersAndRetry();
    testInjectedBusyCannotFail();
    testLostCachedWrites();
    testStallsAndTimeouts();
    testFailureRecordsSurviveOtherFailures();
    testSlotOutOfServiceEndsTheWait();
    testStatisticsAndLogLimit();
    testWriteLatch();
    testWriteBoosterQueries();
    testResetWhitelist();
    testResetTakesTheCommandsAway();
    testResendAfterReset();
    testPieces();
    testPipeEndsWithNothingInFlight();
    std::printf("PASS: ufs_queue_host_test (18/18 suites: write booster queries, per-slot whitelist, p17 ESP window/GPT0700/FAT32/lease boundaries, 32-slot OOO reap/timeout, QD=1 fallback, BUSY retry, test answers, lost cached writes, stalls, failure records, lost slots, statistics, write latch, controller reset, several commands per request + ASan/UBSan)\n");
    return 0;
}
