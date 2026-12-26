// SPDX-License-Identifier: BSD-2-Clause-Patent
// Zero-kernel-dependency UFS 4.0 Legacy SDB multi-slot queue & whitelist core
// for OPPO Pad Mini (OPD2515 / SM8845P). Shared directly between:
//   - bsd/dev/sm8845_ufs.c (XNU kernel C driver)
//   - tests/ufs_queue_host_test.cpp (Gate C Mac host ASan+UBSan unit test)

#ifndef OPD2515_UFS_QUEUE_H
#define OPD2515_UFS_QUEUE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OPD_UFS_MAX_SLOTS       32u
#define OPD_UFS_BLOCK_SIZE      4096u
#define OPD_UFS_SLOT_BLOCKS     64u                         /* 256 KiB per slot */
#define OPD_UFS_SLOT_BUF_BYTES  (OPD_UFS_SLOT_BLOCKS * OPD_UFS_BLOCK_SIZE)
#define OPD_UFS_UCD_STRIDE      4096u                       /* 1 page per slot UCD */
#define OPD_UFS_UCD_CMD_OFF     0u
#define OPD_UFS_UCD_RESP_OFF    512u
#define OPD_UFS_UCD_PRDT_OFF    1024u
#define OPD_UFS_PRDT_MAX        128u
#define OPD_UFS_WLUN_DEVICE     0xd0u
#define OPD_UFS_ESP_MIN_BLOCKS  65536u                      /* 256 MiB / 4 KiB */
#define OPD_UFS_ESP_MAX_BLOCKS  262144u                     /* 1 GiB / 4 KiB */
#define OPD_UFS_ESP_MAX_LEASE_S 180u                        /* max RW lease duration (seconds) */
#define OPD_UFS_READ_TIMEOUT_US  30000000ULL                /* a device that pauses may hold reads up as long as writes */
#define OPD_UFS_WRITE_TIMEOUT_US 30000000ULL
#define OPD_UFS_SYNC_TIMEOUT_US  60000000ULL
#define OPD_UFS_DEAD_STALLS      4u                         /* stalls with a timeout before the controller is given up */
#define OPD_UFS_SLOW_US          1000000u                   /* a command slower than this is counted */
#define OPD_UFS_RETRY_MAX        5u                         /* repeats after BUSY / TASK SET FULL */
#define OPD_UFS_RESEND_MAX       5u                         /* repeats after a controller reset */
#define OPD_UFS_RESET_TRIES      5u                         /* attempts within one controller reset */
#define OPD_UFS_INJECT_MAX       2u                         /* test BUSY answers per request, below OPD_UFS_RETRY_MAX */
#define OPD_UFS_PIPE_MAX         4u                         /* commands one request may have in flight: NativeRamBlock has 4 buffers for one */
#define OPD_UFS_RUNS_MAX         8u                         /* runs of one request */
#define OPD_UFS_LOG_BURST        8u
#define OPD_UFS_LOG_GAP_US       10000000ULL
#define OPD_UFS_FAILURES         32u                        /* records per ring, above the 16 requests NativeRamBlock runs at once */
#define OPD_UFS_UPIU_RESPONSE    0x21u
#define OPD_UFS_SCSI_SYNC10      0x35u
#define OPD_UFS_SENSE_UA         0x06u                      /* UNIT ATTENTION */
#define OPD_UFS_ASC_RESET        0x29u                      /* POWER ON, RESET, OR BUS DEVICE RESET OCCURRED */
#define OPD_UFS_SCSI_CHECK       0x02u
#define OPD_UFS_SCSI_BUSY        0x08u
#define OPD_UFS_SCSI_TSF         0x28u                      /* TASK SET FULL */

enum {
    OPD_UFS_OP_READ = 0,
    OPD_UFS_OP_WRITE,
    OPD_UFS_OP_SYNC
};

/* How a command ended. Up to OPD_UFS_END_NO_SLOT the device has not run it. */
enum {
    OPD_UFS_END_OK = 0,
    OPD_UFS_END_DEAD,       /* the driver stopped using the controller */
    OPD_UFS_END_NOT_READY,
    OPD_UFS_END_REFUSED,    /* by the whitelist or a window check */
    OPD_UFS_END_CACHE_LOST, /* the device may have dropped cached Data writes; also ends a SYNC that the device reported good */
    OPD_UFS_END_NO_SLOT,    /* every slot the command may use is out of service after a timeout */
    OPD_UFS_END_TIMEOUT,
    OPD_UFS_END_OCS,        /* controller error */
    OPD_UFS_END_STATUS,     /* UPIU response or SCSI status */
    OPD_UFS_END_RESET,      /* a controller reset came first, and the device reported that it was reset too: the command is gone */
    OPD_UFS_END_RESET_OPEN  /* the same without that report: the device may still run the command */
};

typedef struct {
    uint8_t  end;           /* OPD_UFS_END_* */
    uint8_t  ocs;
    uint8_t  trans;         /* transaction type of the answer */
    uint8_t  response;
    uint8_t  scsi;
    uint8_t  sense_key;
    uint8_t  asc;
    uint8_t  ascq;
    uint8_t  deferred;      /* the sense data is about an earlier command */
    uint32_t us;            /* doorbell to completion */
} OpdUfsResult;

