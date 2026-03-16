#pragma once
/*
 * hal/wifi.h — OcarinaOs Wi-Fi Hardware Abstraction Layer
 *
 * Mirrors the pattern of hal/kbd.h / hal/kbd_layout.h.
 * The implementation (wifi.c) talks to whatever 802.11 driver
 * your kernel exposes; these headers just define the contract.
 */

#include <stdint.h>

/* ── Wi-Fi network descriptor ───────────────────────────────────────────── */
typedef struct {
    char ssid[64];      /* null-terminated network name                  */
    int  signal;        /* signal strength 0 (none) – 4 (excellent)      */
    int  secured;       /* 1 = WPA/WPA2 password required, 0 = open      */
    char bssid[18];     /* "AA:BB:CC:DD:EE:FF" null-terminated, optional */
} wifi_net_t;

/* ── Connection state (returned by wifi_status()) ───────────────────────── */
typedef enum {
    WIFI_DISCONNECTED = 0,
    WIFI_CONNECTING,
    WIFI_CONNECTED,
    WIFI_ERROR,
} wifi_state_t;

/* ── API ─────────────────────────────────────────────────────────────────── */

/*
 * wifi_init()
 *   Initialise the Wi-Fi subsystem (power on adapter, reset state).
 *   Call once before any other wifi_* function.
 *   Returns 0 on success, -1 if no adapter found.
 */
/* Returns 1 if a wireless adapter was found during wifi_init(), 0 otherwise. */
int wifi_has_adapter(void);

int wifi_init(void);

/*
 * wifi_scan(out, max)
 *   Perform a passive scan and fill `out` with up to `max` networks.
 *   Blocks until the scan completes (typically < 2 s).
 *   Returns the number of networks found, or -1 on error.
 */
int wifi_scan(wifi_net_t *out, int max);

/*
 * wifi_connect(ssid, password)
 *   Attempt to associate with `ssid`.
 *   Pass an empty string "" for `password` if the network is open.
 *   Blocks until connected or timeout (~10 s).
 *   Returns 0 on success, -1 on failure (wrong password, out of range, etc.)
 */
int wifi_connect(const char *ssid, const char *password);

/*
 * wifi_disconnect()
 *   Drop the current association.
 */
void wifi_disconnect(void);

/*
 * wifi_status()
 *   Query current connection state without blocking.
 */
wifi_state_t wifi_status(void);

/*
 * wifi_get_ssid(buf, max)
 *   Copy the SSID of the currently connected network into `buf`.
 *   Returns 0 if connected, -1 if not connected.
 */
int wifi_get_ssid(char *buf, int max);