#pragma once
/*
 * hal/lan.h — OcarinaOs Wired Ethernet (LAN) Hardware Abstraction Layer
 *
 * Same pattern as hal/wifi.h and hal/bluetooth.h.
 * Implementation lives in lan.c.
 */

#include <stdint.h>

/* ── Link / adapter descriptor ──────────────────────────────────────────── */
typedef struct {
    char iface[16];     /* interface name  e.g. "eth0"                   */
    char mac[18];       /* "AA:BB:CC:DD:EE:FF" null-terminated            */
    int  link_up;       /* 1 = cable detected and link negotiated         */
    int  speed_mbps;    /* 10 / 100 / 1000 / 2500 / 0 if unknown         */
    int  duplex_full;   /* 1 = full-duplex, 0 = half                      */
} lan_adapter_t;

/* ── IP configuration modes ─────────────────────────────────────────────── */
typedef enum {
    LAN_IP_DHCP   = 0,  /* obtain address automatically (default)        */
    LAN_IP_STATIC = 1,  /* user-supplied address / mask / gateway / DNS  */
    LAN_IP_NONE   = 2,  /* no IP configured (raw Ethernet only)          */
} lan_ip_mode_t;

/* ── Static IP descriptor (used when mode == LAN_IP_STATIC) ────────────── */
typedef struct {
    char ip[16];        /* "192.168.1.100"   */
    char mask[16];      /* "255.255.255.0"   */
    char gateway[16];   /* "192.168.1.1"     */
    char dns1[16];      /* primary DNS       */
    char dns2[16];      /* secondary DNS     */
} lan_static_cfg_t;

/* ── Connection state ───────────────────────────────────────────────────── */
typedef enum {
    LAN_DISCONNECTED = 0,
    LAN_LINK_UP,        /* physical link established, no IP yet          */
    LAN_CONFIGURING,    /* DHCP in progress / static being applied       */
    LAN_CONNECTED,      /* IP address obtained, ready to route           */
    LAN_ERROR,
} lan_state_t;

/* ── API ─────────────────────────────────────────────────────────────────── */

/*
 * lan_init()
 *   Probe PCI/PCIe for Ethernet controllers, reset NICs.
 *   Returns 0 if at least one adapter found, -1 if none.
 */
int lan_init(void);

/*
 * lan_get_adapter(out)
 *   Fill *out with info about the primary (first) adapter.
 *   Returns 0 on success, -1 if no adapter present.
 */
int lan_get_adapter(lan_adapter_t *out);

/*
 * lan_configure(mode, static_cfg)
 *   Apply IP configuration.
 *   `static_cfg` is ignored when mode == LAN_IP_DHCP or LAN_IP_NONE.
 *   Blocks until DHCP completes or times out (~8 s).
 *   Returns 0 on success, -1 on failure.
 */
int lan_configure(lan_ip_mode_t mode, const lan_static_cfg_t *static_cfg);

/*
 * lan_get_ip(buf, max)
 *   Copy the current IPv4 address string into buf.
 *   Returns 0 if connected, -1 if not configured.
 */
int lan_get_ip(char *buf, int max);

/*
 * lan_status()
 *   Non-blocking state query.
 */
lan_state_t lan_status(void);

/* ── Packet ring (requires lan_init to have found an e1000) ─────────────── */
int  lan_ring_init(void);                           /* setup DMA rings        */
int  lan_send_raw(const void *frame, uint16_t len); /* send raw Ethernet frame */
int  lan_recv_raw(void *buf,  uint16_t max_len);    /* 0 = no frame yet       */
void lan_get_mac (uint8_t mac[6]);                  /* our MAC address        */