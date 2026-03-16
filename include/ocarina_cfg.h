/*
 * include/ocarina_cfg.h — OcarinaOs Persistent System Configuration
 *
 * One 512-byte sector written to the user's chosen partition during wizard
 * completion and read back on every subsequent boot.
 *
 * Location on disk:
 *   drive   = wz_config.disk_idx
 *   LBA     = wz_config.part_lba + OCARINA_CFG_LBA_OFFSET
 *
 * The magic number lets the boot loader scan all partitions quickly without
 * needing to know the file system type.
 */

#pragma once
#include <stdint.h>

/* ── Constants ──────────────────────────────────────────────────────────── */
#define OCARINA_CFG_MAGIC       0x4F434647u   /* "OCFG" little-endian      */
#define OCARINA_CFG_VERSION     1u
#define OCARINA_CFG_LBA_OFFSET  1u            /* sector 1 within partition  */

/* ── On-disk structure (exactly 512 bytes, packed) ───────────────────────── */
typedef struct __attribute__((packed)) {
    /* Header — 8 bytes */
    uint32_t magic;                 /* OCARINA_CFG_MAGIC                   */
    uint32_t version;               /* OCARINA_CFG_VERSION                 */

    /* Locale — 24 bytes */
    char     language[16];          /* "en", "de", "fr", …                 */
    char     kbd_layout[8];         /* "us", "hu", "de", "fr"              */

    /* Taskbar keyboard layouts — 24 bytes */
    int32_t  kb_active[4];          /* indices into kl[] (-1 = unused)     */
    int32_t  kb_nactive;            /* count of active layouts (1–4)       */
    int32_t  kb_default;            /* active[] index of the default       */

    /* Account — 64 bytes */
    char     username[64];

    /* Date & Time — 20 bytes */
    int32_t  year, month, day;
    int32_t  hour, minute;

    /* Sound — 8 bytes */
    int32_t  sound_vol;             /* 0–100                               */
    int32_t  sound_mute;            /* 0 or 1                              */

    /* Install target — 12 bytes */
    int32_t  disk_idx;              /* ATA drive index (0 or 1)            */
    int32_t  part_idx;              /* partition index on that drive       */
    uint32_t part_lba;              /* partition's first LBA               */

    /* Reserved padding — fills remainder to 512 bytes */
    uint8_t  _pad[512 - 8 - 24 - 24 - 64 - 20 - 8 - 12 - 4];

    /* Checksum — simple byte sum of all bytes before this field — 4 bytes */
    uint32_t checksum;
} ocarina_cfg_t;

/* Compile-time size check (will cause a compiler error if wrong) */
typedef char _cfg_size_check[(sizeof(ocarina_cfg_t) == 512) ? 1 : -1];

/* ── Helpers ─────────────────────────────────────────────────────────────── */

static inline uint32_t ocarina_cfg_checksum(const ocarina_cfg_t *c){
    const uint8_t *b = (const uint8_t *)c;
    uint32_t s = 0;
    /* Sum everything except the last 4 bytes (checksum field itself) */
    for(int i = 0; i < (int)(sizeof(ocarina_cfg_t) - 4); i++) s += b[i];
    return s;
}

static inline int ocarina_cfg_valid(const ocarina_cfg_t *c){
    return c->magic   == OCARINA_CFG_MAGIC
        && c->version == OCARINA_CFG_VERSION
        && c->checksum == ocarina_cfg_checksum(c);
}