/* A run of blocks and its memory. A request has up to OPD_UFS_RUNS_MAX of them. */
typedef struct {
    uint64_t lba;
    uint32_t blocks;
    void    *buf;           /* only read from by a write */
} OpdUfsRun;

/* A command in flight. */
typedef struct {
    uint64_t sent_us;
    uint32_t slot;
} OpdUfsSent;

/* How a piece of a request is, or was, sent. */
enum {
    OPD_UFS_TRY_FIRST = 0,
    OPD_UFS_TRY_BUSY,       /* the device was busy: again after a pause */
    OPD_UFS_TRY_RESET       /* a controller reset took it away: again at once */
};

/* What OpdUfsPipeOps.send and .wait return. */
enum {
    OPD_UFS_PIPE_OK = 0,    /* sent; or answered without an error */
    OPD_UFS_PIPE_LATER,     /* send: no slot is free now, nothing was sent */
    OPD_UFS_PIPE_ALONE,     /* send: this one has to go through .run */
    OPD_UFS_PIPE_BUSY,      /* wait: OPD_UFS_TRY_BUSY */
    OPD_UFS_PIPE_RESET,     /* wait: OPD_UFS_TRY_RESET */
    OPD_UFS_PIPE_FAILED
};

typedef struct {
    /* Sends one piece. `holding`: the request has others in flight, so it must not wait for a slot. */
    int  (*send)(void *ctx, uint32_t piece, bool holding, OpdUfsSent *out);
    /* Waits for one piece and gives its slot back. */
    int  (*wait)(void *ctx, uint32_t piece, const OpdUfsSent *sent);
    /* Runs one piece to its end, repeats included, with nothing else of the request in flight. `how`: OPD_UFS_TRY_*. */
    bool (*run)(void *ctx, uint32_t piece, uint32_t how);
} OpdUfsPipeOps;

/* Each field is updated on its own with atomic operations. */
typedef struct {
    uint32_t write_max_us;
    uint32_t sync_max_us;
    uint32_t write_slow;
    uint32_t sync_slow;
    uint32_t retries;
    uint32_t failures;
    uint32_t injected;
    uint32_t inject_pending;
    uint32_t timeouts;      /* filled in by the reader of the statistics, like dead */
    uint32_t dead;
    uint32_t cache_lost;
    uint32_t resets;        /* controller resets, failed ones included */
    uint32_t resets_failed;
} OpdUfsIoStats;

/* A read, write or SYNC that failed for good. */
typedef struct {
    const void *owner;      /* the thread; compared only, never dereferenced */
    uint64_t when;          /* mach_absolute_time */
    uint64_t lba;
    uint32_t blocks;
    uint32_t total_ms;      /* all tries and the pauses between them */
    uint32_t tries;         /* 0: refused before any command */
    uint8_t  op;            /* OPD_UFS_OP_* */
    OpdUfsResult res;
} OpdUfsFailure;

typedef struct {
    OpdUfsFailure e[OPD_UFS_FAILURES];
    uint32_t count;
} OpdUfsFailRing;

/* Writes and SYNCs, reads the device failed, and reads that were never sent do not push each other out. */
enum { OPD_UFS_RING_WRITE = 0, OPD_UFS_RING_READ, OPD_UFS_RING_READ_UNSENT, OPD_UFS_RINGS };

typedef struct {
    uint32_t burst;
    uint32_t suppressed;
    uint64_t last_us;
} OpdUfsLogLimit;

typedef struct {
    bool     data_win_set;
    bool     data_win_rw;
    bool     esp_win_set;
    bool     esp_win_rw;
    bool     waking;
    uint32_t max_write_blocks;
    uint64_t data_win_first;
    uint64_t data_win_last;
    uint64_t esp_win_first;
    uint64_t esp_win_last;
} OpdUfsPolicy;

typedef struct {
    uint32_t max_slots;
    uint32_t alloc_mask;
    uint32_t in_flight_mask;
    uint32_t done_mask;
    uint32_t err_mask;
    uint32_t next_hint;
    uint32_t cur_inflight;
    uint32_t peak_inflight;
    uint64_t total_allocs;
    uint64_t total_irq_reaps;
    uint64_t total_poll_reaps;
    uint64_t total_timeouts;
    uint64_t last_stall_us;
    uint32_t total_stalls;
    uint32_t lost_mask;         /* done because of a controller reset, without an answer */
    uint32_t gone_mask;         /* those of lost_mask that the device has dropped as well */
    uint32_t reset_gen;         /* counts the controller resets */
    bool     resetting;         /* nothing is sent, and UTRLDBR says nothing about the commands */
} OpdUfsQueueState;

static inline uint32_t opd_ufs_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static inline uint64_t opd_ufs_be64(const uint8_t *p) {
    return ((uint64_t)opd_ufs_be32(p) << 32) | (uint64_t)opd_ufs_be32(p + 4);
}

static inline uint32_t opd_ufs_utrd_dw0(bool is_read, bool is_write) {
    /* Bit 28: CT=1 (UFS Storage), Bits 26:25: DD, Bit 24: I=1 (UTP_REQ_DESC_INT_CMD -> sets IS.UTRCS) */
    return (1u << 28) | (is_read ? (2u << 25) : (is_write ? (1u << 25) : 0u)) | (1u << 24);
}

