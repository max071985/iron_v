/*
 * src/nvs.h
 *
 * Non-Volatile Storage (NVS) & Golden Master Seal Subsystem
 * Espressif ESP32-C6 RISC-V SoC Bare-Metal Kernel Runtime
 *
 * Implements persistent, CRC32-verified key-value storage and the golden master integrity audit.
 *
 * Commits rotate over the first NVS_SECTOR_COUNT 4 KB sectors of the 448 KB partition at 0x00790000,
 * so a power cut leaves either the old or the new store, and each sector sees one erase in
 * NVS_SECTOR_COUNT commits. Boot erases nothing; a settings change erases one sector. After a
 * deletion, a changed password or nvs_erase_all(), nvs_tick() also erases every other used sector,
 * one per call (an interrupted pass resumes at the next boot), so no old copy of the value remains.
 * nvs_tick() limits how often it writes and erases (NVS_COMMIT_BURST, NVS_SCRUB_BURST).
 *
 * Downgrading: firmware from before the rotation reads only the first sector (or the first two) and
 * may find no settings or old ones; Wi-Fi may have to be set up again. Upgrading once more can bring
 * back the settings saved before the downgrade, not those made with the older firmware.
 *
 * "boot_count" is counted in RAM at each nvs_init() and saved only along with a real change: it is
 * 1 + the value in the last saved copy, not the number of boots since the board was first used.
 */

#ifndef IRONV_NVS_H
#define IRONV_NVS_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Return Status Codes */
typedef enum {
    NVS_OK                      =  0,
    NVS_ERR_NOT_FOUND           = -1,
    NVS_ERR_INVALID_PARAM       = -2,
    NVS_ERR_FLASH_IO            = -3,
    NVS_ERR_FULL                = -4,
    NVS_ERR_CORRUPT             = -5
} nvs_status_t;

/* Value Data Types */
typedef enum {
    NVS_TYPE_RAW                = 0,
    NVS_TYPE_U32                = 1,
    NVS_TYPE_STR                = 2,
    NVS_TYPE_BLOB               = 3
} nvs_type_t;

/* Geometry & Limits Constants */
#define NVS_FLASH_BASE_OFFSET   (0x00790000U)  /* 448 KB NVS partition origin */
#define NVS_FLASH_SECTOR_SIZE   (0x00001000U)  /* 4 KB sector size */
#define NVS_FLASH_TOTAL_SIZE    (0x00070000U)  /* 448 KB total partition size */
#define NVS_SECTOR_COUNT        (32U)          /* sectors the commits rotate over */
#define NVS_MAX_ENTRIES         (32U)          /* Max active key-value pairs */
#define NVS_KEY_MAX_LEN         (32U)          /* Max key length including null */
#define NVS_VAL_MAX_LEN         (64U)          /* Max value payload length */

#define NVS_MAGIC               (0x49524E56U)  /* "IRNV" - Iron NVS */
#define NVS_SECTOR_MAGIC        (0x4E565331U)  /* "NVS1" */
#define NVS_FLAG_VALID          (0x01U)
#define NVS_FLAG_DELETED        (0x00U)

/* A failed commit is retried after this delay, doubling up to the maximum */
#define NVS_RETRY_MIN_US        (5000000ULL)
#define NVS_RETRY_MAX_US        (3600000000ULL)

/* Golden Master Seal Constants */
/* Deferred commits (REV-16): a sector rewrite erases with interrupts off for ~25 ms; never while
 * the gate (provisioning: a Wi-Fi join in flight) is busy, unless a change has waited this long */
#define NVS_COMMIT_MAX_HOLD_US  (60000000ULL)

/* Flash wear limits of nvs_tick(), so that no caller (a request repeated over the network) can wear
 * the sectors out. Commits: NVS_COMMIT_BURST at once, then one per NVS_COMMIT_REFILL_US; a change
 * that has to wait stays in RAM and the last value wins. Passes that erase the older copies:
 * NVS_SCRUB_BURST at once, then one per NVS_SCRUB_INTERVAL_US. Worst case per sector and day:
 * 1440 commits / 32 sectors = 45 erases, plus one for each of 4 passes = 49, so 100,000 erases
 * last 2040 days, about 5.6 years of non-stop changes. A restart refills both buckets.
 * nvs_commit(), nvs_erase_all() and snapshot restore write at once and are not counted: only the
 * serial console reaches them. */
#define NVS_COMMIT_BURST        (8U)
#define NVS_COMMIT_REFILL_US    (60000000ULL)
#define NVS_SCRUB_BURST         (2U)
#define NVS_SCRUB_INTERVAL_US   (21600000000ULL)   /* 6 hours */

#define GOLDEN_MASTER_MAGIC     (0x5A5A5A5AU)  /* Golden Seal Verification Marker */

