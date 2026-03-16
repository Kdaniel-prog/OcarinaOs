/*
 * hal/bluetooth.c — OcarinaOs Bluetooth HAL
 *
 * Probes PCI for Bluetooth controllers in two ways:
 *   1. PCI class 0x0E / subclass 0x00  (dedicated BT PCI card)
 *   2. Known Intel / Realtek / Broadcom vendor+device pairs
 *   3. UHCI USB host controllers — reads PORTSC registers to detect
 *      a device connected to the root hub (e.g. a USB BT dongle in QEMU
 *      via -device usb-ehci -device usb-bt-dongle).
 *
 * No HCI stack is implemented yet:
 *   bt_scan()  → 0 devices (hardware detected but no HCI inquiry)
 *   bt_pair()  → -1
 *
 * Call bt_has_adapter() to distinguish "no hardware" from "no devices".
 */

#include "bluetooth.h"
#include "platform/serial.h"
#include <stdint.h>

/* ── I/O port helpers ────────────────────────────────────────────────── */
#define PCI_CFG_ADDR 0xCF8u
#define PCI_CFG_DATA 0xCFCu

static inline void
bt_outl(uint16_t p, uint32_t v){ __asm__ volatile("outl %0,%1"::"a"(v),"Nd"(p)); }
static inline uint32_t
bt_inl(uint16_t p){ uint32_t v; __asm__ volatile("inl %1,%0":"=a"(v):"Nd"(p)); return v; }
static inline uint16_t
bt_inw(uint16_t p){ uint16_t v; __asm__ volatile("inw %1,%0":"=a"(v):"Nd"(p)); return v; }

static uint32_t pci_rd(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off)
{
    bt_outl((uint16_t)PCI_CFG_ADDR,
            0x80000000u | ((uint32_t)bus<<16) | ((uint32_t)dev<<11)
            | ((uint32_t)fn<<8) | (off & 0xFCu));
    return bt_inl((uint16_t)PCI_CFG_DATA);
}

/* ── Internal state ──────────────────────────────────────────────────── */
static int        g_present = 0;
static bt_state_t g_state   = BT_OFF;

/* ── Known Bluetooth PCI vendor/device pairs ─────────────────────────── */
static const struct { uint16_t vid, did; } known_bt[] = {
    /* Intel (embedded BT in combo WiFi+BT cards) */
    {0x8086,0x0189},{0x8086,0x07DC},{0x8086,0x0AAA},
    {0x8086,0x0026},{0x8086,0x0029},{0x8086,0x3E40},
    {0x8086,0x3D92},{0x8086,0x02F0},{0x8086,0x4DF0},
    {0x8086,0x06F0},{0x8086,0x34F0},{0x8086,0xA0F8},
    /* Realtek */
    {0x10EC,0xB723},{0x10EC,0xB822},{0x10EC,0xB82C},
    /* Broadcom */
    {0x14E4,0x4373},{0x14E4,0x4374},{0x14E4,0x4375},
    /* Qualcomm */
    {0x17CB,0x1101},{0x17CB,0x1103},
    /* Sentinel */
    {0,0}
};

/* UHCI register offsets (I/O space, relative to BAR4) */
#define UHCI_PORTSC1  0x10u
#define UHCI_PORTSC2  0x12u
#define UHCI_CS_BIT   0x0001u   /* Connect Status */

/* ── PCI + UHCI probe ────────────────────────────────────────────────── */
static int probe(void)
{
    uint16_t uhci_base[8];
    int uhci_cnt = 0;

    for (uint32_t b = 0; b < 8; b++) {
        for (uint32_t d = 0; d < 32; d++) {
            uint32_t id = pci_rd((uint8_t)b, (uint8_t)d, 0, 0);
            if ((id & 0xFFFFu) == 0xFFFFu) continue;

            uint32_t cr  = pci_rd((uint8_t)b, (uint8_t)d, 0, 8);
            uint8_t  cls  = (uint8_t)(cr >> 24);
            uint8_t  sub  = (uint8_t)(cr >> 16);
            uint8_t  prog = (uint8_t)(cr >>  8);

            /* 1. Dedicated BT PCI controller (class 0Eh / subclass 00h) */
            if (cls == 0x0Eu && sub == 0x00u) return 1;

            /* 2. Known vendor/device pair */
            uint16_t vid = (uint16_t)(id & 0xFFFFu);
            uint16_t did = (uint16_t)(id >> 16);
            for (int k = 0; known_bt[k].vid; k++)
                if (known_bt[k].vid == vid && known_bt[k].did == did)
                    return 1;

            /* 3. UHCI host controller — collect I/O base for port check */
            if (cls == 0x0Cu && sub == 0x03u && prog == 0x00u
                    && uhci_cnt < 8) {
                /* BAR4 (offset 0x20) holds the I/O base for UHCI */
                uint32_t bar4 = pci_rd((uint8_t)b, (uint8_t)d, 0, 0x20u);
                if ((bar4 & 1u) && (bar4 & ~0x1Fu))
                    uhci_base[uhci_cnt++] = (uint16_t)(bar4 & ~0x1Fu);
            }
        }
    }

    /* Check UHCI root-hub port status: if anything is plugged in, assume BT dongle */
    for (int i = 0; i < uhci_cnt; i++) {
        uint16_t ps1 = bt_inw((uint16_t)(uhci_base[i] + UHCI_PORTSC1));
        uint16_t ps2 = bt_inw((uint16_t)(uhci_base[i] + UHCI_PORTSC2));
        if ((ps1 & UHCI_CS_BIT) || (ps2 & UHCI_CS_BIT))
            return 1;   /* device connected to root hub */
    }

    return 0;
}

/* ════════════════════════════════════════════════════════════════════════
 * Public API
 * ════════════════════════════════════════════════════════════════════════ */

int bt_has_adapter(void) { return g_present; }

int bt_init(void)
{
    g_present = probe();
    if (g_present) {
        serial_puts("[BT] adapter detected\n");
        g_state = BT_ON;
    } else {
        serial_puts("[BT] no adapter found\n");
        g_state = BT_OFF;
    }
    return g_present ? 0 : -1;
}

int bt_scan(bt_dev_t *out, int max)
{
    (void)out; (void)max;
    if (!g_present) { serial_puts("[BT] scan: no adapter\n"); return -1; }
    /* HCI inquiry not yet implemented — 0 devices */
    serial_puts("[BT] scan: adapter present, no HCI stack yet\n");
    g_state = BT_SCANNING;
    g_state = BT_ON;
    return 0;
}

int bt_pair(const char *addr)
{
    (void)addr;
    if (!g_present) return -1;
    serial_puts("[BT] pair: no HCI stack yet\n");
    return -1;
}

int bt_unpair(const char *addr)
{
    (void)addr;
    return -1;
}

bt_state_t bt_status(void) { return g_state; }