static inline uint32_t opd_ufs_utrd_dw6(void) {
    return ((OPD_UFS_UCD_RESP_OFF / 4u) << 16) | (512u / 4u);
}

static inline uint32_t opd_ufs_utrd_dw7(uint32_t prdt_entries) {
    return ((OPD_UFS_UCD_PRDT_OFF / 4u) << 16) | (prdt_entries & 0xffffu);
}

static inline uint16_t opd_ufs_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t opd_ufs_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline bool opd_ufs_lba_in_window(uint64_t lba, uint32_t cnt,
                                         uint64_t first, uint64_t last) {
    return first < last && lba >= first && lba < last && cnt <= last - lba;
}

/* Microsoft Basic Data GUID (0700): EBD0A0A2-B9E5-4433-87C0-68B6B72699C7 */
static inline bool opd_ufs_is_gpt_basic_data_guid(const uint8_t guid[16]) {
    static const uint8_t kBasicDataGuid[16] = {
        0xa2u, 0xa0u, 0xd0u, 0xebu, 0xe5u, 0xb9u, 0x33u, 0x44u,
        0x87u, 0xc0u, 0x68u, 0xb6u, 0xb7u, 0x26u, 0x99u, 0xc7u
    };
    unsigned i;
    if (!guid) {
        return false;
    }
    for (i = 0u; i < 16u; ++i) {
        if (guid[i] != kBasicDataGuid[i]) {
            return false;
        }
    }
    return true;
}

/* Strict FAT32 BPB check for p17 unixnu_esp (supports 512 B and 4096 B logical sectors). */
static inline bool opd_ufs_validate_fat32_bpb(const uint8_t blk0[512]) {
    uint16_t byts_per_sec;
    uint8_t sec_per_clus;
    uint16_t rsvd_sec_cnt;
    uint8_t num_fats;
    uint16_t root_ent_cnt;
    uint16_t tot_sec16;
    uint16_t fat_sz16;
    uint32_t tot_sec32;
    uint32_t fat_sz32;

    if (!blk0) {
        return false;
    }
    if (blk0[510] != 0x55u || blk0[511] != 0xaau) {
        return false;
    }
    if (!((blk0[0] == 0xebu && blk0[2] == 0x90u) || blk0[0] == 0xe9u)) {
        return false;
    }
    byts_per_sec = opd_ufs_le16(blk0 + 11);
    if (byts_per_sec != 512u && byts_per_sec != 4096u) {
        return false;
    }
    sec_per_clus = blk0[13];
    if (sec_per_clus == 0u || (sec_per_clus & (sec_per_clus - 1u)) != 0u) {
        return false;
    }
    rsvd_sec_cnt = opd_ufs_le16(blk0 + 14);
    num_fats = blk0[16];
    root_ent_cnt = opd_ufs_le16(blk0 + 17);
    tot_sec16 = opd_ufs_le16(blk0 + 19);
    fat_sz16 = opd_ufs_le16(blk0 + 22);
    tot_sec32 = opd_ufs_le32(blk0 + 32);
    fat_sz32 = opd_ufs_le32(blk0 + 36);
    if (rsvd_sec_cnt == 0u || num_fats == 0u || num_fats > 2u ||
        root_ent_cnt != 0u || tot_sec16 != 0u || fat_sz16 != 0u ||
        tot_sec32 == 0u || fat_sz32 == 0u) {
        return false;
    }
    /* FAT32 filesystem type label at offset 82 ("FAT32   ") */
    return blk0[82] == 'F' && blk0[83] == 'A' && blk0[84] == 'T' &&
           blk0[85] == '3' && blk0[86] == '2';
}

/* Validate LUN0 p17 unixnu_esp LBA bounds: 256MiB..1GiB, away from primary/backup GPT and unixnu. */
static inline bool opd_ufs_validate_esp_geometry(uint64_t first, uint64_t last,
                                                 uint64_t lun0_blocks,
                                                 bool has_unixnu,
                                                 uint64_t unixnu_first,
                                                 uint64_t unixnu_last) {
    uint64_t blocks;
    if (lun0_blocks <= 68u || first < 34u || first > last || last >= lun0_blocks) {
        return false;
    }
    if (last > lun0_blocks - 35u) {
        return false;
    }
    blocks = last - first + 1u;
    if (blocks < OPD_UFS_ESP_MIN_BLOCKS || blocks > OPD_UFS_ESP_MAX_BLOCKS) {
        return false;
    }
    if (has_unixnu && !(last < unixnu_first || first > unixnu_last)) {
        return false;
    }
    return true;
}