/* Packed Key-Value Entry Structure */
typedef struct __attribute__((packed, aligned(4))) {
    uint32_t magic;                    /* NVS_MAGIC */
    uint8_t  key[NVS_KEY_MAX_LEN];     /* Key name string */
    uint16_t val_len;                  /* Byte length of value */
    uint8_t  type;                     /* nvs_type_t */
    uint8_t  flags;                    /* NVS_FLAG_VALID or NVS_FLAG_DELETED */
    uint8_t  val[NVS_VAL_MAX_LEN];     /* Payload */
    uint32_t crc32;                    /* IEEE 802.3 CRC32 over magic through val */
} nvs_entry_t;

/* Telemetry & Statistics */
typedef struct {
    uint32_t total_keys;
    uint32_t used_bytes;
    uint32_t free_bytes;
    uint32_t reads_count;
    uint32_t writes_count;
    uint32_t erases_count;
    uint32_t commits_count;            /* sector rewrites */
    uint32_t commits_skipped;          /* pending changes that matched the sector (nothing written) */
    uint32_t commits_forced;           /* written while the gate was busy (NVS_COMMIT_MAX_HOLD_US) */
    uint32_t commit_max_hold_us;       /* longest time a change waited for its commit */
    uint32_t commits_failed;           /* erase/write/verify errors; the change stays pending */
} nvs_stats_t;

/* Golden Master System Health & Sealing Audit Report */
typedef struct {
    bool     memory_cartography_ok;
    bool     watchdogs_ok;
    bool     efuse_security_ok;
    bool     rf_coexistence_ok;
    bool     ota_partitions_ok;
    bool     nvs_storage_ok;
    uint32_t golden_seal_magic;        /* GOLDEN_MASTER_MAGIC (0x5A5A5A5A) */
    uint32_t total_assertions_passed;
} golden_master_report_t;

/* Public NVS Management APIs */
nvs_status_t nvs_init(void);
nvs_status_t nvs_set_u32(const char *key, uint32_t val);
nvs_status_t nvs_get_u32(const char *key, uint32_t *out_val);
nvs_status_t nvs_set_str(const char *key, const char *val);
nvs_status_t nvs_get_str(const char *key, char *out_val, size_t max_len);
nvs_status_t nvs_set_blob(const char *key, const void *val, size_t len);
nvs_status_t nvs_get_blob(const char *key, void *out_val, size_t max_len, size_t *out_len);
nvs_status_t nvs_erase_key(const char *key);
nvs_status_t nvs_erase_all(void);
nvs_status_t nvs_get_stats(nvs_stats_t *out_stats);

/* nvs_init() returns NVS_ERR_FLASH_IO if a sector could not be read; nothing is written until a
 * later nvs_init() reads them all.
 * Setters and nvs_erase_key() change the RAM copy; the sector is rewritten by nvs_tick() when the
 * commit gate is not busy and the wear limit allows it, or by nvs_commit() now. nvs_erase_all() and
 * snapshot restore commit at once. */
typedef bool (*nvs_commit_gate_t)(void);   /* true: do not erase flash now */
nvs_status_t nvs_commit(void);
void         nvs_tick(uint64_t now_us);
void         nvs_set_commit_gate(nvs_commit_gate_t gate);
bool         nvs_commit_pending(void);

/* Whole-store snapshot. The self-test saves the store before tests that write
 * NVS and restores it afterwards; restore rewrites the sector only if the
 * contents differ, so an unchanged store costs no flash wear. */
typedef struct {
    nvs_entry_t entries[NVS_MAX_ENTRIES];
    uint32_t    count;
} nvs_snapshot_t;

nvs_status_t nvs_snapshot_save(nvs_snapshot_t *out_snap);
nvs_status_t nvs_snapshot_restore(const nvs_snapshot_t *snap, bool *out_rewritten);
/* true if the live store holds exactly the snapshot's entries */
bool         nvs_snapshot_matches(const nvs_snapshot_t *snap);

/* Flash XIP Diagnostic Visualizers */
void nvs_print_stats(void);
void nvs_print_keys(void);
/* Keys ending in NVS_SECRET_KEY_SUFFIX hold passwords: the console shows NVS_SECRET_MASK instead */
#define NVS_SECRET_KEY_SUFFIX   "_pass"
#define NVS_SECRET_MASK         "********"
bool nvs_key_is_secret(const char *key);

/* Golden Master System Health & Sealing Audit */
bool golden_master_verify(golden_master_report_t *out_report);
void golden_master_print_report(void);

/* Host Mock Interfaces */
#if !defined(__riscv)
typedef enum {
    NVS_MOCK_READ = 0,
    NVS_MOCK_WRITE,
    NVS_MOCK_ERASE,
    NVS_MOCK_OP_COUNT
} nvs_mock_op_t;

void     nvs_mock_reset(void);                              /* blank flash */
void     nvs_mock_reboot(void);                             /* keeps flash, clears faults */
uint8_t *nvs_mock_sector(uint32_t index);                   /* index < NVS_SECTOR_COUNT */
/* Power fails after `budget` units (one per sector erase, one per byte written) */
void     nvs_mock_power_cut(uint32_t budget);
/* Operations of this kind fail after `after` more successful ones, until cleared */
void     nvs_mock_fail(nvs_mock_op_t op, uint32_t after);
void     nvs_mock_clear_faults(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* IRONV_NVS_H */
