/*
 * hal/wifi.c — OcarinaOs Wi-Fi HAL implementation
 *
 * This file contains stub implementations that you replace with real
 * driver calls once your 802.11 driver is ready.
 *
 * Stub behaviour:
 *   wifi_scan()    → returns 3 fake networks so the wizard UI is testable
 *   wifi_connect() → always succeeds (returns 0)
 *   everything else → no-op / sensible defaults
 *
 * To port to real hardware:
 *   1. Replace wifi_init() with your NIC power-on / PCI probe sequence.
 *   2. Replace wifi_scan() with a call into your 802.11 management layer.
 *   3. Replace wifi_connect() with your WPA handshake routine.
 *   4. Keep the function signatures identical — setup_wizard.c won't change.
 */

#include "wifi.h"
#include "serial.h"   /* serial_puts() for debug output */

/* ── Internal state ─────────────────────────────────────────────────────── */
static wifi_state_t g_wifi_state = WIFI_DISCONNECTED;
static char         g_wifi_ssid[64] = "";

/* ── Helpers ─────────────────────────────────────────────────────────────── */
static void wf_scopy(char *d, const char *s, int max){
    int i=0; while(i<max-1&&s[i]){d[i]=s[i];i++;} d[i]=0;
}

/* ════════════════════════════════════════════════════════════════════════════
 * Public API
 * ════════════════════════════════════════════════════════════════════════════ */

int wifi_init(void){
    serial_puts("[WiFi] init\n");
    g_wifi_state = WIFI_DISCONNECTED;
    g_wifi_ssid[0] = 0;
    /*
     * TODO: probe PCI/USB for 802.11 adapter,
     *       map MMIO registers, reset NIC firmware.
     */
    return 0;   /* 0 = adapter found (stub always succeeds) */
}

int wifi_scan(wifi_net_t *out, int max){
    serial_puts("[WiFi] scan\n");
    if(!out || max<=0) return 0;

    /*
     * TODO: issue a scan request to the firmware, wait for
     *       scan-complete interrupt, iterate beacon/probe-response frames.
     *
     * Stub returns three hard-coded networks for UI testing.
     */
    static const wifi_net_t stub_nets[] = {
        { "HomeNetwork_5G",   4, 1, "AA:BB:CC:DD:EE:01" },
        { "CoffeeShop_Free",  3, 0, "AA:BB:CC:DD:EE:02" },
        { "Neighbor_2.4G",    2, 1, "AA:BB:CC:DD:EE:03" },
        { "OldRouter",        1, 1, "AA:BB:CC:DD:EE:04" },
    };
    int n = (int)(sizeof(stub_nets)/sizeof(stub_nets[0]));
    if(n > max) n = max;
    for(int i=0;i<n;i++) out[i] = stub_nets[i];
    return n;
}

int wifi_connect(const char *ssid, const char *password){
    serial_puts("[WiFi] connect -> ");
    serial_puts(ssid);
    serial_puts("\n");

    /*
     * TODO: send Association Request, run WPA2-PSK 4-way handshake,
     *       obtain DHCP lease.  Return -1 on any failure.
     */
    (void)password;

    g_wifi_state = WIFI_CONNECTED;
    wf_scopy(g_wifi_ssid, ssid, 64);
    return 0;   /* stub always succeeds */
}

void wifi_disconnect(void){
    serial_puts("[WiFi] disconnect\n");
    g_wifi_state = WIFI_DISCONNECTED;
    g_wifi_ssid[0] = 0;
    /* TODO: send Disassociation frame, power-down radio if desired */
}

wifi_state_t wifi_status(void){
    return g_wifi_state;
}

int wifi_get_ssid(char *buf, int max){
    if(g_wifi_state != WIFI_CONNECTED) return -1;
    wf_scopy(buf, g_wifi_ssid, max);
    return 0;
}