#pragma once
/*
 * hal/bluetooth.h — OcarinaOs Bluetooth Hardware Abstraction Layer
 *
 * Mirrors the pattern of hal/kbd.h.
 * The implementation (bluetooth.c) talks to your HCI/USB BT controller;
 * these headers just define the contract used by setup_wizard.c.
 */

#include <stdint.h>

/* ── Bluetooth device descriptor ────────────────────────────────────────── */
typedef struct {
    char name[64];      /* friendly device name, null-terminated          */
    char addr[18];      /* "AA:BB:CC:DD:EE:FF" null-terminated BD_ADDR    */
    char type[16];      /* human-readable class: "Headphones", "Keyboard",
                           "Mouse", "Phone", "Speaker", "Unknown"          */
    int  paired;        /* 1 = already bonded, 0 = not paired              */
    int  rssi;          /* signal strength dBm (negative), 0 if unknown    */
} bt_dev_t;

/* ── Adapter state ───────────────────────────────────────────────────────── */
typedef enum {
    BT_OFF = 0,
    BT_ON,
    BT_SCANNING,
    BT_PAIRING,
} bt_state_t;

/* ── API ─────────────────────────────────────────────────────────────────── */

/*
 * bt_init()
 *   Power on and reset the Bluetooth controller.
 *   Call once before any other bt_* function.
 *   Returns 0 on success, -1 if no controller found.
 */
/* Returns 1 if a Bluetooth adapter was found during bt_init(), 0 otherwise. */
int bt_has_adapter(void);

int bt_init(void);

/*
 * bt_scan(out, max)
 *   Perform an inquiry scan (classic BT) and/or LE advertisement scan.
 *   Fills `out` with up to `max` devices found.
 *   Blocks until the scan window closes (typically ~5 s).
 *   Returns the number of devices found, or -1 on error.
 */
int bt_scan(bt_dev_t *out, int max);

/*
 * bt_pair(addr)
 *   Initiate pairing with the device at `addr` (BD_ADDR string).
 *   For BT Classic this starts SSP/PIN exchange.
 *   For BT LE this starts the SMP pairing procedure.
 *   Blocks until pairing completes or times out (~15 s).
 *   Returns 0 on success, -1 on failure.
 */
int bt_pair(const char *addr);

/*
 * bt_unpair(addr)
 *   Remove bond information for `addr`.
 *   Returns 0 on success, -1 if addr was not bonded.
 */
int bt_unpair(const char *addr);

/*
 * bt_status()
 *   Query the current adapter state without blocking.
 */
bt_state_t bt_status(void);