// Non-bypassable per-slot UPIU + UTRD DW0 safety whitelist.
// Must be verified AFTER writing the slot UCD/UTRD and BEFORE ringing UTRLDBR.
static inline bool opd_ufs_permitted(const uint8_t u[32], uint32_t dw0,
                                     uint32_t slot, const OpdUfsPolicy *pol) {
    uint8_t op;
    uint32_t dir;

    if (!u || !pol || slot >= OPD_UFS_MAX_SLOTS) {
        return false;
    }
    if ((dw0 >> 28) != 1u) {
        return false;
    }
    op = u[16];
    dir = (dw0 >> 25) & 3u;

    if (dir == 1u) {
        uint64_t lba;
        uint32_t cnt;
        bool in_data;
        bool in_esp;
        /* Hard LBA-whitelisted WRITE(16) strictly inside verified Data OR leased ESP window only. */
        if (u[0] != 0x01u || u[1] != 0x20u || u[2] != 0u || u[3] != (uint8_t)slot ||
            op != 0x8au || (u[17] & ~0x08u) != 0u) {
            return false;
        }
        lba = opd_ufs_be64(u + 18);
        cnt = opd_ufs_be32(u + 26);
        if (cnt == 0u || cnt > pol->max_write_blocks ||
            opd_ufs_be32(u + 12) != cnt * OPD_UFS_BLOCK_SIZE) {
            return false;
        }
        in_data = pol->data_win_set && pol->data_win_rw &&
                  opd_ufs_lba_in_window(lba, cnt, pol->data_win_first, pol->data_win_last);
        in_esp = pol->esp_win_set && pol->esp_win_rw &&
                 opd_ufs_lba_in_window(lba, cnt, pol->esp_win_first, pol->esp_win_last);
        return in_data || in_esp;
    }

    if ((u[1] & 0x20u) != 0u) {
        return false;
    }

    if (u[0] == 0x00u) { /* NOP OUT (slot 0 only, bytes 1..31 zero) */
        unsigned i;
        if (dir != 0u || slot != 0u) {
            return false;
        }
        for (i = 1u; i < 32u; i++) {
            if (u[i] != 0u) {
                return false;
            }
        }
        return true;
    }

    if (u[0] == 0x16u) { /* QUERY: read bCurrentPowerMode (0x02) and the write booster's state; its three flags may be set and cleared */
        const bool wbFlag = u[13] >= 0x0eu && u[13] <= 0x10u;
        const bool wbAttr = u[13] >= 0x1cu && u[13] <= 0x1fu;
        if (dir != 0u || u[1] != 0u || u[2] != 0u || u[3] != (uint8_t)slot || u[14] != 0u || u[15] != 0u) {
            return false;
        }
        return (u[5] == 0x01u && u[12] == 0x03u && (u[13] == 0x02u || wbAttr)) ||
               (u[5] == 0x01u && u[12] == 0x05u && wbFlag) ||
               (u[5] == 0x81u && (u[12] == 0x06u || u[12] == 0x07u) && wbFlag);
    }

    if (u[0] != 0x01u || u[3] != (uint8_t)slot) {
        return false;
    }

    if (u[2] == OPD_UFS_WLUN_DEVICE) {
        return pol->waking && op == 0x1bu && u[16 + 4] == 0x10u &&
               (u[16 + 1] & 1u) == 0u && dir == 0u &&
               (u[1] & 0x60u) == 0u && opd_ufs_be32(u + 12) == 0u;
    }

    if (u[2] > 7u) {
        return false;
    }

    switch (op) {
    case 0x00u: /* TEST UNIT READY */
    case 0x12u: /* INQUIRY */
    case 0x25u: /* READ CAPACITY(10) */
    case 0x28u: /* READ(10) */
    case 0x88u: /* READ(16) */
        return true;
    case 0x35u: /* SYNCHRONIZE CACHE(10): LUN 0 only when RW Data or leased ESP window is open */
        return ((pol->data_win_set && pol->data_win_rw) ||
                (pol->esp_win_set && pol->esp_win_rw)) &&
               dir == 0u && u[1] == 0u && u[2] == 0u && opd_ufs_be32(u + 12) == 0u;
    case 0x9eu: /* SERVICE ACTION IN(16): READ CAPACITY(16) only */
        return (u[17] & 0x1fu) == 0x10u;
    default:
        return false;
    }
}

// The commands a controller reset sends on its own slot while the queue is closed. None of them moves data.
static inline bool opd_ufs_reset_permitted(const uint8_t u[32], uint32_t dw0) {
    unsigned i;
    if (!u || dw0 != opd_ufs_utrd_dw0(false, false) || u[1] != 0u) {
        return false;
    }
    switch (u[0]) {
    case 0x00u: /* NOP OUT */
        for (i = 1u; i < 32u; i++) {
            if (u[i] != 0u) return false;
        }
        return true;
    case 0x16u: /* QUERY: SET FLAG and READ FLAG fDeviceInit, READ ATTRIBUTE bCurrentPowerMode, SET FLAG of the write booster */
        return u[2] == 0u && ((u[5] == 0x81u && u[12] == 0x06u && u[13] == 0x01u) ||
                              (u[5] == 0x01u && u[12] == 0x05u && u[13] == 0x01u) ||
                              (u[5] == 0x01u && u[12] == 0x03u && u[13] == 0x02u) ||
                              (u[5] == 0x81u && u[12] == 0x06u && u[13] >= 0x0eu && u[13] <= 0x10u));
    case 0x01u: /* TEST UNIT READY on LUN 0..5, START STOP UNIT (Active) on the device W-LUN */
        if (opd_ufs_be32(u + 12) != 0u) return false;
        if (u[2] == OPD_UFS_WLUN_DEVICE) return u[16] == 0x1bu && (u[17] & 1u) == 0u && u[20] == 0x10u;
        return u[2] <= 5u && u[16] == 0x00u;
    default:
        return false;
    }
}

