/*
 * hal/lan.c — OcarinaOs Wired Ethernet HAL implementation (stub)
 *
 * Stub behaviour:
 *   lan_init()       → always finds one fake adapter
 *   lan_get_adapter()→ returns a fake "eth0" at 1 Gbps with link up
 *   lan_configure()  → DHCP stub assigns 192.168.1.100, static just stores it
 *   lan_get_ip()     → returns whatever configure() set
 *
 * To port to real hardware:
 *   1. lan_init()       — PCI scan for vendor/device IDs (Intel e1000,
 *                         Realtek r8169, etc.), map BAR0, reset NIC.
 *   2. lan_get_adapter()— read MAC from EEPROM, query link via MII/PHY regs.
 *   3. lan_configure()  — for DHCP: send DISCOVER, handle OFFER/REQUEST/ACK.
 *                         for static: write IP/mask/GW directly to routing table.
 *   4. Keep function signatures identical — setup_wizard.c won't change.
 */

#include "lan.h"
#include "platform/serial.h"

/* ── Internal state ─────────────────────────────────────────────────────── */
static lan_state_t    g_lan_state  = LAN_DISCONNECTED;
static char           g_lan_ip[16] = "";
static lan_ip_mode_t  g_lan_mode   = LAN_IP_DHCP;

/* ── Helpers ─────────────────────────────────────────────────────────────── */
static void ln_scopy(char *d, const char *s, int max){
    int i=0; while(i<max-1&&s[i]){d[i]=s[i];i++;} d[i]=0;
}

/* ════════════════════════════════════════════════════════════════════════════
 * Public API
 * ════════════════════════════════════════════════════════════════════════════ */

int lan_init(void){
    serial_puts("[LAN] init\n");
    /*
     * TODO: walk PCI config space looking for class 0x0200 (Ethernet).
     *       For each found NIC: map BAR0, issue software reset,
     *       read MAC from EEPROM/flash, register IRQ handler.
     */
    g_lan_state = LAN_DISCONNECTED;
    g_lan_ip[0] = 0;
    return 0;   /* stub: always pretend adapter was found */
}

int lan_get_adapter(lan_adapter_t *out){
    if(!out) return -1;
    /*
     * TODO: return real PCI NIC info.
     * Stub returns a plausible fake adapter with link up.
     */
    ln_scopy(out->iface, "eth0",              16);
    ln_scopy(out->mac,   "DE:AD:BE:EF:00:01", 18);
    out->link_up     = 1;
    out->speed_mbps  = 1000;
    out->duplex_full = 1;
    return 0;
}

int lan_configure(lan_ip_mode_t mode, const lan_static_cfg_t *static_cfg){
    g_lan_mode  = mode;
    g_lan_state = LAN_CONFIGURING;

    if(mode == LAN_IP_DHCP){
        serial_puts("[LAN] DHCP request\n");
        /*
         * TODO: craft DHCP DISCOVER (broadcast UDP 0.0.0.0:68 → 255.255.255.255:67),
         *       wait for OFFER, send REQUEST, wait for ACK, extract yiaddr.
         */
        ln_scopy(g_lan_ip, "192.168.1.100", 16);   /* stub lease */
        g_lan_state = LAN_CONNECTED;
        serial_puts("[LAN] DHCP ok -> 192.168.1.100\n");

    } else if(mode == LAN_IP_STATIC){
        if(!static_cfg){ g_lan_state=LAN_ERROR; return -1; }
        serial_puts("[LAN] static IP ");
        serial_puts(static_cfg->ip);
        serial_puts("\n");
        /*
         * TODO: write IP/mask to NIC registers, add route to kernel table,
         *       configure ARP, set default gateway, set DNS resolver entries.
         */
        ln_scopy(g_lan_ip, static_cfg->ip, 16);
        g_lan_state = LAN_CONNECTED;

    } else {
        /* LAN_IP_NONE — link up but no IP */
        g_lan_ip[0] = 0;
        g_lan_state = LAN_LINK_UP;
    }

    return 0;
}

int lan_get_ip(char *buf, int max){
    if(g_lan_state != LAN_CONNECTED) return -1;
    ln_scopy(buf, g_lan_ip, max);
    return 0;
}

lan_state_t lan_status(void){
    return g_lan_state;
}