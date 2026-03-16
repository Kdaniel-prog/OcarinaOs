/*
 * hal/ata.c — OcarinaOs ATA PIO disk driver
 *
 * Supports primary IDE channel only (master + slave).
 * Uses 28-bit LBA PIO mode — sufficient to read MBR/GPT on any disk ≤ 128 GB.
 *
 * QEMU usage: add  -drive file=disk.img,format=raw,if=ide
 * The drive appears as primary master; IDENTIFY fills in model + size.
 */

#include "ata.h"
#include "platform/serial.h"
#include <stdint.h>

/* ── ATA I/O port map (primary channel) ─────────────────────────────── */
#define ATA_DATA       0x1F0u   /* data register (16-bit reads/writes)  */
#define ATA_ERROR      0x1F1u   /* error register (read)                */
#define ATA_FEATURES   0x1F1u   /* features register (write)            */
#define ATA_SECCOUNT   0x1F2u   /* sector count                         */
#define ATA_LBA0       0x1F3u   /* LBA bits  0-7                        */
#define ATA_LBA1       0x1F4u   /* LBA bits  8-15                       */
#define ATA_LBA2       0x1F5u   /* LBA bits 16-23                       */
#define ATA_HEAD       0x1F6u   /* drive select + LBA bits 24-27        */
#define ATA_STATUS     0x1F7u   /* status register (read)               */
#define ATA_COMMAND    0x1F7u   /* command register (write)             */
#define ATA_ALTSTATUS  0x3F6u   /* alternate status (no interrupt clear)*/
#define ATA_DEVCTRL    0x3F6u   /* device control                       */

/* ATA status bits */
#define ATA_SR_BSY   0x80u
#define ATA_SR_DRDY  0x40u
#define ATA_SR_DRQ   0x08u
#define ATA_SR_ERR   0x01u

/* ATA commands */
#define ATA_CMD_IDENTIFY  0xECu
#define ATA_CMD_READ_PIO  0x20u
#define ATA_CMD_WRITE_PIO 0x30u

/* Drive select values */
#define ATA_DRIVE_MASTER  0xA0u
#define ATA_DRIVE_SLAVE   0xB0u

/* ── I/O helpers ─────────────────────────────────────────────────────── */
static inline void ata_outb(uint16_t port, uint8_t v){
    __asm__ volatile("outb %0,%1"::"a"(v),"Nd"(port));
}
static inline uint8_t ata_inb(uint16_t port){
    uint8_t v; __asm__ volatile("inb %1,%0":"=a"(v):"Nd"(port)); return v;
}
static inline uint16_t ata_inw(uint16_t port){
    uint16_t v; __asm__ volatile("inw %1,%0":"=a"(v):"Nd"(port)); return v;
}
static inline void ata_outw(uint16_t port, uint16_t v){
    __asm__ volatile("outw %0,%1"::"a"(v),"Nd"(port));
}

/* 400 ns delay — read alt-status 4 times (each ~100 ns at PCI bus speed) */
static void ata_delay(void){
    ata_inb(ATA_ALTSTATUS); ata_inb(ATA_ALTSTATUS);
    ata_inb(ATA_ALTSTATUS); ata_inb(ATA_ALTSTATUS);
}

/* Wait until BSY clears; returns status byte, or 0xFF on timeout */
static uint8_t ata_wait_bsy(void){
    for(int i = 0; i < 100000; i++){
        uint8_t s = ata_inb(ATA_STATUS);
        if(!(s & ATA_SR_BSY)) return s;
    }
    return 0xFFu;  /* timeout */
}

/* Wait until DRQ set; returns status byte, or 0xFF on timeout */
static uint8_t ata_wait_drq(void){
    for(int i = 0; i < 100000; i++){
        uint8_t s = ata_inb(ATA_STATUS);
        if(s & ATA_SR_ERR) return s;
        if(s & ATA_SR_DRQ) return s;
    }
    return 0xFFu;
}

/* ── Internal state ──────────────────────────────────────────────────── */
static ata_disk_t g_disks[2];
static int        g_ndisks     = 0;
static int        g_ata_inited = 0;  /* guard — IDENTIFY only runs once */