static inline uint32_t opd_ufs_popcount32(uint32_t x) {
    uint32_t c = 0u;
    while (x != 0u) {
        x &= (x - 1u);
        c++;
    }
    return c;
}

static inline void opd_ufs_q_init(OpdUfsQueueState *st, uint32_t max_slots) {
    if (!st) return;
    if (max_slots < 1u) max_slots = 1u;
    if (max_slots > OPD_UFS_MAX_SLOTS) max_slots = OPD_UFS_MAX_SLOTS;
    st->max_slots = max_slots;
    st->alloc_mask = 0u;
    st->in_flight_mask = 0u;
    st->done_mask = 0u;
    st->err_mask = 0u;
    st->next_hint = 0u;
    st->cur_inflight = 0u;
    st->peak_inflight = 0u;
    st->total_allocs = 0u;
    st->total_irq_reaps = 0u;
    st->total_poll_reaps = 0u;
    st->total_timeouts = 0u;
    st->last_stall_us = 0u;
    st->total_stalls = 0u;
    st->lost_mask = 0u;
    st->gone_mask = 0u;
    st->reset_gen = 0u;
    st->resetting = false;
}

static inline uint32_t opd_ufs_q_valid_mask(const OpdUfsQueueState *st) {
    if (!st || st->max_slots == 0u) return 0u;
    if (st->max_slots >= 32u) return 0xffffffffu;
    return (1u << st->max_slots) - 1u;
}

static inline bool opd_ufs_q_alloc_slot(OpdUfsQueueState *st, uint32_t *out_slot) {
    uint32_t valid;
    uint32_t free_mask;
    uint32_t i;

    if (!st || !out_slot) return false;
    valid = opd_ufs_q_valid_mask(st);
    free_mask = valid & ~(st->alloc_mask | st->err_mask);
    if (free_mask == 0u) return false;

    for (i = 0u; i < st->max_slots; ++i) {
        uint32_t s = (st->next_hint + i) % st->max_slots;
        if ((free_mask >> s) & 1u) {
            st->alloc_mask |= (1u << s);
            st->done_mask &= ~(1u << s);
            st->next_hint = (s + 1u) % st->max_slots;
            st->total_allocs++;
            *out_slot = s;
            return true;
        }
    }
    return false;
}

static inline bool opd_ufs_q_mark_inflight(OpdUfsQueueState *st, uint32_t slot) {
    uint32_t bit;
    if (!st || slot >= st->max_slots) return false;
    bit = 1u << slot;
    if ((st->alloc_mask & bit) == 0u || (st->in_flight_mask & bit) != 0u) {
        return false;
    }
    st->in_flight_mask |= bit;
    st->done_mask &= ~bit;
    st->cur_inflight = opd_ufs_popcount32(st->in_flight_mask);
    if (st->cur_inflight > st->peak_inflight) {
        st->peak_inflight = st->cur_inflight;
    }
    return true;
}

// Reap all slots whose hardware UTRLDBR bit has cleared to 0.
// Returns the bitmask of newly completed slots.
static inline uint32_t opd_ufs_q_reap_hw_dbr(OpdUfsQueueState *st, uint32_t hw_dbr, bool from_irq) {
    uint32_t completed;
    uint32_t n;
    if (!st || st->resetting) return 0u;
    completed = st->in_flight_mask & ~hw_dbr;
    if (completed == 0u) return 0u;
    st->in_flight_mask &= ~completed;
    st->done_mask |= completed;
    st->cur_inflight = opd_ufs_popcount32(st->in_flight_mask);
    n = opd_ufs_popcount32(completed);
    if (from_irq) {
        st->total_irq_reaps += n;
    } else {
        st->total_poll_reaps += n;
    }
    return completed;
}

static inline bool opd_ufs_q_is_done(const OpdUfsQueueState *st, uint32_t slot) {
    if (!st || slot >= st->max_slots) return false;
    return ((st->done_mask >> slot) & 1u) != 0u;
}

static inline void opd_ufs_q_mark_timeout(OpdUfsQueueState *st, uint32_t slot) {
    uint32_t bit;
    if (!st || slot >= st->max_slots) return;
    bit = 1u << slot;
    st->in_flight_mask &= ~bit;
    st->err_mask |= bit;
    st->cur_inflight = opd_ufs_popcount32(st->in_flight_mask);
    st->total_timeouts++;
}

static inline void opd_ufs_q_free_slot(OpdUfsQueueState *st, uint32_t slot) {
    uint32_t bit;
    if (!st || slot >= st->max_slots) return;
    bit = 1u << slot;
    st->alloc_mask &= ~bit;
    st->in_flight_mask &= ~bit;
    st->done_mask &= ~bit;
    st->lost_mask &= ~bit;
    st->gone_mask &= ~bit;
    st->cur_inflight = opd_ufs_popcount32(st->in_flight_mask);
}

