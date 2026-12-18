/*
 * kernel/drivers/gpu/bga/bga.c — Bochs Display Adapter (BGA / VBE Dispi) driver
 *
 * The BGA extension is accessed through two 16-bit I/O ports:
 *
 *   0x01CE  —  index register  (write the register number here)
 *   0x01CF  —  data  register  (read / write the value)
 *
 * Registers used:
 *   0  ID     – read: 0xB0C0–0xB0C5 when BGA is present
 *   1  XRES   – horizontal resolution (pixels)
 *   2  YRES   – vertical   resolution (pixels)
 *   3  BPP    – bits-per-pixel (we always use 32)
 *   4  ENABLE – 0 = disabled, 1 = enabled, 0x40 = enable LFB
 *
 * To change mode:
 *   1. Write DISABLED   to ENABLE  (stop the current mode)
 *   2. Write new XRES / YRES / BPP
 *   3. Write ENABLED|LFB_ENABLED to ENABLE
 *
 * The physical address of the linear frame buffer (BAR0 of PCI 1234:1111)
 * does NOT change between mode changes, so Limine's framebuffer pointer
 * remains valid — only the width, height, and pitch change.
 */

#include "bga.h"
#include <stdint.h>

/* ── I/O port addresses ──────────────────────────────────────────────────── */
#define BGA_IDX  0x01CE
#define BGA_DATA 0x01CF

/* ── BGA register indices ────────────────────────────────────────────────── */
#define VBE_DISPI_INDEX_ID      0
#define VBE_DISPI_INDEX_XRES    1
#define VBE_DISPI_INDEX_YRES    2
#define VBE_DISPI_INDEX_BPP     3
#define VBE_DISPI_INDEX_ENABLE  4

/* ── ENABLE flags ────────────────────────────────────────────────────────── */
#define VBE_DISPI_DISABLED     0x00
#define VBE_DISPI_ENABLED      0x01
#define VBE_DISPI_LFB_ENABLED  0x40   /* use the linear (flat) framebuffer */

/* ── Low-level register access ───────────────────────────────────────────── */

static inline void bga_write(uint16_t reg, uint16_t val)
{
    __asm__ volatile("outw %0,%1" :: "a"(reg), "Nd"((uint16_t)BGA_IDX));
    __asm__ volatile("outw %0,%1" :: "a"(val), "Nd"((uint16_t)BGA_DATA));
}

static inline uint16_t bga_read(uint16_t reg)
{
    uint16_t v;
    __asm__ volatile("outw %0,%1" :: "a"(reg), "Nd"((uint16_t)BGA_IDX));
    __asm__ volatile("inw  %1,%0" :  "=a"(v) :  "Nd"((uint16_t)BGA_DATA));
    return v;
}

/* ── Public API ──────────────────────────────────────────────────────────── */

#define VBE_DISPI_INDEX_VIRTUAL_WIDTH 6
#define VBE_DISPI_NOCLEARMEM          0x80
#define BGA_SAVED_REGISTERS           (VBE_DISPI_INDEX_VIRTUAL_WIDTH + 1)

static uint16_t saved_registers[BGA_SAVED_REGISTERS];   /* ID, XRES, YRES, BPP, ENABLE, BANK, VIRT_WIDTH */

static int bga_present(void) {
    uint16_t id = bga_read(VBE_DISPI_INDEX_ID);
    return id >= 0xB0C0 && id <= 0xB0C5;
}

void bga_suspend(void) {
    saved_registers[VBE_DISPI_INDEX_ENABLE] = 0;
    if (!bga_present()) return;
    for (uint16_t index = VBE_DISPI_INDEX_XRES; index < BGA_SAVED_REGISTERS; index++) saved_registers[index] = bga_read(index);
}

/* The mode comes back without clearing video memory, so the last frame stays until the next redraw. */
void bga_resume(void) {
    if (!(saved_registers[VBE_DISPI_INDEX_ENABLE] & VBE_DISPI_ENABLED) || !bga_present()) return;
    bga_write(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_DISABLED);
    for (uint16_t index = VBE_DISPI_INDEX_XRES; index < BGA_SAVED_REGISTERS; index++)
        if (index != VBE_DISPI_INDEX_ENABLE) bga_write(index, saved_registers[index]);
    bga_write(VBE_DISPI_INDEX_ENABLE, saved_registers[VBE_DISPI_INDEX_ENABLE] | VBE_DISPI_NOCLEARMEM);
}

int bga_try_set_mode(int w, int h)
{
    /* Verify BGA is present by checking the ID register.
     * Valid IDs: 0xB0C0 (BGA version 0) … 0xB0C5 (BGA version 5). */
    uint16_t id = bga_read(VBE_DISPI_INDEX_ID);
    if (id < 0xB0C0 || id > 0xB0C5)
        return 0;   /* BGA extension not present on this device */

    /* Switch mode:  disable → set params → re-enable with LFB */
    bga_write(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_DISABLED);
    bga_write(VBE_DISPI_INDEX_XRES,   (uint16_t)w);
    bga_write(VBE_DISPI_INDEX_YRES,   (uint16_t)h);
    bga_write(VBE_DISPI_INDEX_BPP,    32);
    bga_write(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_ENABLED | VBE_DISPI_LFB_ENABLED);

    return 1;
}
