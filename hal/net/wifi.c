/*
 * hal/wifi.c — OcarinaOs Wi-Fi HAL
 *
 * Probes PCI for a wireless network adapter (PCI class 0x02/subclass 0x80,
 * plus a vendor/device table for chips that mislabel their class bytes).
 *
 * No 802.11 management stack is implemented yet:
 *   wifi_scan()    → 0 networks (hardware detected but no 802.11 TX/RX)
 *   wifi_connect() → -1 (no association logic)
 *
 * Call wifi_has_adapter() to distinguish "no hardware" from "no networks".
 * When real drivers are ready, replace wifi_scan() / wifi_connect() only —
 * the init / probe logic stays.
 */

#include "wifi.h"
#include "platform/serial.h"
#include <stdint.h>

/* ── I/O port helpers (same pattern as virtio_gpu.c) ─────────────────── */
#define PCI_CFG_ADDR 0xCF8u
#define PCI_CFG_DATA 0xCFCu

static inline void
wf_outl(uint16_t p, uint32_t v) { __asm__ volatile("outl %0,%1"::"a"(v),"Nd"(p)); }
static inline uint32_t
wf_inl(uint16_t p) { uint32_t v; __asm__ volatile("inl %1,%0":"=a"(v):"Nd"(p)); return v; }

static uint32_t pci_rd(uint8_t bus, uint8_t dev, uint8_t off)
{
    wf_outl((uint16_t)PCI_CFG_ADDR,
            0x80000000u | ((uint32_t)bus<<16) | ((uint32_t)dev<<11) | (off & 0xFCu));
    return wf_inl((uint16_t)PCI_CFG_DATA);
}

/* ── Internal state ──────────────────────────────────────────────────── */
static int          g_present = 0;
static wifi_state_t g_state   = WIFI_DISCONNECTED;
static char         g_ssid[64] = "";

/* ── Helpers ─────────────────────────────────────────────────────────── */
static void wf_scopy(char *d, const char *s, int max)
{
    int i = 0; while (i < max-1 && s[i]) { d[i] = s[i]; i++; } d[i] = 0;
}

/* ── PCI vendor/device table for chips that mis-report their class ──── */
static const struct { uint16_t vid, did; } known_wifi[] = {
    /* Intel Centrino / Wireless-N / AX series */
    {0x8086,0x0082},{0x8086,0x0085},{0x8086,0x008A},{0x8086,0x008B},
    {0x8086,0x0090},{0x8086,0x0091},{0x8086,0x08AE},{0x8086,0x08AF},
    {0x8086,0x08B1},{0x8086,0x08B2},{0x8086,0x08B3},{0x8086,0x08B4},
    {0x8086,0x24F3},{0x8086,0x24F4},{0x8086,0x24FD},{0x8086,0x24FB},
    {0x8086,0x2526},{0x8086,0x2723},{0x8086,0x2725},{0x8086,0x7A70},
    {0x8086,0xA0F0},{0x8086,0x54F0},{0x8086,0x7E40},{0x8086,0x4DF0},
    /* Atheros / Qualcomm QCA */
    {0x168C,0x0032},{0x168C,0x0033},{0x168C,0x0034},{0x168C,0x003C},
    {0x168C,0x0042},{0x168C,0x0046},{0x168C,0x003E},
    /* Realtek */
    {0x10EC,0x8821},{0x10EC,0x8822},{0x10EC,0xC821},{0x10EC,0xB822},
    {0x10EC,0x8852},{0x10EC,0xA85A},
    /* Broadcom */
    {0x14E4,0x4311},{0x14E4,0x4312},{0x14E4,0x4315},{0x14E4,0x432B},
    {0x14E4,0x4353},{0x14E4,0x4357},{0x14E4,0x4359},{0x14E4,0x43A0},
    {0x14E4,0x43BA},{0x14E4,0x43BC},
    /* MediaTek */
    {0x14C3,0x7961},{0x14C3,0x0608},{0x14C3,0x7922},
    /* Sentinel */
    {0,0}
};

/* ── PCI probe ───────────────────────────────────────────────────────── */
static int probe(void)
{
    for (uint32_t b = 0; b < 8; b++) {
        for (uint32_t d = 0; d < 32; d++) {
            uint32_t id = pci_rd((uint8_t)b, (uint8_t)d, 0);
            if ((id & 0xFFFFu) == 0xFFFFu) continue;       /* slot empty */
            uint32_t cr = pci_rd((uint8_t)b, (uint8_t)d, 8);
            uint8_t cls = (uint8_t)(cr >> 24);
            uint8_t sub = (uint8_t)(cr >> 16);
            /* PCI class 02h/80h = Network / Wireless */
            if (cls == 0x02u && sub == 0x80u) return 1;
            /* Vendor/device fallback */
            uint16_t vid = (uint16_t)(id & 0xFFFFu);
            uint16_t did = (uint16_t)(id >> 16);
            for (int k = 0; known_wifi[k].vid; k++)
                if (known_wifi[k].vid == vid && known_wifi[k].did == did)
                    return 1;
        }
    }
    return 0;
}

/* ════════════════════════════════════════════════════════════════════════
 * Public API
 * ════════════════════════════════════════════════════════════════════════ */

int wifi_has_adapter(void) { return g_present; }

int wifi_init(void)
{
    g_state    = WIFI_DISCONNECTED;
    g_ssid[0]  = 0;
    g_present  = probe();
    serial_puts(g_present ? "[WiFi] adapter detected\n"
                          : "[WiFi] no adapter found\n");
    return g_present ? 0 : -1;
}

int wifi_scan(wifi_net_t *out, int max)
{
    (void)out; (void)max;
    if (!g_present) { serial_puts("[WiFi] scan: no adapter\n"); return -1; }
    /* 802.11 management not yet implemented — no networks returned */
    serial_puts("[WiFi] scan: adapter present, no 802.11 stack yet\n");
    return 0;
}

int wifi_connect(const char *ssid, const char *password)
{
    (void)password;
    if (!g_present) return -1;
    serial_puts("[WiFi] connect: no 802.11 stack yet\n");
    (void)ssid;
    return -1;
}

void wifi_disconnect(void)
{
    g_state   = WIFI_DISCONNECTED;
    g_ssid[0] = 0;
}

wifi_state_t wifi_status(void) { return g_state; }

int wifi_get_ssid(char *buf, int max)
{
    if (g_state != WIFI_CONNECTED) return -1;
    wf_scopy(buf, g_ssid, max);
    return 0;
}