// Ends a controller reset that began by setting `resetting`. Returns the commands it took away; their owners find them done.
// `ok`: the controller was stopped and works again, so it has forgotten the timed-out commands too and their slots return to
// service. `device_reset`: the device reported a reset of its own.
static inline uint32_t opd_ufs_q_reset_end(OpdUfsQueueState *st, bool ok, bool device_reset) {
    const uint32_t lost = st->in_flight_mask;
    st->in_flight_mask = 0u;
    st->cur_inflight = 0u;
    st->done_mask |= lost;
    st->lost_mask |= lost;
    if (device_reset) st->gone_mask |= lost;
    if (ok) st->err_mask = 0u;
    st->reset_gen++;
    st->resetting = false;
    return lost;
}

// How a done command ended when a reset took it away, or OPD_UFS_END_OK when the device answered it.
static inline uint8_t opd_ufs_q_lost(const OpdUfsQueueState *st, uint32_t slot) {
    if (((st->lost_mask >> slot) & 1u) == 0u) return OPD_UFS_END_OK;
    return ((st->gone_mask >> slot) & 1u) != 0u ? OPD_UFS_END_RESET : OPD_UFS_END_RESET_OPEN;
}

// Whether waiting for a slot can end. A timed-out slot stays out of service, so waiting for that slot alone, or with every
// slot timed out, would never end.
static inline bool opd_ufs_q_can_alloc(const OpdUfsQueueState *st, bool slot0_only) {
    uint32_t usable;
    if (!st) return false;
    usable = opd_ufs_q_valid_mask(st) & ~st->err_mask;
    if (slot0_only) usable &= 1u;
    return usable != 0u;
}

// Counts the stall behind a timed-out command. Commands that were already waiting when the last counted one timed out met the
// same stall and are not counted again. True when the controller has to be given up: after OPD_UFS_DEAD_STALLS stalls, or
// with no slot left.
static inline bool opd_ufs_q_count_stall(OpdUfsQueueState *st, uint64_t sent_us, uint64_t now_us) {
    if (st->total_stalls == 0u || sent_us > st->last_stall_us) {
        st->total_stalls++;
        st->last_stall_us = now_us;
    }
    return st->total_stalls >= OPD_UFS_DEAD_STALLS || !opd_ufs_q_can_alloc(st, false);
}

// Slots whose command the device has finished but whose owner has not read the answer yet.
static inline uint32_t opd_ufs_q_answered(const OpdUfsQueueState *st, uint32_t hw_dbr) {
    return st->alloc_mask & (st->done_mask | (st->in_flight_mask & ~hw_dbr));
}

static inline const char *opd_ufs_op_name(uint8_t op) {
    return op == OPD_UFS_OP_WRITE ? "write" : (op == OPD_UFS_OP_SYNC ? "sync" : "read");
}

static inline const char *opd_ufs_end_name(uint8_t end) {
    switch (end) {
    case OPD_UFS_END_OK:        return "ok";
    case OPD_UFS_END_DEAD:      return "dead";
    case OPD_UFS_END_NOT_READY: return "not-ready";
    case OPD_UFS_END_REFUSED:   return "refused";
    case OPD_UFS_END_CACHE_LOST: return "cache-lost";
    case OPD_UFS_END_NO_SLOT:   return "no-slot";
    case OPD_UFS_END_TIMEOUT:   return "timeout";
    case OPD_UFS_END_OCS:       return "ocs";
    case OPD_UFS_END_RESET:     return "reset";
    case OPD_UFS_END_RESET_OPEN: return "reset-open";
    default:                    return "status";
    }
}

// Sorts a completed SCSI command from its OCS and Response UPIU. The time in `r` is left alone. The UPIU says nothing when
// the controller reports an error. Without a Response UPIU nothing confirms the command, so it failed. Sense data (fixed
// format) starts at byte 34, after its length.
static inline void opd_ufs_classify(uint8_t ocs, const uint8_t resp[64], OpdUfsResult *r) {
    r->end = OPD_UFS_END_OK;
    r->ocs = ocs;
    r->trans = r->response = r->scsi = 0u;
    r->sense_key = r->asc = r->ascq = r->deferred = 0u;
    if (ocs != 0u) {
        r->end = OPD_UFS_END_OCS;
        return;
    }
    r->trans = resp[0];
    r->response = resp[6];
    r->scsi = resp[7];
    if (r->trans == OPD_UFS_UPIU_RESPONSE && r->response == 0u && r->scsi == 0u) {
        return;
    }
    r->end = OPD_UFS_END_STATUS;
    if (r->trans == OPD_UFS_UPIU_RESPONSE && r->scsi == OPD_UFS_SCSI_CHECK && (((uint32_t)resp[32] << 8) | resp[33]) >= 14u &&
        (resp[34] & 0x7eu) == 0x70u) {
        r->sense_key = resp[36] & 0x0fu;
        r->asc = resp[46];
        r->ascq = resp[47];
        r->deferred = resp[34] & 1u;
    }
}

// The device did not take the command, so sending it again cannot repeat or reorder anything. Every other failure is final:
// a UNIT ATTENTION may mean that a reset dropped cached writes, and a timed-out command may still run in the device.
static inline bool opd_ufs_is_busy(const OpdUfsResult *r) {
    return r->end == OPD_UFS_END_STATUS && r->trans == OPD_UFS_UPIU_RESPONSE && r->response == 0u &&
           (r->scsi == OPD_UFS_SCSI_BUSY || r->scsi == OPD_UFS_SCSI_TSF);
}