/* ── IDENTIFY ─────────────────────────────────────────────────────────── */
static int identify_drive(int slave, ata_disk_t *out)
{
    uint8_t sel = slave ? ATA_DRIVE_SLAVE : ATA_DRIVE_MASTER;

    /* Software reset */
    ata_outb(ATA_DEVCTRL, 0x04u);   /* SRST bit */
    ata_delay();
    ata_outb(ATA_DEVCTRL, 0x00u);   /* clear SRST */
    ata_delay();

    /* Select drive */
    ata_outb(ATA_HEAD, sel);
    ata_delay();

    /* Check if drive is present: status == 0 or 0xFF = absent */
    uint8_t st = ata_inb(ATA_STATUS);
    if(st == 0x00u || st == 0xFFu) return 0;

    /* Send IDENTIFY */
    ata_outb(ATA_SECCOUNT, 0);
    ata_outb(ATA_LBA0,     0);
    ata_outb(ATA_LBA1,     0);
    ata_outb(ATA_LBA2,     0);
    ata_outb(ATA_COMMAND, ATA_CMD_IDENTIFY);
    ata_delay();

    /* Poll until BSY clears */
    st = ata_wait_bsy();
    if(st == 0xFFu || (st & ATA_SR_ERR)) return 0;

    /* Check LBA1/LBA2 — non-ATA devices write non-zero here */
    if(ata_inb(ATA_LBA1) || ata_inb(ATA_LBA2)) return 0;

    /* Wait for DRQ */
    st = ata_wait_drq();
    if(st & ATA_SR_ERR) return 0;

    /* Read 256 words of IDENTIFY data */
    uint16_t id[256];
    for(int i = 0; i < 256; i++) id[i] = ata_inw(ATA_DATA);

    /* Model string: words 27-46, byte-swapped */
    int mi = 0;
    for(int w = 27; w <= 46; w++){
        out->model[mi++] = (char)(id[w] >> 8);
        out->model[mi++] = (char)(id[w] & 0xFF);
    }
    out->model[40] = '\0';
    /* Trim trailing spaces */
    for(int i = 39; i >= 0 && out->model[i] == ' '; i--) out->model[i] = '\0';

    /* LBA28 total sectors: word 60 (lo) + word 61 (hi) */
    out->lba28_sectors = ((uint32_t)id[61] << 16) | id[60];

    /* LBA48: word 83 bit 10 = LBA48 supported; sectors at words 100-103 */
    if(id[83] & (1u<<10)){
        out->lba48_sectors =
            ((uint64_t)id[103] << 48) | ((uint64_t)id[102] << 32) |
            ((uint64_t)id[101] << 16) | (uint64_t)id[100];
    } else {
        out->lba48_sectors = out->lba28_sectors;
    }

    out->present = 1;
    return 1;
}

/* ════════════════════════════════════════════════════════════════════════
 * Public API
 * ════════════════════════════════════════════════════════════════════════ */

int ata_init(void)
{
    if(g_ata_inited) return g_ndisks;  /* already done — return cached count */
    g_ata_inited = 1;
    g_ndisks = 0;
    for(int s = 0; s < 2; s++){
        g_disks[s].present = 0;
        if(identify_drive(s, &g_disks[s])){
            g_ndisks++;
            serial_puts("[ATA] drive "); serial_puts(s?"slave":"master");
            serial_puts(": "); serial_puts(g_disks[s].model); serial_puts("\n");
        }
    }
    if(g_ndisks == 0) serial_puts("[ATA] no drives detected\n");
    return g_ndisks;
}

int ata_disk_count(void){ return g_ndisks; }

int ata_get_disk(int idx, ata_disk_t *out){
    if(idx < 0 || idx > 1) return -1;
    *out = g_disks[idx];
    return 0;
}

int ata_read(int drive, uint32_t lba, uint8_t count, void *buf)
{
    if(drive < 0 || drive > 1 || !g_disks[drive].present) return -1;
    if(count == 0) return 0;

    uint8_t sel = (drive == 1 ? 0xF0u : 0xE0u) | (uint8_t)((lba >> 24) & 0x0Fu);

    ata_wait_bsy();
    ata_outb(ATA_HEAD,    sel);
    ata_outb(ATA_SECCOUNT,(uint8_t)count);
    ata_outb(ATA_LBA0,    (uint8_t)(lba));
    ata_outb(ATA_LBA1,    (uint8_t)(lba >>  8));
    ata_outb(ATA_LBA2,    (uint8_t)(lba >> 16));
    ata_outb(ATA_COMMAND, ATA_CMD_READ_PIO);

    uint16_t *p = (uint16_t *)buf;
    for(int s = 0; s < count; s++){
        uint8_t st = ata_wait_drq();
        if(st & ATA_SR_ERR) return -1;
        /* Read 256 words = 512 bytes */
        for(int i = 0; i < 256; i++) *p++ = ata_inw(ATA_DATA);
    }
    return 0;
}

int ata_write(int drive, uint32_t lba, uint8_t count, const void *buf)
{
    if(drive < 0 || drive > 1 || !g_disks[drive].present) return -1;
    if(count == 0) return 0;

    uint8_t sel = (drive == 1 ? 0xF0u : 0xE0u) | (uint8_t)((lba >> 24) & 0x0Fu);

    ata_wait_bsy();
    ata_outb(ATA_HEAD,     sel);
    ata_outb(ATA_SECCOUNT, (uint8_t)count);
    ata_outb(ATA_LBA0,     (uint8_t)(lba));
    ata_outb(ATA_LBA1,     (uint8_t)(lba >>  8));
    ata_outb(ATA_LBA2,     (uint8_t)(lba >> 16));
    ata_outb(ATA_COMMAND,  ATA_CMD_WRITE_PIO);

    const uint16_t *p = (const uint16_t *)buf;
    for(int s = 0; s < count; s++){
        uint8_t st = ata_wait_drq();
        if(st & ATA_SR_ERR) return -1;
        /* Write 256 words = 512 bytes */
        for(int i = 0; i < 256; i++) ata_outw(ATA_DATA, *p++);
        /* 400 ns flush + wait BSY to confirm write complete */
        ata_delay();
        ata_wait_bsy();
    }
    return 0;
}