// Whether this answer means that writes the device had already accepted may be gone. Data, the system volume and the ESP share
// the cache of LUN 0. A UNIT ATTENTION (such as a reset) or a deferred error goes to whichever command comes next, once. A
// SYNC that the device took and failed leaves the cache in doubt for every writer.
static inline bool opd_ufs_loses_cache(uint8_t lun, uint8_t opcode, const OpdUfsResult *r) {
    if (lun != 0u) return false;
    if (r->end == OPD_UFS_END_STATUS && (r->sense_key == OPD_UFS_SENSE_UA || r->deferred != 0u)) return true;
    return opcode == OPD_UFS_SCSI_SYNC10 && r->end >= OPD_UFS_END_TIMEOUT && !opd_ufs_is_busy(r);
}

// The device says that it was reset, so it has dropped every command it was given before.
static inline bool opd_ufs_is_reset_ua(const OpdUfsResult *r) {
    return r->end == OPD_UFS_END_STATUS && r->sense_key == OPD_UFS_SENSE_UA && r->asc == OPD_UFS_ASC_RESET;
}

// Whether a command that a controller reset took away is sent again. A read or SYNC may run twice. A write may not while the
// device can still hold the first one: that one could land later, over newer data. Whether cached writes were lost is a
// separate question (opd_ufs_loses_cache). `used` counts the repeats of this command.
static inline bool opd_ufs_resend(uint32_t *used, uint8_t op, const OpdUfsResult *r) {
    if (r->end != OPD_UFS_END_RESET && (r->end != OPD_UFS_END_RESET_OPEN || op == OPD_UFS_OP_WRITE)) return false;
    if (*used >= OPD_UFS_RESEND_MAX) return false;
    (*used)++;
    return true;
}

static inline uint32_t opd_ufs_fail_ring(const OpdUfsFailure *f) {
    if (f->op != OPD_UFS_OP_READ) return OPD_UFS_RING_WRITE;
    return f->tries != 0u ? OPD_UFS_RING_READ : OPD_UFS_RING_READ_UNSENT;
}

// The caller serializes the calls for these two.
static inline void opd_ufs_fail_add(OpdUfsFailRing rings[OPD_UFS_RINGS], const OpdUfsFailure *f) {
    OpdUfsFailRing *q = &rings[opd_ufs_fail_ring(f)];
    q->e[q->count % OPD_UFS_FAILURES] = *f;
    q->count++;
}

// The newest failure, or with `owner` the newest one of that thread since `since`. Without `owner`, a read that was never
// sent counts only when there is nothing else.
static inline bool opd_ufs_fail_find(const OpdUfsFailRing rings[OPD_UFS_RINGS], const void *owner, uint64_t since,
                                     OpdUfsFailure *out) {
    const OpdUfsFailure *best = 0;
    uint32_t k, i;
    for (k = 0u; k < OPD_UFS_RINGS; ++k) {
        const OpdUfsFailRing *q = &rings[k];
        if (owner == 0 && k == OPD_UFS_RING_READ_UNSENT && best != 0) break;
        for (i = 1u; i <= OPD_UFS_FAILURES && i <= q->count; ++i) {
            const OpdUfsFailure *f = &q->e[(q->count - i) % OPD_UFS_FAILURES];
            if (owner != 0 && (f->owner != owner || f->when < since)) continue;
            if (best == 0 || f->when > best->when) best = f;
            break;
        }
    }
    if (best == 0) return false;
    *out = *best;
    return true;
}

// The pause in ms before the command is sent again, or 0 when `r` is final. `used` counts the repeats of this command.
// A test answer does not use one up, so a test cannot make a command fail.
static inline uint32_t opd_ufs_retry_next(uint32_t *used, const OpdUfsResult *r, bool injected) {
    static const uint8_t kDelayMs[OPD_UFS_RETRY_MAX] = { 10u, 20u, 50u, 100u, 200u };
    if (!opd_ufs_is_busy(r)) return 0u;
    if (injected) return kDelayMs[0];
    if (*used >= OPD_UFS_RETRY_MAX) return 0u;
    return kDelayMs[(*used)++];
}

// The number of commands a request needs, or 0 when its runs are not valid.
static inline uint32_t opd_ufs_pieces(const OpdUfsRun *runs, uint32_t count, uint64_t first, uint64_t last) {
    uint32_t i, n = 0u;
    if (!runs || count == 0u || count > OPD_UFS_RUNS_MAX) return 0u;
    for (i = 0u; i < count; ++i) {
        if (!runs[i].buf || runs[i].blocks == 0u || !opd_ufs_lba_in_window(runs[i].lba, runs[i].blocks, first, last)) return 0u;
        n += (runs[i].blocks - 1u) / OPD_UFS_SLOT_BLOCKS + 1u;
    }
    return n;
}

// Piece `piece` of a request that opd_ufs_pieces() accepted: at most one slot buffer of one run.
static inline OpdUfsRun opd_ufs_piece(const OpdUfsRun *runs, uint32_t piece) {
    OpdUfsRun p;
    uint32_t at;
    for (;; ++runs) {
        const uint32_t n = (runs->blocks - 1u) / OPD_UFS_SLOT_BLOCKS + 1u;
        if (piece < n) break;
        piece -= n;
    }
    at = piece * OPD_UFS_SLOT_BLOCKS;
    p.lba = runs->lba + at;
    p.blocks = runs->blocks - at < OPD_UFS_SLOT_BLOCKS ? runs->blocks - at : OPD_UFS_SLOT_BLOCKS;
    p.buf = (uint8_t *)runs->buf + (size_t)at * OPD_UFS_BLOCK_SIZE;
    return p;
}

// Runs the pieces of one request with up to `depth` of them in flight. True when every piece ended without an error. Whatever
// happens, nothing of the request is in flight any more when this returns, so its memory and its blocks are free again.
// A piece that has to be sent again waits until the others have ended: a request that kept slots while it waits for another
// one could wait for ever, with every slot held by requests like it. After a failure no further piece is sent.
static inline bool opd_ufs_pipe_run(const OpdUfsPipeOps *ops, void *ctx, uint32_t pieces, uint32_t depth) {
    OpdUfsSent sent[OPD_UFS_PIPE_MAX];
    uint32_t again[OPD_UFS_PIPE_MAX];       /* piece * 4 + OPD_UFS_TRY_* */
    uint32_t head = 0u, next = 0u;          /* the pieces in flight */
    if (depth < 1u) depth = 1u;
    if (depth > OPD_UFS_PIPE_MAX) depth = OPD_UFS_PIPE_MAX;
    for (;;) {
        uint32_t n = 0u, i;
        bool alone = false, failed = false;
        do {
            while (!failed && !alone && n == 0u && next < pieces && next - head < depth) {
                const int k = ops->send(ctx, next, next != head, &sent[next % OPD_UFS_PIPE_MAX]);
                if (k == OPD_UFS_PIPE_OK) {
                    next++;
                } else if (k == OPD_UFS_PIPE_LATER && next != head) {
                    break;
                } else if (k == OPD_UFS_PIPE_FAILED) {
                    failed = true;
                } else {
                    alone = true;
                }
            }
            if (next != head) {
                const int k = ops->wait(ctx, head, &sent[head % OPD_UFS_PIPE_MAX]);
                if (k == OPD_UFS_PIPE_BUSY || k == OPD_UFS_PIPE_RESET) {
                    again[n++] = head * 4u + (k == OPD_UFS_PIPE_BUSY ? OPD_UFS_TRY_BUSY : OPD_UFS_TRY_RESET);
                } else if (k != OPD_UFS_PIPE_OK) {
                    failed = true;
                }
                head++;
            }
        } while (next != head);
        if (failed) return false;
        for (i = 0u; i < n; ++i) {
            if (!ops->run(ctx, again[i] / 4u, again[i] % 4u)) return false;
        }
        if (alone) {
            if (!ops->run(ctx, next, OPD_UFS_TRY_FIRST)) return false;
            head = ++next;
        }
        if (next == pieces) return true;
    }
}

static inline bool opd_ufs_inject_set(OpdUfsIoStats *st, uint32_t n) {
    if (n > OPD_UFS_INJECT_MAX) return false;
    __atomic_store_n(&st->inject_pending, n, __ATOMIC_RELEASE);
    return true;
}

// Takes one pending test answer and fills it in as a BUSY from the device.
static inline bool opd_ufs_inject_take(OpdUfsIoStats *st, OpdUfsResult *r) {
    static const OpdUfsResult kBusy = {
        OPD_UFS_END_STATUS, 0u, OPD_UFS_UPIU_RESPONSE, 0u, OPD_UFS_SCSI_BUSY, 0u, 0u, 0u, 0u, 0u
    };
    uint32_t v = __atomic_load_n(&st->inject_pending, __ATOMIC_ACQUIRE);
    while (v != 0u) {
        if (__atomic_compare_exchange_n(&st->inject_pending, &v, v - 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            __atomic_fetch_add(&st->injected, 1u, __ATOMIC_RELAXED);
            *r = kBusy;
            return true;
        }
    }
    return false;
}

static inline void opd_ufs_stat_time(OpdUfsIoStats *st, uint8_t op, uint32_t us) {
    uint32_t *max = op == OPD_UFS_OP_WRITE ? &st->write_max_us : &st->sync_max_us;
    uint32_t cur;
    if (op == OPD_UFS_OP_READ) return;
    cur = __atomic_load_n(max, __ATOMIC_RELAXED);
    while (us > cur &&
           !__atomic_compare_exchange_n(max, &cur, us, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
    if (us > OPD_UFS_SLOW_US) {
        __atomic_fetch_add(op == OPD_UFS_OP_WRITE ? &st->write_slow : &st->sync_slow, 1u, __ATOMIC_RELAXED);
    }
}

// Limits the failure lines: a burst, then one per gap. `suppressed` receives the lines dropped since the last one. The
// caller serializes the calls.
static inline bool opd_ufs_log_allow(OpdUfsLogLimit *l, uint64_t now_us, uint32_t *suppressed) {
    if (l->burst < OPD_UFS_LOG_BURST) {
        l->burst++;
    } else if (now_us - l->last_us < OPD_UFS_LOG_GAP_US) {
        l->suppressed++;
        return false;
    }
    l->last_us = now_us;
    *suppressed = l->suppressed;
    l->suppressed = 0u;
    return true;
}

#ifdef __cplusplus
}
#endif

#endif /* OPD2515_UFS_QUEUE_H */
